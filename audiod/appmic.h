/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * t48-audiod: an app's microphone (docs/audiod.md). Each tick we write one
 * frame of the base microphone into a ring in memory shared with the app
 * (struct t48_mic_ring) and move wr. No socket, no copy but that one.
 *
 * The app is not trusted. The ring is a memfd sealed against shrinking, so
 * writing it cannot fault. We never wait for the app and believe nothing it
 * writes: our own count of what has been written is kept here and copied
 * out, and the size and place of the samples are constants. The only thing
 * read back is `waiting`, which says whether to wake it.
 */
#ifndef AUDIOD_APPMIC_H
#define AUDIOD_APPMIC_H
#include <stdint.h>
#include "dsp.h"
#include "t48_proto.h"
#include "include/t48_audio_ctl.h"

struct appmic {
	volatile struct t48_mic_ring *ring;	/* NULL: no app has a microphone */
	int16_t *data;
	int on;			/* T48AC_MIC_ON: wanted, the app in front */
	uint32_t wr;		/* samples written: ours, the ring's copy is for the app */
	/* for the log */
	unsigned long frames, held;
	int peak;
};

/* Take over the ring behind fd (which is closed, either way): 0, or -1 if it
 * is not a sealed memfd of the right size. Any ring held before is let go. */
int appmic_open(struct appmic *m, int fd);
void appmic_close(struct appmic *m);
/* On or off (T48AC_MIC_ON or OFF). */
void appmic_set(struct appmic *m, int on);
static inline int appmic_active(const struct appmic *m)
{
	return m->ring && m->on;
}
/* One tick: FRAME samples, or silence if frame is NULL. state: what goes into
 * the ring's state for the app (T48_MIC_ON or T48_MIC_HELD). */
void appmic_put(struct appmic *m, const int16_t *frame, int state);

#endif
