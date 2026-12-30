# Magnifier

The magnifier zooms into the screen, from 1x up to 16x, for anyone who finds
small text hard to read. It works on top of everything: windows, the menu bar,
the dock, full-screen apps.

## Turning it on

- Press **Super + Plus** to start it and zoom in, **Super + Minus** to zoom out.
- Press **Super + Esc** to turn it off, or **Super + Alt + M** to switch it on
  and off at the zoom you last used.
- Or open **Settings > Accessibility > Magnifier**, or tap the **Magnifier**
  tile in the Control Center.

Zoom changes ease in and out. The pointer is not magnified: it stays sharp and
the same size at every zoom.

## Settings

Settings > Accessibility > Magnifier:

| Setting | What it does |
| --- | --- |
| Magnifier | Turns the magnifier on or off. |
| Zoom | 1x to 16x, in steps of a quarter. |
| View | **Full screen** zooms the whole screen. **Lens** shows the zoomed picture only in a rounded window around the pointer; the rest of the screen stays normal. |
| Follow | Full screen only. **Follows the pointer** slides the picture as you move, so the spot under the pointer stays under it. **Moves at the edges** holds the view still until the pointer comes near an edge, then pushes it. **Pointer stays centred** keeps the pointer in the middle of the view (near the screen edges it cannot stay centred). |
| Lens size | Lens only. 20% to 90% of the shorter side of the screen. |
| Edges | **Smooth** blends between pixels. **Sharp pixels** keeps them square, which is clearer at whole-number zooms. |
| Invert colors | Reverses the colours inside the magnifier, a common aid for low vision. In lens mode the lens border turns amber. |

All settings are saved and come back after a restart.

## Where it shows

- **Menu bar:** while the magnifier is on, a small lens with the current zoom
  (for example 250%) sits left of the Control Center icon. Click it to open the
  settings.
- **Control Center:** the Magnifier tile shows Off, or the zoom it is at ("Lens
  2.5x" in lens mode). Tap it to turn the magnifier on or off.

## Limits

Only the screen under the pointer is zoomed. At the moment the magnifier does
nothing when the interface scale is not 100% or more than one screen is in use:
Settings says "Not available now", the Control Center tile says "Not available"
and the menu bar item is hidden.

## Files

- `src/ui/magnifier.*`: the zoom, pan modes and lens (compositor side).
- `src/ui/mag_lens.*`: the look of the lens frame: shadow, border, rounded corners.
- `src/apps/settings_mod_a11y.cpp`: the Settings section (kernel and ring-3 builds;
  the ring-3 side goes through the settings service, `src/kui/ring3/kui_r3_settings.cpp`).
- `src/ui/control_center.cpp`: the tile. `src/ui/desktop.cpp`: the menu bar item.
- Saved keys: `mag.on`, `mag.zoom`, `mag.mode`, `mag.lens`, `mag.lens_size`,
  `mag.smooth`, `mag.invert`.
