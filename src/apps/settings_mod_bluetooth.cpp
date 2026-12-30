//  kurono os - settings module: bluetooth
//  the adapter on/off and power, a scan, the devices found or paired with
//  pair/connect/forget and the confirmation or passkey prompt. the kernel
//  kld_bt state is live from the btusb container's event lines.
#include "system_settings.h"
#include "../kernel/kld_bt.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"

using namespace SettingsUI;

static bool same(const char* a, const char* b){ while(*a && *a == *b){ a++; b++; } return *a == *b; }
static char s_code[16];
static char s_open[32];   // the device whose buttons are out

static void bt_build(){
    if(Drawing()) Graphics::RequestFrameAt(Timer::GetRealMs() + 500);
    KldBt::BtStatus st;
    KldBt::GetStatus(&st);
    Group("Bluetooth");
    bool on = st.enabled;
    if(Toggle("Bluetooth", &on, st.ready && st.local[0] ? st.local : nullptr)) KldBt::SetOn(on);
    if(!on){ EndGroup(); return; }
    if(st.error[0]) Info("Stopped", st.error, nullptr, T().danger);
    else if(!st.ready) Info("Adapter", "Waiting for one", nullptr, T().warn);
    else {
        bool pw = st.powered;
        if(Toggle("Radio", &pw, pw ? nullptr : "Off: nothing connects")) KldBt::Power(pw);
        if(Button(st.scanning ? "Looking around" : "Keyboards, mice, headphones nearby", st.scanning ? "Stop" : "Look for devices", st.scanning ? BTN_SECONDARY : BTN_PRIMARY)) KldBt::Scan(!st.scanning);
    }
    EndGroup();
    {   // a code to type: the field takes the keys when the question comes
        static int was = 0;
        if(st.prompt != was){ was = st.prompt; if(was == 2 || was == 3) EditNext(); }
    }
    if(st.prompt){
        Group("Pairing");
        char num[16]; num[0] = 0;
        if(st.prompt == 1){
            IntToStr((int)st.prompt_value, num, sizeof(num));
            Info("Confirm the code", num, "It must match the code shown on the other device", T().warn);
            static const char* const bt[2] = { "They differ", "They match" }; static const int bk[2] = { BTN_DESTRUCTIVE, BTN_PRIMARY };
            int hit = Buttons(bt, bk, 2);
            if(hit == 1) KldBt::Confirm(st.prompt_addr, true);
            if(hit == 0) KldBt::Confirm(st.prompt_addr, false);
        } else if(st.prompt == 4){
            IntToStr((int)st.prompt_value, num, sizeof(num));
            Info("Passkey", num, "Type this code on the other device", T().warn);
        } else if(st.prompt == 2){
            Info("Passkey needed", "Enter it below", "Type the code shown on the other device", T().warn);
            TextField("Passkey", s_code, (int)sizeof(s_code) - 1, "6 digits");
            if(Button("Send the passkey", "Pair", BTN_PRIMARY, nullptr)){
                unsigned v = 0;
                for(int i = 0; s_code[i] >= '0' && s_code[i] <= '9'; i++) v = v * 10u + (unsigned)(s_code[i] - '0');
                KldBt::Passkey(st.prompt_addr, v);
                s_code[0] = 0;
            }
        } else if(st.prompt == 3){
            Info("PIN needed", "Enter it below", "Type the PIN of the other device", T().warn);
            TextField("PIN", s_code, (int)sizeof(s_code) - 1, "0000");
            if(Button("Send the PIN", "Pair", BTN_PRIMARY, nullptr)){
                KldBt::Pin(st.prompt_addr, s_code);
                s_code[0] = 0;
            }
        }
        EndGroup();
    }
    // yours: a line each, the ways to handle one under the line you press. then what is around
    int mine = 0, around = 0;
    for(int i = 0; i < st.dev_count; i++) (st.devs[i].paired ? mine : around)++;
    if(mine > 0){
        Group("Your devices");
        for(int i = 0; i < st.dev_count; i++){
            const KldBt::BtDevInfo& d = st.devs[i];
            if(!d.paired) continue;
            char how[48], b[12];
            StrCpy(how, d.connected ? "Connected" : "Not connected", sizeof(how));
            if(d.battery >= 0){ IntToStr(d.battery, b, sizeof(b)); StrApp(how, ", ", sizeof(how)); StrApp(how, b, sizeof(how)); StrApp(how, "%", sizeof(how)); }
            PushId(400 + i);
            const bool open = same(s_open, d.addr);
            if(Nav(d.name[0] ? d.name : d.addr, how)) StrCpy(s_open, open ? "" : d.addr, sizeof(s_open));
            if(open){
                static const char* const t[2] = { "Forget", "Connect" }; static const int k[2] = { BTN_DESTRUCTIVE, BTN_PRIMARY };
                int hit = Buttons(t, k, d.connected ? 1 : 2);
                if(hit == 0){ KldBt::Forget(d.addr); s_open[0] = 0; }
                if(hit == 1) KldBt::Connect(d.addr);
            }
            PopId();
        }
        EndGroup();
    }
    if(around > 0 || mine <= 0){
        Group(mine > 0 ? "Nearby" : "Devices");
        if(around <= 0) Info("Devices", st.ready ? "None yet" : "They appear here once an adapter is ready");
        for(int i = 0; i < st.dev_count; i++){
            const KldBt::BtDevInfo& d = st.devs[i];
            if(d.paired) continue;
            PushId(400 + i);
            if(Button(d.name[0] ? d.name : "No name", "Pair", BTN_SECONDARY, d.addr)) KldBt::Pair(d.addr);
            PopId();
        }
        EndGroup();
    }
}

extern const SettingsModule g_bluetooth_module = {
    "bluetooth", "Bluetooth", "", nullptr, nullptr, nullptr, nullptr, bt_build
};
// end of file.
