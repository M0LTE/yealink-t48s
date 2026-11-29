// SPDX-License-Identifier: AGPL-3.0-or-later
/* An app that takes over the phone keys (level 8, the "override-phone"
 * permission), for tests/sound/phonekeys.script; mic-test.sh checks what it
 * logs, and the shell's and the audio service's logs. The same program
 * without the permission is "nophonekeys". It logs whether it has the phone
 * keys and every key it gets, moves its sound to the handset while the
 * handset is lifted and back to the loudspeaker when it is put down (as a
 * radio would key its transmitter), and asks for the loudspeaker once at the
 * start, which the copy without the permission is refused. With the setting
 * "calls" 1 (the default) it shows incoming calls: OK answers, # rejects, 1
 * sounds the ringer and 0 silences it; "phonekeysbusy" has it 0, so calls
 * are turned away for it. X closes it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "t48.h"

static const char *name(int key)
{
    switch (key) {
    case T48_KEY_HOOK: return "hook";
    case T48_KEY_SPEAKER: return "speaker";
    case T48_KEY_HEADSET: return "headset";
    case T48_KEY_MUTE: return "mute";
    case T48_KEY_HOLD: return "hold";
    case T48_KEY_TRANSFER: return "transfer";
    case T48_KEY_REDIAL: return "redial";
    case T48_KEY_MESSAGE: return "message";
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
    int lifted = 0, ringing = 0;

    if (t48_app_init() < 0) return 1;
    if (!me) me = "phonekeys";
    fprintf(stderr, "%s: phone keys: %s\n", me, t48_phone_keys() ? "yes" : "no");
    t48_audio_route(T48_ROUTE_SPEAKER);
    if (t48_phone_keys() && !strcmp(t48_setting("calls", "1"), "1")) {
        t48_calls_take(1);
        fprintf(stderr, "%s: shows calls\n", me);
    }
    draw(lifted);
    while (t48_poll(&ev, -1) >= 0) {
        if (ev.type == T48_EV_QUIT) break;
        if (ev.type == T48_EV_PAUSE) {
            /* every phone key is up now */
            lifted = 0;
            t48_paused();
        }
        if (ev.type == T48_EV_RESUME || ev.type == T48_EV_THEME) draw(lifted);
        if (ev.type == T48_EV_CALL) {
            ringing = ev.state;
            if (ringing) fprintf(stderr, "%s: call from %s\n", me, t48_call_number());
            else fprintf(stderr, "%s: call gone\n", me);
            continue;
        }
        if (ev.type != T48_EV_KEY) continue;
        if (ev.key == T48_KEY_BACK && ev.state) break;
        if (ringing && ev.state) {
            if (ev.key == T48_KEY_OK) { fprintf(stderr, "%s: answering\n", me); t48_call_answer(T48_ROUTE_SPEAKER); continue; }
            if (ev.key == '#') { fprintf(stderr, "%s: rejecting\n", me); t48_call_reject(); continue; }
            if (ev.key == '1') { t48_call_ring(1); continue; }
            if (ev.key == '0') { t48_call_ring(0); continue; }
        }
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
