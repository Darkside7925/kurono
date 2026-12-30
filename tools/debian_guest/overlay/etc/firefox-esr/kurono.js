// kurono debian guest: firefox esr in a vm without a gpu, its windows drawn
// by kurono through the wayland bridge (wl_shm), so software webrender.
pref("gfx.webrender.software", true);
pref("widget.dmabuf.force-enabled", false);
pref("media.hardware-video-decoding.enabled", false);
pref("browser.shell.checkDefaultBrowser", false);
pref("browser.aboutwelcome.enabled", false);
pref("browser.startup.homepage_override.mstone", "ignore");
pref("datareporting.policy.dataSubmissionEnabled", false);
pref("toolkit.telemetry.reportingpolicy.firstRun", false);
// end
