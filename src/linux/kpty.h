#pragma once
// the pty table is devpts style: each pair has its own rings, termios, window size,
// foreground group and lock. the master belongs to the creator, the slave is fds
// 0/1/2, and signals stay per pair. pair 0 is the old console behind kurono.pty=0.

#include "../kernel/types.h"

struct KTermios {                 // the linux x86_64 kernel `struct termios` (36 bytes)
    uint32_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[19];
};

struct KWinsize { uint16_t ws_row, ws_col, ws_xpixel, ws_ypixel; };

namespace Kpty {
    constexpr int MAX_PAIRS   = 32;
    constexpr int LEGACY      = 0;          // the old single session pair

    // pair flags
    constexpr int F_VISIBLE   = 1;          // shows up as /dev/pts/N
    constexpr int F_CAPTURE   = 2;          // kernel capture: raw output, never blocks the writer
    constexpr int F_LOCKED    = 4;          // ptmx pair before unlockpt (TIOCSPTLCK)
    constexpr int F_USERMASTER= 8;          // the master is a user ptmx fd, not the kernel

    // table
    void Init();
    int  Alloc(int cols, int rows, int flags);   // -1 when the table is full
    void Free(int t);                            // the kernel master lets go; frees once no fd uses it
    bool Valid(int t);
    bool Visible(int t);                         // openable as /dev/pts/N
    bool Locked(int t);
    bool IsCapture(int t);
    void SetLocked(int t, bool on);
    void SetPacket(int t, bool on);          // TIOCPKT on the master
    void Reset(int t, int cols, int rows);       // fresh termios, empty rings, no session
    int  CountAlive();
    void SlaveRef(int t, int delta);             // open slave fds
    void MasterRef(int t, int delta);            // open user master fds
    int  SlaveRefs(int t);
    bool SlaveWasOpened(int t);

    // master side
    void MasterWrite(int t, const uint8_t* d, int n);   // keystrokes / pasted text
    int  MasterRead(int t, uint8_t* d, int max);        // program output (and echo)
    bool MasterHasData(int t);
    void Resize(int t, int cols, int rows);             // updates winsize and raises SIGWINCH
    void Hangup(int t);                                 // terminal went away
    bool Hungup(int t);
    int  MasterAvail(int t);

    // slave side
    int  SlaveRead(int t, uint8_t* d, int max);         // >0 bytes, 0 eof, -11 would block
    // the last `max` bytes the slave side wrote (still in the output ring even
    // after the terminal read them), for the exit log.
    int  OutTail(int t, uint8_t* d, int max);
    int  SlaveWrite(int t, const uint8_t* d, int n);    // bytes taken, -11 ring full, -5 hung up
    bool SlaveReadable(int t);
    int  MasterRoom(int t);                             // bytes a master write can bring now
    bool SlaveWritable(int t);
    bool MasterReadable(int t);                         // output waiting or the slave side closed
    bool MasterSlaveGone(int t);
    int  SlaveAvail(int t);

    void GetTermios(int t, KTermios* tio);
    void SetTermios(int t, const KTermios* tio, int how); // how: 0 now, 1 drain, 2 flush input
    void GetWinsize(int t, KWinsize* w);
    void SetWinsize(int t, const KWinsize* w);
    void FlushInput(int t);
    void DropReplies(int t);                   // unread terminal answers (colour, device reports)
    void FlushOutput(int t);
    void DefaultTermios(KTermios* tio);

    // controlling session / foreground group
    int  ForegroundPgrp(int t);
    void SetForegroundPgrp(int t, int pg);
    int  SessionOf(int t);                       // controlling session id, 0 = none
    void SetSession(int t, int sid, int pgrp);   // make t the controlling tty of session sid
    void ClearSession(int t);                    // disassociate
    int  FindBySession(int sid);                 // the pair controlling session sid, -1 none

    // legacy single session (pair 0): the old console model
    bool Begin(int cols, int rows);
    void End();
    bool Active();
    void MasterWrite(const uint8_t* d, int n);
    int  MasterRead(uint8_t* d, int max);
    bool MasterHasData();
    void Resize(int cols, int rows);
    void Hangup();
    bool Hungup();
    int  SlaveRead(uint8_t* d, int max);
    int  SlaveWrite(const uint8_t* d, int n);
    bool SlaveReadable();
    int  SlaveAvail();
    void GetTermios(KTermios* tio);
    void SetTermios(const KTermios* tio, int how);
    void GetWinsize(KWinsize* w);
    void SetWinsize(const KWinsize* w);
    int  ForegroundPgrp();
    void SetForegroundPgrp(int pg);
    void NoteSlaveUser(int pgid);
    void FlushInput();
}

// end of file.
