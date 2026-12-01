// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * t48-app: the app manager (issue #22). list, install, update, remove, and
 * check (issue #80), which the daily check runs.
 *
 * A feed is an index.json at an https address (docs/apps.md); each entry
 * gives a package's address, size and SHA-256. There are several (issue 81):
 * the official feed first, then the ones the owner added. They are read a few at a
 * time, each with a short time limit and all of them with one, so one slow or broken
 * feed holds up none of the others. Every feed but the official one is someone
 * else's: its packages get the same checks, nothing it says is trusted further than
 * that, and it can never update an app it did not install (app_follows). A package (.t48app) is a
 * gzipped tar holding one folder named after the app's id. Installing is:
 * fetch the index, refuse an app written for a newer API level than this
 * shell speaks, download the package with curl, check its size and SHA-256
 * against the index, unpack it beside the installed apps (plain files and
 * folders only, all inside the one folder), read its manifest, and only then
 * move it into place with a rename. Nothing half-installed is ever visible.
 *
 * The shell's Apps screen runs this same code as a child process with
 * --machine and reads its lines, so the screen never waits on the network.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "shell.h"

#define MAX_INDEX (512 * 1024)
#define MAX_PACKAGE (32L * 1024 * 1024)
#define MAX_UNPACKED (96L * 1024 * 1024)
#define MAX_FILES 4000
#define MAX_FEED_APPS T48_FEED_APPS
#define MAX_ONE_FEED 128    /* from any one */
#define INDEX_SECONDS 15    /* each feed's time limit; T48_FEED_TIMEOUT in the tests */
#define FETCH_AT_ONCE 3     /* feeds fetched at the same time */
#define CA_BUNDLE "/etc/ssl/certs/ca-certificates.crt"

static int machine;              /* --machine: lines for the shell instead of words for a person */
static const char *from_feed;    /* --from NAME: install from that feed, not the first that has it */
static char apps_dir[300];       /* where apps are installed: the first folder of --apps */
static char errtxt[300];

static void fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(errtxt, sizeof errtxt, fmt, ap);
    va_end(ap);
}

static void progress(const char *what, int percent)
{
    if (!machine) return;
    if (percent >= 0) printf("progress %s %d\n", what, percent);
    else printf("progress %s\n", what);
    fflush(stdout);
}

/* ---------- SHA-256 ---------- */

struct sha256 { uint32_t h[8]; unsigned char buf[64]; size_t n; unsigned long long total; };

static const uint32_t sha_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_block(struct sha256 *s, const unsigned char *p)
{
    uint32_t w[64], a[8];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    memcpy(a, s->h, sizeof a);
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = a[7] + (ROR(a[4], 6) ^ ROR(a[4], 11) ^ ROR(a[4], 25)) + ((a[4] & a[5]) ^ (~a[4] & a[6])) + sha_k[i] + w[i];
        uint32_t t2 = (ROR(a[0], 2) ^ ROR(a[0], 13) ^ ROR(a[0], 22)) + ((a[0] & a[1]) ^ (a[0] & a[2]) ^ (a[1] & a[2]));
        memmove(a + 1, a, 7 * sizeof a[0]);
        a[4] += t1;
        a[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) s->h[i] += a[i];
}

static void sha_init(struct sha256 *s)
{
    static const uint32_t h0[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, h0, sizeof h0);
    s->n = 0;
    s->total = 0;
}

static void sha_add(struct sha256 *s, const unsigned char *p, size_t len)
{
    s->total += len;
    while (len) {
        size_t k = 64 - s->n < len ? 64 - s->n : len;
        memcpy(s->buf + s->n, p, k);
        s->n += k; p += k; len -= k;
        if (s->n == 64) { sha_block(s, s->buf); s->n = 0; }
    }
}

static void sha_hex(struct sha256 *s, char out[65])
{
    unsigned long long bits = s->total * 8;
    unsigned char pad[72] = {0x80}, len[8];
    for (int i = 0; i < 8; i++) len[i] = (unsigned char)(bits >> (56 - 8 * i));
    sha_add(s, pad, (s->n < 56 ? 56 : 120) - s->n);
    sha_add(s, len, 8);
    for (int i = 0; i < 8; i++) sprintf(out + i * 8, "%08x", s->h[i]);
}

/* size and SHA-256 of a file: 0, or -1 */
static int sha_file(const char *path, char hex[65], long *size)
{
    unsigned char b[8192];
    struct sha256 s;
    size_t n;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    sha_init(&s);
    while ((n = fread(b, 1, sizeof b, f)) > 0) sha_add(&s, b, n);
    fclose(f);
    *size = (long)s.total;
    sha_hex(&s, hex);
    return 0;
}

/* ---------- small things ---------- */

static int rm_one(const char *p, const struct stat *st, int flag, struct FTW *f)
{
    (void)st; (void)flag; (void)f;
    return remove(p) < 0 && errno != ENOENT ? -1 : 0;
}

static void rm_rf(const char *path) { nftw(path, rm_one, 16, FTW_DEPTH | FTW_PHYS); }

static long tree_bytes;
static int add_one(const char *p, const struct stat *st, int flag, struct FTW *f)
{
    (void)p; (void)f;
    if (flag == FTW_F) tree_bytes += (long)st->st_size;
    return 0;
}

static long dir_size(const char *path)
{
    tree_bytes = 0;
    nftw(path, add_one, 16, FTW_PHYS);
    return tree_bytes;
}

/* curl's exit code in words */
static void curl_why(int code, char *out, size_t n)
{
    switch (code) {
    case 127: snprintf(out, n, "curl is not installed"); break;
    case 6: snprintf(out, n, "server not found: check the network"); break;
    case 7: snprintf(out, n, "cannot reach the server"); break;
    case 22: case 37: snprintf(out, n, "not found on the server"); break;
    case 28: snprintf(out, n, "download timed out"); break;
    case 35: case 51: case 60: case 77: snprintf(out, n, "TLS failed: check the clock"); break;
    case 63: snprintf(out, n, "file too large"); break;
    case 1: snprintf(out, n, "address not allowed"); break;
    default: snprintf(out, n, "download failed (curl %d)", code);
    }
}

/* Start curl on one address. proto: the schemes it may use, as curl's --proto takes
 * them; it never follows a redirect off https. */
static pid_t curl_start(const char *url, const char *dest, long max_bytes, const char *proto, int seconds)
{
    char maxs[24], secs[16];
    int https = !strncmp(url, "https://", 8);
    snprintf(maxs, sizeof maxs, "%ld", max_bytes);
    snprintf(secs, sizeof secs, "%d", seconds);
    unlink(dest);
    pid_t pid = fork();
    if (pid == 0) {
        int null = open("/dev/null", O_RDWR);
        if (null >= 0) { dup2(null, 0); dup2(null, 1); dup2(null, 2); }
        /* the phone's curl is built without knowing where the CA bundle is */
        if (access(CA_BUNDLE, R_OK) == 0) setenv("CURL_CA_BUNDLE", CA_BUNDLE, 0);
        execlp("curl", "curl", "-fsSL", "--proto", proto, "--proto-redir", https ? "=https" : "=https,http",
               "--connect-timeout", seconds < 20 ? secs : "20", "--max-time", secs, "--max-filesize", maxs, "-o", dest, "--", url,
               (char *)NULL);
        _exit(127);
    }
    return pid;
}

/* Run curl and wait, saying how far it has got. 0, or -1 with the reason. */
static int fetch(const char *url, const char *dest, long max_bytes, long expect, const char *what, const char *proto)
{
    pid_t pid = curl_start(url, dest, max_bytes, proto, 600);
    if (pid < 0) { fail("cannot start a download (%s)", strerror(errno)); return -1; }
    int status, last = -1;
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
        if (r < 0 && errno != EINTR) { fail("download lost"); return -1; }
        struct stat st;
        if (expect > 0 && stat(dest, &st) == 0) {
            int pc = (int)((long long)st.st_size * 100 / expect);
            if (pc > 99) pc = 99;
            if (pc != last) progress(what, last = pc);
            if (st.st_size > max_bytes) kill(pid, SIGKILL);
        }
        usleep(100000);
    }
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (code == 0) return 0;
    unlink(dest);
    curl_why(code, errtxt, sizeof errtxt);
    return -1;
}

/* ---------- unpacking ---------- */

static int read_full(int fd, unsigned char *b, size_t n)
{
    size_t got = 0;
    while (got < n) {
        ssize_t k = read(fd, b + got, n - got);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        got += (size_t)k;
    }
    return (int)got;
}

static int mkdirs(char *path)
{
    for (char *p = path + 1; *p; p++)
        if (*p == '/') {
            *p = 0;
            int r = mkdir(path, 0755);
            *p = '/';
            if (r < 0 && errno != EEXIST) return -1;
        }
    return 0;
}

/* Unpack a .t48app into dest (an empty folder of ours). Only plain files and
 * folders, every one inside a single top folder with a proper app id for a
 * name; that id is returned. Anything else and the package is refused. */
static int unpack(const char *pkg, const char *dest, char *id, size_t idn)
{
    int pfd[2], ok = -1, files = 0;
    long total = 0;
    unsigned char h[512];

    id[0] = 0;
    if (pipe(pfd) < 0) { fail("out of descriptors"); return -1; }
    pid_t pid = fork();
    if (pid < 0) { fail("cannot start gzip (%s)", strerror(errno)); close(pfd[0]); close(pfd[1]); return -1; }
    if (pid == 0) {
        int null = open("/dev/null", O_RDWR);
        dup2(pfd[1], 1);
        if (null >= 0) { dup2(null, 0); dup2(null, 2); }
        close(pfd[0]);
        execlp("gzip", "gzip", "-dc", pkg, (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);

    for (;;) {
        char name[300], path[700];
        if (read_full(pfd[0], h, 512) != 512) { fail("not a .t48app, or truncated"); break; }
        int empty = 1;
        for (int i = 0; i < 512 && empty; i++) empty = !h[i];
        if (empty) { ok = id[0] ? 0 : -1; if (ok) fail("empty package"); break; }
        if (memcmp(h + 257, "ustar", 5)) { fail("not a tar file"); break; }
        /* the number fields need not end in a NUL */
        char num[13];
        snprintf(num, sizeof num, "%.12s", h + 124);
        long size = strtol(num, NULL, 8);
        snprintf(num, sizeof num, "%.8s", h + 100);
        long mode = strtol(num, NULL, 8);
        if (h[124] & 0x80) size = -1;   /* the binary form, for files far bigger than any app */
        int type = h[156];
        if (h[345]) snprintf(name, sizeof name, "%.155s/%.100s", h + 345, h);
        else snprintf(name, sizeof name, "%.100s", h);
        size_t nl = strlen(name);
        while (nl && name[nl - 1] == '/') name[--nl] = 0;

        if (type == 'x' || type == 'g') {   /* extra headers some tar programs add: skip */
            for (long left = (size + 511) / 512; left > 0; left--)
                if (read_full(pfd[0], h, 512) != 512) break;
            continue;
        }
        if ((type != '0' && type != 0 && type != '5') || size < 0) {
            fail("not a plain file or folder: %s", name);
            break;
        }
        /* every name: id/..., no empty, "." or ".." parts, nothing odd */
        int bad = !nl || name[0] == '/' || nl > 200;
        for (const char *p = name; *p && !bad;) {
            size_t k = strcspn(p, "/");
            if (k == 0 || (k == 1 && p[0] == '.') || (k == 2 && p[0] == '.' && p[1] == '.')) bad = 1;
            for (size_t i = 0; i < k; i++)
                if ((unsigned char)p[i] < 32 || p[i] == 127 || p[i] == '\\') bad = 1;
            p += k;
            if (*p == '/') p++;
        }
        char top[80];
        snprintf(top, sizeof top, "%.*s", (int)strcspn(name, "/"), name);
        if (!bad && !id[0] && manifest_id_ok(top) && top[0] != '.') snprintf(id, idn, "%s", top);
        if (bad || strcmp(top, id)) { fail("not a single app folder: %s", name); break; }
        if (++files > MAX_FILES || (total += size) > MAX_UNPACKED) { fail("too large unpacked"); break; }

        snprintf(path, sizeof path, "%s/%s", dest, name);
        if (type == '5') {
            if (mkdirs(path) < 0 || (mkdir(path, 0755) < 0 && errno != EEXIST)) { fail("cannot make %s (%s)", name, strerror(errno)); break; }
            continue;
        }
        if (mkdirs(path) < 0) { fail("cannot make the folder for %s (%s)", name, strerror(errno)); break; }
        int out = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, (mode & 0111) ? 0755 : 0644);
        if (out < 0) { fail("cannot write %s (%s)", name, strerror(errno)); break; }
        long left = size;
        int wrote = 1;
        while (left > 0 && wrote) {
            int want = left > 512 ? 512 : (int)left;
            if (read_full(pfd[0], h, 512) != 512) { fail("package truncated"); wrote = 0; break; }
            if (write(out, h, (size_t)want) != want) { fail("cannot write %s (%s)", name, strerror(errno)); wrote = 0; }
            left -= want;
        }
        fchmod(out, (mode & 0111) ? 0755 : 0644);   /* never set-user-id, whatever the package says */
        close(out);
        if (!wrote) break;
    }
    if (ok < 0) kill(pid, SIGKILL);
    else {
        /* read gzip's output to the end (the archive's padding after the end
         * marker), or it dies of SIGPIPE and the package looks damaged */
        long rest = 0;
        ssize_t r;
        while (rest < MAX_PACKAGE && ((r = read(pfd[0], h, sizeof h)) > 0 || (r < 0 && errno == EINTR)))
            if (r > 0) rest += r;
    }
    close(pfd[0]);
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (ok == 0 && !(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        fail(WIFEXITED(status) && WEXITSTATUS(status) == 127 ? "gzip is not installed" : "package damaged");
        ok = -1;
    }
    return ok;
}

/* ---------- the feeds ---------- */

struct feed_app {
    char id[64], name[64], version[24], url[400], sha[72], perms[96], description[160];
    char category[16];   /* "" when the feed gives none: General (issue 30) */
    char module_of[64];  /* level 9: the app it is a module of, "" for an app */
    long size;
    int api;
    int src;             /* which feed: a place in feeds[] */
};
static struct feed_app feed[MAX_FEED_APPS];   /* every feed's apps, the feeds in order */
static int nfeed;
static struct t48_feed feeds[T48_FEEDS];
static int nfeeds, feeds_read;
static int feed_ok[T48_FEEDS];
static char feed_err[T48_FEEDS][200];
static char feed_name[T48_FEEDS][64];

const char *pkg_default_feed(void) { return feeds_official(); }

static void work_dir(char *out, size_t n)
{
    snprintf(out, n, "%s/.tmp-%d", apps_dir, (int)getpid());
}

/* What the feeds offer, kept for the home screen and the web setup page to count
 * updates from without asking the feeds (manifest_updates, issue 80). Written each
 * time the feeds are read, so it is as fresh as the last look: the Apps screen, an
 * install, or the daily check. A feed that could not be read keeps what it offered
 * the last time. */
static void offers_save(void)
{
    char path[400], tmp[410];
    snprintf(path, sizeof path, "%s/" T48_OFFERS, opt.state);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    shell_mkdirs(opt.state);
    char *old = NULL;
    FILE *f = fopen(path, "r");
    if (f) {
        old = calloc(1, 256 * 1024 + 1);
        if (old && fread(old, 1, 256 * 1024, f) == 0) old[0] = 0;
        fclose(f);
    }
    f = fopen(tmp, "w");
    if (!f) { free(old); return; }
    fprintf(f, "checked=%ld\n", (long)time(NULL));
    for (int k = 0; k < nfeeds; k++) {
        fprintf(f, "feed=%s\n", feeds[k].url);
        if (feed_ok[k]) {
            for (int i = 0; i < nfeed; i++)
                if (feed[i].src == k) fprintf(f, "app %s %s %d\n", feed[i].id, feed[i].version[0] ? feed[i].version : "-", feed[i].api);
            continue;
        }
        int in = 0;
        for (const char *p = old; p && *p; p += strcspn(p, "\n"), p += *p == '\n') {
            int len = (int)strcspn(p, "\n");
            if (!strncmp(p, "feed=", 5)) in = len - 5 == (int)strlen(feeds[k].url) && !strncmp(p + 5, feeds[k].url, (size_t)len - 5);
            else if (in && !strncmp(p, "app ", 4)) fprintf(f, "%.*s\n", len, p);
        }
    }
    free(old);
    if (fclose(f) == 0) rename(tmp, path);
    else unlink(tmp);
}

/* Write down the feed an app was installed from, or with url NULL forget it (removed,
 * or installed from a file). Updates follow it (issue 81). */
static void source_set(const char *id, const char *url)
{
    char path[400], tmp[410], line[600];
    size_t il = strlen(id);
    snprintf(path, sizeof path, "%s/" T48_SOURCES, opt.state);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    shell_mkdirs(opt.state);
    FILE *out = fopen(tmp, "w"), *in = fopen(path, "r");
    if (!out) { if (in) fclose(in); return; }
    while (in && fgets(line, sizeof line, in))
        if (!(!strncmp(line, id, il) && line[il] == ' ') && strchr(line, '\n')) fputs(line, out);
    if (in) fclose(in);
    if (url) fprintf(out, "%s %s\n", id, url);
    if (fclose(out) == 0) rename(tmp, path);
    else unlink(tmp);
}

/* read one feed's index, fetched to path, into feed[]: 0, or -1 with the reason in feed_err */
static int read_index(int k, const char *path)
{
    const char *base = feeds[k].url;
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > MAX_INDEX) { snprintf(feed_err[k], sizeof feed_err[0], "feed too large"); return -1; }
    FILE *f = fopen(path, "rb");
    char *txt = malloc(MAX_INDEX + 1);
    size_t n = f && txt ? fread(txt, 1, MAX_INDEX, f) : 0;
    if (f) fclose(f);
    if (!n) { free(txt); snprintf(feed_err[k], sizeof feed_err[0], "feed is empty"); return -1; }
    txt[n] = 0;
    const char *e = txt + n, *list = t48_json_get(txt, e, "apps");
    double v;
    if (!t48_json_num(t48_json_get(txt, e, "feed"), e, &v) || !list) { free(txt); snprintf(feed_err[k], sizeof feed_err[0], "not an app feed"); return -1; }
    if ((int)v != 1) { free(txt); snprintf(feed_err[k], sizeof feed_err[0], "feed format %d is newer than this firmware", (int)v); return -1; }

    int mine = 0;
    for (const char *a = t48_json_first(list, e); a && nfeed < MAX_FEED_APPS && mine < MAX_ONE_FEED; a = t48_json_next(a, e)) {
        struct feed_app *fa = &feed[nfeed];
        char rel[300];
        double num;
        memset(fa, 0, sizeof *fa);
        fa->src = k;
        if (!t48_json_str(t48_json_get(a, e, "id"), e, fa->id, sizeof fa->id) || !manifest_id_ok(fa->id)) continue;
        if (!t48_json_str(t48_json_get(a, e, "url"), e, rel, sizeof rel) || !rel[0]) continue;
        int again = 0;   /* listed twice in one feed: the first counts */
        for (int i = 0; i < nfeed; i++) again |= feed[i].src == k && !strcmp(feed[i].id, fa->id);
        if (again) continue;
        if (!t48_json_str(t48_json_get(a, e, "name"), e, fa->name, sizeof fa->name) || !fa->name[0])
            memcpy(fa->name, fa->id, sizeof fa->name);
        t48_json_str(t48_json_get(a, e, "version"), e, fa->version, sizeof fa->version);
        t48_json_str(t48_json_get(a, e, "sha256"), e, fa->sha, sizeof fa->sha);
        t48_json_str(t48_json_get(a, e, "description"), e, fa->description, sizeof fa->description);
        t48_json_str(t48_json_get(a, e, "category"), e, fa->category, sizeof fa->category);
        if (t48_json_str(t48_json_get(a, e, "module_of"), e, fa->module_of, sizeof fa->module_of) && !manifest_id_ok(fa->module_of))
            continue;   /* a module of something that cannot be an app: nothing to offer */
        if (t48_json_num(t48_json_get(a, e, "size"), e, &num)) fa->size = (long)num;
        if (t48_json_num(t48_json_get(a, e, "api"), e, &num)) fa->api = (int)num;
        for (const char *p = t48_json_first(t48_json_get(a, e, "permissions"), e); p; p = t48_json_next(p, e)) {
            char one[32];
            size_t at = strlen(fa->perms);
            if (t48_json_str(p, e, one, sizeof one) && at + strlen(one) + 2 < sizeof fa->perms) {
                if (at) strcat(fa->perms, " ");
                strcat(fa->perms, one);
            }
        }
        /* nothing in these may break the one-line-per-app list */
        for (char *p = fa->name; *p; p++) if ((unsigned char)*p < 32) *p = ' ';
        for (char *p = fa->description; *p; p++) if ((unsigned char)*p < 32) *p = ' ';
        for (char *p = fa->version; *p; p++) if ((unsigned char)*p <= 32) *p = '_';
        for (char *p = fa->perms; *p; p++) if ((unsigned char)*p < 32) *p = ' ';
        for (char *p = fa->category; *p; p++) if ((unsigned char)*p <= 32) *p = '_';
        /* the package's address: as given, or beside the index */
        if (strstr(rel, "://")) snprintf(fa->url, sizeof fa->url, "%s", rel);
        else {
            const char *slash = strrchr(base, '/');
            snprintf(fa->url, sizeof fa->url, "%.*s%s", (int)(slash - base + 1), base, rel);
        }
        nfeed++;
        mine++;
    }
    free(txt);
    return 0;
}

static int index_seconds(void)
{
    const char *e = getenv("T48_FEED_TIMEOUT");
    int s = e ? atoi(e) : 0;
    return s > 0 && s <= INDEX_SECONDS ? s : INDEX_SECONDS;
}

/* Fetch every feed's index, FETCH_AT_ONCE at a time, and read them: 0 if at least one
 * could be read, else -1 with the first feed's reason. Each has INDEX_SECONDS, and all of
 * them twice that: one not done by then is stopped, so a slow feed costs that much and
 * no more. */
static int load_feeds(void)
{
    char dir[340], path[T48_FEEDS][360];
    pid_t pid[T48_FEEDS];
    int secs = index_seconds();

    if (feeds_read) goto counted;
    feeds_read = 1;
    nfeed = 0;
    feeds_names(feeds, nfeeds, feed_name);
    work_dir(dir, sizeof dir);
    if (mkdir(dir, 0700) < 0 && errno != EEXIST) { fail("cannot write to %s (%s)", apps_dir, strerror(errno)); return -1; }
    progress("index", -1);
    long long start[T48_FEEDS], now = t48_now_ms();
    /* all of it: twice one feed's limit, however many feeds; one not started by then is given up */
    long long until = now + secs * 2000LL + 2000;
    int next = 0, running = 0, done = 0;
    for (int k = 0; k < nfeeds; k++) {
        feed_ok[k] = 0;
        feed_err[k][0] = 0;
        pid[k] = 0;
        snprintf(path[k], sizeof path[0], "%s/index-%d.json", dir, k);
    }
    while (done < nfeeds) {
        /* a few at a time: each curl is a few MB of memory on a phone with little */
        while (next < nfeeds && running < FETCH_AT_ONCE && t48_now_ms() < until) {
            int k = next++;
            const char *u = feeds[k].url;
            if (strncmp(u, "https://", 8) && strncmp(u, "file://", 7)) {
                snprintf(feed_err[k], sizeof feed_err[0], "feed URL must start with https://");
                done++;
                continue;
            }
            pid[k] = curl_start(u, path[k], MAX_INDEX, strncmp(u, "https://", 8) ? "=file" : "=https", secs);
            if (pid[k] < 0) {
                pid[k] = 0;
                snprintf(feed_err[k], sizeof feed_err[0], "cannot start a download (%s)", strerror(errno));
                done++;
                continue;
            }
            start[k] = t48_now_ms();
            running++;
        }
        now = t48_now_ms();
        for (int k = 0; k < nfeeds; k++) {
            int status;
            if (pid[k] <= 0) continue;
            if (waitpid(pid[k], &status, WNOHANG) == pid[k]) {
                int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
                if (code == 0) feed_ok[k] = 1;
                else curl_why(code, feed_err[k], sizeof feed_err[0]);
            } else if (now > start[k] + secs * 1000LL + 2000 || now > until) {
                /* curl keeps to its own limit; this is for a curl that cannot, stuck opening a file */
                kill(pid[k], SIGKILL);
                while (waitpid(pid[k], NULL, 0) < 0 && errno == EINTR) {}
                snprintf(feed_err[k], sizeof feed_err[0], "download timed out");
            } else continue;
            pid[k] = 0;
            running--;
            done++;
        }
        if (now > until && !running)
            for (; next < nfeeds; next++, done++) snprintf(feed_err[next], sizeof feed_err[0], "download timed out");
        if (done < nfeeds) usleep(50000);
    }
    /* read in the feeds' order, so the official feed's apps come first */
    for (int k = 0; k < nfeeds; k++) {
        if (feed_ok[k] && read_index(k, path[k]) < 0) feed_ok[k] = 0;
        unlink(path[k]);
    }
    offers_save();
counted:
    for (int k = 0; k < nfeeds; k++)
        if (feed_ok[k]) return 0;
    if (nfeeds) fail("%s", feed_err[0]);
    else fail("no feed");
    return -1;
}

static int feeds_failed(void)
{
    int n = 0;
    for (int k = 0; k < nfeeds; k++) n += !feed_ok[k];
    return n;
}

/* the first feed's offer of an app */
static const struct feed_app *feed_find(const char *id)
{
    for (int i = 0; i < nfeed; i++)
        if (!strcmp(feed[i].id, id)) return &feed[i];
    return NULL;
}

/* an installed app or module (level 9) */
static const struct manifest *installed_find(const char *id)
{
    return manifest_find(id);
}

/* an installed app, not a module: what a module needs before it is installed */
static const struct manifest *app_find(const char *id)
{
    for (int i = 0; i < napps; i++)
        if (!strcmp(apps[i].id, id)) return &apps[i];
    return NULL;
}

/* "Radio" for "radio": the name of the app a module belongs to, from what is installed or the feed */
static const char *parent_name(const char *id)
{
    const struct manifest *m = app_find(id);
    const struct feed_app *fa = m ? NULL : feed_find(id);
    return m ? m->name : fa ? fa->name : id;
}

/* is this installed app in the folder we install to, rather than part of the system image? */
static int ours(const struct manifest *m) { return !manifest_builtin(m); }

/* The offer an app installs or updates from. An installed app only from the feeds it
 * follows (app_follows: the one it came from; the official feed for a built-in app or
 * one with no record), the first of them that has it; an app not installed from the
 * first feed that has it. *why on NULL: 0 not offered, 1 its feed was not read, 2 its
 * feed was removed. */
static const struct feed_app *offer_for(const char *id, int *why)
{
    const struct manifest *m = installed_find(id);
    *why = 0;
    if (!m && from_feed) {   /* --from: that feed's offer, or none */
        for (int i = 0; i < nfeed; i++)
            if (!strcmp(feed[i].id, id) && !strcmp(feed_name[feed[i].src], from_feed)) return &feed[i];
        return NULL;
    }
    if (!m) return feed_find(id);
    int follows[T48_FEEDS], nf = app_follows(opt.state, m, feeds, nfeeds, follows);
    for (int k = 0; k < nf; k++) {
        for (int i = 0; i < nfeed; i++)
            if (feed[i].src == follows[k] && !strcmp(feed[i].id, id)) return &feed[i];
        if (!feed_ok[follows[k]]) *why = 1;
    }
    char rec[256];
    if (!nf && app_source(opt.state, id, rec, sizeof rec) && strcmp(rec, "official") && strcmp(rec, "file")) *why = 2;
    return NULL;
}

/* the feed an installed app came from, as a place in feeds[]: -1 for none, or for one
 * no longer listed (*gone then holds its URL) */
static int source_of(const struct manifest *m, const struct feed_app *fa, char *gone, size_t gn)
{
    char rec[256];
    gone[0] = 0;
    if (fa) return fa->src;
    if (!m || manifest_builtin(m) || !app_source(opt.state, m->id, rec, sizeof rec) || !strcmp(rec, "file")) return -1;
    int follows[T48_FEEDS], nf = app_follows(opt.state, m, feeds, nfeeds, follows);
    if (nf) return follows[0];
    snprintf(gone, gn, "%s", rec);
    return -1;
}

/* the other feeds that have the app, by name, with commas between: "-" for none */
static const char *also_in(const char *id, int src)
{
    static char b[600];
    int seen[T48_FEEDS] = {0};
    b[0] = 0;
    for (int i = 0; i < nfeed; i++) {
        int k = feed[i].src;
        if (strcmp(feed[i].id, id) || k == src || seen[k]++) continue;
        size_t at = strlen(b);
        snprintf(b + at, sizeof b - at, "%s%s", at ? "," : "", feed_name[k]);
    }
    return b[0] ? b : "-";
}

/* ---------- the commands ---------- */

static void clean_leftovers(void)
{
    DIR *d = opendir(apps_dir);
    struct dirent *de;
    if (!d) return;
    while ((de = readdir(d))) {
        char p[600];
        if (strncmp(de->d_name, ".tmp-", 5) && strncmp(de->d_name, ".old-", 5)) continue;
        snprintf(p, sizeof p, "%s/%s", apps_dir, de->d_name);
        if (de->d_name[1] == 'o') {
            /* .old-ID-PID: an update was cut off after the old version was moved
             * aside. If the new one never arrived, put the old one back. */
            char id[64], back[600];
            const char *dash = strrchr(de->d_name, '-');
            snprintf(id, sizeof id, "%.*s", (int)(dash - (de->d_name + 5)), de->d_name + 5);
            snprintf(back, sizeof back, "%s/%s", apps_dir, id);
            if (manifest_id_ok(id) && access(back, F_OK) < 0 && rename(p, back) == 0) continue;
        }
        rm_rf(p);
    }
    closedir(d);
}

/* Unpack pkg, check it and move it into place. want_id: what the feed said it is, or NULL. */
static int install_file(const char *pkg, const char *want_id, char *id, size_t idn, char *version, size_t vn)
{
    char tmp[340], stage[400], from[500], final[400], old[440], err[200];
    struct manifest m;

    work_dir(tmp, sizeof tmp);
    snprintf(stage, sizeof stage, "%s/stage", tmp);
    rm_rf(stage);
    if ((mkdir(tmp, 0700) < 0 && errno != EEXIST) || mkdir(stage, 0700) < 0) {
        fail("cannot write to %s (%s)", apps_dir, strerror(errno));
        return -1;
    }
    progress("unpack", -1);
    if (unpack(pkg, stage, id, idn) < 0) return -1;
    if (want_id && strcmp(want_id, id)) { fail("package is %s, not %s", id, want_id); return -1; }
    snprintf(from, sizeof from, "%s/%s", stage, id);
    if (manifest_read(from, &m, err, sizeof err) < 0) { manifest_free(&m); fail("%s", err); return -1; }
    int same = !strcmp(m.id, id);
    char prog[500], parent[64];
    snprintf(prog, sizeof prog, "%s/%s", from, m.exec);
    snprintf(version, vn, "%s", m.version[0] ? m.version : "-");
    snprintf(parent, sizeof parent, "%s", m.module_of);
    manifest_free(&m);
    if (!same) { fail("folder name and manifest id differ"); return -1; }
    /* a module (level 9) goes in only beside its app, which runs it; and an app may not take the id of a module */
    if (parent[0] && !app_find(parent)) { fail("%s is a module of %s: install %s first", id, parent_name(parent), parent_name(parent)); return -1; }
    const struct manifest *was = installed_find(id);
    if (was && strcmp(was->module_of, parent)) { fail("%s is installed as %s", id, was->module_of[0] ? "a module" : "an app"); return -1; }
    if (access(prog, X_OK) < 0) { fail("no program in the package"); return -1; }

    chmod(stage, 0755);
    snprintf(final, sizeof final, "%s/%s", apps_dir, id);
    snprintf(old, sizeof old, "%s/.old-%s-%d", apps_dir, id, (int)getpid());
    int had = rename(final, old) == 0;
    if (rename(from, final) < 0) {
        fail("cannot put the app in place (%s)", strerror(errno));
        if (had) rename(old, final);
        return -1;
    }
    if (had) rm_rf(old);
    sync();
    return 0;
}

static int cmd_install(const char *what, int only_if_newer)
{
    char tmp[340], pkg[360], id[64], version[24], hex[65];
    long size;
    int r, gone;

    if (strchr(what, '/') || (strlen(what) > 7 && !strcmp(what + strlen(what) - 7, ".t48app"))) {
        /* a file copied to the phone by hand: nothing to check it against */
        r = install_file(what, NULL, id, sizeof id, version, sizeof version);
        if (r == 0) source_set(id, "file");   /* updates from the official feed only, if it has it */
    } else {
        if (load_feeds() < 0) return -1;
        const struct feed_app *fa = offer_for(what, &gone);
        const struct manifest *have = installed_find(what);
        if (from_feed) {   /* a choice for an app not installed; one installed follows its own feed */
            int known = 0;
            for (int k = 0; k < nfeeds; k++) known |= !strcmp(feed_name[k], from_feed);
            if (!known) { fail("no feed called %s", from_feed); return -1; }
            if (have) { fail("%s is installed: remove it first", what); return -1; }
            if (!fa) { fail("%s is not in %s", what, from_feed); return -1; }
        }
        if (!fa) {
            int follows[T48_FEEDS], nf = have ? app_follows(opt.state, have, feeds, nfeeds, follows) : 0;
            if (gone == 2) fail("%s: its feed was removed", what);
            else if (gone == 1) fail("%s: %s", feed_name[follows[0]], feed_err[follows[0]]);
            else if (have && nf) fail("%s is not in its feed", what);
            else fail("%s is not in the feed", what);
            return -1;
        }
        if (only_if_newer && have && manifest_version_cmp(fa->version, have->version) <= 0) {
            if (machine) printf("done %s %s\n", fa->id, have->version);
            else printf("%s is up to date (%s)\n", fa->id, have->version);
            return 0;
        }
        if (fa->api > T48_API_LEVEL) {
            fail("%s needs app API %d, this phone has %d: update the firmware", fa->name, fa->api, T48_API_LEVEL);
            return -1;
        }
        if (fa->module_of[0] && !app_find(fa->module_of)) {
            fail("%s is a module of %s: install %s first", fa->name, parent_name(fa->module_of), parent_name(fa->module_of));
            return -1;
        }
        if (strlen(fa->sha) != 64) { fail("no SHA-256 for %s in the feed", fa->name); return -1; }
        if (fa->size <= 0 || fa->size > MAX_PACKAGE) { fail("bad size for %s in the feed", fa->name); return -1; }
        struct statvfs vfs;
        if (statvfs(apps_dir, &vfs) == 0 && vfs.f_blocks > 0 &&
            (unsigned long long)vfs.f_bavail * vfs.f_frsize < (unsigned long long)fa->size * 5 + 262144) {
            fail("not enough room for %s", fa->name);
            return -1;
        }
        work_dir(tmp, sizeof tmp);
        snprintf(pkg, sizeof pkg, "%s/package", tmp);
        progress("download", 0);
        /* a package from an https feed comes over https; file:// only from a feed on disk (the tests) */
        if (fetch(fa->url, pkg, fa->size, fa->size, "download", strncmp(feeds[fa->src].url, "https://", 8) ? "=https,file" : "=https") < 0)
            return -1;
        progress("verify", -1);
        if (sha_file(pkg, hex, &size) < 0) { fail("download missing"); return -1; }
        if (size != fa->size || strcasecmp(hex, fa->sha)) {
            unlink(pkg);
            fail("checksum mismatch");
            return -1;
        }
        r = install_file(pkg, fa->id, id, sizeof id, version, sizeof version);
        /* the official feed by name, so a phone whose official feed moves keeps its apps' updates */
        if (r == 0) source_set(id, strcmp(feeds[fa->src].url, feeds_official()) ? feeds[fa->src].url : "official");
    }
    if (r < 0) return -1;
    if (machine) printf("done %s %s\n", id, version);
    else printf("installed %s %s\n", id, version);
    return 0;
}

static int cmd_update_all(void)
{
    int failed = 0, n = 0, gone;
    if (load_feeds() < 0) return -1;
    /* the apps, then the modules (level 9) */
    for (int i = 0; i < napps + nmodules; i++) {
        const struct manifest *m = i < napps ? &apps[i] : &app_modules[i - napps];
        const struct feed_app *fa = offer_for(m->id, &gone);
        if (!fa || manifest_version_cmp(fa->version, m->version) <= 0) continue;
        char id[64];
        snprintf(id, sizeof id, "%s", m->id);
        n++;
        if (cmd_install(id, 1) < 0) { fprintf(stderr, "t48-app: %s: %s\n", id, errtxt); failed++; }
        manifests_scan(opt.apps);
        i = -1;   /* the list was read again: start over; what is now current is skipped */
        if (failed) break;
    }
    if (!n && !machine) printf("everything is up to date\n");
    if (failed) { fail("an update failed"); return -1; }
    return 0;
}

static int remove_one(const char *id);

/* An app goes with its modules (level 9), which are no use without it: they first, so
 * that a failure leaves the app, and the modules still there, as they were */
static int cmd_remove(const char *id)
{
    const struct manifest *m = installed_find(id);
    if (!manifest_id_ok(id) || !m) { fail("%s is not installed", id); return -1; }
    if (!ours(m)) { fail("%s is built in", m->name); return -1; }
    if (!m->module_of[0]) {
        const struct manifest *mods[MAX_MODULES];
        char ids[MAX_MODULES][64];
        int n = manifest_modules_of(id, mods, MAX_MODULES), k = 0;
        for (int i = 0; i < n; i++)
            if (ours(mods[i])) snprintf(ids[k++], sizeof ids[0], "%s", mods[i]->id);
        for (int i = 0; i < k; i++)
            if (remove_one(ids[i]) < 0) return -1;
    }
    return remove_one(id);
}

static int remove_one(const char *id)
{
    char p[600];
    snprintf(p, sizeof p, "%s/%s", apps_dir, id);
    rm_rf(p);
    if (access(p, F_OK) == 0) { fail("could not remove %s", id); return -1; }
    /* and what it kept, and its settings */
    snprintf(p, sizeof p, "%s/%s", opt.data, id);
    rm_rf(p);
    snprintf(p, sizeof p, "%s/apps/%s.conf", opt.config, id);
    unlink(p);
    source_set(id, NULL);
    sync();
    if (machine) printf("done %s -\n", id);
    else printf("removed %s\n", id);
    return 0;
}

/* An installed app's category: its manifest's, or the feed's for an app installed
 * before it had one, else General. Always one of the fixed set. */
static const char *category_of(const struct manifest *m, const struct feed_app *fa)
{
    const char *c = m && m->category[0] ? m->category : fa ? fa->category : "";
    return manifest_categories[manifest_category(c)];
}

/* one line per app, tabs between: nothing from a manifest or a feed may hold either */
static const char *flat(const char *s)
{
    static char b[4][200];
    static int at;
    char *o = b[at = (at + 1) % 4];
    snprintf(o, sizeof b[0], "%s", s);
    for (char *p = o; *p; p++)
        if ((unsigned char)*p < 32 || *p == 127) *p = ' ';
    return o;
}

static void list_line(const char *id, const char *name, const char *have, const char *offered, long pkg_bytes, long disk_bytes,
                      const char *state, const char *perms, const char *description, const char *category, const char *source,
                      const char *also, const char *module_of)
{
    name = flat(name);
    have = flat(have);
    perms = flat(perms);
    description = flat(description);
    if (machine) {
        /* new fields go on the end: readers take the ones they know and ignore the rest */
        printf("app\t%s\t%s\t%s\t%s\t%ld\t%ld\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n", id, name, have, offered, pkg_bytes, disk_bytes, state,
               perms[0] ? perms : "-", description[0] ? description : "-", category, source, also, module_of[0] ? module_of : "-");
    } else {
        char size[24] = "";
        long b = disk_bytes ? disk_bytes : pkg_bytes;
        if (b) snprintf(size, sizeof size, "%ld KB", (b + 1023) / 1024);
        char shown[100];
        if (module_of[0]) snprintf(shown, sizeof shown, "%s (module of %s)", name, module_of);
        else snprintf(shown, sizeof shown, "%s", name);
        printf("%-14s %-10s %-10s %8s  %-11s %-16s %-8s %s\n", id, have, offered, size, state, source, category, shown);
    }
}

static int cmd_list(void)
{
    int why;
    char gone[256], gone_name[64];
    load_feeds();   /* the installed apps are listed whatever the feeds say */
    /* the feeds that could not be read first, so a reader has them before the apps */
    for (int k = 0; k < nfeeds; k++) {
        if (feed_ok[k]) continue;
        if (machine) printf("feederror %s: %s\n", feed_name[k], feed_err[k]);
        else fprintf(stderr, "t48-app: %s: %s\n", feed_name[k], feed_err[k]);
    }
    if (!machine) printf("%-14s %-10s %-10s %8s  %-11s %-16s %-8s %s\n", "ID", "INSTALLED", "IN FEED", "SIZE", "", "SOURCE", "CATEGORY", "NAME");
    /* the installed apps, then their modules (level 9) */
    for (int i = 0; i < napps + nmodules; i++) {
        const struct manifest *m = i < napps ? &apps[i] : &app_modules[i - napps];
        const struct feed_app *fa = offer_for(m->id, &why);
        int src = source_of(m, fa, gone, sizeof gone);
        const char *state = !ours(m) ? "builtin" : "installed", *name = "-";
        if (src >= 0) name = feed_name[src];
        else if (gone[0]) { feeds_name(feeds, 0, gone, gone_name, sizeof gone_name); name = gone_name; }
        if (fa && manifest_version_cmp(fa->version, m->version) > 0) state = fa->api > T48_API_LEVEL ? "unsupported" : "update";
        list_line(m->id, m->name, m->version[0] ? m->version : "-", fa ? fa->version : "-", fa ? fa->size : 0, dir_size(m->dir),
                  state, m->perms, m->description[0] ? m->description : fa ? fa->description : "", category_of(m, fa), name,
                  ours(m) ? also_in(m->id, src) : "-", m->module_of);
    }
    /* an app in two feeds is listed once, from the first that has it */
    for (int i = 0; i < nfeed; i++) {
        const struct feed_app *fa = &feed[i];
        if (installed_find(fa->id) || feed_find(fa->id) != fa) continue;
        list_line(fa->id, fa->name, "-", fa->version[0] ? fa->version : "-", fa->size, 0,
                  fa->api > T48_API_LEVEL ? "unsupported" : "available", fa->perms, fa->description, category_of(NULL, fa),
                  feed_name[fa->src], also_in(fa->id, fa->src), fa->module_of);
    }
    fflush(stdout);
    return 0;
}

/* the daily check's question: how many installed apps their feeds have newer. Fails
 * only when no feed could be read; one that could not is counted and said */
static int cmd_check(void)
{
    if (load_feeds() < 0) return -1;
    int n = manifest_updates(opt.state, feeds, nfeeds), bad = feeds_failed();
    char unreached[40] = "";
    if (bad) snprintf(unreached, sizeof unreached, ", %d feed%s not reached", bad, bad == 1 ? "" : "s");
    if (machine) printf("updates %d\nunreached %d\n", n, bad);
    else if (n) printf("%d update%s%s\n", n, n == 1 ? "" : "s", unreached);
    else printf("Up to date%s\n", unreached);
    return 0;
}

static int usage(void)
{
    fprintf(stderr,
        "t48-app [options] list                 installed apps and what the feeds offer\n"
        "t48-app [options] install ID | FILE    from the first feed that has it, or a .t48app file copied to the phone\n"
        "t48-app [options] update [ID]          one app, or every app its feed has a newer version of\n"
        "t48-app [options] remove ID            the app, what it kept and its settings\n"
        "t48-app [options] check                how many installed apps their feeds have newer\n"
        "  --from NAME    install: from that feed (its name in list), not the first that has it\n"
        "  --feed URL     a feed's index.json, instead of the official feed and those added\n"
        "                 in %s/feed (url, url1 to url7); again for more, up to %d.\n"
        "                 The official feed: %s\n"
        "  --apps DIRS    installed apps; new ones go in the first folder (%s)\n"
        "  --config DIR   settings (%s)      --data DIR   apps' own folders (%s)\n"
        "  --state DIR    where what the feeds offer is kept (%s)\n"
        "  --machine      output for the shell's Apps screen\n",
        opt.config, T48_FEEDS, pkg_default_feed(), opt.apps, opt.config, opt.data, opt.state);
    return 2;
}

int pkg_main(int argc, char **argv)
{
    int i = 1, r;

    nfeeds = 0;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "--machine")) { machine = 1; continue; }
        if (!strcmp(argv[i], "--from") && i + 1 < argc) { from_feed = argv[++i]; continue; }
        if (!strcmp(argv[i], "--feed") && i + 1 < argc) {
            if (nfeeds < T48_FEEDS) snprintf(feeds[nfeeds++].url, sizeof feeds[0].url, "%s", argv[i + 1]);
            i++;
            continue;
        }
        const char **dst = !strcmp(argv[i], "--apps") ? &opt.apps :
                           !strcmp(argv[i], "--config") ? &opt.config : !strcmp(argv[i], "--data") ? &opt.data :
                           !strcmp(argv[i], "--state") ? &opt.state : NULL;
        if (!dst || i + 1 >= argc) return usage();
        *dst = argv[++i];
    }
    if (i >= argc) return usage();
    const char *cmd = argv[i], *arg = i + 1 < argc ? argv[i + 1] : NULL;

    snprintf(apps_dir, sizeof apps_dir, "%.*s", (int)strcspn(opt.apps, ":"), opt.apps);
    if (!nfeeds) nfeeds = feeds_list(feeds);
    signal(SIGPIPE, SIG_IGN);

    /* One at a time: a second copy waits for the first. The lock is a file
     * holding the owner's process number (the phone's kernel is built without
     * flock); one left by a process that has gone is taken over. */
    char lock[340], pidtxt[24];
    snprintf(lock, sizeof lock, "%s/", apps_dir);
    mkdirs(lock);
    snprintf(lock, sizeof lock, "%s/.lock", apps_dir);
    for (int tries = 0;; tries++) {
        int lfd = open(lock, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (lfd >= 0) {
            int n = snprintf(pidtxt, sizeof pidtxt, "%d\n", (int)getpid());
            if (write(lfd, pidtxt, (size_t)n) < 0) {}
            close(lfd);
            break;
        }
        if (errno != EEXIST) {
            fprintf(stderr, "t48-app: cannot use %s: %s\n", apps_dir, strerror(errno));
            if (machine) printf("error cannot write to %s\n", apps_dir);
            return 1;
        }
        FILE *f = fopen(lock, "r");
        int owner = 0;
        if (f) { if (fscanf(f, "%d", &owner) != 1) owner = 0; fclose(f); }
        if ((owner > 0 && kill(owner, 0) < 0 && errno == ESRCH) || (owner <= 0 && tries > 10)) unlink(lock);
        else usleep(200000);
    }
    clean_leftovers();
    manifests_scan(opt.apps);

    if (!strcmp(cmd, "list") && !arg) r = cmd_list();
    else if (!strcmp(cmd, "install") && arg) r = cmd_install(arg, 0);
    else if (!strcmp(cmd, "update") && arg) r = installed_find(arg) ? cmd_install(arg, 1) : (fail("%s is not installed", arg), -1);
    else if (!strcmp(cmd, "update")) r = cmd_update_all();
    else if (!strcmp(cmd, "remove") && arg) r = cmd_remove(arg);
    else if (!strcmp(cmd, "check") && !arg) r = cmd_check();
    else { unlink(lock); return usage(); }

    clean_leftovers();
    unlink(lock);
    if (r < 0) {
        if (machine) printf("error %s\n", errtxt);
        else fprintf(stderr, "t48-app: %s\n", errtxt);
        return 1;
    }
    return 0;
}
