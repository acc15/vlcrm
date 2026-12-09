# vlcrm

Simple VLC plugin which allows to delete currently playing file or files removed from the playlist using hotkeys.

## Prebuilt binaries

![status](https://github.com/acc15/vlcrm/actions/workflows/build.yml/badge.svg)

* [Windows x86](https://github.com/acc15/vlcrm/releases/latest/download/vlcrm_win32.zip)
* [Windows x64](https://github.com/acc15/vlcrm/releases/latest/download/vlcrm_win64.zip)
* [Linux x64](https://github.com/acc15/vlcrm/releases/latest/download/vlcrm_linux.zip)
* [MacOS](https://github.com/acc15/vlcrm/releases/latest/download/vlcrm_macos.zip)

These links always point to the latest published release.

You must extract it to VLC plugins directory:

* Windows: `C:\Program Files\VideoLAN\VLC\plugins\misc`
* MacOS: `/Applications/VLC.app/Contents/MacOS/plugins`
* Linux: `/usr/lib/vlc/plugins/misc` (on Debian/Ubuntu: `/usr/lib/x86_64-linux-gnu/vlc/plugins/misc`)

And update VLC plugin cache:

* Windows: `"C:\Program Files\VideoLAN\VLC\vlc-cache-gen.exe" "C:\Program Files\VideoLAN\VLC\plugins"` (Run as Administrator)
* MacOS: `/Applications/VLC.app/Contents/MacOS/vlc --reset-plugins-cache`
* Linux: `sudo /usr/lib/vlc/vlc-cache-gen /usr/lib/vlc/plugins` (Debian/Ubuntu: `/usr/lib/x86_64-linux-gnu/vlc/plugins`)

Then follow [Running](#running) guide

## Building

### Prerequisites

* VLC 3.0.20+ must be installed. When VLC headers/library are not found, CMake downloads VLC 3.0.24.
* CMake 3.31
* Linux or MacOS with C compiler (`GCC` or `Clang`) with C23 support
* MinGW-w64 to build Windows binaries

VLC recommends compile Windows binaries using MinGW: https://wiki.videolan.org/Win32Compile

Compilation also requires `libvlccore` headers to be available.

On some systems (for example on ArchLinux) they are already in `vlc` package 
and located in `/usr/include/vlc/plugins/` directory.

On MacOS and Windows VLC installation they are absent by default, so it's required to download VLC sources to get those headers.

CMake will automatically download the matching VLC sources if they are not specified using `-DVLC_HEADERS=<path to VLC sources>`.

This repository uses a git submodule for `lib/trashcan`. Clone with `git clone --recursive`, or run `git submodule update --init --recursive` after cloning.

### Compile

    cmake -DCMAKE_BUILD_TYPE=Release -B build && cmake --build build

#### Windows

Windows build requires either `MSYS2` or some kind of Linux virtual machine (`Docker`, `WSL` or `VirtualBox`)

`MSYS2` or linux machine must have `mingw-w64` installed, to install it on Ubuntu:

    sudo apt-get install mingw-w64 mingw-w64-common

then building is pretty straight-forward using `mingw` compiler:

    cmake -B build -S . \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_SYSTEM_PROCESSOR=x86_64 \
        -DVLC_LIB="<path to Windows VLC installation available from virtual machine>" \
        && cmake --build build

#### Additional configuration

By default CMake will assume default VLC install locations:

* Windows: `C:\Program Files\VideoLAN\VLC`
* MacOS: `/Applications/VLC.app/Contents/MacOS`
* Linux: system `libvlccore` from the default library search paths

and also it will download VLC sources and binaries if they aren't found.

There are 3 CMake variables which allows to customize where to search for `libvlccore` headers, library and where to put builded plugin:

| Name          | Description                                                                     |
| ------------- | ------------------------------------------------------------------------------- |
| `VLC_HEADERS` | Path to `libvlccore` headers directory. It's `include` directory of VLC sources |
| `VLC_LIB`     | Path to `libvlccore.[dll/so/dylib]` shared library                              |
| `VLC_PLUGINS` | Path to plugin installation directory                                           |

On macOS the plugin is built as a universal binary (`arm64;x86_64`) by default. Override this with `-DCMAKE_OSX_ARCHITECTURES=<arch>` if needed.

To specify your own custom directories you can run `cmake` as follows:

    cmake \
        -DCMAKE_BUILD_TYPE=Release \
        -DVLC_HEADERS=/home/user/vlc_sources/include \
        -DVLC_LIB=/home/user/myvlc/lib/libvlccore.so \
        -DVLC_PLUGINS=/home/user/myvlc/lib/plugins/misc \
        -B build && cmake --build build

### Install

    cmake --install build

## Running

Plugin must be explicitly enabled using VLC settings interface:

![enable_vlcrm](images/enable_vlcrm.png)

Restart VLC and plugin should activate. 

Check plugin settings page:
![vlcrm_settings](images/vlcrm_settings.png)

Then just use corresponding hotkeys. 

### Deleting files removed from the playlist

VLC itself only removes items from the playlist. Since VLC does not expose the playlist selection to plugins, deletion is armed for the next removal:

1. Press `Cmd+Shift+Alt+D` (`Ctrl+Shift+Alt+D` on Windows/Linux) to delete files permanently, or `Cmd+Shift+Alt+T` to move them to the Recycle Bin.
2. Within 30 seconds, select items in the playlist and remove them (`Delete` or `Remove Selected`).

The first batch removed from the current playlist is processed. Arming is one-shot and expires after 30 seconds. Pressing the same arm hotkey again cancels it; pressing the other arm hotkey switches the mode. Any other vlcrm hotkey also cancels the armed state. Any vlcrm hotkey discards a batch that is already queued for deletion. There is no confirmation dialog, so while armed any removal from the current playlist, including `Remove All`, will also affect the files.

Note that hotkeys work only in the main Video output window on macOS (not in the playlist or settings window). On Windows/Linux the playlist also forwards them. Changes to hotkeys in the settings page are applied on the next key press; no restart is required.

Hotkey values use `Ctrl`, `Alt`, `Shift`, `Meta` and `Command` modifiers followed by a key, for example `Ctrl+Shift+n`. Modifier names are case-insensitive, but key names should be lowercase (`n`, not `N`); unknown modifiers or uppercase letters may not match the actual key event.

The default hotkeys use `Ctrl+Shift+` on all platforms, including macOS. On macOS you can replace `Ctrl` with `Command` if you prefer the native modifier.
