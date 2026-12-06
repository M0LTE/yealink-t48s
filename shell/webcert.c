// SPDX-License-Identifier: AGPL-3.0-or-later
/* The web setup page's own certificate (issue #112, docs/web.md#https): the folder, what the
 * screens say, and when to renew. See webcert.h. */
#include "webcert.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DAY 86400LL

long long webcert_now(void)
{
#ifdef T48_TEST
    const char *e = getenv("T48_NOW");   /* test builds only (make check) */
    if (e && *e) return atoll(e);
#endif
    return (long long)time(NULL);
}

static void path_of(const char *dir, const char *name, char *out, size_t n)
{
    snprintf(out, n, "%s/%s", dir, name);
}

static unsigned char *slurp(const char *path, size_t max, size_t *len)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    unsigned char *b;
    ssize_t k;
    *len = 0;
    if (fd < 0) return NULL;
    if (!(b = malloc(max + 1))) { close(fd); return NULL; }
    while ((k = read(fd, b + *len, max - *len)) > 0 && *len < max) *len += (size_t)k;
    close(fd);
    b[*len] = 0;
    return b;
}

static void state_read(const char *dir, struct webcert *w)
{
    char path[400];
    size_t len;
    path_of(dir, WEBCERT_STATE, path, sizeof path);
    char *t = (char *)slurp(path, 4096, &len);
    if (!t) return;
    for (char *line = strtok(t, "\n"); line; line = strtok(NULL, "\n")) {
        char *v = strchr(line, '=');
        if (!v) continue;
        *v++ = 0;
        if (!strcmp(line, "source")) snprintf(w->source, sizeof w->source, "%s", v);
        else if (!strcmp(line, "directory")) snprintf(w->directory, sizeof w->directory, "%s", v);
        else if (!strcmp(line, "last_try")) w->last_try = atoll(v);
        else if (!strcmp(line, "fails")) w->fails = atoi(v);
        else if (!strcmp(line, "error")) snprintf(w->error, sizeof w->error, "%s", v);
    }
    free(t);
}

void webcert_load(const char *dir, struct webcert *w)
{
    char path[400];
    size_t len;
    unsigned char *der[8];
    size_t dlen[8];
    const char *why;
    memset(w, 0, sizeof *w);
    state_read(dir, w);
    path_of(dir, WEBCERT_CHAIN, path, sizeof path);
    unsigned char *t = slurp(path, WEBCERT_FILE_MAX, &len);
    int n = t ? cert_read(t, len, der, dlen, 8, &why) : -1;
    free(t);
    if (n <= 0) return;
    if (cert_info(der[0], dlen[0], &w->leaf, &why) == 0) {
        /* the rule for SIP's servers too (docs/sip.md#quantum-safe): the key and every
         * signature up the chain; the last signature is the root's key at work */
        int sigs = 1;
        for (int i = 0; i < n; i++) {
            struct cert c;
            if (cert_info(der[i], dlen[i], &c, &why) < 0 || !c.sig_mldsa) sigs = 0;
        }
        w->have = 1;
        w->mldsa = w->leaf.key_mldsa && sigs;
        if (!w->leaf.key_mldsa) snprintf(w->key_text, sizeof w->key_text, "%s, not ML-DSA", w->leaf.key);
        else if (!sigs) snprintf(w->key_text, sizeof w->key_text, "%s, issuer not ML-DSA", w->leaf.key);
        else snprintf(w->key_text, sizeof w->key_text, "%s", w->leaf.key);
    }
    for (int i = 0; i < n; i++) free(der[i]);
}

int webcert_state_save(const char *dir, const struct webcert *w)
{
    char path[400], tmp[410], text[800];
    int n = snprintf(text, sizeof text, "source=%s\ndirectory=%s\nlast_try=%lld\nfails=%d\nerror=%s\n", w->source, w->directory,
                     w->last_try, w->fails, w->error);
    path_of(dir, WEBCERT_STATE, path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    mkdir(dir, 0700);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    if (write(fd, text, (size_t)n) != n || fsync(fd) < 0) { close(fd); unlink(tmp); return -1; }
    close(fd);
    return rename(tmp, path);
}

int webcert_remove(const char *dir)
{
    char path[400], link[400], target[300];
    int gone = 0;
    struct webcert w;
    webcert_load(dir, &w);
    /* the link first: from then on nothing is installed; then the folder it named */
    path_of(dir, WEBCERT_CURRENT, link, sizeof link);
    ssize_t k = readlink(link, target, sizeof target - 1);
    if (k > 0 && !strchr((target[k] = 0, target), '/')) {
        gone |= unlink(link) == 0;
        snprintf(link, sizeof link, "%s/%s", dir, target);
    }
    snprintf(path, sizeof path, "%s/chain.pem", link);
    gone |= unlink(path) == 0;
    snprintf(path, sizeof path, "%s/key.pem", link);
    gone |= unlink(path) == 0;
    rmdir(link);
    /* what it was is forgotten; how ACME has been going is not */
    w.source[0] = w.directory[0] = 0;
    if (gone) webcert_state_save(dir, &w);
    return gone ? 0 : -1;
}

int webcert_url_ok(const char *url)
{
    size_t n = strlen(url);
    if (n <= 8 || n > WEBCERT_URL_MAX || strncmp(url, "https://", 8)) return 0;
    for (const char *p = url; *p; p++)
        if ((unsigned char)*p <= 32 || (unsigned char)*p >= 127 || *p == '"' || *p == '\\') return 0;
    return 1;
}

long long webcert_due(const struct webcert *w, const char *acme, const char *ip, long long now)
{
    long long at;
    if (!acme || !acme[0]) return -1;
    if (!w->have || strcmp(w->source, "acme") || strcmp(w->directory, acme)) at = now;
    else {
        long long life = w->leaf.not_after - w->leaf.not_before;
        at = w->leaf.not_after - (life > 0 ? life / 3 : 0);
        if (ip && ip[0]) {
            char list[sizeof w->leaf.names + 4], want[24];
            snprintf(list, sizeof list, ", %s,", w->leaf.names);
            snprintf(want, sizeof want, ", %s,", ip);
            if (!strstr(list, want)) at = now;   /* the phone has another address now */
        }
    }
    if (w->fails > 0) {
        long long wait = 300;
        for (int i = 1; i < w->fails && wait < 6 * 3600; i++) wait *= 3;
        if (wait > 6 * 3600) wait = 6 * 3600;
        /* a clock that went back (no NTP yet) must not stop it for ever */
        if (w->last_try <= now && w->last_try + wait > at) at = w->last_try + wait;
    }
    return at;
}

int webcert_in_date(const struct webcert *w, long long now)
{
    return w->have && w->leaf.not_before <= now && now < w->leaf.not_after;
}

int webcert_soon(const struct webcert *w, long long now)
{
    long long left = w->leaf.not_after - now, life = w->leaf.not_after - w->leaf.not_before;
    long long soon = life / 6 < 14 * DAY ? life / 6 : 14 * DAY;
    return w->have && webcert_in_date(w, now) && left < soon;
}

void webcert_expiry_text(const struct webcert *w, long long now, char *out, size_t n)
{
    char date[16];
    if (!w->have) { snprintf(out, n, "None"); return; }
    cert_date(w->leaf.not_after, date, sizeof date);
    long long left = w->leaf.not_after - now;
    int soon = webcert_soon(w, now);
    if (left <= 0) snprintf(out, n, "Expired %s", date);
    else if (now < w->leaf.not_before) snprintf(out, n, "Not valid yet");
    else if (soon && left >= DAY) snprintf(out, n, "In %lld day%s, %s", left / DAY, left < 2 * DAY ? "" : "s", date);
    else if (soon) snprintf(out, n, "In %lld hour%s, %s", left > 3600 ? left / 3600 : 1, left < 2 * 3600 ? "" : "s", date);
    else snprintf(out, n, "%s", date);
}
