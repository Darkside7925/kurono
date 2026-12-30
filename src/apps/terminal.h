#pragma once
// kurono os - terminal emulator
//
// tab completion, full ansi colors, a blinking cursor and more shortcuts.

#define TERM_COLS         80
#define TERM_ROWS         25
#define TERM_HIST_MAX     1024
#define TERM_INPUT_MAX    512
#define TERM_SCROLL_BK    2048
#define TERM_TAB_MAX      32
#define SHELL_OUTPUT_BUF  8192

struct TermCell {
    unsigned int ch;     // a unicode code point
    unsigned int fg;
    unsigned int bg;
    bool         bold;
};

struct TermLine {
    TermCell cells[TERM_COLS];
    int len;
};

struct TermInst;   // one per Terminal window, defined in terminal.cpp

class TerminalApp {
public:
    /** global setup (theme, grid metrics); per-window state is made by Open(). */
    static void Init();
    // kurono.termsh=1: every window starts busybox sh on its pty and reaches kernel built-ins through /dev/kexec
    static void SetShellMode(bool on);
    // /system/kbin/<name> for every KuronoShell built-in: a #!/bin/sh stub that runs it
    // through /dev/kexec on the caller's terminal. the ring-3 terminal puts /system/kbin
    // last on its PATH, so its busybox shell has claude, firefox, kpkg, vm... and a real
    // program of the same name still wins. idempotent.
    static void InstallCommandStubs();
    static int  Open();          // ring 3 when kurono.r3apps asks for it, else the kernel build
    static int  OpenKernel();    // the in-kernel build only (scripts, fallback)
    static void Tick();
    // every frame, from the desktop update: damage a window whose smooth scroll or
    // caret blink changed, so the damage-only compositor repaints it.
    static void FrameTick();
    // sched=2: body of terminal worker kernel proc `slot` (0..3): runs one window's
    // queued command, so windows run commands concurrently.
    static void WorkerTick(int slot);
    static bool IsBusy();
    // a window's smooth scroll is still easing: the gfx oracle waits for it.
    static bool IsAnimating();
    /** Programmatic command injection (e.g. GUI autorun): targets the window opened last. */
    static void EnqueueCommand(const char* cmd);

    // window callbacks
    static void Render(void* win, int cx, int cy, int cw, int ch);
    static bool Input(void* win, int mx, int my, bool clicked, char key);

    /** Raw bytes for cooperative shell streaming (no ANSI parse). Goes to the
        window whose command the shell thread is running. */
    static void EmitShellChunk(const char* data, int len);

    // pty mode: while a ring-3 program (claude, busybox sh) runs from a shell
    // command, the terminal is a vt100 screen wired to a kpty session. PtyBegin is called
    // on the shell thread from inside the command; the window input path feeds the
    // master side and Render drains program output into the emulator.
    static bool PtyBegin();
    static void PtyEnd();
    static bool PtyActive();
    static void PtyKeyEvent(int key, bool shift, bool ctrl, bool alt);
    static void PtyPoll();
    static void PtyScroll(int delta);
    static void PastePrimary();   // middle click: primary selection into the focused terminal
    static bool PasteClipboard(); // the clipboard into a focused kernel terminal, typed line or program

private:
    // per-window state lives in a TermInst (see terminal.cpp); the private helpers
    // below take the instance they act on.
    static void InitInst(TermInst* S);
    static void ExecuteInput(TermInst* S);
    static void RunQueued(TermInst* S, int worker);   // sched=2 worker or the shell proc
    static void HistoryUp(TermInst* S);
    static void HistoryDown(TermInst* S);
    static void NewLine(TermInst* S);
    static void ScrollToBottom(TermInst* S);
    static void RenderCell(int sx, int sy, TermCell* cell);
    static void WritePrompt(TermInst* S);
    static void TabComplete(TermInst* S);
    static void Write(TermInst* S, const char* text);
    static void WriteChar(TermInst* S, char c);
    static void WriteLn(TermInst* S, const char* text);
    static void Clear(TermInst* S);
    static void SetColor(TermInst* S, unsigned int fg, unsigned int bg);
    static void SetBold(TermInst* S, bool b);
};
