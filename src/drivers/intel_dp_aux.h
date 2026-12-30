#pragma once
#include "../kernel/types.h"

// stage 1 reads dpcd, sink count and edid on display version 14, but only on a
// port with a powered, owned phy and live hotplug. kurono.igpu.aux=0 skips it.
namespace IntelDpAux {

// lines go to the serial log and are appended to out (when non-null).
// returns the number of bytes written to out.
int Run(char* out, int maxo);
// kurono.igpu.tclegacy=1 also connects, reads and releases a type-c port whose only
// live hotplug is the legacy one, writing that port's port_buf_ctl1 for the read.
void SetTcLegacyProbe(bool on);

// with kurono.igpu.legacytc=1, a type-c port in legacy mode is connected and a dp
// sink with an edid stays connected for stage 2. anything else is released.
void SetLegacyTc(bool on);
bool LegacyTcEnabled();
// connect tc (1..4) in legacy mode now; true when this module holds it
// connected (also when it already did). false leaves the port as found.
bool LegacyTcConnect(int tc);
// true while this module holds tc connected
bool LegacyTcHeld(int tc);
// undo LegacyTcConnect (xelpdp_tc_phy_disconnect for legacy): ownership off,
// tcss power off, then the tc-cold block. no-op when not held. why goes in
// the log line.
void LegacyTcRelease(int tc, const char* why);
void LegacyTcReleaseAll(const char* why);

// stage 2 api, used only by intel_modeset.cpp. Run itself still never
// sends a native aux write; these calls do (dpcd 0x100.., 0x600, 0xf0000..
// during link training), on type-c ports 1..4 only.

// the type-c sink the last Run read: effective dpcd caps (0x2200 when the
// extended field was present), sink count, raw edid (0 len if none).
// false when the last Run did not get the port's dpcd.
struct SinkInfo {
    uint8_t dpcd[16];
    uint8_t sink_count;
    int edid_len;
    const uint8_t* edid;
    bool legacy;            // read on a type-c port in legacy mode (no dp-alt / tbt hotplug)
};
bool LastSink(int tc, SinkInfo* out);

// start a bounded aux session on a type-c port: resets the transfer count
// and sets a wall-time budget, like the per-port budget of Run.
bool BeginSession(int tc, uint32_t budget_us, int max_xfers);
// native dpcd access, drm_dp_dpcd_access retry rules. return n or < 0.
int DpcdRead(int tc, uint32_t addr, uint8_t* buf, int n);
int DpcdWrite(int tc, uint32_t addr, const uint8_t* buf, int n);
// set or clear the port's aux power request (xelpdp_aux_power_well_*);
// on type-c this also blocks tc-cold while set. was_on reports the bit
// before the call. false when the channel stays busy.
bool AuxPower(int tc, bool on, bool* was_on);
const char* ErrName(int e);

// the internal panel (edp, port a): native dpcd read / write of up to 16
// bytes, for the aux brightness interface (system/backlight.cpp). refused
// (-1) unless port a's aux is already powered, the panel power sequencer is
// on and psr / panel replay are off.
int EdpDpcdRead(uint32_t addr, uint8_t* buf, int n);
int EdpDpcdWrite(uint32_t addr, const uint8_t* buf, int n);

}

// end of file.
