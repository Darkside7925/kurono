// the one table of the keyboard shortcuts the system answers. every entry is a chord the code handles.
// the shortcuts page draws this table, and new code can share it instead of keeping another list.
// `keys` is what the page draws as keycaps: chunks separated by '+', one entry per chord. nothing in
// this file changes what a shortcut does.
#pragma once

struct ShortcutEntry {
    const char* group;    // page card the row sits under
    const char* action;   // what the chord does
    const char* keys;     // keycaps, '+' separated, e.g. "Super+V"
};

inline constexpr ShortcutEntry kShortcutTable[] = {
    // system
    { "System", "Open these shortcuts", "Super+/" },
    { "System", "Lock the screen", "Super+L" },
    { "System", "Performance HUD on or off", "F12" },
    { "System", "Switch virtual console", "Ctrl+Alt+F1-F7" },

    // clipboard history (src/ui/clipboard_ui.cpp)
    { "Clipboard history", "Open or close the history", "Super+V" },
    { "Clipboard history", "Select the previous entry", "Up" },
    { "Clipboard history", "Select the next entry", "Down" },
    { "Clipboard history", "Page the list", "Page Up / Page Down" },
    { "Clipboard history", "Paste the selected entry", "Enter" },
    { "Clipboard history", "Remove the selected entry", "Delete" },
    { "Clipboard history", "Clear all but the pinned", "Shift+Delete" },
    { "Clipboard history", "Pin or unpin the entry", "Ctrl+P" },
    { "Clipboard history", "Close without pasting", "Esc" },

    // emoji picker (src/ui/emoji_picker.cpp)
    { "Emoji", "Open or close the emoji picker", "Super+." },

    // windows (src/ui/desktop.cpp, src/system/input_manager.cpp)
    { "Windows", "Switch to the next window", "Alt+Tab" },
    { "Windows", "Switch to the previous window", "Alt+Shift+Tab" },
    { "Windows", "Step through the switcher", "Left / Right" },
    { "Windows", "Cancel switching", "Esc" },
    { "Windows", "Close the window", "Alt+F4" },
    { "Windows", "Snap left: half, two thirds, one third", "Super+Left" },
    { "Windows", "Snap right: half, two thirds, one third", "Super+Right" },
    { "Windows", "Maximize the window", "Super+Up" },
    { "Windows", "Restore the window", "Super+Down" },
    { "Windows", "Full screen on or off", "Super+F" },
    { "Windows", "Switch to the next workspace", "Super+Ctrl+Right" },
    { "Windows", "Switch to the previous workspace", "Super+Ctrl+Left" },
    { "Windows", "Take the window to the next workspace", "Super+Ctrl+Shift+Right" },
    { "Windows", "Take the window to the previous workspace", "Super+Ctrl+Shift+Left" },
    { "Windows", "Workspace overview", "Super+Tab" },

    // desktop
    { "Desktop", "Open search", "Super+Space" },
    { "Desktop", "Show the desktop", "Super+D" },
    { "Desktop", "Screenshot the whole screen", "Print Screen" },
    { "Desktop", "Screenshot the focused window", "Shift+Print Screen" },

    // magnifier (src/system/input_manager.cpp, src/ui/magnifier.cpp)
    { "Accessibility", "Zoom in (starts the magnifier)", "Super++" },
    { "Accessibility", "Zoom out", "Super+-" },
    { "Accessibility", "Magnifier on or off", "Super+Alt+M" },
    { "Accessibility", "Turn the magnifier off", "Super+Esc" },

    // terminal (src/apps/terminal.cpp; the alpine terminal shares these)
    { "Terminal", "Open another terminal window", "Ctrl+Shift+N" },
    { "Terminal", "Maximise or restore the window", "Ctrl+Alt+M" },
    { "Terminal", "Copy the input line", "Ctrl+Shift+C" },
    { "Terminal", "Paste at the cursor", "Ctrl+Shift+V" },
    { "Terminal", "Clear the screen", "Ctrl+L" },
    { "Terminal", "Cancel the line or the running command", "Ctrl+C" },
    { "Terminal", "Move to the start of the line", "Ctrl+A" },
    { "Terminal", "Move to the end of the line", "Ctrl+E" },
    { "Terminal", "Delete to the end of the line", "Ctrl+K" },
    { "Terminal", "Delete to the start of the line", "Ctrl+U" },
    { "Terminal", "Delete the previous word", "Ctrl+W" },
    { "Terminal", "Scroll the output up", "Shift+Page Up" },
    { "Terminal", "Scroll the output down", "Shift+Page Down" },

    // media and hardware keys (src/system/laptop_keys.cpp)
    { "Media and hardware", "Turn the volume down", "Volume Down" },
    { "Media and hardware", "Turn the volume up", "Volume Up" },
    { "Media and hardware", "Mute or unmute", "Mute" },
    { "Media and hardware", "Turn the brightness down", "Brightness Down" },
    { "Media and hardware", "Turn the brightness up", "Brightness Up" },
    { "Media and hardware", "Turn the brightness down (any keyboard)", "Super+F5" },
    { "Media and hardware", "Turn the brightness up (any keyboard)", "Super+F6" },
    { "Media and hardware", "Wi-Fi on or off", "Wi-Fi" },
};

inline constexpr int kShortcutCount =
    (int)(sizeof(kShortcutTable) / sizeof(kShortcutTable[0]));

// end of file.
