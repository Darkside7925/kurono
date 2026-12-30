#pragma once
#include "../kernel/types.h"


namespace KInit {

constexpr int KINIT_MAX_SERVICES = 48;   // raised for templates + user-session units
constexpr int KINIT_NAME_LEN     = 32;
constexpr int KINIT_PATH_LEN     = 160;
constexpr int KINIT_DEP_LEN      = 96;   // "dbus network" style after= list
constexpr int KINIT_USER_LEN     = 32;   // owning user for a user-session unit
constexpr int KINIT_SOCK_LEN     = 108;  // AF_UNIX path for socket activation

// the supervised-unit kind (see file header).
enum KUnitKind : uint8_t {
    KUNIT_INKERNEL = 0,   // an existing in-kernel kernel-process / server
    KUNIT_PROCESS  = 1,   // a real isolated linux user process (fork/exec)
    KUNIT_ONESHOT  = 2     // runs once at its target then completes
};

// systemd-style service Type=. controls when a service counts as "started":
//  SIMPLE  -> immediately on spawn (the historical default).
//  NOTIFY  -> only after it sends sd_notify READY=1 (see §sd_notify).
enum KServiceType : uint8_t {
    KTYPE_SIMPLE = 0,
    KTYPE_NOTIFY = 1
};

// restart policy parsed from a .kservice [Service] Restart= key.
enum KRestartPolicy : uint8_t {
    KRESTART_NO = 0,        // never restart
    KRESTART_ON_FAILURE,    // restart only on crash / nonzero exit
    KRESTART_ALWAYS         // always restart when it stops
};

// observable lifecycle state.
enum KServiceState : uint8_t {
    KSVC_INACTIVE = 0,   // registered, not started
    KSVC_STARTING,       // start in progress
    KSVC_RUNNING,        // up
    KSVC_STOPPING,       // stop in progress
    KSVC_STOPPED,        // cleanly stopped / oneshot completed
    KSVC_FAILED,         // crashed too many times; gave up
    KSVC_RESTARTING      // crashed, waiting out the backoff delay
};

// boot stages. each target starts only after every service in the prior target
// has reached running (daemons) or stopped (oneshots).
enum KTarget : uint8_t {
    KTGT_KERNEL = 0,   // logging + crash handler
    KTGT_NETWORK,      // knet / dhcp / routing
    KTGT_DBUS,         // kdbus
    KTGT_DESKTOP,      // kwayland, kaudio
    KTGT_USER,         // kpkg-daemon, kupdate, ksecurity
    KTGT_COUNT
};

// capability grants parsed from the [Capabilities] section. enforced at spawn via
// ken and ksa; an in-kernel unit ignores them because it already runs in the
// kernel, but they are recorded and logged.
struct KCapabilities {
    bool network;      // may use the network stack
    bool filesystem;   // may touch the kvfs tree beyond its own dirs
    bool gui;          // may open windows / talk to the compositor
};

// the start/stop hooks for an in-kernel unit. for a KUNIT_PROCESS these are
// null and Exec is used instead.
typedef void (*KInkernelHook)();

// optional probe for the current memory use of a service, in kib. for a process
// unit kinit reads the scheduler snapshot by pid. an in-kernel unit may register
// this to report its own tracked allocation, so MemoryMax can be enforced. a null
// probe means no MemoryMax enforcement for this unit.
typedef uint32_t (*KMemProbe)();

// resource limits parsed from [Service]/[Limits]. zero = unlimited.
struct KLimits {
    uint32_t memory_max_kb;    // MemoryMax= (accepts K/M/G suffix); 0 = unlimited
    uint32_t cpu_quota_pct;    // CPUQuota= as a percent (e.g. 50 for "50%"); 0 = unlimited
    uint32_t limit_nofile;     // LimitNOFILE= max open fds; 0 = default
};

struct KService {
    char           name[KINIT_NAME_LEN];
    char           description[64];
    char           exec[KINIT_PATH_LEN];     // KUNIT_PROCESS: argv0 + args
    char           after[KINIT_DEP_LEN];     // space-separated dep names
    KUnitKind      kind;
    KServiceType   type;                      // simple | notify
    KTarget        target;                    // WantedBy= -> the boot stage
    KRestartPolicy restart;
    uint32_t       restart_delay_ms;          // base backoff (default 2000)
    KCapabilities  caps;
    bool           critical;                  // kdbus/kwayland -> notify on fail
    bool           enabled;                   // disabled services are skipped

    // resource limits
    KLimits        limits;
    KMemProbe      mem_probe;                 // in-kernel current-mem reporter

    // socket activation
    // a unit with listen_path set is NOT started at its target; kinit binds the
    // AF_UNIX socket itself and only spawns the service on the first connect.
    char           listen_path[KINIT_SOCK_LEN];
    int            listen_sd;                 // kinit-owned listening sd, -1 if none
    bool           socket_activated;          // true once a connect triggered the spawn

    // sd_notify + watchdog
    uint32_t       watchdog_sec;              // WatchdogSec=; 0 = no watchdog
    uint32_t       last_watchdog_ms;          // last WATCHDOG=1 seen
    bool           notify_ready;              // READY=1 received (notify type)
    char           notify_status[64];         // last STATUS= text

    // templates + user sessions
    bool           is_template;               // "foo@.kservice" definition, never run directly
    bool           is_instance;               // "foo@bar" instantiated from a template
    char           instance[KINIT_NAME_LEN];  // the %i value for an instance
    char           owner_user[KINIT_USER_LEN];// non-empty -> user-session unit

    // isolation
    bool           isolate;                   // run in its own address space if safe
    bool           isolated_active;           // true once isolation framework is live

    // in-kernel hooks (KUNIT_INKERNEL only).
    KInkernelHook  start_fn;
    KInkernelHook  stop_fn;
    // probe whether an in-kernel unit is actually alive; null = assume the
    // start_fn succeeded. used by the crash monitor to detect a dead subsystem
    // without a real exit code. returns true if healthy.
    bool         (*health_fn)();

    // live state
    KServiceState  state;
    int            pid;                       // KUNIT_PROCESS linux pid, else 0
    uint32_t       start_time_ms;
    uint32_t       stop_time_ms;
    uint32_t       ready_time_ms;             // when it reached running (for analyze)
    uint32_t       boot_ms;                   // start to running time, shown by analyze.

    // crash bookkeeping for the backoff + 5-in-60s rule.
    int            crash_count;               // total crashes since boot
    int            crash_burst;               // crashes inside the rolling 60s window
    uint32_t       burst_window_start_ms;     // start of the current 60s window
    uint32_t       next_restart_ms;           // when KSVC_RESTARTING may relaunch
    uint32_t       cur_backoff_ms;            // current backoff delay (doubles)
    int            oom_kills;                  // times MemoryMax killed it
    int            watchdog_kills;             // times the watchdog killed it
};

// lifecycle
void Init();                 // register built-in services + parse .kservice dir
void Boot();                 // sequence all targets in order
void Tick();                 // crash monitor: relaunch due restarts, probe health
void Shutdown();             // stop all services in reverse target order

// service control (used by the shell + boot)
int  StartService(const char* name);
int  StopService(const char* name);
int  RestartService(const char* name);
int  EnableService(const char* name);
int  DisableService(const char* name);
void Reload();               // re-parse the .kservice directory

KService* FindService(const char* name);
KService* GetServices();
int       GetServiceCount();
int       RunningCount();

// StartTarget brings up a stage's services respecting direct After labels. by
// default every ready unit starts at once and then the stage settles.
void StartTarget(KTarget t);
void StartTarget(KTarget t, bool parallel);
void StopTarget(KTarget t);
const char* TargetName(KTarget t);
const char* StateName(KServiceState s);

// dependency cycle detection
// scan the After= graph for a circular dependency. logs a clear error for every
// cycle found and BREAKS it (drops the back-edge) so boot never deadlocks.
// returns the number of cycles broken. called once at the end of Init().
int DetectAndBreakCycles();

// registration (programmatic; the parser + built-ins both use this)
// returns the new service index, or -1 if full / duplicate name.
int RegisterInkernel(const char* name, const char* desc, KTarget target,
                     KInkernelHook start, KInkernelHook stop, bool (*health)(),
                     const char* after, KRestartPolicy restart,
                     uint32_t restart_delay_ms, bool critical);
int RegisterProcess(const char* name, const char* desc, KTarget target,
                    const char* exec, const char* after, KRestartPolicy restart,
                    uint32_t restart_delay_ms, KCapabilities caps, bool critical);

// register a fully-populated KService (state fields are reset). used by the
// .kservice loader so every parsed key (limits, sockets, notify, template,
// owner, isolate) lands without widening the positional helpers above. returns
// the new index or -1 (full / duplicate name).
int RegisterService(const KService* tmpl);

// this is the sd_notify entry. a service sends its payload through NOTIFY_SOCKET,
// or a daemon calls it directly, and it returns true if found.
bool SdNotify(const char* service, const char* msg);
// the canonical NOTIFY_SOCKET path kinit listens on.
const char* NotifySocketPath();

// socket activation
// poll all socket-activated units; spawn any whose listening socket got a
// connection. called from Tick().
void PollSocketActivation();

// templates + user sessions
// instantiate "tmpl@inst" from a registered template unit "tmpl@", substituting
// %i=inst in Exec/Description. returns the new instance index or -1.
int InstantiateTemplate(const char* tmpl_at_inst);
// start/stop a user's per-user units from /kurono/user/home/<user>/.config/kinit.
// called on login/logout. returns count started/stopped.
int StartUserSession(const char* user);
int StopUserSession(const char* user);

// analyze
// render the boot-time analysis (per-service start->running ms, slowest units,
// a text dependency graph) into out.
int Analyze(char* out, int mx);
// total boot critical-path time in ms (last service ready - boot start).
uint32_t BootElapsedMs();

// runtime capability sandboxing
// enforce a service's [Capabilities] at RUNTIME (not only at spawn) via KEN:
// returns true if the calling service is permitted the requested capability now.
// an in-kernel service calls this before a privileged operation; a denied call is
// audited. CAP_* select the capability.
enum KCapBit : uint32_t { KCAP_NETWORK = 1u<<0, KCAP_FILESYSTEM = 1u<<1, KCAP_GUI = 1u<<2 };
bool CheckCapability(const char* service, uint32_t cap);

// headless test harness
// enable the bounded self-test services (gated by the kurono.kinit.test boot
// token). called from kernel_main BEFORE Init() so register_test_services adds
// them. bits select which scenarios to register.
enum KTestBits : uint32_t {
    KTEST_NONE      = 0,
    KTEST_MEMLIMIT  = 1u << 0,   // a MemoryMax=64M hog that gets oom-killed
    KTEST_WATCHDOG  = 1u << 1,   // a watchdog unit that stops pinging -> restart
    KTEST_SOCKET    = 1u << 2,   // a socket-activated unit
    KTEST_PARALLEL  = 1u << 3,   // slow units, timed in parallel and in sequence.
    KTEST_CYCLE     = 1u << 4,   // a circular After= pair
    KTEST_SANDBOX   = 1u << 6,   // a runtime-capability sandbox test service
    KTEST_ALL       = 0xFFFFFFFFu
};
void EnableTestServices(uint32_t bits);
// runs the bounded self test scenarios once the desktop is up. it logs PASS or FAIL
// with the timings to serial, then optionally powers off. the boot token handler
// drives it.
void RunSelfTests();

// .kservice parsing
// parse a single .kservice text blob into `out` (state fields zeroed). returns
// true if a [Service] Name= was found. the directory loader is LoadServiceDir.
//
bool ParseKService(const char* text, int len, KService* out);
// scan /kurono/system/services/*.kservice and register each. returns count
// registered.
int  LoadServiceDir();

// shell integration
// kinit status|start|stop|restart|enable|disable|logs|reload
int  CmdKinit(void* sh, int argc, const char** argv, char* out, int mx);
void RegisterShellCommands(void* shell);

// appends "<uptime_ms> <event> <service> <detail>" to services.log.
void LogEvent(const char* event, const char* service, const char* detail);

// this registers a kdf driver as a supervised kinit unit. a guard-page crash goes
// through the same backoff and then reruns KDF::Start.
typedef bool (*KdfDriverInit)();
// already_running=true adopts a driver kdf already brought up (e.g. nvme, inited
// during the early data-disk mount) as RUNNING so the boot sequence does not
// re-init it; false leaves it INACTIVE for KInit::Boot to start at its target.
//
int RegisterKdfDriver(const char* name, KdfDriverInit init, KTarget target,
                      bool critical, bool already_running);

// the bridge KDF calls (via KDF::SetCrashNotifier) when a driver's guard page
// faults: looks up the matching kdf-driver unit and schedules a backoff restart
// (honouring the burst limit). safe to call from the fault path.
void NotifyDriverCrash(const char* driver, const char* reason);

}  // namespace KInit

// end of file.
