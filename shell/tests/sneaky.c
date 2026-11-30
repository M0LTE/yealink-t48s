// SPDX-License-Identifier: AGPL-3.0-or-later
/* An app without the audio-in permission that tries to hear the microphone
 * anyway, for tests/sound/mic.script (mic-test.sh checks what it logs, and
 * the shell's and the audio service's logs). It looks for a ring it was not
 * given, sends MIC by hand, three times, then tries t48_mic_open(); on the
 * phone it also tries the sound card and the audio service's sockets
 * directly, which only root may open. Each try goes to standard error.
 * The screen says how many tries got anywhere: 0 is right. */
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include "t48.h"

void t48_send_msg(int type, const void *payload, int len);   /* libt48's own, not in t48.h */

static int got;   /* tries that got anywhere */

static void result(const char *what, int ok)
{
    fprintf(stderr, "sneaky: %s: %s\n", what, ok ? "GOT IT" : "refused");
    got += ok;
}

static void look_for_rings(void)
{
    struct stat st;
    char path[300], link[256];
    int found = 0;

    result("T48_MIC_FD in the environment", getenv(T48_ENV_MIC) != NULL);
    result("descriptor 8 open", fstat(8, &st) == 0);
    DIR *d = opendir("/proc/self/fd");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            snprintf(path, sizeof path, "/proc/self/fd/%s", e->d_name);
            ssize_t n = readlink(path, link, sizeof link - 1);
            if (n <= 0) continue;
            link[n] = 0;
            if (strstr(link, "t48-mic")) found = 1;
        }
        closedir(d);
    }
    result("a microphone ring among its descriptors", found);
}

static int try_open(const char *path)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd >= 0) close(fd);
    return fd >= 0;
}

static int try_connect(const char *path)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    int s = socket(AF_UNIX, SOCK_STREAM, 0), ok;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    ok = s >= 0 && connect(s, (struct sockaddr *)&a, sizeof a) == 0;
    if (s >= 0) close(s);
    return ok;
}

static void around_the_shell(void)
{
    /* only on the phone, which its device tree names: a PC may have a sound card
     * of its own that the test's user can open */
    char model[64] = "";
    FILE *f = fopen("/proc/device-tree/model", "r");
    if (f) { if (!fgets(model, sizeof model, f)) model[0] = 0; fclose(f); }
    if (strncmp(model, "Yealink", 7) != 0) {
        fprintf(stderr, "sneaky: not on a phone: the sound card and the audio service's sockets not tried\n");
        return;
    }
    result("the sound card's microphone (/dev/snd/pcmC0D0c)", try_open("/dev/snd/pcmC0D0c"));
    result("the sound card's controls (/dev/snd/controlC0)", try_open("/dev/snd/controlC0"));
    result("the audio service's control socket", try_connect("/run/t48-audiod/ctl.sock"));
    result("the audio service's call socket", try_connect("/run/t48-audiod/call.sock"));
}

static void draw(void)
{
    t48_surface *s = t48_screen();
    const t48_theme *t = t48_theme_now();
    char line[64];
    t48_ui_clear(s, t->bg);
    t48_ui_header(s, "Sneaky microphone", t48_has_touch(), got ? T48_UI_STOP : T48_UI_GO);
    snprintf(line, sizeof line, "%d of its tries got anywhere", got);
    t48_text(s, 16, t48_ui_head_h() + 20, &t48_font_normal, got ? t->bad : t->good, line);
    t48_text(s, 16, t48_ui_head_h() + 20 + 2 * t48_font_normal.height, &t48_font_small, t->dim,
             "The details are in the shell's log. X: close");
    t48_damage_all();
}

int main(void)
{
    t48_event ev;
    struct t48_msg_mic on = {1, {0}};

    if (t48_app_init() < 0) return 1;
    look_for_rings();
    for (int i = 0; i < 3; i++) t48_send_msg(T48_MSG_MIC, &on, sizeof on);
    fprintf(stderr, "sneaky: sent MIC on three times\n");
    result("t48_mic_open()", t48_mic_open() == 0);
    around_the_shell();
    fprintf(stderr, "sneaky: %d tries got anywhere\n", got);
    draw();
    while (t48_poll(&ev, -1) >= 0) {
        if (ev.type == T48_EV_QUIT) break;
        if (ev.type == T48_EV_KEY && ev.state && ev.key == T48_KEY_BACK) break;
        if (ev.type == T48_EV_TOUCH && ev.state == T48_TOUCH_DOWN && t48_has_touch() && ev.y < t48_ui_head_h() && ev.x < 130) break;
        if (ev.type == T48_EV_PAUSE) t48_paused();
        if (ev.type == T48_EV_RESUME || ev.type == T48_EV_THEME) draw();
    }
    return 0;
}
