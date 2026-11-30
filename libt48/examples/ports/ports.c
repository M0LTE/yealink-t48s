// SPDX-License-Identifier: AGPL-3.0-or-later
/* ports: a check of serial ports from an app (API level 8, issue #74), and
 * the smallest program that uses them. Lists the USB serial adapters plugged
 * in, opens the one chosen, and shows what it sends.
 *
 *   up, down  choose a port
 *   OK        open it, or close it
 *   #         the next speed: 9600, 19200, 38400, 57600, 115200
 *   1         send "hello" and a new line
 *   X         close
 *
 * What it does also goes to stderr, one line each, for the simulator's tests.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include "t48.h"

#define LINES 8
#define LINE_MAX 60

static t48_surface *s;
static int sel, fd = -1, open_id = -1, speed;
static char lines[LINES][LINE_MAX + 1], status[80] = "";
static int nlines, col;
static const speed_t speeds[] = {B9600, B19200, B38400, B57600, B115200};
static const char *const speed_name[] = {"9600", "19200", "38400", "57600", "115200"};

static void draw(void)
{
    const t48_theme *t = t48_theme_now();
    const t48_port *p;
    int n = t48_ports(&p), y = 80;
    char b[160];
    t48_fill(s, 0, 0, s->w, s->h, t->bg);
    t48_text(s, 24, 20, &t48_font_head, t->text, "Serial ports");
    if (!t48_ports_ok()) {
        t48_text(s, 40, y, &t48_font_normal, t->bad, "This phone's software has no serial ports for apps");
    } else if (!n) {
        t48_text(s, 40, y, &t48_font_normal, t->dim, "No USB serial adapter plugged in");
    }
    for (int i = 0; i < n; i++, y += 36) {
        snprintf(b, sizeof b, "%s%-8s %04x:%04x  %s  %s", p[i].id == open_id ? "* " : "  ", p[i].name, p[i].vid, p[i].pid,
                 p[i].product[0] ? p[i].product : "(no name)", p[i].driver);
        t48_text(s, 40, y, &t48_font_normal, i == sel ? t->accent : t->text, b);
    }
    y = 260;
    snprintf(b, sizeof b, "Speed %s%s%s", speed_name[speed], status[0] ? "     " : "", status);
    t48_text(s, 40, y, &t48_font_normal, t->dim, b);
    for (int i = 0; i < nlines; i++) t48_text(s, 40, y + 30 + i * 18, &t48_font_mono, t->text, lines[i]);
    t48_text_centre(s, s->w / 2, 450, &t48_font_small, t->dim, "OK: open or close   #: speed   1: send hello   X: close");
    t48_damage_all();
}

static void set_speed(void)
{
    struct termios tio;
    if (fd < 0 || tcgetattr(fd, &tio) < 0) return;
    cfsetspeed(&tio, speeds[speed]);
    tcsetattr(fd, TCSANOW, &tio);
}

static void close_port(const char *why)
{
    if (fd < 0) return;
    t48_unwatch_fd(fd);
    close(fd);
    fprintf(stderr, "ports: closed %d: %s\n", open_id, why);
    fd = open_id = -1;
    snprintf(status, sizeof status, "%s", why);
}

static void open_port(int id)
{
    fd = t48_port_open(id);
    if (fd < 0) {
        fprintf(stderr, "ports: open %d failed: %s\n", id, strerror(errno));
        snprintf(status, sizeof status, "Could not open: %s", strerror(errno));
        return;
    }
    open_id = id;
    set_speed();
    t48_watch_fd(fd, 1);
    nlines = col = 0;
    lines[0][0] = 0;
    fprintf(stderr, "ports: opened %d\n", id);
    snprintf(status, sizeof status, "Open");
}

/* what came in, as lines of text */
static void readable(void)
{
    char b[256];
    ssize_t k = read(fd, b, sizeof b);
    if (k <= 0) { close_port(k == 0 ? "Gone" : strerror(errno)); return; }
    for (ssize_t i = 0; i < k; i++) {
        char c = b[i];
        if (c == '\r') continue;
        if (!nlines) nlines = 1;
        if (c == '\n' || col == LINE_MAX) {
            if (c == '\n') fprintf(stderr, "ports: read \"%s\"\n", lines[nlines - 1]);
            if (nlines == LINES) memmove(lines[0], lines[1], (LINES - 1) * sizeof lines[0]);
            else nlines++;
            lines[nlines - 1][0] = 0;
            col = 0;
            if (c == '\n') continue;
        }
        lines[nlines - 1][col++] = c >= 32 && c < 127 ? c : '.';
        lines[nlines - 1][col] = 0;
    }
}

static void key(int code)
{
    const t48_port *p;
    int n = t48_ports(&p);
    if (code == T48_KEY_UP && sel > 0) sel--;
    else if (code == T48_KEY_DOWN && sel < n - 1) sel++;
    else if (code == T48_KEY_OK && fd >= 0) close_port("Closed");
    else if (code == T48_KEY_OK && sel < n) open_port(p[sel].id);
    else if (code == T48_KEY_HASH) { speed = (speed + 1) % 5; set_speed(); }
    else if (code == '1' && fd >= 0) { if (write(fd, "hello\r\n", 7) == 7) fprintf(stderr, "ports: sent hello\n"); }
    else if (code == '9') open_port(1);   /* for the tests: port 1 whether or not it was offered */
    else return;
    draw();
}

static void port_event(const t48_event *ev)
{
    const t48_port *p;
    int n = t48_ports(&p);
    if (ev->state) {
        for (int i = 0; i < n; i++)
            if (p[i].id == ev->id)
                fprintf(stderr, "ports: port %d %s %04x:%04x %s \"%s\" \"%s\" serial \"%s\" interface %d\n", p[i].id, p[i].name, p[i].vid,
                        p[i].pid, p[i].driver, p[i].manufacturer, p[i].product, p[i].serial, p[i].iface);
    } else {
        fprintf(stderr, "ports: port %d gone\n", ev->id);
    }
    if (sel >= n) sel = n ? n - 1 : 0;
}

int main(void)
{
    t48_event ev;

    if (t48_app_init() < 0) return 1;
    s = t48_screen();
    fprintf(stderr, "ports: started, shell %s serial ports\n", t48_ports_ok() ? "has" : "has no");
    draw();
    while (t48_poll(&ev, -1) >= 0) {
        switch (ev.type) {
        case T48_EV_PORT:
            port_event(&ev);
            draw();
            break;
        case T48_EV_FD:
            readable();
            draw();
            break;
        case T48_EV_KEY:
            if (!ev.state) break;
            if (ev.key == T48_KEY_BACK) return 0;
            key(ev.key);
            break;
        case T48_EV_RESUME:
        case T48_EV_THEME:
            draw();
            break;
        case T48_EV_QUIT:
            return 0;
        }
    }
    return 0;
}
