// kurono os, the ringing panel on the kernel side. This is the UI half. It opens, updates and closes
// the small always-on-top panel shown while an alarm or a timer rings. It is not a registered app. The
// clock service calls ClockRingPanel::Pump() on the gui thread every pass, and the panel draws from
// ClockApi::Ring() and Now(). It answers with ClockApi::Snooze() and Dismiss().
#pragma once

namespace ClockRingPanel {
void Pump();   // open while ringing, raise, close when idle
}

// end (clock-ds)
