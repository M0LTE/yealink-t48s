// SPDX-License-Identifier: AGPL-3.0-or-later
/* libt48: the microphone (API level 7, docs/app-protocol.md). The audio
 * service writes the base microphone into a ring in memory shared with the
 * app, 20 ms at a time, and never waits: where we have read to is kept here
 * and nowhere else, and reading too slowly loses the oldest samples. MIC on
 * the socket asks the shell to switch it on and off. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include "t48.h"

void t48_send_msg(int type, const void *payload, int len);   /* app.c */

static volatile struct t48_mic_ring *ring, *mapped;   /* mapped once; ring is NULL while the microphone is closed */
static const int16_t *data;
static uint32_t frames, rd;
static unsigned lost;

static void ask(int on)
{
    struct t48_msg_mic m = {(uint8_t)on, {0}};
    t48_send_msg(T48_MSG_MIC, &m, sizeof m);
}

int t48_mic_open(void)
{
    const char *fd = getenv(T48_ENV_MIC);
    struct stat st;

    if (ring) return 0;
    if (!mapped) {
        /* the size and place of the samples are the protocol's, whatever the header says */
        if (!fd || fstat(atoi(fd), &st) < 0 || st.st_size < (off_t)sizeof(struct t48_mic_ring)) return -1;
        void *m = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, atoi(fd), 0);
        if (m == MAP_FAILED) return -1;
        struct t48_mic_ring h;
        memcpy(&h, m, sizeof h);
        if (h.frames < 1024 || (h.frames & (h.frames - 1)) || h.data < sizeof h || h.data > (size_t)st.st_size ||
            h.frames > ((size_t)st.st_size - h.data) / 2) {
            munmap(m, (size_t)st.st_size);
            return -1;
        }
        mapped = m;
        data = (const int16_t *)((const char *)m + h.data);
        frames = h.frames;
    }
    ring = mapped;
    rd = ring->wr;   /* from now: nothing old */
    lost = 0;
    ask(1);
    return 0;
}

void t48_mic_close(void)
{
    if (!ring) return;
    ask(0);
    ring = NULL;
}

int t48_mic_rate(void) { return T48_MIC_RATE; }
int t48_mic_live(void) { return ring && ring->state == T48_MIC_ON; }
unsigned t48_mic_lost(void) { return lost; }

int t48_mic_available(void)
{
    if (!ring) return 0;
    uint32_t n = ring->wr - rd;
    if (n > frames) {
        /* lapped: the oldest are gone. Keep the newest half ring, so the next write does not lap us again at once. */
        lost += n - frames / 2;
        rd = ring->wr - frames / 2;
        n = frames / 2;
    }
    return (int)n;
}

int t48_mic_read(int16_t *s, int max)
{
    if (!ring) return -1;
    int n = t48_mic_available();
    if (n > max) n = max;
    if (n <= 0) return 0;
    __asm__ __volatile__("" ::: "memory");   /* wr first, then the samples it covers */
    uint32_t at = rd & (frames - 1), first = frames - at;
    if (first > (uint32_t)n) first = (uint32_t)n;
    memcpy(s, data + at, first * sizeof *s);
    memcpy(s + first, data, ((uint32_t)n - first) * sizeof *s);
    /* the service may have lapped us while we copied: what it overwrote is lost too */
    uint32_t behind = ring->wr - rd;
    rd += (uint32_t)n;
    if (behind > frames) { lost += behind - frames; }
    return n;
}

int t48_mic_wait(int n, int timeout_ms)
{
    if (!ring) return 0;
    long long until = t48_now_us() + (long long)timeout_ms * 1000;
    for (;;) {
        int have = t48_mic_available();
        long long left = until - t48_now_us();
        if (have >= n || left <= 0) return have;
        if (left > 50000) left = 50000;   /* look again now and then: the service may have gone */
        uint32_t wr = ring->wr;
        ring->waiting = 1;
        if (ring->wr != wr) continue;
#ifdef SYS_futex_time64
        struct { int64_t sec, nsec; } ts = {left / 1000000, left % 1000000 * 1000};
        long nr = SYS_futex_time64;
#else
        struct timespec ts = {(time_t)(left / 1000000), (long)(left % 1000000 * 1000)};
        long nr = SYS_futex;
#endif
        if (syscall(nr, (void *)&ring->wr, FUTEX_WAIT, wr, &ts, NULL, 0) < 0 && errno == ENOSYS) {
            struct timespec nap = {0, 5000000};
            nanosleep(&nap, NULL);
        }
    }
}
