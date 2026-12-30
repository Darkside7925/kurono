// kwl-audio: the alpine guest's audio output path.
//
// pulseaudio (or pipewire-pulse) plays into module-pipe-sink, which writes
// raw pcm into /run/kurono-audio. this helper reads that fifo, puts /dev/hvc3
// in raw mode and forwards the bytes to kurono's virtio console audio channel,
// where virt/vaudio.cpp feeds them to the normal kurono mixer.
//
// one 16 byte header goes out when the channel opens:
//   magic "KWAU", version 1, sample format (kurono AudioFormat code, 1=s16le),
//   channels (u16 le), rate (u32 le), reserved u32.
// after that the stream is plain interleaved pcm, exactly what the pipe sink
// was configured with.
//
// build: musl-gcc -static -O2 -Wall -o kwl-audio kwl-audio.c
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define FMT_S16_LE 1

static void put16(uint8_t *p, unsigned v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; }
static void put32(uint8_t *p, unsigned v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff; }

static int open_retry(const char *path, int flags, int tries, int delay_ms) {
    for (int i = 0; i < tries; i++) {
        int fd = open(path, flags | O_CLOEXEC);
        if (fd >= 0) return fd;
        if (errno != ENOENT && errno != ENXIO) return -1;
        usleep((useconds_t)delay_ms * 1000);
    }
    return -1;
}

static int write_all(int fd, const uint8_t *b, size_t n) {
    while (n) {
        ssize_t k = write(fd, b, n);
        if (k < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) {
                struct pollfd p = { .fd = fd, .events = POLLOUT };
                poll(&p, 1, 100);
                continue;
            }
            return -1;
        }
        b += k;
        n -= (size_t)k;
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *dev = "/dev/hvc3";
    const char *fifo = "/run/kurono-audio";
    int verbose = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "-d") && i + 1 < argc) dev = argv[++i];
        else if (!strcmp(argv[i], "-f") && i + 1 < argc) fifo = argv[++i];
    }
    signal(SIGPIPE, SIG_IGN);

    // the virtio console device exists from boot, but the guest may start this
    // service before udev has made the node.
    int hvc = open_retry(dev, O_RDWR | O_NOCTTY, 100, 100);
    if (hvc < 0) { perror(dev); return 1; }
    struct termios tio;
    if (tcgetattr(hvc, &tio) == 0) {
        cfmakeraw(&tio);
        tio.c_cc[VMIN] = 1;
        tio.c_cc[VTIME] = 0;
        tcsetattr(hvc, TCSANOW, &tio);
    }

    uint8_t hdr[16];
    hdr[0] = 'K'; hdr[1] = 'W'; hdr[2] = 'A'; hdr[3] = 'U';
    hdr[4] = 1;                 // version
    hdr[5] = FMT_S16_LE;        // format
    put16(hdr + 6, 2);          // channels
    put32(hdr + 8, 48000);      // rate
    put32(hdr + 12, 0);         // reserved
    if (write_all(hvc, hdr, sizeof(hdr)) < 0) { perror("hvc header"); return 1; }
    if (verbose) fprintf(stderr, "kwl-audio: %s -> %s, s16le 48000 Hz 2 ch\n", fifo, dev);

    // module-pipe-sink creates the fifo itself. keep trying until it does;
    // the pipe sink drops its own output until a reader shows up.
    int in = open_retry(fifo, O_RDWR | O_NONBLOCK, 600, 100);
    if (in < 0) { perror(fifo); return 1; }
    if (verbose) fprintf(stderr, "kwl-audio: fifo open\n");

    // the fifo defaults to 64 kb = 0.34 s of audio sitting between pulse and
    // this helper, which pulse cannot see (the pipe sink reports no latency),
    // so the video ran that far ahead of the sound. shrink it to one page
    // (21 ms). KWL_PIPE_BYTES=0 keeps the kernel default.
    {
        const char *e = getenv("KWL_PIPE_BYTES");
        int want = e ? atoi(e) : 4096;
        if (want > 0 && fcntl(in, F_SETPIPE_SZ, want) < 0 && verbose) perror("F_SETPIPE_SZ");
    }

    uint8_t buf[2048];      // 10 ms per hvc write at this buffer size
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) {
                struct pollfd p = { .fd = in, .events = POLLIN };
                poll(&p, 1, 200);
                continue;
            }
            perror("fifo read");
            return 1;
        }
        if (n == 0) { usleep(100000); continue; }
        if (write_all(hvc, buf, (size_t)n) < 0) {
            perror("hvc write");
            // the host side may have gone away (vm stopped). wait for it to
            // come back instead of spinning on a dead console.
            usleep(200000);
        }
    }
}

// end of file.
