// SPDX-License-Identifier: AGPL-3.0-or-later
/* t48-shell as the PC simulator: the screen is a picture in memory, input
 * comes from a script, and the script can save the picture and check which
 * screen is showing. The script language is described in docs/shell.md. */
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <string.h>
#include <unistd.h>
#include "shell.h"

/* The screen: 800x480 at 32 bits unless told otherwise (--screen, --model). As the T46S it is 16 bits
 * and upside down like that phone's panel, so the same packing and turning runs here as there; a
 * picture and a pixel check see it the right way up again. */
static uint32_t *screen_px;
static uint16_t *panel;      /* the 16-bit, turned panel; NULL: screen_px is the screen */
static t48_surface screen;

static uint32_t from565(uint16_t p)
{
    unsigned r = p >> 11, g = p >> 5 & 63, b = p & 31;
    return (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
}

/* what the panel shows, as a picture */
static void panel_read(void)
{
    if (!panel) return;
    for (int y = 0; y < SH; y++)
        for (int x = 0; x < SW; x++) screen_px[y * SW + x] = from565(panel[(SH - 1 - y) * SW + (SW - 1 - x)]);
}

static char *script;        /* the whole script */
static char *at;            /* next line */
static int line_no, failures;
static long long resume_at; /* nothing happens before this */
static int release_key;     /* key to let go at resume_at, 0: none */
static enum { W_NONE, W_FRAME, W_SCREEN, W_STATE, W_PIXEL, W_LOG } waiting;
static unsigned frame_mark;  /* the app's picture count at the last input or waitframe */
static char wait_screen[16];
static char wait_key[32], wait_value[100];
static int wait_x, wait_y;
static uint32_t wait_colour;
static long long wait_until;
static char wait_log[200];  /* waitlog: the text */
static off_t log_at;        /* how far waitlog has read the log: each one starts after the line the last one found */

static const struct { const char *name; int code; } keys[] = {
    {"0", '0'}, {"1", '1'}, {"2", '2'}, {"3", '3'}, {"4", '4'}, {"5", '5'}, {"6", '6'}, {"7", '7'},
    {"8", '8'}, {"9", '9'}, {"star", T48_KEY_STAR}, {"*", T48_KEY_STAR}, {"hash", T48_KEY_HASH}, {"#", T48_KEY_HASH},
    {"up", T48_KEY_UP}, {"down", T48_KEY_DOWN}, {"left", T48_KEY_LEFT}, {"right", T48_KEY_RIGHT},
    {"ok", T48_KEY_OK}, {"x", T48_KEY_BACK},
    {"voldown", SK_VOLDOWN}, {"volup", SK_VOLUP}, {"headset", SK_HEADSET}, {"mute", SK_MUTE},
    {"message", SK_MESSAGE}, {"hold", SK_HOLD}, {"redial", SK_REDIAL}, {"transfer", SK_TRANSFER},
    {"speaker", SK_SPEAKER},
    {"soft1", SK_SOFT1}, {"soft2", SK_SOFT2}, {"soft3", SK_SOFT3}, {"soft4", SK_SOFT4},
};

static int key_named(const char *name)
{
    for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; i++)
        if (!strcmp(keys[i].name, name)) return keys[i].code;
    return 0;
}

static int sim_init(void)
{
    static char one_shot[400];
    int w = APP_W, h = APP_H, t46 = opt.model && !strcmp(opt.model, "t46s");
    if (opt.model && !t46 && strcmp(opt.model, "t48s")) { fprintf(stderr, "t48-sim: --model is t48s or t46s\n"); return -1; }
    if (t46) { w = 480; h = 272; }
    if (opt.screen && (sscanf(opt.screen, "%dx%d", &w, &h) != 2 || w < 320 || h < 200 || w > APP_W || h > APP_H)) {
        fprintf(stderr, "t48-sim: --screen is WIDTHxHEIGHT, 320x200 to %dx%d\n", APP_W, APP_H);
        return -1;
    }
    screen_px = calloc((size_t)w * (size_t)h, sizeof *screen_px);
    if (t46) panel = calloc((size_t)w * (size_t)h, sizeof *panel);
    if (!screen_px || (t46 && !panel)) return -1;
    screen = (t48_surface){screen_px, w, h, w};
    L.turned = t46;
    shell_screen_is(w, h, !(t46 || opt.no_touch), t46 || opt.no_touch);
    if (opt.shot) {
        /* an app's first picture if one was asked for, otherwise the idle screen */
        snprintf(one_shot, sizeof one_shot, "%swait 200\nshot %s\nquit\n", opt.start ? "waitframe 5000\n" : "", opt.shot);
        script = one_shot;
    } else if (opt.script) {
        FILE *f = strcmp(opt.script, "-") ? fopen(opt.script, "r") : stdin;
        if (!f) { perror(opt.script); return -1; }
        script = calloc(1, 65536);
        if (!script || fread(script, 1, 65535, f) == 0) { fprintf(stderr, "%s: empty\n", opt.script); return -1; }
        if (f != stdin) fclose(f);
    } else {
        fprintf(stderr, "t48-sim: nothing to do without --script or --shot (there is no window yet)\n");
        return -1;
    }
    at = script;
    return 0;
}

static void sim_flush(const uint32_t *src, int stride, int sw, int sh, int x, int y, int w, int h)
{
    if (panel) fit_put(panel, SW * 2, SW, SH, 16, 1, src, stride, sw, sh, x, y, w, h);
    else fit_put(screen_px, SW * 4, SW, SH, 32, 0, src, stride, sw, sh, x, y, w, h);
}

static int sim_fds(struct pollfd *p, int max) { (void)p; (void)max; return 0; }
static void sim_handle(const struct pollfd *p, int n) { (void)p; (void)n; }

static int sim_timeout(long long now)
{
    if (waiting) return 10;
    return resume_at > now ? (int)(resume_at - now) : 0;
}

static void fail(const char *what)
{
    logmsg("script line %d: FAILED: %s", line_no, what);
    failures++;
}

static uint32_t pixel(int x, int y)
{
    panel_read();
    return screen_px[y * SW + x] & 0xFFFFFF;
}

/* RRGGBB, or the name of one of the theme's colours */
static int colour_named(const char *name, uint32_t *out)
{
    static const struct { const char *name; size_t at; } roles[] = {
        {"bg", offsetof(t48_theme, bg)}, {"panel", offsetof(t48_theme, panel)}, {"text", offsetof(t48_theme, text)},
        {"key", offsetof(t48_theme, key)}, {"sel", offsetof(t48_theme, sel)}, {"head", offsetof(t48_theme, head)},
        {"accent", offsetof(t48_theme, accent)}, {"good", offsetof(t48_theme, good)}, {"bad", offsetof(t48_theme, bad)},
        {"ring", offsetof(t48_theme, ground_ring)}, {"call", offsetof(t48_theme, ground_call)}, {"hold", offsetof(t48_theme, ground_hold)},
    };
    char *end;
    for (unsigned i = 0; i < sizeof roles / sizeof roles[0]; i++)
        if (!strcmp(roles[i].name, name)) { memcpy(out, (const char *)T + roles[i].at, sizeof *out); return 1; }
    *out = (uint32_t)strtoul(name, &end, 16);
    return strlen(name) == 6 && !*end;
}

/* a colour as a 16-bit panel shows it */
static uint32_t shown(uint32_t c)
{
    return panel ? from565((uint16_t)((c >> 8 & 0xF800) | (c >> 5 & 0x07E0) | (c >> 3 & 0x001F))) : c;
}

/* Has a line containing wait_log been written to the log (stderr, a file
 * in the tests) since log_at? If so, log_at moves past it. */
static int log_has(void)
{
    static int fd = -1;   /* stderr is opened for writing only: the same file again, to read */
    struct stat st;
    if (fd < 0 && (fd = open("/proc/self/fd/2", O_RDONLY | O_CLOEXEC)) < 0) return 0;
    if (fstat(fd, &st) < 0 || st.st_size <= log_at) return 0;
    size_t n = (size_t)(st.st_size - log_at);
    char *b = malloc(n + 1);
    if (!b) return 0;
    ssize_t k = pread(fd, b, n, log_at);
    int found = 0;
    if (k > 0) {
        b[k] = 0;
        char *hit = strstr(b, wait_log);
        char *eol = hit ? strchr(hit, '\n') : NULL;
        if (eol) { log_at += eol + 1 - b; found = 1; }   /* a whole line: one still being written waits */
    }
    free(b);
    return found;
}

/* run one line of the script */
static void step(long long now)
{
    char line[300], cmd[32] = "", a[200] = "", b[100] = "", c[32] = "", d[32] = "";
    size_t n = strcspn(at, "\n");

    if (!*at) { shell_stop(failures ? 1 : 0); return; }
    snprintf(line, sizeof line, "%.*s", (int)n, at);
    at += n + (at[n] == '\n');
    line_no++;
    if (strncmp(line, "run ", 4)) line[strcspn(line, "#")] = 0;
    if (sscanf(line, "%31s %199s %99s %31s %31s", cmd, a, b, c, d) < 1 || cmd[0] == '#') return;
    if (!strncmp(cmd, "key", 3) || !strncmp(cmd, "touch", 5) || !strcmp(cmd, "hook")) frame_mark = shell_app_frames();

    if (!strcmp(cmd, "wait")) {
        resume_at = now + atoi(a);
    } else if (!strcmp(cmd, "key") || !strcmp(cmd, "keydown") || !strcmp(cmd, "keyup")) {
        int code = key_named(a);
        if (!code) { fail("no such key"); return; }
        if (strcmp(cmd, "keyup")) shell_key(code, 1);
        if (!strcmp(cmd, "keyup")) shell_key(code, 0);
        if (!strcmp(cmd, "key")) {  /* press, hold (60 ms unless told), let go */
            release_key = code;
            resume_at = now + (b[0] ? atoi(b) : 60);
        }
    } else if (!strcmp(cmd, "scandown") || !strcmp(cmd, "scanup")) {
        /* a key as the phone's keypad sends it: its place in the matrix, the Linux key code its table
         * gives (none: a place with no key event), and the name of the key that is to the shell, if any */
        int code = c[0] ? key_named(c) : 0;
        if (c[0] && !code) { fail("no such key"); return; }
        shell_scan(atoi(a), atoi(b), code, !b[0] ? -1 : cmd[4] == 'd');
    } else if (!strncmp(cmd, "touch", 5) && !L.touch) {
        fail("this screen takes no touches");
    } else if (!strcmp(cmd, "touch")) {  /* a tap */
        shell_touch(T48_TOUCH_DOWN, atoi(a), atoi(b));
        shell_touch(T48_TOUCH_UP, atoi(a), atoi(b));
    } else if (!strcmp(cmd, "touchdown")) {
        shell_touch(T48_TOUCH_DOWN, atoi(a), atoi(b));
    } else if (!strcmp(cmd, "touchmove")) {
        shell_touch(T48_TOUCH_MOVE, atoi(a), atoi(b));
    } else if (!strcmp(cmd, "touchup")) {
        shell_touch(T48_TOUCH_UP, atoi(a), atoi(b));
    } else if (!strcmp(cmd, "hook")) {
        shell_hook(!strcmp(a, "off"));
    } else if (!strcmp(cmd, "shot")) {
        panel_read();
        if (t48_save(&screen, a) < 0) fail("cannot write the picture");
        else logmsg("wrote %s", a);
    } else if (!strcmp(cmd, "expect")) {
        if (strcmp(a, shell_screen_name())) {
            char m[80];
            snprintf(m, sizeof m, "expected the %s screen, showing %s", a, shell_screen_name());
            fail(m);
        }
    } else if (!strcmp(cmd, "waitscreen")) {
        waiting = W_SCREEN;
        snprintf(wait_screen, sizeof wait_screen, "%s", a);
        wait_until = now + (b[0] ? atoi(b) : 3000);
    } else if (!strcmp(cmd, "expectstate")) {
        const char *v = shell_state(a);
        if (!v || strcmp(v, b)) {
            char m[200];
            snprintf(m, sizeof m, "expected %s to be %s, it is %s", a, b, v ? v : "(no such thing)");
            fail(m);
        }
    } else if (!strcmp(cmd, "waitstate")) {
        waiting = W_STATE;
        snprintf(wait_key, sizeof wait_key, "%s", a);
        snprintf(wait_value, sizeof wait_value, "%s", b);
        wait_until = now + (c[0] ? atoi(c) : 3000);
    } else if (!strcmp(cmd, "expectpixel") || !strcmp(cmd, "waitpixel")) {
        /* the colour of one pixel of the screen: RRGGBB, or a role of the theme in use (bg, text, sel, ...) */
        wait_x = atoi(a);
        wait_y = atoi(b);
        if (wait_x < 0 || wait_x >= SW || wait_y < 0 || wait_y >= SH || !colour_named(c, &wait_colour)) { fail("no such pixel or colour"); return; }
        wait_colour = shown(wait_colour);
        if (cmd[0] == 'w') {
            waiting = W_PIXEL;
            wait_until = now + (d[0] ? atoi(d) : 3000);
        } else if (pixel(wait_x, wait_y) != wait_colour) {
            char m[120];
            snprintf(m, sizeof m, "expected the pixel at %d, %d to be %06X, it is %06X", wait_x, wait_y, (unsigned)wait_colour, (unsigned)pixel(wait_x, wait_y));
            fail(m);
        }
    } else if (!strcmp(cmd, "type")) {
        /* text into the open keyboard at once, as if typed; $PWD in it is the folder the test runs in */
        char text[400], cwd[300] = "";
        const char *pwd = strstr(a, "$PWD");
        if (pwd && getcwd(cwd, sizeof cwd)) snprintf(text, sizeof text, "%.*s%s%s", (int)(pwd - a), a, cwd, pwd + 4);
        else snprintf(text, sizeof text, "%s", a);
        if (settings_type(text) < 0) fail("no keyboard open");
    } else if (!strcmp(cmd, "run")) {
        /* a command for the PC's shell, such as making the far end of a test call do something */
        if (system(line + 4) != 0) fail("the command failed");
    } else if (!strcmp(cmd, "clock")) {
        /* the wall clock the certificate screens read (webcert_now), seconds since 1970; "off": the real one */
#ifdef T48_TEST
        if (!strcmp(a, "off")) unsetenv("T48_NOW");
        else setenv("T48_NOW", a, 1);
#else
        fail("clock needs a test build (make check)");
#endif
    } else if (!strcmp(cmd, "waitlog")) {
        /* the rest of the line, as it is: until a line of the log has it */
        struct stat st;
        if (fstat(2, &st) < 0 || !S_ISREG(st.st_mode)) { fail("the log is not a file"); return; }
        snprintf(wait_log, sizeof wait_log, "%s", line + 8);
        waiting = W_LOG;
        wait_until = now + 3000;
    } else if (!strcmp(cmd, "waitframe")) {
        waiting = W_FRAME;  /* until the app has drawn since the last input */
        wait_until = now + (a[0] ? atoi(a) : 3000);
    } else if (!strcmp(cmd, "quit")) {
        shell_stop(failures ? 1 : 0);
    } else {
        fail("no such command");
    }
}

static void sim_tick(long long now)
{
    shell_input_us = t48_now_us();   /* a script's keys and touches happen as their line is run */
    if (waiting) {
        const char *v = waiting == W_STATE ? shell_state(wait_key) : NULL;
        int done = waiting == W_FRAME ? shell_app_frames() != frame_mark :
                   waiting == W_PIXEL ? pixel(wait_x, wait_y) == wait_colour :
                   waiting == W_STATE ? v && !strcmp(v, wait_value) :
                   waiting == W_LOG ? log_has() : !strcmp(wait_screen, shell_screen_name());
        if (!done && now < wait_until) return;
        if (!done) {
            char m[240];
            if (waiting == W_FRAME) snprintf(m, sizeof m, "the app drew nothing in time");
            else if (waiting == W_PIXEL) snprintf(m, sizeof m, "waited for the pixel at %d, %d to be %06X, it is still %06X", wait_x, wait_y, (unsigned)wait_colour, (unsigned)pixel(wait_x, wait_y));
            else if (waiting == W_STATE) snprintf(m, sizeof m, "waited for %s to be %s, it is still %s", wait_key, wait_value, v ? v : "(no such thing)");
            else if (waiting == W_LOG) snprintf(m, sizeof m, "waited for the log to say: %.180s", wait_log);
            else snprintf(m, sizeof m, "waited for the %s screen, still showing %s", wait_screen, shell_screen_name());
            fail(m);
        }
        waiting = W_NONE;
        frame_mark = shell_app_frames();
    }
    if (now < resume_at) return;
    if (release_key) {
        shell_key(release_key, 0);
        release_key = 0;
    }
    step(now);
}

static void sim_fini(void) {}

const struct backend be_sim = {"simulator", sim_init, sim_flush, sim_fds, sim_handle, sim_timeout, sim_tick, sim_fini, NULL, NULL, NULL};
