# On-screen indicators (OSD)

A small pill appears for about a second and a half when a value changes with a key:
volume and mute, microphone mute, screen brightness, keyboard backlight, Caps / Num /
Scroll Lock, a keyboard layout switch, Wi-Fi and airplane mode.

## What the user sees

- Modern style: a glass pill (same palette as the menu bar, menus and toasts: light or
  dark follows `ui.appearance`, the level bar uses the accent colour) with a vector icon.
  It springs in, updates in place when the same key is pressed again (the bar glides to
  the new level, nothing re-opens) and springs out.
- Classic style: a flat bordered box, a block level bar and the 8x16 font. No animation.
- Level kinds (volume, brightness, keyboard backlight) show the icon, a bar and the number.
  Volume at mute shows the crossed speaker and the word "Mute". The speaker has 0-3 waves
  by level.
- State kinds show the icon and a line: "Caps Lock  On/Off", "Wi-Fi  On/Off",
  "Airplane mode  On/Off", "Sound muted", "Microphone muted", or the layout name.
- It appears on the output that has the pointer. Bottom centre sits just above the dock
  (primary output) or 28 px above the edge; top centre sits under the menu bar.
- It never takes focus and never blocks input: it only draws in the overlay pass.
- Reduce motion (Settings > Accessibility) turns the springs off.

## Settings

Settings > Accessibility > On-screen indicators:

| Control | ui.conf key | Values |
| --- | --- | --- |
| Show on-screen indicators | `osd.enabled` | 1 (default) / 0 |
| Position | `osd.position` | `bottom` (default) / `top` |

Both builds of Settings (kernel and ring-3) use the same page source and only go through
`UIConfig`, so the ring-3 app needs nothing else.

## How it is built

| Part | File | Owner |
| --- | --- | --- |
| Event API: `Osd::Show*`, `Peek`, `Enabled`, `Position` | `src/system/osd.h`, `osd.cpp` | system side |
| Hooks: volume/mute/brightness/Wi-Fi keys, lock keys, layout | `laptop_keys.cpp`, `keyboard.cpp`, `ui_config.cpp` | system side |
| Drawing | `src/ui/osd_view.cpp` | UI side |
| Overlay hook | `src/ui/desktop.cpp` (after `NotificationManager::Render`, 3 call sites) | UI side |
| Controls | `src/apps/settings_mod_a11y.cpp` | UI side |

The system side only records the latest state (kind, value, on/off, label, times, a
sequence number) under one irq-safe spinlock and asks for a frame. The view polls
`Osd::Peek()` each overlay pass and keeps its own animation state (presence spring, the
level the bar shows), stepped from the clock in 4 ms substeps so the motion does not
depend on how many damage passes or frames run. It marks its damage rectangle every frame
while visible and once more when it leaves, and asks for a frame at the deadline.
`OsdView::Visible()` keeps the titlebar-drag backdrop cache off while a pill is up.

## Testing

- `kurono.osdtest=1`: `[osdtest] PASS` (concurrent Shows, coalescing, timeout, disabled).
- `kurono.osdtest=demo`: cycles every kind every 3 s.
- `kurono.osdtest=show:<kind>[:<value>]`: shows one kind for 120 s (screenshots).
- Screenshot overrides (combine with `show:`): `kurono.osdtest.style=classic|modern`,
  `kurono.osdtest.appearance=light|dark`, `kurono.osdtest.position=top|bottom`; the general
  non-persistent `kurono.uistyle=classic` hook also works.
- In QEMU: `sendkey volumeup`, `sendkey caps_lock`, `sendkey num_lock` reach the real paths.

Known gaps: there is no microphone-mute key and no keyboard-backlight driver in the tree,
so those two kinds are only reachable through the API, the settings action and the demo.
