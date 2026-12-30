#pragma once
#include "../kernel/types.h"

// systemd compatibility layer. linux apps that run through the in-kernel ld-kurono dynamic linker
// often probe for systemd. they stat /run/systemd/system, run systemctl, journalctl or loginctl, or
// talk to org.freedesktop.systemd1 over the session bus. kurono does not run systemd. it runs kinit
// (see kinit.h). this layer makes those probes succeed by translating them onto kinit: 1.

namespace SystemdCompat {

// create /run/systemd/{,system,private,units,notify} (+ compat symlinks) so apps
// that probe for systemd presence do not fail. idempotent. wired into the linux
// runtime init.
void InitRuntime();

// register the systemctl / journalctl / loginctl shell commands. additive: it
// registers them in ENV_KURONO so they take precedence over the legacy linux_init
// shims (which stay as ENV_AUTO fallbacks) without touching that file.
void RegisterShellCommands(void* shell);

// shell command handlers (signature matches the shell's void* form).
int CmdSystemctl(void* sh, int argc, const char** argv, char* out, int mx);
int CmdJournalctl(void* sh, int argc, const char** argv, char* out, int mx);
int CmdLoginctl(void* sh, int argc, const char** argv, char* out, int mx);

// parse a standard systemd .service file (text/len) and install it as a kinit
// .kservice under /kurono/system/services, then trigger kinit reload. unit_name
// is the unit's base name without the ".service" suffix (e.g. "firefox"); if a
// [Unit] has no usable name we fall back to unit_name. returns true on a
// successful install.
bool InstallServiceUnit(const char* unit_name, const char* text, int len);

// this is the systemd1 and login1 d-bus bridge. it builds the reply body and
// signature, or returns -1 when it does not handle the method.
int DBusDispatch(const char* iface, const char* member, const char* path,
                 const uint8_t* msg, int len, int body_off,
                 uint8_t* out_body, int cap, const char** out_sig);

}  // namespace SystemdCompat

// end of file.
