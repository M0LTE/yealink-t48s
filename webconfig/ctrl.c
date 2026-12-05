// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * t48-web: the little client for baresip's control socket (t48ctrl,
 * docs/sip.md), for the things only the phone service can answer: the
 * remembered keys, this phone's identity fingerprint, and forgetting one.
 * t48e2e owns that store, so the page asks it rather than touching the file
 * (docs/e2e.md).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include "web.h"

#define CTRL_MAX (512 * 1024)

static size_t quote(char *out, size_t n, size_t k, const char *v)
{
    for (const char *p = v; *p && k + 3 < n; p++) {
        if (*p == '"' || *p == '\\') out[k++] = '\\';
        if ((unsigned char)*p >= 32) out[k++] = *p;
    }
    return k;
}

/* 0 and the answer's data in out; -2 and baresip's reason in out; -1 when
 * there is no phone service, or it did not answer */
int sip_cmd(const char *command, const char *params, char *out, size_t outn)
{
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
    char json[1024], msg[1100], *rx = NULL;
    size_t rxn = 0, cap = 8192, k;
    int fd, err = -1, n;

    if (out && outn) out[0] = 0;
    if (!wopt.sip || !wopt.sip[0] || strlen(wopt.sip) >= sizeof sa.sun_path)
        return -1;
    strcpy(sa.sun_path, wopt.sip);
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
        close(fd);
        return -1;
    }
    k = (size_t)snprintf(json, sizeof json, "{\"command\":\"%s\",\"token\":\"e2e\"", command);
    if (params) {
        k += (size_t)snprintf(json + k, sizeof json - k, ",\"params\":\"");
        k = quote(json, sizeof json - 4, k, params);
        json[k++] = '"';
    }
    json[k++] = '}';
    json[k] = 0;
    n = snprintf(msg, sizeof msg, "%zu:%s,", k, json);
    if (n < 0 || send(fd, msg, (size_t)n, MSG_NOSIGNAL) != n)
        goto out;
    rx = malloc(cap);
    if (!rx)
        goto out;
    for (;;) {
        ssize_t got;

        if (rxn == cap) {
            char *grown;
            if (cap >= CTRL_MAX) break;
            grown = realloc(rx, cap * 2);
            if (!grown) goto out;
            rx = grown;
            cap *= 2;
        }
        got = recv(fd, rx + rxn, cap - rxn, 0);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        rxn += (size_t)got;
        /* each message: length, ':', that many bytes of JSON, ',' */
        for (size_t i = 0; i < rxn;) {
            size_t len = 0, d = 0;
            const char *e, *data;

            while (i + d < rxn && rx[i + d] >= '0' && rx[i + d] <= '9' && d < 7)
                len = len * 10 + (size_t)(rx[i + d++] - '0');
            if (!d || i + d >= rxn) break;
            if (rx[i + d] != ':' || len > CTRL_MAX) goto out;
            if (rxn < i + d + 1 + len + 1) break;
            e = rx + i + d + 1 + len;
            data = t48_json_get(rx + i + d + 1, e, "data");
            /* one command a connection: any response is its answer */
            if (t48_json_true(t48_json_get(rx + i + d + 1, e, "response"), e)) {
                int ok = t48_json_true(t48_json_get(rx + i + d + 1, e, "ok"), e);
                if (data && out && outn) t48_json_str(data, e, out, outn);
                err = ok ? 0 : -2;
                goto out;
            }
            i += d + 1 + len + 1;
        }
    }
 out:
    free(rx);
    close(fd);
    return err;
}
