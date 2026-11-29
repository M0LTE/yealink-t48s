// SPDX-License-Identifier: AGPL-3.0-or-later
/* An app that takes over the phone keys (level 8, the "override-phone"
 * permission), for tests/sound/phonekeys.script; mic-test.sh checks what it
 * logs, and the shell's and the audio service's logs. The same program
 * without the permission is "nophonekeys". It logs whether it has the phone
 * keys and every key it gets, moves its sound to the handset while the
 * handset is lifted and back to the loudspeaker when it is put down (as a
 * radio would key its transmitter), and asks for the loudspeaker once at the
 * start, which the copy without the permission is refused. X closes it. */
#include <stdio.h>
#include <stdlib.h>
#include "t48.h"

static const char *name(int key)
{
    switch (key) {
    case T48_KEY_HOOK: return "hook";
    case T48_KEY_SPEAKER: return "speaker";
    case T48_KEY_HEADSET: return "headset";
    case T48_KEY_MUTE: return "mute";
    default: return NULL;
    }
}

static void draw(int lifted)
{
    t48_surface *s = t48_screen();
    const t48_theme *t = t48_theme_now();
    t48_ui_clear(s, t->bg);
    t48_ui_header(s, t48_phone_keys() ? "Phone keys" : "No phone keys", t48_has_touch(), lifted ? T48_UI_GO : 0);
    t48_text(s, 16, t48_ui_head_h() + 20, &t48_font_normal, t->text, lifted ? "Handset lifted" : "Handset down");
    t48_damage_all();
}

int main(void)
{
    t48_event ev;
    const char *me = getenv(T48_ENV_APP_ID);
    int lifted = 0;

    if (t48_app_init() < 0) return 1;
    if (!me) me = "phonekeys";
    fprintf(stderr, "%s: phone keys: %s\n", me, t48_phone_keys() ? "yes" : "no");
    t48_audio_route(T48_ROUTE_SPEAKER);
    draw(lifted);
    while (t48_poll(&ev, -1) >= 0) {
        if (ev.type == T48_EV_QUIT) break;
        if (ev.type == T48_EV_PAUSE) {
            /* every phone key is up now */
            lifted = 0;
            t48_paused();
        }
        if (ev.type == T48_EV_RESUME || ev.type == T48_EV_THEME) draw(lifted);
        if (ev.type != T48_EV_KEY) continue;
        if (ev.key == T48_KEY_BACK && ev.state) break;
        if (!name(ev.key)) continue;
        fprintf(stderr, "%s: %s %s\n", me, name(ev.key), ev.state ? "down" : "up");
        if (ev.key == T48_KEY_HOOK) {
            lifted = ev.state;
            t48_audio_route(lifted ? T48_ROUTE_HANDSET : T48_ROUTE_SPEAKER);
            draw(lifted);
        }
    }
    return 0;
}
