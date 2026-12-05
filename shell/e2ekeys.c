// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * Remembered keys for the screens (e2ekeys.h, docs/e2e.md). t48e2e owns the
 * store; this only reads what its e2e_keys and e2e_identity commands say.
 * The short form is the first 16 hex digits of the SHA-256 fingerprint, in
 * groups of 4, which is what two people read to each other.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "e2ekeys.h"

/* a fingerprint in groups of four: as many hex digits as there are, up to n - 1 */
static void groups(const char *hex, char *out, size_t n, size_t digits)
{
    size_t used = 0, shown = 0;

    out[0] = 0;
    for (const char *p = hex; *p && shown < digits && used + 2 < n; p++) {
        if (!isxdigit((unsigned char)*p)) continue;
        if (shown && shown % 4 == 0 && used + 1 < n) out[used++] = ' ';
        out[used++] = *p;
        shown++;
    }
    out[used] = 0;
}

void e2e_fp_short(const char *hex, char *out, size_t n)
{
    groups(hex ? hex : "", out, n, 16);
}

void e2e_fp_full(const char *hex, char *out, size_t n)
{
    groups(hex ? hex : "", out, n, 64);
}

void e2e_date(long long when, char *out, size_t n)
{
    struct tm tm;
    time_t t;

    out[0] = 0;
    if (when <= 0 || n < 12) return;
    t = (time_t)when;
    if (!localtime_r(&t, &tm)) return;
    if (!strftime(out, n, "%d %b %Y", &tm)) {
        out[0] = 0;
        return;
    }
    if (out[0] == '0' && out[1]) memmove(out, out + 1, strlen(out));
}

const char *e2e_aor(const char *contact)
{
    if (!contact) return "";
    if (!strncmp(contact, "sips:", 5)) return contact + 5;
    if (!strncmp(contact, "sip:", 4)) return contact + 4;
    return contact;
}

/* "total=N;contact fp when;contact fp when;": a contact has no spaces, so
 * the fields are split on them; when is "-" for a line from before dates */
int e2e_keys_parse(const char *text, struct e2e_key *out, int max, int *total)
{
    const char *p = text ? text : "";
    int n = 0, seen_total = 0;

    if (total) *total = 0;
    while (*p && n < max) {
        const char *end = strchr(p, ';');
        char rec[400], *contact, *fp, *when, *more;
        size_t len = end ? (size_t)(end - p) : strlen(p);

        if (len >= sizeof(rec)) len = sizeof(rec) - 1;
        memcpy(rec, p, len);
        rec[len] = 0;
        p = end ? end + 1 : p + strlen(p);
        contact = rec;
        while (*contact == ' ') contact++;
        if (!*contact) continue;
        if (!strncmp(contact, "total=", 6)) {
            if (total) *total = atoi(contact + 6);
            seen_total = 1;
            continue;
        }
        fp = strchr(contact, ' ');
        if (!fp) continue;
        *fp++ = 0;
        while (*fp == ' ') fp++;
        when = strchr(fp, ' ');
        if (!when) continue;
        *when++ = 0;
        while (*when == ' ') when++;
        more = strchr(when, ' ');
        if (more) *more = 0;
        if (strlen(fp) != 16 || strlen(contact) >= sizeof(out[0].contact)) continue;
        snprintf(out[n].contact, sizeof(out[0].contact), "%s", contact);
        snprintf(out[n].fp, sizeof(out[0].fp), "%s", fp);
        out[n].when = *when && *when != '-' ? atoll(when) : 0;
        n++;
    }
    if (total && !seen_total) *total = n;
    return n;
}
