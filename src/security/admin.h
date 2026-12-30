#pragma once
//  kurono os - admin gate
//  the enforcement layer between an unprivileged ring-3 process and a
//  privileged operation. it decides whether the calling linux process may
//  perform an action and, if not, shows the ksa admin prompt (the
//  hypervisor-isolated one when available, otherwise the secure desktop
//  fallback in ksa.cpp). one approval grants the calling process a short
//  window so a multi-step operation does not prompt for every write.
//
//  kernel processes and uid 0 processes are always allowed. with
//  kurono.ken.enforce=0, or "Ask before changes to the system" switched off,
//  nobody of the user's own session is asked.
#include "../kernel/types.h"
#include "action_table.h"

namespace AdminGate {

// boot flag: kurono.ken.enforce=0 stops every question. default on. it wins over the switch.
void SetEnforce(bool on);
bool EnforceEnabled();

// the Settings switch (ui.conf security.ask_admin, on by default). SetAsking(false) puts one
// question to the person and is false when the answer is no; true needs nothing.
void LoadSaved();
bool AskingOn();
bool SetAsking(bool on);
// true when this action goes through without a question because asking is off; it writes the
// log line. false for a caller outside the user's session.
bool NotAsking(const char* action, const char* detail);
// the same for the camera and microphone question, which only the boot flag covers
bool NotAskingFlag(uint32_t linux_pid, const char* action, const char* detail);
// false for a sandboxed program or another user's
bool CallerInSession();
// name and pid of the program asking, for the prompt's "Asked by" line
void CallerProgram(char* out, int cap);
// a settings action from a ring-3 client: the table decides
bool AuthorizeSettingsAction(uint32_t pid, uint32_t uid, bool settings_app, const char* action, const char* detail);
// a line for /dev/kshell and the terminal bridge: true when a question comes first
bool ShellLineAsks(const char* cmdline);

// true if the current task is privileged (kernel process, uid 0, active
// elevation grant, or a ken/sudo-elevated session).
bool IsPrivileged();

// prompt for and (on approval) grant the current process a short window.
// returns true when the operation may proceed.
bool Authorize(const char* action, const char* detail);

// prompt the user for an action the desktop's own kernel code performs (e.g.
// in-kernel Files running a script): a kernel process is not automatically
// privileged here, no grant follows and closing/denying the prompt is false.
bool AuthorizeUser(const char* action, const char* detail);

// the /dev/kshell gate: true when the command needs no approval or has it.
// timed_out says nobody answered the prompt.
bool AuthorizeShellCommand(const char* cmd, bool* timed_out);
// approvals that cover later reads of a mounted volume end here
void ForgetReadGrants();

// the same gate for a ring-3 client of a kernel service. pid and uid are the
// peer credentials the unix socket stamped at connect time; the grant follows
// that client's linux process slot, not the kernel process dispatching it.
//
// exact: the entry of action_table.h, when action is only "system settings"
bool AuthorizeForPid(uint32_t pid, uint32_t uid, const char* action, const char* detail, const char* exact = nullptr);

// /system/stage: where the installers put what they download, before and while it is checked.
// /system/tmp is open to every program, which could swap a release manifest or a package there
// between the download and the check. only a helper the kernel started itself (kfetch, kapk)
// writes here, as long as its lease lives; everybody else is refused without a question.
struct StageLease {
    explicit StageLease(uint32_t pid);
    ~StageLease();
    StageLease(const StageLease&) = delete;
    StageLease& operator=(const StageLease&) = delete;
private:
    int slot;
};

// path policy: writes to system paths and raw devices need elevation.
bool PathNeedsElevation(const char* resolved_path);
bool AuthorizePathWrite(const char* resolved_path, const char* how);
// canonical spelling: lexical cleanup plus realpath when the target exists.
bool CanonicalPath(const char* in, char* out, int max);
// true only when both the spelled canonical path and the resolved file are
// protected (failures are false; a /home link to /usr is not protected).
bool PathIsProtected(const char* path);

// kernel-shell command classification: a ring-3 shell can drive kernel
// builtins through /dev/kexec. true means the command needs approval first.
bool ShellCommandNeedsElevation(const char* cmdline);

// explicit grants (sudo-like). the shell's ken/sudo path uses these.
void GrantCurrent(uint32_t ms);
void RevokeCurrent();

// clear a slot's grant when its linux process record is reused.
void ForgetProcess(int pid_index);

}  // namespace AdminGate

// end of file.
