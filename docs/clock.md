# Clock

The Clock app has four tabs: **Alarms**, **Timers**, **Stopwatch** and **World
Clock**. Open it from the dock, the Kurono menu, the desktop icon, the search
field, or `kos open clock`. It is a normal Kurono app: the same source runs in
the kernel and as the ring-3 program `/system/apps/clock`.

Alarms and timers belong to the system, not to the app window. They keep running
when the Clock app is closed, and they survive a restart.

## Alarms

Press **+** to add an alarm. Set the time (the arrows, the mouse wheel, the up
and down keys, or type the digits), pick the days it repeats (none selected means
it rings once, at the next time that matches), give it a label, choose one of
three sounds (Gentle, Classic, Urgent) and the snooze length (5, 9, 15 or 20
minutes). Click an alarm to edit or delete it. The switch on the right turns it
on or off without losing it. The line under the title says when the next alarm
rings.

Times are local time: the time zone and summer time box in Settings > Date & Time
(or the setup's time zone page) decide when an alarm rings, and an alarm follows
the clock if you change it.

## Timers

The four buttons (1, 5, 10 and 15 min) start a timer at once. **Custom** sets
hours, minutes and seconds, a name and a sound. Several timers run side by side;
each can be paused, resumed and removed. A timer does not count while the machine
is off.

## Stopwatch

**Start**, **Stop**, **Lap** and **Reset**. The laps show the time of each lap
and the total, the best lap in green and the worst in red once there are three.
The stopwatch lives in the app: closing the window stops and forgets it.
Keyboard: Space starts and stops, L laps, R resets.

## World Clock

**+** adds a city from the built-in list. Each city shows its local time, the
difference from your time and whether it is today, tomorrow or yesterday. Kurono
has no time zone rules for these cities, so a city has a fixed offset from UTC
and a **Summer time** switch that adds one hour; turn it on when that city is on
summer time.

## When something rings

A small panel with the label and the time stays above every other window
(without taking the keyboard from what you are typing in). The tone plays
through the audio mixer until you press **Snooze** or **Dismiss**, or for at most
ten minutes. Snooze rings again after the alarm's snooze length (a timer snoozes
for five minutes). Enter, Space or Esc dismisses; S snoozes. If several things
ring at once, the panel shows the first and counts the rest.

Every ring also posts a notification, so it is in the history in Settings >
Notifications.

**Alarms ring even under Do Not Disturb.** Do Not Disturb holds the pop-up
notification back (it still lands in the history), but the panel and the tone are
never silenced: someone who set an alarm wants to hear it.

If the machine was off when an alarm was due, the next boot posts a
**Missed alarm** notification for it.

## Keyboard

Ctrl+1 to Ctrl+4 (or Ctrl+Tab) switch tabs. N adds an alarm, timer or city in
the tab you are on. Esc leaves the editor.

## For developers

- `src/apps/clock.cpp` is the app, `src/apps/clock_ring.cpp` the ringing panel
  (kernel only). `src/apps/clock_api.h` is the one interface both builds use;
  the service behind it is `src/system/alarm_service.cpp`.
- Boot tests: `kurono.clocktest=1` checks the service, `kurono.clocktest=seed`
  fills it with a few alarms and timers and rings one about 20 s after boot.
- The icon is drawn in code (`AppIcons::CLOCK`), so it needs no change to the
  icon blob.
