// kurono.wiauto=<connect|rejoin|wrongpw|wired|packmissing|nofw|kill3>:
// drives the kernel's wi-fi picker against the hwsim auto-start service and
// prints one [wiauto] verdict line. nothing here runs without the flag.

#include "kld_wifi_auto.h"
#include "kld_broker.h"
#include "../drivers/e1000.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../fs/kvfs.h"
#include "../fs/persist.h"
#include "../net/network.h"
#include "../net/dhcp.h"
#include "../net/tcpip.h"   // gateway probe in the stall test
#include "../shell/shell.h"   // headless curl download in the standby test
#include "../proc/scheduler.h"
#include "../ui/notification.h"

namespace WifiAuto {
namespace {

char g_mode[24];
char g_port[8];
bool g_wanted;

const char* kWpa = "kurono-hwsim-wpa2";
const char* kPsk = "kurono-hwsim-psk";

bool seq(const char* a, const char* b)
{
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

bool has(const char* hay, const char* needle)
{
    if (!hay || !needle) return false;
    for (int i = 0; hay[i]; i++) {
        int k = 0;
        while (needle[k] && hay[i + k] == needle[k]) k++;
        if (!needle[k]) return true;
    }
    return false;
}

bool state_word(const char* want)
{
    char st[96];
    int n = KVFS::ReadFile("/system/run/kld/wifi_state", st, sizeof(st) - 1);
    if (n <= 0) return false;
    st[n] = 0;
    return has(st, want);
}

void logv(const char* mode, const char* verdict)
{
    SerialLogger::Log("[wiauto] ");
    SerialLogger::Log(mode);
    SerialLogger::Log(" ");
    SerialLogger::Log(verdict);
    SerialLogger::Log("\r\n");
}

bool history_has(const char* needle, char* out, int cap)
{
    int n = NotificationManager::HistoryCount();
    for (int i = 0; i < n; i++) {
        NotificationManager::Record r;
        if (!NotificationManager::HistoryGet(i, &r)) continue;
        if (has(r.title, needle) || has(r.body, needle)) {
            if (out && cap > 0) {
                int k = 0;
                while (r.body[k] && k < cap - 1) { out[k] = r.body[k]; k++; }
                out[k] = 0;
            }
            return true;
        }
    }
    return false;
}

// tick the picker ourselves too: the network process may be starved while a
// container owns a cpu under the cooperative schedule.
bool wait_wifi_connected(int secs, const char* want = kWpa)
{
    for (int i = 0; i < secs * 5; i++) {
        WiFi::Tick();
        if (WiFi::GetState() == WIFI_CONNECTED) {
            WiFiNetwork* n = WiFi::GetConnectedNetwork();
            if (n && seq(n->ssid, want)) return true;
        }
        Scheduler::SleepMs(200);
    }
    return false;
}

bool run_curl(const char* path, const char* must, char* out, int cap)
{
    static char cmd[160];
    int n = 0;
    const char* pre = "curl http://10.0.2.2:";
    for (const char* q = pre; *q && n < (int)sizeof(cmd) - 20; q++) cmd[n++] = *q;
    for (const char* q = g_port; *q && n < (int)sizeof(cmd) - 10; q++) cmd[n++] = *q;
    for (const char* q = path; *q && n < (int)sizeof(cmd) - 2; q++) cmd[n++] = *q;
    cmd[n] = 0;
    if (out && cap > 0) out[0] = 0;
    int r = KuronoShell::Execute(cmd, out, cap - 1);
    if (r < 0) return false;
    if (r >= cap) r = cap - 1;
    if (out) out[r] = 0;
    return has(out, must);
}

static bool arp_same(const uint8_t a[6], const uint8_t b[6])
{
    for (int i = 0; i < 6; i++) if (a[i] != b[i]) return false;
    return true;
}

bool wait_scan_ready(int secs)
{
    for (int i = 0; i < secs * 4; i++) {
        WiFi::Tick();
        if (WiFi::GetNetworkCount() > 0) {
            WiFiNetwork* nets = WiFi::GetNetworks();
            for (int k = 0; k < WiFi::GetNetworkCount(); k++)
                if (seq(nets[k].ssid, kWpa)) return true;
        }
        if (i % 4 == 0) WiFi::Scan();
        Scheduler::SleepMs(250);
    }
    return false;
}

void mode_connect()
{
    if (!WiFi::KldBridge()) { logv("connect", "FAIL not KLD-owned"); return; }
    if (!wait_scan_ready(60)) { logv("connect", "FAIL network not found"); return; }
    if (!WiFi::Connect(kWpa, kPsk)) { logv("connect", "FAIL Connect refused"); return; }
    if (!wait_wifi_connected(60)) { logv("connect", "FAIL did not connect"); return; }
    bool attached = false;
    for (int i = 0; i < 50 && !attached; i++) {
        attached = KldNet::Attached();
        if (!attached) Scheduler::SleepMs(200);
    }
    bool saved = PersistStore::Available() ? PersistStore::SaveTree() : false;
    SerialLogger::Log("[wiauto] connect PASS ssid=");
    SerialLogger::Log(kWpa);
    SerialLogger::Log(attached ? " kldnet=1" : " kldnet=0");
    SerialLogger::Log(PersistStore::Available() ? (saved ? " saved=1" : " saved=0") : " saved=na");
    SerialLogger::Log("\r\n");
}

void mode_rejoin()
{
    if (!wait_wifi_connected(90)) { logv("rejoin", "FAIL did not rejoin"); return; }
    SerialLogger::Log("[wiauto] rejoin PASS ssid=");
    SerialLogger::Log(kWpa);
    SerialLogger::Log(WiFi::KldBridge() ? " kldbridge=1" : " kldbridge=0");
    SerialLogger::Log(KldNet::Attached() ? " kldnet=1" : " kldnet=0");
    SerialLogger::Log("\r\n");
}

// kurono.wiauto=stall joins and then makes the link stuck three ways: a card
// restart that returns nothing, a silent stall, or one only a driver restart clears.
// recovery must leave an idle healthy link alone.
void stall_send()
{
    if (!TCPStack::GetGateway()) TCPStack::SetGateway(TCPStack::MakeIP(10, 0, 2, 2));
    TCPStack::ProbeGateway();
}

bool stall_traffic_back(int secs)
{
    // back means: connected, not repairing, and frames arriving.
    uint32_t rx0 = KldNet::RxCount();
    for (int i = 0; i < secs * 4; i++) {
        WiFi::Tick();
        if (WiFi::GetState() == WIFI_CONNECTED && !WiFi::Recovering() && KldNet::RxCount() > rx0 + 3)
            return true;
        stall_send();
        Scheduler::SleepMs(250);
    }
    return false;
}

void mode_stall()
{
    // the open network: the simulated ap's arp frames (hwsim.arp=1) are what
    // the station receives there.
    static const char* kAir = "kurono-hwsim";
    if (!WiFi::KldBridge()) { logv("stall", "FAIL not KLD-owned"); return; }
    if (!wait_scan_ready(60)) { logv("stall", "FAIL network not found"); return; }
    if (!WiFi::Connect(kAir, "")) { logv("stall", "FAIL Connect refused"); return; }
    if (!wait_wifi_connected(60, kAir)) { logv("stall", "FAIL did not connect"); return; }
    if (!stall_traffic_back(30)) { logv("stall", "FAIL no traffic on the fresh link"); return; }
    static const char* const kCmd[] = { "stick\n", "stickquiet\n", "stickhard\n" };
    static const char* const kName[] = { "restart-notice", "silent", "needs-driver-restart" };
    for (int round = 0; round < 3; round++) {
        // the earlier repair ages out of the escalation window, as after a
        // good while of normal use.
        WiFi::Connect(kAir, "");
        if (!wait_wifi_connected(60, kAir) || !stall_traffic_back(30)) { logv("stall", "FAIL could not rejoin between rounds"); return; }
        uint32_t t0 = Timer::GetRealMs();
        uint32_t len = 0;
        while (kCmd[round][len]) len++;
        KVFS::WriteFile("/system/run/kld/wifi_ctl", kCmd[round], len);
        bool noticed = false;
        for (int i = 0; i < 200 && !noticed; i++) {
            WiFi::Tick();
            noticed = WiFi::Recovering();
            stall_send();
            if (!noticed) Scheduler::SleepMs(250);
        }
        uint32_t t1 = Timer::GetRealMs();
        bool shown = noticed && WiFi::GetState() == WIFI_CONNECTING;
        bool back = noticed && stall_traffic_back(150);
        SerialLogger::Log("[wiauto] stall round=");
        SerialLogger::Log(kName[round]);
        SerialLogger::Log(noticed ? " noticed_ms=" : " NOT noticed ms=");
        SerialLogger::LogDec((int)(t1 - t0));
        SerialLogger::Log(shown ? " shown=connecting" : " shown=connected");
        SerialLogger::Log(back ? " back_ms=" : " NOT back ms=");
        SerialLogger::LogDec((int)(Timer::GetRealMs() - t0));
        SerialLogger::Log("\r\n");
        if (!back || !shown) { logv("stall", "FAIL round"); return; }
    }
    // idle: the radio hears nothing, but with almost nothing to send the link
    // is left alone.
    WiFi::Connect(kAir, "");
    if (!wait_wifi_connected(60, kAir) || !stall_traffic_back(30)) { logv("stall", "FAIL could not rejoin for the idle round"); return; }
    KVFS::WriteFile("/system/run/kld/wifi_ctl", "stickquiet\n", 11);
    Scheduler::SleepMs(500);
    uint32_t idle_tx = KldNet::TxCount();
    bool touched = false;
    for (int i = 0; i < 80 && !touched; i++) {
        WiFi::Tick();
        touched = WiFi::Recovering();
        Scheduler::SleepMs(250);
    }
    uint32_t sent = KldNet::TxCount() - idle_tx;
    SerialLogger::Log("[wiauto] stall round=idle sent=");
    SerialLogger::LogDec((int)sent);
    SerialLogger::Log(touched ? " repaired\r\n" : " left alone\r\n");
    if (touched && sent < 10u) { logv("stall", "FAIL idle link was touched"); return; }
    logv("stall", "PASS");
}

void svc_cmd(const char* c)
{
    uint32_t n = 0;
    while (c[n]) n++;
    KVFS::WriteFile("/system/run/kld/wifi_ctl", c, n);
}

// kurono.wiauto=heal: runs every step that ended wi-fi, one after the other, until a person
// fixes it by hand. Nothing calls Connect in between.
bool heal_down(int secs)
{
    for (int i = 0; i < secs * 10; i++) {
        WiFi::Tick();
        if (WiFi::GetState() != WIFI_CONNECTED) return true;
        Scheduler::SleepMs(100);
    }
    return false;
}

void mode_heal()
{
    struct Step { const char* name; const char* before; const char* cmd; int down_s, up_s; };
    static const Step kStep[] = {
        { "router-sends-away",  nullptr,        "test-kick",  15,  40 },
        { "renewal-unanswered", "test-deaf",    "test-rekey", 15,  40 },
        { "joins-fail-4-times", "test-busy",    "test-kick",  15, 120 },
        { "one-bad-handshake",  "test-auth",    "test-kick",  15,  60 },
        { "card-said-no-file",  nullptr,        "test-oldfw", 15,  90 },
        { "card-did-not-start", nullptr,        "test-card",  15,  90 },
        { "driver-stops",       nullptr,        "test-die",   15,  90 },
        { "driver-stops-again", nullptr,        "test-die",   15,  90 },
        { "driver-stops-3rd",   nullptr,        "test-die",   15,  90 },
        { "driver-stops-4th",   nullptr,        "test-die",   15, 120 },
    };
    if (!WiFi::KldBridge()) { logv("heal", "FAIL not KLD-owned"); return; }
    if (!wait_scan_ready(60)) { logv("heal", "FAIL network not found"); return; }
    if (!WiFi::Connect(kWpa, kPsk)) { logv("heal", "FAIL Connect refused"); return; }
    if (!wait_wifi_connected(60)) { logv("heal", "FAIL did not connect"); return; }

    // the router renews its group key: the client must answer, or it is sent away after 4 s
    svc_cmd("test-rekey");
    bool kept = !heal_down(8);
    SerialLogger::Log("[wiauto] heal step=key-renewal ");
    SerialLogger::Log(kept ? "ok\r\n" : "BAD the link was lost\r\n");
    int bad = kept ? 0 : 1;
    if (!wait_wifi_connected(60)) { logv("heal", "FAIL no link after the key renewal"); return; }

    for (const Step& s : kStep) {
        if (s.before) { svc_cmd(s.before); Scheduler::SleepMs(700); }
        svc_cmd(s.cmd);
        bool down = heal_down(s.down_s);
        uint32_t t0 = Timer::GetRealMs();
        bool up = down && wait_wifi_connected(s.up_s);
        SerialLogger::Log("[wiauto] heal step=");
        SerialLogger::Log(s.name);
        SerialLogger::Log(!down ? " BAD never went down" : up ? " ok back_ms=" : " BAD not back, ms=");
        if (down) SerialLogger::LogDec((int)(Timer::GetRealMs() - t0));
        SerialLogger::Log(WiFi::FirmwareMissing() ? " says=firmware-missing\r\n" : "\r\n");
        if (!up || WiFi::FirmwareMissing()) { bad++; break; }
        for (int i = 0; i < 15; i++) { WiFi::Tick(); Scheduler::SleepMs(100); }
    }
    if (!bad) {
        // a wrong password typed for a network that worked: the old one is back
        WiFi::Connect(kWpa, "wrong-password-000");
        bool down = heal_down(5);
        bool up = down && wait_wifi_connected(90);
        SerialLogger::Log("[wiauto] heal step=typo-in-password ");
        SerialLogger::Log(up ? "ok\r\n" : "BAD not back\r\n");
        if (!up) bad++;
        // left by hand: it stays away
        WiFi::Disconnect();
        bool away = true;
        for (int i = 0; i < 150 && away; i++) { WiFi::Tick(); away = WiFi::GetState() == WIFI_DISCONNECTED; Scheduler::SleepMs(100); }
        SerialLogger::Log("[wiauto] heal step=left-by-hand ");
        SerialLogger::Log(away ? "ok\r\n" : "BAD joined again\r\n");
        if (!away) bad++;
        // off and on: back by itself
        WiFi::Disable();
        Scheduler::SleepMs(1500);
        WiFi::Enable();
        bool on = wait_wifi_connected(60);
        SerialLogger::Log("[wiauto] heal step=off-and-on ");
        SerialLogger::Log(on ? "ok\r\n" : "BAD not back\r\n");
        if (!on) bad++;
    }
    logv("heal", bad ? "FAIL" : "PASS");
}

// kurono.wiauto=torture: a bad router and a bad card, an hour of trouble in some minutes. the
// verdict per step is here, what was logged about each one is judged in t_wifitorture.py.
void mode_torture()
{
    struct Step { const char* name; const char* before; const char* cmd; int down_s, up_s; };
    static const Step kStep[] = {
        { "router-answers-late",    "test-late",   "test-kick",       15,  40 },
        { "wpa3-twin-on-6ghz",      "test-six",    "test-kick",       15,  60 },
        { "router-full",            "test-full",   "test-kick",       15,  60 },
        { "router-without-message", "test-mute",   "test-kick",       15,  90 },
        { "router-does-not-hear",   "test-noauth", "test-kick",       15,  90 },
        { "router-moves-channel",   nullptr,       "test-move",       30,  90 },
        { "router-away-90s",        nullptr,       "test-away",       30, 160 },
        { "interface-closed",       nullptr,       "test-ifdown",     15,  60 },
        { "radio-switch-20s",       nullptr,       "test-switch-off", 15,  90 },
        { "driver-locked-up",       nullptr,       "test-lockup",    130, 120 },
    };
    if (!WiFi::KldBridge()) { logv("torture", "FAIL not KLD-owned"); return; }
    if (!wait_scan_ready(60)) { logv("torture", "FAIL network not found"); return; }
    if (!WiFi::Connect(kWpa, kPsk)) { logv("torture", "FAIL Connect refused"); return; }
    if (!wait_wifi_connected(60)) { logv("torture", "FAIL did not connect"); return; }
    int bad = 0;
    // kurono.wiauto=torture:4 does the step with that number 25 times, to hunt a rare fault
    const int only = g_mode[7] == ':' ? g_mode[8] - '0' : -1;
    const int steps = (int)(sizeof(kStep) / sizeof(kStep[0]));
    for (int at = 0; at < (only >= 0 ? 25 : steps); at++) {
        const Step& s = kStep[only >= 0 && only < steps ? only : at % steps];
        SerialLogger::Log("[wiauto] torture begin="); SerialLogger::Log(s.name); SerialLogger::Log("\r\n");
        if (s.before) { svc_cmd(s.before); Scheduler::SleepMs(700); }
        svc_cmd(s.cmd);
        bool down = heal_down(s.down_s);
        uint32_t t0 = Timer::GetRealMs();
        bool up = down && wait_wifi_connected(s.up_s);
        SerialLogger::Log("[wiauto] torture step=");
        SerialLogger::Log(s.name);
        SerialLogger::Log(!down ? " BAD never went down" : up ? " ok back_ms=" : " BAD not back, ms=");
        if (down) SerialLogger::LogDec((int)(Timer::GetRealMs() - t0));
        SerialLogger::Log("\r\n");
        if (!up) {
            bad++;
            WiFi::Connect(kWpa, kPsk);       // the same call a person would make by hand
            bool hand = wait_wifi_connected(60);
            SerialLogger::Log(hand ? "[wiauto] torture back by hand\r\n" : "[wiauto] torture not back by hand either\r\n");
            if (!hand) { WiFi::Tick(); logv("torture", "FAIL wi-fi is dead"); return; }
        }
        for (int i = 0; i < 20; i++) { WiFi::Tick(); Scheduler::SleepMs(100); }
    }
    // the group key changes every 3 s: 20 hours of it. no drop allowed
    int lost = 0;
    for (int i = 0; i < 20; i++) { svc_cmd("test-rekey"); if (heal_down(3)) { lost++; wait_wifi_connected(40); } }
    SerialLogger::Log("[wiauto] torture step=20-key-renewals "); SerialLogger::Log(lost ? "BAD drops=" : "ok drops=");
    SerialLogger::LogDec(lost); SerialLogger::Log("\r\n");
    if (lost) bad++;
    // sent away again and again
    int back = 0; uint32_t worst = 0;
    for (int i = 0; i < 20; i++) {
        svc_cmd("test-kick");
        if (!heal_down(15)) continue;
        uint32_t t0 = Timer::GetRealMs();
        if (!wait_wifi_connected(90)) break;
        back++;
        if (Timer::GetRealMs() - t0 > worst) worst = Timer::GetRealMs() - t0;
        for (int k = 0; k < 10; k++) { WiFi::Tick(); Scheduler::SleepMs(100); }
    }
    SerialLogger::Log("[wiauto] torture step=sent-away-20-times "); SerialLogger::Log(back == 20 ? "ok back=" : "BAD back=");
    SerialLogger::LogDec(back); SerialLogger::Log(" worst_ms="); SerialLogger::LogDec((int)worst); SerialLogger::Log("\r\n");
    if (back != 20) bad++;
    logv("torture", bad ? "FAIL" : "PASS");
}

void mode_wrongpw()
{
    if (!wait_scan_ready(60)) { logv("wrongpw", "FAIL network not found"); return; }
    if (!WiFi::Connect(kWpa, "wrong-password-000")) {
        logv("wrongpw", "FAIL Connect refused");
        return;
    }
    char note[96];
    note[0] = 0;
    bool got = false;
    for (int i = 0; i < 90 * 5 && !got; i++) {
        WiFi::Tick();
        got = history_has("Wrong password", note, sizeof(note));
        if (!got) Scheduler::SleepMs(200);
    }
    bool auth = state_word("failed\tauth");
    if (!got || !auth || WiFi::GetState() != WIFI_DISCONNECTED) {
        SerialLogger::Log("[wiauto] wrongpw FAIL notice=");
        SerialLogger::Log(got ? "1" : "0");
        SerialLogger::Log(" auth=");
        SerialLogger::Log(auth ? "1" : "0");
        SerialLogger::Log(" state=");
        SerialLogger::Log(WiFi::StateString());
        SerialLogger::Log("\r\n");
        return;
    }
    SerialLogger::Log("[wiauto] wrongpw PASS state=disconnected auth=1 notice=");
    SerialLogger::Log(note);
    SerialLogger::Log("\r\n");
}

void mode_nofw()
{
    char note[96];
    note[0] = 0;
    bool got = false;
    for (int i = 0; i < 60 * 5 && !got; i++) {
        WiFi::Tick();
        got = WiFi::FirmwareMissing() && history_has("Firmware is missing", note, sizeof(note));
        if (!got) Scheduler::SleepMs(200);
    }
    if (!got) {
        logv("nofw", "FAIL missing-firmware notice not seen");
        return;
    }
    SerialLogger::Log("[wiauto] nofw PASS fwmissing=1 state=");
    SerialLogger::Log(WiFi::StateString());
    SerialLogger::Log(" notice=");
    SerialLogger::Log(note);
    SerialLogger::Log("\r\n");
}

void mode_packmissing()
{
    Scheduler::SleepMs(8000);
    bool attached = KldNet::Attached();
    bool kld = WiFi::KldBridge();
    bool wired = E1000::IsDetected() && E1000::IsLinkUp();
    SerialLogger::Log("[wiauto] packmissing ");
    SerialLogger::Log((!attached && !kld && wired) ? "PASS" : "FAIL");
    SerialLogger::Log(attached ? " kldnet=1" : " kldnet=0");
    SerialLogger::Log(kld ? " kldbridge=1" : " kldbridge=0");
    SerialLogger::Log(wired ? " wired=1" : " wired=0");
    SerialLogger::Log("\r\n");
}

void mode_wired()
{
    if (!wait_wifi_connected(90)) { logv("wired", "FAIL wifi did not join"); return; }
    bool ready = false;
    for (int i = 0; i < 100 && !ready; i++) {
        WiFi::Tick();
        ready = KldNet::Attached() && KldNet::LinkUp() &&
                E1000::IsDetected() && E1000::NativeLink() && !E1000::UseKld();
        if (!ready) Scheduler::SleepMs(200);
    }
    if (!ready) { logv("wired", "FAIL cable path not preferred"); return; }
    SerialLogger::Log("[wiauto] wired marker=ready cable=preferred backend=native\r\n");
    bool took = false;
    for (int i = 0; i < 200 && !took; i++) {
        WiFi::Tick();
        took = E1000::UseKld() && E1000::IsLinkUp() && !E1000::NativeLink();
        if (!took) Scheduler::SleepMs(100);
    }
    if (!took) { logv("wired", "FAIL wifi did not take over"); return; }
    SerialLogger::Log("[wiauto] wired marker=wifi cable=out backend=kld\r\n");
    bool back = false;
    for (int i = 0; i < 200 && !back; i++) {
        WiFi::Tick();
        back = !E1000::UseKld() && E1000::NativeLink() && E1000::IsLinkUp();
        if (!back) Scheduler::SleepMs(100);
    }
    if (!back) { logv("wired", "FAIL cable did not take over again"); return; }
    logv("wired", "PASS cable=preferred wifi=takes-over cable-back=native");
}

void mode_wiredonly()
{
    // let the KLD container attempt or crash before proving wired independently
    Scheduler::SleepMs(10000);
    bool ready = false;
    for (int i = 0; i < 200; i++) {
        Network::RefreshLink();
        Dhcp::Tick();
        WiFi::Tick();
        ready = Dhcp::IsBound() && E1000::NativeLink() && !E1000::UseKld() &&
                E1000::IsDetected() && E1000::IsLinkUp();
        if (ready) break;
        Scheduler::SleepMs(100);
    }
    if (!ready) { logv("wiredonly", "FAIL native wired dhcp/link"); return; }
    static char out[2048];
    if (!run_curl("/hello.txt", "hello", out, sizeof(out))) {
        logv("wiredonly", "FAIL cable download");
        return;
    }
    SerialLogger::Log("[wiauto] wiredonly PASS wired=1 dhcp=1 curl=1 kldbridge=");
    SerialLogger::Log(WiFi::KldBridge() ? "1" : "0");
    SerialLogger::Log(" kldnet=");
    SerialLogger::Log(KldNet::Attached() ? "1" : "0");
    SerialLogger::Log("\r\n");
}

void mode_standby()
{
    if (!WiFi::KldBridge()) { logv("standby", "FAIL not KLD-owned"); return; }
    if (!wait_scan_ready(60)) { logv("standby", "FAIL network not found"); return; }
    if (!WiFi::Connect("kurono-hwsim", "")) { logv("standby", "FAIL open Connect refused"); return; }
    if (!wait_wifi_connected(60, "kurono-hwsim")) { logv("standby", "FAIL open network did not connect"); return; }
    for (int i = 0; i < 100 && !KldNet::Attached(); i++) Scheduler::SleepMs(100);
    if (!KldNet::Attached()) { logv("standby", "FAIL kld bridge not attached"); return; }
    for (int i = 0; i < 100 && !E1000::NativeLink(); i++) Scheduler::SleepMs(100);
    if (!E1000::NativeLink() || E1000::UseKld()) { logv("standby", "FAIL cable not preferred"); return; }

    static char out[2048];
    if (!run_curl("/hello.txt", "hello", out, sizeof(out))) {
        logv("standby", "FAIL initial cable download");
        return;
    }
    IPv4Address gw = Network::MakeIP(10, 0, 2, 2);
    MACAddress* gw_mac = Network::ARPLookup(gw);
    if (!gw_mac) { logv("standby", "FAIL gateway arp not learned"); return; }
    uint8_t keep[6];
    for (int i = 0; i < 6; i++) keep[i] = gw_mac->bytes[i];

    // same-subnet ARP traffic from the simulated AP must be dropped while the
    // native wired link owns eth0; the cable download must stay intact.
    Scheduler::SleepMs(1500);
    WiFi::Tick();
    MACAddress* after = Network::ARPLookup(gw);
    if (!after || !arp_same(keep, after->bytes)) {
        logv("standby", "FAIL wifi arp overwrote the gateway while cable active");
        return;
    }
    for (int k = 0; k < 3; k++) {
        if (!run_curl("/big.bin", "KLD-STANDBY-DOWNLOAD-OK", out, sizeof(out))) {
            logv("standby", "FAIL cable download during wifi ARP traffic");
            return;
        }
    }
    SerialLogger::Log("[wiauto] standby marker=ready cable=preferred backend=native arp=kept\r\n");

    uint32_t ktx0 = KldNet::TxCount();
    uint32_t ntx0 = E1000::GetTxCount();
    bool took = false;
    for (int i = 0; i < 600; i++) {
        Network::RefreshLink();
        Dhcp::Tick();
        WiFi::Tick();
        took = E1000::UseKld() && E1000::IsLinkUp() && !E1000::NativeLink();
        if (took && KldNet::TxCount() > ktx0) break;
        Scheduler::SleepMs(100);
    }
    if (!took || KldNet::TxCount() <= ktx0) {
        logv("standby", "FAIL traffic did not move to wifi");
        return;
    }
    SerialLogger::Log("[wiauto] standby marker=wifi cable=out backend=kld kldtx=");
    SerialLogger::LogDec((int)(KldNet::TxCount() - ktx0));
    SerialLogger::Log("\r\n");

    bool back = false;
    for (int i = 0; i < 600; i++) {
        Network::RefreshLink();
        Dhcp::Tick();
        WiFi::Tick();
        back = !E1000::UseKld() && E1000::NativeLink() && E1000::IsLinkUp();
        if (back && E1000::GetTxCount() > ntx0) break;
        Scheduler::SleepMs(100);
    }
    if (!back || E1000::GetTxCount() <= ntx0) {
        logv("standby", "FAIL traffic did not return to the cable");
        return;
    }
    if (!run_curl("/hello.txt", "hello", out, sizeof(out))) {
        logv("standby", "FAIL cable download after return");
        return;
    }
    MACAddress* fin = Network::ARPLookup(gw);
    if (!fin || !arp_same(keep, fin->bytes)) {
        logv("standby", "FAIL gateway arp changed after return");
        return;
    }
    SerialLogger::Log("[wiauto] standby PASS cable=native wifi=takeover cable-back=native arp=kept natttx=");
    SerialLogger::LogDec((int)(E1000::GetTxCount() - ntx0));
    SerialLogger::Log("\r\n");
}

void mode_kill3()
{
    char note[96];
    note[0] = 0;
    bool got = false;
    for (int i = 0; i < 150 * 5 && !got; i++) {
        WiFi::Tick();
        got = history_has("stopped 3 times", note, sizeof(note));
        if (!got) Scheduler::SleepMs(200);
    }
    if (!got) { logv("kill3", "FAIL no give-up notification"); return; }
    Scheduler::SleepMs(1500);
    bool off = WiFi::GetState() == WIFI_DISCONNECTED;
    uint32_t t0 = Timer::GetRealMs();
    Scheduler::SleepMs(300);
    bool alive = Timer::GetRealMs() > t0;
    SerialLogger::Log("[wiauto] kill3 ");
    SerialLogger::Log((off && alive) ? "PASS" : "FAIL");
    SerialLogger::Log(off ? " state=disconnected" : " state=connected");
    SerialLogger::Log(alive ? " desktop=alive" : " desktop=stalled");
    SerialLogger::Log(" notice=");
    SerialLogger::Log(note);
    SerialLogger::Log("\r\n");
}

}  // namespace

void BootInit(const char* cmdline)
{
    g_mode[0] = 0;
    g_wanted = false;
    for (int i = 0; i < 7; i++) g_port[i] = 0;
    g_port[0] = '8'; g_port[1] = '0'; g_port[2] = '0'; g_port[3] = '0';
    if (!cmdline) return;
    const char* port_pre = "kurono.wiauto.port=";
    for (const char* p = cmdline; p && *p; p++) {
        if (p != cmdline && p[-1] != ' ' && p[-1] != '\t') continue;
        int k = 0;
        while (port_pre[k] && p[k] == port_pre[k]) k++;
        if (!port_pre[k]) {
            const char* v = p + k;
            int n = 0;
            while (v[n] && v[n] != ' ' && v[n] != '\t' && n < (int)sizeof(g_port) - 1) {
                g_port[n] = v[n];
                n++;
            }
            g_port[n] = 0;
            break;
        }
    }
    const char* pre = "kurono.wiauto=";
    for (const char* p = cmdline; p && *p; p++) {
        if (p != cmdline && p[-1] != ' ' && p[-1] != '\t') continue;
        int k = 0;
        while (pre[k] && p[k] == pre[k]) k++;
        if (!pre[k]) {
            const char* v = p + k;
            int n = 0;
            while (v[n] && v[n] != ' ' && v[n] != '\t' && n < (int)sizeof(g_mode) - 1) {
                g_mode[n] = v[n];
                n++;
            }
            g_mode[n] = 0;
            g_wanted = n > 0;
            break;
        }
    }
}

bool Wanted() { return g_wanted; }

[[noreturn]] void Entry()
{
    Scheduler::SleepMs(5000);
    if (seq(g_mode, "connect")) mode_connect();
    else if (seq(g_mode, "rejoin")) mode_rejoin();
    else if (seq(g_mode, "wrongpw")) mode_wrongpw();
    else if (seq(g_mode, "nofw")) mode_nofw();
    else if (seq(g_mode, "packmissing")) mode_packmissing();
    else if (seq(g_mode, "wired")) mode_wired();
    else if (seq(g_mode, "standby")) mode_standby();
    else if (seq(g_mode, "wiredonly")) mode_wiredonly();
    else if (seq(g_mode, "kill3")) mode_kill3();
    else if (seq(g_mode, "stall")) mode_stall();
    else if (seq(g_mode, "heal")) mode_heal();
    else if (g_mode[0] == 't' && g_mode[1] == 'o' && g_mode[2] == 'r') mode_torture();
    else {
        SerialLogger::Log("[wiauto] unknown mode ");
        SerialLogger::Log(g_mode);
        SerialLogger::Log("\r\n");
    }
    for (;;) Scheduler::SleepMs(60000);
}

}  // namespace WifiAuto
