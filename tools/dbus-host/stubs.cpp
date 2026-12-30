// host stand-ins for the kernel services dbus_server.cpp and systemd_compat.cpp
// use, so the real bus code runs in a normal process.
#include "../../src/system/dbus_server.h"
#include "../../src/system/kinit.h"
#include "../../src/net/unix_socket.h"
#include "../../src/drivers/serial.h"
#include "../../src/fs/kvfs.h"
#include "../../src/kernel/pmm.h"
#include "../../src/ui/notification.h"
#include "../../src/security/ken.h"
#include "../../src/shell/shell.h"

extern "C" {
void* host_alloc(unsigned long n);
int   host_send(int sd, const void* b, int n);
int   host_pending(int sd);
int   host_peer_closed(int sd);
void  host_close(int sd);
void  host_note(const char* app, const char* title, const char* body);
}
static UnixSocket::ConnectionCallback g_conn;
static UnixSocket::DataCallback g_data;

namespace UnixSocket {
int  Create(SockType) { return 1; }
int  Bind(int, const char*) { return 0; }
int  Listen(int, int) { return 0; }
void RegisterServer(int, ConnectionCallback c, DataCallback d, void*) { g_conn = c; g_data = d; }
int  KernelInject(int sd, const void* b, int n) { return host_send(sd, b, n); }
int  PeerPendingBytes(int sd) { return host_pending(sd); }
bool PeerClosed(int sd) { return host_peer_closed(sd) != 0; }
int  Close(int sd) { host_close(sd); return 0; }
int  GetPeerCred(int sd, Credentials* o) { o->pid = 100 + (uint32_t)sd; o->uid = 1000; o->gid = 1000; return 0; }
}
void* PMM::AllocBytes(size_t n) { return host_alloc(n); }
void SerialLogger::Log(const char*) {}
void SerialLogger::LogDec(int) {}
int KVFS::ReadFile(const char*, void*, uint32_t) { return -1; }
int KVFS::Mkdirs(const char*, uint16_t) { return 0; }
bool KVFS::Exists(const char*) { return false; }
int KEN::GetUserCount() { return 0; }
KENUser* KEN::GetUsers() { return nullptr; }
KENSession* KEN::GetSession(int) { return nullptr; }
int KEN::GetCurrentSession() { return -1; }
void KuronoShell::RegisterCommand(const char*, const char*, CmdEnvironment, const char*, ShellCmdHandler) {}
namespace KInit {
static KService g_svc[2];
KService* GetServices() {
    const char* n[2] = {"kdbus", "ksound"};
    for (int i = 0; i < 2; i++) { int k = 0; for (; n[i][k]; k++) g_svc[i].name[k] = n[i][k]; g_svc[i].name[k] = 0; g_svc[i].enabled = true; }
    return g_svc;
}
int GetServiceCount() { return 2; }
KService* FindService(const char* s) {
    GetServices();
    for (int i = 0; i < 2; i++) { int k = 0; while (s[k] && s[k] == g_svc[i].name[k]) k++; if (s[k] == g_svc[i].name[k]) return &g_svc[i]; }
    return nullptr;
}
int StartService(const char*) { return 0; }
int StopService(const char*) { return 0; }
int RestartService(const char*) { return 0; }
int EnableService(const char*) { return 0; }
int DisableService(const char*) { return 0; }
void Reload() {}
}
int KVFS::WriteString(const char*, const char*) { return 0; }
void NotificationManager::PostFrom(const char* a, const char* t, const char* b, int, uint32_t) {
    host_note(a ? a : "", t, b);
}
extern "C" void bus_init() { DBusServer::Init(); }
extern "C" void bus_connect(int sd) { g_conn(1, sd, nullptr); }
extern "C" void bus_data(int sd, const unsigned char* b, int n) { g_data(sd, b, n, nullptr); }
extern "C" int bus_clients() { return DBusServer::ClientCount(); }
extern "C" int bus_names() { return DBusServer::RegisteredNameCount(); }
