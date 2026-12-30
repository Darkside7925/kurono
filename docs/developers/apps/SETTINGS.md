# Settings

One program, two builds of the same sources. `kui_settings.elf` (KUISETT.ELF on the KURONO partition) runs in
ring 3 and is what everybody sees. The copy inside the kernel is the fallback when that file is missing or
`kurono.r3apps=0` is set.

## Files

- `src/apps/system_settings.cpp` the shell: the person at the top, search, the list of pages, scrolling, keys
- `src/apps/settings_kit.cpp` / `.h` everything a page is made of (rows, switches, sliders, lists, day ranges, tiles)
- `src/apps/settings_mod_*.cpp` one file per page, each with a `SettingsModule`
- `src/apps/settings_avatar.cpp`, `src/ui/avatar_art.h` account pictures: the eight drawn ones, initials on a
  colour, and the person's own (256 x 256, format KAV1)
- `src/kui/ring3/kui_r3_settings.cpp` the ring-3 side: kernel functions the pages call, sent over the settings socket
- `src/system/settings_service.cpp` the kernel side: which keys may be written, the actions, the info table
- `src/security/action_table.h` which action asks for an administrator. **Every new action needs a row there**, an
  action without one asks
- `src/system/display_change.cpp` screen changes and their way back

## A page

A page is one `build()` function. The shell calls it for layout, drawing, events and search, so a row is written once:

    Group("Night light", "Warmer colours in the evening.");
    if(Toggle("Night light", &on)) NightLight::SetEnabled(on);
    if(Slider("Warmth", &v, 0, 100, 5, text)) ...
    EndGroup();

- `Group(name, note)`: the name hangs in the margin left of its settings (above them on a narrow window), the note
  under it. A row that says the same as its group does not repeat the words.
- Settings (`Toggle`, `Slider`, `Dropdown`, `Segmented`, `Button`, `TextField`, `DayRange`) are 46 px high with
  their control at the right edge. Facts (`Info`) are 28 px, with their value at the same edge.
- `Wide(h)` gives the whole width: the one drawing or control that belongs to this page only.
- Explain only what is not obvious, once, in the note. Leave out what cannot work on this machine.
- A button that starts something with a question by the kernel does not wait for it: the answer comes later through
  `SideDrain` in `kui_r3_settings.cpp` (see `askadmin.set`, `user.passwd`).

What changes with the theme besides colour (corners, rules, the mark in the list, the shape of the controls, how a
page comes in) is one row per theme in `kLooks` in `settings_kit.cpp`.

## Where settings land

Keys go to `/etc/kurono/ui.conf` through the service, which only takes the keys in its `kRules` table and checks the
range. Everything else is an action. Page and kernel share no memory: a value shown on a page has to be in the info
table (`info_all`), which is fetched again every half second while the page is drawn.

## Screen changes

`display.apply` carries the whole wish (which screens, where, which is the main one, resolution, rate). The kernel
checks it, applies it, and waits 15 seconds for `screens.keep`. Without it the old state comes back, also when
Settings was closed or crashed. Because of that way back the Settings app is not asked for an administrator, other
programs are. What was kept is saved (`display.outputs`, `display.out0..`, `display.mode`, `display.dp_hz`) and
restored at boot when the same screens are there.

A second screen can stand right of or below the main one, not left of or above it: the menu bar and the dock are at
0,0. Resolutions can be chosen where Kurono can set a mode (the QEMU adapters); on a firmware framebuffer the
resolution is a fact.

## Account pictures

`user.picture` takes a built-in number (0..7 initials, 8..15 drawings) or 255 with a file. The file is decoded in the
Settings program, on a thread of its own, after its size and type were checked; the kernel only takes a finished
256 x 256 picture, stores it in `/etc/kurono/avatars/<user>.kav` and publishes a copy for programs under
`/system/share/kurono/faces/`. It is used in Settings, on the lock and sign-in screens and in the setup.

## Tests

`tools/ktest/ktest display_goes_back display_kept brightness_asks_nobody ask_switch picture keys settings_pages
pw_right pw_wrong`
