// SPDX-License-Identifier: AGPL-3.0-or-later
/* Remembered keys, as the screens show them (docs/e2e.md): the answer of
 * t48e2e's e2e_keys command, split into its lines, and the short and full
 * fingerprints and the date in the words the screens use. Shared by the
 * shell and the web setup page. */
#ifndef E2EKEYS_H
#define E2EKEYS_H

#include <stddef.h>

enum { E2E_KEYS_MAX = 1000 };

struct e2e_key {
    char contact[256];   /* sip:user@host, as the store has it: up to 255 */
    char fp[17];         /* the first 16 hex digits of the fingerprint */
    long long when;      /* seconds since 1970, or 0: no date in the store */
};

/* the e2e_keys answer, "total=N;" then "contact fp when;" newest first: how
 * many were read, and the whole store's count in *total */
int e2e_keys_parse(const char *text, struct e2e_key *out, int max, int *total);

/* the first 16 hex digits in groups of 4: "3f2a 9c01 77de 0b4e" */
void e2e_fp_short(const char *hex, char *out, size_t n);

/* all 64, in groups of 4 */
void e2e_fp_full(const char *hex, char *out, size_t n);

/* "23 Nov 2026", or "" when the store has no date */
void e2e_date(long long when, char *out, size_t n);

/* the address as a person says it: "sip:1001@example.com" -> "1001@example.com" */
const char *e2e_aor(const char *contact);

#endif
