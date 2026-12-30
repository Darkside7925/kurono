# Sound

## Per-app volume (the mixer)

Kurono has a master volume and, on top of it, one volume and mute per app. Every
app that is playing sound shows up as a row: its icon, its name, a volume
slider, a mute button and a live level meter.

Where to find it:

- **Settings > Sound > one card per playing app.** Each card shows the app's
  state (Playing, Paused or Muted), a level meter that follows the sound, a
  Volume slider and a Mute switch. With nothing playing the page says
  "Playing apps: None".
- **Control Center.** The Sound card has a small arrow at its top right. It
  opens the same list under the card: drag the slider to change an app's
  volume, click the speaker button to mute it, click the arrow (or press Esc,
  or click outside) to close it. Keyboard: Tab to a slider, Left/Right change
  it by 5.

What shows up:

| Row name | Who plays it |
| --- | --- |
| Firefox | a Linux app through the pulse server (its `application.name`) |
| Media Player | the Kurono media player |
| System sounds | notification and alarm tones, the Test sound button |
| the app's name | any other kui app, or an unknown pulse client |

An app's volume and mute are remembered by its name and applied the next time
it plays. The row only exists while the app has a live stream.

For developers: the UI reads the rows through `AudioApps::` (`src/drivers/audio_apps.h`).
The ring-3 Settings build gets the same four calls from the settings service
(`KSS_GET_MIXER`, a small table fetched fresh about every 40 ms so the meter
moves), the kernel Settings and the Control Center call them directly. The row
icon is picked by name in `src/ui/mixer_glyph.h`.
