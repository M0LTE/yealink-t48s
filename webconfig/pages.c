// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * t48-web: the pages (issue #37, docs/web.md). Each page is drawn from the
 * settings store the phone's own screens use (shell/config.c, linked in), and
 * each form writes to it the same way, so the two stay in step: the shell
 * notices a changed file within a second (shell/watch.c).
 *
 * Passwords only ever go one way. A password field is always empty; leaving it
 * empty keeps the one that is set. Nothing typed into any form is logged.
 */
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "web.h"
#include "dialplan.h"
#include "certs.h"
#include "names.h"
#include "zones.h"
#include "e2ekeys.h"
#include "webcert.h"

#ifndef T48_VERSION
#define T48_VERSION "development build"
#endif

#define MAX_ACCTS T48_ACCOUNTS
#define MAX_CONTACTS 200
#define MAX_KEYS 16

/* ---------- small things ---------- */

/* a value from the store, good for long enough to build one line of a page
 * from several of them (cfg_str keeps only four) */
static const char *val(const char *file, const char *key, const char *def)
{
    static char b[24][256];
    static int at;
    char *s = b[at = (at + 1) % 24];
    if (!cfg_get(file, key, s, sizeof b[0])) snprintf(s, sizeof b[0], "%s", def ? def : "");
    return s;
}

static const char *sip_file(int n)   /* 1 to 16 */
{
    static char f[16][8];
    static int at;
    char *o = f[at = (at + 1) % 16];
    if (n <= 1) return "sip";
    snprintf(o, sizeof f[0], "sip%d", n);
    return o;
}

/* one line of text from a form: control characters become spaces, none at the
 * ends. 0 if it does not fit. */
static int line(const struct req *r, const char *name, char *out, size_t n)
{
    const char *v = form(r, name);
    while (*v && (unsigned char)*v <= 32) v++;
    size_t len = strlen(v);
    while (len && (unsigned char)v[len - 1] <= 32) len--;
    if (len >= n) { out[0] = 0; return 0; }
    memcpy(out, v, len);
    out[len] = 0;
    for (char *p = out; *p; p++) if ((unsigned char)*p < 32 || *p == 127) *p = ' ';
    return 1;
}

#define UNSURE "Tick Confirm first."
static int sure(const struct req *r) { return !strcmp(form(r, "sure"), "yes"); }

/* the tick box of a form that destroys something; the button beside it names the action */
static void sure_box(void)
{
    H("<label class='check'><input type='checkbox' name='sure' value='yes' required> Confirm</label>");
}

static void field(const char *label, const char *name, const char *value, const char *attrs, const char *hint)
{
    H("<label class='field'><span>%s</span><input name='%s' value='%s' maxlength='200' %r>", label, name, value, attrs ? attrs : "");
    if (hint) H("<small>%s</small>", hint);
    H("</label>");
}

/* the store says no for one reason only that a person can cause */
static int set(const char *file, const char *key, const char *value)
{
    return cfg_set(file, key, value && value[0] ? value : NULL);
}

static void use_phone_time(void)
{
    setenv("TZ", settings_tz(), 1);
    tzset();
}

static int ipv4(const char *s)
{
    struct in_addr a;
    return inet_pton(AF_INET, s, &a) == 1;
}

/* ---------- contacts: the shell's file, name|number a line (shell/contacts.c) ---------- */

struct contact { char name[64], number[64]; };
static struct contact cl[MAX_CONTACTS];
static int cn;

static int by_name(const void *a, const void *b)
{
    const struct contact *x = a, *y = b;
    int c = strcasecmp(x->name, y->name);
    return c ? c : strcmp(x->number, y->number);
}

static void contacts_path(char *out, size_t n) { snprintf(out, n, "%s/contacts", opt.state); }

static void contacts_load(void)
{
    char path[300];
    contacts_path(path, sizeof path);
    char *t = load_file(path, 64 * 1024);
    cn = 0;
    for (char *p = t; p && *p && cn < MAX_CONTACTS;) {
        char *nl = strchr(p, '\n'), *bar;
        if (nl) *nl = 0;
        p[strcspn(p, "\r")] = 0;
        if (p[0] != '#' && (bar = strrchr(p, '|')) && bar != p && bar[1]) {
            *bar = 0;
            snprintf(cl[cn].name, sizeof cl[0].name, "%s", p);
            snprintf(cl[cn].number, sizeof cl[0].number, "%s", bar + 1);
            cn++;
        }
        p = nl ? nl + 1 : NULL;
    }
    free(t);
    qsort(cl, (size_t)cn, sizeof cl[0], by_name);
}

static int contacts_save(void)
{
    char path[300], *t = malloc((size_t)cn * 130 + 1);
    size_t o = 0;
    if (!t) return -1;
    t[0] = 0;
    qsort(cl, (size_t)cn, sizeof cl[0], by_name);
    for (int i = 0; i < cn; i++) o += (size_t)sprintf(t + o, "%s|%s\n", cl[i].name, cl[i].number);
    mkdir(opt.state, 0755);
    contacts_path(path, sizeof path);
    int r = save_file(path, t, 0644);
    free(t);
    return r;
}

/* as the phone's own screen stores one. 0: not a contact, or no room, or there already */
static int contact_put(struct contact *c, const char *name, const char *number)
{
    size_t o = 0;
    char num[64];
    while (*name == ' ') name++;
    for (const char *p = number; *p && o < sizeof num - 1; p++)
        if ((unsigned char)*p > 32) num[o++] = *p == '|' ? '-' : *p;   /* spaces in a number are only for reading */
    num[o] = 0;
    if (!name[0] || !num[0]) return 0;
    snprintf(c->name, sizeof c->name, "%s", name);
    for (char *p = c->name; *p; p++) if (*p == '|' || (unsigned char)*p < 32) *p = ' ';
    for (size_t l = strlen(c->name); l && c->name[l - 1] == ' ';) c->name[--l] = 0;
    snprintf(c->number, sizeof c->number, "%s", num);
    return c->name[0] != 0;
}

static int contact_add(const char *name, const char *number)
{
    struct contact c;
    if (cn >= MAX_CONTACTS || !contact_put(&c, name, number)) return 0;
    for (int i = 0; i < cn; i++)
        if (!strcmp(cl[i].name, c.name) && !strcmp(cl[i].number, c.number)) return 0;
    cl[cn++] = c;
    return 1;
}

static int contact_find(const char *name, const char *number)
{
    for (int i = 0; i < cn; i++)
        if (!strcmp(cl[i].name, name) && !strcmp(cl[i].number, number)) return i;
    return -1;
}

static const char *contact_name(const char *number)
{
    for (int i = 0; i < cn; i++)
        if (!strcmp(cl[i].number, number)) return cl[i].name;
    return NULL;
}

/* ---------- overview ---------- */

static int account_used(int n) { return val(sip_file(n), "user", "")[0] && val(sip_file(n), "domain", "")[0]; }

/* What the phone calls each account (shell/names.c): its Account name, or its domain made short.
 * names_load() reads them for a page; acct_name(n), 1 to 16, is one of them. */
static char names[MAX_ACCTS][ACCT_NAME_MAX];

static void names_load(void)
{
    static char user[MAX_ACCTS][64], host[MAX_ACCTS][64], label[MAX_ACCTS][40];
    const char *u[MAX_ACCTS], *h[MAX_ACCTS], *l[MAX_ACCTS];
    for (int i = 0; i < MAX_ACCTS; i++) {
        snprintf(user[i], sizeof user[i], "%s", account_used(i + 1) ? val(sip_file(i + 1), "user", "") : "");
        snprintf(host[i], sizeof host[i], "%s", val(sip_file(i + 1), "domain", ""));
        snprintf(label[i], sizeof label[i], "%s", val(sip_file(i + 1), "label", ""));
        u[i] = user[i]; h[i] = host[i]; l[i] = label[i];
    }
    acct_names(MAX_ACCTS, u, h, l, names);
}

static const char *acct_name(int n) { return n >= 1 && n <= MAX_ACCTS ? names[n - 1] : ""; }

static int account_on(int n)
{
    const char *v = val(sip_file(n), "enabled", "on");
    return account_used(n) && strcmp(v, "off") && strcmp(v, "no") && strcmp(v, "false") && strcmp(v, "0");
}

/* every call goes elsewhere: Always forwarding on an account that is on, to somewhere it can go,
 * read as shell/phone.c reads it (FWD on the phone's home screen) */
static int forwarding(int n)
{
    const char *f = sip_file(n), *to = val(f, "forward_always_to", "");
    return account_on(n) && !strcmp(val(f, "forward_always", "off"), "on") && to[0] && !strpbrk(to, " <>\",;") &&
           !forward_to_self(to, val(f, "user", ""), val(f, "domain", ""));
}

/* the phone's own switch: Right on the home screen, and a row in Settings */
static int dnd_on(void) { return !strcmp(val("phone", "dnd", "off"), "on"); }

static int history_count(void)
{
    char path[300];
    int n = 0;
    snprintf(path, sizeof path, "%s/history", opt.state);
    char *t = load_file(path, 64 * 1024);
    for (char *p = t; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : NULL)
        if (strncmp(p, "seen ", 5) && strchr(p, '|')) n++;
    free(t);
    return n;
}

static int keys_count(void);

static void scan_apps(void)
{
    /* the shell's own reader of manifests: it says how many it found each time */
    log_quiet = 1;
    manifests_scan(opt.apps);
    log_quiet = 0;
}

static int ssh_is_on(void);
struct update_info {
    char installed[8], slot[8], version[64], channel[204], latest[64], update[12], kernel[12], checked[24];
    char state[16], message[160], result[160], result_time[24];
};
static void update_read(struct update_info *u);
static const char *update_notice(const struct update_info *u);

/* installed apps the feed has newer, as t48-app last found: the home screen's count (issue #80) */
static int app_updates(void)
{
    struct t48_feed fl[T48_FEEDS];
    int n = feeds_list(fl);
    return manifest_updates(opt.state, fl, n);
}

void page_overview(struct req *r)
{
    char now[80];
    time_t t = time(NULL);
    struct tm tm;
    int used = 0;

    page_begin(r, "Overview", "/");
    names_load();
    H("<div class='grid'>");

    H("<a class='card tile' href='/accounts'><h2>Accounts</h2>");
    for (int n = 1; n <= MAX_ACCTS; n++) {
        if (!account_used(n)) continue;
        used++;
        H("<p>%s%r%r</p>", acct_name(n), account_on(n) ? "" : " <span class='pill'>Off</span>", forwarding(n) ? " <span class='pill warn'>Forwarding</span>" : "");
    }
    if (!used) H("<p class='dim'>None</p>");
    if (dnd_on()) H("<p><span class='pill warn'>Do not disturb</span></p>");
    H("</a>");

    H("<a class='card tile' href='/network'><h2>Network</h2><p>%s</p><p class='dim'>%s</p></a>",
      !strcmp(val("network", "mode", "dhcp"), "static") ? "Static" : "DHCP", web_url());

    use_phone_time();
    localtime_r(&t, &tm);
    strftime(now, sizeof now, "%H:%M, %A %e %B %Y", &tm);
    H("<a class='card tile' href='/time'><h2>Date and time</h2><p>%s</p><p class='dim'>%s</p></a>", now, val("system", "timezone", "UTC"));

    H("<a class='card tile' href='/sound'><h2>Sound and screen</h2><p>Ringer %s of 15</p><p>Brightness %s of 10</p></a>",
      val("audio", "ringer", "13"), val("screen", "brightness", "10"));

    contacts_load();
    H("<a class='card tile' href='/contacts'><h2>Contacts</h2><p>%d</p></a>", cn);
    H("<a class='card tile' href='/history'><h2>Calls</h2><p>%d</p></a>", history_count());

    scan_apps();
    int ups = app_updates();
    H("<a class='card tile' href='/apps'><h2>Apps</h2><p>%d installed</p>", napps);
    if (ups) H("<p><span class='pill warn'>%d update%r</span></p>", ups, ups == 1 ? "" : "s");
    H("</a>");

    int ssh = ssh_is_on();
    const struct webcert *wc = web_cert();
    H("<a class='card tile' href='/access'><h2>Access</h2><p><span class='pill %r'>SSH %r</span> %d key%r</p><p>%d browser%r paired</p>"
      "<p><span class='pill %r'>HTTPS %r</span></p></a>",
      ssh ? "good" : "", ssh ? "on" : "off", keys_count(), keys_count() == 1 ? "" : "s", sessions_count(), sessions_count() == 1 ? "" : "s",
      !wc->have ? "" : strcmp(web_https_state(), "on") ? "bad" : wc->mldsa ? "good" : "warn",
      !wc->have ? "off" : strcmp(web_https_state(), "on") ? "not served" : "on");

    H("<a class='card tile' href='/backup'><h2>Backup</h2><p>Download or restore</p></a>");
    /* what the daily check found, worded as on the phone's home screen */
    struct update_info u;
    update_read(&u);
    const char *note = update_notice(&u);
    if (note) H("<a class='card tile' href='/update'><h2>Update</h2><p><span class='pill warn'>%s</span></p></a>", note);
    else H("<a class='card tile' href='/update'><h2>Update</h2><p>Check or install</p></a>");
    H("</div>");
    page_end(r);
}

/* ---------- phone accounts ---------- */

/* keepalive=off, as t48-sip reads it: off, no, false or 0 */
static int keepalive_on(const char *f)
{
    const char *v = val(f, "keepalive", "on");
    return strcmp(v, "off") && strcmp(v, "no") && strcmp(v, "false") && strcmp(v, "0");
}

/* An account's Advanced part (issue #77): registration expiry, DTMF, the codecs in the order offered,
 * NAT keepalive, session timer and 100rel (docs/sip.md#interoperability). Open when any is not the default. */
static const char *const session_timers[][2] = {{"off", "Off"}, {"300", "5 min"}, {"600", "10 min"}, {"1800", "30 min"}, {"3600", "1 h"}};
#define NTIMERS ((int)(sizeof session_timers / sizeof session_timers[0]))
/* required is listed only for a file that already says it */
static const char *const rel100s[][2] = {{"off", "Off"}, {"on", "On"}, {"required", "Required"}};
/* media encryption (issue #78, docs/sip.md#srtp) */
static const char *const srtps[][2] = {{"off", "Off"}, {"optional", "Optional"}, {"compulsory", "Compulsory"}, {"dtls", "DTLS-SRTP"}};
#define NSRTP ((int)(sizeof srtps / sizeof srtps[0]))
/* Quantum-safe only, each level with the one before (docs/sip.md#quantum-safe, docs/e2e.md) */
static const char *const qsafes[][2] = {{"off", "Off"}, {"on", "To server"}, {"e2e", "End to end"}, {"verified", "Verified"}};
#define NQSAFE ((int)(sizeof qsafes / sizeof qsafes[0]))

static void account_advanced(const char *f)
{
    static const char *const dtmf[][2] = {{"rfc2833", "RFC 2833"}, {"inband", "In-band"}, {"info", "SIP INFO"}};
    const char *d = val(f, "dtmf", "rfc2833");
    int order[T48_CODECS], on[T48_CODECS];
    char keys[40] = "", usual[40];
    sip_codecs(val(f, "codecs", ""), order, on);
    sip_codecs_str(order, on, usual, sizeof usual);
    const char *st = val(f, "session_timer", "off"), *rel = val(f, "100rel", "off"), *sr = val(f, "srtp", "off");
    const char *qs = val(f, "quantum_safe_only", "off");
    int pq = strcmp(qs, "off") != 0;
    int changed = val(f, "register_seconds", "")[0] || strcmp(d, "rfc2833") || strcmp(usual, "opus,g722,pcmu,pcma") ||
                  !keepalive_on(f) || strcmp(st, "off") || strcmp(rel, "off") || strcmp(sr, "off") || pq;
    int known = 0;
    H("<details class='sub'%r><summary>Advanced</summary><div class='fields'>", changed ? " open" : "");
    field("Registration expiry", "register_seconds", val(f, "register_seconds", ""),
          "inputmode='numeric' pattern='[0-9]*' placeholder='600'", "Seconds, 60 to 86400. 0: no registration");
    H("<label class='field'><span>DTMF</span><select name='dtmf'>");
    for (int i = 0; i < 3; i++) {
        known |= !strcmp(d, dtmf[i][0]);
        H("<option value='%s'%r>%s</option>", dtmf[i][0], !strcmp(d, dtmf[i][0]) ? " selected" : "", dtmf[i][1]);
    }
    if (!known) H("<option value='%s' selected>%s</option>", d, d);   /* written by hand: kept as it is */
    H("</select></label></div><div class='field'><span>Codecs</span><ol class='codecs'>");
    for (int i = 0; i < T48_CODECS; i++) {
        const char *k = sip_codec_keys[order[i]];
        size_t at = strlen(keys);
        snprintf(keys + at, sizeof keys - at, "%s%s", i ? "," : "", k);
        H("<li><label class='check'><input type='checkbox' name='codec_%s' value='on'%r> %s</label>"
          "<button type='submit' class='small quiet' name='move' value='%s:up' aria-label='Move %s up'%r>Up</button>"
          "<button type='submit' class='small quiet' name='move' value='%s:down' aria-label='Move %s down'%r>Down</button></li>",
          k, on[i] ? " checked" : "", sip_codec_names[order[i]], k, sip_codec_names[order[i]], i ? "" : " disabled",
          k, sip_codec_names[order[i]], i < T48_CODECS - 1 ? "" : " disabled");
    }
    H("</ol><input type='hidden' name='codec_order' value='%s'></div>", keys);
    H("<label class='check'><input type='checkbox' name='keepalive' value='on'%r> NAT keepalive</label>",
      keepalive_on(f) ? " checked" : "");
    known = 0;
    H("<div class='fields'><label class='field'><span>Session timer</span><select name='session_timer'>");
    for (int i = 0; i < NTIMERS; i++) {
        known |= !strcmp(st, session_timers[i][0]);
        H("<option value='%s'%r>%s</option>", session_timers[i][0], !strcmp(st, session_timers[i][0]) ? " selected" : "", session_timers[i][1]);
    }
    if (!known) H("<option value='%s' selected>%s s</option>", st, st);   /* set by hand in the file: kept */
    H("</select></label><label class='field'><span>100rel</span><select name='100rel'>");
    for (int i = 0; i < 3; i++)
        if (i < 2 || !strcmp(rel, "required"))
            H("<option value='%s'%r>%s</option>", rel100s[i][0], !strcmp(rel, rel100s[i][0]) ? " selected" : "", rel100s[i][1]);
    H("</select></label><label class='field'><span>SRTP</span><select name='srtp'>");
    known = 0;
    for (int i = 0; i < NSRTP; i++) {
        known |= !strcmp(sr, srtps[i][0]);
        H("<option value='%s'%r>%s</option>", srtps[i][0], !strcmp(sr, srtps[i][0]) ? " selected" : "", srtps[i][1]);
    }
    if (!known) H("<option value='%s' selected>%s</option>", sr, sr);   /* set by hand in the file: kept */
    H("</select></label><label class='field'><span>Quantum-safe only</span><select name='quantum_safe_only'>");
    known = 0;
    for (int i = 0; i < NQSAFE; i++) {
        known |= !strcmp(qs, qsafes[i][0]);
        H("<option value='%s'%r>%s</option>", qsafes[i][0], !strcmp(qs, qsafes[i][0]) ? " selected" : "", qsafes[i][1]);
    }
    if (!known) H("<option value='%s' selected>%s</option>", qs, qs);
    H("</select></label></div><small class='dim'>Quantum-safe only: no other calls. To server: TLS, SRTP and the server's certificate, post-quantum. "
      "End to end: to the far end too. Verified: and its code checked.</small></details>");
}

/* Quantum-safe only as saved: one of the levels, off not written, anything else left as it was */
static const char *qsave(const char *v, const char *was)
{
    for (int i = 1; i < NQSAFE; i++)
        if (!strcmp(v, qsafes[i][0])) return qsafes[i][0];
    return !strcmp(v, "off") || !v[0] ? NULL : !strcmp(was, "off") ? NULL : was;
}

/* The Advanced part of a saved form, checked; 0 and the reason if it will not do */
static int advanced_values(const struct req *r, char *regint, char *codecs, size_t n, const char **why)
{
    int order[T48_CODECS], on[T48_CODECS], k = 0, any = 0;
    char list[64], *save = NULL;
    snprintf(regint, 8, "%s", "");
    if (!line(r, "register_seconds", list, 8) || !sip_regint_ok(list)) { *why = "registration expiry must be 0 or 60 to 86400 s"; return 0; }
    snprintf(regint, 8, "%s", list);
    /* the order the page showed, then the move asked for, if any */
    snprintf(list, sizeof list, "%s", form(r, "codec_order"));
    for (char *p = strtok_r(list, ",", &save); p && k < T48_CODECS; p = strtok_r(NULL, ",", &save))
        for (int c = 0; c < T48_CODECS; c++)
            if (!strcmp(p, sip_codec_keys[c])) {
                int dup = 0;
                for (int j = 0; j < k; j++) dup |= order[j] == c;
                if (!dup) order[k++] = c;
            }
    for (int c = 0; c < T48_CODECS; c++) {
        int have = 0;
        for (int j = 0; j < k; j++) have |= order[j] == c;
        if (!have) order[k++] = c;
    }
    for (int i = 0; i < T48_CODECS; i++) {
        char name[16];
        snprintf(name, sizeof name, "codec_%s", sip_codec_keys[order[i]]);
        any |= on[i] = !strcmp(form(r, name), "on");
    }
    if (!any) { *why = "one codec must be on"; return 0; }
    const char *mv = form(r, "move");
    for (int i = 0; i < T48_CODECS; i++) {
        size_t kl = strlen(sip_codec_keys[order[i]]);
        if (strncmp(mv, sip_codec_keys[order[i]], kl) || mv[kl] != ':') continue;
        int j = i + (!strcmp(mv + kl + 1, "up") ? -1 : !strcmp(mv + kl + 1, "down") ? 1 : 0);
        if (j < 0 || j >= T48_CODECS || j == i) break;
        int o = order[i], f = on[i];
        order[i] = order[j]; on[i] = on[j];
        order[j] = o; on[j] = f;
        break;
    }
    sip_codecs_str(order, on, codecs, n);
    if (!strcmp(codecs, "opus,g722,pcmu,pcma")) codecs[0] = 0;   /* the usual: not written */
    return 1;
}

static const char *const ringtones[][2] = {{"standard", "Standard"}, {"long", "Long"}, {"chime", "Chime"}, {"pulse", "Pulse"}, {"custom", "Custom"}};
static const char *const fwd_kinds[][2] = {{"always", "Always"}, {"busy", "Busy"}, {"noanswer", "No answer"}};

static int custom_ringtone(int n)
{
    char path[400];
    struct stat st;
    ringtone_path(sip_file(n), path, sizeof path);
    return stat(path, &st) == 0;
}

/* issue #77: the ringtone, a custom sound, and call forwarding, inside an account's form */
static void account_calls(int n)
{
    const char *f = sip_file(n), *rt = val(f, "ringtone", "standard");
    char key[40];
    H("<label class='field'><span>Ringtone</span><select name='ringtone'>");
    for (int i = 0; i < 5; i++)
        if (i < 4 || custom_ringtone(n))
            H("<option value='%s'%r>%s</option>", ringtones[i][0], !strcmp(rt, ringtones[i][0]) ? " selected" : "", ringtones[i][1]);
    H("</select></label></div><h3>Call forwarding</h3><input type='hidden' name='fwd' value='1'><div class='fields'>");
    for (int k = 0; k < 3; k++) {
        char name[40];
        snprintf(key, sizeof key, "forward_%s", fwd_kinds[k][0]);
        snprintf(name, sizeof name, "%s_to", key);
        H("<label class='field'><span><input type='checkbox' name='%s' value='on'%r> %s</span>"
          "<input name='%s' value='%s' maxlength='60' inputmode='tel' autocapitalize='none' spellcheck='false' placeholder='Number'></label>",
          key, !strcmp(val(f, key, "off"), "on") ? " checked" : "", fwd_kinds[k][1], name, val(f, name, ""));
    }
    const char *after = val(f, "forward_noanswer_after", "20");
    H("<label class='field'><span>No answer after</span><select name='forward_noanswer_after'>");
    for (const char *const *t = (const char *const[]){"5", "10", "15", "20", "25", "30", "45", "60", NULL}; *t; t++)
        H("<option value='%s'%r>%s s</option>", *t, !strcmp(after, *t) ? " selected" : "", *t);
    H("</select></label>");
}

/* the custom sound's own form: a WAV to upload, or the one there to remove */
static void account_sound(struct req *r, int n)
{
    form_begin(r, "/accounts/ringtone", "enctype='multipart/form-data' class='sub'");
    H("<input type='hidden' name='n' value='%d'><label class='field'><span>Custom ringtone</span>"
      "<input type='file' name='sound' accept='.wav,audio/wav,audio/x-wav' required><small>WAV, up to 2 MB, 10 s at most</small></label>"
      "<button type='submit'>Upload</button></form>", n);
    if (custom_ringtone(n)) {
        form_begin(r, "/accounts/ringtone-remove", "class='inline'");
        H("<input type='hidden' name='n' value='%d'><button type='submit'>Remove custom ringtone</button></form>", n);
    }
}

static void account_certs(struct req *r);
static void account_keys(struct req *r);

static void page_accounts(struct req *r)
{
    int used = 0, def = atoi(val("phone", "default_account", "1"));
    page_begin(r, "Accounts", "/accounts");
    names_load();
    int dnd = dnd_on();
    H("<div class='card' id='dnd'><div class='apphead'><h2>Do not disturb</h2><span class='pill %r'>%r</span></div>", dnd ? "warn" : "", dnd ? "On" : "Off");
    form_begin(r, "/accounts/dnd", NULL);
    H("<input type='hidden' name='to' value='%r'><div class='actions'><button type='submit'>Turn %r</button></div></form></div>",
      dnd ? "off" : "on", dnd ? "off" : "on");
    for (int n = 1; n <= MAX_ACCTS; n++) used += account_on(n);
    if (used > 1) {
        H("<div class='card'>");
        form_begin(r, "/accounts/default", "class='row'");
        H("<label class='field'><span>Default account</span><select name='n'>");
        for (int n = 1; n <= MAX_ACCTS; n++)
            if (account_on(n))
                H("<option value='%d'%r>%d: %s</option>", n, n == def ? " selected" : "", n, acct_name(n));
        H("</select></label><button type='submit'>Save</button></form></div>");
    }
    /* the accounts that are set, and the first that is not, to add one (as the phone lists them) */
    int spare = 0;
    for (int n = 1; n <= MAX_ACCTS; n++) {
        const char *f = sip_file(n);
        int has = val(f, "user", "")[0] || val(f, "domain", "")[0];
        int pw = val(f, "password", "")[0] != 0;
        const char *tr = val(f, "transport", "udp");
        if (!has && spare++) continue;
        H("<details class='card' id='a%d'%r><summary><h2>Account %d</h2>", n, has || n == 1 ? " open" : "", n);
        if (account_used(n))
            H("<span class='sum'>%s</span><span class='pill %r'>%r</span>%r", acct_name(n), account_on(n) ? "good" : "",
              account_on(n) ? "On" : "Off", forwarding(n) ? "<span class='pill warn'>Forwarding</span>" : "");
        else H("<span class='sum dim'>Not set</span>");
        H("</summary>");
        form_begin(r, "/accounts/save", NULL);
        /* Enter in a box saves: the first submit button is the one a browser presses for it */
        H("<input type='hidden' name='n' value='%d'><input type='hidden' name='adv' value='1'>"
          "<button type='submit' class='enter' tabindex='-1' aria-hidden='true'>Save</button><div class='fields'>", n);
        field("User", "user", val(f, "user", ""), "autocomplete='off' autocapitalize='none' spellcheck='false'", NULL);
        field("Server host", "domain", val(f, "domain", ""), "autocomplete='off' autocapitalize='none' spellcheck='false' placeholder='host or host:port'", NULL);
        H("<label class='field'><span>Password</span><input type='password' name='password' value='' maxlength='200' autocomplete='new-password' placeholder='%r'></label>", pw ? "Set. Empty keeps it" : "Not set");
        field("Outbound proxy", "outbound_proxy", val(f, "outbound_proxy", ""), "autocapitalize='none' spellcheck='false' placeholder='Optional'", NULL);
        field("Auth user", "auth_user", val(f, "auth_user", ""), "autocomplete='off' autocapitalize='none' spellcheck='false' placeholder='Optional'", NULL);
        field("Display name", "display_name", val(f, "display_name", ""), "placeholder='Optional'", NULL);
        H("<label class='field'><span>Transport</span><select name='transport'>");
        for (const char *const *t = (const char *const[]){"udp", "tcp", "tls", NULL}; *t; t++)
            H("<option value='%s'%r>%r</option>", *t, !strcmp(tr, *t) ? " selected" : "", !strcmp(*t, "udp") ? "UDP" : !strcmp(*t, "tcp") ? "TCP" : "TLS");
        H("</select></label>");
        field("Account name", "label", val(f, "label", ""), "placeholder='Optional'", "Name on the phone's screens");
        field("Voicemail", "voicemail", val(f, "voicemail", ""), "inputmode='tel' placeholder='Optional'", "Number the Message key calls");
        account_calls(n);
        H("</div><label class='check'><input type='checkbox' name='enabled' value='on'%r> Enabled</label>",
          strcmp(val(f, "enabled", "on"), "off") ? " checked" : "");
        account_advanced(f);
        H("<div class='actions'><button class='primary' type='submit'>Save</button></div></form>");
        account_sound(r, n);
        if (has) {
            form_begin(r, "/accounts/remove", "class='danger'");
            H("<input type='hidden' name='n' value='%d'>", n);
            sure_box();
            H("<button type='submit' class='bad'>Remove account %d</button></form>", n);
        }
        H("</details>");
    }
    /* what is set for all the accounts and seldom changed */
    const char *dp = val("phone", "dialplan", "");
    int block = !strcmp(val("phone", "block_direct", "off"), "on");
    char certs[300];
    struct cert cl[CERT_MAX];
    certs_dir(certs, sizeof certs);
    H("<details class='card' id='advanced'%r><summary><h2>Advanced</h2></summary>", dp[0] || block || cert_list(certs, cl, CERT_MAX) ? " open" : "");
    form_begin(r, "/accounts/advanced", NULL);
    H("<label class='field'><span>Dial plan</span><input name='dialplan' value='%s' maxlength='%d' "
      "autocomplete='off' autocapitalize='none' spellcheck='false' placeholder='%s'><small>Empty for the default: <code>%s</code>. 999 and 112 always dial at once.</small></label>"
      "<div class='actions'><button class='primary' type='submit'>Save</button></div></form>",
      dp, DP_MAX, DP_DEFAULT, DP_DEFAULT);
    /* issue #77: calls only through the accounts' servers */
    form_begin(r, "/accounts/block", "class='sub'");
    H("<label class='check'><input type='checkbox' name='block_direct' value='on'%r> Block direct calls</label>"
      "<small class='dim'>Only calls through an account's server or outbound proxy ring.</small>"
      "<div class='actions'><button type='submit'>Save</button></div></form>", block ? " checked" : "");
    account_certs(r);
    account_keys(r);
    H("</details>");
    page_end(r);
}

/* ---------- root certificates for SIP over TLS (issue #78, docs/sip.md#certificates) ---------- */

/* the list, each with Remove, and a file to add: inside the Accounts page's Advanced */
static void account_certs(struct req *r)
{
    char dir[300], date[16];
    struct cert c[CERT_MAX];
    long long now = (long long)time(NULL);
    certs_dir(dir, sizeof dir);
    int n = cert_list(dir, c, CERT_MAX);
    H("<div class='sub' id='certs'><h3>Certificates</h3>");
    if (!n) H("<p class='dim'>None</p>");
    else H("<table class='list'><tbody>");
    for (int i = 0; i < n; i++) {
        cert_date(c[i].not_after, date, sizeof date);
        H("<tr><td>%s%r<br><span class='dim small'>Issued by %s</span></td><td>%r%s</span></td><td class='acts'>", c[i].subject,
          c[i].ca ? "" : " <span class='dim small'>(not a CA)</span>", c[i].issuer,
          c[i].not_after < now ? "<span class='pill bad'>Expired " : "<span class='dim'>Expires ", date);
        form_begin(r, "/accounts/cert-remove", "class='inline'");
        H("<input type='hidden' name='id' value='%s'><button type='submit' class='small bad' data-ask='Remove this certificate?'>Remove</button></form></td></tr>",
          c[i].id);
    }
    if (n) H("</tbody></table>");
    if (n < CERT_MAX) {
        form_begin(r, "/accounts/cert", "enctype='multipart/form-data' class='sub'");
        H("<label class='field'><span>Add certificate</span><input type='file' name='cert' accept='.pem,.crt,.cer,application/x-pem-file' required>"
          "<small>PEM or DER root, trusted for TLS beside the built-in list</small></label>"
          "<div class='actions'><button class='primary' type='submit'>Add</button></div></form>");
    }
    H("</div>");
}

/* ---------- remembered keys (docs/e2e.md): asked of t48e2e ---------- */

/* this phone's identity fingerprint and the people remembered, each with
 * Forget, inside the Accounts page's Advanced; t48e2e owns the store */
static void account_keys(struct req *r)
{
    static struct e2e_key list[E2E_KEYS_MAX];
    char *text = malloc(256 * 1024), ident[80] = "", shortfp[80] = "", full[96], date[24];
    int n = 0, total = 0, offset = 0, err = 0, id_err;

    use_phone_time();
    H("<div class='sub' id='keys'><h3>Remembered keys</h3>");
    if (!text) {
        H("<p class='dim'>No service</p></div>");
        return;
    }
    /* a page at a time: one answer with every key is too big for t48ctrl */
    while (offset < E2E_KEYS_MAX) {
        char prm[32];
        int got, page_total = 0;

        snprintf(prm, sizeof prm, "%d 100", offset);
        err = sip_cmd("e2e_keys", prm, text, 256 * 1024);
        if (err != 0) break;
        got = e2e_keys_parse(text, list + n, E2E_KEYS_MAX - n, &page_total);
        if (!offset) total = page_total;
        n += got;
        offset += got;
        if (!got || offset >= total) break;
    }
    id_err = sip_cmd("e2e_identity", NULL, ident, sizeof ident);
    free(text);
    H("<p><span class='dim'>This phone's key</span><br>");
    if (id_err != 0) {
        H("<span class='dim'>No service</span>");
    } else if (!strncmp(ident, "made ", 5)) {
        e2e_fp_short(ident + 5, shortfp, sizeof shortfp);
        e2e_fp_full(ident + 5, full, sizeof full);
        H("<code class='fp'>%s</code><br><span class='dim small'>%s</span>", full, shortfp);
    } else if (!strcmp(ident, "none")) {
        H("<span class='dim'>Not made yet</span>");
    } else {
        H("<span class='dim'>Not usable</span>");
    }
    H("</p>");
    if (err != 0) {
        H("<p class='dim'>No service</p></div>");
        return;
    }
    if (!n) {
        H("<p class='dim'>No remembered keys</p></div>");
        return;
    }
    H("<table class='list'><tbody>");
    for (int i = 0; i < n; i++) {
        e2e_fp_short(list[i].fp, shortfp, sizeof shortfp);
        e2e_date(list[i].when, date, sizeof date);
        H("<tr><td>%s<br><span class='dim small'>%s%s%s</span></td><td class='acts'>",
          e2e_aor(list[i].contact), shortfp, date[0] ? ", " : "", date);
        form_begin(r, "/accounts/keys-forget", "class='inline'");
        H("<input type='hidden' name='contact' value='%s'>", list[i].contact);
        sure_box();
        H("<button type='submit' class='small bad'>Forget</button></form></td></tr>");
    }
    H("</tbody></table>");
    form_begin(r, "/accounts/keys-forget-all", "class='sub'");
    sure_box();
    H("<button type='submit' class='bad'>Forget all</button></form>");
    H("</div>");
}

static void post_e2e_forget(struct req *r)
{
    char contact[256], why[200] = "";
    int err;

    if (!sure(r)) { flash(r, 1, UNSURE); redirect(r, "/accounts#keys"); return; }
    if (!line(r, "contact", contact, sizeof contact) || !contact[0]) {
        flash(r, 1, "Key not forgotten: no address.");
        redirect(r, "/accounts#keys");
        return;
    }
    err = sip_cmd("e2e_forget", contact, why, sizeof why);
    if (!err) {
        logmsg("a remembered key forgotten");
        flash(r, 0, "Key forgotten.");
    } else if (err == -1) {
        flash(r, 1, "Key not forgotten: no phone service.");
    } else {
        flash(r, 1, "Key not forgotten: %s.", why[0] ? why : "refused");
    }
    redirect(r, "/accounts#keys");
}

static void post_e2e_forget_all(struct req *r)
{
    char why[200] = "";
    int err;

    if (!sure(r)) { flash(r, 1, UNSURE); redirect(r, "/accounts#keys"); return; }
    err = sip_cmd("e2e_forget", "all", why, sizeof why);
    if (!err) {
        logmsg("all remembered keys forgotten");
        flash(r, 0, "Keys forgotten.");
    } else if (err == -1) {
        flash(r, 1, "Keys not forgotten: no phone service.");
    } else {
        flash(r, 1, "Keys not forgotten: %s.", why[0] ? why : "refused");
    }
    redirect(r, "/accounts#keys");
}

static void post_account_cert(struct req *r)
{
    size_t len = 0;
    const unsigned char *in = (const unsigned char *)form_bytes(r, "cert", &len);
    unsigned char *der[CERT_MAX];
    size_t dlen[CERT_MAX];
    struct cert have[CERT_MAX], c;
    char dir[300], text[200], last[80] = "";
    const char *why = "no file", *bad = NULL;
    int n, kept, added = 0;
    certs_dir(dir, sizeof dir);
    kept = cert_list(dir, have, CERT_MAX);
    n = in && len ? cert_read(in, len, der, dlen, CERT_MAX, &why) : -1;
    if (n < 0) { flash(r, 1, "Certificate not added: %s.", why); redirect(r, "/accounts#certs"); return; }
    /* each must be a root (issuer and subject the same) before any is kept */
    for (int i = 0; i < n && !bad; i++) {
        cert_info(der[i], dlen[i], &c, &why);
        if (!c.self_signed) {
            snprintf(text, sizeof text, "%s is issued by %s, not a root", c.subject, c.issuer);
            bad = text;
        }
    }
    for (int i = 0; i < n && !bad; i++) {
        int dup = 0;
        cert_info(der[i], dlen[i], &c, &why);
        /* already kept, or earlier in this same file */
        for (int k = 0; k < kept + added; k++) dup |= !strcmp(have[k].id, c.id);
        if (dup) continue;
        if (kept + added >= CERT_MAX) { snprintf(text, sizeof text, "%d certificates at most", CERT_MAX); bad = text; break; }
        if (cert_save(dir, der[i], dlen[i], c.id) < 0) { bad = strerror(errno); break; }
        logmsg("certificate added: %s (%s)", c.subject, c.id);
        snprintf(last, sizeof last, "%s", c.subject);
        have[kept + added++] = c;
    }
    for (int i = 0; i < n; i++) free(der[i]);
    if (added) run_apply("sip", 0, 0);
    if (bad && added) flash(r, 1, "%d added, the rest not: %s.", added, bad);
    else if (bad) flash(r, 1, "Certificate not added: %s.", bad);
    else if (!added) flash(r, 0, "Already added.");
    else if (added == 1) flash(r, 0, "Added: %s.", last);
    else flash(r, 0, "%d certificates added.", added);
    redirect(r, "/accounts#certs");
}

static void post_account_cert_remove(struct req *r)
{
    char dir[300];
    certs_dir(dir, sizeof dir);
    if (cert_remove(dir, form(r, "id")) < 0) flash(r, 1, "Certificate not found.");
    else {
        logmsg("certificate removed: %s", form(r, "id"));
        run_apply("sip", 0, 0);
        flash(r, 0, "Certificate removed.");
    }
    redirect(r, "/accounts#certs");
}

/* the digit map that says when a number is complete (docs/phone.md#dial-plan) */
static void post_account_advanced(struct req *r)
{
    char v[DP_MAX + 1];
    int at;
    if (!line(r, "dialplan", v, sizeof v)) { flash(r, 1, "Dial plan not saved: longer than %d characters.", DP_MAX); redirect(r, "/accounts#advanced"); return; }
    if (v[0] && dp_check(v, &at) < 0) {
        flash(r, 1, "Dial plan not saved: not a digit map at character %d.", at + 1);
        redirect(r, "/accounts#advanced");
        return;
    }
    /* the default as it stands is not stored, so a better one in a later release reaches this phone */
    if (set("phone", "dialplan", strcmp(v, DP_DEFAULT) ? v : NULL) < 0) {
        flash(r, 1, "Dial plan not saved: %s.", errno == EINVAL ? "invalid characters" : strerror(errno));
        redirect(r, "/accounts#advanced");
        return;
    }
    logmsg("dial plan saved");
    flash(r, 0, "Dial plan saved.");
    redirect(r, "/accounts#advanced");
}

static void post_account_save(struct req *r)
{
    static const char *const keys[] = {"user", "domain", "outbound_proxy", "auth_user", "display_name", "label", "voicemail"};
    char v[7][201], pw[201], where[24];
    int n = atoi(form(r, "n")), ok = 1;
    const char *tr = form(r, "transport");
    if (n < 1 || n > MAX_ACCTS) { redirect(r, "/accounts"); return; }
    const char *f = sip_file(n);
    snprintf(where, sizeof where, "/accounts#a%d", n);
    for (int i = 0; i < 7; i++) ok &= line(r, keys[i], v[i], sizeof v[0]);
    /* a password is taken as typed, spaces and all, but must be one line */
    snprintf(pw, sizeof pw, "%s", form(r, "password"));
    if (strlen(form(r, "password")) > 200 || strpbrk(pw, "\r\n")) ok = 0;
    if (!ok) { flash(r, 1, "Account %d not saved: a value is too long.", n); redirect(r, where); return; }
    if (!sip_host_ok(v[1], 0) || !sip_host_ok(v[2], 1)) {
        flash(r, 1, "Account %d not saved: %s must be host or host:port, IPv6 in brackets.", n, sip_host_ok(v[1], 0) ? "outbound proxy" : "server host");
        redirect(r, where);
        return;
    }
    if (strcmp(tr, "udp") && strcmp(tr, "tcp") && strcmp(tr, "tls")) tr = "udp";
    /* the Advanced part: off, the default, is not written; a value set by hand in the file comes back as it was;
     * anything else (or a form without the part) leaves the file alone */
    const char *st = form(r, "session_timer"), *rel = form(r, "100rel");
    int st_ok = !strcmp(st, val(f, "session_timer", "off")), rel_ok = !strcmp(rel, val(f, "100rel", "off"));
    for (int i = 0; i < NTIMERS; i++) st_ok |= !strcmp(st, session_timers[i][0]);
    rel_ok |= !strcmp(rel, "off") || !strcmp(rel, "on");
    st = !st_ok ? NULL : !strcmp(st, "off") ? "" : st;
    rel = !rel_ok ? NULL : !strcmp(rel, "off") ? "" : rel;
    const char *sr = form(r, "srtp");
    int sr_ok = !strcmp(sr, val(f, "srtp", "off"));
    for (int i = 0; i < NSRTP; i++) sr_ok |= !strcmp(sr, srtps[i][0]);
    sr = !sr_ok ? NULL : !strcmp(sr, "off") ? "" : sr;
    /* the Advanced part: only from a form that has it */
    char regint[8] = "", codecs[64] = "";
    const char *why = NULL, *dtmf = form(r, "dtmf");
    int adv = form(r, "adv")[0] != 0;
    if (adv && !advanced_values(r, regint, codecs, sizeof codecs, &why)) {
        flash(r, 1, "Account %d not saved: %s.", n, why);
        redirect(r, where);
        return;
    }
    /* RFC 2833, the usual, is not written; a value written by hand that the page showed is kept */
    if (strcmp(dtmf, "inband") && strcmp(dtmf, "info") && (!strcmp(dtmf, "rfc2833") || strcmp(dtmf, val(f, "dtmf", "")))) dtmf = "";
    /* forwarding, when the form had it: a box not ticked is off. All checked before any is kept */
    char fwd_to[3][64];
    for (int k = 0; k < 3 && form(r, "fwd")[0]; k++) {
        char key[48];
        snprintf(key, sizeof key, "forward_%s_to", fwd_kinds[k][0]);
        const char *why = !line(r, key, fwd_to[k], sizeof fwd_to[k]) || strpbrk(fwd_to[k], " <>\",;") ? "forwarding to %s is not a number or an address" :
                          forward_to_self(fwd_to[k], v[0], v[1]) ? "%s forwarding is to this account" :
                          (snprintf(key, sizeof key, "forward_%s", fwd_kinds[k][0]), !strcmp(form(r, key), "on") && !fwd_to[k][0]) ? "%s forwarding needs a number" : NULL;
        if (why) {
            char text[120];
            snprintf(text, sizeof text, why, fwd_kinds[k][1]);
            flash(r, 1, "Account %d not saved: %s.", n, text);
            redirect(r, where);
            return;
        }
    }
    for (int i = 0; i < 7 && ok; i++) ok = set(f, keys[i], v[i]) == 0;
    if (ok && st) ok = set(f, "session_timer", st) == 0;
    if (ok && rel) ok = set(f, "100rel", rel) == 0;
    if (ok && sr) ok = set(f, "srtp", sr) == 0;
    if (ok && adv) ok = set(f, "register_seconds", regint) == 0 && set(f, "dtmf", dtmf) == 0 && set(f, "codecs", codecs) == 0 &&
                        set(f, "keepalive", !strcmp(form(r, "keepalive"), "on") ? NULL : "off") == 0 &&
                        set(f, "quantum_safe_only", qsave(form(r, "quantum_safe_only"), val(f, "quantum_safe_only", "off"))) == 0;
    if (ok) ok = cfg_set(f, "transport", tr) == 0 && cfg_set(f, "enabled", !strcmp(form(r, "enabled"), "on") ? "on" : "off") == 0;
    if (ok && pw[0]) ok = cfg_set(f, "password", pw) == 0;
    memset(pw, 0, sizeof pw);
    if (ok && form(r, "ringtone")[0]) {
        const char *rt = form(r, "ringtone");
        int known = 0;
        for (int i = 0; i < 5; i++) known |= !strcmp(rt, ringtones[i][0]);
        ok = cfg_set(f, "ringtone", known ? rt : "standard") == 0;
    }
    for (int k = 0; k < 3 && ok && form(r, "fwd")[0]; k++) {
        char key[40], to_key[48];
        snprintf(key, sizeof key, "forward_%s", fwd_kinds[k][0]);
        snprintf(to_key, sizeof to_key, "%s_to", key);
        ok = cfg_set(f, key, !strcmp(form(r, key), "on") ? "on" : "off") == 0 && set(f, to_key, fwd_to[k]) == 0;
    }
    if (ok && form(r, "fwd")[0]) {
        int a = atoi(form(r, "forward_noanswer_after"));
        char v[8];
        snprintf(v, sizeof v, "%d", a >= 5 && a <= 60 ? a : 20);
        ok = cfg_set(f, "forward_noanswer_after", v) == 0;
    }
    if (!ok) { flash(r, 1, "Account %d not saved: %s.", n, errno == EINVAL ? "invalid characters" : strerror(errno)); redirect(r, where); return; }
    logmsg("account %d saved", n);
    run_apply("sip", 0, 0);
    flash(r, 0, "Account %d saved.", n);
    redirect(r, where);
}

static void post_account_remove(struct req *r)
{
    char path[400];
    int n = atoi(form(r, "n"));
    if (n < 1 || n > MAX_ACCTS || !sure(r)) { flash(r, 1, UNSURE); redirect(r, "/accounts"); return; }
    snprintf(path, sizeof path, "%s/%s", opt.config, sip_file(n));
    unlink(path);
    ringtone_path(sip_file(n), path, sizeof path);
    unlink(path);
    logmsg("account %d removed", n);
    run_apply("sip", 0, 0);
    flash(r, 0, "Account %d removed.", n);
    redirect(r, "/accounts");
}

static void post_account_block(struct req *r)
{
    int on = !strcmp(form(r, "block_direct"), "on");
    if (cfg_set("phone", "block_direct", on ? "on" : "off") < 0) {
        flash(r, 1, "Not saved: %s.", strerror(errno));
    } else {
        run_apply("sip", 0, 0);
        flash(r, 0, "Direct calls %s.", on ? "blocked" : "allowed");
    }
    redirect(r, "/accounts#advanced");
}

/* the same key the phone's switch writes; the shell reads it again within a second (shell/watch.c) */
static void post_dnd(struct req *r)
{
    int on = !strcmp(form(r, "to"), "on");
    if (cfg_set("phone", "dnd", on ? "on" : "off") < 0) {
        flash(r, 1, "Not saved: %s.", strerror(errno));
    } else {
        logmsg("do not disturb %s", on ? "on" : "off");
        flash(r, 0, "Do not disturb %s.", on ? "on" : "off");
    }
    redirect(r, "/accounts");
}

/* a WAV for an account's custom ringtone, made into the phone's format and kept */
static void post_account_ringtone(struct req *r)
{
    char path[400], tmp[410], dir[400], where[24];
    int n = atoi(form(r, "n")), cut = 0;
    size_t len = 0, ns = 0;
    const unsigned char *wav = (const unsigned char *)form_bytes(r, "sound", &len);
    int16_t *pcm = NULL;
    const char *why = "no file";
    if (n < 1 || n > MAX_ACCTS) { redirect(r, "/accounts"); return; }
    snprintf(where, sizeof where, "/accounts#a%d", n);
    if (!wav || !len || wav_to_ringtone(wav, len, &pcm, &ns, &cut, &why) < 0) {
        flash(r, 1, "Ringtone not saved: %s.", why);
        redirect(r, where);
        return;
    }
    ringtone_path(sip_file(n), path, sizeof path);
    snprintf(dir, sizeof dir, "%s", path);
    *strrchr(dir, '/') = 0;
    mkdir(opt.state, 0700);
    mkdir(dir, 0700);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    FILE *o = fopen(tmp, "wb");
    int ok = o && fwrite(pcm, 2, ns, o) == ns;
    if (o && fclose(o)) ok = 0;
    free(pcm);
    if (!ok || rename(tmp, path) < 0 || cfg_set(sip_file(n), "ringtone", "custom") < 0) {
        unlink(tmp);
        flash(r, 1, "Ringtone not saved: %s.", strerror(errno));
        redirect(r, where);
        return;
    }
    logmsg("account %d: custom ringtone, %zu samples", n, ns);
    flash(r, 0, cut ? "Ringtone saved, cut to 10 s." : "Ringtone saved.");
    redirect(r, where);
}

static void post_account_ringtone_remove(struct req *r)
{
    char path[400], where[24];
    int n = atoi(form(r, "n"));
    if (n < 1 || n > MAX_ACCTS) { redirect(r, "/accounts"); return; }
    snprintf(where, sizeof where, "/accounts#a%d", n);
    ringtone_path(sip_file(n), path, sizeof path);
    unlink(path);
    if (!strcmp(val(sip_file(n), "ringtone", ""), "custom")) cfg_set(sip_file(n), "ringtone", "standard");
    flash(r, 0, "Custom ringtone removed.");
    redirect(r, where);
}

static void post_account_default(struct req *r)
{
    char v[4];
    int n = atoi(form(r, "n"));
    if (n >= 1 && n <= MAX_ACCTS && account_on(n)) {
        snprintf(v, sizeof v, "%d", n);
        cfg_set("phone", "default_account", v);
        flash(r, 0, "Default account: %d.", n);
    }
    redirect(r, "/accounts");
}

/* ---------- network ---------- */

static void page_network(struct req *r)
{
    int fixed = !strcmp(val("network", "mode", "dhcp"), "static");
    page_begin(r, "Network", "/network");
    H("<div class='card'>");
    form_begin(r, "/network", NULL);
    H("<label class='field'><span>Mode</span><select name='mode'><option value='dhcp'%r>DHCP</option>"
      "<option value='static'%r>Static</option></select></label><div class='fields'>", fixed ? "" : " selected", fixed ? " selected" : "");
    field("Address", "address", val("network", "address", ""), "inputmode='decimal' placeholder='192.168.1.50'", NULL);
    field("Netmask", "netmask", val("network", "netmask", "255.255.255.0"), "inputmode='decimal'", NULL);
    field("Gateway", "gateway", val("network", "gateway", ""), "inputmode='decimal' placeholder='Optional'", NULL);
    field("DNS", "dns", val("network", "dns", ""), "inputmode='decimal' placeholder='Optional'", NULL);
    H("</div><p class='note'>Now at <b>%s</b>. If the address changes, this page moves with it.</p>", web_url());
    H("<div class='actions'><button class='primary' type='submit'>Save</button></div></form></div>");
    page_end(r);
}

static void post_network(struct req *r)
{
    char a[4][64];
    static const char *const keys[] = {"address", "netmask", "gateway", "dns"};
    int fixed = !strcmp(form(r, "mode"), "static"), ok = 1;
    for (int i = 0; i < 4; i++) ok &= line(r, keys[i], a[i], sizeof a[0]);
    if (!a[1][0]) snprintf(a[1], sizeof a[1], "255.255.255.0");
    if (fixed && (!ok || !ipv4(a[0]) || !ipv4(a[1]) || (a[2][0] && !ipv4(a[2])) || (a[3][0] && !ipv4(a[3])))) {
        flash(r, 1, "Not saved: static needs an IPv4 address and netmask. Gateway and DNS, if given, must be IPv4.");
        redirect(r, "/network");
        return;
    }
    /* with DHCP the boxes are kept as they were unless what is in them is good */
    for (int i = 0; i < 4; i++)
        if (fixed || !a[i][0] || ipv4(a[i])) set("network", keys[i], a[i]);
    cfg_set("network", "mode", fixed ? "static" : "dhcp");
    /* in two seconds, so that this answer gets back to the browser first */
    run_apply("network", 0, 2);
    flash(r, 0, "Saved. Applying now.");
    redirect(r, "/network");
}

/* ---------- date and time ---------- */

static void page_time(struct req *r)
{
    char now[80];
    const char *cur = val("system", "timezone", "UTC");
    time_t t = time(NULL);
    struct tm tm;
    int listed = 0;
    use_phone_time();
    localtime_r(&t, &tm);
    strftime(now, sizeof now, "%H:%M, %A %e %B %Y", &tm);
    page_begin(r, "Date and time", "/time");
    H("<div class='card'><p class='big'>%s</p><p class='dim'>Set by NTP</p>", now);
    form_begin(r, "/time", NULL);
    H("<label class='field'><span>Time zone</span><select name='zone'>");
    for (int i = 0; i < NZONES; i++) {
        int here = !strcmp(cur, zones[i].name);
        listed |= here;
        H("<option%r>%s</option>", here ? " selected" : "", zones[i].name);
    }
    H("<option value='other'%r>Custom TZ string</option></select></label>", listed ? "" : " selected");
    field("TZ string", "custom", listed ? "" : cur, "autocapitalize='none' spellcheck='false' placeholder='XYZ-3'",
          "POSIX form, such as CET-1CEST,M3.5.0,M10.5.0/3");
    H("<div class='actions'><button class='primary' type='submit'>Save</button></div></form></div>");
    page_end(r);
}

static void post_time(struct req *r)
{
    char z[64];
    int ok = line(r, strcmp(form(r, "zone"), "other") ? "zone" : "custom", z, sizeof z);
    for (char *p = z; *p; p++) if (*p == ' ') ok = 0;
    if (!ok || !z[0] || cfg_set("system", "timezone", z) < 0) flash(r, 1, "Not saved: choose a zone, or enter a TZ string without spaces.");
    else flash(r, 0, "Time zone: %s.", z);
    redirect(r, "/time");
}

/* ---------- sound and screen ---------- */

static void level(const char *label, const char *name, const char *value, int min, int max, const char *hint)
{
    H("<label class='field level'><span>%s</span><span class='slide'><input type='range' name='%s' min='%d' max='%d' value='%s'><output>%s</output></span>",
      label, name, min, max, value, value);
    if (hint) H("<small>%s</small>", hint);
    H("</label>");
}

static void page_sound(struct req *r)
{
    page_begin(r, "Sound and screen", "/sound");
    H("<div class='card'><h2>Sound</h2>");
    form_begin(r, "/sound", NULL);
    level("Ringer", "ringer", val("audio", "ringer", "13"), 0, 15, NULL);
    level("Handset", "handset", val("audio", "handset", "10"), 0, 15, NULL);
    level("Speaker", "speaker", val("audio", "speaker", "10"), 0, 15, NULL);
    level("Headset", "headset", val("audio", "headset", "10"), 0, 15, NULL);
    level("Apps", "apps", val("audio", "apps", "12"), 0, 15, NULL);
    /* the loudspeaker's limit (docs/audiod.md#the-loudspeakers-limit, issue #58) */
    {
        static const char *const lv[] = {"standard", "lift3", "lift6", "lift9"};
        static const char *const lt[] = {"Standard", "+3 dB", "+6 dB", "+9 dB"};
        const char *cur = val("audio", "speaker_limit", "standard");
        H("<label class='field'><span>Loudspeaker limit</span><select name='speaker_limit'>");
        for (int i = 0; i < 4; i++) H("<option value='%s'%r>%s</option>", lv[i], !strcmp(cur, lv[i]) ? " selected" : "", lt[i]);
        H("</select><small>How loud the loudspeaker may go: the ringer, the speakerphone and apps. Standard is safe on any supply.</small></label>");
        H("<p class='note warn'>Above Standard only with a 5 V power supply of 1.5 A or more. On Yealink's own 0.6 A adapter a loud sound can freeze the phone until it restarts.</p>");
    }
    H("<div class='actions'><button class='primary' type='submit'>Save</button></div></form></div>");
    H("<div class='card'><h2>Screen</h2>");
    form_begin(r, "/screen", NULL);
    level("Brightness", "brightness", val("screen", "brightness", "10"), 1, 10, NULL);
    H("<div class='fields'>");
    field("Dim after (seconds)", "dim_seconds", val("screen", "dim_seconds", "120"), "inputmode='numeric' pattern='[0-9]*'", "0: never");
    field("Off after (seconds)", "off_seconds", val("screen", "off_seconds", "1800"), "inputmode='numeric' pattern='[0-9]*'", "0: never");
    H("</div><div class='actions'><button class='primary' type='submit'>Save</button></div></form></div>");
    /* the theme: the phone's screen, this page and apps wear the same one */
    static const char *const labels[] = {"Switchboard", "Directory", "Two-tone"};
    H("<div class='card'><h2>Theme</h2>");
    form_begin(r, "/theme", NULL);
    H("<div class='themes'>");
    for (int i = 0; i < t48_theme_count && i < 3; i++) {
        const char *name = t48_themes[i].name;
        H("<label class='theme'><input type='radio' name='theme' value='%s'%r><span class='pick'><span class='swatch' data-theme='%s'>"
          "<span class='band'>Calls</span><span class='line'>Alice</span><span class='line here'>Bob</span>"
          "<span class='keys'><span>5</span><span class='go'>Call</span></span></span></span><span class='name'>%s</span></label>",
          name, !strcmp(name, web_theme()) ? " checked" : "", name, labels[i]);
    }
    H("</div><div class='actions'><button class='primary' type='submit'>Save</button></div></form></div>");
    page_end(r);
}

/* a whole number from a form, between two bounds; -1 if it is not one */
static long whole(const struct req *r, const char *name, long min, long max)
{
    char v[16], *end;
    if (!line(r, name, v, sizeof v) || !v[0]) return -1;
    long n = strtol(v, &end, 10);
    return *end || n < min || n > max ? -1 : n;
}

static void post_sound(struct req *r)
{
    static const char *const keys[] = {"ringer", "handset", "speaker", "headset", "apps"};
    long v[5];
    char b[8];
    /* apps came later: a form without it leaves that level as it is */
    int n = line(r, "apps", b, sizeof b) && b[0] ? 5 : 4;
    for (int i = 0; i < n; i++)
        if ((v[i] = whole(r, keys[i], 0, 15)) < 0) { flash(r, 1, "Not saved: levels are 0 to 15."); redirect(r, "/sound"); return; }
    char lim[16] = "";
    /* the loudspeaker's limit came later still: a form without it leaves it as it is */
    if (line(r, "speaker_limit", lim, sizeof lim) && lim[0] && strcmp(lim, "standard") && strcmp(lim, "lift3") && strcmp(lim, "lift6") && strcmp(lim, "lift9")) {
        flash(r, 1, "Not saved: no such loudspeaker limit.");
        redirect(r, "/sound");
        return;
    }
    for (int i = 0; i < n; i++) { snprintf(b, sizeof b, "%ld", v[i]); cfg_set("audio", keys[i], b); }
    if (lim[0]) cfg_set("audio", "speaker_limit", lim);
    flash(r, 0, "Sound saved.");
    redirect(r, "/sound");
}

/* the shell sees the store change within a second, and tells the open app */
static void post_theme(struct req *r)
{
    char name[24];
    if (!line(r, "theme", name, sizeof name) || !t48_theme_named(name)) { flash(r, 1, "Not saved: no such theme."); redirect(r, "/sound"); return; }
    cfg_set("screen", "theme", name);
    flash(r, 0, "Theme saved.");
    redirect(r, "/sound");
}

static void post_screen(struct req *r)
{
    long b = whole(r, "brightness", 1, 10), dim = whole(r, "dim_seconds", 0, 86400), off = whole(r, "off_seconds", 0, 604800);
    char v[16];
    if (b < 0 || dim < 0 || off < 0) { flash(r, 1, "Not saved: brightness is 1 to 10, times are whole seconds."); redirect(r, "/sound"); return; }
    snprintf(v, sizeof v, "%ld", b); cfg_set("screen", "brightness", v);
    snprintf(v, sizeof v, "%ld", dim); cfg_set("screen", "dim_seconds", v);
    snprintf(v, sizeof v, "%ld", off); cfg_set("screen", "off_seconds", v);
    flash(r, 0, "Screen saved.");
    redirect(r, "/sound");
}

/* ---------- contacts ---------- */

static void page_contacts(struct req *r)
{
    int edit = -1;
    contacts_load();
    if (query(r, "edit")[0]) edit = atoi(query(r, "edit"));
    if (edit < 0 || edit >= cn) edit = -1;
    page_begin(r, "Contacts", "/contacts");
    H("<div class='card' id='edit'><h2>%r</h2>", edit >= 0 ? "Edit contact" : "Add contact");
    form_begin(r, "/contacts/save", NULL);
    if (edit >= 0) H("<input type='hidden' name='was_name' value='%s'><input type='hidden' name='was_number' value='%s'>", cl[edit].name, cl[edit].number);
    H("<div class='fields'>");
    H("<label class='field'><span>Name</span><input name='name' value='%s' maxlength='60' required></label>", edit >= 0 ? cl[edit].name : "");
    H("<label class='field'><span>Number</span><input name='number' value='%s' maxlength='60' inputmode='tel' required></label>", edit >= 0 ? cl[edit].number : "");
    H("</div><div class='actions'><button class='primary' type='submit'>%r</button>%r</div></form></div>",
      edit >= 0 ? "Save" : "Add", edit >= 0 ? " <a class='button quiet' href='/contacts'>Cancel</a>" : "");

    H("<div class='card'><h2>%d contact%r</h2>", cn, cn == 1 ? "" : "s");
    if (!cn) H("<p class='dim'>No contacts</p>");
    else H("<table class='list'><thead><tr><th>Name</th><th>Number</th><th></th></tr></thead><tbody>");
    for (int i = 0; i < cn; i++) {
        H("<tr><td>%s</td><td class='mono'>%s</td><td class='acts'><a class='button small' href='/contacts?edit=%d#edit'>Edit</a>", cl[i].name, cl[i].number, i);
        form_begin(r, "/contacts/delete", "class='inline'");
        H("<input type='hidden' name='name' value='%s'><input type='hidden' name='number' value='%s'>"
          "<button type='submit' class='small bad' data-ask='Delete %s?'>Delete</button></form></td></tr>", cl[i].name, cl[i].number, cl[i].name);
    }
    if (cn) H("</tbody></table>");
    H("</div>");

    H("<div class='card'><h2>Import and export</h2><p class='dim'>CSV (<span class='mono'>name,number</span> per line) or vCard.</p>");
    H("<div class='actions'><a class='button' href='/contacts/export.csv'>Export CSV</a> <a class='button' href='/contacts/export.vcf'>Export vCard</a></div>");
    form_begin(r, "/contacts/import", "enctype='multipart/form-data' class='sub'");
    H("<label class='field'><span>File</span><input type='file' name='file' accept='.csv,.vcf,.txt,text/csv,text/vcard' required></label>"
      "<label class='check'><input type='checkbox' name='replace' value='yes'> Replace the current list</label>"
      "<div class='actions'><button type='submit'>Import</button></div></form></div>");
    page_end(r);
}

static void post_contact_save(struct req *r)
{
    char name[61], number[61];
    struct contact c;
    contacts_load();
    if (!line(r, "name", name, sizeof name) || !line(r, "number", number, sizeof number) || !contact_put(&c, name, number)) {
        flash(r, 1, "Not saved: name and number are required, 60 characters at most.");
        redirect(r, "/contacts");
        return;
    }
    int at = form(r, "was_number")[0] ? contact_find(form(r, "was_name"), form(r, "was_number")) : -1;
    if (at >= 0) cl[at] = c;
    else if (cn >= MAX_CONTACTS) { flash(r, 1, "Not saved: the list is full (%d).", MAX_CONTACTS); redirect(r, "/contacts"); return; }
    else if (contact_find(c.name, c.number) < 0) cl[cn++] = c;
    if (contacts_save() < 0) flash(r, 1, "Not saved: %s.", strerror(errno));
    else flash(r, 0, "%s saved.", c.name);
    redirect(r, "/contacts");
}

static void post_contact_delete(struct req *r)
{
    contacts_load();
    int at = contact_find(form(r, "name"), form(r, "number"));
    if (at < 0) { flash(r, 1, "Contact not found."); redirect(r, "/contacts"); return; }
    struct contact was = cl[at];
    memmove(cl + at, cl + at + 1, sizeof cl[0] * (size_t)(cn - at - 1));
    cn--;
    if (contacts_save() < 0) flash(r, 1, "Not deleted: %s.", strerror(errno));
    else flash(r, 0, "%s deleted.", was.name);
    redirect(r, "/contacts");
}

/* one field of a CSV line, quotes and all; returns where the next starts, or NULL at the end */
static char *csv_field(char *p, char sep, char *out, size_t n)
{
    size_t o = 0;
    while (*p == ' ') p++;
    if (*p == '"') {
        for (p++; *p; p++) {
            if (*p == '"' && p[1] == '"') p++;
            else if (*p == '"') { p++; break; }
            if (o < n - 1) out[o++] = *p;
        }
        p += strcspn(p, (char[]){sep, 0});
    } else {
        size_t len = strcspn(p, (char[]){sep, 0});
        o = len < n - 1 ? len : n - 1;
        memcpy(out, p, o);
        p += len;
    }
    out[o] = 0;
    return *p ? p + 1 : NULL;
}

static void vcard_text(const char *in, char *out, size_t n)
{
    size_t o = 0;
    for (; *in && o < n - 1; in++) {
        if (*in == '\\' && in[1]) { in++; out[o++] = *in == 'n' || *in == 'N' ? ' ' : *in; }
        else out[o++] = *in == ';' ? ' ' : *in;
    }
    out[o] = 0;
}

/* how many were added; in "seen", how many the file held */
static int import_contacts(char *text, int *seen)
{
    int added = 0, vcard = strstr(text, "BEGIN:VCARD") || strstr(text, "begin:vcard"), first = 1;
    char name[128] = "", tel[4][128];
    int ntel = 0;
    *seen = 0;
    if (!strncmp(text, "\xEF\xBB\xBF", 3)) text += 3;   /* the mark some programs put at the top of a file */
    for (char *p = text; p && *p;) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        p[strcspn(p, "\r")] = 0;
        if (vcard) {
            /* the property's name: before the first : or ;, after any "item1." in front */
            char prop[16], *colon = strchr(p, ':');
            size_t pl = strcspn(p, ":;");
            const char *dot = memchr(p, '.', pl);
            if (dot) { pl -= (size_t)(dot + 1 - p); }
            snprintf(prop, sizeof prop, "%.*s", (int)(pl < 15 ? pl : 15), dot ? dot + 1 : p);
            if (!strcasecmp(p, "BEGIN:VCARD")) { name[0] = 0; ntel = 0; }
            else if (!strcasecmp(p, "END:VCARD")) {
                for (int i = 0; i < ntel; i++) { (*seen)++; added += contact_add(name, tel[i]); }
                ntel = 0;
            }
            else if (colon && !strcasecmp(prop, "FN")) vcard_text(colon + 1, name, sizeof name);
            else if (colon && !strcasecmp(prop, "N") && !name[0]) vcard_text(colon + 1, name, sizeof name);
            else if (colon && !strcasecmp(prop, "TEL") && ntel < 4) vcard_text(colon + 1, tel[ntel++], sizeof tel[0]);
        } else if (p[0] && p[0] != '#') {
            char number[128], sep = strchr(p, ',') ? ',' : strchr(p, ';') ? ';' : strchr(p, '\t') ? '\t' : ',';
            char *next = csv_field(p, sep, name, sizeof name);
            number[0] = 0;
            if (next) csv_field(next, sep, number, sizeof number);
            /* a heading line, as a spreadsheet writes one */
            if (!(first && !strcasecmp(name, "name"))) { (*seen)++; added += contact_add(name, number); }
            first = 0;
        }
        p = nl ? nl + 1 : NULL;
    }
    return added;
}

static void post_contacts_import(struct req *r)
{
    int seen, added;
    char *text = strdup(form(r, "file"));
    contacts_load();
    if (!strcmp(form(r, "replace"), "yes") && text && text[0]) cn = 0;
    added = text ? import_contacts(text, &seen) : 0;
    free(text);
    if (!added && !seen) flash(r, 1, "Nothing imported: no contacts found. Use CSV (name,number) or vCard.");
    else if (!added) flash(r, 1, "Nothing imported: %d skipped (duplicate, no number, or list full).", seen);
    else if (contacts_save() < 0) flash(r, 1, "Not imported: %s.", strerror(errno));
    else if (seen > added) flash(r, 0, "%d contact%s added, %d skipped (duplicate, no number, or list full).", added, added == 1 ? "" : "s", seen - added);
    else flash(r, 0, "%d contact%s added.", added, added == 1 ? "" : "s");
    redirect(r, "/contacts");
}

static void csv_out(const char *s)
{
    raw("\"", 1);
    for (; *s; s++) { if (*s == '"') raw("\"", 1); raw(s, 1); }
    raw("\"", 1);
}

static void get_contacts_csv(struct req *r)
{
    contacts_load();
    page_reset();
    H("name,number\r\n");
    for (int i = 0; i < cn; i++) { csv_out(cl[i].name); raw(",", 1); csv_out(cl[i].number); raw("\r\n", 2); }
    send_file(r, "text/csv; charset=utf-8", "t48s-contacts.csv");
}

static void vcard_out(const char *s)
{
    for (; *s; s++) { if (strchr("\\,;", *s)) raw("\\", 1); raw(s, 1); }
}

static void get_contacts_vcf(struct req *r)
{
    contacts_load();
    page_reset();
    for (int i = 0; i < cn; i++) {
        H("BEGIN:VCARD\r\nVERSION:3.0\r\nFN:");
        vcard_out(cl[i].name);
        H("\r\nN:");
        vcard_out(cl[i].name);
        H(";;;;\r\nTEL;TYPE=VOICE:");
        vcard_out(cl[i].number);
        H("\r\nEND:VCARD\r\n");
    }
    send_file(r, "text/vcard; charset=utf-8", "t48s-contacts.vcf");
}

/* ---------- call history: the shell's file, when|kind|seconds|number|name|account ---------- */

static void page_history(struct req *r)
{
    char path[300];
    char *lines[64];
    int n = 0;
    snprintf(path, sizeof path, "%s/history", opt.state);
    names_load();
    char *t = load_file(path, 64 * 1024);
    for (char *p = t; p && *p;) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        if (strncmp(p, "seen ", 5) && strchr(p, '|')) {
            if (n == 64) { memmove(lines, lines + 1, sizeof lines[0] * 63); n--; }
            lines[n++] = p;
        }
        p = nl ? nl + 1 : NULL;
    }
    contacts_load();
    use_phone_time();
    page_begin(r, "Calls", "/history");
    H("<div class='card'><h2>%d call%r</h2>", n, n == 1 ? "" : "s");
    if (!n) H("<p class='dim'>No calls</p>");
    else H("<table class='list'><thead><tr><th>Time</th><th></th><th>Number</th><th>Duration</th><th>Account</th></tr></thead><tbody>");
    for (int i = n - 1; i >= 0; i--) {   /* the file has the newest last */
        char *fld[6] = {0}, *p = lines[i], when[40], len[24] = "";
        for (int k = 0; k < 6 && p; k++) {
            fld[k] = p;
            p = strchr(p, '|');
            if (p) *p++ = 0;
        }
        if (!fld[3] || !fld[3][0] || !fld[1][0]) continue;
        time_t at = (time_t)atoll(fld[0]);
        struct tm tm;
        int secs = atoi(fld[2]), acct = fld[5] ? atoi(fld[5]) : 0;
        localtime_r(&at, &tm);
        strftime(when, sizeof when, "%a %e %b, %H:%M", &tm);
        if (secs > 0) snprintf(len, sizeof len, "%d:%02d", secs / 60, secs % 60);
        const char *name = contact_name(fld[3]) ? contact_name(fld[3]) : fld[4] ? fld[4] : "";
        char k = fld[1][0];
        H("<tr><td>%s</td><td><span class='pill %r'>%r</span></td><td>%s%r<span class='mono'>%s</span></td><td>%s</td><td>",
          when, k == 'm' ? "bad" : k == 'o' ? "" : "good", k == 'm' ? "Missed" : k == 'o' ? "Out" : "In", name, name[0] ? " " : "", fld[3], len);
        if (acct >= 1 && acct <= MAX_ACCTS) {
            H("%s", acct_name(acct));
        }
        H("</td></tr>");
    }
    if (n) {
        H("</tbody></table>");
        form_begin(r, "/history/clear", "class='danger'");
        sure_box();
        H("<button type='submit' class='bad'>Clear all</button></form>");
    }
    H("</div>");
    free(t);
    page_end(r);
}

static void post_history_clear(struct req *r)
{
    char path[300], keep[64] = "";
    if (!sure(r)) { flash(r, 1, UNSURE); redirect(r, "/history"); return; }
    snprintf(path, sizeof path, "%s/history", opt.state);
    char *t = load_file(path, 64 * 1024);
    /* the line that says which missed calls have been looked at stays */
    if (t && !strncmp(t, "seen ", 5)) snprintf(keep, sizeof keep, "%.*s\n", (int)strcspn(t, "\r\n"), t);
    free(t);
    mkdir(opt.state, 0755);
    if (save_file(path, keep, 0644) < 0) flash(r, 1, "Not cleared: %s.", strerror(errno));
    else flash(r, 0, "Calls cleared.");
    redirect(r, "/history");
}

/* ---------- apps: t48-app does the work (shell/pkg.c, docs/apps.md) ---------- */

/* from: install from that feed (by name), not the first that has it; NULL for the usual */
static int app_command_from(const char *verb, const char *id, const char *from, char *out, size_t n, int wait_ms)
{
    char *argv[18];
    int k = 0;
    argv[k++] = (char *)wopt.appcmd;
    argv[k++] = "--apps"; argv[k++] = (char *)opt.apps;
    argv[k++] = "--config"; argv[k++] = (char *)opt.config;
    argv[k++] = "--data"; argv[k++] = (char *)opt.data;
    argv[k++] = "--state"; argv[k++] = (char *)opt.state;   /* where what the feed offers is kept (issue #80) */
    argv[k++] = "--machine";
    if (from) { argv[k++] = "--from"; argv[k++] = (char *)from; }
    argv[k++] = (char *)verb;
    if (id) argv[k++] = (char *)id;
    argv[k] = NULL;
    return run_program(argv, wait_ms, out, n, 0);
}

static int app_command(const char *verb, const char *id, char *out, size_t n, int wait_ms)
{
    return app_command_from(verb, id, NULL, out, n, wait_ms);
}

static const struct manifest *installed(const char *id)
{
    for (int i = 0; i < napps; i++)
        if (!strcmp(apps[i].id, id)) return &apps[i];
    return NULL;
}

static void app_settings_form(struct req *r, const struct manifest *m)
{
    char file[80], name[64];
    snprintf(file, sizeof file, "apps/%s", m->id);
    H("<details class='sub'><summary>Settings</summary>");
    form_begin(r, "/apps/settings", NULL);
    H("<input type='hidden' name='id' value='%s'>", m->id);
    for (int k = 0; k < m->nsettings; k++) {
        char key[48], *def = strchr(m->settings[k], '=');
        const char *type = m->setting_type[k], *hint = m->setting_hint[k], *group = m->setting_group[k];
        snprintf(key, sizeof key, "%.*s", (int)(def - m->settings[k]), m->settings[k]);
        snprintf(name, sizeof name, "s_%s", key);
        const char *v = val(file, key, def + 1);
        /* a heading and a grid of its own where the group changes (docs/app-protocol.md#the-manifest) */
        if (!k || strcmp(group, m->setting_group[k - 1])) {
            if (k) H("</div>");
            if (group[0]) H("<h3>%s</h3>", group);
            H("<div class='fields'>");
        }
        if (!strcmp(type, "bool"))
            H("<label class='check'><input type='checkbox' name='%s' value='true'%r> <span>%s", name, !strcmp(v, "true") ? " checked" : "", m->setting_label[k]);
        else if (!strcmp(type, "password"))
            H("<label class='field'><span>%s</span><input type='password' name='%s' value='' maxlength='200' autocomplete='new-password' placeholder='%r'>",
              m->setting_label[k], name, val(file, key, "")[0] ? "Set. Empty keeps it" : "Not set");
        else
            H("<label class='field'><span>%s</span><input name='%s' value='%s' maxlength='200' %r>", m->setting_label[k], name, v,
              !strcmp(type, "number") ? "inputmode='decimal'" : "");
        if (hint[0]) H("<small>%s</small>", hint);
        H("%r</label>", !strcmp(type, "bool") ? "</span>" : "");
    }
    H("%r<div class='actions'><button class='primary' type='submit'>Save</button> ", m->nsettings ? "</div>" : "");
    H("<button type='submit' name='defaults' value='yes' formnovalidate>Reset to defaults</button></div></form></details>");
}

/* ---------- an app's files: what its manifest offers, in its own folder (docs/web.md) ---------- */

static const struct manifest_file *app_file(const struct manifest *m, const char *name)
{
    for (int k = 0; m && k < m->nfiles; k++)
        if (!strcmp(m->files[k].name, name)) return &m->files[k];
    return NULL;
}

/* the app's folder holds the file; the app owns the folder, so its contents are looked at
 * without following a link, and when run as root only a file the app owns is given out */
static int app_file_open(const struct manifest *m, const char *name, struct stat *st)
{
    char path[400];
    snprintf(path, sizeof path, "%s/%s/%s", opt.data, m->id, name);
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;
    if (fstat(fd, st) < 0 || !S_ISREG(st->st_mode) || (geteuid() == 0 && st->st_uid != manifest_uid(m->id))) {
        close(fd);
        errno = EPERM;
        return -1;
    }
    return fd;
}

static void app_files_form(struct req *r, const struct manifest *m)
{
    H("<details class='sub'><summary>Files</summary>");
    for (int k = 0; k < m->nfiles; k++) {
        const struct manifest_file *mf = &m->files[k];
        struct stat st;
        int fd = app_file_open(m, mf->name, &st);
        H("<p><b>%s</b> <span class='mono small'>%s</span> <span class='dim small'>", mf->label, mf->name);
        if (fd >= 0) H("%l KB</span> <a class='button small' href='/apps/file?id=%u&amp;name=%u'>Download</a></p>", (long)(st.st_size + 1023) / 1024, m->id, mf->name);
        else H("Not there yet</span></p>");
        if (fd >= 0) close(fd);
        form_begin(r, "/apps/file", "enctype='multipart/form-data' class='inline'");
        H("<input type='hidden' name='id' value='%s'><input type='hidden' name='name' value='%s'>"
          "<label class='field'><span>Upload %s</span><input type='file' name='file' required>"
          "<small>Up to %l KB. Replaces the one there; that is kept as %s.old.</small></label>"
          "<button type='submit'>Upload</button></form>", m->id, mf->name, mf->label, (mf->max + 1023) / 1024, mf->name);
    }
    H("</details>");
}

static void get_app_file(struct req *r)
{
    char id[64], name[64];
    struct stat st;
    snprintf(id, sizeof id, "%s", query(r, "id"));
    snprintf(name, sizeof name, "%s", query(r, "name"));
    scan_apps();
    const struct manifest *m = manifest_id_ok(id) ? installed(id) : NULL;
    int fd = m && app_file(m, name) ? app_file_open(m, name, &st) : -1;
    if (fd < 0 || st.st_size > APP_FILE_MAX) {
        if (fd >= 0) close(fd);
        flash(r, 1, "Not downloaded: %s.", fd >= 0 ? "the file is too big" : !m || !app_file(m, name) ? "no such file" : "the app has no such file yet");
        redirect(r, "/apps");
        return;
    }
    char *b = malloc((size_t)st.st_size + 1);
    ssize_t got = b ? read(fd, b, (size_t)st.st_size) : -1;
    close(fd);
    if (got != st.st_size) {
        free(b);
        flash(r, 1, "Not downloaded: %s.", strerror(errno ? errno : EIO));
        redirect(r, "/apps");
        return;
    }
    page_reset();
    raw(b, (size_t)got);
    free(b);
    logmsg("app %s: %s downloaded", id, name);
    send_file(r, "application/octet-stream", name);
}

/* the file the owner chose, in place of the app's own: written beside it, synced, renamed over
 * it, the one before kept as NAME.old, owned by the app as the rest of its folder is */
static void post_app_file(struct req *r)
{
    char id[64], name[64], dir[300], path[400], tmp[410], old[410];
    size_t len = 0;
    scan_apps();
    const struct manifest *m = line(r, "id", id, sizeof id) && manifest_id_ok(id) ? installed(id) : NULL;
    const struct manifest_file *mf = m && line(r, "name", name, sizeof name) ? app_file(m, name) : NULL;
    const char *data = form_bytes(r, "file", &len);
    if (!mf) { flash(r, 1, "Not uploaded: no such file."); redirect(r, "/apps"); return; }
    if (!data || !len) { flash(r, 1, "Not uploaded: no file chosen, or it is empty."); redirect(r, "/apps"); return; }
    if ((long)len > mf->max) { flash(r, 1, "Not uploaded: %s may be %ld KB at most.", mf->label, (mf->max + 1023) / 1024); redirect(r, "/apps"); return; }
    uid_t uid = manifest_uid(m->id);
    snprintf(dir, sizeof dir, "%s/%s", opt.data, m->id);
    mkdir(opt.data, 0755);
    if (mkdir(dir, 0700) == 0 && geteuid() == 0 && chown(dir, uid, uid) < 0) logmsg("chown %s: %s", dir, strerror(errno));
    snprintf(path, sizeof path, "%s/%s", dir, mf->name);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    snprintf(old, sizeof old, "%s.old", path);
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    int ok = fd >= 0 && write(fd, data, len) == (ssize_t)len && (geteuid() != 0 || fchown(fd, uid, uid) == 0) && fsync(fd) == 0;
    int e = errno;
    if (fd >= 0 && close(fd) < 0 && ok) { ok = 0; e = errno; }
    if (ok) {
        unlink(old);
        if (link(path, old) < 0) { /* nothing there before: nothing to keep */ }
        if (rename(tmp, path) < 0) { ok = 0; e = errno; }
    }
    if (!ok) {
        unlink(tmp);
        flash(r, 1, "%s not uploaded: %s.", mf->label, strerror(e));
    } else {
        logmsg("app %s: %s uploaded, %zu bytes", m->id, mf->name, len);
        flash(r, 0, "%s uploaded, %zu KB.", mf->label, (len + 1023) / 1024);
    }
    redirect(r, "/apps");
}

/* one app's card on the Apps page, from its line of t48-app list. f[13]: the app a module
 * (level 9) belongs to, or "-"; parent: that app's line, or NULL when the list has not got it */
static int app_card(struct req *r, char **f, char **parent)
{
    int updates = 0;
    const char *id = f[1], *st = f[7];
    const struct manifest *m = installed(id);
    const char *mod = f[13] && strcmp(f[13], "-") ? f[13] : NULL, *pname = parent ? parent[2] : mod;
    int orphan = mod && !installed(mod);
    long kb = (atol(f[6]) ? atol(f[6]) : atol(f[5])) / 1024 + 1;
    updates += !strcmp(st, "update");
    H("<div class='card app'><div class='apphead'><h2>%s</h2><span class='pill %r'>%r</span></div>", f[2],
      !strcmp(st, "available") ? "" : !strcmp(st, "update") ? "warn" : !strcmp(st, "unsupported") ? "bad" : "good",
      !strcmp(st, "available") ? "Available" : !strcmp(st, "update") ? "Update" : !strcmp(st, "unsupported") ? "Needs newer firmware" :
      !strcmp(st, "builtin") ? "Built in" : "Installed");
    if (mod) H("<p class='dim small'>Module of %s. It runs with %s's permissions.</p>", pname, pname);
    if (strcmp(f[9], "-")) H("<p>%s</p>", f[9]);
    H("<p class='dim small'>");
    if (strcmp(f[3], "-")) H("Installed %s. ", f[3]);
    if (strcmp(f[4], "-")) H("In the feed %s. ", f[4]);
    int perms = strcmp(f[8], "-") && !mod;   /* a module's are its app's, said above */
    H("%l KB. %r%s", kb, perms ? "Permissions: " : "", perms ? f[8] : "");
    /* the feed it comes from; when more than one has it, the first, and the others named */
    if (f[11] && strcmp(f[11], "-")) H("%r<span class='src'>Source: %s</span>", perms ? ". " : "", f[11]);
    if (f[12] && strcmp(f[12], "-")) {
        H(". Also in ");
        for (char *a = f[12], *c; a; a = c) {
            if ((c = strchr(a, ','))) *c++ = 0;
            H("%s%r", a, c ? ", " : "");
        }
    }
    H("</p><div class='actions'>");
    if (!strcmp(st, "available") && orphan) H("<p class='dim'>Install %s first.</p>", pname);
    else if (!strcmp(st, "available") || !strcmp(st, "update")) {
        form_begin(r, !strcmp(st, "update") ? "/apps/update" : "/apps/install", "class='inline'");
        H("<input type='hidden' name='id' value='%s'><button class='primary' type='submit'>%r</button></form>", id, !strcmp(st, "update") ? "Update" : "Install");
    }
    /* in more than one feed: Install takes the first; these the others, as on the phone */
    if (!strcmp(st, "available") && !orphan && f[12] && strcmp(f[12], "-")) {
        char also[200], *save = NULL;
        snprintf(also, sizeof also, "%s", f[12]);
        for (char *a = strtok_r(also, ",", &save); a; a = strtok_r(NULL, ",", &save)) {
            form_begin(r, "/apps/install", "class='inline'");
            H("<input type='hidden' name='id' value='%s'><input type='hidden' name='from' value='%s'><button type='submit'>Install from %s</button></form>", id, a, a);
        }
    }
    if (!strcmp(st, "installed") || !strcmp(st, "update")) {
        form_begin(r, "/apps/remove", "class='inline'");
        {
            const struct manifest *mods[MAX_MODULES];
            const char *ask = mod ? "It can no longer be used." : manifest_modules_of(id, mods, MAX_MODULES) ? "Deletes its data, settings and modules." :
                              "Deletes its data and settings.";
            H("<input type='hidden' name='id' value='%s'><button type='submit' class='bad' data-ask='Remove %s? %r'>Remove</button></form>", id, f[2], ask);
        }
    }
    H("</div>");
    if (m && m->nsettings) app_settings_form(r, m);
    if (m && m->nfiles) app_files_form(r, m);
    H("</div>");
    return updates;
}

static void page_apps(struct req *r)
{
    static char out[512 * 1024];
    char err[T48_FEEDS][200];
    int shown = 0, updates = 0, nerr = 0;
    app_command("list", NULL, out, sizeof out, 45000);   /* the feeds take 32 s at the most (shell/pkg.c) */
    scan_apps();
    page_begin(r, "Apps", "/apps");
    /* one line per app (t48-app list --machine, shell/pkg.c): id, name, installed, in the feed,
     * download size, size on the phone, state, permissions, description, category, source
     * (the feed it comes from), the other feeds that have it, the app it is a module of
     * (level 9); any fields after those are for a newer page. Everything in them is from
     * a feed or a package: shown as text. */
    static char *line_f[T48_LIST_MAX][14];
    int nlines = 0, used[MANIFEST_CATEGORIES] = {0}, groups = 0;
    for (char *p = out; p && *p && nlines < T48_LIST_MAX;) {
        char *nl = strchr(p, '\n'), **f = line_f[nlines];
        if (nl) *nl = 0;
        memset(line_f[nlines], 0, sizeof line_f[0]);
        if (!strncmp(p, "feederror ", 10) && nerr < T48_FEEDS) snprintf(err[nerr++], sizeof err[0], "%s", p + 10);
        if (!strncmp(p, "app\t", 4)) {
            char *q = p;
            for (int k = 0; k < 14 && q; k++) { f[k] = q; q = strchr(q, '\t'); if (q) *q++ = 0; }
        }
        p = nl ? nl + 1 : NULL;
        if (!f[9] || !manifest_id_ok(f[1])) continue;
        nlines++;
    }
    /* a module listed with its app is in that app's group, so only the others make groups */
    for (int n = 0; n < nlines; n++) {
        char **f = line_f[n];
        int listed = 0;
        for (int k = 0; f[13] && strcmp(f[13], "-") && k < nlines; k++) listed |= !strcmp(line_f[k][1], f[13]);
        if (!listed) groups += !used[manifest_category(f[10] ? f[10] : "")]++;
    }
    /* grouped by category as on the phone, with a heading only when there is more than one */
    for (int g = 0; g < MANIFEST_CATEGORIES; g++) {
        if (!used[g]) continue;
        if (groups > 1) H("<h2 class='group'>%r</h2>", manifest_categories[g]);
        for (int n = 0; n < nlines; n++) {
            char **f = line_f[n], **parent = NULL;
            /* a module comes straight after its app, in that app's group */
            for (int k = 0; f[13] && strcmp(f[13], "-") && k < nlines; k++)
                if (!strcmp(line_f[k][1], f[13])) parent = line_f[k];
            if (parent) continue;
            if (manifest_category(f[10] ? f[10] : "") != g) continue;
            shown++;
            updates += app_card(r, f, NULL);
            for (int k = 0; k < nlines; k++)
                if (line_f[k][13] && !strcmp(line_f[k][13], f[1])) { shown++; updates += app_card(r, line_f[k], f); }
        }
    }
    if (!shown) H("<div class='card'><p class='dim'>No apps</p></div>");
    /* as on the phone: offered when there is more than one */
    if (updates > 1) {
        H("<div class='card'><div class='apphead'><h2>%d updates</h2></div>", updates);
        form_begin(r, "/apps/update-all", NULL);
        H("<div class='actions'><button class='primary' type='submit'>Update all</button></div></form></div>");
    }
    for (int i = 0; i < nerr; i++) H("<p class='flash bad'>%s</p>", err[i]);

    /* the feeds (issue 81): the official one first and always there, then those added */
    struct t48_feed fl[T48_FEEDS];
    int nf = feeds_list(fl);
    char name[64];
    H("<div class='card'><h2>Feeds</h2><table class='list'><tbody>");
    for (int i = 0; i < nf; i++) {
        feeds_name(fl, nf, fl[i].url, name, sizeof name);
        H("<tr><td>%s<br><span class='dim mono small'>%s</span></td><td class='acts'>", name, fl[i].url);
        if (i) {
            /* the owner's name for it (manifest.c checks it): one word, so no quote can get in */
            form_begin(r, "/apps/feeds/name", "class='inline'");
            H("<input type='hidden' name='url' value='%s'><input name='name' value='%s' maxlength='%d' pattern='[A-Za-z0-9._\\-]*' placeholder='Name' aria-label='Name of %s'>"
              "<button type='submit' class='small'>Rename</button></form> ", fl[i].url, fl[i].name, T48_FEED_NAME, name);
            form_begin(r, "/apps/feeds/remove", "class='inline'");
            H("<input type='hidden' name='url' value='%s'><button type='submit' class='small bad' data-ask='Remove %s? Its apps stay, without updates.'>Remove</button></form>",
              fl[i].url, name);
        } else H("<span class='dim small'>Built in</span>");
        H("</td></tr>");
    }
    H("</tbody></table>");
    if (nf < T48_FEEDS) {
        form_begin(r, "/apps/feeds/add", "class='sub'");
        H("<label class='field wide'><span>Add feed</span><input name='url' type='url' maxlength='200' placeholder='https://example.org/apps/index.json' required>"
          "<small>Apps from other feeds are not checked by this project.</small></label>"
          "<label class='field'><span>Name</span><input name='name' maxlength='%d' pattern='[A-Za-z0-9._\\-]*'>"
          "<small>Optional. Letters, digits, . - and _. Without one, the feed is called by its host.</small></label>", T48_FEED_NAME);
        H("<div class='actions'><button class='primary' type='submit'>Add feed</button></div></form>");
    } else H("<p class='dim'>%d feeds, the most there can be.</p>", T48_FEEDS);
    H("</div>");
    page_end(r);
}

static void post_app_change(struct req *r)
{
    static char out[8192];
    char id[64], why[200] = "";
    const char *verb = !strcmp(r->path, "/apps/install") ? "install" : !strcmp(r->path, "/apps/update") ? "update" : "remove";
    if (!line(r, "id", id, sizeof id) || !manifest_id_ok(id)) { redirect(r, "/apps"); return; }
    /* Install from a feed other than the first that has it, by name; t48-app refuses a name it does not know */
    char from[64] = "";
    if (strcmp(verb, "install") || !line(r, "from", from, sizeof from)) from[0] = 0;
    int st = app_command_from(verb, id, from[0] ? from : NULL, out, sizeof out, 180000);
    for (char *p = out; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : NULL)
        if (!strncmp(p, "error ", 6)) snprintf(why, sizeof why, "%.*s", (int)strcspn(p + 6, "\n"), p + 6);
    logmsg("app %s %s: %s", verb, id, st == 0 ? "done" : "failed");
    if (st == 0) flash(r, 0, "%s %s.", id, !strcmp(verb, "remove") ? "removed" : !strcmp(verb, "update") ? "updated" : "installed");
    else flash(r, 1, "%s not %s: %s.", id, !strcmp(verb, "remove") ? "removed" : !strcmp(verb, "update") ? "updated" : "installed",
               why[0] ? why : "installer did not finish");
    redirect(r, "/apps");
}

/* t48-app updates each app the feed has newer, one after another, and stops at the first that fails */
static void post_app_update_all(struct req *r)
{
    static char out[8192];
    char why[200] = "";
    int done = 0;
    int st = app_command("update", NULL, out, sizeof out, 240000);   /* under browsers' own timeouts */
    for (char *p = out; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : NULL) {
        done += !strncmp(p, "done ", 5);
        /* the app that failed, and why, in t48-app's own words: "t48-app: demo: checksum mismatch" */
        if (!strncmp(p, "t48-app: ", 9)) snprintf(why, sizeof why, "%.*s", (int)strcspn(p + 9, "\n"), p + 9);
        else if (!why[0] && !strncmp(p, "error ", 6)) snprintf(why, sizeof why, "%.*s", (int)strcspn(p + 6, "\n"), p + 6);
    }
    logmsg("app update all: %d updated, %s", done, st == 0 ? "done" : "failed");
    if (st != 0) flash(r, 1, "%d updated, then stopped: %s.", done, why[0] ? why : "installer did not finish");
    else if (!done) flash(r, 0, "No updates.");
    else flash(r, 0, "%d app%s updated.", done, done == 1 ? "" : "s");
    redirect(r, "/apps");
}

static void post_app_settings(struct req *r)
{
    char id[64], file[80], name[64], v[201];
    int bad = 0;
    scan_apps();
    const struct manifest *m = line(r, "id", id, sizeof id) ? installed(id) : NULL;
    if (!m) { redirect(r, "/apps"); return; }
    snprintf(file, sizeof file, "apps/%s", m->id);
    if (!strcmp(form(r, "defaults"), "yes")) {
        char path[400];
        snprintf(path, sizeof path, "%s/apps/%s.conf", opt.config, m->id);
        unlink(path);
        flash(r, 0, "%s reset to defaults.", m->name);
        redirect(r, "/apps");
        return;
    }
    for (int k = 0; k < m->nsettings; k++) {
        char key[48];
        const char *type = m->setting_type[k];
        snprintf(key, sizeof key, "%.*s", (int)strcspn(m->settings[k], "="), m->settings[k]);
        snprintf(name, sizeof name, "s_%s", key);
        if (!strcmp(type, "bool")) { bad |= cfg_set(file, key, !strcmp(form(r, name), "true") ? "true" : "false") < 0; continue; }
        if (!strcmp(type, "password")) {
            const char *pw = form(r, name);
            if (pw[0]) bad |= strlen(pw) > 200 || cfg_set(file, key, pw) < 0;
            continue;
        }
        if (!line(r, name, v, sizeof v)) { bad = 1; continue; }
        bad |= cfg_set(file, key, v) < 0;
    }
    if (bad) flash(r, 1, "Some %s settings not saved: too long, or invalid characters.", m->name);
    else flash(r, 0, "%s settings saved.", m->name);
    redirect(r, "/apps");
}

/* why a feed's name was refused (shell/manifest.c checks it, for the phone too) */
static const char *rename_why(int e)
{
    return e == EEXIST ? "another feed has that name" : e == EINVAL ? "the name must be letters, digits, . - and _, up to 24, and not Official" : strerror(e);
}

/* a feed added at the end of the list, or one taken out (shell/manifest.c does both, for the phone too) */
static void post_feed_add(struct req *r)
{
    char u[256], name[64];
    int long_name = !line(r, "name", name, sizeof name);
    if (long_name || (name[0] && !feeds_name_ok(name))) {   /* checked first, so nothing is added half way */
        flash(r, 1, "Not added: %s.", rename_why(EINVAL));
        redirect(r, "/apps");
        return;
    }
    if (!line(r, "url", u, sizeof u) || feeds_add(u) < 0) {
        int e = errno;
        if (e == EEXIST) flash(r, 1, "Not added: already in the list.");
        else if (e == ENOSPC) flash(r, 1, "Not added: %d feeds, the most there can be.", T48_FEEDS);
        else if (e == EINVAL || !u[0]) flash(r, 1, "Not added: the feed URL must start with https://");
        else flash(r, 1, "Not added: %s.", strerror(e));
    } else if (name[0] && feeds_rename(u, name) < 0) {
        int e = errno;
        logmsg("feed added");
        flash(r, 1, "Feed added, but not named: %s.", rename_why(e));
    } else {
        logmsg("feed added");
        flash(r, 0, "Feed added.");
    }
    redirect(r, "/apps");
}

/* a feed named, or its name taken away (empty), by its URL */
static void post_feed_name(struct req *r)
{
    char u[256], name[64];
    if (!line(r, "url", u, sizeof u)) u[0] = 0;
    if (!line(r, "name", name, sizeof name)) { flash(r, 1, "Not renamed: %s.", rename_why(EINVAL)); redirect(r, "/apps"); return; }
    if (feeds_rename(u, name) < 0) {
        int e = errno;
        if (e == ENOENT) flash(r, 1, "Not renamed: not an added feed.");
        else flash(r, 1, "Not renamed: %s.", rename_why(e));
    } else {
        logmsg("feed renamed");
        flash(r, 0, "%s", name[0] ? "Feed renamed." : "Feed name taken away.");
    }
    redirect(r, "/apps");
}

static void post_feed_remove(struct req *r)
{
    char u[256];
    if (!line(r, "url", u, sizeof u) || feeds_remove(u) < 0) flash(r, 1, "Not removed: not an added feed.");
    else {
        logmsg("feed removed");
        flash(r, 0, "Feed removed.");
    }
    redirect(r, "/apps");
}

/* ---------- access: SSH and its keys (docs/access.md), and this page itself ---------- */

struct key { char type[40], *blob, comment[84], *line; };

static void keys_path(char *out, size_t n) { snprintf(out, n, "%s/ssh/authorized_keys", wopt.keep); }

/* the type, the key and the name of one line; 0 if it is not a key, or has options in front */
static int key_parse(char *l, struct key *k)
{
    static const char *const types[] = {"ssh-ed25519", "ssh-rsa", "ecdsa-sha2-nistp256", "ecdsa-sha2-nistp384", "ecdsa-sha2-nistp521",
                                        "sk-ssh-ed25519@openssh.com", "sk-ecdsa-sha2-nistp256@openssh.com"};
    while (*l == ' ' || *l == '\t') l++;
    size_t tl = strcspn(l, " \t"), ok = 0;
    for (unsigned i = 0; i < sizeof types / sizeof types[0]; i++) ok |= strlen(types[i]) == tl && !strncmp(l, types[i], tl);
    if (!ok || !l[tl]) return 0;
    snprintf(k->type, sizeof k->type, "%.*s", (int)tl, l);
    char *b = l + tl;
    while (*b == ' ' || *b == '\t') b++;
    size_t bl = strspn(b, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=");
    if (bl < 60 || bl > 1500 || strncmp(b, "AAAA", 4) || (b[bl] && b[bl] != ' ' && b[bl] != '\t')) return 0;
    char *c = b + bl;
    if (*c) *c++ = 0;
    while (*c == ' ' || *c == '\t') c++;
    snprintf(k->comment, sizeof k->comment, "%.80s", c);
    for (size_t l = strlen(k->comment); l && (k->comment[l - 1] == ' ' || k->comment[l - 1] == '\t');) k->comment[--l] = 0;
    for (char *p = k->comment; *p; p++) if ((unsigned char)*p < 32 || (unsigned char)*p > 126) *p = '?';
    k->blob = b;
    return 1;
}

static int keys_load(struct key *k, int max, char **text)
{
    char path[300];
    int n = 0;
    keys_path(path, sizeof path);
    *text = load_file(path, 64 * 1024);
    for (char *p = *text; p && *p && n < max;) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        p[strcspn(p, "\r")] = 0;
        if (key_parse(p, &k[n])) n++;
        p = nl ? nl + 1 : NULL;
    }
    return n;
}

static int keys_save(const struct key *k, int n)
{
    char path[300], dir[300], *t = malloc((size_t)n * 1700 + 1);
    size_t o = 0;
    if (!t) return -1;
    t[0] = 0;
    for (int i = 0; i < n; i++) o += (size_t)sprintf(t + o, "%s %s%s%s\n", k[i].type, k[i].blob, k[i].comment[0] ? " " : "", k[i].comment);
    mkdir(wopt.keep, 0700);
    snprintf(dir, sizeof dir, "%s/ssh", wopt.keep);
    mkdir(dir, 0700);
    keys_path(path, sizeof path);
    int r = save_file(path, t, 0600);
    free(t);
    return r;
}

static int keys_count(void)
{
    struct key k[MAX_KEYS];
    char *text;
    int n = keys_load(k, MAX_KEYS, &text);
    free(text);
    return n;
}

/* what t48-access last said: one value from its status file */
static const char *access_status(const char *key, const char *def)
{
    static char v[2][120];
    static int at;
    char path[300], *out = v[at = !at];
    size_t kl = strlen(key);
    snprintf(out, sizeof v[0], "%s", def);
    snprintf(path, sizeof path, "%s/status", opt.access);
    char *t = load_file(path, 4096);
    for (char *p = t; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : NULL)
        if (!strncmp(p, key, kl) && p[kl] == '=') { snprintf(out, sizeof v[0], "%.*s", (int)strcspn(p + kl + 1, "\r\n"), p + kl + 1); break; }
    free(t);
    return out;
}

/* SSH takes logins: turned on by the owner, or a development build, where it always is */
static int ssh_is_on(void)
{
    return !strcmp(access_status("dev", "no"), "yes") || !strcmp(val("access", "ssh", "off"), "on");
}

/* ---------- HTTPS (issue #112, docs/web.md#https) ---------- */

/* the certificate, as on the phone's Access, HTTPS page: then the ACME directory, an upload while ACME is off, and Remove */
static void https_card(struct req *r)
{
    const struct webcert *w = web_cert();
    char acme[WEBCERT_URL_MAX + 1], exp[80];
    long long now = webcert_now();
    int busy = web_acme_busy();
    snprintf(acme, sizeof acme, "%s", val("access", "acme", ""));
    webcert_expiry_text(w, now, exp, sizeof exp);
    int expired = w->have && !webcert_in_date(w, now), soon = webcert_soon(w, now);
    const char *st = web_https_state();
    int on = !strcmp(st, "on");
    H("<div class='card' id='https'><div class='apphead'><h2>HTTPS</h2><span class='pill %r'>%r</span></div>",
      !w->have ? "" : !on || expired ? "bad" : w->mldsa ? "good" : "warn", !w->have ? "Off" : on ? "On" : "Not served");
    if (!w->have) H("<p class='dim'>No certificate: plain HTTP.</p>");
    else if (!strcmp(st, "broken")) H("<p class='flash bad'>Not served: the certificate or its key is unusable. Remove it.</p>");
    else if (!strcmp(st, "seed")) H("<p class='flash bad'>Not served: random seed not saved yet.</p>");
    else {
        H("<dl class='facts'><dt>Names</dt><dd>%s</dd>", w->leaf.names[0] ? w->leaf.names : w->leaf.subject);
        H("<dt>Key</dt><dd>%r%s%r</dd>", w->mldsa ? "" : "<span class='pill warn'>", w->key_text, w->mldsa ? "" : "</span>");
        H("<dt>Issued by</dt><dd>%s</dd>", w->leaf.issuer);
        H("<dt>Expires</dt><dd>%r%s%r</dd>", expired ? "<span class='pill bad'>" : soon ? "<span class='pill warn'>" : "", exp,
          expired || soon ? "</span>" : "");
        H("<dt>From</dt><dd>%s</dd></dl>", !strcmp(w->source, "acme") ? "ACME" : !strcmp(w->source, "upload") ? "Uploaded" : "Unknown");
    }
    if (acme[0] && busy) H("<p class='dim'>Requesting a certificate.</p>");
    else if (acme[0] && w->fails && w->error[0]) H("<p class='flash bad'>%s failed: %s.</p>", w->have ? "Renewal" : "Request", w->error);
    form_begin(r, "/access/acme", "class='sub'");
    field("ACME directory", "acme", acme, "type='url' inputmode='url' spellcheck='false' autocapitalize='none' placeholder='https://ca.example.com/acme/directory'",
          "Empty: off. The CA's root goes under Accounts, Advanced.");
    H("<div class='actions'><button type='submit'>Save</button></div></form>");
    if (!acme[0]) {
        form_begin(r, "/access/https-upload", "enctype='multipart/form-data' class='sub'");
        H("<label class='field'><span>Certificate chain</span><input type='file' name='chain' accept='.pem,.crt,application/x-pem-file' required>"
          "<small>PEM, the certificate first</small></label>"
          "<label class='field'><span>Private key</span><input type='file' name='key' accept='.pem,.key,application/x-pem-file' required>"
          "<small>PEM, no passphrase</small></label>"
          "<div class='actions'><button class='primary' type='submit'>Upload</button>%r</div></form>",
          r->c.ssl ? "" : "<small class='dim'>Sent unencrypted. Prefer ACME.</small>");
    }
    if (w->have) {
        form_begin(r, "/access/https-remove", "class='danger'");
        sure_box();
        H("<button type='submit' class='bad'>Remove certificate</button></form>");
    }
    H("</div>");
}

static void post_acme(struct req *r)
{
    char url[WEBCERT_URL_MAX + 2];
    if (!line(r, "acme", url, sizeof url) || (url[0] && !webcert_url_ok(url))) {
        flash(r, 1, "Not saved: the ACME directory must be an https:// URL.");
    } else if (!strcmp(url, val("access", "acme", ""))) {
        flash(r, 0, "No change.");
    } else {
        set("access", "acme", url);
        logmsg("ACME directory %s", url[0] ? "set" : "cleared");
        flash(r, 0, url[0] ? "ACME directory saved. Requesting a certificate." : "ACME off. The certificate stays until removed or expired.");
    }
    redirect(r, "/access#https");
}

static void post_https_upload(struct req *r)
{
    size_t cl = 0, kl = 0;
    const char *chain = form_bytes(r, "chain", &cl), *key = form_bytes(r, "key", &kl), *why = NULL;
    if (val("access", "acme", "")[0]) flash(r, 1, "Not installed: clear the ACME directory first.");
    else if ((web_acme_stop(), tls_upload(opt.https, chain, chain ? cl : 0, key, key ? kl : 0, &why)) < 0) flash(r, 1, "Not installed: %s.", why);
    else {
        web_cert_reload();
        const struct webcert *w = web_cert();
        logmsg("https: certificate uploaded: %s, %s", w->leaf.names, w->key_text);
        flash(r, 0, "Certificate installed: %s.", w->key_text);
    }
    redirect(r, "/access#https");
}

static void post_https_remove(struct req *r)
{
    if (!sure(r)) { flash(r, 1, UNSURE); redirect(r, "/access#https"); return; }
    if (webcert_remove(opt.https) < 0) { flash(r, 1, "No certificate."); redirect(r, "/access#https"); return; }
    logmsg("https: certificate removed");
    web_cert_reload();
    /* over HTTPS the browser is about to lose the page, and its cookie was for HTTPS only */
    if (r->c.ssl) redirect_plain(r, "/?e=plain");
    else {
        flash(r, 0, val("access", "acme", "")[0] ? "Certificate removed. Requesting a new one." : "Certificate removed.");
        redirect(r, "/access#https");
    }
}

static void page_access(struct req *r)
{
    struct key k[MAX_KEYS];
    char *text;
    int n = keys_load(k, MAX_KEYS, &text);
    int dev = !strcmp(access_status("dev", "no"), "yes");
    int on = ssh_is_on();
    char host[64];
    snprintf(host, sizeof host, "%s", web_url()[0] ? web_url() + 7 : "the-phone");
    host[strcspn(host, ":/")] = 0;

    page_begin(r, "Access", "/access");
    H("<div class='card'><div class='apphead'><h2>SSH</h2><span class='pill %r'>%r</span></div>", on ? "good" : "", on ? "On" : "Off");
    H("<p class='dim'>Root shell. Key login only.</p>");
    if (dev) H("<p class='note'>Development build: SSH always on, built-in keys accepted.</p>");
    if (on) H("<p><span class='mono'>ssh root@%s</span></p>", host);
    H("<p class='dim small'>Host key <span class='mono'>%s</span></p>", access_status("host_key", "unknown until SSH has run"));
    if (!dev) {
        form_begin(r, "/access/ssh", NULL);
        H("<input type='hidden' name='to' value='%r'><div class='actions'><button type='submit' class='%r'>Turn %r</button></div></form>",
          on ? "off" : "on", on ? "" : "primary", on ? "off" : "on");
    }
    H("</div>");

    H("<div class='card'><h2>Keys</h2>");
    if (!n) H("<p class='dim'>None</p>");
    else H("<table class='list'><tbody>");
    for (int i = 0; i < n; i++) {
        H("<tr><td><span class='mono'>%s</span></td><td>%s<br><span class='dim mono small'>...%s</span></td><td class='acts'>", k[i].type,
          k[i].comment[0] ? k[i].comment : "Unnamed", k[i].blob + (strlen(k[i].blob) > 16 ? strlen(k[i].blob) - 16 : 0));
        form_begin(r, "/access/key-remove", "class='inline'");
        H("<input type='hidden' name='key' value='%s'><button type='submit' class='small bad' data-ask='Remove this key?'>Remove</button></form></td></tr>", k[i].blob);
    }
    if (n) H("</tbody></table>");
    form_begin(r, "/access/key-add", "class='sub'");
    H("<label class='field wide'><span>Add key</span><textarea name='keys' rows='4' spellcheck='false' autocapitalize='none' "
      "placeholder='ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAA... you@computer' required></textarea>"
      "<small>Public keys, one per line, as in <span class='mono'>~/.ssh/id_ed25519.pub</span></small></label>"
      "<div class='actions'><button class='primary' type='submit'>Add key</button></div></form>");
    if (n) {
        form_begin(r, "/access/keys-forget", "class='danger'");
        sure_box();
        H("<button type='submit' class='bad'>%r</button></form>", dev ? "Remove added keys" : "Remove all keys");
    }
    H("</div>");
    free(text);

    https_card(r);

    H("<div class='card'><h2>Web setup</h2><p>%d browser%r paired. <span class='dim'>Pairing ends after 12 idle hours, a phone restart, or turning this off.</span></p>",
      sessions_count(), sessions_count() == 1 ? "" : "s");
    if (sessions_count() > 1) {
        form_begin(r, "/access/browsers", NULL);
        H("<div class='actions'><button type='submit'>Sign out other browsers</button></div></form>");
    }
    form_begin(r, "/access/web-off", "class='danger'");
    sure_box();
    H("<button type='submit' class='bad'>Turn off web setup</button><small class='dim'> Back on only at the phone: Settings, Access</small></form></div>");
    page_end(r);
}

static void post_access_ssh(struct req *r)
{
    int on = !strcmp(form(r, "to"), "on");
    cfg_set("access", "ssh", on ? "on" : "off");
    logmsg("SSH turned %s", on ? "on" : "off");
    run_apply("access", 8000, 0);
    flash(r, 0, on ? "SSH on." : "SSH off. Open sessions closed.");
    redirect(r, "/access");
}

static void post_key_add(struct req *r)
{
    struct key k[MAX_KEYS];
    char *text, *add = strdup(form(r, "keys"));
    int n = keys_load(k, MAX_KEYS, &text), added = 0, refused = 0;
    for (char *p = add; p && *p;) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        p[strcspn(p, "\r")] = 0;
        while (*p == ' ' || *p == '\t') p++;
        if (*p && *p != '#') {
            int dup = 0;
            if (n >= MAX_KEYS || !key_parse(p, &k[n])) refused++;
            else {
                for (int i = 0; i < n; i++) dup |= !strcmp(k[i].blob, k[n].blob);
                if (!dup) { n++; added++; }
            }
        }
        p = nl ? nl + 1 : NULL;
    }
    if (added && keys_save(k, n) < 0) flash(r, 1, "Not added: %s.", strerror(errno));
    else if (refused) flash(r, 1, "%d key%s added, %d line%s refused. A key is one line: type, key, optional name. Limit %d keys.",
                            added, added == 1 ? "" : "s", refused, refused == 1 ? "" : "s", MAX_KEYS);
    else if (!added) flash(r, 1, "Key already added.");
    else flash(r, 0, "%d key%s added.%s", added, added == 1 ? "" : "s", ssh_is_on() ? "" : " SSH is off.");
    if (added) { logmsg("%d SSH key%s added", added, added == 1 ? "" : "s"); run_apply("access-status", 4000, 0); }
    free(text);
    free(add);
    redirect(r, "/access");
}

static void post_key_remove(struct req *r)
{
    struct key k[MAX_KEYS];
    char *text;
    int n = keys_load(k, MAX_KEYS, &text), at = -1;
    for (int i = 0; i < n; i++) if (!strcmp(k[i].blob, form(r, "key"))) at = i;
    if (at < 0) flash(r, 1, "Key not found.");
    else {
        memmove(k + at, k + at + 1, sizeof k[0] * (size_t)(n - at - 1));
        if (keys_save(k, n - 1) < 0) flash(r, 1, "Not removed: %s.", strerror(errno));
        else { flash(r, 0, "Key removed. Open sessions stay open."); logmsg("an SSH key removed"); run_apply("access-status", 4000, 0); }
    }
    free(text);
    redirect(r, "/access");
}

static void post_keys_forget(struct req *r)
{
    if (!sure(r)) flash(r, 1, UNSURE);
    else {
        /* t48-access empties the list too, and puts a development build's own keys back */
        keys_save(NULL, 0);
        logmsg("SSH keys forgotten");
        run_apply("access-forget-keys", 4000, 0);
        flash(r, 0, "Keys removed.");
    }
    redirect(r, "/access");
}

static void post_browsers(struct req *r)
{
    sessions_forget_others(r->s);
    flash(r, 0, "Other browsers signed out.");
    redirect(r, "/access");
}

static void post_web_off(struct req *r)
{
    if (!sure(r)) { flash(r, 1, UNSURE); redirect(r, "/access"); return; }
    cfg_set("access", "web", "off");
    logmsg("turned off from the page itself");
    run_apply("access", 0, 1);
    page_reset();
    H("<!doctype html><html lang='en' data-theme='%s'><meta charset='utf-8'><meta name='viewport' content='width=device-width, initial-scale=1'><title>T48S</title>"
      "<link rel='stylesheet' href='/style.css'><main class='lone'><div class='card'><h1>Web setup is off</h1>"
      "<p>Turn it on at the phone: Settings, Access.</p></div></main></html>", web_theme());
    send_page(r, 200);
    web_stop_soon();
}

/* ---------- backup and restore ---------- */

#define BACKUP_FIRST "# T48S settings backup, format 1"
static const char *const backup_files[] = {"sip", "sip2", "sip3", "sip4", "sip5", "sip6", "sip7", "sip8", "sip9", "sip10", "sip11", "sip12",
                                           "sip13", "sip14", "sip15", "sip16", "phone", "network", "system", "audio", "screen", "feed"};
#define NBACKUP ((int)(sizeof backup_files / sizeof backup_files[0]))

/* is this key of this file a password: by its name, or because the app's manifest says so */
static int secret_key(const char *file, const char *key)
{
    if (cfg_secret(key)) return 1;
    const struct manifest *m = !strncmp(file, "apps/", 5) ? installed(file + 5) : NULL;
    for (int k = 0; m && k < m->nsettings; k++)
        if (!strcmp(m->setting_type[k], "password") && !strncmp(m->settings[k], key, strlen(key)) && m->settings[k][strlen(key)] == '=') return 1;
    return 0;
}

static void backup_section(const char *file, int passwords)
{
    /* an app that is not installed has no manifest to say which of its settings
     * are passwords: without passwords, none of them go in the file */
    if (!passwords && !strncmp(file, "apps/", 5) && !installed(file + 5)) return;
    char *t = cfg_load_text(file);
    if (!t) return;
    H("[config %r]\n", file);
    for (char *p = t; *p;) {
        size_t len = strcspn(p, "\n");
        char key[80], *eq = memchr(p, '=', len);
        snprintf(key, sizeof key, "%.*s", eq ? (int)(eq - p) : 0, p);
        if (len && p[0] != '[' && (passwords || p[0] == '#' || !eq || !secret_key(file, key))) { raw(p, len); raw("\n", 1); }
        p += len + (p[len] == '\n');
    }
    free(t);
}

static int has_app_confs(char names[][80], int max)
{
    char dir[300];
    int n = 0;
    snprintf(dir, sizeof dir, "%s/apps", opt.config);
    DIR *d = opendir(dir);
    struct dirent *de;
    while (d && (de = readdir(d)) && n < max) {
        size_t l = strlen(de->d_name);
        if (l < 6 || l > 60 || strcmp(de->d_name + l - 5, ".conf")) continue;
        snprintf(names[n], 80, "apps/%.*s", (int)(l - 5), de->d_name);
        if (manifest_id_ok(names[n] + 5)) n++;
    }
    if (d) closedir(d);
    return n;
}

static void page_backup(struct req *r)
{
    page_begin(r, "Backup", "/backup");
    H("<div class='card'><h2>Download</h2><p class='dim'>Settings and contacts, as one text file. Not SSH keys, access switches, calls or apps.</p>");
    form_begin(r, "/backup/download", NULL);
    H("<label class='check'><input type='checkbox' name='passwords' value='yes'> Include passwords</label>"
      "<div class='actions'><button class='primary' type='submit'>Download</button></div></form></div>");
    H("<div class='card'><h2>Restore</h2><p class='dim'>Replaces each section the file contains. Passwords missing from the file are kept.</p>");
    form_begin(r, "/backup/restore", "enctype='multipart/form-data'");
    H("<label class='field'><span>Backup file</span><input type='file' name='file' accept='.txt,.t48backup,text/plain' required></label>");
    H("<div class='actions'>");
    sure_box();
    H("<button type='submit' class='bad'>Restore</button></div></form></div>");
    page_end(r);
}

static void post_backup_download(struct req *r)
{
    char names[32][80], when[40], file[80], path[300];
    int passwords = !strcmp(form(r, "passwords"), "yes");
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(when, sizeof when, "%Y-%m-%d %H:%M UTC", &tm);
    scan_apps();
    page_reset();
    H("%r\n# made: %r\n# passwords: %r\n", BACKUP_FIRST, when, passwords ? "included" : "left out");
    if (passwords) H("# SENSITIVE: contains passwords\n");
    for (int i = 0; i < NBACKUP; i++) backup_section(backup_files[i], passwords);
    int n = has_app_confs(names, 32);
    for (int i = 0; i < n; i++) backup_section(names[i], passwords);
    contacts_path(path, sizeof path);
    char *c = load_file(path, 64 * 1024);
    if (c) {
        H("[contacts]\n");
        for (char *p = c; *p;) {
            size_t len = strcspn(p, "\n");
            if (len && p[0] != '[') { raw(p, len); raw("\n", 1); }
            p += len + (p[len] == '\n');
        }
        free(c);
    }
    H("[end]\n");
    strftime(when, sizeof when, "%Y%m%d", &tm);
    snprintf(file, sizeof file, "t48s-settings-%s%s.txt", when, passwords ? "-SENSITIVE-with-passwords" : "");
    logmsg("backup downloaded, passwords %s", passwords ? "included" : "left out");
    send_file(r, "text/plain; charset=utf-8", file);
}

struct section { char name[80]; char *text; size_t len; };

static int backup_name_ok(const char *name)
{
    if (!strcmp(name, "contacts")) return 1;
    if (strncmp(name, "config ", 7)) return 0;
    name += 7;
    for (int i = 0; i < NBACKUP; i++) if (!strcmp(name, backup_files[i])) return 1;
    return !strncmp(name, "apps/", 5) && strlen(name) < 70 && manifest_id_ok(name + 5);
}

/* a line a settings file may hold: a comment, nothing, or key=value with a plain key */
static int setting_line_ok(const char *l)
{
    if (!l[0] || l[0] == '#') return 1;
    const char *eq = strchr(l, '=');
    if (!eq || eq == l) return 0;
    for (const char *p = l; p < eq; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("-._", *p))) return 0;
    return 1;
}

static void post_backup_restore(struct req *r)
{
    static struct section s[64];
    char *text = strdup(form(r, "file")), why[160] = "";
    int ns = 0, cur = -1, ended = 0, ln = 0, restored = 0, sip = 0, net = 0;
    if (!sure(r)) { flash(r, 1, UNSURE); goto out; }
    if (!text || strncmp(text, BACKUP_FIRST, strlen(BACKUP_FIRST))) { flash(r, 1, "Not restored: not a T48S backup file."); goto out; }
    scan_apps();
    /* read all of it and check all of it before anything on the phone is touched */
    for (char *p = text; p && *p && !why[0];) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        p[strcspn(p, "\r")] = 0;
        ln++;
        for (char *q = p; *q; q++) if ((unsigned char)*q < 32 || *q == 127) snprintf(why, sizeof why, "line %d is not text", ln);
        if (ended && p[0]) snprintf(why, sizeof why, "data after [end]");
        else if (!strcmp(p, "[end]")) ended = 1;
        else if (p[0] == '[') {
            size_t l = strlen(p);
            if (l < 3 || p[l - 1] != ']' || ns >= 64) snprintf(why, sizeof why, "line %d: bad section header", ln);
            else {
                p[l - 1] = 0;
                if (!backup_name_ok(p + 1)) snprintf(why, sizeof why, "line %d: unknown section", ln);
                else {
                    cur = ns++;
                    snprintf(s[cur].name, sizeof s[0].name, "%s", p + 1);
                    s[cur].text = calloc(1, 20000);
                    s[cur].len = 0;
                }
            }
        } else if (cur >= 0 && s[cur].text) {
            int contacts = !strcmp(s[cur].name, "contacts");
            size_t l = strlen(p);
            if (!contacts && !setting_line_ok(p)) snprintf(why, sizeof why, "line %d: not key=value", ln);
            else if (s[cur].len + l + 400 > (contacts ? 20000 : 15000)) snprintf(why, sizeof why, "section %s is too large", s[cur].name);
            else if (l) { memcpy(s[cur].text + s[cur].len, p, l); s[cur].len += l; s[cur].text[s[cur].len++] = '\n'; }
        }
        p = nl ? nl + 1 : NULL;
    }
    if (!why[0] && !ended) snprintf(why, sizeof why, "file is cut short, [end] is missing");
    if (why[0]) { flash(r, 1, "Not restored: %s.", why); goto out; }

    for (int i = 0; i < ns; i++) {
        if (!strcmp(s[i].name, "contacts")) {
            char path[300];
            mkdir(opt.state, 0755);
            contacts_path(path, sizeof path);
            if (save_file(path, s[i].text, 0644) == 0) restored++;
            continue;
        }
        const char *file = s[i].name + 7;
        char *old = cfg_load_text(file);
        /* a password the phone has and the file does not say: kept */
        for (char *p = old; p && *p;) {
            size_t l = strcspn(p, "\n");
            char key[80], line_[600], *eq = memchr(p, '=', l);
            snprintf(key, sizeof key, "%.*s", eq ? (int)(eq - p) : 0, p);
            snprintf(line_, sizeof line_, "\n%s=", key);
            if (eq && p[0] != '#' && secret_key(file, key) && l < 500 && s[i].len + l + 2 < 20000 && strncmp(s[i].text, line_ + 1, strlen(line_ + 1)) && !strstr(s[i].text, line_)) {
                memcpy(s[i].text + s[i].len, p, l);
                s[i].len += l;
                s[i].text[s[i].len++] = '\n';
                s[i].text[s[i].len] = 0;
            }
            p += l + (p[l] == '\n');
        }
        if (!old || strcmp(old, s[i].text)) {
            if (cfg_save_text(file, s[i].text) == 0) restored++;
            sip |= !strncmp(file, "sip", 3);
            net |= !strcmp(file, "network");
        } else restored++;
        free(old);
    }
    logmsg("backup restored: %d parts", restored);
    if (sip) run_apply("sip", 0, 0);
    if (net) run_apply("network", 0, 2);
    flash(r, restored != ns, "Restored %d of %d sections.%s", restored, ns, net ? " Applying network settings." : "");
out:
    for (int i = 0; i < ns; i++) { free(s[i].text); s[i].text = NULL; }
    if (text) memset(text, 0, strlen(text));
    free(text);
    redirect(r, "/backup");
}

/* ---------- update: t48-update does the work (docs/install.md) ---------- */


static int update_command(const char *verb, const char *arg, char *out, size_t n, int wait_ms)
{
    char *argv[] = {(char *)wopt.update, (char *)verb, (char *)arg, NULL};
    return run_program(argv, wait_ms, out, n, 0);
}

/* what "t48-update info" says, NAME=VALUE a line. Asking never goes to the network. */
static void update_read(struct update_info *u)
{
    const struct { const char *name; char *to; size_t n; } f[] = {
        {"installed", u->installed, sizeof u->installed}, {"slot", u->slot, sizeof u->slot}, {"version", u->version, sizeof u->version},
        {"channel", u->channel, sizeof u->channel}, {"latest", u->latest, sizeof u->latest}, {"update", u->update, sizeof u->update},
        {"kernel", u->kernel, sizeof u->kernel}, {"checked", u->checked, sizeof u->checked}, {"state", u->state, sizeof u->state},
        {"message", u->message, sizeof u->message}, {"result", u->result, sizeof u->result}, {"result_time", u->result_time, sizeof u->result_time},
    };
    char out[2048];
    memset(u, 0, sizeof *u);
    update_command("info", NULL, out, sizeof out, 10000);
    for (char *p = out; p && *p;) {
        char *nl = strchr(p, '\n'), *eq;
        if (nl) *nl = 0;
        p[strcspn(p, "\r")] = 0;
        if ((eq = strchr(p, '='))) {
            *eq = 0;
            for (unsigned i = 0; i < sizeof f / sizeof f[0]; i++)
                if (!strcmp(p, f[i].name)) snprintf(f[i].to, f[i].n, "%s", eq + 1);
        }
        p = nl ? nl + 1 : NULL;
    }
    if (!u->version[0]) snprintf(u->version, sizeof u->version, "%s", T48_VERSION);
}

/* "Update available", as the phone's home screen says it; NULL for none */
static const char *update_notice(const struct update_info *u)
{
    if (strcmp(u->installed, "yes") || (strcmp(u->update, "yes") && strcmp(u->kernel, "differs")) || !strcmp(u->state, "restart")) return NULL;
    return !strcmp(u->channel, "stable") ? "Update available" : !strcmp(u->channel, "testing") ? "Testing: update available"
                                                                                               : "Custom: update available";
}

static int update_busy(const struct update_info *u)
{
    return !strcmp(u->state, "checking") || !strcmp(u->state, "downloading") || !strcmp(u->state, "writing");
}

/* A run is started and left to itself, and takes a moment to say that it is
 * running: until what it says has changed, for three seconds at most, the
 * page takes it to be on its first step, which is the check. */
static time_t update_started;
static char update_before[360];

static void update_mark(const struct update_info *u, char *out, size_t n)
{
    snprintf(out, n, "%s|%s|%s", u->state, u->message, u->checked);
}

static int update_pending(const struct update_info *u)
{
    char now[360];
    update_mark(u, now, sizeof now);
    if (strcmp(now, update_before) || time(NULL) - update_started >= 3) update_started = 0;
    return update_started != 0;
}

/* 23 Nov 16:25, from seconds as text; "" if it is not a time */
static const char *update_when(const char *epoch)
{
    static char b[2][32];
    static int at;
    char *o = b[at = !at];
    time_t t = (time_t)atoll(epoch);
    struct tm tm;
    o[0] = 0;
    if (t <= 0) return o;
    localtime_r(&t, &tm);
    strftime(o, sizeof b[0], "%e %b %H:%M", &tm);
    return o + (o[0] == ' ');
}

/* firmware and apps, once a night (issue #80): it finds, and never installs. Its own
 * form, on every phone and while an update runs, as on the phone's screen */
static void daily_form(struct req *r)
{
    H("<div class='card'>");
    form_begin(r, "/update/daily", NULL);
    H("<label class='check'><input type='checkbox' name='daily' value='on'%r> Daily check</label>"
      "<div class='actions'><button type='submit'>Save</button></div></form></div>",
      strcmp(val("update", "daily", "on"), "off") ? " checked" : "");
}

static void page_update(struct req *r)
{
    struct update_info u;
    update_read(&u);
    int inst = !strcmp(u.installed, "yes"), pending = inst && update_pending(&u), busy = inst && (pending || update_busy(&u));
    int restart = !strcmp(u.state, "restart"), offer = !strcmp(u.update, "yes");
    int named = !strcmp(u.channel, "stable") || !strcmp(u.channel, "testing");
    const char *slot = !strcmp(u.slot, "a") ? ", slot A" : !strcmp(u.slot, "b") ? ", slot B" : "";

    use_phone_time();
    page_begin(r, "Update", "/update");
    if (!inst) {
        H("<div class='card'><dl class='facts'><dt>Version</dt><dd>%s</dd></dl><p class='dim'>Not installed</p></div>", u.version);
        daily_form(r);
        page_end(r);
        return;
    }
    /* while something runs the page asks for itself again */
    if (busy) page_refresh(pending ? 1 : 3);

    H("<div class='card'><dl class='facts'><dt>Version</dt><dd>%s%r</dd>", u.version, slot);
    if (busy) H("<dt>Channel</dt><dd>%s</dd>", !strcmp(u.channel, "stable") ? "Stable" : !strcmp(u.channel, "testing") ? "Testing" : u.channel);
    H("<dt>Latest</dt><dd>");
    if (!u.latest[0]) H("Not checked");
    else H("%s%r%s", u.latest, update_when(u.checked)[0] ? ", checked " : "", update_when(u.checked));
    H("</dd>");
    const char *st = pending || !strcmp(u.state, "checking") ? "Checking" : !strcmp(u.state, "downloading") ? "Downloading" :
                     !strcmp(u.state, "writing") ? "Writing" : restart ? "Restart to finish" :
                     !strcmp(u.state, "failed") ? (u.message[0] ? u.message : "Failed") :
                     offer ? "Update available" : !strcmp(u.update, "no") ? "Up to date" : NULL;
    if (st)
        H("<dt>Status</dt><dd><span class='pill %r'>%s</span></dd>",
          busy ? "" : !strcmp(u.state, "failed") ? "bad" : restart || offer ? "warn" : "good", st);
    H("<dt>Last result</dt><dd>%s%r%s</dd></dl>", u.result[0] ? u.result : "None",
      u.result[0] && update_when(u.result_time)[0] ? ", " : "", u.result[0] ? update_when(u.result_time) : "");
    if (!busy) {
        H("<div class='actions'>");
        form_begin(r, "/update/check", "class='inline'");
        H("<button type='submit'%r>Check now</button></form>", offer && !restart ? "" : " class='primary'");
        if (offer && !restart) {
            form_begin(r, "/update/install", "class='inline'");
            H("<button class='primary' type='submit'>Install</button></form>");
        }
        H("</div>");
        if (restart) {
            form_begin(r, "/update/restart", "class='danger'");
            sure_box();
            H("<button type='submit' class='bad'>Restart</button></form>");
        }
        if (!strcmp(u.kernel, "differs")) {
            form_begin(r, "/update/kernel", "class='danger'");
            sure_box();
            H("<button type='submit' class='bad'>Install kernel</button><small class='dim'> A failed kernel needs recovery mode.</small></form>");
        }
    }
    H("</div>");

    if (!busy) {
        H("<div class='card'>");
        form_begin(r, "/update/channel", NULL);
        H("<div class='fields'><label class='field'><span>Channel</span><select name='channel'><option value='stable'%r>Stable</option>"
          "<option value='testing'%r>Testing</option><option value='custom'%r>Custom</option></select></label>",
          !strcmp(u.channel, "stable") ? " selected" : "", !strcmp(u.channel, "testing") ? " selected" : "", named ? "" : " selected");
        field("Custom URL", "url", named ? "" : u.channel, "type='url' autocapitalize='none' spellcheck='false' placeholder='https://'", NULL);
        H("</div><div class='actions'><button type='submit'>Save</button></div></form></div>");
    }
    daily_form(r);
    page_end(r);
}

/* check, install and kernel take from seconds to minutes: started, left to
 * themselves, and watched by the page through "info" */
static void post_update_start(struct req *r)
{
    const char *verb = strrchr(r->path, '/') + 1;
    struct update_info u;
    update_read(&u);
    if (strcmp(u.installed, "yes")) flash(r, 1, "Not installed.");
    else if (update_busy(&u) || update_pending(&u)) flash(r, 1, "Update already running.");
    else if (!strcmp(verb, "kernel") && !sure(r)) flash(r, 1, UNSURE);
    else if (!strcmp(verb, "kernel") && strcmp(u.kernel, "differs")) flash(r, 1, "No kernel to install.");
    else if (!strcmp(verb, "install") && strcmp(u.update, "yes")) flash(r, 1, "No update to install.");
    else {
        char *argv[] = {(char *)wopt.update, (char *)verb, NULL};
        update_mark(&u, update_before, sizeof update_before);
        if (run_program(argv, 0, NULL, 0, 0) < 0) flash(r, 1, "Not started: %s.", strerror(errno));
        else { update_started = time(NULL); logmsg("update %s started", verb); }
    }
    redirect(r, "/update");
}

static void post_update_channel(struct req *r)
{
    char to[201], out[400];
    struct update_info u;
    int custom = !strcmp(form(r, "channel"), "custom");
    if (!line(r, custom ? "url" : "channel", to, sizeof to) ||
        (custom ? (strncmp(to, "https://", 8) && strncmp(to, "http://", 7)) || strchr(to, ' ') : strcmp(to, "stable") && strcmp(to, "testing"))) {
        flash(r, 1, "Not saved: a custom channel is an https:// or http:// URL.");
        redirect(r, "/update");
        return;
    }
    update_read(&u);
    if (update_busy(&u) || update_pending(&u)) { flash(r, 1, "Update already running."); redirect(r, "/update"); return; }
    /* the same channel again: nothing for the updater, and what the last check found stays */
    if (!strcmp(to, u.channel)) flash(r, 0, "Saved.");
    /* the updater has the last word on what a channel may be, and says why not */
    else if (update_command("channel", to, out, sizeof out, 10000) != 0) {
        out[strcspn(out, "\r\n")] = 0;
        flash(r, 1, "Not saved: %s.", out[0] ? out : "updater did not finish");
    } else flash(r, 0, "Channel saved.");
    redirect(r, "/update");
}

static void post_update_daily(struct req *r)
{
    if (cfg_set("update", "daily", !strcmp(form(r, "daily"), "on") ? "on" : "off") < 0) flash(r, 1, "Not saved: %s.", strerror(errno));
    else flash(r, 0, "Saved.");
    redirect(r, "/update");
}

static void post_update_restart(struct req *r)
{
    struct update_info u;
    update_read(&u);
    if (!sure(r)) flash(r, 1, UNSURE);
    else if (strcmp(u.state, "restart")) flash(r, 1, "No update to restart for.");
    else {
        char *argv[] = {(char *)wopt.restart, NULL};
        logmsg("restart for the update");
        /* in a second, so that this answer gets back to the browser first */
        run_program(argv, 0, NULL, 0, 1);
        flash(r, 0, "Restarting.");
    }
    redirect(r, "/update");
}

/* ---------- which address is which page ---------- */

const struct route routes[] = {
    {"GET", "/", page_overview},
    {"GET", "/accounts", page_accounts},
    {"POST", "/accounts/save", post_account_save},
    {"POST", "/accounts/remove", post_account_remove},
    {"POST", "/accounts/default", post_account_default},
    {"POST", "/accounts/advanced", post_account_advanced},
    {"POST", "/accounts/block", post_account_block},
    {"POST", "/accounts/cert", post_account_cert},
    {"POST", "/accounts/cert-remove", post_account_cert_remove},
    {"POST", "/accounts/keys-forget", post_e2e_forget},
    {"POST", "/accounts/keys-forget-all", post_e2e_forget_all},
    {"POST", "/accounts/ringtone", post_account_ringtone},
    {"POST", "/accounts/dnd", post_dnd},
    {"POST", "/accounts/ringtone-remove", post_account_ringtone_remove},
    {"GET", "/network", page_network},
    {"POST", "/network", post_network},
    {"GET", "/time", page_time},
    {"POST", "/time", post_time},
    {"GET", "/sound", page_sound},
    {"POST", "/sound", post_sound},
    {"POST", "/screen", post_screen},
    {"POST", "/theme", post_theme},
    {"GET", "/contacts", page_contacts},
    {"POST", "/contacts/save", post_contact_save},
    {"POST", "/contacts/delete", post_contact_delete},
    {"POST", "/contacts/import", post_contacts_import},
    {"GET", "/contacts/export.csv", get_contacts_csv},
    {"GET", "/contacts/export.vcf", get_contacts_vcf},
    {"GET", "/history", page_history},
    {"POST", "/history/clear", post_history_clear},
    {"GET", "/apps", page_apps},
    {"POST", "/apps/install", post_app_change},
    {"POST", "/apps/update", post_app_change},
    {"POST", "/apps/remove", post_app_change},
    {"POST", "/apps/update-all", post_app_update_all},
    {"POST", "/apps/settings", post_app_settings},
    {"GET", "/apps/file", get_app_file},
    {"POST", "/apps/file", post_app_file},
    {"POST", "/apps/feeds/add", post_feed_add},
    {"POST", "/apps/feeds/remove", post_feed_remove},
    {"POST", "/apps/feeds/name", post_feed_name},
    {"GET", "/access", page_access},
    {"POST", "/access/ssh", post_access_ssh},
    {"POST", "/access/key-add", post_key_add},
    {"POST", "/access/key-remove", post_key_remove},
    {"POST", "/access/keys-forget", post_keys_forget},
    {"POST", "/access/browsers", post_browsers},
    {"POST", "/access/web-off", post_web_off},
    {"POST", "/access/acme", post_acme},
    {"POST", "/access/https-upload", post_https_upload},
    {"POST", "/access/https-remove", post_https_remove},
    {"GET", "/backup", page_backup},
    {"POST", "/backup/download", post_backup_download},
    {"POST", "/backup/restore", post_backup_restore},
    {"GET", "/update", page_update},
    {"POST", "/update/check", post_update_start},
    {"POST", "/update/install", post_update_start},
    {"POST", "/update/kernel", post_update_start},
    {"POST", "/update/channel", post_update_channel},
    {"POST", "/update/daily", post_update_daily},
    {"POST", "/update/restart", post_update_restart},
    {NULL, NULL, NULL},
};
