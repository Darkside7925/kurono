// the table in both directions, on the host: what must ask does, what must not does not
#include <stdio.h>
#include "security/action_table.h"
using namespace AdminGate;
static int bad;
static void want(const char* a, Ask w) {
    if (AskFor(a) != w) { printf("BAD %s: %d, wanted %d\n", a, (int)AskFor(a), (int)w); bad++; }
}
int main() {
    const char* free_[] = { "ui.style", "ui.icons", "ui.scale", "wallpaper.builtin", "audio.volume", "audio.mute", "display.brightness",
        "display.vsync", "nightlight.on", "kbd.sticky", "nt.dnd", "wifi.connect", "wifi.forget", "bt.on", "bt.scan", "user.picture" };
    const char* mine[] = { "display.apply", "bt.pair", "bt.confirm", "pkg.install" };
    const char* ask[] = { "user.add", "user.setadmin", "pkg.remove", "up.install", "bk.restore", "bk.backup", "grub.write",
        "linux.own.write", "display.resolution", "system path write", "raw block device", "kill process", "change process identity",
        "terminal command", "agent command", "install Kurono OS", "mount a partition", "no.such.action", "display.", "pkg.", "" };
    const char* self[] = { "cam.set", "mic.app", "diskguard.set", "datafs.move", "store.make", "ksa.set", "askadmin.set", "user.passwd" };
    for (const char* a : free_) want(a, ASK_NEVER);
    for (const char* a : mine) want(a, ASK_OTHERS);
    for (const char* a : ask) want(a, ASK_ALWAYS);
    for (const char* a : self) want(a, ASK_SELF);
    want(nullptr, ASK_ALWAYS);
    for (const ActionRule& r : kActions) {
        if (RuleFor(r.action) != &r) { printf("BAD twice in the table: %s\n", r.action); bad++; }
        if (!r.why[0]) { printf("BAD no reason: %s\n", r.action); bad++; }
    }
    if (!SessionMayPass(0, false, false) || !SessionMayPass(1000, false, false)) { printf("BAD own session refused\n"); bad++; }
    if (SessionMayPass(65534, false, false) || SessionMayPass(1001, false, false) ||
        SessionMayPass(1000, true, false) || SessionMayPass(1000, false, true)) { printf("BAD an outsider passes\n"); bad++; }
    printf(bad ? "FAIL %d\n" : "PASS %d rows\n", bad ? bad : (int)(sizeof(kActions) / sizeof(kActions[0])));
    return bad != 0;
}
