#pragma once


//  kurono-native namespace root
#define KP_ROOT          "/kurono"

// canonical top-level subsystem roots (real directories under /kurono)
#define KP_SYSTEM_ROOT   "/kurono/system"   // core os
#define KP_LINUX_ROOT    "/kurono/linux"    // linux compat
#define KP_WINDOWS_ROOT  "/kurono/windows"  // windows compat
#define KP_APPS          "/kurono/apps"     // native kurono apps
#define KP_USER          "/kurono/user"     // all user data
#define KP_USER_HOME     "/kurono/user/home"
#define KP_PACKAGES      "/kurono/packages" // kpkg state
#define KP_RUNTIME       "/kurono/runtime"  // live state, cleared on boot
#define KP_VAR           "/kurono/var"

// the /kurono/system subtree, what /system points to.
#define KP_SYS_BIN       "/kurono/system/bin"
#define KP_SYS_LIB       "/kurono/system/lib"
#define KP_SYS_DRIVERS   "/kurono/system/drivers"
#define KP_SYS_CONFIG    "/kurono/system/config"   // the old "etc" under system
#define KP_SYS_BOOT      "/kurono/system/boot"
#define KP_SYS_SECURITY  "/kurono/system/security"

// /kurono/linux compat libs (where the dynamic-linker libs live)
#define KP_LINUX_COMPAT      "/kurono/linux/compat"
#define KP_LINUX_COMPAT_BIN  "/kurono/linux/compat/bin"
#define KP_LINUX_COMPAT_LIB  "/kurono/linux/compat/lib"
#define KP_LINUX_LINKER      "/kurono/linux/linker"
#define KP_LINUX_BRIDGE      "/kurono/linux/bridge"
#define KP_LINUX_DRIVERS     "/kurono/linux/drivers"

// /kurono/runtime live state
#define KP_RUN_PROC      "/kurono/runtime/proc"
#define KP_RUN_DEV       "/kurono/runtime/dev"
#define KP_RUN_TMP       "/kurono/runtime/tmp"
#define KP_RUN_SOCKETS   "/kurono/runtime/sockets"

// logs
//  one canonical home; retires the old /system/logs, /kurono/logs and /var/log.
//  keep it minimal + structured: one file per category, a dir for crash dumps,
//  and per-app / per-process subdirs.
#define KP_LOG_DIR       "/kurono/var/log"
#define KP_LOG_BOOT      "/kurono/var/log/boot.log"
#define KP_LOG_SYSTEM    "/kurono/var/log/system.log"      // general system events
#define KP_LOG_SERIAL    "/kurono/var/log/serial.log"      // mirror of the serial console
#define KP_LOG_NETWORK   "/kurono/var/log/network.log"     // connect/disconnect/errors
#define KP_LOG_SECURITY  "/kurono/var/log/security.log"    // ken escalations, ksa prompts
#define KP_LOG_CRASH_DIR "/kurono/var/log/crash"           // kernel panics + minidumps
#define KP_LOG_APPS_DIR  "/kurono/var/log/apps"            // per-app logs
#define KP_LOG_PROC_DIR  "/kurono/var/log/processes"       // per-kernel-process logs

// kurono persistent state
//  the on-disk persistence volume (KFS / the raw store image), kpkg db, etc.
#define KP_VAR_LIB       "/kurono/var/lib"
#define KP_VAR_LIB_KPKG  "/kurono/var/lib/kpkg"

// kurono config + system files
#define KP_ETC           "/kurono/etc"
#define KP_SYSTEM        "/kurono/system"

// end of file.
