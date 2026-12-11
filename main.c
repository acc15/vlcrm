#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include <vlc_common.h>
#include <vlc_plugin.h>
#include <vlc_interface.h>
#include <vlc_actions.h>
#include <vlc_playlist.h>
#include <vlc_input_item.h>
#include <vlc_url.h>
#include <vlc_fs.h>

#include <trashcan.h>

#ifndef VLCRM_VERSION
# define VLCRM_VERSION "unknown"
#endif

#define VLCRM_KEY_REMOVE "key-remove-current"
#define VLCRM_KEY_DELETE "key-delete-current"
#define VLCRM_KEY_TRASH  "key-trash-current"

#define VLCRM_SHIFT_MOD "Ctrl+Shift+"

typedef enum vlcrm_command_t {
    VLCRM_NOOP,
    VLCRM_REMOVE,
    VLCRM_DELETE,
    VLCRM_TRASH
} vlcrm_command_t;

typedef struct vlcrm_key_config_t {
    const char *var_name;
    vlcrm_command_t command;
} vlcrm_key_config_t;

static const vlcrm_key_config_t vlcrm_key_config[] = {
    { VLCRM_KEY_REMOVE, VLCRM_REMOVE },
    { VLCRM_KEY_DELETE, VLCRM_DELETE },
    { VLCRM_KEY_TRASH,  VLCRM_TRASH  },
};

typedef struct intf_sys_t {
    vlcrm_command_t command;
    int pending_id;
} intf_sys_t;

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

static void handle_playlist_command(intf_thread_t *intf, playlist_t* p_playlist, vlcrm_command_t command) {
    playlist_item_t* item = playlist_CurrentPlayingItem(p_playlist);
    if (item == NULL || item->p_input == NULL) {
        return;
    }
    if (command != VLCRM_REMOVE && item->p_input->i_type != ITEM_TYPE_FILE) {
        return;
    }
    if (playlist_Status(p_playlist) == PLAYLIST_STOPPED) {
        msg_Dbg(intf, "Playback is stopped, nothing to delete");
        return;
    }
    intf->p_sys->command = command;
    intf->p_sys->pending_id = item->i_id;
    playlist_Control(p_playlist, PLAYLIST_STOP, true);
}

static void handle_key_command(intf_thread_t *intf, vlcrm_command_t command) {
    playlist_t* p_playlist = pl_Get(intf);
    PL_LOCK;
    handle_playlist_command(intf, p_playlist, command);
    PL_UNLOCK;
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
static char* process_command(intf_thread_t *intf, playlist_t* p_playlist,
                             vlcrm_command_t command, vlc_value_t newval) {
    PL_ASSERT_LOCKED;

    int pending_id = intf->p_sys->pending_id;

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
    intf->p_sys = malloc(sizeof(intf_sys_t));
    if (intf->p_sys == NULL) {
        return VLC_ENOMEM;
    }
    intf->p_sys->command = VLCRM_NOOP;
    intf->p_sys->pending_id = 0;
    var_AddCallback(intf->obj.libvlc, "key-pressed", on_key_press, intf);
    var_AddCallback(pl_Get(intf), "input-current", on_playlist_input_current, intf);
    return VLC_SUCCESS;
}

static void plugin_close(vlc_object_t *obj) {
    intf_thread_t *intf = (intf_thread_t *) obj;
    var_DelCallback(pl_Get(intf), "input-current", on_playlist_input_current, intf);
    var_DelCallback(intf->obj.libvlc, "key-pressed", on_key_press, intf);
    if (intf->p_sys != NULL) {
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
vlc_module_end()
