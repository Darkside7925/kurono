// media_spawn.h: start /usr/bin/ffmpeg with its output on pipes (ring 3). fork, not posix_spawn:
// a vfork from this multi-threaded program left the children unable to exec (exit 127).
#pragma once
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <errno.h>
#include <stdio.h>

static inline pid_t mp_spawn(char* const av[], int* out_fd, int* err_fd) {
    int o[2] = { -1, -1 }, e[2] = { -1, -1 };
    if (out_fd && pipe2(o, O_CLOEXEC) != 0) return -1;
    if (err_fd && pipe2(e, O_CLOEXEC) != 0) { if (out_fd) { close(o[0]); close(o[1]); } return -1; }
    pid_t pid = fork();
    if (pid == 0) {
        if (out_fd) dup2(o[1], 1);
        if (err_fd) dup2(e[1], 2);
        else dup2(2, 2);
        for (int fd = 3; fd < 64; fd++) close(fd);   // the decoder gets none of the window's sockets
        execv("/usr/bin/ffmpeg", av);
        fprintf(stderr, "[media] ffmpeg exec: errno %d\n", errno);
        dprintf(1, "");
        _exit(127);
    }
    if (out_fd) { close(o[1]); if (pid < 0) close(o[0]); else *out_fd = o[0]; }
    if (err_fd) { close(e[1]); if (pid < 0) close(e[0]); else *err_fd = e[0]; }
    return pid;
}
// end a decoder. one that already finished is only collected: a kill sent to it took the
// player's own window connection down (seen when a video ran out and the next one started).
static inline void mp_end(pid_t pid) {
    if (pid <= 0 || waitpid(pid, nullptr, WNOHANG) != 0) return;
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
}
// end of file.
