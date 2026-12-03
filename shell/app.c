// SPDX-License-Identifier: AGPL-3.0-or-later
/* t48-shell: the one running app. Starts it with a socket and a shared screen
 * buffer, speaks the shell side of the app protocol (docs/app-protocol.md),
 * pauses, freezes, resumes and stops it, and notices when it dies.
 *
 * Flipping (level 3): the app is also lent whole pictures of the screen. Where
 * the screen can show them itself (the phone: be_fb.c, /dev/t48flip) a FLIP
 * costs no copy and FLIPPED follows the screen's own refresh. Anywhere else
 * (the simulator, the T46S, a picture that is fitted to the screen) they are
 * a file in memory, a FLIP is one copy, and FLIPPED comes sixty times a second.
 *
 * The app's picture is the T48S's 800x480 whatever the screen, fitted to a
 * smaller one by the backend; an app whose manifest says "screen": "any"
 * (level 6) gets the screen's own size.
 *
 * Serial ports (level 8): an app with the "serial" permission is told which USB
 * serial ports are plugged in, and is passed the one it asks for, opened by the
 * shell (ports.c), over its socket. */
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "shell.h"

#define START_MS 5000   /* an app that has not answered START by then is killed */
#define GRACE_MS 1000   /* between PAUSE and freezing, and between QUIT and killing */
#define COPY_BUFFERS 3       /* flip buffers where the screen has none of its own: as many as the phone */
#define COPY_PERIOD_US 16667 /* and how often they are shown */
#define FLIP_LATE_US 100000  /* a screen that has not shown a flip by then is not going to say */
#define PORTS_MS 500         /* how often sysfs is looked at for serial ports, while an app may have them */

static struct {
    enum app_state state;
    pid_t pid;
    int sock;
    uint32_t *buf;
    int w, h;                 /* its picture: the screen's size, or APP_W x APP_H */
    size_t bytes;             /* and that picture's bytes */
    char id[64], name[64];
    char dir[256];            /* its folder, and which folder that was when it started */
    dev_t dir_dev;
    ino_t dir_ino;
    char modules_sig[2048];   /* its modules' folders when it started (manifest_modules_now) */
    long long deadline;       /* for STARTING, PAUSING and QUITTING */
    const char *kill_reason;  /* set when the shell kills it for misbehaving */
    int flip_late;            /* the screen has failed to report a flip, and the log says so */
    int sound_fd;             /* its sound ring (level 4), ours to hand to the audio service; -1: it has no sound */
    int sound_told;           /* what the audio service was last told: T48AC_APP_*, -1: nothing, it has not got the ring */
    int api;                  /* the level it answered READY with */
    int lamps;                /* 1: it may set the lamps (level 5, the "lamps" permission); 2: it tried without, and the log says so */
    int mic_fd;               /* its microphone ring (level 7), ours to hand to the audio service; -1: it has no microphone */
    int mic_told;             /* what the audio service was last told: T48AC_MIC_*, -1: nothing, it has not got the ring */
    int mic_want;             /* the app has asked for the microphone (MIC 1); 2: asked without the permission, and the log says so */
    int phone;                /* 1: it may have the phone keys (level 7, the "override-phone" permission); 2: it sent ROUTE without, and the log says so */
    int route;                /* T48_ROUTE_* it asked for */
    int route_told;           /* what the audio service was last told: T48AC_ROUTE_*, -1: nothing since it (re)connected */
    int calls;                /* it shows incoming calls itself (CALLS 1) */
    int volume;               /* level 10: its own volume (VOLUME), -1: it has not sent one, and the owner's Apps volume applies */
    int serial;               /* 1: it may have serial ports (level 8, the "serial" permission); 2: it asked without, and the log says so */
    long long ports_next;     /* ms: the next look for serial ports; 0: not looking (no permission, or below level 8) */
    uint32_t *flip_map;       /* the flip buffers, where the shell copies them; NULL: the screen shows them itself */
    int flip_count;
    size_t flip_size;
    unsigned flip_period;     /* microseconds */
    int flip_now;             /* the buffer of its last FLIP, -1: it draws by DAMAGE */
    int flip_wait;            /* the buffer whose FLIPPED is owed, -1: none */
    long long flip_due;       /* microseconds: when a copied flip is shown, or when we stop waiting for the screen */
    unsigned flip_frame;
    unsigned char rx[1024];
    size_t rx_n;
} app = {.sock = -1, .sound_fd = -1, .mic_fd = -1, .volume = -1};
static int volume_told = -1;   /* the Apps volume the audio service was last given from here, -1: none */

static char errbuf[200];

const char *app_error(void) { return errbuf; }
enum app_state app_state(void) { return app.state; }
const char *app_id(void) { return app.state == APP_NONE ? "" : app.id; }
int app_fd(void) { return app.state == APP_NONE ? -1 : app.sock; }

/* Has the running app been removed or replaced (by the web page, or t48-app
 * from SSH)? Both rename its folder away, so the folder of that name is then
 * missing or another one. */
int app_folder_changed(void)
{
    struct stat st;
    char paths[2048], sig[sizeof app.modules_sig];
    if (app.state == APP_NONE) return 0;
    if (stat(app.dir, &st) < 0 || st.st_dev != app.dir_dev || st.st_ino != app.dir_ino) return 1;
    /* a module of it installed, updated or removed (level 9): it runs them, so it starts again with the new set */
    manifest_modules_now(opt.apps, app.id, paths, sizeof paths, sig, sizeof sig);
    return strcmp(sig, app.modules_sig) != 0;
}
const uint32_t *app_pixels(void) { return app.buf; }
int app_w(void) { return app.w; }
int app_h(void) { return app.h; }

/* A file nobody else can open, to share with the app: the screen buffer, the
 * fonts. Kernel 3.6 has no memfd, so: a temporary file on a RAM disk, unlinked
 * at once. */
static int make_file(const char *what, size_t size)
{
    static const char *dirs[] = {NULL, "/dev/shm", "/run", "/tmp"};
    dirs[0] = getenv("T48_RUNDIR");
    for (unsigned i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        char path[200];
        if (!dirs[i]) continue;
        snprintf(path, sizeof path, "%s/t48-%s-XXXXXX", dirs[i], what);
        int fd = mkstemp(path);
        if (fd < 0) continue;
        unlink(path);
        if (ftruncate(fd, (off_t)size) == 0) return fd;
        close(fd);
    }
    return -1;
}

/* the font file, for the app to map (docs/app-protocol.md): -1 if it cannot be made */
static int make_fonts(void)
{
    size_t n;
    unsigned char *b = ui_fonts_file(&n);
    int fd = b ? make_file("fonts", n) : -1;
    if (fd >= 0 && pwrite(fd, b, n, 0) != (ssize_t)n) { close(fd); fd = -1; }
    free(b);
    return fd;
}

/* ---------- sound (level 4) ---------- */

/* The ring an app writes its sound into and the audio service plays from
 * (struct t48_sound_ring, docs/app-protocol.md). A memfd sealed against
 * changing size: the audio service maps it too, and must not be at the mercy
 * of an app that cuts the file short. -1 where the kernel has no memfd (3.6):
 * the app then has no sound. */
static int make_sound(void)
{
    struct t48_sound_ring r = {T48_SOUND_MAGIC, T48_SOUND_RATE, T48AC_APP_FRAMES, T48AC_APP_DATA, 0, T48_SOUND_OFF, 0, 0, 0, 0};
    int fd = memfd_create("t48-sound", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return -1;
    if (ftruncate(fd, T48AC_APP_BYTES) < 0 || pwrite(fd, &r, sizeof r, 0) != (ssize_t)sizeof r ||
        fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int app_sound(void) { return app.state == APP_RUNNING && app.sound_fd >= 0; }

static void mic_sync(void);
static void route_sync(void);
static void hook_tell(void);
static void send_msg(int type, const void *payload, size_t len);

/* Tell the audio service where the app is: in front (played), off the screen
 * (silent, at once), or gone. Only when that changes. */
static void sound_sync(void)
{
    int want = app.state == APP_NONE ? T48AC_APP_GONE
             : app.state == APP_STARTING || app.state == APP_RUNNING ? T48AC_APP_FRONT : T48AC_APP_PAUSED;
    if (app.sound_fd < 0 || want == app.sound_told || !audioc_connected()) return;
    if (app.sound_told < 0 && want == T48AC_APP_GONE) return;
    audioc_app(want, app.sound_told < 0 ? app.sound_fd : -1);
    app.sound_told = want;
}

void app_sound_link(void)
{
    volume_told = -1;
    app.sound_told = -1;
    sound_sync();
    app.route_told = -1;
    app.mic_told = -1;
    mic_sync();
}

/* ---------- the phone keys (level 7) ---------- */

/* Does the app have the hook, Speaker, Headset and Mute now? Only with the
 * permission, only one that knows level 7, and only in front: a call ringing
 * pauses it, which gives them back. */
int app_phone_keys(void)
{
    return app.state == APP_RUNNING && app.phone == 1 && app.api >= 7;
}

/* ---------- the volume (level 10) ---------- */

/* Does the app hold its own volume now: it has sent VOLUME, and is in front */
int app_volume_keys(void)
{
    return app.state == APP_RUNNING && app.api >= 10 && app.volume >= 0;
}

/* The level the audio service plays app sound at: the app's own while it holds
 * one, else the owner's Apps volume (shared). audioc_volume asks this. */
int app_volume_for(int shared)
{
    return app_volume_keys() ? app.volume : shared;
}

/* Give the audio service the level that applies now, when that has changed:
 * the app came to the front or left it, or sent VOLUME */
static void volume_sync(void)
{
    int shared = phone_volume(T48AC_VOL_APP), want = app_volume_for(shared);
    if (want == volume_told || !audioc_connected()) return;
    audioc_volume(T48AC_VOL_APP, shared);
    volume_told = want;
}

/* Tell the audio service where the app in front is heard (APPROUTE): what it
 * asked for while it has the phone keys, else the loudspeaker. Only when that
 * changes. Losing the keys forgets the route: the app was told every key is
 * up, and asks again when it is back. */
static void route_sync(void)
{
    volume_sync();   /* the same moments: the volume follows the app's state too */
    if (!app_phone_keys()) {
        phone_app_lost();   /* a call it was showing becomes the phone's */
        app.route = T48_ROUTE_SPEAKER;
    }
    int want = !app_phone_keys() ? T48AC_ROUTE_NONE
             : app.route == T48_ROUTE_HANDSET ? T48AC_ROUTE_HANDSET
             : app.route == T48_ROUTE_HEADSET ? T48AC_ROUTE_HEADSET : T48AC_ROUTE_NONE;
    if (want == app.route_told || !audioc_connected()) return;
    audioc_approute(want);
    app.route_told = want;
}

/* An incoming call while it has the phone keys: it shows it (CALLS 1), or the
 * phone turns it away */
int app_takes_calls(void) { return app_phone_keys() && app.calls; }

void app_call_notify(int ringing, const char *number, const char *name)
{
    struct t48_msg_call c;
    if (app.state == APP_NONE || app.api < 7) return;
    memset(&c, 0, sizeof c);
    c.state = ringing ? T48_CALL_RINGING : T48_CALL_GONE;
    snprintf(c.number, sizeof c.number, "%s", number ? number : "");
    snprintf(c.name, sizeof c.name, "%s", name ? name : "");
    send_msg(T48_MSG_CALL, &c, sizeof c);
}

/* A handset already lifted when the app has the keys again is a press */
static void hook_tell(void)
{
    if (app_phone_keys() && phone_hook_off()) app_key(T48_KEY_HOOK, 1);
}

/* ---------- the microphone (level 7) ---------- */

/* The ring the audio service writes the base microphone into and the app
 * reads from (struct t48_mic_ring, docs/app-protocol.md). Sealed against
 * changing size for the same reason as the sound ring; the service writes the
 * header again when it takes it. -1 where the kernel has no memfd. */
static int make_mic(void)
{
    struct t48_mic_ring r = {T48_MIC_MAGIC, T48_MIC_RATE, T48AC_MIC_FRAMES, T48AC_MIC_DATA, 0, T48_MIC_OFF, 0};
    int fd = memfd_create("t48-mic", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return -1;
    if (ftruncate(fd, T48AC_MIC_BYTES) < 0 || pwrite(fd, &r, sizeof r, 0) != (ssize_t)sizeof r ||
        fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Tell the audio service whether to write the microphone: only while the app
 * has asked and is in front. Off the screen it stops at once, not when the app
 * is frozen. Only when that changes. */
static void mic_sync(void)
{
    route_sync();   /* the same moments: the app's route follows its state too */
    int want = app.state == APP_NONE ? T48AC_MIC_GONE
             : (app.state == APP_STARTING || app.state == APP_RUNNING) && app.mic_want == 1 ? T48AC_MIC_ON : T48AC_MIC_OFF;
    if (app.mic_fd < 0 || want == app.mic_told || !audioc_connected()) return;
    if (app.mic_told < 0 && want == T48AC_MIC_GONE) return;
    audioc_mic(want, app.mic_told < 0 ? app.mic_fd : -1);
    app.mic_told = want;
}

/* ---------- lamps (level 5) ---------- */

/* May the app touch the lamps now? Only with the permission, and only in front. */
static int lamps_ok(void)
{
    if (app.lamps == 0) {
        logmsg("app %s set a lamp without the lamps permission: ignored", app.id);
        app.lamps = 2;
    }
    return app.lamps == 1 && app.state == APP_RUNNING;
}

static void kill_app(int sig)
{
    if (app.pid > 0) {
        kill(-app.pid, sig);
        if (sig == SIGKILL) kill(-app.pid, SIGCONT);
    }
}

static void misbehaved(const char *why)
{
    if (!app.kill_reason) app.kill_reason = why;
    logmsg("app %s %s: killing it", app.id, why);
    kill_app(SIGKILL);
}

static void send_msg(int type, const void *payload, size_t len)
{
    unsigned char b[300];
    struct t48_msg_hdr h = {(uint16_t)type, (uint16_t)len};
    if (app.state == APP_NONE || app.sock < 0 || len > sizeof b - sizeof h) return;
    memcpy(b, &h, sizeof h);
    if (len) memcpy(b + sizeof h, payload, len);
    ssize_t k = send(app.sock, b, sizeof h + len, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (k == (ssize_t)(sizeof h + len)) return;
    /* The socket's queue is full: the app has not read its events for a long
     * time. (A partial write cannot be told apart and is as bad.) */
    if (k >= 0 || errno == EAGAIN || errno == EWOULDBLOCK) misbehaved("Not responding");
    /* any other error: the app has gone, and SIGCHLD will tell us */
}

/* send_msg with an open file passed alongside (SCM_RIGHTS); fd -1: none */
static void send_msg_fd(int type, const void *payload, size_t len, int fd)
{
    unsigned char b[64];
    struct t48_msg_hdr h = {(uint16_t)type, (uint16_t)len};
    if (fd < 0) { send_msg(type, payload, len); return; }
    if (app.state == APP_NONE || app.sock < 0 || len > sizeof b - sizeof h) return;
    memcpy(b, &h, sizeof h);
    if (len) memcpy(b + sizeof h, payload, len);
    struct iovec iov = {b, sizeof h + len};
    union { struct cmsghdr c; char space[CMSG_SPACE(sizeof(int))]; } ctl;
    memset(&ctl, 0, sizeof ctl);
    struct msghdr mh = {0};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = ctl.space;
    mh.msg_controllen = sizeof ctl.space;
    struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
    ssize_t k = sendmsg(app.sock, &mh, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (k == (ssize_t)(sizeof h + len)) return;
    if (k >= 0 || errno == EAGAIN || errno == EWOULDBLOCK) misbehaved("Not responding");
}

/* ---------- serial ports (level 8) ---------- */

/* Tell the app of every port that has come or gone since it was last told. */
static void ports_tell(void)
{
    struct shell_port *p = ports_all();
    for (int i = 0; i < PORTS_MAX; i++) {
        if (!p[i].id || p[i].told == p[i].present) continue;
        struct t48_msg_port m;
        memset(&m, 0, sizeof m);
        m.id = (uint16_t)p[i].id;
        m.present = (uint8_t)p[i].present;
        if (p[i].present) {
            m.iface = (uint8_t)p[i].iface;
            m.vid = (uint16_t)p[i].vid;
            m.pid = (uint16_t)p[i].pid;
            memcpy(m.name, p[i].name, sizeof m.name);
            memcpy(m.driver, p[i].driver, sizeof m.driver);
            memcpy(m.manufacturer, p[i].manufacturer, sizeof m.manufacturer);
            memcpy(m.product, p[i].product, sizeof m.product);
            memcpy(m.serial, p[i].serial, sizeof m.serial);
        }
        send_msg(T48_MSG_PORT, &m, sizeof m);
        p[i].told = p[i].present;
    }
    ports_drop_gone();
}

/* PORT_OPEN: the port, opened here, or why not */
static void port_open(const struct t48_msg_port_open *o)
{
    struct t48_msg_port_opened r = {o->id, T48_PORT_REFUSED};
    int fd = -1, result = T48_PORT_REFUSED;
    if (app.serial != 1) {
        if (app.serial == 0) logmsg("app %s asked for a serial port without the serial permission: refused", app.id);
        app.serial = 2;
    } else {
        fd = ports_open(o->id, &result);
        if (fd >= 0) logmsg("app %s has port %d", app.id, o->id);
    }
    r.result = (uint16_t)result;
    send_msg_fd(T48_MSG_PORT_OPENED, &r, sizeof r, fd);
    if (fd >= 0) close(fd);   /* the app's copy is the port now */
}

/* ---------- flipping ---------- */

int app_flip(void) { return app.state == APP_NONE ? -1 : app.flip_now; }

static const uint32_t *flip_pixels(int n) { return (const uint32_t *)((const char *)app.flip_map + (size_t)n * app.flip_size); }

static void send_flipped(int n, unsigned frame, long long time_us)
{
    struct t48_msg_flipped f = {(uint16_t)n, 0, frame, (uint64_t)time_us};
    send_msg(T48_MSG_FLIPPED, &f, sizeof f);
    app.flip_wait = -1;
}

/* the app's last flip, on the screen: now, as it comes back to the front */
void app_flip_show(void)
{
    if (app.state == APP_NONE || app.flip_now < 0) return;
    if (app.flip_map) shell_screen_flush(flip_pixels(app.flip_now), app.w, app.h);
    else shell_backend()->flip_show(app.flip_now);
}

static void flip(int n)
{
    long long now = t48_now_us();
    if (app.flip_wait >= 0) send_flipped(app.flip_wait, app.flip_frame, now);   /* overtaken: never shown */
    app.flip_now = n;
    if (app.state != APP_RUNNING || !shell_app_flip()) {
        /* off the screen: nothing to wait for. It is shown when the app is back in front. */
        send_flipped(n, app.flip_frame, now);
        return;
    }
    app.flip_wait = n;
    if (app.flip_map) {
        app.flip_due = (now / app.flip_period + 1) * app.flip_period;
    } else {
        shell_backend()->flip_show(n);
        app.flip_due = now + FLIP_LATE_US;
    }
}

/* the screen says buffer n is showing */
void app_flipped(int n, unsigned frame, long long time_us)
{
    if (app.state == APP_NONE) return;
    app.flip_frame = frame;
    if (app.flip_wait == n) send_flipped(n, frame, time_us);
}

int app_launch(const struct manifest *m)
{
    int sv[2], buf_fd, fonts_fd, flip_fd = -1, flip_count = 0, flip_ours = 0, sound_fd = -1, mic_fd = -1;
    size_t flip_size = 0;
    unsigned flip_period = 0;
    uint32_t *flip_map = NULL;
    char path[400], data[400], conf[400];
    int w = m->any_screen ? SW : APP_W, h = m->any_screen ? SH : APP_H;
    size_t bytes = (size_t)w * (size_t)h * 4;

    if (app.state != APP_NONE) { snprintf(errbuf, sizeof errbuf, "Another app is running"); return -1; }
    snprintf(path, sizeof path, "%s/%s", m->dir, m->exec);
    if (access(path, X_OK) < 0) {
        snprintf(errbuf, sizeof errbuf, "Program missing: %s", m->exec);
        return -1;
    }
    buf_fd = make_file("screen", bytes);
    if (buf_fd < 0) { snprintf(errbuf, sizeof errbuf, "No memory for the screen"); return -1; }
    fonts_fd = make_fonts();   /* an app that gets none still has B612 */
    uint32_t *buf = mmap(NULL, bytes, PROT_READ, MAP_SHARED, buf_fd, 0);
    if (buf == MAP_FAILED || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) {
        snprintf(errbuf, sizeof errbuf, "Out of memory");
        if (buf != MAP_FAILED) munmap(buf, bytes);
        close(buf_fd);
        if (fonts_fd >= 0) close(fonts_fd);
        return -1;
    }

    /* flip buffers: the screen's own if it has them and the picture is the screen's size, otherwise a file as
     * big as three pictures, which uses no memory until an app draws in it */
    const struct backend *be = shell_backend();
    if (w == SW && h == SH && be->flip_info && be->flip_info(&flip_fd, &flip_count, &flip_size, &flip_period) == 0) {
        be->flip_clear();   /* the last app's pictures, and anything of its that is still running loses the buffers */
    } else if ((flip_fd = make_file("flip", COPY_BUFFERS * bytes)) >= 0) {
        flip_map = mmap(NULL, COPY_BUFFERS * bytes, PROT_READ, MAP_SHARED, flip_fd, 0);
        if (flip_map == MAP_FAILED) { close(flip_fd); flip_fd = -1; flip_map = NULL; }
        else { flip_ours = 1; flip_count = COPY_BUFFERS; flip_size = bytes; flip_period = COPY_PERIOD_US; }
    }
    if (flip_fd < 0) flip_count = 0;
    if (manifest_may(m, "audio-out") && (sound_fd = make_sound()) < 0) logmsg("app %s: no sound: %s", m->id, strerror(errno));
    if (manifest_may(m, "audio-in") && (mic_fd = make_mic()) < 0) logmsg("app %s: no microphone: %s", m->id, strerror(errno));

    /* its modules (level 9), which it runs itself: where they are, and how they were when it started */
    char modules[2048], modules_sig[sizeof app.modules_sig];
    manifest_modules_now(opt.apps, m->id, modules, sizeof modules, modules_sig, sizeof modules_sig);

    /* the app's own folder */
    uid_t uid = manifest_uid(m->id);
    mkdir(opt.data, 0755);
    snprintf(data, sizeof data, "%s/%s", opt.data, m->id);
    mkdir(data, 0700);
    if (geteuid() == 0 && chown(data, uid, uid) < 0) logmsg("chown %s: %s", data, strerror(errno));
    /* the app is started in its own folder, so the name it is given must not depend on ours (the simulator's is relative) */
    char full[PATH_MAX];
    if (data[0] != '/' && realpath(data, full) && strlen(full) < sizeof data) strcpy(data, full);

    pid_t pid = fork();
    if (pid < 0) {
        snprintf(errbuf, sizeof errbuf, "Cannot start: %s", strerror(errno));
        munmap(buf, bytes);
        close(buf_fd); close(sv[0]); close(sv[1]);
        if (fonts_fd >= 0) close(fonts_fd);
        if (flip_ours) munmap(flip_map, COPY_BUFFERS * bytes);
        if (flip_fd >= 0) close(flip_fd);
        if (sound_fd >= 0) close(sound_fd);
        if (mic_fd >= 0) close(mic_fd);
        return -1;
    }
    if (pid == 0) {
        char num[16];
        setpgid(0, 0);
        /* socket on 3, buffer on 4, fonts on 5, flip buffers on 6, the sound ring on 7, the microphone ring on 8,
         * nothing else of ours */
        int s = fcntl(sv[1], F_DUPFD, 10), b = fcntl(buf_fd, F_DUPFD, 10), f = fonts_fd < 0 ? -1 : fcntl(fonts_fd, F_DUPFD, 10);
        int fl = flip_fd < 0 ? -1 : fcntl(flip_fd, F_DUPFD, 10);
        int sn = sound_fd < 0 ? -1 : fcntl(sound_fd, F_DUPFD, 10);
        int mc = mic_fd < 0 ? -1 : fcntl(mic_fd, F_DUPFD, 10);
        dup2(s, 3);
        dup2(b, 4);
        if (f >= 0) dup2(f, 5); else close(5);
        if (fl >= 0) dup2(fl, 6); else close(6);
        if (sn >= 0) dup2(sn, 7); else close(7);
        if (mc >= 0) dup2(mc, 8); else close(8);
        for (int fd = 9; fd < 256; fd++) close(fd);
        if (geteuid() == 0 && (setgroups(0, NULL) < 0 || setgid(uid) < 0 || setuid(uid) < 0)) _exit(126);
        prctl(PR_SET_PDEATHSIG, SIGKILL);  /* an app is no use without its shell (set after the change of user, which clears it) */
        if (chdir(m->dir) < 0) _exit(126);
        snprintf(num, sizeof num, "%d", 3);
        setenv(T48_ENV_SOCKET, num, 1);
        snprintf(num, sizeof num, "%d", 4);
        setenv(T48_ENV_BUFFER, num, 1);
        if (f >= 0) setenv(T48_ENV_FONTS, "5", 1);
        if (fl >= 0) setenv(T48_ENV_FLIP, "6", 1);
        if (sn >= 0) setenv(T48_ENV_SOUND, "7", 1);
        if (mc >= 0) setenv(T48_ENV_MIC, "8", 1);
        setenv(T48_ENV_APP_ID, m->id, 1);
        setenv(T48_ENV_APP_DATA, data, 1);
        if (modules[0]) setenv(T48_ENV_MODULES, modules, 1);
        else unsetenv(T48_ENV_MODULES);
        setenv("HOME", data, 1);
        signal(SIGPIPE, SIG_DFL);
        if (opt.runner) execlp(opt.runner, opt.runner, path, (char *)NULL);
        execl(path, m->exec, (char *)NULL);
        _exit(127);
    }
    setpgid(pid, pid);
    close(sv[1]);
    close(buf_fd);
    if (fonts_fd >= 0) close(fonts_fd);   /* the app's copy keeps the file for as long as the app lives */
    if (flip_fd >= 0) close(flip_fd);   /* the app's own now */

    memset(&app, 0, sizeof app);
    app.flip_map = flip_map;
    app.flip_count = flip_count;
    app.flip_size = flip_size;
    app.flip_period = flip_period;
    app.flip_now = app.flip_wait = -1;
    app.sound_fd = sound_fd;   /* ours stays open: the audio service may need it again */
    app.sound_told = -1;
    app.lamps = manifest_may(m, "lamps");
    app.phone = manifest_may(m, "override-phone");
    app.route_told = -1;
    app.volume = -1;
    app.mic_fd = mic_fd;       /* ours stays open too */
    app.mic_told = -1;
    app.serial = manifest_may(m, "serial");
    ports_untell();
    app.state = APP_STARTING;
    app.pid = pid;
    app.sock = sv[0];
    app.buf = buf;
    app.w = w;
    app.h = h;
    app.bytes = bytes;
    snprintf(app.id, sizeof app.id, "%s", m->id);
    snprintf(app.name, sizeof app.name, "%s", m->name);
    struct stat st;
    snprintf(app.dir, sizeof app.dir, "%s", m->dir);
    if (stat(app.dir, &st) == 0) { app.dir_dev = st.st_dev; app.dir_ino = st.st_ino; }
    else { app.dir_dev = 0; app.dir_ino = 0; }
    snprintf(app.modules_sig, sizeof app.modules_sig, "%s", modules_sig);
    app.deadline = t48_now_ms() + START_MS;
    logmsg("app %s started, pid %d%s, %dx%d%s", m->id, (int)pid, geteuid() == 0 ? " as its own user" : "", w, h,
           w == SW && h == SH ? "" : " fitted to the screen");

    struct t48_msg_hello hello = {T48_API_LEVEL, (uint16_t)w, (uint16_t)h, T48_FORMAT_XRGB8888, (uint32_t)w * 4, (uint32_t)bytes,
                                  (L.touch ? T48_HELLO_TOUCH : 0) | (L.softkeys ? T48_HELLO_SOFTKEYS : 0) |
                                  (app.phone ? T48_HELLO_PHONE : 0)};
    send_msg(T48_MSG_HELLO, &hello, sizeof hello);
    struct t48_msg_flipinfo fi = {(uint16_t)flip_count, 0, (uint32_t)flip_size, flip_period};
    send_msg(T48_MSG_FLIPINFO, &fi, sizeof fi);

    /* settings: the manifest's defaults, unless the owner has set them (config.c) */
    snprintf(conf, sizeof conf, "apps/%s", m->id);
    for (int i = 0; i < m->nsettings; i++) {
        char key[64], val[200], kv[280];
        size_t kl = strcspn(m->settings[i], "=");
        snprintf(key, sizeof key, "%.*s", (int)kl, m->settings[i]);
        if (cfg_get(conf, key, val, sizeof val)) snprintf(kv, sizeof kv, "%s=%s", key, val);
        else snprintf(kv, sizeof kv, "%s", m->settings[i]);
        send_msg(T48_MSG_SETTING, kv, strlen(kv));
    }
    app_theme();
    send_msg(T48_MSG_START, NULL, 0);
    sound_sync();
    mic_sync();
    return 0;
}

/* The look: before START, and again whenever the owner changes it. An app that
 * is frozen finds it waiting, ahead of RESUME. A level 1 app skips it. */
void app_theme(void)
{
    send_msg(T48_MSG_THEME, T, sizeof *T);
}

void app_pause(void)
{
    if (app.state != APP_RUNNING) return;
    if (app.flip_wait >= 0) send_flipped(app.flip_wait, app.flip_frame, t48_now_us());   /* the screen is no longer its own */
    send_msg(T48_MSG_PAUSE, NULL, 0);
    app.state = APP_PAUSING;
    app.deadline = t48_now_ms() + GRACE_MS;
    sound_sync();   /* silent now, not when it is frozen */
    mic_sync();
    leds_app_release(~0u);   /* and the lamps are the phone's */
}

static void freeze(void)
{
    kill_app(SIGSTOP);
    app.state = APP_STOPPED;
    logmsg("app %s frozen", app.id);
}

void app_resume(void)
{
    if (app.state == APP_STOPPED) kill_app(SIGCONT);
    else if (app.state != APP_PAUSING) return;
    app.state = APP_RUNNING;
    sound_sync();
    mic_sync();
    send_msg(T48_MSG_RESUME, NULL, 0);
    logmsg("app %s resumed", app.id);
    hook_tell();
}

void app_quit(void)
{
    if (app.state == APP_NONE || app.state == APP_QUITTING) return;
    if (app.state == APP_STOPPED) kill_app(SIGCONT);
    send_msg(T48_MSG_QUIT, NULL, 0);
    app.state = APP_QUITTING;
    app.deadline = t48_now_ms() + GRACE_MS;
    sound_sync();
    mic_sync();
    leds_app_release(~0u);
}

void app_kill_now(void)
{
    if (app.state == APP_NONE) return;
    app.state = APP_QUITTING;
    sound_sync();
    mic_sync();
    leds_app_release(~0u);
    kill_app(SIGKILL);
}

/* A level 3 app gets the time with each key and touch, and the soft keys. */
void app_key(int code, int down)
{
    if (app.state != APP_RUNNING) return;
    if (app.api >= 3) {
        struct t48_msg_key3 k = {(uint16_t)code, (uint8_t)down, {0}, (uint64_t)shell_input_us};
        send_msg(T48_MSG_KEY, &k, sizeof k);
    } else if (code < T48_KEY_SOFT1 || code > T48_KEY_SOFT4) {
        struct t48_msg_key k = {(uint16_t)code, (uint8_t)down, 0};
        send_msg(T48_MSG_KEY, &k, sizeof k);
    }
}

void app_touch(int state, int x, int y)
{
    if (app.state != APP_RUNNING) return;
    /* a picture fitted to the screen is touched where the finger is on it */
    if (app.w != SW) x = x * app.w / SW;
    if (app.h != SH) y = y * app.h / SH;
    if (app.api >= 3) {
        struct t48_msg_touch3 t = {(uint8_t)state, 0, (int16_t)x, (int16_t)y, 0, (uint64_t)shell_input_us};
        send_msg(T48_MSG_TOUCH, &t, sizeof t);
    } else {
        struct t48_msg_touch t = {(uint8_t)state, 0, (int16_t)x, (int16_t)y};
        send_msg(T48_MSG_TOUCH, &t, sizeof t);
    }
}

void app_readable(void)
{
    if (app.state == APP_NONE) return;
    ssize_t k = recv(app.sock, app.rx + app.rx_n, sizeof app.rx - app.rx_n, MSG_DONTWAIT);
    if (k <= 0) {
        /* closed: the exit will be reported by SIGCHLD; stop polling the socket */
        if (k == 0 || (errno != EAGAIN && errno != EINTR)) { close(app.sock); app.sock = -1; }
        return;
    }
    app.rx_n += (size_t)k;
    for (;;) {
        struct t48_msg_hdr h;
        if (app.rx_n < sizeof h) break;
        memcpy(&h, app.rx, sizeof h);
        if (h.len > sizeof app.rx - sizeof h) { misbehaved("Protocol error"); return; }
        if (app.rx_n < sizeof h + h.len) break;
        const unsigned char *p = app.rx + sizeof h;
        if (h.type == T48_MSG_READY && h.len >= sizeof(struct t48_msg_ready)) {
            struct t48_msg_ready r;
            memcpy(&r, p, sizeof r);
            app.api = r.api;
            if (app.state == APP_STARTING) {
                app.state = APP_RUNNING;
                logmsg("app %s ready (API level %d)", app.id, r.api);
                if (app_phone_keys()) logmsg("app %s has the phone keys", app.id);
                route_sync();
                hook_tell();
            }
            if (app.serial == 1 && app.api >= 8 && !app.ports_next) {
                ports_scan();
                ports_tell();
                app.ports_next = t48_now_ms() + PORTS_MS;
            }
        } else if (h.type == T48_MSG_DAMAGE && h.len >= sizeof(struct t48_msg_rect)) {
            struct t48_msg_rect r;
            memcpy(&r, p, sizeof r);
            if (app.state == APP_RUNNING && app.flip_now >= 0) {
                /* back from flipping to the shared buffer: all of it */
                if (app.flip_wait >= 0) send_flipped(app.flip_wait, app.flip_frame, t48_now_us());
                app.flip_now = -1;
                shell_app_damage(0, 0, app.w, app.h);
            } else if (app.state == APP_RUNNING) {
                shell_app_damage(r.x, r.y, r.w, r.h);
            } else {
                app.flip_now = -1;   /* off the screen: it is the shared buffer that comes back */
            }
        } else if (h.type == T48_MSG_FLIP && h.len >= sizeof(struct t48_msg_flip)) {
            struct t48_msg_flip f;
            memcpy(&f, p, sizeof f);
            if (f.buffer >= app.flip_count) { misbehaved("Protocol error"); return; }
            if (app.state == APP_RUNNING || app.state == APP_PAUSING) flip(f.buffer);
        } else if (h.type == T48_MSG_LAMPS && h.len >= sizeof(struct t48_msg_lamps)) {
            struct t48_msg_lamps l;
            memcpy(&l, p, sizeof l);
            if (lamps_ok()) {
                leds_app_release(l.release & ~l.set);
                leds_app_set(l.set, l.level);
            }
        } else if (h.type == T48_MSG_LAMP_PATTERN && h.len >= sizeof(struct t48_msg_lamp_pattern)) {
            struct t48_msg_lamp_pattern lp;
            struct t48_lamp_key key[T48_LAMP_KEYS];
            memcpy(&lp, p, sizeof lp);
            if (lp.count < 1 || lp.count > T48_LAMP_KEYS || h.len < sizeof lp + lp.count * sizeof key[0]) {
                misbehaved("Protocol error");
                return;
            }
            memcpy(key, p + sizeof lp, lp.count * sizeof key[0]);
            if (lamps_ok()) leds_app_pattern(lp.mask, lp.flags & T48_LAMP_LOOP, key, lp.count);
        } else if (h.type == T48_MSG_MIC && h.len >= sizeof(struct t48_msg_mic)) {
            struct t48_msg_mic mm;
            memcpy(&mm, p, sizeof mm);
            if (app.mic_fd < 0) {
                if (mm.on && app.mic_want != 2) logmsg("app %s asked for the microphone without the audio-in permission: ignored", app.id);
                if (mm.on) app.mic_want = 2;
            } else {
                if ((mm.on != 0) != (app.mic_want == 1)) logmsg("app %s: microphone %s", app.id, mm.on ? "on" : "off");
                app.mic_want = mm.on != 0;
                mic_sync();
            }
        } else if (h.type == T48_MSG_ROUTE && h.len >= sizeof(struct t48_msg_route)) {
            struct t48_msg_route mr;
            memcpy(&mr, p, sizeof mr);
            if (app.phone != 1) {
                if (app.phone == 0) logmsg("app %s asked for a route without the override-phone permission: ignored", app.id);
                app.phone = 2;
            } else if (mr.route <= T48_ROUTE_HEADSET) {
                static const char *const names[] = {"speaker", "handset", "headset"};
                if (mr.route != app.route) logmsg("app %s: route %s", app.id, names[mr.route]);
                app.route = mr.route;
                route_sync();
            }
        } else if (h.type == T48_MSG_CALLS && h.len >= sizeof(struct t48_msg_calls)) {
            struct t48_msg_calls mc;
            memcpy(&mc, p, sizeof mc);
            if (app.phone == 1 && (mc.on != 0) != app.calls) logmsg("app %s %s incoming calls", app.id, mc.on ? "shows" : "does not show");
            if (app.phone == 1) app.calls = mc.on != 0;
        } else if (h.type == T48_MSG_CALL_DO && h.len >= sizeof(struct t48_msg_call_do)) {
            struct t48_msg_call_do md;
            memcpy(&md, p, sizeof md);
            if (app_takes_calls()) phone_app_call(md.act, md.route);
        } else if (h.type == T48_MSG_VOLUME && h.len >= sizeof(struct t48_msg_volume) && app.api >= 10) {
            struct t48_msg_volume mv;
            memcpy(&mv, p, sizeof mv);
            int v = mv.level > T48_VOLUME_MAX ? T48_VOLUME_MAX : mv.level;
            if (app.volume < 0) logmsg("app %s holds its own volume", app.id);
            app.volume = v;
            volume_sync();
        } else if (h.type == T48_MSG_PORT_OPEN && h.len >= sizeof(struct t48_msg_port_open)) {
            struct t48_msg_port_open o;
            memcpy(&o, p, sizeof o);
            port_open(&o);
        } else if (h.type == T48_MSG_PAUSED) {
            if (app.state == APP_PAUSING) freeze();
        }
        /* anything else: from a newer library, skip it */
        app.rx_n -= sizeof h + h.len;
        memmove(app.rx, app.rx + sizeof h + h.len, app.rx_n);
    }
}

static int state_timeout(long long now)
{
    if (app.state != APP_STARTING && app.state != APP_PAUSING && app.state != APP_QUITTING) return -1;
    return app.deadline > now ? (int)(app.deadline - now) : 0;
}

int app_timeout(long long now)
{
    int t = state_timeout(now);
    if (app.state != APP_NONE && app.flip_wait >= 0) {
        long long us = app.flip_due - t48_now_us();
        int f = us > 0 ? (int)((us + 999) / 1000) : 0;
        if (t < 0 || f < t) t = f;
    }
    if (app.state != APP_NONE && app.ports_next) {
        int f = app.ports_next > now ? (int)(app.ports_next - now) : 0;
        if (t < 0 || f < t) t = f;
    }
    return t;
}

void app_tick(long long now)
{
    if (app.state != APP_NONE && app.flip_wait >= 0 && t48_now_us() >= app.flip_due) {
        int n = app.flip_wait;
        if (app.flip_map) {
            /* a screen that copies: this is its refresh */
            shell_screen_flush(flip_pixels(n), app.w, app.h);
            app.flip_frame = (unsigned)(app.flip_due / app.flip_period);
            send_flipped(n, app.flip_frame, app.flip_due);
        } else {
            if (!app.flip_late++) logmsg("app %s: the screen did not say that a flip was shown", app.id);
            send_flipped(n, app.flip_frame, t48_now_us());
        }
    }
    if (app.state != APP_NONE && app.ports_next && now >= app.ports_next) {
        if (ports_scan()) ports_tell();
        app.ports_next = now + PORTS_MS;
    }
    if (state_timeout(now) != 0) return;
    if (app.state == APP_STARTING) {
        misbehaved("Did not start");
        app.deadline = now + GRACE_MS;
    } else if (app.state == APP_PAUSING) {
        freeze();
    } else if (app.state == APP_QUITTING) {
        logmsg("app %s did not quit when asked: killing it", app.id);
        kill_app(SIGKILL);
        app.deadline = now + GRACE_MS;
    }
}

void app_reaped(pid_t pid, int status)
{
    static char why[160];
    char name[64];
    const char *reason = NULL;

    if (app.state == APP_NONE || pid != app.pid) return;
    kill(-app.pid, SIGKILL);  /* anything it started goes with it */
    if (app.kill_reason) {
        reason = app.kill_reason;
    } else if (app.state == APP_QUITTING) {
        reason = NULL;
    } else if (WIFSIGNALED(status)) {
        snprintf(why, sizeof why, "Crashed: %s", strsignal(WTERMSIG(status)));
        reason = why;
    } else if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
        reason = "Could not start";
    } else if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
        snprintf(why, sizeof why, "Exit status %d", WEXITSTATUS(status));
        reason = why;
    }
    logmsg("app %s gone: %s", app.id, reason ? reason : "closed");
    leds_app_release(~0u);
    snprintf(name, sizeof name, "%s", app.name);
    if (app.sock >= 0) close(app.sock);
    munmap(app.buf, app.bytes);
    if (app.flip_map) munmap(app.flip_map, COPY_BUFFERS * app.bytes);
    app.state = APP_NONE;
    if (app.sound_fd >= 0) {
        sound_sync();
        close(app.sound_fd);
    }
    if (app.mic_fd >= 0) {
        mic_sync();
        close(app.mic_fd);
    }
    memset(&app, 0, sizeof app);
    app.sock = -1;
    app.sound_fd = -1;
    app.mic_fd = -1;
    app.volume = -1;
    volume_sync();   /* back to the owner's Apps volume */
    shell_app_gone(name, reason);
}
