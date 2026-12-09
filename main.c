#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include <vlc_common.h>
#include <vlc_plugin.h>
#include <vlc_interface.h>
#include <vlc_actions.h>
#include <vlc_playlist.h>
#include <vlc_input.h>
#include <vlc_input_item.h>
#include <vlc_url.h>
#include <vlc_fs.h>
#include <vlc_vout.h>
#include <vlc_vout_osd.h>
#include <vlc_subpicture.h>

#include <trashcan.h>

#ifndef VLCRM_VERSION
# define VLCRM_VERSION "unknown"
#endif

#define VLCRM_KEY_REMOVE        "key-remove-current"
#define VLCRM_KEY_DELETE        "key-delete-current"
#define VLCRM_KEY_TRASH         "key-trash-current"
#define VLCRM_KEY_ARM_DELETE    "key-delete-removed"
#define VLCRM_KEY_ARM_TRASH     "key-trash-removed"

#define VLCRM_SHIFT_MOD         "Ctrl+Shift+"
#define VLCRM_ARM_MOD           "Ctrl+Shift+Alt+"

#define VLCRM_ARM_TIMEOUT_SEC   30
#define VLCRM_ARM_TIMEOUT       VLC_TICK_FROM_SEC(VLCRM_ARM_TIMEOUT_SEC)
#define VLCRM_ARM_DEBOUNCE      VLC_TICK_FROM_MS(500)
#define VLCRM_OSD_DURATION      VLC_TICK_FROM_SEC(3)

typedef enum vlcrm_command_t {
    VLCRM_NOOP,
    VLCRM_REMOVE,
    VLCRM_DELETE,
    VLCRM_TRASH,
    VLCRM_ARM_DELETE,
    VLCRM_ARM_TRASH
} vlcrm_command_t;

typedef struct vlcrm_key_config_t {
    const char *var_name;
    vlcrm_command_t command;
} vlcrm_key_config_t;

static const vlcrm_key_config_t vlcrm_key_config[] = {
    { VLCRM_KEY_REMOVE,     VLCRM_REMOVE     },
    { VLCRM_KEY_DELETE,     VLCRM_DELETE     },
    { VLCRM_KEY_TRASH,      VLCRM_TRASH      },
    { VLCRM_KEY_ARM_DELETE, VLCRM_ARM_DELETE },
    { VLCRM_KEY_ARM_TRASH,  VLCRM_ARM_TRASH  },
};

typedef struct intf_sys_t {
    /* Protected by PL_LOCK while the plugin is running. */
    vlcrm_command_t command; /* pending current-file command or VLCRM_ARM_* */
    int pending_id;

    vlc_tick_t armed_until;  /* valid while command is VLCRM_ARM_* */
    vlc_timer_t timer;
    char **paths;
    size_t path_count;
    size_t path_capacity;
} intf_sys_t;

static void clear_pending(intf_sys_t *sys) {
    for (size_t i = 0; i < sys->path_count; i++) {
        free(sys->paths[i]);
    }
    free(sys->paths);
    sys->paths = NULL;
    sys->path_count = 0;
    sys->path_capacity = 0;
}

/* Takes ownership of path. */
static void queue_path(intf_sys_t *sys, char *path) {
    for (size_t i = 0; i < sys->path_count; i++) {
        if (strcmp(sys->paths[i], path) == 0) {
            free(path);
            return;
        }
    }

    if (sys->path_count == sys->path_capacity) {
        size_t capacity = sys->path_capacity != 0 ? sys->path_capacity * 2 : 8;
        char **paths = realloc(sys->paths, capacity * sizeof(*paths));
        if (paths == NULL) {
            free(path);
            return;
        }
        sys->paths = paths;
        sys->path_capacity = capacity;
    }

    sys->paths[sys->path_count++] = path;
}

static vlcrm_command_t get_command_by_key(intf_thread_t *intf, uint_fast32_t key) {
    for (size_t i = 0; i < ARRAY_SIZE(vlcrm_key_config); i++) {
        char *value = var_InheritString(intf, vlcrm_key_config[i].var_name);
        uint_fast32_t code = value != NULL ? vlc_str2keycode(value) : KEY_UNSET;

        if (code == KEY_UNSET && value != NULL && value[0] != '\0') {
            msg_Warn(intf, "Invalid hotkey \"%s\" for %s",
                     value, vlcrm_key_config[i].var_name);
        }
        free(value);

        if (code != KEY_UNSET && code == key) {
            return vlcrm_key_config[i].command;
        }
    }
    return VLCRM_NOOP;
}

static bool is_arm_command(vlcrm_command_t command) {
    return command == VLCRM_ARM_DELETE || command == VLCRM_ARM_TRASH;
}

static bool is_playlist_command(vlcrm_command_t command) {
    return command == VLCRM_REMOVE || command == VLCRM_DELETE || command == VLCRM_TRASH;
}

static void discard_pending(intf_sys_t *sys) {
    /* Cancel arm and its queued batch, but keep a pending current-file command. */
    if (is_arm_command(sys->command)) {
        sys->command = VLCRM_NOOP;
        sys->pending_id = 0;
    }
    sys->armed_until = 0;
    clear_pending(sys);
    vlc_timer_schedule(sys->timer, false, 0, 0);
}

static void handle_arm_command(intf_thread_t *intf, vlcrm_command_t command) {
    intf_sys_t *sys = intf->p_sys;

    sys->command = command;
    sys->pending_id = 0;
    sys->armed_until = mdate() + VLCRM_ARM_TIMEOUT;
}

static void handle_playlist_command(intf_thread_t *intf, playlist_t *p_playlist, vlcrm_command_t command) {
    intf_sys_t *sys = intf->p_sys;
    if (playlist_Status(p_playlist) == PLAYLIST_STOPPED) {
        if (is_playlist_command(sys->command)) {
            /* The stop request is already in flight: let the last command win. */
            sys->command = command;
        } else {
            msg_Dbg(intf, "Playback is stopped, nothing to delete");
        }
        return;
    }

    playlist_item_t *item = playlist_CurrentPlayingItem(p_playlist);
    if (item == NULL || item->p_input == NULL) {
        return;
    }

    if (command != VLCRM_REMOVE && item->p_input->i_type != ITEM_TYPE_FILE) {
        return;
    }

    sys->command = command;
    sys->pending_id = item->i_id;
    playlist_Control(p_playlist, PLAYLIST_STOP, true);
}

static void osd_status(intf_thread_t *intf, const char *text) {
    input_thread_t *input = playlist_CurrentInput(pl_Get(intf));
    if (input == NULL) {
        return;
    }

    vout_thread_t *vout = input_GetVout(input);
    if (vout != NULL) {
        vout_OSDText(vout, VOUT_SPU_CHANNEL_OSD,
                     SUBPICTURE_ALIGN_TOP | SUBPICTURE_ALIGN_RIGHT,
                     VLCRM_OSD_DURATION, text);
        vlc_object_release(vout);
    }
    vlc_object_release(input);
}

static void handle_key_command(intf_thread_t *intf, vlcrm_command_t command) {
    intf_sys_t *sys = intf->p_sys;
    playlist_t *p_playlist = pl_Get(intf);

    PL_LOCK;
    bool same_armed_command = is_arm_command(command) &&
                              sys->command == command &&
                              mdate() < sys->armed_until;
    discard_pending(sys);
    if (!is_arm_command(command)) {
        handle_playlist_command(intf, p_playlist, command);
    } else if (!same_armed_command) {
        handle_arm_command(intf, command);
    }
    PL_UNLOCK;

    if (!is_arm_command(command)) {
        return;
    }

    if (same_armed_command) {
        osd_status(intf, "ARM cancelled");
        msg_Info(intf, "vlcrm: armed removal cancelled");
        return;
    }

    osd_status(intf, command == VLCRM_ARM_TRASH ? "ARM: trash next batch" : "ARM: delete next batch");
    msg_Info(intf, "vlcrm: next removed batch will be %s (timeout %d s)",
        command == VLCRM_ARM_TRASH ? "moved to Recycle Bin" : "deleted permanently",
        VLCRM_ARM_TIMEOUT_SEC);
}

int on_key_press(vlc_object_t * p_this, char const * name, vlc_value_t oldval, vlc_value_t newval, void *p_data) {
    VLC_UNUSED(p_this);
    VLC_UNUSED(name);
    VLC_UNUSED(oldval);
    
    intf_thread_t *intf = (intf_thread_t*) p_data;
    vlcrm_command_t command = get_command_by_key(intf, (uint_fast32_t) newval.i_int);
    if (command != VLCRM_NOOP) {
        handle_key_command(intf, command);
    }
    return VLC_SUCCESS;
}

static void trash_path(vlc_object_t* p_this, const char* path) {
    int status = trashcan_soft_delete(path);
    if (status == 0) {
        msg_Info(p_this, "Playlist item has been moved to Recycle Bin, path=%s", path);
    } else {
        const char* status_text = trashcan_status_msg(status);
        msg_Err(p_this, "Unable to move playlist item to Recycle Bin, path=%s, error=%s", path, status_text);
    }
}

static void delete_path(vlc_object_t* p_this, const char* path) {
    if (vlc_unlink(path) != -1) {
        msg_Info(p_this, "Playlist item has been deleted, path=%s", path);
    } else {
        msg_Err(p_this, "Unable to delete playlist item by path=%s, error=%s", path, strerror(errno));
    }
}

static void run_command(vlc_object_t* p_this, vlcrm_command_t command, const char* path) {
    switch (command) {
    case VLCRM_TRASH:
        trash_path(p_this, path);
        break;
    case VLCRM_DELETE:
        delete_path(p_this, path);
        break;
    default:
        break;
    }
}

static bool item_in_current_playlist(playlist_t* p_playlist, playlist_item_t* item) {
    for (playlist_item_t* p = item; p != NULL; p = p->p_parent) {
        if (p == p_playlist->p_playing) {
            return true;
        }
    }
    return false;
}

static int on_playlist_item_deleted(vlc_object_t *p_this, char const *name,
                                    vlc_value_t oldval, vlc_value_t newval,
                                    void *p_data) {
    VLC_UNUSED(name);
    VLC_UNUSED(oldval);

    /* VLC emits this variable from playlist_NodeDeleteExplicit() with the
     * playlist lock held. Do not take PL_LOCK here; the item pointer is only
     * valid for the duration of this callback. */
    intf_thread_t *intf = (intf_thread_t *) p_data;
    intf_sys_t *sys = intf->p_sys;

    vlcrm_command_t command = sys->command;
    if (!is_arm_command(command)) {
        return VLC_SUCCESS;
    }

    if (mdate() >= sys->armed_until) {
        discard_pending(sys);
        msg_Dbg(intf, "vlcrm: armed removal expired");
        return VLC_SUCCESS;
    }

    playlist_item_t *item = newval.p_address;
    if (item == NULL) {
        return VLC_SUCCESS;
    }

    if (!item_in_current_playlist((playlist_t *) p_this, item)) {
        return VLC_SUCCESS;
    }

    input_item_t* p_input = item->p_input;
    if (p_input == NULL) {
        return VLC_SUCCESS;
    }

    if (p_input->i_type != ITEM_TYPE_FILE) {
        return VLC_SUCCESS;
    }

    char* uri = input_item_GetURI(p_input);
    if (uri == NULL) {
        return VLC_SUCCESS;
    }

    char *path = vlc_uri2path(uri);
    free(uri);

    if (path != NULL) {
        queue_path(sys, path);
        vlc_timer_schedule(sys->timer, false, VLCRM_ARM_DEBOUNCE, 0);
    }
    return VLC_SUCCESS;
}

static void flush_armed_batch(void *data) {
    intf_thread_t *intf = (intf_thread_t *) data;
    intf_sys_t *sys = intf->p_sys;
    playlist_t *p_playlist = pl_Get(intf);
    vlcrm_command_t action = VLCRM_NOOP;

    PL_LOCK;
    vlcrm_command_t command = sys->command;

    char **paths = sys->paths;
    size_t count = sys->path_count;
    sys->paths = NULL;
    sys->path_count = 0;
    sys->path_capacity = 0;

    if (count != 0 && is_arm_command(command)) {
        action = command == VLCRM_ARM_TRASH ? VLCRM_TRASH : VLCRM_DELETE;
        sys->command = VLCRM_NOOP;
        sys->armed_until = 0;
    }
    PL_UNLOCK;

    if (count == 0) {
        return;
    }

    if (action != VLCRM_NOOP) {
        for (size_t i = 0; i < count; i++) {
            run_command(VLC_OBJECT(intf), action, paths[i]);
        }
        msg_Info(intf, "vlcrm: %zu removed file(s) processed", count);
    }

    for (size_t i = 0; i < count; i++) {
        free(paths[i]);
    }
    free(paths);
}

static void pick_and_play_next(playlist_t* p_playlist) {
    int i_next = p_playlist->i_current_index;
    if (i_next < 0 || i_next >= p_playlist->current.i_size) {
        if (!var_GetBool( p_playlist, "loop" ) || p_playlist->current.i_size == 0) {
            return;
        }
        i_next = 0;
    }
    playlist_Control(p_playlist, PLAYLIST_VIEWPLAY, true, NULL, p_playlist->current.p_elems[i_next]);
}

/* Called with PL_LOCK held. Returns the file path to process after unlocking. */
static char* process_command(intf_thread_t *intf, playlist_t* p_playlist, vlcrm_command_t command, vlc_value_t newval) {
    PL_ASSERT_LOCKED;

    int pending_id = intf->p_sys->pending_id;
    /* ARM_* is an armed-removal state, not a pending input command. */
    if (is_arm_command(command)) {
        return NULL;
    }

    intf->p_sys->command = VLCRM_NOOP;
    intf->p_sys->pending_id = 0;

    if (newval.p_address != NULL || command == VLCRM_NOOP) {
        return NULL;
    }

    char* input_path = NULL;
    playlist_item_t* p_current = playlist_CurrentPlayingItem(p_playlist);
    if (p_current == NULL || p_current->i_id != pending_id) {
        return NULL;
    }

    input_item_t* p_input = p_current->p_input;
    if (p_input == NULL) {
        return NULL;
    }

    if (command != VLCRM_REMOVE) {
        char* uri = input_item_GetURI(p_input);
        if (uri != NULL) {
            input_path = vlc_uri2path(uri);
        }
        if (input_path == NULL) {
            msg_Warn(intf, "Cannot convert URI to a local path: %s",
                     uri != NULL ? uri : "(null)");
        }
        free(uri);
    }

    playlist_NodeDelete(p_playlist, p_current);
    pick_and_play_next(p_playlist);
    return input_path;
}

int on_playlist_input_current(vlc_object_t *p_this, char const * name, vlc_value_t oldval, vlc_value_t newval, void *p_data) {
    VLC_UNUSED(name);
    VLC_UNUSED(oldval);

    intf_thread_t* intf = (intf_thread_t *) p_data;
    playlist_t* p_playlist = (playlist_t*) p_this;

    PL_LOCK;
    vlcrm_command_t command = intf->p_sys->command;
    char* input_path = process_command(intf, p_playlist, command, newval);
    PL_UNLOCK;

    if (input_path != NULL) {
        run_command(VLC_OBJECT(intf), command, input_path);
        free(input_path);
    }

    return VLC_SUCCESS;
}

static int plugin_open(vlc_object_t *obj) {
    intf_thread_t *intf = (intf_thread_t *) obj;
    intf->p_sys = calloc(1, sizeof(intf_sys_t));
    if (intf->p_sys == NULL) {
        return VLC_ENOMEM;
    }

    if (vlc_timer_create(&intf->p_sys->timer, flush_armed_batch, intf) != 0) {
        free(intf->p_sys);
        intf->p_sys = NULL;
        return VLC_EGENERIC;
    }

    intf->p_sys->command = VLCRM_NOOP;
    intf->p_sys->pending_id = 0;
    var_AddCallback(intf->obj.libvlc, "key-pressed", on_key_press, intf);
    var_AddCallback(pl_Get(intf), "input-current", on_playlist_input_current, intf);
    var_AddCallback(pl_Get(intf), "playlist-item-deleted", on_playlist_item_deleted, intf);
    return VLC_SUCCESS;
}

static void plugin_close(vlc_object_t *obj) {
    intf_thread_t *intf = (intf_thread_t *) obj;
    var_DelCallback(pl_Get(intf), "playlist-item-deleted", on_playlist_item_deleted, intf);
    var_DelCallback(pl_Get(intf), "input-current", on_playlist_input_current, intf);
    var_DelCallback(intf->obj.libvlc, "key-pressed", on_key_press, intf);
    if (intf->p_sys != NULL) {
        vlc_timer_destroy(intf->p_sys->timer);
        clear_pending(intf->p_sys);
        free(intf->p_sys);
        intf->p_sys = NULL;
    }
}

vlc_module_begin()
    set_text_domain(MODULE_STRING)
    set_shortname(MODULE_STRING)
    set_description("Delete/remove playing file")
    set_capability("interface", 0)
    set_callbacks(&plugin_open, &plugin_close)
    set_category(CAT_INTERFACE)
    set_subcategory(SUBCAT_INTERFACE_HOTKEYS)
    set_section("Hotkeys (vlcrm " VLCRM_VERSION ")", NULL)
    add_string(
        VLCRM_KEY_REMOVE,
        VLCRM_SHIFT_MOD "n",
        "Remove playing item from playlist", 
        "Removes currently playing item from playlist", 
        false
    )
    add_string(
        VLCRM_KEY_DELETE,
        VLCRM_SHIFT_MOD "d",
        "Delete playing file", 
        "Permanently deletes currently playing file", 
        false
    ) 
    add_string(
        VLCRM_KEY_TRASH,
        VLCRM_SHIFT_MOD "t",
        "Move playing file to Recycle Bin", 
        "Moves the currently playing file to the Recycle Bin", 
        false
    ) 
    add_string(
        VLCRM_KEY_ARM_DELETE,
        VLCRM_ARM_MOD "d",
        "Delete files of the next playlist removal",
        "Permanently deletes files of the next batch removed from the playlist. "
        "Press again to extend. Expires after 30 seconds.",
        false
    )
    add_string(
        VLCRM_KEY_ARM_TRASH,
        VLCRM_ARM_MOD "t",
        "Move files of the next playlist removal to Recycle Bin",
        "Moves files of the next batch removed from the playlist to the Recycle Bin. "
        "Press again to extend. Expires after 30 seconds.",
        false
    )
vlc_module_end()
