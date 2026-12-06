// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * t48-shell: the phone (issue #26). The dialler, the call screens, call
 * history, and what the hook, Speakerphone, Headset, Mute, Hold, Redial,
 * Transfer and Volume keys do. See docs/phone.md.
 *
 * The call itself lives in baresip and the sound in the audio service; this
 * file is the glue and the face. It tells baresip what to do over sipc.c,
 * tells the audio service where the sound goes over audioc.c, and follows
 * baresip's events.
 *
 * Issue #27 added the rest of a desk phone: a second call (one that is
 * waiting, or one on hold while the owner talks to the other), asking first
 * before a transfer, do not disturb, the message lamp, and names from the
 * contact list (contacts.c). Issue #36 added several accounts: which one a
 * call goes out from, which one was called, and each one's registration.
 * Issue #77 added each account's ringtone and call forwarding: Always, Busy
 * and No answer, each to its own number, done by answering the caller with
 * 302 (t48ctrl's redirect) so the caller's phone or server calls on.
 * Issue #77 added the dial plan: a number that is complete by the owner's
 * digit map (dialplan.c) is called without the Call key.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "shell.h"
#include "dialplan.h"
#include "names.h"

enum ph { PH_IDLE, PH_DIAL, PH_OUTGOING, PH_INCOMING, PH_INCALL, PH_ENDED };
static const char *const ph_names[] = {"idle", "dial", "outgoing", "incoming", "incall", "ended"};
static const char *const route_names[] = {"none", "handset", "speaker", "headset"};
static const char *const route_labels[] = {"On hook", "Handset", "Speaker", "Headset"};
static const char *const vol_labels[] = {"", "Handset", "Speaker", "Headset", "Ringer", "Apps"};
static const char *const vol_keys[] = {"", "handset", "speaker", "headset", "ringer", "apps"};   /* in the audio settings file */

enum reg { REG_NONE, REG_TRYING, REG_OK, REG_FAIL };

#define ENDED_MS 2500          /* how long "Call ended" stays up */
#define ENDED_TONE_MS 30000    /* a failed call's tone, if nobody hangs up */
#define SETTLE_MS 3000         /* after start: time for baresip and the audio service to say how things stand */
#define VOL_SHOW_MS 1500
#define HIST_MAX 50
#define HIST_ROWS (SMALL ? SROWS : 6)

#define MAX_ACCTS T48_ACCOUNTS
#define MAX_REDIRECTS 3        /* a call out forwarded more often than this is given up: a loop */
#define FWD_AFTER_DEF 20       /* seconds a call rings before No answer forwarding, unless the account says */
#define PLUS_MS 600            /* 0 held this long as the first digit becomes +, as on a mobile */

/* one call, as baresip has it */
struct call {
    char id[160];              /* baresip's id for the call, "" before it has one */
    char peer[96], name[64];
    int acct;                  /* which account it is on, 0 to MAX_ACCTS - 1 */
    int outgoing, answered, ringing, rejected;
    int held, remote_held;
    int secure;                /* its audio is SRTP (issue #78): CALL_MENC, or "secure" in a sync */
    int tlspq;                 /* its SIP came over TLS with a post-quantum key exchange: "tlspq" (docs/sip.md#quantum-safe) */
    int pq_refused;            /* out, not yet answered: t48pq refused it, or its server's connection */
    /* end to end (docs/e2e.md): t48e2e's events, or t48ctrl's catch-up */
    int e2e;                   /* 0 not DTLS-SRTP, 1 DTLS-SRTP not post-quantum, 2 end to end, 3 and verified */
    int key_changed;           /* the far end's key is not the one remembered */
    char sas[8];               /* the code, once both sides have it */
    char sas_fail[24];         /* why there is no code: mismatch, withheld, unacknowledged, none, ... */
    char e2e_refused[48];      /* what the call ended with when t48e2e ended it */
    long long t_established;
    long long fwd_at;          /* ringing: when No answer forwarding sends it on, 0 never */
    int redirects;             /* out: how many times the far end has forwarded it (3xx) */
    char dtmf[24];             /* tones sent in this call, as typed */
};

enum other { O_NONE, O_WAITING, O_HELD };
static const char *const other_names[] = {"none", "waiting", "held"};

static struct {
    enum ph st;
    int hook_off;
    int route;                 /* T48AC_ROUTE_*: where we have asked for the sound to go */
    int tone, ring;            /* what we have asked the audio service to play */
    char number[64];           /* being typed: a number to call, or to transfer to */
    struct call c;             /* the call the owner is on, or is making or being offered */
    struct call o;             /* a second call: ringing while the first goes on, or on hold */
    enum other o_st;
    int consult;               /* the current call is to ask someone before sending them the held one */
    int joining;               /* the two calls have been told to talk to each other */
    int parked;                /* the call is on hold because the handset went down with nowhere for the sound to go */
    int dial_acct;             /* the account the next call goes out from */
    long long auto_at;         /* the dialler calls the number by itself at this time; 0: it will not */
    long long plus_at;         /* the 0 being held becomes + at this time; 0: none is held */
    int dnd;                   /* do not disturb */
    int app_held;              /* the call ringing is shown by the app in front (override-phone, CALLS 1), not on our screen */
    int app_lost;              /* the app left with it still ringing: the next tick puts it on our screen */
    int ringtone;              /* T48AC_RINGTONE_* of the call ringing now */
    int drop_next_out;         /* baresip is about to follow a forward we gave up on: hang that call up */
    char ring_file[300];       /* and its custom sound */
    int muted;
    int keypad;                /* in a call: the tone keypad is showing */
    int xfer;                  /* in a call: typing a number to transfer to */
    char note[64];             /* a line for the call screen: "Transfer failed" */
    long long t_state;
    char ended[64], ended_detail[64];
    int ended_ms;
    int vol[T48AC_VOL_COUNT];
    int lift;                   /* dB the loudspeaker's limit is lifted: audio speaker_limit (issue #58) */
    int vol_shown;             /* which volume the bar is showing */
    long long vol_until;
    long long started;
    int settled, audio_seen;
    int missed;
    int hist_sel, hist_confirm;
} P;

struct hist { long long when; char kind; int secs; char number[64], name[64]; int acct; /* 1 to 16, 0 not known */ };
static struct hist hist[HIST_MAX];   /* newest first */
static int nhist;
static long long hist_seen;          /* missed calls before this have been looked at */

/* the accounts: /data/config/sip is the first, sip2 to sip16 the others */
struct acct {
    int used;                  /* has a user and a domain */
    int on;                    /* used, and not switched off */
    char user[64], domain[64], label[32], voicemail[40];
    char name[ACCT_NAME_MAX];  /* what the screens call it: its label, or its domain made short (names.c) */
    int inband;                /* DTMF as tones in the audio, made by t48audio (issue #77) */
    int keys_safe;             /* SRTP keys never travel in clear: SDES over TLS, or DTLS-SRTP (issue #78) */
    /* quantum-safe (docs/sip.md#quantum-safe) */
    int sdes_tls;              /* SDES keys inside its TLS connection: TLS, and SRTP not DTLS-SRTP */
    int pq_only;               /* Quantum-safe only: anything else is refused */
    int pq_level;              /* and how far: 1 to the server, 2 end to end too, 3 and verified (docs/e2e.md) */
    int pq_ready;              /* its calls are SRTP whenever they happen: Compulsory, or made so by Quantum-safe only */
    int tlspq;                 /* registered over a post-quantum key exchange: "tlspq" on REGISTER_OK */
    int pq_refused;            /* Quantum-safe only, and its server chose a classic one (t48pq,refused) */
    char tlsgroup[96];         /* that key exchange, or why it is not quantum-safe, for the log */
    char aor[140];             /* "sip:user@domain", as baresip names it */
    enum reg reg;
    char why[64];
    int msgs;                  /* new voice messages; -1: some, the server did not say how many */
    int ringtone;              /* T48AC_RINGTONE_* */
    char fwd_always[64], fwd_busy[64], fwd_noanswer[64];   /* where calls go, "" if that kind is off */
    int fwd_after;             /* seconds of ringing before No answer */
};
static struct acct A[MAX_ACCTS];
static int def_acct;

/* ---------- small things ---------- */

static void update_lamps(void);

/* In-band DTMF: tones still waiting in t48audio are for the call that was in
 * front; when another call comes to the front, or none, they are dropped. */
static void inband_follow(void)
{
    static char was[160];
    if (!strcmp(was, P.c.id)) return;
    snprintf(was, sizeof was, "%s", P.c.id);
    if (sipc_connected()) sipc_cmd("t48inband", NULL);
}

static void changed(void) { inband_follow(); shell_phone_changed(); }

int phone_messages(void);
static void set_tone(int t) { P.tone = t; audioc_tone(t); }
static void set_ring(int on) { P.ring = on; audioc_ring(on, P.ringtone, P.ring_file); }

/* ring with this account's ringtone */
static void ring_for(int acct)
{
    char f[300] = "";
    P.ringtone = acct >= 0 && acct < MAX_ACCTS ? A[acct].ringtone : T48AC_RINGTONE_STANDARD;
    if (P.ringtone == T48AC_RINGTONE_CUSTOM) ringtone_path(acct == 0 ? "sip" : (snprintf(f, sizeof f, "sip%d", acct + 1), f), P.ring_file, sizeof P.ring_file);
    else P.ring_file[0] = 0;
    set_ring(1);
}

static void set_route(int r)
{
    if (r != P.route) logmsg("phone: sound to %s", route_names[r]);
    P.route = r;
    if (r == T48AC_ROUTE_NONE) P.muted = 0;   /* the service clears mute when the phone goes on hook */
    audioc_route(r);
}

static void update_lamps(void)
{
    leds_set(LAMP_SPEAKER, P.route == T48AC_ROUTE_SPEAKER ? LAMP_ON : LAMP_OFF);
    leds_set(LAMP_HEADSET, P.route == T48AC_ROUTE_HEADSET ? LAMP_ON : LAMP_OFF);
    leds_set(LAMP_MUTE, P.muted ? LAMP_ON : LAMP_OFF);
    /* the lamp at the top right, as Yealink has it: fast for a call ringing, slow for voicemail, on for missed calls */
    leds_set(LAMP_MESSAGE, P.st == PH_INCOMING || P.o_st == O_WAITING ? LAMP_BLINK :
                           phone_messages() ? LAMP_SLOW : P.missed ? LAMP_ON : LAMP_OFF);
}

static void set_state(enum ph st)
{
    if (st != P.st) logmsg("phone: %s", ph_names[st]);
    P.st = st;
    P.t_state = t48_now_ms();
    if (st != PH_DIAL) P.auto_at = 0;
    update_lamps();
    shell_phone_screen(st != PH_IDLE && !P.app_held);
}

/* "sip:1002@example.com;transport=udp" as the owner would say it: "1002" */
static void uri_user(const char *uri, char *out, size_t n)
{
    const char *p = uri;
    if (!strncmp(p, "sip:", 4)) p += 4;
    else if (!strncmp(p, "sips:", 5)) p += 5;
    size_t k = strcspn(p, "@;>");
    snprintf(out, n, "%.*s", (int)k, p);
}

static int route_for_now(void)
{
    if (P.route != T48AC_ROUTE_NONE) return P.route;
    return P.hook_off ? T48AC_ROUTE_HANDSET : T48AC_ROUTE_SPEAKER;
}

/* ---------- settings and history files ---------- */

static const char *acct_file(int i)
{
    static char f[8];
    if (i == 0) return "sip";
    snprintf(f, sizeof f, "sip%d", i + 1);
    return f;
}

static int accts_on(void)
{
    int n = 0;
    for (int i = 0; i < MAX_ACCTS; i++) n += A[i].on;
    return n;
}

/* what the owner calls an account: its label, or the short form of its domain */
static const char *acct_label(int i)
{
    if (i < 0 || i >= MAX_ACCTS || !A[i].used) return "";
    return A[i].name;
}

/* the account baresip means by "sip:user@domain;..." */
/* Quantum-safe only (docs/sip.md#quantum-safe), and it cannot be: t48-sip does not start it (not TLS,
 * or DTLS-SRTP), its server chose a classic key exchange, or it registered over one */
static int acct_pq_bad(int i)
{
    const struct acct *a = &A[i];
    return a->pq_only && (!a->pq_ready || a->pq_refused || (a->reg == REG_OK && !a->tlspq));
}

static int acct_by_aor(const char *aor)
{
    int only = -1, n = 0;
    for (int i = 0; i < MAX_ACCTS; i++) {
        size_t k = strlen(A[i].aor);
        if (!A[i].used) continue;
        if (!strncmp(aor, A[i].aor, k) && (!aor[k] || aor[k] == ';')) return i;
        if (A[i].on) { only = i; n++; }
    }
    return n == 1 ? only : -1;
}

/* the accounts, for the screens. The passwords in these files are baresip's business, not ours. */
static void load_accounts(void)
{
    char v[64];
    for (int i = 0; i < MAX_ACCTS; i++) {
        struct acct was = A[i], *a = &A[i];
        const char *f = acct_file(i);
        memset(a, 0, sizeof *a);
        cfg_get(f, "user", a->user, sizeof a->user);
        cfg_get(f, "domain", a->domain, sizeof a->domain);
        cfg_get(f, "label", a->label, sizeof a->label);
        cfg_get(f, "voicemail", a->voicemail, sizeof a->voicemail);
        a->inband = !strcmp(cfg_str(f, "dtmf", ""), "inband");
        const char *tr = cfg_str(f, "transport", "udp"), *sr = cfg_str(f, "srtp", "off");
        const char *qs = cfg_str(f, "quantum_safe_only", "off");
        a->pq_level = !strcmp(qs, "on") ? 1 : !strcmp(qs, "e2e") ? 2 : !strcmp(qs, "verified") ? 3 : 0;
        if (a->pq_level >= 2) sr = "dtls";   /* end to end makes SRTP DTLS-SRTP (t48-sip) */
        a->keys_safe = !strcmp(tr, "tls") || !strcmp(sr, "dtls");
        a->sdes_tls = !strcmp(tr, "tls") && strcmp(sr, "dtls");
        a->pq_only = a->pq_level > 0;
        /* t48-sip starts it: to the server, SDES inside TLS; end to end, TLS */
        a->pq_ready = a->pq_level >= 2 ? !strcmp(tr, "tls") : a->sdes_tls && (a->pq_only || !strcmp(sr, "compulsory"));
        a->used = a->user[0] && a->domain[0];
        a->ringtone = ringtone_code(cfg_str(f, "ringtone", "standard"));
        /* forwarding: each kind on, and with somewhere to go */
        static const char *const kinds[] = {"always", "busy", "noanswer"};
        char *to[] = {a->fwd_always, a->fwd_busy, a->fwd_noanswer};
        for (int k = 0; k < 3; k++) {
            char key[32];
            snprintf(key, sizeof key, "forward_%s", kinds[k]);
            if (strcmp(cfg_str(f, key, "off"), "on")) continue;
            snprintf(key, sizeof key, "forward_%s_to", kinds[k]);
            cfg_get(f, key, to[k], 64);
            /* not a number or an address, or the account itself (a loop): off */
            if (strpbrk(to[k], " <>\",;") || forward_to_self(to[k], a->user, a->domain)) to[k][0] = 0;
        }
        a->fwd_after = atoi(cfg_str(f, "forward_noanswer_after", "20"));
        if (a->fwd_after < 1 || a->fwd_after > 300) a->fwd_after = FWD_AFTER_DEF;
        v[0] = 0;
        cfg_get(f, "enabled", v, sizeof v);
        a->on = a->used && strcmp(v, "off") && strcmp(v, "no") && strcmp(v, "false") && strcmp(v, "0");
        if (a->used) snprintf(a->aor, sizeof a->aor, "sip:%s@%s", a->user, a->domain);
        if (a->on && !strcmp(a->aor, was.aor)) {   /* the same account as before: what we know of it still holds */
            a->reg = was.reg;
            a->msgs = was.msgs;
            snprintf(a->why, sizeof a->why, "%s", was.why);
            a->tlspq = was.tlspq;
            a->pq_refused = was.pq_refused;
            snprintf(a->tlsgroup, sizeof a->tlsgroup, "%s", was.tlsgroup);
        }
    }
    /* names for the screens, worked out together so that two the same can be told apart */
    {
        const char *u[MAX_ACCTS], *h[MAX_ACCTS], *l[MAX_ACCTS];
        char names[MAX_ACCTS][ACCT_NAME_MAX];
        for (int i = 0; i < MAX_ACCTS; i++) { u[i] = A[i].used ? A[i].user : ""; h[i] = A[i].domain; l[i] = A[i].label; }
        acct_names(MAX_ACCTS, u, h, l, names);
        for (int i = 0; i < MAX_ACCTS; i++) memcpy(A[i].name, names[i], ACCT_NAME_MAX);
    }
    def_acct = atoi(cfg_str("phone", "default_account", "1")) - 1;
    if (def_acct < 0 || def_acct >= MAX_ACCTS || !A[def_acct].on) {
        def_acct = 0;
        for (int i = MAX_ACCTS - 1; i >= 0; i--) if (A[i].on) def_acct = i;
    }
    if (P.dial_acct < 0 || P.dial_acct >= MAX_ACCTS || !A[P.dial_acct].on) P.dial_acct = def_acct;
}

static void load_settings(void)
{
    char path[300], line[200];
    FILE *f;

    for (int i = 1; i < T48AC_VOL_COUNT; i++) P.vol[i] = 10;
    P.vol[T48AC_VOL_RINGER] = 13;   /* the audio service's default: 4 dB under the loudspeaker's limit (docs/audiod.md) */
    P.vol[T48AC_VOL_APP] = 12;      /* likewise: a full-scale sample 6 dB under it */
    snprintf(path, sizeof path, "%s/audio", opt.config);
    if ((f = fopen(path, "r"))) {
        while (fgets(line, sizeof line, f)) {
            int v;
            for (int i = 1; i < T48AC_VOL_COUNT; i++) {
                const char *name = vol_keys[i];
                size_t k = strlen(name);
                if (!strncmp(line, name, k) && line[k] == '=' && sscanf(line + k + 1, "%d", &v) == 1 && v >= 0 && v <= T48AC_VOL_MAX)
                    P.vol[i] = v;
            }
        }
        fclose(f);
    }
    load_accounts();
    P.dnd = !strcmp(cfg_str("phone", "dnd", "off"), "on");
    P.lift = phone_lift_of(cfg_str("audio", "speaker_limit", "standard"));
}

/* the loudspeaker's limit (docs/audiod.md#the-loudspeakers-limit): "standard", or
 * lifted 3, 6 or 9 dB for a phone on a 5 V supply of 1.5 A or more */
int phone_lift_of(const char *v)
{
    return !strcmp(v, "lift3") ? 3 : !strcmp(v, "lift6") ? 6 : !strcmp(v, "lift9") ? 9 : 0;
}

/* the setting has changed (the Sound page): tell the audio service */
void phone_apply_lift(void)
{
    int was = P.lift;
    P.lift = phone_lift_of(cfg_str("audio", "speaker_limit", "standard"));
    if (P.lift != was) {
        logmsg("phone: loudspeaker limit lifted %d dB", P.lift);
        audioc_lift(P.lift);
    }
}

void phone_reload_account(void)
{
    load_accounts();
    P.dial_acct = def_acct;
    update_lamps();
    changed();
}

/* the settings files have been changed by something else (watch.c): the web
 * page, or t48-config. Volumes that differ are told to the audio service;
 * nothing is played. */
void phone_reload_files(void)
{
    int was[T48AC_VOL_COUNT], lift_was = P.lift;
    memcpy(was, P.vol, sizeof was);
    load_settings();
    for (int i = 1; i < T48AC_VOL_COUNT; i++)
        if (P.vol[i] != was[i]) audioc_volume(i, P.vol[i]);
    if (P.lift != lift_was) audioc_lift(P.lift);
    update_lamps();
    changed();
}

static void save_volumes(void);

int phone_volume(int which) { return which > 0 && which < T48AC_VOL_COUNT ? P.vol[which] : 0; }

void phone_set_volume(int which, int level)
{
    if (which <= 0 || which >= T48AC_VOL_COUNT || level < 0 || level > T48AC_VOL_MAX || P.vol[which] == level) return;
    P.vol[which] = level;
    audioc_volume(which, level);
    save_volumes();
}

static void save_volumes(void)
{
    for (int i = 1; i < T48AC_VOL_COUNT; i++) {
        char v[8];
        snprintf(v, sizeof v, "%d", P.vol[i]);
        cfg_set("audio", vol_keys[i], v);
    }
}

static void count_missed(void)
{
    P.missed = 0;
    for (int i = 0; i < nhist; i++)
        if (hist[i].kind == 'm' && hist[i].when > hist_seen) P.missed++;
}

/* one call a line, newest last: when|kind|seconds|number|name|account. kind
 * is o (outgoing), i (incoming, answered or turned away) or m (missed). The
 * account (1 to 16) was added for issue #36; older lines have none. */
static void history_load(void)
{
    char path[300], line[300];
    snprintf(path, sizeof path, "%s/history", opt.state);
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        struct hist h = {0};
        char *fld[6] = {0}, *p = line;
        line[strcspn(line, "\r\n")] = 0;
        if (sscanf(line, "seen %lld", &hist_seen) == 1) continue;
        for (int i = 0; i < 6 && p; i++) {
            fld[i] = p;
            p = strchr(p, '|');
            if (p) *p++ = 0;
        }
        if (!fld[3] || !fld[3][0] || !fld[1][0]) continue;
        h.when = atoll(fld[0]);
        h.kind = fld[1][0];
        h.secs = atoi(fld[2]);
        snprintf(h.number, sizeof h.number, "%s", fld[3]);
        snprintf(h.name, sizeof h.name, "%s", fld[4] ? fld[4] : "");
        h.acct = fld[5] ? atoi(fld[5]) : 0;
        memmove(hist + 1, hist, sizeof hist[0] * (HIST_MAX - 1));
        hist[0] = h;
        if (nhist < HIST_MAX) nhist++;
    }
    fclose(f);
    count_missed();
}

/* the history file has been changed by something else: the web page clearing it */
void phone_reload_history(void)
{
    nhist = 0;
    history_load();
    count_missed();
    if (P.hist_sel >= nhist) P.hist_sel = nhist ? nhist - 1 : 0;
    update_lamps();
    changed();
}

static void history_save(void)
{
    char path[300], tmp[310];
    snprintf(path, sizeof path, "%s/history", opt.state);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    shell_mkdirs(opt.state);
    FILE *f = fopen(tmp, "w");
    if (!f) { logmsg("phone: cannot write %s", tmp); return; }
    fprintf(f, "seen %lld\n", hist_seen);
    for (int i = nhist - 1; i >= 0; i--)
        fprintf(f, "%lld|%c|%d|%s|%s|%d\n", hist[i].when, hist[i].kind, hist[i].secs, hist[i].number, hist[i].name, hist[i].acct);
    if (fclose(f) == 0) rename(tmp, path);
}

static void history_add(char kind, const char *number, const char *name, int secs, int acct)
{
    struct hist h = {.when = (long long)time(NULL), .kind = kind, .secs = secs, .acct = acct + 1};
    snprintf(h.number, sizeof h.number, "%s", number[0] ? number : "unknown");
    snprintf(h.name, sizeof h.name, "%s", name);
    for (char *p = h.number; *p; p++) if (*p == '|') *p = '/';
    for (char *p = h.name; *p; p++) if (*p == '|') *p = '/';
    memmove(hist + 1, hist, sizeof hist[0] * (HIST_MAX - 1));
    hist[0] = h;
    if (nhist < HIST_MAX) nhist++;
    count_missed();
    history_save();
    logmsg("phone: history: %c %s %d s, account %d", kind, h.number, secs, h.acct);
}

/* the name to show for a history line: the contact list's, if it has the number now */
static const char *hist_name(const struct hist *h)
{
    const char *n = contacts_name(h->number);
    return n ? n : h->name[0] ? h->name : h->number;
}

/* ---------- the call ---------- */

/* forget the current call, and what the call screen was in the middle of */
static void clear_cur(void)
{
    memset(&P.c, 0, sizeof P.c);
    P.keypad = P.xfer = 0;
    P.note[0] = 0;
}

static void clear_call(void)
{
    clear_cur();
    memset(&P.o, 0, sizeof P.o);
    P.o_st = O_NONE;
    P.consult = P.joining = P.parked = 0;
}

/* who a call is with: the contact list knows best, then what the caller said */
static void set_peer(struct call *c, const char *number, const char *said)
{
    const char *n;
    snprintf(c->peer, sizeof c->peer, "%s", number);
    n = contacts_name(c->peer);
    snprintf(c->name, sizeof c->name, "%s", n ? n : said ? said : "");
}

static const char *call_who(const struct call *c) { return c->name[0] ? c->name : c->peer[0] ? c->peer : "Unknown"; }

static void log_call(const struct call *c)
{
    int secs = c->answered ? (int)((t48_now_ms() - c->t_established) / 1000) : 0;
    history_add(c->outgoing ? 'o' : (c->answered || c->rejected) ? 'i' : 'm', c->peer, c->name, secs, c->acct);
}

static void go_idle(void)
{
    set_tone(T48AC_TONE_OFF);
    set_ring(0);
    set_route(T48AC_ROUTE_NONE);
    clear_call();
    P.number[0] = 0;
    P.dial_acct = def_acct;
    set_state(PH_IDLE);
}

/* The current call has gone and there is another: that one takes its place.
 * A call that was waiting becomes an ordinary incoming call. A call that was
 * on hold comes back if there is somewhere for its sound to go; with the
 * handset down it stays on hold, and says so on the screen. */
static void promote(const char *text)
{
    enum other was = P.o_st;
    char gone[64];
    int joining = P.joining;

    snprintf(gone, sizeof gone, "%s", call_who(&P.c));
    P.c = P.o;
    memset(&P.o, 0, sizeof P.o);
    P.o_st = O_NONE;
    P.keypad = P.xfer = P.consult = 0;
    P.number[0] = 0;
    set_tone(T48AC_TONE_OFF);
    if (P.muted) { P.muted = 0; audioc_mute(0); }
    if (was == O_WAITING) {
        P.note[0] = 0;
        set_state(PH_INCOMING);
        return;
    }
    if (!joining) snprintf(P.note, sizeof P.note, "%.30s: %.30s", gone, text);
    if (joining) {
        P.joining = 1;      /* it goes too, once the two of them are talking */
    } else if (P.route != T48AC_ROUTE_NONE) {
        sipc_cmd("resume", P.c.id);
        P.c.held = 0;
    } else {
        P.parked = 1;
        logmsg("phone: %s stays on hold", P.c.peer);
    }
    set_state(PH_INCALL);
}

/* the call is over (or never began): write it down, say so for a moment */
static void finish(const char *text, const char *detail, int tone)
{
    int secs = P.c.answered ? (int)((t48_now_ms() - P.c.t_established) / 1000) : 0;

    log_call(&P.c);
    if (P.app_held) {
        /* a call the app was showing: it stopped ringing, and the app's screen stays */
        logmsg("phone: %s (shown by the app)", text);
        P.app_held = 0;
        set_ring(0);
        clear_call();
        P.number[0] = 0;
        set_state(PH_IDLE);
        app_call_notify(0, NULL, NULL);
        return;
    }
    if (P.o_st) { promote(text); return; }
    if (P.joining) text = "Transferred";
    snprintf(P.ended, sizeof P.ended, "%s", text);
    if (detail) snprintf(P.ended_detail, sizeof P.ended_detail, "%s", detail);
    else if (P.c.answered) snprintf(P.ended_detail, sizeof P.ended_detail, "%d:%02d", secs / 60, secs % 60);
    else P.ended_detail[0] = 0;
    set_ring(0);
    if (P.muted) { P.muted = 0; audioc_mute(0); }
    /* a tone only where there is an ear to hear it: not from the loudspeaker of a phone on the hook */
    if (P.route == T48AC_ROUTE_NONE) tone = T48AC_TONE_OFF;
    set_tone(tone);
    P.ended_ms = tone != T48AC_TONE_OFF ? ENDED_TONE_MS : ENDED_MS;
    clear_call();
    P.number[0] = 0;
    P.dial_acct = def_acct;
    set_state(PH_ENDED);
}

static void start_dialler(int route)
{
    P.number[0] = 0;
    P.auto_at = 0;
    clear_call();
    set_route(route);
    set_tone(route != T48AC_ROUTE_NONE ? T48AC_TONE_DIAL : T48AC_TONE_OFF);
    set_state(PH_DIAL);
}

/* ask baresip for a call from an account; the current call's slot must be clear */
static void dial_out(const char *number, int acct)
{
    if (acct < 0 || acct >= MAX_ACCTS || !A[acct].on) acct = def_acct;
    P.drop_next_out = 0;    /* a call of our own from here on, not a forward given up */
    P.c.outgoing = 1;
    P.c.acct = acct;
    set_peer(&P.c, number, NULL);
    /* with one account baresip needs no telling, and an account the shell cannot name still works */
    sipc_cmd_from(accts_on() > 1 ? A[acct].aor : NULL, "dial", number);
}

static void place_call(const char *number, int route, int acct)
{
    char n[64];
    snprintf(n, sizeof n, "%s", number);   /* number may be P.number, which is about to be emptied */
    clear_call();
    P.number[0] = 0;
    set_route(route);
    set_tone(T48AC_TONE_OFF);
    if (!sipc_connected()) {
        P.c.outgoing = 1;
        P.c.acct = acct;
        set_peer(&P.c, n, NULL);
        finish("No service", NULL, T48AC_TONE_ERROR);
        return;
    }
    int from = acct < 0 || acct >= MAX_ACCTS || !A[acct].on ? def_acct : acct;
    if (acct_pq_bad(from)) {
        /* quantum-safe only and not quantum-safe: nothing is sent */
        P.c.outgoing = 1;
        P.c.acct = from;
        set_peer(&P.c, n, NULL);
        logmsg("phone: call to %s not made: account %d is quantum-safe only and not quantum-safe", n, from + 1);
        finish("Not quantum-safe", NULL, T48AC_TONE_ERROR);
        return;
    }
    dial_out(n, acct);
    set_state(PH_OUTGOING);
}

static void answer(int route)
{
    set_ring(0);            /* before the route, so the owner never hears a call waiting beep */
    set_tone(T48AC_TONE_OFF);
    set_route(route);
    sipc_cmd("accept", P.c.id);
    changed();
}

/* send a ringing call on: 302 to the target (t48ctrl's redirect) */
static void redirect(const char *id, const char *to)
{
    char arg[240];
    snprintf(arg, sizeof arg, "%s %s", id, to);
    sipc_cmd("redirect", arg);
    logmsg("phone: call forwarded to %s", to);
}

/* the ringing call goes on to the target, and is over here */
static void forward_cur(const char *to)
{
    char where[72];
    redirect(P.c.id, to);
    P.c.rejected = 1;      /* listed as turned away, not missed */
    snprintf(where, sizeof where, "To %s", to);
    finish("Forwarded", where, T48AC_TONE_OFF);
}

static void forward_waiting(const char *to)
{
    redirect(P.o.id, to);
    P.o.rejected = 1;
    log_call(&P.o);
    memset(&P.o, 0, sizeof P.o);
    P.o_st = O_NONE;
    set_ring(0);
}

static void hang_up(void)
{
    /* turned away while ringing: Busy forwarding takes it */
    if (P.st == PH_INCOMING && P.c.id[0] && A[P.c.acct].fwd_busy[0]) { forward_cur(A[P.c.acct].fwd_busy); return; }
    if (P.c.id[0]) sipc_cmd("hangup", P.c.id);
    else if (P.st == PH_OUTGOING && !P.o_st) sipc_cmd("hangup", NULL);
    else if (P.st == PH_OUTGOING) return;   /* baresip has not named the new call yet: a moment */
    if (P.st == PH_INCOMING) P.c.rejected = 1;
    finish(P.st == PH_INCOMING ? "Declined" : "Call ended", NULL, T48AC_TONE_OFF);
}

/* A call while the app in front has the phone (override-phone): it shows it
 * itself and answers or rejects it (phone_app_call), and the ringer is silent
 * until it asks. The phone's screen stays away. */
static void incoming_for_app(const char *id, const char *peer, const char *name, int acct)
{
    char who[96];
    clear_call();
    snprintf(P.c.id, sizeof P.c.id, "%s", id);
    uri_user(peer, who, sizeof who);
    set_peer(&P.c, who, name);
    P.c.acct = acct;
    P.c.fwd_at = A[acct].fwd_noanswer[0] ? t48_now_ms() + A[acct].fwd_after * 1000LL : 0;
    P.number[0] = 0;
    P.ringtone = acct >= 0 && acct < MAX_ACCTS ? A[acct].ringtone : T48AC_RINGTONE_STANDARD;
    P.app_held = 1;
    set_state(PH_INCOMING);
    logmsg("phone: call from %s, shown by the app", call_who(&P.c));
    app_call_notify(1, P.c.peer, P.c.name);
}

/* The app's answer to the call it is showing */
void phone_app_call(int act, int route)
{
    if (P.st != PH_INCOMING || !P.app_held) return;
    switch (act) {
    case T48_CALL_ANSWER:
        logmsg("phone: the app answered");
        P.app_held = 0;
        app_call_notify(0, NULL, NULL);
        shell_phone_screen(1);   /* the call takes the screen; the app is paused until it ends */
        answer(route == T48_ROUTE_HEADSET ? T48AC_ROUTE_HEADSET
               : route == T48_ROUTE_HANDSET || P.hook_off ? T48AC_ROUTE_HANDSET : T48AC_ROUTE_SPEAKER);
        break;
    case T48_CALL_REJECT: {
        char arg[200];
        logmsg("phone: the app turned it away: busy");
        snprintf(arg, sizeof arg, "%s scode=486", P.c.id);
        sipc_cmd("hangup", arg);
        P.c.rejected = 1;
        finish("Declined", NULL, T48AC_TONE_OFF);
        break;
    }
    case T48_CALL_RING: ring_for(P.c.acct); break;
    case T48_CALL_QUIET: set_ring(0); break;
    }
    changed();
}

/* The app left the front while showing a call that still rings: now it is
 * the phone's, on the screen and ringing as any other */
void phone_app_lost(void)
{
    if (!P.app_held) return;
    P.app_held = 0;
    /* not now: this is in the middle of the app being paused or let go, before
     * the screen has moved on. The next tick takes the screen. */
    if (P.st == PH_INCOMING) P.app_lost = 1;
}

static void incoming(const char *id, const char *peer, const char *name, int acct)
{
    char who[96];
    clear_call();
    snprintf(P.c.id, sizeof P.c.id, "%s", id);
    uri_user(peer, who, sizeof who);
    set_peer(&P.c, who, name);
    P.c.acct = acct;
    P.c.fwd_at = A[acct].fwd_noanswer[0] ? t48_now_ms() + A[acct].fwd_after * 1000LL : 0;
    P.number[0] = 0;
    set_tone(T48AC_TONE_OFF);
    ring_for(acct);
    set_state(PH_INCOMING);
}

/* end to end, as t48ctrl's catch-up has it: "e2e" (classic, e2e, verified), "sas", "sasfail", "keychanged" */
static void e2e_clear(struct call *c)
{
    c->e2e = c->key_changed = 0;
    c->sas[0] = c->sas_fail[0] = c->e2e_refused[0] = 0;
}

static void e2e_sync(struct call *c, const char *j, const char *e)
{
    char lv[16] = "";
    e2e_clear(c);
    t48_json_str(t48_json_get(j, e, "e2e"), e, lv, sizeof lv);
    c->e2e = !strcmp(lv, "verified") ? 3 : !strcmp(lv, "e2e") ? 2 : !strcmp(lv, "classic") ? 1 : 0;
    t48_json_str(t48_json_get(j, e, "sas"), e, c->sas, sizeof c->sas);
    t48_json_str(t48_json_get(j, e, "sasfail"), e, c->sas_fail, sizeof c->sas_fail);
    c->key_changed = t48_json_true(t48_json_get(j, e, "keychanged"), e);
}

static void established(void)
{
    set_tone(T48AC_TONE_OFF);
    set_ring(0);
    P.c.answered = 1;
    P.c.t_established = t48_now_ms();
    if (P.route == T48AC_ROUTE_NONE) set_route(route_for_now());
    set_state(PH_INCALL);
}

static void call_closed(const char *why)
{
    if (P.st == PH_INCOMING) { finish("Missed call", NULL, T48AC_TONE_OFF); return; }
    if (P.st == PH_INCALL) {
        finish(P.c.pq_refused ? "Not quantum-safe" : P.c.e2e_refused[0] ? P.c.e2e_refused :
               strstr(why, "ransfer") ? "Transferred" : "Call ended", NULL, T48AC_TONE_OFF);
        return;
    }
    /* An outgoing call that never connected. The far end's words stay in the log; the screen
     * says what they mean, and the status where it is a fault worth quoting. */
    if (P.c.redirects > MAX_REDIRECTS) { finish("Call failed", "Forwarded too often", T48AC_TONE_ERROR); return; }
    if (P.c.pq_refused) { logmsg("phone: call failed: %.200s", why); finish("Not quantum-safe", NULL, T48AC_TONE_ERROR); return; }
    if (P.c.e2e_refused[0]) { logmsg("phone: call failed: %.200s", why); finish(P.c.e2e_refused, NULL, T48AC_TONE_ERROR); return; }
    char reason[40], status[16] = "";
    int sip, cause, busy = call_fail_reason(why, reason, sizeof reason, &sip, &cause);
    logmsg("phone: call failed: %.200s", why[0] ? why : "no reason given");
    if (!busy && sip >= 300 && sip < 700) snprintf(status, sizeof status, "%d", sip);
    finish(reason, status[0] ? status : NULL, busy ? T48AC_TONE_BUSY : T48AC_TONE_ERROR);
}

/* ---------- two calls ---------- */

/* a second call has arrived while the owner is on the first */
static void call_waiting(const char *id, const char *peer, const char *name, int acct)
{
    char who[96];
    memset(&P.o, 0, sizeof P.o);
    snprintf(P.o.id, sizeof P.o.id, "%s", id);
    uri_user(peer, who, sizeof who);
    set_peer(&P.o, who, name);
    P.o.acct = acct;
    P.o.fwd_at = A[acct].fwd_noanswer[0] ? t48_now_ms() + A[acct].fwd_after * 1000LL : 0;
    P.o_st = O_WAITING;
    ring_for(acct);         /* with the sound on a route, the audio service makes this a quiet beep there */
    backlight_wake("a call waiting");
    logmsg("phone: call waiting from %s", P.o.peer);
}

/* answer the waiting call: the first goes on hold */
static void answer_waiting(void)
{
    struct call t;
    if (P.o_st != O_WAITING) return;
    set_ring(0);
    if (!P.c.held) sipc_cmd("hold", P.c.id);
    sipc_cmd("accept", P.o.id);
    t = P.c; P.c = P.o; P.o = t;
    P.o.held = 1;
    P.o_st = O_HELD;
    P.c.answered = 1;
    P.c.t_established = t48_now_ms();
    P.keypad = P.parked = 0;
    P.note[0] = 0;
    if (P.muted) { P.muted = 0; audioc_mute(0); }
}

static void decline_waiting(void)
{
    char arg[200];
    if (P.o_st != O_WAITING) return;
    if (A[P.o.acct].fwd_busy[0]) { forward_waiting(A[P.o.acct].fwd_busy); return; }
    snprintf(arg, sizeof arg, "%s scode=486", P.o.id);
    sipc_cmd("hangup", arg);
    P.o.rejected = 1;
    log_call(&P.o);
    memset(&P.o, 0, sizeof P.o);
    P.o_st = O_NONE;
    set_ring(0);
}

/* talk to the one on hold, and hold the one we were talking to */
static void swap_calls(void)
{
    struct call t;
    if (P.o_st != O_HELD || P.st != PH_INCALL || P.joining) return;
    if (!P.c.held) sipc_cmd("hold", P.c.id);
    sipc_cmd("resume", P.o.id);
    t = P.c; P.c = P.o; P.o = t;
    P.o.held = 1;
    P.c.held = 0;
    P.parked = P.keypad = 0;
    P.note[0] = 0;
    if (P.route == T48AC_ROUTE_NONE) set_route(route_for_now());
    logmsg("phone: now talking to %s, %s on hold", P.c.peer, P.o.peer);
}

/* connect the one on hold to the one we are talking to, and leave: an attended transfer */
static void join_calls(void)
{
    char arg[340];
    if (P.o_st != O_HELD || P.st != PH_INCALL || P.joining) return;
    snprintf(arg, sizeof arg, "%s %s", P.o.id, P.c.id);
    sipc_cmd("joincalls", arg);
    P.joining = 1;
    P.c.held = 1;           /* baresip holds it while the other end takes over */
    snprintf(P.note, sizeof P.note, "Connecting %.20s to %.20s", call_who(&P.o), call_who(&P.c));
    logmsg("phone: transfer %s to %s", P.o.peer, P.c.peer);
}

/* in the middle of a transfer, number typed: call them first, with the caller on hold */
static void consult(void)
{
    char n[64];
    int acct = P.c.acct;
    if (!P.number[0] || P.o_st) return;
    snprintf(n, sizeof n, "%s", P.number);
    if (!P.c.held) sipc_cmd("hold", P.c.id);
    P.o = P.c;
    P.o.held = 1;
    P.o_st = O_HELD;
    clear_cur();
    P.number[0] = 0;
    P.consult = 1;
    if (P.muted) { P.muted = 0; audioc_mute(0); }
    dial_out(n, acct);
    logmsg("phone: asking %s before the transfer", n);
    set_state(PH_OUTGOING);
}

/* the second call has ended at the far end */
static void other_closed(void)
{
    if (P.o_st == O_WAITING) set_ring(0);
    else if (!P.joining) snprintf(P.note, sizeof P.note, "%.40s hung up", call_who(&P.o));
    log_call(&P.o);
    memset(&P.o, 0, sizeof P.o);
    P.o_st = O_NONE;
    P.consult = 0;
}

void phone_sip_link(int up)
{
    if (!up) {
        for (int i = 0; i < MAX_ACCTS; i++) { A[i].reg = REG_NONE; A[i].msgs = 0; }
        if (P.st == PH_OUTGOING || P.st == PH_INCOMING || P.st == PH_INCALL) {
            if (P.o_st) { log_call(&P.o); memset(&P.o, 0, sizeof P.o); P.o_st = O_NONE; }
            finish("Call lost", "No service", T48AC_TONE_ERROR);
        }
        settings_sip_lost();
        update_lamps();
    } else {
        settings_sip_ready();
    }
    changed();
}

void phone_sip_response(const char *token, int ok, const char *data)
{
    /* the Remembered keys page asks t48e2e for its list and this phone's fingerprint */
    if (!strcmp(token, "e2e_keys") || !strcmp(token, "e2e_identity") ||
        !strcmp(token, "e2e_forget"))
        settings_sip_result(token, ok, data);
    if (ok) return;
    logmsg("sip: %s failed: %.80s", token, data);
    if (!strcmp(token, "dial") && P.st == PH_OUTGOING && P.c.pq_refused) {
        /* t48pq refused the call before its INVITE was made (docs/sip.md#quantum-safe) */
        finish("Not quantum-safe", NULL, T48AC_TONE_ERROR);
    } else if (!strcmp(token, "dial") && P.st == PH_OUTGOING && P.c.e2e_refused[0]) {
        /* t48e2e refused it before it was made: no seeded random numbers yet (docs/e2e.md) */
        finish(P.c.e2e_refused, NULL, T48AC_TONE_ERROR);
    } else if (!strcmp(token, "dial") && P.st == PH_OUTGOING && !P.c.id[0]) {
        finish("Call failed", "Invalid number", T48AC_TONE_ERROR);
    } else if ((!strcmp(token, "hold") || !strcmp(token, "resume")) && !P.o_st) {
        P.c.held = !P.c.held;
        changed();
    } else if (!strcmp(token, "transfer") || !strcmp(token, "joincalls")) {
        snprintf(P.note, sizeof P.note, "Transfer failed");
        P.joining = 0;
        changed();
    }
}

/* "Messages-Waiting: yes ... Voice-Message: 2/8": how many new ones; -1 for yes without a number */
/* a CALL_MENC event's param, "0,audio,AES_CM_128_HMAC_SHA1_80": baresip's
 * MENC_EVENT_SECURE (0) for the audio stream, so the call's audio is SRTP */
static int menc_secure(const char *param)
{
    return param[0] == '0' && param[1] == ',' && strstr(param, "audio") != NULL;
}

static int mwi_count(const char *body)
{
    const char *p = strstr(body, "Messages-Waiting:"), *v = strstr(body, "Voice-Message:");
    if (!p) return 0;
    p += 17;
    while (*p == ' ') p++;
    if (strncmp(p, "yes", 3) && strncmp(p, "Yes", 3) && strncmp(p, "YES", 3)) return 0;
    if (v) {
        int n = atoi(v + 14);
        if (n > 0) return n;
    }
    return -1;
}

void phone_sip_event(const char *type, const char *j, const char *e)
{
    char id[160] = "", peer[160] = "", name[64] = "", dir[12] = "", param[400] = "", aor[160] = "";
    double secs = 0;
    int sync = t48_json_true(t48_json_get(j, e, "sync"), e);

    t48_json_str(t48_json_get(j, e, "param"), e, param, sizeof param);
    t48_json_str(t48_json_get(j, e, "accountaor"), e, aor, sizeof aor);
    int acct = acct_by_aor(aor);
    if (!strncmp(type, "REGISTER", 8) || !strcmp(type, "UNREGISTERING")) {
        if (acct < 0) return;
        enum reg was = A[acct].reg;
        A[acct].reg = !strcmp(type, "REGISTER_OK") ? REG_OK : !strcmp(type, "REGISTER_FAIL") ? REG_FAIL : !strcmp(type, "REGISTERING") ? REG_TRYING : REG_NONE;
        snprintf(A[acct].why, sizeof A[acct].why, "%s", param);
        if (A[acct].reg != REG_OK) A[acct].msgs = 0;
        if (A[acct].reg != was) logmsg("phone: account %d registration %s %s", acct + 1, type + (type[0] == 'R' ? 9 : 0), param);
        if (A[acct].reg == REG_OK) {
            /* quantum-safe: the key exchange of the connection it registered over, and how its server
             * proved who it is */
            char g[32] = "", au[64] = "";
            int pq = t48_json_true(t48_json_get(j, e, "tlspq"), e);
            t48_json_str(t48_json_get(j, e, "tlsgroup"), e, g, sizeof g);
            t48_json_str(t48_json_get(j, e, "tlsauth"), e, au, sizeof au);
            if (pq != A[acct].tlspq || strcmp(g, A[acct].tlsgroup))
                logmsg("phone: account %d %s over %s%s%s", acct + 1, pq ? "quantum-safe" : "not quantum-safe",
                       g[0] ? g : "no TLS", au[0] ? ", server " : "", au);
            A[acct].tlspq = pq;
            A[acct].pq_refused = 0;
            snprintf(A[acct].tlsgroup, sizeof A[acct].tlsgroup, "%s", g);
        } else if (A[acct].reg == REG_NONE) {
            A[acct].tlspq = 0;
        }
        update_lamps();
        changed();
        return;
    }
    /* end to end (docs/e2e.md): "t48e2e,e2e,X25519MLKEM768", "t48e2e,sas,on6x", "t48e2e,key_changed,",
     * "t48e2e,verified,confirmed", "t48e2e,sas_failed,withheld", "t48e2e,refused,not verified", for the
     * call on screen or the one on hold */
    if (!strcmp(type, "MODULE") && !strncmp(param, "t48e2e,", 7)) {
        const char *what = param + 7, *data = strchr(what, ',');
        char id[160] = "";
        struct call *c;
        data = data ? data + 1 : "";
        t48_json_str(t48_json_get(j, e, "id"), e, id, sizeof id);
        c = !id[0] ? NULL : !strcmp(id, P.c.id) ? &P.c : !strcmp(id, P.o.id) ? &P.o : NULL;
        /* refused before the call had an id: the one being made from this account */
        if (!id[0] && P.st == PH_OUTGOING && !P.c.answered && !P.c.id[0] && P.c.acct == acct) c = &P.c;
        if (!c) { logmsg("phone: end to end: %s", what); return; }
        if (!strncmp(what, "e2e,", 4)) { if (c->e2e < 2) c->e2e = 2; }
        else if (!strncmp(what, "classic,", 8)) { c->e2e = 1; c->sas[0] = 0; }
        else if (!strncmp(what, "verified,", 9)) c->e2e = 3;
        else if (!strncmp(what, "key_changed", 11)) c->key_changed = 1;
        else if (!strncmp(what, "sas,", 4)) snprintf(c->sas, sizeof c->sas, "%s", data);
        else if (!strncmp(what, "sas_failed,", 11)) {
            snprintf(c->sas_fail, sizeof c->sas_fail, "%s", data);
            /* we have the code but the far end never said it has ours: a remembered key still stands */
            if (strcmp(data, "unacknowledged") && c->e2e == 3) c->e2e = 2;
        } else if (!strncmp(what, "refused,", 8)) {
            /* a certificate that is not the far end's own is as suspicious as a code that fails */
            snprintf(c->e2e_refused, sizeof c->e2e_refused, "%s",
                     !strcmp(data, "not verified") ? "Not verified" :
                     !strncmp(data, "random seed", 11) ? "Not ready: random seed not saved yet" :
                     !strncmp(data, "code", 4) || !strncmp(data, "certificate", 11) || !strcmp(data, "not its identity") ||
                     !strcmp(data, "no certificate") ? "Code check failed" : "Not end to end");
        }
        logmsg("phone: end to end: %s", what);
        changed();
        return;
    }
    /* t48pq's refusals (docs/sip.md#quantum-safe): "t48pq,refused,x25519", "t48pq,refused,server RSA-2048",
     * "t48pq,call_refused,x25519", "t48pq,limited,no Record-Route", "t48pq,unsafe,UDP" */
    if (!strcmp(type, "MODULE") && !strncmp(param, "t48pq,", 6)) {
        const char *what = param + 6, *data = strchr(what, ',');
        if (acct < 0) return;
        data = data ? data + 1 : "";
        if (!strncmp(what, "refused,", 8)) {
            if (!A[acct].pq_refused) logmsg("phone: account %d not quantum-safe: %s", acct + 1, data);
            A[acct].pq_refused = 1;
            A[acct].tlspq = 0;
            snprintf(A[acct].tlsgroup, sizeof A[acct].tlsgroup, "%s", data);
        } else if (!strncmp(what, "call_refused,", 13)) {
            /* "DTLS-SRTP", or for a call in that never rang "x25519,sip:1003@example.com" */
            const char *from = strchr(data, ',');
            logmsg("phone: call refused, not quantum-safe (%s)", data);
            if (from && !sync) {
                /* the list says it came */
                char who[64];
                uri_user(from + 1, who, sizeof who);
                if (who[0]) history_add('m', who, contacts_name(who) ? contacts_name(who) : "", 0, acct);
            }
        }
        {
            /* the call being made: a request of its account refused before the call had an id, or this very call */
            char id[160] = "";
            t48_json_str(t48_json_get(j, e, "id"), e, id, sizeof id);
            if (P.c.acct == acct && ((!id[0] && !strncmp(what, "refused,", 8) && P.st == PH_OUTGOING && !P.c.answered && !P.c.id[0]) ||
                                     (id[0] && !strcmp(id, P.c.id) && !strncmp(what, "call_refused,", 13))))
                P.c.pq_refused = 1;
            /* a call's keys went over a path that is not quantum-safe (Quantum-safe only off):
             * the call on screen, or the other one, on hold */
            if (id[0] && !strncmp(what, "unsafe,", 7)) {
                struct call *u = !strcmp(id, P.c.id) ? &P.c : !strcmp(id, P.o.id) ? &P.o : NULL;
                if (u && u->tlspq) {
                    logmsg("phone: the %scall is no longer quantum-safe (%s)", u == &P.o ? "held " : "", data);
                    u->tlspq = 0;
                }
            }
            /* the call cannot be held or transferred: its in-call requests would not be quantum-safe */
            if (id[0] && !strcmp(id, P.c.id) && !strncmp(what, "limited,", 8)) {
                logmsg("phone: no hold or transfer on this call (%s)", data);
                snprintf(P.note, sizeof P.note, "No hold or transfer");
            }
        }
        update_lamps();
        changed();
        return;
    }
    if (!strcmp(type, "MWI_NOTIFY")) {
        if (acct < 0) return;
        int n = mwi_count(param);
        if (n != A[acct].msgs) logmsg("phone: account %d: %d new message%s", acct + 1, n < 0 ? 1 : n, n == 1 || n < 0 ? "" : "s");
        A[acct].msgs = n;
        update_lamps();
        changed();
        return;
    }
    if (strncmp(type, "CALL_", 5)) return;
    if (acct < 0) acct = def_acct;
    t48_json_str(t48_json_get(j, e, "id"), e, id, sizeof id);
    t48_json_str(t48_json_get(j, e, "peeruri"), e, peer, sizeof peer);
    t48_json_str(t48_json_get(j, e, "peerdisplayname"), e, name, sizeof name);
    t48_json_str(t48_json_get(j, e, "direction"), e, dir, sizeof dir);
    t48_json_num(t48_json_get(j, e, "duration"), e, &secs);
    type += 5;
    int ours = P.c.id[0] && !strcmp(id, P.c.id);
    int others = P.o_st && !strcmp(id, P.o.id);
    int out = !strcmp(dir, "outgoing");
    int free_now = P.st == PH_IDLE || P.st == PH_ENDED || P.st == PH_DIAL;

    if (others) {
        if (!strcmp(type, "MENC")) {
            P.o.secure |= menc_secure(param);
        } else if (!strcmp(type, "CLOSED")) {
            other_closed();
            update_lamps();
            changed();
        } else if (!strcmp(type, "TRANSFER_FAILED")) {
            snprintf(P.note, sizeof P.note, "Transfer failed");
            P.joining = 0;
            changed();
        }
        return;
    }
    if (!strcmp(type, "INCOMING")) {
        char arg[200], who[64];
        if (ours) return;
        uri_user(peer, who, sizeof who);
        if (A[acct].fwd_always[0]) {
            /* Always: it never rings here, and the list says it came */
            redirect(id, A[acct].fwd_always);
            history_add('i', who, contacts_name(who) ? contacts_name(who) : name, 0, acct);
            changed();
        } else if (P.dnd) {
            /* do not disturb: the caller is told we are not available, and we note that they tried */
            snprintf(arg, sizeof arg, "%s scode=480 reason=Unavailable", id);
            sipc_cmd("hangup", arg);
            history_add('m', who, contacts_name(who) ? contacts_name(who) : name, 0, acct);
            update_lamps();
            changed();
        } else if (free_now && app_takes_calls()) {
            incoming_for_app(id, peer, name, acct);
        } else if (free_now && app_phone_keys()) {
            /* the app in front has the phone and does not show calls: the caller hears busy */
            logmsg("phone: call from %s turned away busy: the app in front has the phone", who);
            snprintf(arg, sizeof arg, "%s scode=486", id);
            sipc_cmd("hangup", arg);
            history_add('m', who, contacts_name(who) ? contacts_name(who) : name, 0, acct);
            update_lamps();
            changed();
        } else if (free_now) {
            incoming(id, peer, name, acct);
        } else if (A[acct].fwd_busy[0] && !sync) {
            /* Busy: the owner is on a call */
            redirect(id, A[acct].fwd_busy);
            history_add('i', who, contacts_name(who) ? contacts_name(who) : name, 0, acct);
            changed();
        } else if (P.st == PH_INCALL && !P.o_st && !P.xfer && !sync) {
            call_waiting(id, peer, name, acct);
            update_lamps();
            changed();
        } else {
            /* no room for it: the caller hears busy, and we note that they tried */
            snprintf(arg, sizeof arg, "%s scode=486", id);
            sipc_cmd("hangup", arg);
            history_add('m', who, contacts_name(who) ? contacts_name(who) : name, 0, acct);
            update_lamps();
            changed();
        }
        return;
    }
    /* the far end forwarded our call (3xx): baresip calls the new place
     * itself, and that call takes this one's place */
    if (ours && out && !strcmp(type, "REDIRECT") && P.st == PH_OUTGOING) {
        const char *to = strchr(param, ',');   /* "302,sip:1002@example.com" */
        char who[96];
        if (++P.c.redirects > MAX_REDIRECTS) {
            /* round in a loop: the call that closes with it says so, and the next one is not made */
            logmsg("phone: forwarded %d times, given up", P.c.redirects - 1);
            P.drop_next_out = 1;
            return;
        }
        uri_user(to ? to + 1 : "", who, sizeof who);
        logmsg("phone: call forwarded by the far end to %s", who);
        P.c.id[0] = 0;
        P.c.secure = P.c.tlspq = 0;   /* the new call says for itself */
        e2e_clear(&P.c);
        if (who[0]) set_peer(&P.c, who, NULL);
        snprintf(P.note, sizeof P.note, "Forwarded");
        changed();
        return;
    }
    /* the call baresip makes for a forward we gave up on */
    if (!ours && out && P.drop_next_out && strcmp(type, "CLOSED")) {
        P.drop_next_out = 0;
        sipc_cmd("hangup", id);
        return;
    }
    /* our own outgoing call gets its id */
    if (!ours && out && P.st == PH_OUTGOING && !P.c.id[0] && strcmp(type, "CLOSED")) {
        snprintf(P.c.id, sizeof P.c.id, "%s", id);
        ours = 1;
    }
    /* a call that was already up when the shell started: pick it up */
    if (!ours && sync && (P.st == PH_IDLE || (P.st == PH_DIAL && !P.number[0])) && strcmp(type, "CLOSED")) {
        char who[96];
        clear_call();
        snprintf(P.c.id, sizeof P.c.id, "%s", id);
        uri_user(peer, who, sizeof who);
        set_peer(&P.c, who, name);
        P.c.acct = acct;
        P.c.outgoing = out;
        P.c.held = t48_json_true(t48_json_get(j, e, "onhold"), e);
        P.c.secure = t48_json_true(t48_json_get(j, e, "secure"), e);
        P.c.tlspq = t48_json_true(t48_json_get(j, e, "tlspq"), e);
        e2e_sync(&P.c, j, e);
        logmsg("phone: picking up a call that was already there (%s)", type);
        if (!strcmp(type, "ESTABLISHED")) {
            established();
            P.c.t_established -= (long long)(secs * 1000);
        } else {
            set_tone(T48AC_TONE_OFF);
            if (P.route == T48AC_ROUTE_NONE) set_route(route_for_now());
            set_state(PH_OUTGOING);
        }
        return;
    }
    /* and a second one beside it, on hold */
    if (!ours && sync && P.st == PH_INCALL && !P.o_st && !strcmp(type, "ESTABLISHED")) {
        char who[96];
        memset(&P.o, 0, sizeof P.o);
        snprintf(P.o.id, sizeof P.o.id, "%s", id);
        uri_user(peer, who, sizeof who);
        set_peer(&P.o, who, name);
        P.o.acct = acct;
        P.o.outgoing = out;
        P.o.answered = 1;
        P.o.t_established = t48_now_ms() - (long long)(secs * 1000);
        P.o.held = 1;
        P.o.secure = t48_json_true(t48_json_get(j, e, "secure"), e);
        P.o.tlspq = t48_json_true(t48_json_get(j, e, "tlspq"), e);
        e2e_sync(&P.o, j, e);
        P.o_st = O_HELD;
        /* the one the owner was talking to is the one in front */
        if (P.c.held && !t48_json_true(t48_json_get(j, e, "onhold"), e)) {
            struct call t = P.c; P.c = P.o; P.o = t;
            P.c.held = 0;
        }
        changed();
        return;
    }
    /* the far end has transferred us: baresip made the new call itself. Follow it. */
    if (!ours && out && P.st == PH_INCALL && !P.o_st && !strcmp(type, "ESTABLISHED")) {
        char who[96];
        snprintf(P.c.id, sizeof P.c.id, "%s", id);
        uri_user(peer, who, sizeof who);
        set_peer(&P.c, who, name);
        P.c.held = P.c.remote_held = 0;
        /* a new call: what the old one was says nothing about it (below) */
        P.c.secure = P.c.tlspq = 0;
        e2e_clear(&P.c);
        changed();
        ours = 1;
    }
    if (!ours) return;
    /* t48ctrl says on every call event whether its audio is SRTP now; CALL_MENC can come first */
    if (t48_json_get(j, e, "secure") && strcmp(type, "MENC"))
        P.c.secure = t48_json_true(t48_json_get(j, e, "secure"), e);
    /* the key exchange its SIP came over: with the INVITE in, the 2xx out. None (not yet, or its
     * connection gone): not quantum-safe */
    if (strcmp(type, "CLOSED")) {
        int pq = t48_json_get(j, e, "tlsgroup") && t48_json_true(t48_json_get(j, e, "tlspq"), e);
        if (pq != P.c.tlspq) logmsg("phone: the call's SIP is %squantum-safe", pq ? "" : "not ");
        P.c.tlspq = pq;
    }

    if (!strcmp(type, "MENC")) {
        if (menc_secure(param) && !P.c.secure) {
            P.c.secure = 1;
            logmsg("phone: the call's audio is encrypted (%s)", param);
            changed();
        }
    } else if (!strcmp(type, "RINGING")) {
        P.c.ringing = 1;
        set_tone(T48AC_TONE_RINGBACK);
        changed();
    } else if (!strcmp(type, "PROGRESS")) {
        P.c.ringing = 1;
        set_tone(T48AC_TONE_OFF);   /* the far end is sending its own ringing sound */
        changed();
    } else if (!strcmp(type, "ESTABLISHED")) {
        if (P.st != PH_INCALL) established();
    } else if (!strcmp(type, "CLOSED")) {
        call_closed(param);
    } else if (!strcmp(type, "HOLD")) {
        P.c.remote_held = 1;
        changed();
    } else if (!strcmp(type, "RESUME")) {
        P.c.remote_held = 0;
        changed();
    } else if (!strcmp(type, "TRANSFER_FAILED")) {
        snprintf(P.note, sizeof P.note, "Transfer failed");
        P.c.held = 0;               /* baresip takes the call off hold again */
        P.joining = 0;
        changed();
    }
}

void phone_audio_link(int up)
{
    const struct t48ac_state *s = audioc_state();
    if (up && s) {
        for (int i = 1; i < T48AC_VOL_COUNT; i++) audioc_volume(i, P.vol[i]);
        audioc_lift(P.lift);
        if (!P.audio_seen && !P.settled && !P.hook_off && s->route != T48AC_ROUTE_NONE && s->route < T48AC_ROUTE_COUNT &&
            (P.st == PH_IDLE || P.st == PH_INCALL || P.st == PH_OUTGOING)) {
            /* the shell has just started and the service is in the middle of something: keep it */
            P.route = s->route;
            P.muted = s->mute;
            logmsg("phone: the audio service was already on %s", route_names[P.route]);
        } else {
            audioc_route(P.route);
            if (P.muted) audioc_mute(1);
            audioc_tone(P.tone);
            audioc_ring(P.ring, P.ringtone, P.ring_file);
        }
        P.audio_seen = 1;
        update_lamps();
        app_sound_link();
    }
    changed();
}

/* the service's state changed. Nothing on the screen is drawn from it: the
 * screens show what we asked for, and the simulator's checks read it direct. */
void phone_audio_state(void) {}

/* ---------- keys ---------- */

static void auto_check(int later);
static void dial_refresh(void);

static void type_char(int ch)
{
    size_t k = strlen(P.number);
    if (k + 1 < sizeof P.number && k < 40) { P.number[k] = (char)ch; P.number[k + 1] = 0; }
    audioc_key(ch);
    /* + is a 0 held down, and only as the first character */
    P.plus_at = !strcmp(P.number, "0") ? t48_now_ms() + PLUS_MS : 0;
}

/* the 0 was let go before it became + */
static void plus_up(void) { P.plus_at = 0; }

/* the 0 has been held long enough: + in its place */
static void plus_now(void)
{
    P.plus_at = 0;
    if ((P.st != PH_DIAL && !(P.st == PH_INCALL && P.xfer)) || strcmp(P.number, "0")) return;
    snprintf(P.number, sizeof P.number, "+");
    logmsg("phone: 0 held: +");
    if (P.st == PH_DIAL) { auto_check(1); dial_refresh(); }
    else changed();
}

static void do_transfer(void)
{
    if (!P.number[0]) return;
    logmsg("phone: transfer to %s", P.number);
    sipc_cmd("transfer", P.number);
    snprintf(P.note, sizeof P.note, "Transferring to %s", P.number);
    P.c.held = 1;    /* baresip holds the call while it asks */
    P.xfer = 0;
    P.number[0] = 0;
}

static void toggle_mute(void)
{
    if (P.st == PH_INCOMING || (P.o_st == O_WAITING && P.ring)) { set_ring(0); return; }   /* quiet, but still ringing on the screen */
    if (P.st != PH_INCALL && P.st != PH_OUTGOING) return;
    P.muted = !P.muted;
    audioc_mute(P.muted);
    logmsg("phone: microphone %s", P.muted ? "muted" : "live");
}

/* a call left on hold when the handset went down comes back when there is somewhere for its sound */
static void unpark(void)
{
    if (!P.parked || P.st != PH_INCALL || P.route == T48AC_ROUTE_NONE) return;
    P.parked = 0;
    if (P.c.held) { P.c.held = 0; sipc_cmd("resume", P.c.id); }
}

static void toggle_hold(void)
{
    if (P.st != PH_INCALL || P.joining) return;
    if (P.c.held && P.route == T48AC_ROUTE_NONE) set_route(route_for_now());
    P.parked = 0;
    P.c.held = !P.c.held;
    sipc_cmd(P.c.held ? "hold" : "resume", P.c.id);
}

static void redial(void)
{
    if (P.st != PH_IDLE && P.st != PH_DIAL && P.st != PH_ENDED) return;
    for (int i = 0; i < nhist; i++)
        if (hist[i].kind == 'o') { place_call(hist[i].number, route_for_now(), hist[i].acct ? hist[i].acct - 1 : def_acct); return; }
    logmsg("phone: nothing to redial");
}

/* the next account that is switched on, for the dialler */
static void next_account(int step)
{
    if (accts_on() < 2) return;
    do P.dial_acct = (P.dial_acct + MAX_ACCTS + step) % MAX_ACCTS; while (!A[P.dial_acct].on);
}

/* the Message key: call the voicemail number of the account that has messages, or of the usual one */
static void message_key(void)
{
    int a = def_acct;
    if (P.st != PH_IDLE && P.st != PH_DIAL && P.st != PH_ENDED) return;
    for (int i = MAX_ACCTS - 1; i >= 0; i--)
        if (A[i].on && A[i].msgs && A[i].voicemail[0]) a = i;
    if (!A[a].on || !A[a].voicemail[0]) {
        logmsg("phone: Message key: no voicemail number is set (Settings, Accounts)");
        return;
    }
    place_call(A[a].voicemail, route_for_now(), a);
}

void phone_toggle_dnd(void)
{
    P.dnd = !P.dnd;
    cfg_set("phone", "dnd", P.dnd ? "on" : "off");
    logmsg("phone: do not disturb %s", P.dnd ? "on" : "off");
    changed();
}

int phone_dnd(void) { return P.dnd; }

int phone_forwarding(void)
{
    for (int i = 0; i < MAX_ACCTS; i++)
        if (A[i].on && A[i].fwd_always[0]) return 1;
    return 0;
}

int phone_messages(void)
{
    int n = 0;
    for (int i = 0; i < MAX_ACCTS; i++)
        if (A[i].on && A[i].msgs) n += A[i].msgs < 0 ? 1 : A[i].msgs;
    return n;
}

/* Speakerphone or Headset: answer, start, move the sound there, or (pressed
 * again) end, as on any desk phone */
static void route_key(int r)
{
    switch (P.st) {
    case PH_ENDED:
        /* a failed call's tone is still playing there: pressing the key again gives up */
        if (P.route == r && !P.hook_off) { go_idle(); break; }
        /* fall through */
    case PH_IDLE:
        start_dialler(r);
        break;
    case PH_DIAL:
        if (P.number[0] && P.route == T48AC_ROUTE_NONE) place_call(P.number, r, P.dial_acct);
        else if (P.route == r) { if (P.hook_off) set_route(T48AC_ROUTE_HANDSET); else go_idle(); }
        else { set_route(r); if (!P.number[0]) set_tone(T48AC_TONE_DIAL); }
        break;
    case PH_INCOMING:
        answer(r);
        break;
    case PH_OUTGOING:
    case PH_INCALL:
        if (P.route == r) {
            if (P.hook_off) set_route(T48AC_ROUTE_HANDSET);
            else { if (P.o_st) set_route(T48AC_ROUTE_NONE); hang_up(); }
        } else {
            set_route(r);
            unpark();
        }
        break;
    }
}

static void volume_key(int step)
{
    /* the route in use; on hook the ringer, or the sound of the app in front if it has any */
    int which = P.route != T48AC_ROUTE_NONE ? P.route : app_sound() ? T48AC_VOL_APP : T48AC_VOL_RINGER;
    int v = P.vol[which] + step;
    if (v < 0) v = 0;
    if (v > T48AC_VOL_MAX) v = T48AC_VOL_MAX;
    if (v != P.vol[which]) {
        P.vol[which] = v;
        audioc_volume(which, v);
        save_volumes();
    }
    P.vol_shown = which;
    P.vol_until = t48_now_ms() + VOL_SHOW_MS;
}

static void delete_char(void)
{
    size_t k = strlen(P.number);
    if (k) P.number[k - 1] = 0;
}

static void dial_now(void)
{
    if (P.number[0]) place_call(P.number, route_for_now(), P.dial_acct);
}

/* the owner's digit map, or the default if there is none or it is not one */
static const char *dial_map(void)
{
    const char *m = cfg_str("phone", "dialplan", DP_DEFAULT);
    static char warned[256];   /* as long as cfg_str gives, so a map too long is warned of once */
    if (dp_check(m, NULL) < 0) {
        if (strcmp(warned, m)) logmsg("phone: the dial plan in the settings is not a digit map; using the default");
        snprintf(warned, sizeof warned, "%s", m);
        return DP_DEFAULT;
    }
    return m;
}

/* After a key in the dialler: call now if the number is complete, or set the time to call it if nothing more is
 * typed. Only while the sound has somewhere to go: a number typed on the hook waits for the handset or Call.
 * later: after a rub-out or a change of account, which never call at once; the time starts again at most. */
static void auto_check(int later)
{
    int ms = 0;
    P.auto_at = 0;
    if (P.st != PH_DIAL || !P.number[0] || P.route == T48AC_ROUTE_NONE) return;
    /* emergency numbers go at once whatever the map says, even if it allows longer numbers that start with them */
    if (!later && (!strcmp(P.number, "999") || !strcmp(P.number, "112"))) {
        logmsg("phone: emergency number %s", P.number);
        dial_now();
        return;
    }
    switch (dp_match(dial_map(), P.number, &ms)) {
    case DP_NOW:
        if (later) { P.auto_at = t48_now_ms() + DP_TIMER_MS; break; }
        logmsg("phone: the dial plan says %s is complete", P.number);
        dial_now();
        break;
    case DP_TIMER: P.auto_at = t48_now_ms() + ms; break;
    default: break;
    }
}

/* # in the dialler: a key of the number if the map has a place for it there, otherwise Call */
static int hash_is_call(void)
{
    char n[72];
    if (!P.number[0]) return 0;
    snprintf(n, sizeof n, "%s#", P.number);
    return dp_match(dial_map(), n, NULL) == DP_NONE;
}

void phone_key(int code, int down)
{
    int digit = (code >= '0' && code <= '9') || code == T48_KEY_STAR || code == T48_KEY_HASH;
    int number_only = 0;       /* the key changed the dialler's number and nothing else on the screen */
    if (!down) { if (code == '0') plus_up(); return; }
    switch (code) {
    case SK_SPEAKER: route_key(T48AC_ROUTE_SPEAKER); break;
    case SK_HEADSET: route_key(T48AC_ROUTE_HEADSET); break;
    case SK_MUTE: toggle_mute(); break;
    case SK_HOLD: toggle_hold(); break;
    case SK_REDIAL: redial(); break;
    case SK_VOLUP: volume_key(1); break;
    case SK_VOLDOWN: volume_key(-1); break;
    case SK_MESSAGE: message_key(); break;
    case SK_TRANSFER:
        if (P.st != PH_INCALL || P.joining) break;
        if (P.o_st == O_HELD) join_calls();   /* two calls: put them through to each other */
        else if (P.o_st) break;
        else if (P.xfer && P.number[0]) do_transfer();
        else { P.xfer = !P.xfer; P.number[0] = 0; P.note[0] = 0; }
        break;
    default:
        switch (P.st) {
        case PH_IDLE:
            break;
        case PH_DIAL:
            if (code == T48_KEY_HASH && hash_is_call()) {
                dial_now();
            } else if (digit) {
                if (!P.number[0]) set_tone(T48AC_TONE_OFF);
                else number_only = 1;
                type_char(code);
                auto_check(0);
            } else if (code == T48_KEY_OK) {
                dial_now();
            } else if (code == T48_KEY_LEFT || code == T48_KEY_RIGHT) {
                next_account(code == T48_KEY_LEFT ? -1 : 1);
                if (P.auto_at) auto_check(1);   /* the owner is still at it: the time starts again */
            } else if (code == T48_KEY_BACK) {
                if (P.number[0]) {
                    delete_char();
                    number_only = 1;
                    auto_check(1);
                    if (!P.number[0] && P.route != T48AC_ROUTE_NONE) set_tone(T48AC_TONE_DIAL);
                } else {
                    go_idle();
                }
            }
            break;
        case PH_OUTGOING:
            if (code == T48_KEY_BACK) hang_up();
            break;
        case PH_INCOMING:
            if (code == T48_KEY_OK) answer(route_for_now());
            else if (code == T48_KEY_BACK) hang_up();
            break;
        case PH_INCALL:
            if (P.o_st == O_WAITING && (code == T48_KEY_OK || code == T48_KEY_BACK)) {
                if (code == T48_KEY_OK) answer_waiting(); else decline_waiting();
            } else if (P.xfer) {
                if (digit) type_char(code);
                else if (code == T48_KEY_OK) consult();
                else if (code == T48_KEY_BACK) { if (P.number[0]) delete_char(); else P.xfer = 0; }
            } else if (digit) {
                char d[2] = {(char)code, 0};
                size_t k = strlen(P.c.dtmf);
                if (k + 1 >= sizeof P.c.dtmf) { memmove(P.c.dtmf, P.c.dtmf + 1, k); k--; }
                P.c.dtmf[k] = (char)code;
                P.c.dtmf[k + 1] = 0;
                /* in-band: t48audio puts the tone into the call's audio; otherwise baresip sends
                 * it as the account's dtmfmode says (RFC 2833 event or SIP INFO) */
                sipc_cmd(P.c.acct >= 0 && P.c.acct < MAX_ACCTS && A[P.c.acct].inband ? "t48inband" : "sndcode", d);
                audioc_key(code);
            } else if (code == T48_KEY_BACK) {
                P.keypad = 0;
            } else if (code == T48_KEY_OK && P.o_st == O_HELD) {
                swap_calls();
            }
            break;
        case PH_ENDED:
            if (digit) { start_dialler(P.hook_off ? T48AC_ROUTE_HANDSET : T48AC_ROUTE_NONE); set_tone(T48AC_TONE_OFF); type_char(code); auto_check(0); }
            else if (code == T48_KEY_OK || code == T48_KEY_BACK) go_idle();
            break;
        }
    }
    update_lamps();
    if (number_only) dial_refresh();
    else changed();
}

/* The key test wants the screen. A dialler goes, with whatever has been typed in it, if the handset is
 * down (a key held at the idle screen may have opened it); a lifted handset's dialler and a call stay. */
int phone_stand_down(void)
{
    if (P.st == PH_DIAL && !P.hook_off) go_idle();
    return P.st == PH_IDLE;
}

int phone_idle_key(int code)
{
    if ((code >= '0' && code <= '9') || code == T48_KEY_STAR || code == T48_KEY_HASH) {
        /* typing a number with the phone on the hook: no dial tone, nothing is sent until OK or the handset */
        start_dialler(T48AC_ROUTE_NONE);
        type_char(code);
        changed();
        return 1;
    }
    if (code == T48_KEY_UP) { phone_open_history(); return 1; }
    if (code == T48_KEY_LEFT) { contacts_open(NULL); return 1; }
    if (code == T48_KEY_RIGHT) { phone_toggle_dnd(); return 1; }
    return 0;
}

/* put a number in the dialler, ready to call: from the history or the contact list */
void phone_prefill(const char *number, int acct)
{
    char n[64];
    snprintf(n, sizeof n, "%s", number);
    start_dialler(P.hook_off ? T48AC_ROUTE_HANDSET : T48AC_ROUTE_NONE);
    set_tone(T48AC_TONE_OFF);
    snprintf(P.number, sizeof P.number, "%.40s", n);
    P.dial_acct = acct >= 0 && acct < MAX_ACCTS && A[acct].on ? acct : def_acct;
    changed();
}

/* the dialler, set to call from one account: a touch on its line on the idle screen */
void phone_dial_from(int acct)
{
    if (acct < 0 || acct >= MAX_ACCTS || !A[acct].on || P.st != PH_IDLE) return;
    start_dialler(P.hook_off ? T48AC_ROUTE_HANDSET : T48AC_ROUTE_NONE);
    P.dial_acct = acct;
    changed();
}

/* The handset moved while an app has it (override-phone): noted, nothing else */
void phone_hook_quiet(int off_hook)
{
    P.hook_off = off_hook;
    logmsg("phone: handset %s, the app has it", off_hook ? "lifted" : "down");
}

int phone_hook_off(void) { return P.hook_off; }

void phone_hook(int off_hook)
{
    P.hook_off = off_hook;
    logmsg("phone: handset %s", off_hook ? "lifted" : "down");
    if (off_hook) {
        switch (P.st) {
        case PH_IDLE:
        case PH_ENDED:
            start_dialler(T48AC_ROUTE_HANDSET);
            break;
        case PH_DIAL:
            if (P.number[0] && P.route == T48AC_ROUTE_NONE) place_call(P.number, T48AC_ROUTE_HANDSET, P.dial_acct);
            else { set_route(T48AC_ROUTE_HANDSET); if (!P.number[0]) set_tone(T48AC_TONE_DIAL); }
            break;
        case PH_INCOMING:
            answer(T48AC_ROUTE_HANDSET);
            break;
        case PH_OUTGOING:
        case PH_INCALL:
            set_route(T48AC_ROUTE_HANDSET);
            unpark();
            break;
        }
    } else if (P.route == T48AC_ROUTE_HANDSET) {
        /* putting the handset down ends whatever was on it. A call on the speaker or headset carries on. */
        switch (P.st) {
        case PH_OUTGOING:
        case PH_INCALL:
            /* a second call is left as it is: one on hold stays on hold, one waiting rings out loud */
            if (P.o_st) set_route(T48AC_ROUTE_NONE);
            hang_up();
            break;
        case PH_INCOMING:
            set_route(T48AC_ROUTE_NONE);   /* still ringing: back to the loudspeaker */
            break;
        default:
            go_idle();
        }
    }
    update_lamps();
    changed();
}

int phone_timeout(long long now)
{
    long long t = -1;
    if (P.st == PH_ENDED) t = P.t_state + P.ended_ms - now;
    if (P.vol_until && (t < 0 || P.vol_until - now < t)) t = P.vol_until - now;
    if (!P.settled && (t < 0 || P.started + SETTLE_MS - now < t)) t = P.started + SETTLE_MS - now;
    if (P.st == PH_INCALL && (t < 0 || t > 250)) t = 250;   /* the call timer */
    if (P.st == PH_INCOMING && P.c.fwd_at && (t < 0 || P.c.fwd_at - now < t)) t = P.c.fwd_at - now;
    if (P.app_lost) t = 0;
    if (P.o_st == O_WAITING && P.o.fwd_at && (t < 0 || P.o.fwd_at - now < t)) t = P.o.fwd_at - now;
    if (P.plus_at && (t < 0 || P.plus_at - now < t)) t = P.plus_at > now ? P.plus_at - now : 0;
    if (P.auto_at) {
        /* the dialler counts down: the next whole second, or the call */
        long long left = P.auto_at - now, next = left % 1000 ? left % 1000 : 1000;
        if (left < next) next = left;
        if (next < 0) next = 0;   /* already due */
        if (t < 0 || next < t) t = next;
    }
    return t < 0 ? -1 : t > 0 ? (int)t : 0;
}

void phone_tick(long long now)
{
    static long long shown_secs = -1;

    if (P.st == PH_ENDED && now >= P.t_state + P.ended_ms) go_idle();
    if (P.app_lost) {
        P.app_lost = 0;
        if (P.st == PH_INCOMING && !P.app_held) {
            logmsg("phone: the app has gone: the call rings here");
            ring_for(P.c.acct);
            shell_phone_screen(1);
            changed();
        }
    }
    if (P.plus_at && now >= P.plus_at) plus_now();
    /* No answer forwarding */
    if (P.st == PH_INCOMING && P.c.fwd_at && now >= P.c.fwd_at && P.c.id[0]) forward_cur(A[P.c.acct].fwd_noanswer);
    if (P.o_st == O_WAITING && P.o.fwd_at && now >= P.o.fwd_at) { forward_waiting(A[P.o.acct].fwd_noanswer); update_lamps(); changed(); }
    if (P.vol_until && now >= P.vol_until) { P.vol_until = 0; changed(); }
    if (!P.settled && now >= P.started + SETTLE_MS) {
        P.settled = 1;
        /* sound left switched on by a shell that died, and no call to go with it */
        if (P.st == PH_IDLE && P.route != T48AC_ROUTE_NONE) { set_route(T48AC_ROUTE_NONE); update_lamps(); }
    }
    if (P.st == PH_INCALL) {
        long long s = (now - P.c.t_established) / 1000;
        if (s != shown_secs) { shown_secs = s; changed(); }
    }
    if (P.auto_at && P.st == PH_DIAL) {
        static long long shown_left = -1;
        long long left = (P.auto_at - now + 999) / 1000;
        if (now >= P.auto_at) {
            P.auto_at = 0;
            logmsg("phone: no more digits; calling %s", P.number);
            dial_now();
            update_lamps();
            changed();
        } else if (left != shown_left) {
            shown_left = left;
            dial_refresh();
        }
    }
}

/* what the dialler shows while it waits to call by itself: "Dialling in 3 s", or "" */
static const char *auto_text(void)
{
    static char b[32];
    long long left = P.auto_at ? (P.auto_at - t48_now_ms() + 999) / 1000 : 0;
    if (!P.auto_at || P.st != PH_DIAL) return "";
    snprintf(b, sizeof b, "Dialling in %lld s", left < 1 ? 1 : left);
    return b;
}

void phone_init(void)
{
    P.started = t48_now_ms();
    contacts_init();
    load_settings();
    P.dial_acct = def_acct;
    history_load();
    sipc_init(opt.sip);
    audioc_init(opt.audio);
    update_lamps();
}

/* ---------- drawing ---------- */

#define KP_X 496
#define KP_Y 58
#define KP_W 88
#define KP_H 73
#define KP_GAP 8
static const char kp_chars[] = "123456789*0#";

#define ROW_Y 392          /* the row of buttons along the bottom */
#define ROW_H 64
#define FROM_Y 328         /* the dialler's account line, when there is more than one account */
#define FROM_H 46
#define BAN_Y 258          /* in a call: the line about the second call */
#define BAN_H 46

/* plus: the 0 key says that holding it gives +, where a number is being typed rather than tones sent */
static void keypad_draw(int plus)
{
    for (int i = 0; i < 12; i++) {
        char k[2] = {kp_chars[i], 0};
        int x = KP_X + (i % 3) * (KP_W + KP_GAP), y = KP_Y + (i / 3) * (KP_H + KP_GAP);
        ui_key(x, y, KP_W, KP_H, k);
        if (plus && kp_chars[i] == '0')
            t48_text(&ui, x + KP_W / 2 + 16, y + (KP_H - t48_font_big.height) / 2, &t48_font_bold, t48_mix(T->on_key, T->key, 150), "+");
    }
}

static int keypad_hit(int x, int y)
{
    for (int i = 0; i < 12; i++)
        if (ui_inside(x, y, KP_X + (i % 3) * (KP_W + KP_GAP), KP_Y + (i / 3) * (KP_H + KP_GAP), KP_W, KP_H))
            return kp_chars[i] == '*' ? T48_KEY_STAR : kp_chars[i] == '#' ? T48_KEY_HASH : kp_chars[i];
    return 0;
}

/* the tags that say where the sound is and what is switched off; centred on cx, or from x if cx < 0 */
/* the call's audio is SRTP and its keys did not travel in clear (issue #78) */
static int call_encrypted(const struct call *c)
{
    return c->secure && c->acct >= 0 && c->acct < MAX_ACCTS && A[c->acct].keys_safe;
}

/* and quantum-safe to the server: SDES keys, inside TLS with a post-quantum key exchange (docs/sip.md#quantum-safe) */
static int call_pq(const struct call *c)
{
    return call_encrypted(c) && c->tlspq && A[c->acct].sdes_tls;
}

/* end to end, from t48e2e (docs/e2e.md): 2 not verified, 3 verified; only once the audio is up */
static int call_e2e(const struct call *c)
{
    return c->secure && c->e2e >= 2 ? c->e2e : 0;
}

/* a failed code that says someone may be in the middle, rather than a far end with no codes */
static int sas_suspicious(const struct call *c)
{
    return c->sas_fail[0] && strcmp(c->sas_fail, "none") && strcmp(c->sas_fail, "no random seed");
}

/* the code can be confirmed: both sides have it, nothing failed, not yet verified */
static int sas_confirmable(const struct call *c)
{
    return call_e2e(c) == 2 && c->sas[0] && !c->sas_fail[0];
}

static void chips(int cx, int x, int y)
{
    const char *t[6];
    int role[6], n = 0, w = 0;

    if (P.route) { t[n] = route_labels[P.route]; role[n++] = B_GO; }
    if (P.muted) { t[n] = "Muted"; role[n++] = B_STOP; }
    if (P.c.held) { t[n] = "On hold"; role[n++] = B_LIT; }
    if (P.c.remote_held) { t[n] = "Held remotely"; role[n++] = B_LIT; }
    /* SDES over UDP or TCP sends the keys in clear in the SDP: SRTP, but not called encrypted */
    int enc = n;
    if (call_encrypted(&P.c)) { t[n] = "Encrypted"; role[n++] = B_GO; }
    /* quantum-safe to the server (docs/sip.md#quantum-safe), or end to end (docs/e2e.md), which says more;
     * either is encrypted too, so where there is no room for both (the small screen, muted or held) it
     * stands alone */
    int level = call_e2e(&P.c) == 3 || call_e2e(&P.c) == 2 || call_pq(&P.c);
    if (call_e2e(&P.c) == 3) { t[n] = "End to end, verified"; role[n++] = B_GO; }
    else if (call_e2e(&P.c) == 2) { t[n] = "End to end, not verified"; role[n++] = B_LIT; }
    else if (call_pq(&P.c)) { t[n] = "Quantum-safe to server"; role[n++] = B_GO; }
    for (int i = 0; i < n; i++) w += ui_tag_width(t[i]) + (i ? (SMALL ? 14 : 20) : 0);
    if (level && w > SW - 24) {
        w -= ui_tag_width(t[enc]) + (SMALL ? 14 : 20);
        t[enc] = t[enc + 1];
        n--;
    }
    if (cx >= 0) x = cx - w / 2;
    for (int i = 0; i < n; i++) x = ui_tag(x, y, t[i], role[i]);
}

/* a number or name as large as will fit in maxw, centred on cx; the end of a long number is the part kept */
static void big_text(int cx, int y, int maxw, const char *s, uint32_t c)
{
    const t48_font *f = &t48_font_big;
    if (t48_text_width(f, s) > maxw) { f = &t48_font_head; y += 8; }
    while (t48_text_width(f, s) > maxw && s[1]) s++;
    t48_text_centre(&ui, cx, y, f, c, s);
}

/* a line that must be read whole, such as why a call failed: the largest type it fits in, never cut */
static void whole_text(int cx, int y, int maxw, const char *s, uint32_t c)
{
    const t48_font *f = &t48_font_big;
    if (t48_text_width(f, s) > maxw) { f = &t48_font_head; y += 8; }
    if (t48_text_width(f, s) > maxw) { f = &t48_font_bold; y += 4; }
    t48_text_centre(&ui, cx, y, f, c, s);
}

static const char *who(void) { return call_who(&P.c); }

/* "Work (1004@example.com)"; with no label, the short name alone, as a long random user and
 * host would only be cut off */
static void acct_text(int i, char *out, size_t n)
{
    if (i < 0 || i >= MAX_ACCTS || !A[i].used) { snprintf(out, n, "?"); return; }
    if (A[i].label[0]) snprintf(out, n, "%s (%s@%s)", A[i].label, A[i].user, A[i].domain);
    else snprintf(out, n, "%s", A[i].name);
}

/* ---------- the same screens on a small one (480x272): no keypad to touch, as the phone's own is
 * the only way in, and the soft keys in place of the row of buttons ---------- */

#define SM 12   /* the margin */

/* The part of the dialler a key changes: the number, the name it belongs to, the tags and the
 * countdown. Drawn alone, on its own ground, when nothing else has changed (dial_refresh). */
#define DT_SMALL_Y 36
#define DT_SMALL_H (148 - DT_SMALL_Y)
#define DT_Y (KP_Y - 4)
#define DT_W (KP_X - 8)
#define DT_H (FROM_Y - 4 - DT_Y)

static void draw_dial_top_small(void)
{
    t48_fill(&ui, 0, DT_SMALL_Y, SW, DT_SMALL_H, C_BG);
    ui_panel(SM, 38, SW - 2 * SM, 70);
    if (P.number[0]) {
        const char *n = contacts_name(P.number);
        big_text(SW / 2, n ? 38 : 49, SW - 56, P.number, C_TEXT);
        if (n) t48_text_centre(&ui, SW / 2, 82, &t48_font_normal, C_DIM, n);
    } else {
        t48_text_centre(&ui, SW / 2, 56, &t48_font_head, C_FAINT, "Number");
    }
    chips(-1, SM, 116);
    if (!sipc_connected()) t48_text_right(&ui, SW - SM, 117, &t48_font_normal, C_BAD, "No service");
    else if (P.auto_at) t48_text_right(&ui, SW - SM, 117, &t48_font_normal, C_DIM, auto_text());
}

static void draw_dial_top(void)
{
    if (SMALL) { draw_dial_top_small(); return; }
    t48_fill(&ui, 0, DT_Y, DT_W, DT_H, C_BG);
    ui_panel(24, KP_Y, 448, 110);
    if (P.number[0]) {
        const char *n = contacts_name(P.number);
        big_text(248, KP_Y + (n ? 18 : 30), 420, P.number, C_TEXT);
        if (n) t48_text_centre(&ui, 248, KP_Y + 74, &t48_font_normal, C_DIM, n);
    } else {
        t48_text_centre(&ui, 248, KP_Y + 40, &t48_font_head, C_FAINT, "Number");
    }
    chips(-1, 24, KP_Y + 126);
    if (P.auto_at) t48_text_right(&ui, 472, KP_Y + 127, &t48_font_normal, C_DIM, auto_text());
    if (!sipc_connected()) t48_text(&ui, 28, KP_Y + 182, &t48_font_normal, C_BAD, "No service");
}

/* After a key that changed only the number (and so the countdown), on a screen that already shows
 * the dialler with a number in it: that part alone, drawn and sent to the screen. A whole screen
 * costs 29 ms on the phone, most of it filling and copying the 1.5 MB picture; this part 8 ms (docs/phone.md, Speed). */
static void dial_refresh(void)
{
    inband_follow();
    if (P.st != PH_DIAL || !P.number[0] || P.vol_until ||
        !shell_phone_part(draw_dial_top, 0, SMALL ? DT_SMALL_Y : DT_Y, SMALL ? SW : DT_W, SMALL ? DT_SMALL_H : DT_H))
        shell_phone_changed();
}

static void draw_dial_small(void)
{
    ui_header("Dial", 0, 0);
    draw_dial_top_small();
    if (accts_on() > 1) {
        char b[120], a[100];
        enum reg r = A[P.dial_acct].reg;
        struct row_ink ink;
        acct_text(P.dial_acct, a, sizeof a);
        snprintf(b, sizeof b, "From %s", a);
        ui_tile(SM, 150, SW - 2 * SM, 34, 0, &ink);
        ui_lamp(SM + 12, 150 + 11, r == REG_OK ? C_GOOD : r == REG_TRYING ? C_ACCENT : C_BAD);
        t48_text_fit(&ui, SM + 34, 150 + (34 - t48_font_normal.height) / 2, SW - 2 * SM - 90, &t48_font_normal, ink.text, b);
        ui_chevron(SW - SM - 40, 167, 7, -1, 3, ink.dim);
        ui_chevron(SW - SM - 16, 167, 7, 1, 3, ink.dim);
    }
    ui_bar("Call", P.number[0] ? B_GO : B_OFF, "<x", P.number[0] ? B_PLAIN : B_OFF, accts_on() > 1 ? "From" : NULL, B_PLAIN, "Cancel", B_PLAIN);
}

static void draw_outgoing_small(void)
{
    char b[120];
    ui_header(P.consult ? "Asking first" : "Calling", 0, B_LIT);
    big_text(SW / 2, 40, SW - 32, who(), C_TEXT);
    if (P.c.name[0]) t48_text_centre(&ui, SW / 2, 92, &t48_font_normal, C_DIM, P.c.peer);
    t48_text_centre(&ui, SW / 2, 122, &t48_font_normal, C_DIM, P.c.ringing ? "Ringing" : "Connecting");
    b[0] = 0;
    if (P.o_st == O_HELD) snprintf(b, sizeof b, "On hold: %s", call_who(&P.o));
    else if (accts_on() > 1) snprintf(b, sizeof b, "From %s", acct_label(P.c.acct));
    if (b[0]) t48_text_centre(&ui, SW / 2, 150, &t48_font_normal, C_DIM, b);
    chips(SW / 2, 0, 188);
    ui_bar("Speaker", P.route == T48AC_ROUTE_SPEAKER ? B_LIT : B_PLAIN, NULL, 0, NULL, 0, "End", B_STOP);
}

static void draw_incoming_small(void)
{
    ui_header("Incoming call", 0, B_GO);
    big_text(SW / 2, 46, SW - 32, who(), C_TEXT);
    if (P.c.name[0]) t48_text_centre(&ui, SW / 2, 100, &t48_font_normal, C_DIM, P.c.peer);
    if (accts_on() > 1) {
        char b[120], a[100];
        acct_text(P.c.acct, a, sizeof a);
        snprintf(b, sizeof b, "For %s", a);
        if (t48_text_width(&t48_font_normal, b) > SW - 24) t48_text_fit(&ui, 12, 130, SW - 24, &t48_font_normal, C_DIM, b);
        else t48_text_centre(&ui, SW / 2, 130, &t48_font_normal, C_DIM, b);
    }
    if (!P.ring) ui_tag(SW / 2 - ui_tag_width("Silenced") / 2, 172, "Silenced", B_OFF);
    ui_bar("Answer", B_GO, NULL, 0, NULL, 0, "Decline", B_STOP);
}

static void call_time(char *out, size_t n);

/* where the code's Confirm button is on the T48S */
#define CONFIRM_X (SW / 2 + 30)
#define CONFIRM_Y 274
#define CONFIRM_W 150
#define CONFIRM_H 50

static void confirm_code(void)
{
    if (!sas_confirmable(&P.c)) return;
    logmsg("phone: code confirmed");
    sipc_cmd("e2e_confirm", P.c.id);
}

/* end to end's lines on the call screen (docs/e2e.md): a warning, then the code (with its Confirm
 * button on the T48S; a soft key on a small screen), or that there is none. 0 if nothing to say. */
static int e2e_line(int cx, int y, int maxw, int small)
{
    const struct call *c = &P.c;
    char b[80];
    const char *warn = NULL;

    if (!call_e2e(c) && !c->sas_fail[0]) return 0;
    if (sas_suspicious(c)) warn = small ? "Code check failed" : "Code check failed: possible eavesdropper";
    else if (c->key_changed && call_e2e(c) == 2) warn = small ? "Key changed" : "Key changed: compare the code";
    if (small) {
        if (warn && c->sas[0] && !sas_suspicious(c)) snprintf(b, sizeof b, "%s: code %s", warn, c->sas);
        else if (warn) snprintf(b, sizeof b, "%s", warn);
        else if (c->sas[0]) snprintf(b, sizeof b, "Code %s", c->sas);
        else if (c->sas_fail[0]) snprintf(b, sizeof b, "No code from the far end");
        else return 0;
        const t48_font *f = warn || c->sas[0] ? &t48_font_bold : &t48_font_normal;
        uint32_t ink = warn ? C_BAD : c->sas[0] ? C_TEXT : C_DIM;
        if (t48_text_width(f, b) <= maxw) t48_text_centre(&ui, cx, y, f, ink, b);
        else t48_text_fit(&ui, (SW - maxw) / 2, y, maxw, f, ink, b);
        return 1;
    }
    if (!warn && !c->sas[0] && !c->sas_fail[0]) return 0;
    if (warn) t48_text_centre(&ui, cx, y, &t48_font_normal, C_BAD, warn);
    if (c->sas[0] && !sas_suspicious(c)) {
        snprintf(b, sizeof b, "Code %s", c->sas);
        if (sas_confirmable(c)) {
            t48_text_right(&ui, CONFIRM_X - 24, CONFIRM_Y + (CONFIRM_H - t48_font_head.height) / 2, &t48_font_head, C_TEXT, b);
            ui_btn(CONFIRM_X, CONFIRM_Y, CONFIRM_W, CONFIRM_H, "Confirm", B_GO);
        } else {
            t48_text_centre(&ui, cx, CONFIRM_Y + (CONFIRM_H - t48_font_head.height) / 2, &t48_font_head, C_DIM, b);
        }
    } else if (!warn) {
        t48_text_centre(&ui, cx, CONFIRM_Y + 12, &t48_font_normal, C_DIM, "No code from the far end");
    }
    (void)maxw;
    return 1;
}

static void draw_incall_small(void)
{
    char t[24], b[120];
    struct row_ink ink;

    call_time(t, sizeof t);
    ui_header(P.xfer ? "Transfer to" : P.c.held ? "On hold" : "In call", 0, P.c.held ? B_LIT : B_GO);
    if (P.xfer) {
        ui_panel(SM, 38, SW - 2 * SM, 60);
        if (P.number[0]) big_text(SW / 2, 44, SW - 56, P.number, C_TEXT);
        else t48_text_centre(&ui, SW / 2, 52, &t48_font_head, C_FAINT, "Number");
        t48_text_centre(&ui, SW / 2, 108, &t48_font_bold, C_TEXT, who());
        t48_text_centre(&ui, SW / 2, 134, &t48_font_head, C_DIM, t);
        chips(SW / 2, 0, 184);
        ui_bar("Transfer", P.number[0] ? B_GO : B_OFF, "Ask first", P.number[0] ? B_FIRST : B_OFF,
               "<x", P.number[0] ? B_PLAIN : B_OFF, "Cancel", B_PLAIN);
        return;
    }
    big_text(SW / 2, 34, SW - 32, who(), C_TEXT);
    if (P.c.name[0]) t48_text_centre(&ui, SW / 2, 84, &t48_font_normal, C_DIM, P.c.peer);
    t48_text_centre(&ui, SW / 2, P.c.name[0] ? 108 : 94, &t48_font_big, P.c.held ? C_DIM : C_TEXT, t);
    if (P.o_st) {
        /* the line about the second call: who is waiting, or who is on hold */
        snprintf(b, sizeof b, "%s: %s", P.o_st == O_WAITING ? "Call waiting" : "On hold", call_who(&P.o));
        ui_tile(SM, 162, SW - 2 * SM, 34, 0, &ink);
        ui_lamp(SM + 12, 162 + 11, P.o_st == O_WAITING ? C_GOOD : C_ACCENT);
        t48_text_fit(&ui, SM + 34, 162 + (34 - t48_font_bold.height) / 2, SW - 2 * SM - 46, &t48_font_bold, ink.text, b);
    } else if (e2e_line(SW / 2, 168, SW - 2 * SM, 1)) {
        /* the code, or why there is none (docs/e2e.md) */
    } else if (P.note[0]) {
        t48_text_centre(&ui, SW / 2, 168, &t48_font_normal, C_DIM, P.note);
    } else if (P.c.dtmf[0]) {
        /* the tones sent, as they are keyed */
        ui_panel(SM, 162, SW - 2 * SM, 34);
        t48_text_centre(&ui, SW / 2, 162 + (34 - t48_font_bold.height) / 2, &t48_font_bold, C_TEXT, P.c.dtmf);
    } else if (P.parked) {
        t48_text_centre(&ui, SW / 2, 168, &t48_font_normal, C_DIM, "Lift handset to resume");
    }
    chips(SW / 2, 0, 208);
    if (P.o_st == O_WAITING) ui_bar("Answer", B_GO, "Decline", B_STOP, NULL, 0, "End", B_STOP);
    else if (P.o_st == O_HELD && !P.joining) ui_bar("Swap", B_FIRST, "Join", B_FIRST, "Mute", P.muted ? B_LIT : B_PLAIN, "End", B_STOP);
    else if (sas_confirmable(&P.c)) ui_bar("Mute", P.muted ? B_LIT : B_PLAIN, "Hold", P.c.held ? B_LIT : B_PLAIN, "Confirm", B_GO, "End", B_STOP);
    else ui_bar("Mute", P.muted ? B_LIT : B_PLAIN, "Hold", P.c.held ? B_LIT : B_PLAIN, "Transfer", B_PLAIN, "End", B_STOP);
}

static void draw_ended_small(void)
{
    ui_header("Call", 0, 0);
    whole_text(SW / 2, 62, SW - 32, P.ended, C_TEXT);
    if (hist[0].number[0] && nhist) {
        const char *n = hist_name(&hist[0]);
        t48_text_centre(&ui, SW / 2, 122, t48_text_width(&t48_font_head, n) > SW - 24 ? &t48_font_normal : &t48_font_head, C_DIM, n);
    }
    if (P.ended_detail[0]) t48_text_centre(&ui, SW / 2, 166, &t48_font_normal, C_DIM, P.ended_detail);
}

static void hang_up_now(void) { hang_up(); update_lamps(); changed(); }

/* a soft key on the dialler or a call screen: what its label says */
void phone_soft(int b)
{
    switch (P.st) {
    case PH_DIAL:
        if (b == 0) phone_key(T48_KEY_OK, 1);
        else if (b == 1) { if (P.number[0]) phone_key(T48_KEY_BACK, 1); }
        else if (b == 2) { if (accts_on() > 1) phone_key(T48_KEY_RIGHT, 1); }
        else { go_idle(); changed(); }
        break;
    case PH_OUTGOING:
        if (b == 0) phone_key(SK_SPEAKER, 1);
        else if (b == 3) hang_up_now();
        break;
    case PH_INCOMING:
        if (b == 0) phone_key(T48_KEY_OK, 1);
        else if (b == 3) phone_key(T48_KEY_BACK, 1);
        break;
    case PH_INCALL:
        if (P.xfer) {
            if (b == 0) { if (P.number[0]) { do_transfer(); changed(); } }
            else if (b == 1) phone_key(T48_KEY_OK, 1);
            else if (b == 2) { delete_char(); changed(); }
            else { P.xfer = 0; P.number[0] = 0; changed(); }
        } else if (b == 3) {
            hang_up_now();
        } else if (P.o_st == O_WAITING) {
            if (b == 0) answer_waiting(); else if (b == 1) decline_waiting(); else break;
            update_lamps();
            changed();
        } else if (P.o_st == O_HELD && !P.joining) {
            if (b == 0) swap_calls(); else if (b == 1) join_calls(); else { phone_key(SK_MUTE, 1); break; }
            update_lamps();
            changed();
        } else if (b == 2 && sas_confirmable(&P.c)) {
            confirm_code();
        } else {
            phone_key(b == 0 ? SK_MUTE : b == 1 ? SK_HOLD : SK_TRANSFER, 1);
        }
        break;
    default:
        break;
    }
}

static void draw_dial(void)
{
    if (SMALL) { draw_dial_small(); return; }
    ui_header("Dial", 0, 0);
    draw_dial_top();
    if (accts_on() > 1) {
        char b[120], a[100];
        enum reg r = A[P.dial_acct].reg;
        struct row_ink ink;
        acct_text(P.dial_acct, a, sizeof a);
        snprintf(b, sizeof b, "From %s", a);
        ui_tile(24, FROM_Y, 448, FROM_H, 0, &ink);
        ui_lamp(40, FROM_Y + FROM_H / 2 - 6, r == REG_OK ? C_GOOD : r == REG_TRYING ? C_ACCENT : C_BAD);
        t48_text_fit(&ui, 62, FROM_Y + (FROM_H - t48_font_normal.height) / 2, 340, &t48_font_normal, ink.text, b);
        ui_chevron(424, FROM_Y + FROM_H / 2, 7, -1, 3, ink.dim);
        ui_chevron(448, FROM_Y + FROM_H / 2, 7, 1, 3, ink.dim);
    }
    keypad_draw(1);
    ui_btn(24, ROW_Y, 216, ROW_H, "Call", P.number[0] ? B_GO : B_OFF);
    ui_btn(252, ROW_Y, 108, ROW_H, "<x", P.number[0] ? B_PLAIN : B_OFF);
    ui_btn(372, ROW_Y, 100, ROW_H, "Cancel", B_PLAIN);
}

static void draw_outgoing(void)
{
    char b[120];
    if (SMALL) { draw_outgoing_small(); return; }
    ui_header(P.consult ? "Asking first" : "Calling", 0, B_LIT);
    big_text(SW / 2, 104, 720, who(), C_TEXT);
    if (P.c.name[0]) t48_text_centre(&ui, SW / 2, 160, &t48_font_head, C_DIM, P.c.peer);
    t48_text_centre(&ui, SW / 2, 212, &t48_font_normal, C_DIM, P.c.ringing ? "Ringing" : "Connecting");
    if (P.o_st == O_HELD) {
        snprintf(b, sizeof b, "On hold: %s", call_who(&P.o));
        t48_text_centre(&ui, SW / 2, 246, &t48_font_normal, C_DIM, b);
    } else if (accts_on() > 1) {
        snprintf(b, sizeof b, "From %s", acct_label(P.c.acct));
        t48_text_centre(&ui, SW / 2, 246, &t48_font_normal, C_DIM, b);
    }
    chips(SW / 2, 0, 296);
    ui_btn(180, ROW_Y, 200, ROW_H, "Speaker", P.route == T48AC_ROUTE_SPEAKER ? B_LIT : B_PLAIN);
    ui_btn(420, ROW_Y, 200, ROW_H, "End", B_STOP);
}

static void draw_incoming(void)
{
    if (SMALL) { draw_incoming_small(); return; }
    ui_header("Incoming call", 0, B_GO);
    big_text(SW / 2, 112, 720, who(), C_TEXT);
    if (P.c.name[0]) t48_text_centre(&ui, SW / 2, 172, &t48_font_head, C_DIM, P.c.peer);
    if (accts_on() > 1) {
        char b[120], a[100];
        acct_text(P.c.acct, a, sizeof a);
        snprintf(b, sizeof b, "For %s", a);
        t48_text_centre(&ui, SW / 2, 228, &t48_font_normal, C_DIM, b);
    }
    if (!P.ring) ui_tag(SW / 2 - ui_tag_width("Silenced") / 2, 280, "Silenced", B_OFF);
    ui_btn(120, 372, 260, 76, "Answer", B_GO);
    ui_btn(420, 372, 260, 76, "Decline", B_STOP);
}

static void call_time(char *out, size_t n)
{
    long long s = (t48_now_ms() - P.c.t_established) / 1000;
    if (s < 0) s = 0;
    if (s >= 3600) snprintf(out, n, "%lld:%02lld:%02lld", s / 3600, s / 60 % 60, s % 60);
    else snprintf(out, n, "%02lld:%02lld", s / 60, s % 60);
}

/* the line about the second call: who is waiting, or who is on hold */
static void draw_banner(int side)
{
    char b[120];
    int w = side ? 448 : SW - 48;
    struct row_ink ink;
    if (!P.o_st) return;
    snprintf(b, sizeof b, "%s: %s", P.o_st == O_WAITING ? "Call waiting" : "On hold", call_who(&P.o));
    ui_tile(24, BAN_Y, w, BAN_H, 0, &ink);
    ui_lamp(40, BAN_Y + BAN_H / 2 - 6, P.o_st == O_WAITING ? C_GOOD : C_ACCENT);
    t48_text_fit(&ui, 64, BAN_Y + (BAN_H - t48_font_bold.height) / 2, side ? w - 60 : 460, &t48_font_bold, ink.text, b);
    if (side) return;
    if (P.o_st == O_WAITING) {
        ui_btn(548, BAN_Y + 4, 108, BAN_H - 8, "Answer", B_GO);
        ui_btn(664, BAN_Y + 4, 108, BAN_H - 8, "Decline", B_STOP);
    } else if (!P.joining) {
        ui_btn(548, BAN_Y + 4, 108, BAN_H - 8, "Swap", B_FIRST);
        ui_btn(664, BAN_Y + 4, 108, BAN_H - 8, "Join", B_FIRST);
    }
}

static void draw_incall(void)
{
    char t[24];
    int e2e_drawn = 0;
    int side = P.keypad || P.xfer;       /* the keypad takes the right of the screen */
    int cx = side ? 248 : SW / 2, maxw = side ? 440 : 720;

    if (SMALL) { draw_incall_small(); return; }
    call_time(t, sizeof t);
    ui_header(P.xfer ? "Transfer to" : P.c.held ? "On hold" : "In call", 0, P.c.held ? B_LIT : B_GO);
    if (P.xfer) {
        ui_panel(24, KP_Y, 448, 110);
        if (P.number[0]) big_text(cx, KP_Y + 30, 420, P.number, C_TEXT);
        else t48_text_centre(&ui, cx, KP_Y + 40, &t48_font_head, C_FAINT, "Number");
        t48_text_centre(&ui, cx, 196, &t48_font_bold, C_TEXT, who());
        t48_text_centre(&ui, cx, 226, &t48_font_head, C_DIM, t);
    } else if (side) {
        big_text(cx, 66, maxw, who(), C_TEXT);
        t48_text_centre(&ui, cx, 128, &t48_font_big, P.c.held ? C_DIM : C_TEXT, t);
        if (P.c.dtmf[0]) {
            ui_panel(24, 196, 448, 56);
            t48_text_centre(&ui, cx, 196 + (56 - t48_font_head.height) / 2, &t48_font_head, C_TEXT, P.c.dtmf);
        }
    } else {
        big_text(cx, 60, maxw, who(), C_TEXT);
        if (P.c.name[0]) t48_text_centre(&ui, cx, 112, &t48_font_normal, C_DIM, P.c.peer);
        t48_text_centre(&ui, cx, 142, &t48_font_huge, P.c.held ? C_DIM : C_TEXT, t);
    }
    if (side) keypad_draw(P.xfer);
    if (P.o_st && !P.xfer) {
        draw_banner(side);
        if (P.note[0]) t48_text_centre(&ui, cx, 362, &t48_font_small, C_DIM, P.note);
    } else if (!side && e2e_line(cx, 248, maxw, 0)) {
        /* the code and its Confirm button, or why there is none (docs/e2e.md); the tags move down */
        e2e_drawn = 1;
    } else if (P.note[0]) {
        t48_text_centre(&ui, cx, 276, &t48_font_normal, C_DIM, P.note);
    } else if (P.parked && !side) {
        t48_text_centre(&ui, cx, 276, &t48_font_normal, C_DIM, "Lift handset to resume");
    }
    chips(cx, 0, e2e_drawn ? 342 : 318);

    if (P.xfer) {
        ui_btn(24, ROW_Y, 132, ROW_H, "Transfer", P.number[0] ? B_GO : B_OFF);
        ui_btn(164, ROW_Y, 132, ROW_H, "Ask first", P.number[0] ? B_FIRST : B_OFF);
        ui_btn(304, ROW_Y, 80, ROW_H, "<x", P.number[0] ? B_PLAIN : B_OFF);
        ui_btn(392, ROW_Y, 80, ROW_H, "Cancel", B_PLAIN);
        return;
    }
    static const char *const label[6] = {"Mute", "Hold", "Keypad", "Speaker", "Transfer", "End"};
    for (int i = 0; i < 6; i++) {
        int on = (i == 0 && P.muted) || (i == 1 && P.c.held) || (i == 2 && P.keypad) || (i == 3 && P.route == T48AC_ROUTE_SPEAKER);
        ui_btn(24 + i * 127, ROW_Y, 117, ROW_H, label[i], i == 5 ? B_STOP : on ? B_LIT : B_PLAIN);
    }
}

static void draw_ended(void)
{
    if (SMALL) { draw_ended_small(); return; }
    ui_header("Call", 0, 0);
    whole_text(SW / 2, 120, SW - 48, P.ended, C_TEXT);
    if (hist[0].number[0] && nhist) t48_text_centre(&ui, SW / 2, 196, &t48_font_head, C_DIM, hist_name(&hist[0]));
    if (P.ended_detail[0]) t48_text_centre(&ui, SW / 2, 250, &t48_font_normal, C_DIM, P.ended_detail);
}

void phone_draw(void)
{
    ui_clear(P.st == PH_INCOMING ? T->ground_ring : P.st == PH_INCALL && P.c.held ? T->ground_hold :
             P.st == PH_INCALL || P.st == PH_OUTGOING ? T->ground_call : C_BG);
    switch (P.st) {
    case PH_IDLE: break;
    case PH_DIAL: draw_dial(); break;
    case PH_OUTGOING: draw_outgoing(); break;
    case PH_INCOMING: draw_incoming(); break;
    case PH_INCALL: draw_incall(); break;
    case PH_ENDED: draw_ended(); break;
    }
}

void phone_draw_overlay(void)
{
    char b[8];
    struct row_ink ink;
    if (!P.vol_until) return;
    int w = SMALL ? 320 : 400, step = SMALL ? 19 : 24;
    int x = SMALL ? (SW - w) / 2 : 200, y = SMALL ? BAR_Y - 84 : 300, h = 76, v = P.vol[P.vol_shown];
    ui_popup(x, y, w, h, B_PLAIN);
    ui_dialog_ink(&ink);
    t48_text(&ui, x + 20, y + 12, &t48_font_bold, ink.text, vol_labels[P.vol_shown]);
    snprintf(b, sizeof b, "%d", v);
    t48_text_right(&ui, x + w - 20, y + 12, &t48_font_bold, ink.text, b);
    for (int i = 0; i < T48AC_VOL_MAX; i++)
        t48_fill(&ui, x + 20 + i * step, y + 46, step - 4, 14, i < v ? ink.text : t48_mix(ink.text, ui_ground(), 200));
}

/* a finger lifted: a 0 held on the keypad is let go */
void phone_touch_up(void) { plus_up(); }

void phone_touch(int x, int y)
{
    int k;
    if (SMALL) return;   /* the soft keys' labels are its buttons */
    switch (P.st) {
    case PH_DIAL:
        if ((k = keypad_hit(x, y))) phone_key(k, 1);
        else if (ui_inside(x, y, 24, ROW_Y, 216, ROW_H)) phone_key(T48_KEY_OK, 1);
        else if (ui_inside(x, y, 252, ROW_Y, 108, ROW_H)) { if (P.number[0]) phone_key(T48_KEY_BACK, 1); }
        else if (ui_inside(x, y, 372, ROW_Y, 100, ROW_H)) { go_idle(); changed(); }
        else if (accts_on() > 1 && ui_inside(x, y, 24, FROM_Y, 448, FROM_H)) phone_key(T48_KEY_RIGHT, 1);
        break;
    case PH_OUTGOING:
        if (ui_inside(x, y, 180, ROW_Y, 200, ROW_H)) phone_key(SK_SPEAKER, 1);
        else if (ui_inside(x, y, 420, ROW_Y, 200, ROW_H)) { hang_up(); changed(); }
        break;
    case PH_INCOMING:
        if (ui_inside(x, y, 120, 372, 260, 76)) phone_key(T48_KEY_OK, 1);
        else if (ui_inside(x, y, 420, 372, 260, 76)) phone_key(T48_KEY_BACK, 1);
        break;
    case PH_INCALL:
        if ((P.keypad || P.xfer) && (k = keypad_hit(x, y))) { phone_key(k, 1); break; }
        if (P.xfer) {
            if (ui_inside(x, y, 24, ROW_Y, 132, ROW_H)) { do_transfer(); changed(); }
            else if (ui_inside(x, y, 164, ROW_Y, 132, ROW_H)) phone_key(T48_KEY_OK, 1);
            else if (ui_inside(x, y, 304, ROW_Y, 80, ROW_H)) { delete_char(); changed(); }
            else if (ui_inside(x, y, 392, ROW_Y, 80, ROW_H)) { P.xfer = 0; P.number[0] = 0; changed(); }
            break;
        }
        if (!P.o_st && !P.keypad && sas_confirmable(&P.c) && ui_inside(x, y, CONFIRM_X, CONFIRM_Y, CONFIRM_W, CONFIRM_H)) {
            confirm_code();
            break;
        }
        if (P.o_st && !P.keypad && ui_inside(x, y, 548, BAN_Y, 108, BAN_H)) {
            if (P.o_st == O_WAITING) answer_waiting(); else swap_calls();
            update_lamps();
            changed();
            break;
        }
        if (P.o_st && !P.keypad && ui_inside(x, y, 664, BAN_Y, 108, BAN_H)) {
            if (P.o_st == O_WAITING) decline_waiting(); else join_calls();
            update_lamps();
            changed();
            break;
        }
        for (int i = 0; i < 6; i++) {
            if (!ui_inside(x, y, 24 + i * 127, ROW_Y, 117, ROW_H)) continue;
            switch (i) {
            case 0: phone_key(SK_MUTE, 1); break;
            case 1: phone_key(SK_HOLD, 1); break;
            case 2: P.keypad = !P.keypad; changed(); break;
            case 3:
                /* the button moves the sound to the loudspeaker and back; it never hangs up */
                if (P.route != T48AC_ROUTE_SPEAKER) { set_route(T48AC_ROUTE_SPEAKER); unpark(); }
                else if (P.hook_off) set_route(T48AC_ROUTE_HANDSET);
                update_lamps();
                changed();
                break;
            case 4: phone_key(SK_TRANSFER, 1); break;
            case 5: hang_up(); update_lamps(); changed(); break;
            }
        }
        break;
    case PH_ENDED:
        go_idle();
        changed();
        break;
    case PH_IDLE:
        break;
    }
}

/* ---------- call history ---------- */

#define HIST_BTN_Y 400
#define HIST_BTN_H 56

void phone_open_history(void)
{
    P.hist_sel = 0;
    P.hist_confirm = 0;
    if (P.missed) {
        hist_seen = (long long)time(NULL);
        count_missed();
        history_save();
        update_lamps();
    }
    shell_show_history(1);
}

void phone_draw_history(void)
{
    time_t now = time(NULL);
    struct tm today, tm;

    localtime_r(&now, &today);
    ui_clear(C_BG);
    ui_header("Calls", 1, 0);
    if (!nhist) {
        t48_text_centre(&ui, SW / 2, SMALL ? (HEAD_H + BAR_Y - t48_font_head.height) / 2 : 200, &t48_font_head, C_DIM, "No calls");
        ui_bar(NULL, 0, NULL, 0, NULL, 0, "Back", B_PLAIN);
        return;
    }
    if (P.hist_sel >= nhist) P.hist_sel = nhist - 1;
    int top = P.hist_sel >= HIST_ROWS ? P.hist_sel - HIST_ROWS + 1 : 0, several = accts_on() > 1;
    for (int r = 0; r < HIST_ROWS && top + r < nhist; r++) {
        const struct hist *h = &hist[top + r];
        int y = 54 + r * 52, selected = top + r == P.hist_sel;
        char when[32], dur[16] = "";
        const char *name = hist_name(h);
        time_t t = (time_t)h->when;
        struct row_ink ink;

        localtime_r(&t, &tm);
        strftime(when, sizeof when, tm.tm_yday == today.tm_yday && tm.tm_year == today.tm_year ? "%H:%M" : "%e %b %H:%M", &tm);
        if (h->secs) snprintf(dur, sizeof dur, "%d:%02d", h->secs / 60, h->secs % 60);
        if (SMALL) {
            /* which way, who, when */
            int ty = SROW_Y(r) + (SROW_H - t48_font_normal.height) / 2, ww = t48_text_width(&t48_font_small, when);
            ui_row(8, SROW_Y(r), SW - 16, SROW_H, selected, &ink);
            t48_text(&ui, 18, ty, &t48_font_bold, selected ? ink.text : h->kind == 'm' ? C_BAD : h->kind == 'o' ? C_DIM : C_GOOD,
                     h->kind == 'm' ? "Missed" : h->kind == 'o' ? "Out" : "In");
            t48_text_fit(&ui, 94, ty, SW - 94 - ww - 30, &t48_font_normal, ink.text, name);
            t48_text_right(&ui, SW - 18, SROW_Y(r) + (SROW_H - t48_font_small.height) / 2, &t48_font_small, ink.dim, when);
            continue;
        }
        ui_row(16, y, SW - 32, 46, selected, &ink);
        t48_text(&ui, 36, y + 12, &t48_font_bold, selected ? ink.text : h->kind == 'm' ? C_BAD : h->kind == 'o' ? C_DIM : C_GOOD,
                 h->kind == 'm' ? "Missed" : h->kind == 'o' ? "Out" : "In");
        t48_text_fit(&ui, 130, y + 12, several ? 250 : 380, &t48_font_normal, ink.text, name);
        if (strcmp(name, h->number)) {
            int w = t48_text_width(&t48_font_normal, name);
            if (w < (several ? 150 : 260)) t48_text_fit(&ui, 130 + w + 14, y + 15, (several ? 250 : 380) - w - 14, &t48_font_small, ink.dim, h->number);
        }
        if (several && h->acct >= 1 && h->acct <= MAX_ACCTS && A[h->acct - 1].used)
            t48_text_fit(&ui, 392, y + 15, 150, &t48_font_small, ink.dim, acct_label(h->acct - 1));
        t48_text_right(&ui, 620, y + 12, &t48_font_normal, ink.dim, dur);
        t48_text_right(&ui, SW - 34, y + 12, &t48_font_normal, ink.dim, when);
    }
    if (SMALL) {
        int known = contacts_name(hist[P.hist_sel].number) != NULL;
        if (nhist > HIST_ROWS) {
            char b[24];
            snprintf(b, sizeof b, "%d/%d", P.hist_sel + 1, nhist);
            t48_text_right(&ui, HEAD_NOTE_X, (HEAD_H - t48_font_bold.height) / 2, &t48_font_bold, T->on_head_dim, b);
        }
        if (P.hist_confirm) {
            ui_ask("Clear all calls?", NULL, NULL, B_STOP);
            ui_bar(NULL, 0, NULL, 0, "Cancel", B_PLAIN, "Clear", B_STOP);
        } else {
            ui_bar("Dial", B_GO, known ? "Saved" : "Add", known ? B_OFF : B_PLAIN, "Delete", B_PLAIN, "Clear", B_PLAIN);
        }
        return;
    }
    if (P.hist_confirm) {
        t48_text(&ui, 24, HIST_BTN_Y + (HIST_BTN_H - t48_font_bold.height) / 2, &t48_font_bold, C_TEXT, "Clear all calls?");
        ui_btn(416, HIST_BTN_Y, 170, HIST_BTN_H, "Cancel", B_PLAIN);
        ui_btn(596, HIST_BTN_Y, 188, HIST_BTN_H, "Clear", B_STOP);
    } else {
        int known = contacts_name(hist[P.hist_sel].number) != NULL;
        ui_btn(16, HIST_BTN_Y, 180, HIST_BTN_H, "Dial", B_GO);
        ui_btn(206, HIST_BTN_Y, 200, HIST_BTN_H, known ? "In contacts" : "Add contact", known ? B_OFF : B_PLAIN);
        ui_btn(416, HIST_BTN_Y, 170, HIST_BTN_H, "Delete", B_PLAIN);
        ui_btn(596, HIST_BTN_Y, 188, HIST_BTN_H, "Clear all", B_PLAIN);
    }
}

static void history_pick(int i)
{
    char n[64];
    int acct;
    if (i < 0 || i >= nhist) return;
    snprintf(n, sizeof n, "%s", hist[i].number);
    acct = hist[i].acct ? hist[i].acct - 1 : def_acct;
    shell_show_history(0);
    phone_prefill(n, acct);
}

static void history_delete(int i)
{
    if (i < 0 || i >= nhist) return;
    memmove(hist + i, hist + i + 1, sizeof hist[0] * (size_t)(nhist - i - 1));
    nhist--;
    if (P.hist_sel >= nhist && P.hist_sel > 0) P.hist_sel--;
    count_missed();
    history_save();
    update_lamps();
}

void phone_history_key(int code)
{
    if (P.hist_confirm) {
        if (code == T48_KEY_OK) { nhist = 0; P.hist_sel = 0; count_missed(); history_save(); update_lamps(); }
        if (code == T48_KEY_OK || code == T48_KEY_BACK) P.hist_confirm = 0;
        changed();
        return;
    }
    if (code == T48_KEY_UP && P.hist_sel > 0) P.hist_sel--;
    else if (code == T48_KEY_DOWN && P.hist_sel < nhist - 1) P.hist_sel++;
    else if (code == T48_KEY_OK) { history_pick(P.hist_sel); return; }
    else if (code == T48_KEY_BACK) { shell_show_history(0); return; }
    changed();
}

/* the row of buttons under the list, or the soft keys: Dial, Add contact, Delete, Clear all */
static void history_button(int b)
{
    if (b == 0) {
        history_pick(P.hist_sel);
    } else if (b == 1) {
        if (!contacts_name(hist[P.hist_sel].number)) {
            char n[64], name[64];
            snprintf(n, sizeof n, "%s", hist[P.hist_sel].number);
            snprintf(name, sizeof name, "%s", hist[P.hist_sel].name);
            shell_show_history(0);
            contacts_open_add(n, name);
        }
    } else if (b == 2) {
        history_delete(P.hist_sel);
        changed();
    } else {
        P.hist_confirm = 1;
        changed();
    }
}

void phone_history_touch(int x, int y)
{
    int top = P.hist_sel >= HIST_ROWS ? P.hist_sel - HIST_ROWS + 1 : 0;
    if (!nhist) return;
    if (SMALL) {
        for (int r = 0; !P.hist_confirm && r < HIST_ROWS && top + r < nhist; r++)
            if (ui_inside(x, y, 8, SROW_Y(r), SW - 16, SROW_STEP)) {
                if (top + r == P.hist_sel) history_pick(top + r);
                else { P.hist_sel = top + r; changed(); }
                return;
            }
        return;
    }
    if (P.hist_confirm) {
        if (ui_inside(x, y, 596, HIST_BTN_Y, 188, HIST_BTN_H)) phone_history_key(T48_KEY_OK);
        else if (ui_inside(x, y, 416, HIST_BTN_Y, 170, HIST_BTN_H)) phone_history_key(T48_KEY_BACK);
        return;
    }
    for (int r = 0; r < HIST_ROWS && top + r < nhist; r++)
        if (ui_inside(x, y, 16, 54 + r * 52, SW - 32, 46)) {
            /* a touch chooses; a touch on the one already chosen puts its number in the dialler */
            if (top + r == P.hist_sel) history_pick(top + r);
            else { P.hist_sel = top + r; changed(); }
            return;
        }
    if (ui_inside(x, y, 16, HIST_BTN_Y, 180, HIST_BTN_H)) history_button(0);
    else if (ui_inside(x, y, 206, HIST_BTN_Y, 200, HIST_BTN_H)) history_button(1);
    else if (ui_inside(x, y, 416, HIST_BTN_Y, 170, HIST_BTN_H)) history_button(2);
    else if (ui_inside(x, y, 596, HIST_BTN_Y, 188, HIST_BTN_H)) history_button(3);
}

/* a soft key is a touch on the button above it: Dial, Add contact, Delete, Clear all */
void phone_history_soft(int b)
{
    static const int mid[4] = {16 + 90, 206 + 100, 416 + 85, 596 + 94};
    if (SMALL) {
        /* as the labels say */
        if (!nhist) { if (b == 3) shell_show_history(0); }
        else if (P.hist_confirm) { if (b >= 2) phone_history_key(b == 3 ? T48_KEY_OK : T48_KEY_BACK); }
        else history_button(b & 3);
        return;
    }
    phone_history_touch(mid[b & 3], HIST_BTN_Y + HIST_BTN_H / 2);
}

/* ---------- for the idle screen and the simulator ---------- */

int phone_missed(void) { return P.missed; }

static void acct_status(int i, char *out, size_t n, uint32_t *colour, const char *name)
{
    *colour = C_DIM;
    if (acct_pq_bad(i)) { snprintf(out, n, "%s: not quantum-safe", name); *colour = C_BAD; }
    else if (A[i].reg == REG_OK && A[i].tlspq && A[i].pq_ready)
        snprintf(out, n, "%s: %s", name, A[i].pq_level == 3 ? "verified" : A[i].pq_level == 2 ? "end to end" : "to server"),
            *colour = C_GOOD;
    else if (A[i].reg == REG_OK) { snprintf(out, n, "%s", name); *colour = C_GOOD; }
    else if (A[i].reg == REG_FAIL) { snprintf(out, n, "%s: not registered", name); *colour = C_BAD; }
    else if (A[i].reg == REG_TRYING) { snprintf(out, n, "%s: registering", name); *colour = C_ACCENT; }
    else snprintf(out, n, "%s: off", name);
}

/* the usual account and how it stands, for the status bar */
void phone_account_text(char *out, size_t n, uint32_t *colour)
{
    char acc[140];
    *colour = C_DIM;
    if (A[def_acct].used) snprintf(acc, sizeof acc, "%s", A[def_acct].name);
    else snprintf(acc, sizeof acc, "Account");
    /* Quantum-safe only on an account t48-sip will not start: baresip may not be running at all */
    if (A[def_acct].on && A[def_acct].pq_only && !A[def_acct].pq_ready) acct_status(def_acct, out, n, colour, acc);
    else if (!opt.sip || !sipc_connected()) { snprintf(out, n, "No service"); *colour = C_BAD; }
    else if (!A[def_acct].on || (A[def_acct].reg == REG_NONE && !acct_pq_bad(def_acct))) snprintf(out, n, "No account");
    else acct_status(def_acct, out, n, colour, acc);
}

/* How many accounts are switched on, and for the k-th of them (from 0) a short
 * line for the idle screen and a colour for its dot. Returns the account's
 * number, 1 to 16, or 0 if there is no k-th. */
int phone_account_line(int k, char *out, size_t n, uint32_t *colour, int *is_default)
{
    for (int i = 0; i < MAX_ACCTS; i++) {
        if (!A[i].on || k--) continue;
        acct_status(i, out, n, colour, acct_label(i));
        if (!sipc_connected()) *colour = C_BAD;
        if (A[i].msgs) {
            size_t at = strlen(out);
            if (A[i].msgs > 0) snprintf(out + at, n - at, "  (%d new)", A[i].msgs);
            else snprintf(out + at, n - at, "  (new)");
        }
        *is_default = i == def_acct;
        return i + 1;
    }
    return 0;
}

int phone_accounts(void) { return accts_on(); }
int phone_account_default(void) { return def_acct; }

static const char *under(char *b)
{
    for (char *p = b; *p; p++) if (*p == ' ') *p = '_';
    return b[0] ? b : "-";
}

const char *phone_state(const char *key)
{
    static char b[96];
    const struct t48ac_state *a = audioc_state();

    if (!strcmp(key, "phone")) return ph_names[P.st];
    if (!strcmp(key, "route")) return route_names[P.route];
    if (!strcmp(key, "mute")) return P.muted ? "1" : "0";
    if (!strcmp(key, "hold")) return P.c.held ? "1" : "0";
    if (!strcmp(key, "secure")) return P.c.secure ? "1" : "0";
    if (!strcmp(key, "encrypted")) return call_encrypted(&P.c) ? "1" : "0";
    if (!strcmp(key, "quantumsafe")) return call_pq(&P.c) ? "1" : "0";
    /* end to end (docs/e2e.md): none, e2e or verified; the code, or -; and why there is none */
    if (!strcmp(key, "e2e")) return call_e2e(&P.c) == 3 ? "verified" : call_e2e(&P.c) == 2 ? "e2e" : "none";
    if (!strcmp(key, "sas")) return P.c.sas[0] ? P.c.sas : "-";
    if (!strcmp(key, "confirmable")) return sas_confirmable(&P.c) ? "1" : "0";
    if (!strcmp(key, "sasfail")) return P.c.sas_fail[0] ? P.c.sas_fail : "-";
    if (!strcmp(key, "keychanged")) return P.c.key_changed ? "1" : "0";
    if (!strcmp(key, "keypad")) return P.keypad ? "1" : "0";
    if (!strcmp(key, "xfer")) return P.xfer ? "1" : "0";
    if (!strcmp(key, "number")) return P.number[0] ? P.number : "-";
    if (!strcmp(key, "autodial")) {
        if (!P.auto_at) return "off";
        snprintf(b, sizeof b, "%lld", (P.auto_at - t48_now_ms() + 999) / 1000);
        return b;
    }
    if (!strcmp(key, "peer")) return P.c.peer[0] ? P.c.peer : "-";
    if (!strcmp(key, "name")) { snprintf(b, sizeof b, "%s", P.c.name); return under(b); }
    if (!strcmp(key, "dtmf")) return P.c.dtmf[0] ? P.c.dtmf : "-";
    if (!strcmp(key, "ended")) { snprintf(b, sizeof b, "%s", P.ended); return under(b); }
    if (!strcmp(key, "ended.detail")) { snprintf(b, sizeof b, "%s", P.ended_detail); return under(b); }
    if (!strcmp(key, "note")) { snprintf(b, sizeof b, "%s", P.note); return under(b); }
    /* the second call */
    if (!strcmp(key, "other")) return other_names[P.o_st];
    if (!strcmp(key, "other.peer")) return P.o_st && P.o.peer[0] ? P.o.peer : "-";
    if (!strcmp(key, "other.name")) { snprintf(b, sizeof b, "%s", P.o_st ? P.o.name : ""); return under(b); }
    if (!strcmp(key, "consult")) return P.consult ? "1" : "0";
    if (!strcmp(key, "parked")) return P.parked ? "1" : "0";
    if (!strcmp(key, "dnd")) return P.dnd ? "on" : "off";
    if (!strcmp(key, "fwd")) return phone_forwarding() ? "on" : "off";
    if (!strcmp(key, "messages")) { snprintf(b, sizeof b, "%d", phone_messages()); return b; }
    /* accounts: "reg" is the usual one's, "reg.2" the second's; "acct" the one in use, 1 to 16 */
    if (!strcmp(key, "reg") || !strncmp(key, "reg.", 4)) {
        int i = key[3] ? atoi(key + 4) - 1 : def_acct;
        if (i < 0 || i >= MAX_ACCTS || !A[i].on) return "none";
        return A[i].reg == REG_OK ? "ok" : A[i].reg == REG_FAIL ? "fail" : A[i].reg == REG_TRYING ? "trying" : "none";
    }
    /* quantum-safe, account N (docs/sip.md#quantum-safe): yes, bad (quantum-safe only and it is not), or no */
    if (!strncmp(key, "pq.", 3)) {
        int i = atoi(key + 3) - 1;
        if (i < 0 || i >= MAX_ACCTS || !A[i].on) return "no";
        return acct_pq_bad(i) ? "bad" : A[i].reg == REG_OK && A[i].tlspq && A[i].pq_ready ?
               (A[i].pq_level == 3 ? "verified" : A[i].pq_level == 2 ? "e2e" : "yes") : "no";
    }
    if (!strcmp(key, "accounts")) { snprintf(b, sizeof b, "%d", accts_on()); return b; }
    /* what the screens call account N, and the status bar's line */
    if (!strncmp(key, "acct.name.", 10)) { snprintf(b, sizeof b, "%s", acct_label(atoi(key + 10) - 1)); return under(b); }
    if (!strcmp(key, "acct.line")) { uint32_t c; phone_account_text(b, sizeof b, &c); return under(b); }
    if (!strcmp(key, "acct.default")) { snprintf(b, sizeof b, "%d", def_acct + 1); return b; }
    if (!strcmp(key, "acct")) {
        snprintf(b, sizeof b, "%d", (P.st == PH_IDLE || P.st == PH_DIAL || P.st == PH_ENDED ? P.dial_acct : P.c.acct) + 1);
        return b;
    }
    if (!strcmp(key, "sip")) return sipc_connected() ? "up" : "down";
    if (!strcmp(key, "audio")) return audioc_connected() && a ? "up" : "down";
    if (!strcmp(key, "missed")) { snprintf(b, sizeof b, "%d", P.missed); return b; }
    if (!strcmp(key, "history")) { snprintf(b, sizeof b, "%d", nhist); return b; }
    if (!strcmp(key, "history.sel")) { snprintf(b, sizeof b, "%d", P.hist_sel); return b; }
    if (!strcmp(key, "last")) { if (!nhist) return "-"; snprintf(b, sizeof b, "%c:%s", hist[0].kind, hist[0].number); return b; }
    if (!strcmp(key, "last.acct")) { snprintf(b, sizeof b, "%d", nhist ? hist[0].acct : 0); return b; }
    if (!strcmp(key, "last.name")) { snprintf(b, sizeof b, "%s", nhist ? hist_name(&hist[0]) : ""); return under(b); }
    if (!strncmp(key, "vol.", 4)) {
        for (int i = 1; i < T48AC_VOL_COUNT; i++)
            if (!strcmp(key + 4, vol_keys[i])) { snprintf(b, sizeof b, "%d", P.vol[i]); return b; }
        return NULL;
    }
    if (!strncmp(key, "led.", 4)) return leds_state(key + 4);
    /* what the audio service itself says, not what we asked for */
    if (!strncmp(key, "audio.", 6)) {
        int v = -1;
        if (!a) return "?";
        key += 6;
        if (!strcmp(key, "route")) return a->route < T48AC_ROUTE_COUNT ? route_names[a->route] : "?";
        if (!strcmp(key, "mute")) v = a->mute;
        else if (!strcmp(key, "tone")) v = a->tone;
        else if (!strcmp(key, "ring")) v = a->ring;
        else if (!strcmp(key, "ringtone")) v = a->ringtone;
        else if (!strcmp(key, "call")) v = a->call;
        else if (!strcmp(key, "app")) v = a->app;
        else if (!strcmp(key, "app.sound")) v = a->app_sound;
        else if (!strcmp(key, "mic")) v = a->mic;
        else if (!strcmp(key, "mic.live")) v = a->mic_live;
        else if (!strcmp(key, "approute")) return a->approute < T48AC_ROUTE_COUNT ? route_names[a->approute] : "?";
        else if (!strcmp(key, "lift")) v = a->lift;
        else if (!strncmp(key, "vol.", 4)) {
            for (int i = 1; i < T48AC_VOL_COUNT; i++)
                if (!strcmp(key + 4, vol_keys[i])) v = i == T48AC_VOL_APP ? a->vol_app : a->vol[i];
        }
        if (v < 0) return NULL;
        snprintf(b, sizeof b, "%d", v);
        return b;
    }
    return NULL;
}
