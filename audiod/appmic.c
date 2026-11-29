// SPDX-License-Identifier: AGPL-3.0-or-later
/* t48-audiod: an app's microphone. See appmic.h. */
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include "appmic.h"

#ifndef F_GET_SEALS
#define F_GET_SEALS 1034
#define F_SEAL_SHRINK 0x0002
#endif

int appmic_open(struct appmic *m, int fd)
{
	struct stat st;
	int seals = fcntl(fd, F_GET_SEALS);
	void *p;

	appmic_close(m);
	/* without F_SEAL_SHRINK the app could cut the file short and our next
	 * write would be a SIGBUS */
	if (seals < 0 || !(seals & F_SEAL_SHRINK) || fstat(fd, &st) < 0 || st.st_size < T48AC_MIC_BYTES) {
		close(fd);
		return -1;
	}
	p = mmap(0, T48AC_MIC_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (p == MAP_FAILED)
		return -1;
	memset(m, 0, sizeof(*m));
	m->ring = p;
	m->data = (int16_t *)((char *)p + T48AC_MIC_DATA);
	/* the header is ours from here: whatever the shell or the app put there */
	m->ring->magic = T48_MIC_MAGIC;
	m->ring->rate = T48_MIC_RATE;
	m->ring->frames = T48AC_MIC_FRAMES;
	m->ring->data = T48AC_MIC_DATA;
	m->ring->wr = 0;
	m->ring->state = T48_MIC_OFF;
	return 0;
}

void appmic_close(struct appmic *m)
{
	if (!m->ring)
		return;
	m->ring->state = T48_MIC_OFF;
	munmap((void *)m->ring, T48AC_MIC_BYTES);
	m->ring = 0;
	m->on = 0;
}

void appmic_set(struct appmic *m, int on)
{
	if (!m->ring)
		return;
	m->on = on == T48AC_MIC_ON;
	if (!m->on)
		m->ring->state = T48_MIC_OFF;
}

void appmic_put(struct appmic *m, const int16_t *frame, int state)
{
	uint32_t at, first;
	int i;

	if (!appmic_active(m))
		return;
	at = m->wr & (T48AC_MIC_FRAMES - 1);
	first = T48AC_MIC_FRAMES - at;
	if (first > FRAME)
		first = FRAME;
	if (frame) {
		memcpy(m->data + at, frame, first * sizeof(int16_t));
		memcpy(m->data, frame + first, (FRAME - first) * sizeof(int16_t));
		for (i = 0; i < FRAME; i++)
			if (abs(frame[i]) > m->peak)
				m->peak = abs(frame[i]);
	} else {
		memset(m->data + at, 0, first * sizeof(int16_t));
		memset(m->data, 0, (FRAME - first) * sizeof(int16_t));
		m->held++;
	}
	m->wr += FRAME;
	m->frames++;
	__asm__ __volatile__("" ::: "memory");	/* the samples first, then the count that says they are there */
	m->ring->wr = m->wr;
	m->ring->state = (uint32_t)state;
	if (m->ring->waiting) {
		m->ring->waiting = 0;
		syscall(SYS_futex, (void *)&m->ring->wr, FUTEX_WAKE, INT_MAX, 0, 0, 0);
	}
}
