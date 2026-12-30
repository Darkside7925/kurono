#pragma once
#include "../kernel/types.h"

// vmcall number for the ksa result channel - 'K' = 0x4B. read-only verdict.
#define KSA_VMCALL_CHANNEL  0x4B

// ksa result channel sub-functions (ecx).
#define KSA_SUB_GET_VERDICT 0   // host reads verdict out of the isolated region
#define KSA_SUB_GET_INFO    1   // host queries channel revision

// the kernel's own category of a request: what kind of change it is, never what
// the asking program says. the new look takes its sentence and icon from this.
enum KSACategory : uint8_t {
    KSA_CAT_UNKNOWN = 0,
    KSA_CAT_DISK,
    KSA_CAT_SYSTEM_FILE,
    KSA_CAT_ACCOUNTS,
    KSA_CAT_PACKAGES,
    KSA_CAT_BOOT,
    KSA_CAT_SETTINGS,
    KSA_CAT_STOP_ASKING,      // dangerous: turn the questions off
    KSA_CAT_DISK_GUARD,       // dangerous: turn the disk write guard off
    KSA_CAT_ADMIN,            // a command that runs as administrator
    KSA_CAT_KERNEL,           // kurono itself asks: its own title and text, no program
    KSA_CAT_ACCOUNT_RIGHTS    // dangerous: change an account's administrator rights
};

// a single ksa prompt request. the credential the user types never leaves the
// isolated region in cleartext - only its salted hash is exposed to the host
// verdict reader.
struct KSARequest {
    const char* title;       // e.g. "Privilege Escalation"
    const char* detail;      // what is being authorized
    const char* username;    // account whose credential is required
    bool        want_cred;   // true => prompt for a password/credential
    uint32_t    what = 0;    // the number of the sentence the hypervisor shows, hyper/ask_text.h
    bool        deny_default = false;   // focus Deny; Enter follows focus, first second drops keys
    const char* program = nullptr;      // which program asks, null = the current task
    bool        swap_kernel = false;    // the trusted kernel swap command gets its own look
    KSACategory category = KSA_CAT_UNKNOWN;   // kernel's category of the action
    bool        hold_allow = false;     // dangerous: hold the allow button 1.4 s
    const char* command = nullptr;      // exact command/path to show; null = derive from detail
};

// verdict produced inside the isolated context, read back over the channel.
struct KSAVerdict {
    bool          approved;          // user pressed approve
    bool          completed;         // prompt actually ran to a decision
    unsigned char cred_hash[32];     // salted hash of the typed credential
    bool          have_cred_hash;    // true if cred_hash is meaningful
    bool          timed_out;         // nobody answered in time
    bool          below;             // the hypervisor asked and checked the password itself
};

class KSA {
public:
    static void Init();

    // true once the hypervisor-backed isolated context is usable. on a host
    // with no virtualization at all this returns false and callers must treat
    // ksa as unavailable (the password factor then carries the policy).
    static bool IsAvailable();

    // the KSA off switch. while suspended the hypervisor path is never used:
    // IsAvailable() is false, so policy falls back to the password factor. Prompt()
    // draws the plain secure-desktop modal; only KEN::SetKsaEnabled flips this after checks.
    static void SetSuspended(bool off);
    static bool IsSuspended();

    // true if the active prompt path is a real nested vm (vmlaunch'd) vs the
    // ept-isolated context fallback. purely informational / for the docs and
    // the `ken policy` status line.
    static bool IsRealNestedVM();

    // spawn the isolated context, render the prompt, drive input, tear the
    // context down, and return the verdict via the restricted channel.
    // blocking (cooperative). returns false only if ksa could not run at all
    // (then callers fall back per policy).
    static bool Prompt(const KSARequest& req, KSAVerdict& out);

    // diagnostics - used by the boot self-test (kurono.ksa.test). renders a
    // synthetic prompt, auto-answers it inside the isolated context, and
    // verifies: (a) the isolated region is NOT reachable through the main-os
    // page tables, and (b) the verdict only crosses via the channel. logs
    // every check to serial. returns true if all invariants held.
    static bool SelfTest();

    // the admin gate uses this: is there any usable prompt path? ksa is
    // available on a hypervisor host; without one Prompt() draws the secure
    // desktop fallback (no isolation, but a blocking modal the main os cannot
    // click through).
    static bool PromptUsable();

    // true while an authorization modal owns input. the input process and the
    // syscall-side UI pump stand down; the gui process does NOT stop - it hosts
    // the modal (renders the overlay, pumps usb/ps2 input) so the desktop
    // keeps rendering behind the prompt.
    static bool SecureDesktopActive();

    // true while a prompt is accepting input + being composited by the gui.
    // the gui loop calls the two hooks below whenever this is set.
    static bool ModalActive();
    static bool ModalGuiHosted();        // gui process runs the modal (vs self-pumped)
    static bool ModalBackdropReady();    // the new look holds its own dimmed backdrop: skip the desktop pass
    static void RenderPromptOverlay();   // draw onto the current back buffer
    static void PumpPromptInput();       // drain rings, hover/click, timeout

    // test/tuning hook: kurono.ksa.timeout=<seconds>. default 60.
    static void SetPromptTimeoutMs(uint32_t ms);

    // this runs the real KSA::Prompt so a headless screendump can capture the modal,
    // and synthetic input drives the verdict. kurono.ksa.prompt uses it.
    static bool PromptDemo(bool want_cred);

    // host-side accessors used by the vmcall handler ONLY. these are the sole
    // bridge out of the isolated region and expose a copy of the verdict, not
    // a pointer into ksa memory.
    static bool ReadVerdictForChannel(KSAVerdict& out);
    static uint32_t ChannelRevision();

private:
    static bool available;
    static bool real_nested;
    static bool initialized;

    // guest-physical layout of the isolated region (offsets within the region).
    static bool   SpawnContext();    // alloc isolated region + dedicated ept
    static void   TeardownContext(); // wipe + free the isolated region
    static bool   MainOSCanReach(uint64_t host_phys); // page-table reachability probe
};

// end of file.
