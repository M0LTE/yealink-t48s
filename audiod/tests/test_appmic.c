// SPDX-License-Identifier: AGPL-3.0-or-later
/* t48-audiod test: an app's microphone. The ring (only a sealed memfd of the
 * right size is taken, every sample written once and in order round the
 * ring, an app that scribbles on it cannot change what we write, the wake-up
 * flag), and the rules in the engine: the route, the settling time, the DC,
 * and that calls win. */
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include "t.h"
#include "../appmic.h"
#include "../engine.h"

#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#define F_SEAL_SEAL 1
#define F_SEAL_SHRINK 2
#define F_SEAL_GROW 4
#endif

static int ring_fd(int bytes, int sealed)
{
	int fd = memfd_create("t48-mic", MFD_CLOEXEC | MFD_ALLOW_SEALING);

	if (fd < 0 || ftruncate(fd, bytes) < 0)
		exit(77);
	if (sealed && fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) < 0)
		exit(77);
	return fd;
}

int main(void)
{
	struct appmic m;
	struct t48_mic_ring *ring;
	int16_t *data, in[FRAME], out[FRAME];
	int16_t v = 0, want = 0;
	int fd, i, k, ok;

	memset(&m, 0, sizeof(m));

	/* only a sealed memfd of the full size is taken */
	CHECK(appmic_open(&m, ring_fd(T48AC_MIC_BYTES, 0)) < 0 && !m.ring);
	CHECK(appmic_open(&m, ring_fd(T48AC_MIC_BYTES - 4096, 1)) < 0 && !m.ring);
	CHECK(appmic_open(&m, open("/dev/null", O_RDWR)) < 0 && !m.ring);
	appmic_put(&m, in, T48_MIC_ON);	/* nothing to write to: nothing happens */

	fd = ring_fd(T48AC_MIC_BYTES, 1);
	ring = mmap(0, T48AC_MIC_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	data = (int16_t *)((char *)ring + T48AC_MIC_DATA);
	ring->wr = 999;	/* the header is the service's once it takes the ring */
	CHECK(appmic_open(&m, dup(fd)) == 0 && m.ring);
	CHECK(ring->magic == T48_MIC_MAGIC && ring->rate == 16000 && ring->frames == T48AC_MIC_FRAMES &&
	      ring->data == T48AC_MIC_DATA && ring->wr == 0 && ring->state == T48_MIC_OFF);

	/* off: nothing is written */
	appmic_put(&m, in, T48_MIC_ON);
	CHECK(ring->wr == 0 && !appmic_active(&m));
	appmic_set(&m, T48AC_MIC_ON);
	CHECK(appmic_active(&m));

	/* round the ring many times: every sample once, in order */
	for (k = 0, ok = 1; k < 100; k++) {
		for (i = 0; i < FRAME; i++)
			in[i] = ++v;
		appmic_put(&m, in, T48_MIC_ON);
		ok &= ring->wr == (uint32_t)(k + 1) * FRAME && ring->state == T48_MIC_ON;
		for (i = 0; i < FRAME; i++)
			ok &= data[(ring->wr - FRAME + (uint32_t)i) & (T48AC_MIC_FRAMES - 1)] == ++want;
	}
	CHECK(ok && m.frames == 100 && m.peak == 32000);

	/* held: silence at the same rate, and the app is told */
	appmic_put(&m, 0, T48_MIC_HELD);
	for (i = 0, ok = 1; i < FRAME; i++)
		ok &= data[(ring->wr - FRAME + (uint32_t)i) & (T48AC_MIC_FRAMES - 1)] == 0;
	CHECK(ok && ring->state == T48_MIC_HELD && ring->wr == 101 * FRAME && m.held == 1);

	/* an app that scribbles on the ring cannot change where we write */
	ring->wr = 5;
	ring->frames = ring->data = 0xffffffff;
	appmic_put(&m, in, T48_MIC_ON);
	CHECK(ring->wr == 102 * FRAME && data[(102 * FRAME - 1) & (T48AC_MIC_FRAMES - 1)] == in[FRAME - 1]);

	/* the app's wake-up flag is cleared when it is served */
	ring->waiting = 1;
	appmic_put(&m, in, T48_MIC_ON);
	CHECK(ring->waiting == 0);

	/* off, then let go */
	appmic_set(&m, T48AC_MIC_OFF);
	CHECK(ring->state == T48_MIC_OFF && !appmic_active(&m));
	appmic_put(&m, in, T48_MIC_ON);
	CHECK(ring->wr == 103 * FRAME);
	appmic_close(&m);
	CHECK(!m.ring);

	/* ---- the engine ---- */
	{
		struct engine e;
		static int16_t mic[FRAME], mo[FRAME], so[FRAME];

		/* a 1 kHz tone on a large DC offset, as a microphone might give */
		sine_fill(mic, FRAME, 1000, 8000, 0);
		for (i = 0; i < FRAME; i++)
			mic[i] = (int16_t)(mic[i] + 9000);
		engine_init(&e);
		CHECK(engine_hw_row(&e) == ROUTE_ALERT && !engine_appmic_frame(&e, mic, out));
		/* on: its own row, and silence while the microphone settles (0.5 s) */
		engine_set_appmic(&e, 1);
		CHECK(engine_hw_row(&e) == ROUTE_APPMIC);
		CHECK(routes[ROUTE_APPMIC].amp && routes[ROUTE_APPMIC].cap_dev == 0 && routes[ROUTE_APPMIC].echo == ECHO_NONE);
		for (k = 0, ok = 0; k < 25; k++)
			ok += engine_appmic_frame(&e, mic, out);
		CHECK(ok == 0);
		/* then the microphone, with the DC already off in the first frame heard */
		CHECK(engine_appmic_frame(&e, mic, out));
		{
			long s = 0;
			for (i = 0; i < FRAME; i++)
				s += out[i];
			CHECK_RANGE((double)s / FRAME, -1500, 1500);
		}
		for (k = 0, ok = 0; k < 100; k++)
			ok += engine_appmic_frame(&e, mic, out);
		CHECK(ok == 100);
		CHECK_RANGE(tone_amp(out, FRAME, 1000), 7600, 8400);
		{
			long s = 0;
			for (i = 0; i < FRAME; i++)
				s += out[i];
			CHECK_RANGE((double)s / FRAME, -300, 300);
		}
		/* calls win: ringing, a tone, a route set */
		engine_set_ring(&e, 1);
		CHECK(!engine_appmic_frame(&e, mic, out));
		engine_set_ring(&e, 0);
		/* the ringer fades out over a frame or two first */
		for (k = 0, ok = 0; k < 5 && !ok; k++) {
			engine_tick(&e, mic, 0, mo, so);
			ok = engine_appmic_frame(&e, mic, out);
		}
		CHECK(ok && k <= 3);
		engine_set_tone(&e, T48AC_TONE_DIAL);
		CHECK(!engine_appmic_frame(&e, mic, out));
		engine_set_tone(&e, T48AC_TONE_OFF);
		for (k = 0, ok = 0; k < 5 && !ok; k++) {
			engine_tick(&e, mic, 0, mo, so);
			ok = engine_appmic_frame(&e, mic, out);
		}
		CHECK(ok);
		engine_set_route(&e, T48AC_ROUTE_HANDSET);
		CHECK(engine_hw_row(&e) == T48AC_ROUTE_HANDSET && !engine_appmic_frame(&e, mic, out));
		/* the call's microphone is not the app's business, and the app's
		 * row is never what the call hears */
		engine_tick(&e, mic, 0, mo, so);
		/* back on hook: the APPMIC row again, and it settles again */
		engine_set_route(&e, T48AC_ROUTE_NONE);
		CHECK(engine_hw_row(&e) == ROUTE_APPMIC);
		for (k = 0, ok = 0; k < 25; k++)
			ok += engine_appmic_frame(&e, mic, out);
		CHECK(ok == 0 && engine_appmic_frame(&e, mic, out));
		/* on hook the call gets nothing, microphone on for the app or not */
		engine_tick(&e, mic, 0, mo, so);
		CHECK(rms(mo, FRAME) == 0);
		/* an app that has the phone keys picks its own route (APPROUTE):
		 * the handset's row, and the microphone settles again */
		engine_set_approute(&e, T48AC_ROUTE_HANDSET);
		CHECK(e.approute == T48AC_ROUTE_HANDSET && engine_hw_row(&e) == T48AC_ROUTE_HANDSET);
		for (k = 0, ok = 0; k < 25; k++)
			ok += engine_appmic_frame(&e, mic, out);
		CHECK(ok == 0 && engine_appmic_frame(&e, mic, out));
		/* it is not a call: the call gets nothing, and the app is not held */
		engine_tick(&e, mic, 0, mo, so);
		CHECK(rms(mo, FRAME) == 0 && !engine_appmic_held(&e) && !engine_app_held(&e));
		/* the ringer is never put in an earpiece: ringing, the loudspeaker's row, and the app held */
		engine_set_ring(&e, 1);
		CHECK(engine_hw_row(&e) == ROUTE_APPMIC && engine_appmic_held(&e));
		engine_set_ring(&e, 0);
		CHECK(engine_hw_row(&e) == T48AC_ROUTE_HANDSET);
		/* a call's route comes first */
		engine_set_route(&e, T48AC_ROUTE_SPEAKER);
		CHECK(engine_hw_row(&e) == T48AC_ROUTE_SPEAKER);
		engine_set_route(&e, T48AC_ROUTE_NONE);
		/* the headset; SPEAKER and anything else is the loudspeaker as before */
		engine_set_approute(&e, T48AC_ROUTE_HEADSET);
		CHECK(engine_hw_row(&e) == T48AC_ROUTE_HEADSET);
		engine_set_approute(&e, T48AC_ROUTE_SPEAKER);
		CHECK(e.approute == T48AC_ROUTE_NONE && engine_hw_row(&e) == ROUTE_APPMIC);
		engine_set_approute(&e, 9);
		CHECK(e.approute == T48AC_ROUTE_NONE);
		/* with no microphone, the app's route still sets the hardware (its sound is heard there) */
		engine_set_appmic(&e, 0);
		engine_set_approute(&e, T48AC_ROUTE_HANDSET);
		CHECK(engine_hw_row(&e) == T48AC_ROUTE_HANDSET);
		engine_set_approute(&e, T48AC_ROUTE_NONE);
		/* off */
		CHECK(engine_hw_row(&e) == ROUTE_ALERT && !engine_appmic_frame(&e, mic, out));
	}
	T_DONE("test_appmic");
}
