/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * t48-audiod: what happens to the samples each 20 ms (issue #24). No I/O in
 * here: the daemon feeds it a microphone frame and the call's loudspeaker
 * frame and gets back the frame for the call and the frame to play. That
 * keeps it testable on a PC.
 */
#ifndef AUDIOD_ENGINE_H
#define AUDIOD_ENGINE_H
#include <stdint.h>
#include "dsp.h"
#include "echo.h"
#include "tone.h"
#include "routes.h"

struct engine {
	int route;		/* t48ac_route */
	int mute;
	int tone;		/* t48ac_tone asked for */
	int ring;
	int ringtone;		/* t48ac_ringtone for the next ring */
	struct tone_def custom;	/* the custom ringtone; pcm NULL until one is loaded */
	int vol[T48AC_VOL_COUNT];
	const struct tone_def *alert_def;	/* what the alert generator plays now */
	struct tone_gen alert;	/* progress tone or ringer */
	struct tone_gen key;	/* key click or DTMF feedback, mixed on top */
	struct echo echo;
	struct dcblock dc;
	struct limiter lim;	/* on whatever goes to the loudspeaker's amplifier */
	int settle;		/* frames of microphone still to hold back after a route change */
	int call;		/* baresip's call stream is up */
	const int16_t *app;	/* an app's frame for the next tick, or NULL */
	int app_gain;		/* what the app's sound was last mixed at, Q15 */
	int app_heard;		/* the last tick played some of it */
	int appmic;		/* an app's microphone is on (on hook: the APPMIC row) */
	int approute;		/* NONE, or HANDSET or HEADSET: the app in front is heard there (APPROUTE) */
	int lift;		/* dB the loudspeaker's limit is lifted: 0, 3, 6 or 9 (LIFT) */
	int appmic_settle;	/* frames still to send it as silence after the microphone came on */
	struct dcblock appmic_dc;
};

void engine_init(struct engine *e);
void engine_set_route(struct engine *e, int route);
void engine_set_volume(struct engine *e, int which, int level);
/* Lift the loudspeaker's limit by 0, 3, 6 or 9 dB (anything else is 0): the
 * limiter's ceiling, and the ringer's and apps' top volume with it */
void engine_set_lift(struct engine *e, int db);
void engine_set_mute(struct engine *e, int on);
void engine_set_tone(struct engine *e, int tone);
void engine_set_ring(struct engine *e, int on);
/* Which ringtone rings: takes effect at once if it is ringing. CUSTOM with
 * no sound loaded plays STANDARD. */
void engine_set_ringtone(struct engine *e, int ringtone);
/* The custom ringtone's samples (16 kHz mono), kept by the caller until the
 * next call; NULL or 0 forgets it. Stops it first if it is sounding. */
void engine_set_custom(struct engine *e, const int16_t *pcm, uint32_t n);
/* The ringtone the ringer plays now, as STATE reports it */
int engine_ringtone(const struct engine *e);
void engine_key(struct engine *e, int key);

/* Whether baresip's call stream is up: with a route set, that is a call */
void engine_set_call(struct engine *e, int up);
/* An app's frame (FRAME samples) for the next tick only */
static inline void engine_app_frame(struct engine *e, const int16_t *frame)
{
	e->app = frame;
}

/* Calls win: an app's sound is not played while the phone rings, a tone
 * plays, or a call is up on a route */
static inline int engine_app_held(const struct engine *e)
{
	return e->ring || tone_active(&e->alert) || (e->route && e->call);
}

/* An app's microphone, on hook only. Turning it on sends the app silence
 * while the microphone's front end settles. */
void engine_set_appmic(struct engine *e, int on);
/* Calls win here too: while the phone rings, a tone plays or a route is set
 * the app gets silence */
static inline int engine_appmic_held(const struct engine *e)
{
	return e->ring || tone_active(&e->alert) || e->route;
}
/* One tick of the app's microphone: 1 and the frame for it in out (the DC
 * taken off), or 0 if it is to have silence (held, or settling). */
int engine_appmic_frame(struct engine *e, const int16_t *mic_in, int16_t *out);

/* Where the app in front is heard and hears from while no call is up
 * (t48ac_route; SPEAKER is the same as NONE). Changing it with the
 * microphone on sends the app silence again while the new one settles. */
void engine_set_approute(struct engine *e, int route);

/* Row of the route table the hardware should be set up for. A call's route
 * first; then the app's, unless the phone rings (the ringer is never put in
 * an earpiece); then the loudspeaker. */
static inline int engine_hw_row(const struct engine *e)
{
	if (e->route)
		return e->route;
	if (e->approute && !e->ring)
		return e->approute;
	return e->appmic ? ROUTE_APPMIC : ROUTE_ALERT;
}

/* True while a tone, the ringer or a key sound is playing */
static inline int engine_sounding(const struct engine *e)
{
	return tone_active(&e->alert) || tone_active(&e->key);
}

/* One tick. mic_in: FRAME samples from the hardware. spk_in: the call's
 * loudspeaker frame, or NULL if there is none. mic_out: for the call.
 * spk_out: for the hardware. */
void engine_tick(struct engine *e, const int16_t *mic_in, const int16_t *spk_in,
		 int16_t *mic_out, int16_t *spk_out);

#endif
