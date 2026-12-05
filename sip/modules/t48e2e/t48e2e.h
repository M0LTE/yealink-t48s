/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A call's end-to-end state, for t48ctrl's events and catch-up
 * (docs/e2e.md, docs/sip.md#control-interface). Both modules are built into
 * the one static baresip, so t48ctrl calls this directly.
 */
#ifndef T48E2E_H
#define T48E2E_H

#include <stdbool.h>

struct call;

struct t48e2e_state {
	const char *level;      /* "classic", "e2e", "verified" */
	const char *sas;        /* the code once both sides have it, or NULL */
	const char *sas_fail;   /* why there is no code, or NULL */
	bool key_changed;
};

bool t48e2e_call_state(const struct call *call, struct t48e2e_state *st);

#endif
