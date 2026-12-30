#pragma once
#include "../kernel/types.h"

//  devkit: what Claude needs to work on Kurono from inside Kurono.
//
//   - HOMEIN.TAR import: a host script (kw/devkit/push_session.sh) drops a tar
//     of home/user/... into the KURONO partition root while Kurono is not
//     running; at boot it is unpacked into /home/user once (gated by the
//     home/user/.kurono/import.stamp inside it) and the normal autosave then
//     persists it into KURONO.KFS.
//   - path aliases: /home/user/.kurono/aliases lines "LINK TARGET" become kvfs
//     symlinks at every boot (LINK under /mnt/ only), so a host project path
//     such as $HOME/kurono exists for claude --resume.
//   - the toolchain pack: DEVKIT.TAR (gcc, binutils, make, strace, file, nano,
//     jq, rg ...) unpacked on demand into /system/devkit by `devkit install`
//     (or at boot with kurono.devkit=1), its bin/ linked into /system/bin.

namespace DevKit {

struct TarStats { int files; int dirs; int links; int skipped; uint64_t bytes; };

// unpack an in-memory gnu/ustar tar (long names, prefix field, symlinks,
// hardlinks, modes). entries whose name (after "./") does not start with
// `allow` are skipped, as is anything with a ".." component. borrow=true
// points file contents into the archive instead of copying (the archive must
// then stay alive for good). uid >= 0 chowns every entry to uid:gid (the
// import is unpacked by the kernel, so it would otherwise be root's and the
// user could not edit it; git also refuses a root-owned repo as "dubious").
// returns false on a malformed archive.
bool Untar(const uint8_t* a, uint64_t len, const char* base, const char* allow,
           bool borrow, TarStats* st, int uid = -1, int gid = -1);

// /system/bin/claude as a launcher while the CLAUDE image is not loaded (so
// claude starts from a shell in the shell's directory). no-op if claude is
// loaded or not installed.
void LayClaudeShim();

// boot: HOMEIN.TAR import + aliases. safe to call when there is no partition.
void BootImport();

// unpack DEVKIT.TAR into /system/devkit and link its tools. idempotent.
bool Install(char* msg, int mx);
bool Installed();

void RegisterShellCommands(void* shell);

}  // namespace DevKit

// end of file.
