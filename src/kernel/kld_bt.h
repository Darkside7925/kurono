#pragma once
// bluetooth: start policy and the line channel to the manager in the btusb
// container
#include <stdint.h>

namespace KldBt {
void ParseFlags(const char* cmdline);
bool Enabled();
void RunnerEntry();
// queue a command line for the manager ("scan 1", "pair AA:..")
void Command(const char* line);
// broker ops of the btusb container
long TakeCommand(uint64_t buf_va, uint64_t cap);
long Event(uint64_t buf_va, uint64_t len);
// the key store root file, only for the btusb container
long KeyRead(uint64_t buf_va, uint64_t cap);
long KeyWrite(uint64_t buf_va, uint64_t len);
// hid input of the container went into the native input path
void NoteInput(bool key);
uint32_t InputKeys();
bool AnyConnected();

// the adapter and paired/seen devices for Settings > Bluetooth
struct BtDevInfo {
    char addr[18];
    char name[48];
    unsigned char type;
    signed char rssi;
    bool paired;
    bool connected;
    int battery;        // -1 when unknown
};
struct BtStatus {
    bool enabled;       // the master switch / boot start guard
    bool ready;         // mgmt manager has read the local adapter
    bool powered;
    bool scanning;
    char local[18];
    int dev_count;
    BtDevInfo devs[16];
    int prompt;         // 0 none, 1 confirm, 2 passkey ask, 3 pin, 4 passkey show
    char prompt_addr[18];
    unsigned prompt_value;
    char error[96];     // stopped after repeated fast exits
};
bool GetStatus(BtStatus* out);
void SetOn(bool on);
void ContainerStopped();
void FeedForTest(const char* line);   // an event line as the container sends it
void ContainerStarted();
void ContainerFailed(const char* why);
void Power(bool on);
void Scan(bool on);
void Pair(const char* addr);
void Connect(const char* addr);
void Forget(const char* addr);
void Confirm(const char* addr, bool yes);
void Passkey(const char* addr, unsigned code);
void Pin(const char* addr, const char* pin);
bool SelfTest();   // kurono.devself=1 device-list checks
}
