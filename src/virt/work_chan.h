// the shared block between a kurono and the kurono it tests. the hypervisor writes it before the
// guest starts and names it with multiboot2 tag 0x4B43, which no other loader writes, so guest
// side stays off on real hardware. one request at a time, both sides poll.
#pragma once
#include <stdint.h>

#define WORK_TAG 0x4B43u                       // u64 address, u32 length, u32 version
constexpr uint32_t WORK_VER   = 1;
constexpr uint32_t WORK_LEN   = 1u << 20;      // the whole block
constexpr uint32_t WORK_REQ   = 4096;          // where the request's bytes start
constexpr uint32_t WORK_REQ_N = 256u * 1024;
constexpr uint32_t WORK_ANS   = 512u * 1024;   // where the answer's bytes start
constexpr uint32_t WORK_ANS_N = 256u * 1024;
constexpr uint32_t WORK_LOG   = 768u * 1024;   // the guest's log, a ring: one exit per letter on com1 is slow
constexpr uint32_t WORK_LOG_N = 256u * 1024;   // a power of two

enum WorkOp : uint32_t {
    WORK_PING = 0,
    WORK_SH   = 1,      // a kernel shell line; the answer is what it printed
    WORK_RUN  = 2,      // a linux shell script, arg = seconds at most
    WORK_EV   = 3,      // input, one event per line: m X Y | b l|r|m 0|1 | w N | k USAGE 0|1 | s MS
    WORK_UI   = 4,      // the text on the screen with its places
    WORK_PUT  = 5,      // path\0 bytes; arg = offset (0 starts the file)
    WORK_GET  = 6,      // path; arg = offset; rc = file size
};

struct WorkChan {
    char     magic[8];               // "KWCHAN1"
    uint32_t version, len;
    volatile uint32_t req_seq;       // raised last by the host
    uint32_t req_op, req_len, req_arg;
    volatile uint32_t ans_seq;       // = req_seq once the answer stands
    int32_t  ans_rc;
    uint32_t ans_len, pad;
    volatile uint32_t beat;          // once a second
    volatile uint32_t up;            // 1 means the agent runs, 2 means the desktop is there.
    volatile uint32_t log_head;      // bytes the guest wrote so far
    volatile uint32_t log_tail;      // bytes the host took
};

// end of file.
