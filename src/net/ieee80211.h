#pragma once

#include "../kernel/types.h"
#include "network.h"          // WiFiNetwork / WiFiSecurity / MACAddress

struct WifiDevice;            // fwd (drivers/wifi_dev.h)

namespace Ieee80211 {

// frame-control type/subtype (ieee 802.11-2016 §9.2.4.1)
#define IEEE80211_FTYPE_MGMT  0x0
#define IEEE80211_FTYPE_CTL   0x1
#define IEEE80211_FTYPE_DATA  0x2

// management subtypes
#define IEEE80211_STYPE_ASSOC_REQ    0x0
#define IEEE80211_STYPE_ASSOC_RESP   0x1
#define IEEE80211_STYPE_REASSOC_REQ  0x2
#define IEEE80211_STYPE_REASSOC_RESP 0x3
#define IEEE80211_STYPE_PROBE_REQ    0x4
#define IEEE80211_STYPE_PROBE_RESP   0x5
#define IEEE80211_STYPE_BEACON       0x8
#define IEEE80211_STYPE_DISASSOC     0xA
#define IEEE80211_STYPE_AUTH         0xB
#define IEEE80211_STYPE_DEAUTH       0xC

// data subtype: qos-data carries the priority/tid used by the ccmp nonce
#define IEEE80211_STYPE_DATA         0x0
#define IEEE80211_STYPE_QOS_DATA     0x8

// frame-control field bits (in the 16-bit fc, little-endian on the wire)
#define IEEE80211_FC_TODS     0x0100
#define IEEE80211_FC_FROMDS   0x0200
#define IEEE80211_FC_PROTECTED 0x4000  // wep/ccmp protected-frame bit

// information-element ids (ieee 802.11-2016 §9.4.2.1)
#define IEEE80211_EID_SSID         0
#define IEEE80211_EID_SUPP_RATES   1
#define IEEE80211_EID_DS_PARAMS    3
#define IEEE80211_EID_RSN          48   // wpa2 rsn ie
#define IEEE80211_EID_EXT_RATES    50
#define IEEE80211_EID_VENDOR       221  // wpa1 lives in a vendor-specific ie

// the 24-byte 802.11 mac header (3-address management/data form).
struct Mac80211Hdr {
    uint16_t frame_control;    // little-endian
    uint16_t duration_id;
    uint8_t  addr1[6];         // ra / da
    uint8_t  addr2[6];         // ta / sa
    uint8_t  addr3[6];         // bssid
    uint16_t seq_ctrl;         // (seq<<4)|frag
} __attribute__((packed));

// eapol / 4-way-handshake constants (ieee 802.1x-2010 + 802.11i)
#define EAPOL_VERSION        2
#define EAPOL_TYPE_KEY       3      // eapol-key packet type
#define EAPOL_KEY_TYPE_RSN   2      // descriptor type 2 = wpa2/rsn
#define EAPOL_KEY_TYPE_WPA   254    // descriptor type 254 = wpa1

// key-information bit flags inside an eapol-key frame
#define WPA_KEY_INFO_KEY_TYPE   0x0008  // 1=pairwise
#define WPA_KEY_INFO_INSTALL    0x0040
#define WPA_KEY_INFO_ACK        0x0080
#define WPA_KEY_INFO_MIC        0x0100
#define WPA_KEY_INFO_SECURE     0x0200
#define WPA_KEY_INFO_ENCR_DATA  0x1000

// the eapol-key body (ieee 802.11-2016 §12.7.2). big-endian fields. the key-data
// field (variable length) follows immediately after.
struct EapolKey {
    uint8_t  version;          // eapol protocol version
    uint8_t  type;             // eapol packet type (3 = key)
    uint16_t length;           // body length following these 4 bytes, big-endian
    uint8_t  descriptor_type;  // 2=rsn, 254=wpa
    uint16_t key_info;         // big-endian
    uint16_t key_length;       // big-endian
    uint8_t  replay_counter[8];
    uint8_t  key_nonce[32];
    uint8_t  key_iv[16];
    uint8_t  key_rsc[8];
    uint8_t  key_id[8];
    uint8_t  key_mic[16];
    uint16_t key_data_length;  // big-endian
    // uint8_t key_data[key_data_length] follows
} __attribute__((packed));

// the supplicant state machine
enum SupplicantState {
    SUPP_IDLE = 0,
    SUPP_SCANNING,
    SUPP_AUTHENTICATING,   // open-system auth in flight
    SUPP_ASSOCIATING,      // assoc-req sent, awaiting assoc-resp
    SUPP_4WAY_MSG1,        // associated; awaiting eapol msg 1
    SUPP_4WAY_MSG3,        // sent msg 2; awaiting msg 3
    SUPP_HANDSHAKE_DONE,   // ptk+gtk installed; link is secure
    SUPP_FAILED
};

// WifiRadioOps is the contract between the stack and a vendor driver. A per-vendor radio driver fills
// this vtable and registers it with Ieee80211::RegisterRadio(&ops, wifi_device). Every function gets
// the same opaque ctx that the driver supplied at registration, which is its private state. The 802.11
// stack never touches the hardware directly. It only calls these functions. Each op has this contract:
struct WifiRadioOps {
    // bring the radio out of reset and ready to tx/rx management frames. called
    // once at the start of a scan/connect. return true on success. for chips that
    // need firmware, load it inside start() (or via load_firmware first).
    bool (*start)(void* ctx);

    // quiesce the radio (stop rx, idle the mac). called on disconnect / shutdown.
    void (*stop)(void* ctx);

    // tune the phy to 802.11 channel `ch` (1..14 for 2.4ghz, 36.. for 5ghz). the
    // stack calls this while sweeping channels during a scan and once more to
    // park on the target ap's channel before auth. must block until the synth is
    // settled (or the caller's dwell time will race the tune).
    bool (*set_channel)(void* ctx, int ch);

    // program the bss the sta is joining: the ap bssid (6 bytes) and ssid
    // (NUL-terminated). drivers use this to set rx address filters so only frames
    // for this bss reach rx_poll. called right before auth.
    bool (*config_bss)(void* ctx, const uint8_t bssid[6], const char* ssid);

    // install a key into the hardware crypto engine (or accept null to mean
    // "software crypto - the stack will ccmp in software"). idx is the key index
    // (0..3; pairwise keys conventionally use a separate slot), key is `key_len`
    // bytes, type is one of WIFI_KEY_* below. a driver that can't offload returns
    // false and the stack falls back to software ccmp.
    bool (*set_key)(void* ctx, int idx, const uint8_t* key, int key_len, int type);

    // transmit one fully-formed 802.11 frame (mac header + body, no fcs - the
    // hardware appends the fcs). len bytes at buf. return true if queued. used for
    // probe-req, auth, assoc-req, eapol, and (post-handshake) data frames.
    bool (*tx_frame)(void* ctx, const uint8_t* buf, int len);

    // poll the rx path: if a frame is available, copy it (mac header + body, fcs
    // stripped) into buf (capacity buf_max) and return its length; return 0 if
    // nothing is pending, <0 on error. the stack calls this in a loop during each
    // state with a real-ms deadline. a driver may instead push frames via
    // Ieee80211::DeliverRx() from its irq and leave rx_poll returning 0.
    int  (*rx_poll)(void* ctx, uint8_t* buf, int buf_max);

    // current rssi of the associated link (or the last beacon), in dBm
    // (-100..0). used for the signal-bars indicator.
    int  (*get_signal)(void* ctx);

    // load a firmware/ucode blob into the device (intel/ath10k/realtek/broadcom).
    // a NO-OP returning true for firmware-free chips (ath9k). the stack does not
    // ship firmware; the driver sources it.
    bool (*load_firmware)(void* ctx, const uint8_t* blob, int len);
};

// key types passed to set_key
#define WIFI_KEY_CCMP   1   // aes-128 ccmp pairwise/group
#define WIFI_KEY_TKIP   2
#define WIFI_KEY_WEP40  3
#define WIFI_KEY_WEP104 4

// public api (driven by net/network.cpp WiFi)

// register the per-vendor radio. `ctx` is handed back to every op. `dev` is the
// probed pci device (for the sta mac + diagnostics). only one radio at a time.
// after this, HasRadio()==true and Scan/Connect will drive real hardware.
void RegisterRadio(const WifiRadioOps* ops, void* ctx, WifiDevice* dev);
bool HasRadio();
void UnregisterRadio();

// a driver may push a received frame here from its rx irq instead of (or in
// addition to) implementing rx_poll. the frame is mac-header + body, fcs
// stripped. thread-unsafe ring; intended for the cooperative scheduler.
void DeliverRx(const uint8_t* frame, int len);

// an active scan sweeps channels, sends probe requests, and collects beacons and
// probe responses into `out` (capacity max). it returns the number of networks
// found, or 0 if no radio is registered.
int  Scan(WiFiNetwork* out, int max);

// full connect: auth (open), then assoc, then (if secured) the wpa2 4-way handshake, then install
// keys. `ssid`/`pass` are NUL-terminated (pass may be "" for open networks). returns true only on a
// completed handshake (or completed assoc for open nets). fills bssid_out with the ap's bssid on
// success.
bool Connect(const char* ssid, const char* pass, uint8_t bssid_out[6]);

// tear the link down (send deauth, stop the radio).
void Disconnect();

SupplicantState State();
int  GetSignal();              // current link rssi in dBm, or -100
const char* StateString();

// encrypt or decrypt a data-frame payload with the negotiated ccmp keys after the
// handshake; return false if no ptk is installed.
bool EncryptData(const uint8_t* plain, int len, uint8_t* out, int* out_len);
bool DecryptData(const uint8_t* cipher, int len, uint8_t* out, int* out_len);

// frame builders / parsers (exposed for the self-test + vendor drivers)

// build an 802.11 mac header into buf (24 bytes). returns bytes written.
int  BuildMacHeader(uint8_t* buf, uint8_t ftype, uint8_t stype, uint16_t fc_flags,
                    const uint8_t addr1[6], const uint8_t addr2[6],
                    const uint8_t addr3[6], uint16_t seq);

// build a probe-request body (ssid ie + supported-rates ie) after the header.
// returns the full frame length.
int  BuildProbeRequest(uint8_t* buf, int buf_max,
                       const uint8_t sta[6], const char* ssid, uint16_t seq);

// build an open-system authentication frame (algo 0, seq 1).
int  BuildAuthRequest(uint8_t* buf, int buf_max,
                      const uint8_t sta[6], const uint8_t bssid[6], uint16_t seq);

// build an association request (ssid + rates + rsn ie for wpa2).
int  BuildAssocRequest(uint8_t* buf, int buf_max,
                       const uint8_t sta[6], const uint8_t bssid[6],
                       const char* ssid, bool wpa2, uint16_t seq);

// parse a beacon/probe-resp body into a WiFiNetwork. `frame` is the whole frame
// (header included), `len` its length. returns true if it was a beacon/probe-
// resp we could parse.
bool ParseBeacon(const uint8_t* frame, int len, WiFiNetwork* out);

// find an information element of id `eid` in a body region [ies, ies+len).
// returns a pointer to the ie's value (and its length via *out_len), or null.
const uint8_t* FindIE(const uint8_t* ies, int len, uint8_t eid, int* out_len);

} // namespace Ieee80211
// end of file.
