// SPDX-License-Identifier: AGPL-3.0-or-later
/* The web setup page's certificate (webcert.c, issue #112) on its own: reading the folder, when
 * the phone asks its ACME CA again, and what the screens say. Every time is given, none read
 * from the clock. The certificates are tests/certs (keys thrown away): an ML-DSA-65 leaf for
 * 192.0.2.10 under an ML-DSA-65 intermediate, and a self-signed RSA-2048 one. */
#include "../webcert.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s\n", what); fails++; } } while (0)
#define DAY 86400LL
#define URL "https://ca.example.com/acme/directory"

static void copy(const char *from, const char *dir, const char *name)
{
    char path[400], buf[65536];
    FILE *f = fopen(from, "r");
    size_t n = f ? fread(buf, 1, sizeof buf, f) : 0;
    if (f) fclose(f);
    snprintf(path, sizeof path, "%s/%s", dir, name);
    f = fopen(path, "w");
    if (f) { fwrite(buf, 1, n, f); fclose(f); }
}

int main(void)
{
    char dir[] = "/tmp/t48-webcert-XXXXXX", text[100], path[400];
    struct webcert w;
    CHECK(mkdtemp(dir) != NULL, "a folder");

    /* nothing there */
    webcert_load(dir, &w);
    CHECK(!w.have && !w.source[0] && !w.fails, "an empty folder: no certificate");
    webcert_expiry_text(&w, 0, text, sizeof text);
    CHECK(!strcmp(text, "None"), "None");
    CHECK(webcert_due(&w, "", "192.0.2.10", 1000) == -1, "ACME off: never due");
    CHECK(webcert_due(&w, URL, "192.0.2.10", 1000) == 1000, "no certificate: due at once");
    CHECK(webcert_remove(dir) < 0, "nothing to remove");

    /* an ML-DSA certificate the phone's ACME client got (here "current" is a folder, not a link: either will do) */
    snprintf(path, sizeof path, "%s/%s", dir, WEBCERT_CURRENT);
    mkdir(path, 0700);
    copy("tests/certs/pq-chain.pem", dir, WEBCERT_CHAIN);
    copy("tests/certs/pq-chain.pem", dir, WEBCERT_KEY);   /* any file: only that it is there */
    webcert_load(dir, &w);
    CHECK(w.have && w.mldsa && !strcmp(w.key_text, "ML-DSA-65"), "ML-DSA all the way up");
    long long nb = w.leaf.not_before, na = w.leaf.not_after, life = na - nb;
    CHECK(life == 90 * DAY, "a 90-day certificate");
    snprintf(w.source, sizeof w.source, "acme");
    snprintf(w.directory, sizeof w.directory, "%s", URL);
    CHECK(webcert_state_save(dir, &w) == 0, "state saved");
    webcert_load(dir, &w);
    CHECK(!strcmp(w.source, "acme") && !strcmp(w.directory, URL), "state read back");

    /* renewal: once two thirds of its life have gone */
    CHECK(webcert_due(&w, URL, "192.0.2.10", nb + DAY) == na - life / 3, "due 30 days before expiry");
    CHECK(webcert_due(&w, URL, "192.0.2.10", na - DAY) == na - life / 3, "overdue: due (in the past)");
    CHECK(webcert_due(&w, URL, "192.0.2.99", nb + DAY) == nb + DAY, "another address: due at once");
    CHECK(webcert_due(&w, URL, "192.0.2.1", nb + DAY) == nb + DAY, "an address is matched whole");
    CHECK(webcert_due(&w, URL, "", nb + DAY) == na - life / 3, "no address yet: by the date alone");
    CHECK(webcert_due(&w, "https://other.example.com/directory", "192.0.2.10", nb + DAY) == nb + DAY, "another directory: due at once");
    snprintf(w.source, sizeof w.source, "upload");
    CHECK(webcert_due(&w, URL, "192.0.2.10", nb + DAY) == nb + DAY, "uploaded, then ACME turned on: due at once");
    snprintf(w.source, sizeof w.source, "acme");

    /* after failures it waits: 5 minutes, then 15, 45, ... at most 6 hours */
    long long t = na - DAY;
    w.last_try = t;
    w.fails = 1;
    CHECK(webcert_due(&w, URL, "192.0.2.10", t) == t + 300, "one failure: 5 minutes");
    w.fails = 2;
    CHECK(webcert_due(&w, URL, "192.0.2.10", t) == t + 900, "two: 15 minutes");
    w.fails = 3;
    CHECK(webcert_due(&w, URL, "192.0.2.10", t) == t + 2700, "three: 45 minutes");
    w.fails = 40;
    CHECK(webcert_due(&w, URL, "192.0.2.10", t) == t + 6 * 3600, "many: 6 hours");
    w.last_try = t + 10 * DAY;
    CHECK(webcert_due(&w, URL, "192.0.2.10", t) == na - life / 3, "a last try in the future (the clock went back): not waited for");
    w.fails = 0;

    /* what the screens say */
    webcert_expiry_text(&w, nb + DAY, text, sizeof text);
    char date[16];
    cert_date(na, date, sizeof date);
    CHECK(!strcmp(text, date), "well in date: the date");
    CHECK(webcert_in_date(&w, nb + DAY) && !webcert_soon(&w, nb + DAY), "in date, not soon");
    webcert_expiry_text(&w, na - 5 * DAY - 10, text, sizeof text);
    char want[80];
    snprintf(want, sizeof want, "In 5 days, %s", date);
    CHECK(!strcmp(text, want) && webcert_soon(&w, na - 5 * DAY), "in 5 days");
    webcert_expiry_text(&w, na - DAY - 10, text, sizeof text);
    snprintf(want, sizeof want, "In 1 day, %s", date);
    CHECK(!strcmp(text, want), "in 1 day");
    webcert_expiry_text(&w, na - 3 * 3600 - 10, text, sizeof text);
    snprintf(want, sizeof want, "In 3 hours, %s", date);
    CHECK(!strcmp(text, want), "in 3 hours");
    webcert_expiry_text(&w, na - 60, text, sizeof text);
    snprintf(want, sizeof want, "In 1 hour, %s", date);
    CHECK(!strcmp(text, want), "in under an hour");
    webcert_expiry_text(&w, na, text, sizeof text);
    snprintf(want, sizeof want, "Expired %s", date);
    CHECK(!strcmp(text, want) && !webcert_in_date(&w, na), "expired");
    webcert_expiry_text(&w, nb - 1, text, sizeof text);
    CHECK(!strcmp(text, "Not valid yet") && !webcert_in_date(&w, nb - 1), "not valid yet");

    /* a classical certificate, uploaded: labelled */
    copy("tests/certs/rsa-leaf.pem", dir, WEBCERT_CHAIN);
    webcert_load(dir, &w);
    CHECK(w.have && !w.mldsa && !strcmp(w.key_text, "RSA-2048, not ML-DSA"), "RSA: not ML-DSA");
    /* an ML-DSA leaf whose issuer is not: the leaf alone does not count */
    {
        char a[65536], b[65536];
        FILE *f = fopen("tests/certs/pq-chain.pem", "r");
        size_t n = f ? fread(a, 1, sizeof a - 1, f) : 0;
        if (f) fclose(f);
        a[n] = 0;
        char *second = strstr(a + 10, "-----BEGIN CERTIFICATE-----");
        if (second) *second = 0;                        /* the leaf alone... */
        f = fopen("tests/certs/rsa-leaf.pem", "r");
        n = f ? fread(b, 1, sizeof b - 1, f) : 0;
        if (f) fclose(f);
        b[n] = 0;
        snprintf(path, sizeof path, "%s/%s", dir, WEBCERT_CHAIN);
        f = fopen(path, "w");
        if (f) { fputs(a, f); fputs(b, f); fclose(f); }   /* ...then a certificate signed with RSA above it */
        webcert_load(dir, &w);
        CHECK(w.have && !w.mldsa && !strcmp(w.key_text, "ML-DSA-65, issuer not ML-DSA"), "an RSA signature in the chain: issuer not ML-DSA");
    }

    /* ACME directory URLs */
    CHECK(webcert_url_ok(URL) && webcert_url_ok("https://10.0.0.1:9000/d"), "https URLs");
    CHECK(!webcert_url_ok("http://ca.example.com/d") && !webcert_url_ok("https://") && !webcert_url_ok("https://a b") &&
          !webcert_url_ok("https://a\"b") && !webcert_url_ok("ftp://x") && !webcert_url_ok(""), "not https, or junk in it");

    /* remove: the certificate and key go, how ACME was going stays */
    w.fails = 2;
    snprintf(w.error, sizeof w.error, "no answer from ca.example.com");
    webcert_state_save(dir, &w);
    CHECK(webcert_remove(dir) == 0, "removed");
    webcert_load(dir, &w);
    CHECK(!w.have && !w.source[0] && w.fails == 2 && !strcmp(w.error, "no answer from ca.example.com"), "gone; the failures kept");
    snprintf(path, sizeof path, "%s/%s", dir, WEBCERT_KEY);
    CHECK(access(path, F_OK) != 0, "the key is gone");
    snprintf(path, sizeof path, "%s/%s", dir, WEBCERT_CURRENT);
    CHECK(access(path, F_OK) != 0, "and its folder");

    /* as t48-web leaves it: "current" a link to a folder; remove takes both */
    {
        char gen[460], link[460];
        snprintf(gen, sizeof gen, "%s/g1", dir);
        mkdir(gen, 0700);
        snprintf(link, sizeof link, "%s/%s", dir, WEBCERT_CURRENT);
        CHECK(symlink("g1", link) == 0, "a link");
        copy("tests/certs/pq-chain.pem", gen, "chain.pem");
        copy("tests/certs/pq-chain.pem", gen, "key.pem");
        webcert_load(dir, &w);
        CHECK(w.have, "read through the link");
        CHECK(webcert_remove(dir) == 0 && access(link, F_OK) != 0 && access(gen, F_OK) != 0, "link and folder removed");
    }

    snprintf(path, sizeof path, "%s/%s", dir, WEBCERT_STATE);
    unlink(path);
    rmdir(dir);
    printf("%s\n", fails ? "test_webcert: FAILED" : "test_webcert: all passed");
    return fails ? 1 : 0;
}
