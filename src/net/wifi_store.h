// wifi_store: the saved wi-fi networks, encrypted at rest. file: KVFS /etc/kurono/wifi.kws, persisted
// with /etc by PersistStore. The network name, security and flags are stored in clear but
// authenticated. The passphrase is aes-128-ctr encrypted with a fresh nonce per save, and every entry
// carries an hmac-sha256 tag.
#pragma once
#include "../kernel/types.h"

namespace WifiStore {

static const int MAX_NETWORKS = 16;
static const int MAX_SSID = 32;
static const int MAX_PSK = 63;        // wpa passphrase (8..63)
static const uint32_t kHandoffMs = 30000;

enum Flags : uint8_t { F_AUTOJOIN = 1, F_HIDDEN = 2 };

struct Info {
    char     ssid[MAX_SSID + 1];
    uint8_t  security;    // WiFiSecurity
    uint8_t  flags;
    uint32_t last_used;   // a counter, larger = more recent
};

// load the file (once, lazily; cheap after).
void Init();
// true when the file exists but was made on another machine / was damaged.
bool Foreign();

int  Count();
bool Get(int i, Info* out);
bool Has(const char* ssid);
bool TakeLaidAside();   // once true after a store of another computer was laid aside
// add or replace. psk may be "" for an open network. persists.
bool Save(const char* ssid, const char* psk, uint8_t security);
bool Forget(const char* ssid);
bool SetAutoJoin(const char* ssid, bool on);
void Touch(const char* ssid);          // mark as just used (auto-join order)
// kernel only: decrypt the passphrase into out (wiped by the caller).
bool Passphrase(const char* ssid, char* out, int cap);
// the saved auto-join network to try first: one present in `visible` (may be
// null = any), most recently used. returns false when none.
bool BestAutoJoin(const char* const* visible, int nvisible, char* ssid_out);

// the KLD wi-fi container handoff (see the contract in wifi_store.cpp)
// write the RAM-only /system/run/kld/wifi.conf (SSID=, PSK= lines) for `ssid`
// (null = BestAutoJoin over any network). logs only the byte count.
bool HandoffToKld(const char* ssid);
// remove the handoff file now (idempotent).
void ClearHandoff();
// broker-side alternative to the file: one-shot copy of the pending
// credential into a caller buffer, for a broker op the container calls. the
// caller must have checked that `pid` is the registered wi-fi container.
// returns bytes written ("SSID=..\nPSK=..\n"), 0 when nothing is pending. the
// pending copy is wiped after one take.
int  TakeForContainer(uint32_t pid, char* out, int cap);
// expire a stale handoff file. called from the network process loop.
void Tick();

// offline self-test (kurono.platformtest=1): round trip, tamper, forget. it
// runs on a private in-memory table and never touches the real file.
void SelfTest();
// kurono.wifikeeptest=put|get, qemu only: save a made up network through the normal way, and
// look at the next start whether it came back with its password.
void KeepTest(bool put);

}  // namespace WifiStore

// end of file.
