// SPDX-License-Identifier: AGPL-3.0-or-later
/* mic: a check of the microphone for apps (API level 7), and the smallest
 * program that hears anything. A level meter of the phone's base microphone.
 *
 *   1       microphone off, and on again
 *   X       close
 *
 * Once a second while it is on, and when the app closes, the figures go to
 * standard error, which on the phone is the shell's log. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "t48.h"

static int have_mic, on, paused;
static long heard;          /* samples read */
static int peak, peak_all;  /* the loudest sample since the last draw, and ever */
static long long last_log;

static void say(const char *what)
{
    fprintf(stderr, "mic: %s: %ld samples, peak %d, lost %u, %s\n", what, heard, peak_all, t48_mic_lost(),
            t48_mic_live() ? "live" : "not live");
}

static void draw(void)
{
    t48_surface *s = t48_screen();
    const t48_theme *t = t48_theme_now();
    char line[80];
    t48_fill(s, 0, 0, s->w, s->h, t->bg);
    t48_text(s, 40, 40, &t48_font_head, t->text, "Microphone");
    if (!have_mic) {
        t48_text(s, 40, 110, &t48_font_normal, t->text, "No microphone");
    } else {
        t48_text(s, 40, 110, &t48_font_normal, t->text, "1: microphone off and on     X: close");
        /* the peak in dB under full scale, and a bar 60 dB long */
        double db = peak > 0 ? 20 * log10(peak / 32768.0) : -99;
        snprintf(line, sizeof line, "%s   %.1f dBFS", !on ? "Off" : t48_mic_live() ? "Live" : "Not live", db);
        t48_text(s, 40, 160, &t48_font_normal, t->dim, line);
        int w = s->w - 80, bar = db <= -60 ? 0 : (int)((db + 60) / 60 * w);
        t48_fill(s, 40, 200, w, 24, t->panel);
        t48_fill(s, 40, 200, bar, 24, db > -3 ? t->bad : t->good);
    }
    t48_damage_all();
    peak = 0;
}

int main(void)
{
    t48_event ev;
    int16_t buf[1024];

    if (t48_app_init() < 0) return 1;
    have_mic = on = t48_mic_open() == 0;
    if (!have_mic) fprintf(stderr, "mic: no microphone from this shell\n");
    draw();
    t48_timer(0, 50, 1);
    for (;;) {
        if (t48_poll(&ev, -1) < 0) break;
        if (ev.type == T48_EV_QUIT) break;
        if (ev.type == T48_EV_PAUSE) { paused = 1; t48_paused(); }
        if (ev.type == T48_EV_RESUME || ev.type == T48_EV_THEME) { paused = 0; draw(); }
        if (ev.type == T48_EV_KEY && ev.state) {
            if (ev.key == T48_KEY_BACK) break;
            if (ev.key == '1' && have_mic) {
                if (on) t48_mic_close(); else t48_mic_open();
                on = !on;
                say(on ? "on" : "off");
                draw();
            }
        }
        if (ev.type == T48_EV_TIMER && !paused && on) {
            int n;
            while ((n = t48_mic_read(buf, 1024)) > 0) {
                heard += n;
                for (int i = 0; i < n; i++) {
                    int v = abs(buf[i]);
                    if (v > peak) peak = v;
                    if (v > peak_all) peak_all = v;
                }
            }
            draw();
            if (t48_now_ms() - last_log >= 1000) { last_log = t48_now_ms(); say("listening"); }
        }
    }
    if (have_mic) say("closed");
    t48_mic_close();
    return 0;
}
