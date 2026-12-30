// a read-only inventory of detected hardware, grouped by class. each row shows the
// device, its driver and live status.
#include <string.h>
#include "system_settings.h"
#include "../drivers/cpu_detect.h"
#include "../drivers/gpu_probe.h"
#include "../drivers/intel_gpu.h"
#include "../drivers/nvidia_gpu.h"
#include "../drivers/amd_gpu.h"
#include "../drivers/audio_server.h"
#include "../drivers/hda.h"
#include "../drivers/blockdev.h"
#include "../drivers/usb.h"
#include "../net/network.h"
#include "../linux/linux_drivers.h"
#include "../system/hw_trial.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"
#include "settings_drivers.h"   // Restart button on each driver row

using namespace SettingsUI;

static bool dstarts(const char* s, const char* p){
    if(!s || !p) return false;
    int i = 0; while(p[i]){ if(s[i] != p[i]) return false; i++; }
    return true;
}
static const LinuxDriver* find_by_prefix(const char* const* pfx, int n){
    LinuxDriver* d = LinuxDriverFramework::GetDrivers();
    int dn = LinuxDriverFramework::GetDriverCount();
    for(int i = 0; i < dn; i++){
        if(!(d[i].bound || d[i].state == LDRV_ACTIVE || d[i].state == LDRV_BOUND)) continue;
        for(int p = 0; p < n; p++) if(dstarts(d[i].name, pfx[p])) return &d[i];
    }
    return nullptr;
}
static const LinuxDriver* find_in_category(LinuxDriverCategory cat){
    LinuxDriver* d = LinuxDriverFramework::GetDrivers();
    int dn = LinuxDriverFramework::GetDriverCount();
    for(int i = 0; i < dn; i++)
        if(d[i].category == cat && (d[i].bound || d[i].state == LDRV_ACTIVE || d[i].state == LDRV_BOUND)) return &d[i];
    return nullptr;
}

static void devices_on_show(){}

static void dev(const char* name, const char* sub, const char* status, bool ok){
    Info(name && name[0] ? name : "Unknown device", status, sub, ok ? T().success : T().text3);
}

static void hw_words(const HwTrial::St& st, char* b, int mx){
    StrCpy(b, "", mx);
    if(st.guard_off) StrCpy(b, "", mx);
    else if(st.safe_boot) StrCpy(b, "Not started: safe start, Recovery or setup", mx);
    else if(st.flag_set && !st.flag_on) StrCpy(b, "Off: boot option kurono.hw is 0", mx);
    else if(!st.enabled) StrCpy(b, "", mx);
    else if(st.running) StrCpy(b, "Starting now", mx);
    else if(st.watching) StrCpy(b, "On trial until you have used the desktop a little", mx);
    else if(st.marked) StrCpy(b, "Left off: the last start did not finish", mx);
    else if(st.waiting) StrCpy(b, "Tried on a later start", mx);
    else if(st.failed){ StrCpy(b, "Failed: ", mx); StrApp(b, st.reason[0] ? st.reason : "no reason given", mx); }
    else if(st.ok) StrCpy(b, "On: ran well", mx);
    else if(!st.store_ok) StrCpy(b, "On: no mark store", mx);
    else StrCpy(b, "On: starts at boot", mx);
}

static void devices_build(){
    char a[96], b[96];
    int seq = 0;
    if(Drawing()) Graphics::RequestFrameAt(Timer::GetRealMs() + 1000);

    Group("Processor");
    {
        const char* brand = CPUDetect::GetBrandString();
        if(!(brand && brand[0])) brand = CPUDetect::GetVendorName();
        IntToStr(CPUDetect::GetCoreCount(), a, 96); StrApp(a, " cores, ", 96);
        IntToStr(CPUDetect::GetThreadCount(), b, 96); StrApp(a, b, 96); StrApp(a, " threads", 96);
        int mhz = CPUDetect::GetBaseMHz();
        if(mhz > 0){ StrApp(a, ", ", 96); IntToStr(mhz, b, 96); StrApp(a, b, 96); StrApp(a, " MHz", 96); }
        dev(brand, a, "Active", true);
        a[0] = 0;
        if(CPUDetect::HasSSE2())   StrApp(a, "SSE2 ", 96);
        if(CPUDetect::HasAVX())    StrApp(a, "AVX ", 96);
        if(CPUDetect::HasAVX2())   StrApp(a, "AVX2 ", 96);
        if(CPUDetect::HasAVX512()) StrApp(a, "AVX-512 ", 96);
        if(CPUDetect::HasAES())    StrApp(a, "AES ", 96);
        if(CPUDetect::HasRDRAND()) StrApp(a, "RDRAND ", 96);
        if(!a[0]) StrCpy(a, "Baseline x86-64", 96);
        Info("Can do", a);
    }
    EndGroup();

    Group("Graphics");
    {
        const GpuProbeResult& g = GpuProbe::GetResult();
        if(g.count <= 0) Info("Display adapter", "None found");
        for(int i = 0; i < g.count && i < GPU_PROBE_MAX; i++){
            const GpuInfo& gi = g.gpus[i];
            const char* drv = "Framebuffer";
            b[0] = 0;
            if(gi.vendor_id == GPU_VENDOR_NVIDIA && NvidiaGPU::IsDetected()){
                drv = "Kurono NVIDIA"; StrCpy(b, NvidiaGPU::GetArchName(), 96);
            } else if(gi.vendor_id == GPU_VENDOR_AMD && AmdGPU::IsAvailable()){
                drv = "Kurono AMD"; StrCpy(b, AmdGPU::GetArchName(), 96);
            } else if(gi.vendor_id == GPU_VENDOR_INTEL && IntelGPU::IsDetected()){
                drv = "Kurono Intel"; StrCpy(b, IntelGPU::GetGenName(), 96);
            }
            StrCpy(a, drv, 96);
            StrApp(a, ", ", 96);
            StrApp(a, b[0] ? b : (gi.is_igpu ? "integrated" : "discrete"), 96);
            PushId(seq++);
            dev(gi.desc[0] ? gi.desc : "Display controller", a, "Ready", true);
            PopId();
        }
    }
    EndGroup();

    Group("Audio");
    {
        AudioServer::ServerStatus st = AudioServer::GetStatus();
        const char* be = (st.backend_name && st.backend_name[0]) ? st.backend_name : "none";
        StrCpy(a, "Driver: ", 96); StrApp(a, be, 96);
        dev("Audio output", a, st.backend_ready ? "Running" : "Idle", st.backend_ready);
        if(HDAudio::IsDetected()){
            IntToStr(HDAudio::GetCodecCount(), b, 96);
            StrCpy(a, b, 96); StrApp(a, HDAudio::GetCodecCount() == 1 ? " codec" : " codecs", 96);
            dev("Intel HD Audio controller", a, "Bound", true);
        }
    }
    EndGroup();

    Group("Network");
    {
        static const char* pfx[] = { "e1000", "e100", "virtio_net", "virtio-net", "rtl", "r8169", "8139",
                                     "igb", "ixgbe", "tg3", "iwl", "ath", "rtw", "brcm", "mt76" };
        const LinuxDriver* nd = find_by_prefix(pfx, 15);
        if(!nd) nd = find_in_category(LDRV_CAT_NET);
        int ifc = Network::GetInterfaceCount();
        NetworkInterface* ifs = Network::GetInterfaces();
        bool any = false;
        for(int i = 0; ifs && i < ifc && i < NET_MAX_INTERFACES; i++){
            NetworkInterface& ni = ifs[i];
            if(ni.type == NIC_LOOPBACK) continue;
            // the stack has a wlan entry even without a radio, so list it only when there is actual
            // hardware.
            if(ni.type == NIC_WIFI && WiFi::DetectedLink() != WiFi::LINK_WIFI) continue;
            any = true;
            StrCpy(a, ni.type == NIC_WIFI ? "Wireless adapter (" : "Ethernet adapter (", 96);
            StrApp(a, ni.name[0] ? ni.name : "net", 96); StrApp(a, ")", 96);
            if(ni.type == NIC_WIFI){
                const char* chip = WiFi::WirelessChipName();
                StrCpy(b, (chip && chip[0]) ? chip : "Wireless network adapter", 96);
            } else {
                StrCpy(b, nd ? (nd->description[0] ? nd->description : nd->name) : "Kurono e1000 driver", 96);
                if(nd && nd->version[0]){ StrApp(b, " ", 96); StrApp(b, nd->version, 96); }
            }
            PushId(100 + i);
            dev(a, b, ni.state == NIC_UP ? "Up" : "Down", ni.state == NIC_UP);
            PopId();
        }
        if(!any) Info("Network adapter", "None found");
    }
    EndGroup();

    Group("Storage");
    {
        int n = BlockDev::Count(), shown = 0;
        for(int i = 0; i < n; i++){
            BlockDevice* d = BlockDev::Get(i);
            if(!d || !d->present) continue;
            StrCpy(a, d->name, 96); StrApp(a, ", ", 96);
            StrApp(a, d->driver[0] == 'n' ? "NVMe" : (d->driver[0] == 'a' ? "SATA (AHCI)" : d->driver), 96);
            PushId(200 + i);
            dev(d->model[0] ? d->model : d->name, a, "Online", true);
            PopId();
            shown++;
        }
        if(!shown) Info("Storage controller", "None found");
    }
    EndGroup();

    Group("USB and input");
    {
        if(USB::IsDetected()){
            IntToStr(USB::GetPortCount(), b, 96);
            StrCpy(a, b, 96); StrApp(a, " ports", 96);
            dev("USB host controller (xHCI)", a, "Active", true);
            int dc = USB::GetDeviceCount();
            for(int i = 0; i < dc; i++){
                const USBDeviceInfo* d = USB::GetDevice(i);
                if(!d || !d->connected) continue;
                StrCpy(a, d->manufacturer[0] ? d->manufacturer : "", 96);
                if(a[0]) StrApp(a, " ", 96);
                StrApp(a, d->product[0] ? d->product : "USB device", 96);
                StrCpy(b, USB::SpeedName(d->speed), 96); StrApp(b, ", port ", 96);
                char pn[8]; IntToStr(d->port, pn, 8); StrApp(b, pn, 96);
                PushId(300 + i);
                dev(a, b, "Connected", true);
                PopId();
            }
        }
        const LinuxDriver* id = find_in_category(LDRV_CAT_INPUT);
        dev("Keyboard", id ? (id->description[0] ? id->description : id->name) : "PS/2 keyboard (i8042)", "Ready", true);
        dev("Pointer", "PS/2 mouse (i8042)", "Ready", true);
    }
    EndGroup();

    Group("Drivers", "Restart a driver now. A new driver image or taking a device from another driver still goes through its own question.");
    {
        int dn = SettingsDrivers::Count();
        for(int i = 0; i < dn; i++){
            char pl[24], fam[24], dev[48], stt[24], rsn[128], label[64], sub[200];
            bool can = false;
            if(!SettingsDrivers::Info(i, pl, sizeof(pl), fam, sizeof(fam), dev, sizeof(dev),
                                      stt, sizeof(stt), rsn, sizeof(rsn), &can)) continue;
            StrCpy(label, pl, 64);
            if(fam[0] && strcmp(fam, pl) != 0){ StrApp(label, " (", 64); StrApp(label, fam, 64); StrApp(label, ")", 64); }
            StrCpy(sub, stt, sizeof(sub));
            if(rsn[0]){ StrApp(sub, ": ", sizeof(sub)); StrApp(sub, rsn, sizeof(sub)); }
            PushId(700 + i);
            if(Button(label, "Restart", BTN_SECONDARY, sub)) SettingsDrivers::Restart(fam);
            PopId();
        }
        if(SettingsDrivers::LastStatus() >= 0 && !SettingsDrivers::Busy()){
            char m[256]; SettingsDrivers::LastMessage(m, sizeof(m));
            if(m[0]) Note(m);
        }
    }
    EndGroup();

    Group("New drivers", "Linux drivers in a container of their own. One that does not finish its start is left off the next time.");
    for(int i = 0; i < HwTrial::Count(); i++){
        const char* nm = HwTrial::NameAt(i);
        HwTrial::St st;
        if(!HwTrial::GetState(nm, &st)) continue;
        char human[64]; StrCpy(human, HwTrial::HumanName(i), 64);
        if(human[0] >= 'a' && human[0] <= 'z') human[0] = (char)(human[0] - 32);
        hw_words(st, b, 96);
        bool left = st.marked && !st.running && !st.watching;   // the mark of an earlier start
        bool sw = st.enabled && !left;
        PushId(500 + i);
        if(Toggle(human, &sw, b[0] ? b : nullptr)){ HwTrial::SetEnabled(nm, sw); Graphics::MarkUIDirty(); }
        if((left || st.failed || st.waiting) && Button("Forget the failed start", "Try again")){ HwTrial::Reset(nm); Graphics::MarkUIDirty(); }
        PopId();
    }
    EndGroup();
}

extern const SettingsModule g_devices_module = {
    "devices", "Devices", "", devices_on_show, nullptr, nullptr, nullptr, devices_build
};
// end of file.
