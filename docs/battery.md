# Battery: saver, warnings and history

Kurono reads the battery level (`src/system/battery.*`) and does three things with it:
it saves power when the level is low, it warns before the battery runs out, and it
remembers where the battery went.

A machine with no battery (a desktop, a VM) shows none of this: the menu bar has no
battery icon, the Control Center tile is the Performance overlay as before, and
Settings > Power & Battery says "No battery was detected".

## Battery saver

Turn it on by hand (menu bar battery icon, the Control Center tile, or Settings >
Power) or let it start by itself when the level falls to a threshold (Settings >
Power > "Turn on at", 5 to 50 percent, 20 by default). It always turns off when the
charger is plugged in.

While it is on, the saver does these five things, and only these. Each exists in the
code:

| action | what it changes |
| --- | --- |
| Slower processor | the cpufreq POWERSAVE plan on every managed cpu (`src/hal/cpufreq.h`). The plan you chose in Settings > Power & Battery (`power.plan`) comes back when the saver turns off. |
| Wallpaper paused | the live (video) wallpaper stops decoding and keeps its last picture (`LiveWP::SetSaverPaused`). |
| 60 fps cap | the gui loop never draws more than 60 frames a second (`FramePacer::SetSaverCap`). |
| Background work delayed | kupdate's background check runs every 5 minutes instead of every minute (`src/system/kdaemons.cpp`). |
| Screen dimmed | the panel backlight goes down by 15 percent and comes back afterwards. Only on machines whose backlight Kurono controls (`kurono.backlight=1`). |

Settings > Power & Battery > Battery saver lists the actions that are really on right now (the
dim line is missing when the backlight is not under Kurono's control). The cap, the
wallpaper pause and the cpu plan are session only: nothing is written to disk by the
saver itself. The saved settings are `power.saver.auto`, `power.saver.threshold` and
`power.critical.action`, in ui.conf.

## Warnings

| level | what happens |
| --- | --- |
| 20 percent | a notice: "Battery low" (and the saver turns on if automatic is set) |
| 10 percent | a notice: "Battery very low" |
| 5 percent | a notice: "Battery critical", and the critical action starts |

Each warning shows once per discharge. Plugging in resets them.

### The critical action

Settings > Power & Battery > Critical battery picks what happens at 5 percent: do nothing, sleep
or shut down (the default: it closes the programs and saves first). Sleep only turns the
screen off, the battery keeps draining. With sleep or shut down a panel appears in the middle of the screen with
a 60 second countdown. The panel is modal. **Cancel**, Esc, Enter or Space cancels it;
plugging in the charger stops it as well. After a cancel the countdown does not start
again until the level has risen a little or the charger was plugged in, so it cannot
loop.

## The menu bar menu and the Control Center

Click the battery icon in the menu bar: the level, the estimate ("2 h 10 min left" or
"40 min until full"), a level bar, the Battery saver switch and a link to Settings >
Power. Click the icon again or press Esc to close it.

Control Center: the sixth tile is "Battery Saver" when there is a battery (the
Performance overlay tile returns on machines without one; the overlay is also on
F12). The battery card shows the real level and estimate.

## History

The level is sampled once a minute and kept for 24 hours, together with whether the
battery was charging. It is saved to `/etc/kurono/battery_history` and survives a
restart. Settings > Power & Battery > Battery history draws the last 24 hours as 144 bars (one
per 10 minutes, the newest on the right): blue on battery, green charging, red at or
under the saver level, a thin amber line at the saver level. A gap means the computer was
off. Below the graph: the highest and lowest level and the average use in percent per
hour while on battery. "Clear" empties the history.

## Where the level comes from

The container that drives the touchpad also reads the battery, the charger and the lid
(`developers/laptop-power.md`). A reading older than 30 seconds is not shown and starts
nothing: a countdown stops when the readings do, and starts again if the level is still
critical when they are back.

## For testing

| flag | effect |
| --- | --- |
| `kurono.battfake=PCT[,drain_pct_per_min[,charging]]` | a fake battery source (QEMU has none). Never active without the flag. |
| `kurono.batttest=1` | the boot self-test: the fake drain crosses 20/10/5 and each warning fires once, the saver turns on and off with charging, the history ring wraps and persists, a cancelled critical action stays cancelled. Prints `[batttest] PASS` or `FAIL <why>`. |
| `kurono.batttest=seed` | 24 hours of plausible history and a fake battery at the last level, for screenshots. |

The pieces: `src/system/power_saver.*` and `src/system/battery_history.*` (state,
warnings, history), `src/apps/settings_mod_power.cpp` (the page, built into the kernel
and into the ring-3 Settings app), `src/ui/battery_menu.*` (the menu bar popup),
`src/ui/battery_critical.*` (the countdown panel), `src/ui/control_center.cpp` (the
tile). The ring-3 Settings app reaches the kernel through the `bat.*` keys and actions of
the settings service.
