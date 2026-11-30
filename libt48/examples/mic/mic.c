// SPDX-License-Identifier: AGPL-3.0-or-later
/* mic: a check of the microphone for apps (API level 7), and the smallest
 * program that hears anything. A level meter of the phone's base microphone,
 * laid out for whatever screen it is given (a T48S, or a T46S's smaller one).
 *
 *   1, OK, the first soft key or the button    microphone off, and on again
 *   X                                          close
 *
 * Once a second while it is on, and when the app closes, the figures go to
 * standard error, which on the phone is the shell's log. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "t48.h"

static t48_surface *s;
static int have_mic, on, paused;
static long heard;          /* samples read */
static int peak, peak_all;  /* the loudest sample since the last draw, and ever */
static long long last_log;

/* where things go, from the screen's size */
static int hdr, bar, pad, line_y, meter_y, meter_h, meter_w;
static int btn_x, btn_y, btn_w, btn_h;   /* a touch screen without soft keys: one button */
static int shown_db = 1000;             /* what the meter shows now, in tenths of a dB */
static int shown_live = -1;

static void say(const char *what)
{
    fprintf(stderr, "mic: %s: %ld samples, peak %d, lost %u, %s\n", what, heard, peak_all, t48_mic_lost(),
            t48_mic_live() ? "live" : "not live");
}

static void layout(void)
{
    int small = t48_ui_is_small();
    hdr = t48_ui_head_h();
    bar = t48_has_softkeys() ? T48_UI_BAR_H : t48_has_touch() ? (small ? 44 : 60) : 0;
    pad = small ? 16 : 40;
    line_y = hdr + (small ? 14 : 30);
    meter_y = line_y + t48_font_normal.height + (small ? 14 : 24);
    meter_h = small ? 18 : 28;
    meter_w = s->w - 2 * pad;
    btn_w = small ? 140 : 200;
    btn_h = bar - 8;
    btn_x = (s->w - btn_w) / 2;
    btn_y = s->h - bar + 4;
}

static const char *button_label(void) { return on ? "Mic off" : "Mic on"; }

/* the state line and the bar: all that changes while it listens */
static void draw_meter(void)
{
    const t48_theme *t = t48_theme_now();
    char text[48];
    int live = on && t48_mic_live();
    double db = peak > 0 ? 20 * log10(peak / 32768.0) : -99;

    t48_fill(s, 0, line_y, s->w, meter_y + meter_h - line_y, t48_ui_ground());
    if (!have_mic) {
        t48_text(s, pad, line_y, &t48_font_normal, t->text, "No microphone");
    } else {
        snprintf(text, sizeof text, "%s", !on ? "Off" : live ? "Live" : "Not live");
        int x = t48_ui_tag(s, pad, line_y, text, !on ? T48_UI_STOP : live ? T48_UI_GO : T48_UI_PLAIN);
        if (on) {
            snprintf(text, sizeof text, "%.1f dBFS", db);
            t48_text(s, x + 12, line_y + 2, &t48_font_normal, t->dim, text);
        }
        /* a bar 60 dB long */
        int w = !on || db <= -60 ? 0 : (int)((db + 60) / 60 * meter_w);
        t48_fill(s, pad, meter_y, meter_w, meter_h, t->panel);
        t48_fill(s, pad, meter_y, w, meter_h, db > -3 ? t->bad : t->good);
    }
    t48_damage(0, line_y, s->w, meter_y + meter_h - line_y);
    shown_db = on ? (int)lrint(db * 10) : 1000;
    shown_live = live;
}

static void draw_buttons(void)
{
    if (!have_mic) return;
    if (t48_has_softkeys()) {
        const char *labels[4] = {button_label(), NULL, NULL, NULL};
        int role[4] = {on ? T48_UI_LIT : T48_UI_PLAIN, 0, 0, 0};
        t48_ui_softkeys(s, labels, role);
    } else if (t48_has_touch()) {
        t48_fill(s, 0, s->h - bar, s->w, bar, t48_ui_ground());
        t48_ui_btn(s, btn_x, btn_y, btn_w, btn_h, button_label(), on ? T48_UI_LIT : T48_UI_PLAIN);
    }
    t48_damage(0, s->h - bar, s->w, bar);
}

static void draw_all(void)
{
    const t48_theme *t = t48_theme_now();
    t48_ui_clear(s, t->bg);
    t48_ui_header(s, "Microphone", t48_has_touch(), 0);
    if (!t48_has_softkeys() && !t48_has_touch())
        t48_text(s, pad, s->h - t48_font_small.height - 6, &t48_font_small, t->dim, "1: microphone off and on     X: close");
    draw_meter();
    draw_buttons();
    t48_damage_all();
}

static void toggle(void)
{
    if (!have_mic) return;
    if (on) t48_mic_close(); else t48_mic_open();
    on = !on;
    peak = 0;
    say(on ? "on" : "off");
    draw_meter();
    draw_buttons();
}

int main(void)
{
    t48_event ev;
    int16_t buf[1024];

    if (t48_app_init() < 0) return 1;
    s = t48_screen();
    have_mic = on = t48_mic_open() == 0;
    if (!have_mic) fprintf(stderr, "mic: no microphone from this shell\n");
    layout();
    draw_all();
    t48_timer(0, 100, 1);
    while (t48_poll(&ev, -1) >= 0) {
        switch (ev.type) {
        case T48_EV_QUIT:
            goto out;
        case T48_EV_PAUSE:
            paused = 1;
            t48_paused();
            break;
        case T48_EV_RESUME:
        case T48_EV_THEME:
            paused = 0;
            draw_all();
            break;
        case T48_EV_KEY:
            if (!ev.state) break;
            if (ev.key == T48_KEY_BACK) goto out;
            if (ev.key == '1' || ev.key == T48_KEY_OK || ev.key == T48_KEY_SOFT1) toggle();
            break;
        case T48_EV_TOUCH:
            if (ev.state != T48_TOUCH_DOWN || !t48_has_touch()) break;
            if (ev.y < hdr && ev.x < 130) goto out;   /* the header's back */
            if (!t48_has_softkeys() && ev.x >= btn_x && ev.x < btn_x + btn_w && ev.y >= btn_y && ev.y < btn_y + btn_h)
                toggle();
            break;
        case T48_EV_TIMER: {
            if (paused || !on) break;
            int n;
            while ((n = t48_mic_read(buf, 1024)) > 0) {
                heard += n;
                for (int i = 0; i < n; i++) {
                    int v = abs(buf[i]);
                    if (v > peak) peak = v;
                    if (v > peak_all) peak_all = v;
                }
            }
            /* draw only when what is shown would change: a slow screen is not kept busy redrawing the same thing */
            int db = (int)lrint((peak > 0 ? 20 * log10(peak / 32768.0) : -99) * 10);
            if (db != shown_db || (t48_mic_live() != 0) != shown_live) draw_meter();
            peak = 0;
            if (t48_now_ms() - last_log >= 1000) { last_log = t48_now_ms(); say("listening"); }
            break;
        }
        }
    }
out:
    if (have_mic) say("closed");
    t48_mic_close();
    return 0;
}
