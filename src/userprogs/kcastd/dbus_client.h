// a small raw d-bus session-bus client for kcastd: auth, calls, replies, signals,
// unix fd passing and the little a{sv} marshalling the screen-cast portal needs.
#ifndef KCASTD_DBUS_CLIENT_H
#define KCASTD_DBUS_CLIENT_H
#include <stdint.h>
#include <stddef.h>

enum {
    DB_MSG_INVALID = 0, DB_MSG_CALL = 1, DB_MSG_RETURN = 2, DB_MSG_ERROR = 3,
    DB_MSG_SIGNAL = 4
};

typedef struct DbMsg {
    const uint8_t* raw;
    int raw_len;
    uint8_t type, flags;
    uint32_t serial, reply_serial, unix_fds;
    int body_off, body_len, fields_end;
    char path[256], iface[256], member[256], error[96], dest[256], sender[64], sig[64];
    int nfds;
    int fds[8];
} DbMsg;

typedef struct DbBus DbBus;
typedef void (*DbMsgFn)(struct DbBus* b, const DbMsg* m, void* user);

struct DbBus {
    int fd;
    uint32_t serial;
    char unique[64];
    uint8_t* rx;
    int rx_len, rx_cap;
    DbMsgFn on_msg;
    void* user;
    char err[160];
    int rx_nfds;
    int rx_fds[8];
};

int  db_open(DbBus* b, const char* address);
void db_close(DbBus* b);
// connect and do Hello; returns 0. unique name in b->unique.
int  db_connect(DbBus* b, const char* address, char* errbuf, int errlen);
// read available bytes from the socket and dispatch all complete messages through b->on_msg
int  db_poll_once(DbBus* b, int timeout_ms);
int  db_dispatch_buffered(DbBus* b);
// wait for a reply to serial (queue other messages to process later via dispatch)
int  db_wait_reply(DbBus* b, uint32_t serial, DbMsg* out, uint8_t* body, int bodycap,
                   int timeout_ms);
// calls
int  db_request_name(DbBus* b, const char* name, uint32_t flags, uint32_t* reply_code);
int  db_add_match(DbBus* b, const char* rule);
int  db_call(DbBus* b, const char* dest, const char* path, const char* iface,
             const char* member, const char* sig, const uint8_t* body, int body_len,
             uint32_t* out_serial);
int  db_reply(DbBus* b, const DbMsg* call, const char* sig, const uint8_t* body,
              int body_len, const int* fds, int n_fds);
int  db_error(DbBus* b, const DbMsg* call, const char* name, const char* text);
int  db_signal(DbBus* b, const char* dest, const char* path, const char* iface,
               const char* member, const char* sig, const uint8_t* body, int body_len);

// message body reader
void db_align(int* p, int a);
int  db_get_u32(const DbMsg* m, int* p, uint32_t* v);
int  db_get_i32(const DbMsg* m, int* p, int32_t* v);
int  db_get_str(const DbMsg* m, int* p, char* out, int cap);
// a{sv} cursor: call db_dict_begin on body pos of the a{sv}; then db_dict_next
struct DbDict { int p, end, valp, nextp; char type[32]; int ok; };
int  db_dict_begin(const DbMsg* m, int start, struct DbDict* d);
int  db_dict_next(const DbMsg* m, struct DbDict* d, char* key, int kcap);
// read a value at d->valp by d->type; dict_next advances past it too
int  db_dict_get_u32(const DbMsg* m, struct DbDict* d, uint32_t* out);
int  db_dict_get_str(const DbMsg* m, struct DbDict* d, char* out, int cap);

// body builder (body offsets are 8 aligned, so alignments match the message)
typedef struct DbBody {
    uint8_t b[4096];
    int len;
    int over;
} DbBody;
void bb_init(DbBody* w);
void bb_align(DbBody* w, int a);
void bb_u8(DbBody* w, uint8_t v);
void bb_u32(DbBody* w, uint32_t v);
void bb_i32(DbBody* w, int32_t v);
void bb_str(DbBody* w, const char* s);
void bb_sig(DbBody* w, const char* s);
void bb_bytes(DbBody* w, const void* p, int n);
int  bb_dict_open(DbBody* w);           // writes the a{sv} length field and returns the position to patch.
void bb_dict_close(DbBody* w, int lenpos);
void bb_patch_u32(DbBody* w, int pos, uint32_t v);
void bb_dict_key(DbBody* w, const char* key);
void bb_entry_u32(DbBody* w, const char* key, uint32_t v);
void bb_entry_str(DbBody* w, const char* key, const char* s);
int  bb_entry_open(DbBody* w, const char* key, const char* sig);
#endif
