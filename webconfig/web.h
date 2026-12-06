// SPDX-License-Identifier: AGPL-3.0-or-later
/* t48-web: shared declarations. See docs/web.md. */
#ifndef T48_WEB_H
#define T48_WEB_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include "shell.h"   /* the settings store (config.c), the manifests, and where things live (opt) */

/* where the web page's own things are, beside the shell's (opt) */
struct web_options {
    const char *listen;   /* ADDRESS:PORT to listen on, for tests; NULL: the interface's own address */
    const char *iface;    /* the LAN interface */
    int port;
    const char *appcmd;   /* t48-app */
    const char *keep;     /* t48-access's folder of things that are kept: ssh/authorized_keys */
    const char *update;   /* t48-update */
    const char *restart;  /* what restarts the phone */
    const char *sip;      /* baresip's control socket (t48ctrl) */
    int https_port;       /* HTTPS, once a certificate is installed (docs/web.md#https) */
};
extern struct web_options wopt;

#define MAX_FIELDS 96
#define MAX_BODY (512 * 1024)
#define MAX_RINGTONE_BODY (2 * 1024 * 1024)   /* /accounts/ringtone: ten seconds of 44.1 kHz stereo WAV */
#define MAX_APP_FILE_BODY (APP_FILE_MAX + 64 * 1024)   /* /apps/file: an app's file (shell.h), and the form around it */
#define DRAIN_BODY (16 * 1024 * 1024)         /* a ringtone bigger than that is read and dropped, to say so on the page */

struct session {
    char token[65];       /* the cookie; "" for a free slot */
    char csrf[65];        /* goes in every form */
    char ip[48];
    long long last;       /* when it was last used, ms */
    char flash[400];      /* what the last change did, shown once on the next page */
    int flash_bad;
    int secure;           /* its cookie was last set over HTTPS */
};

/* a connection: plain, or TLS once tls_accept has done the handshake */
struct ssl_st;
struct conn {
    int fd;
    struct ssl_st *ssl;   /* NULL: plain HTTP */
};

struct req {
    struct conn c;
    char method[8], path[128], query[256], host[128], origin[200], cookie[600], ctype[200];
    char peer[48];
    char *body;
    size_t blen;
    struct { const char *name, *value; size_t len; } f[MAX_FIELDS];   /* len: of value, which may hold zero bytes (a file) */
    int nf;
    struct session *s;    /* NULL: not paired */
    int too_big;          /* a ringtone or an app's file over its limit: read, dropped, and said so */
};

/* ---------- wav.c ---------- */

/* a WAV file as a custom ringtone: 16 kHz mono samples (malloc'd), ten
 * seconds at most (*cut says it was longer). 0, or -1 and a reason */
int wav_to_ringtone(const unsigned char *in, size_t len, int16_t **out, size_t *n, int *cut, const char **why);

/* ---------- http.c ---------- */

/* the page being made. %s is escaped for HTML, %r is put in as it is, %d an
 * int, %l a long, %u a string for a URL, %% a percent sign */
void H(const char *fmt, ...);
void raw(const char *s, size_t n);
void page_reset(void);                                     /* start again with nothing: for a download */
extern int log_quiet;                                      /* 1: say nothing, while the shell's own code is at work */
const char *form(const struct req *r, const char *name);   /* "" if the form has no such field, or it holds a zero byte */
const char *form_bytes(const struct req *r, const char *name, size_t *len);   /* a file as it came; NULL if there is none */
const char *query(const struct req *r, const char *name);  /* the same for the address's ?a=b; good until the next call */
void flash(struct req *r, int bad, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void send_page(struct req *r, int status);                 /* what H() has made, as HTML */
void send_file(struct req *r, const char *type, const char *filename);   /* the same, as a download */
void redirect(struct req *r, const char *where);
void page_refresh(int seconds);                            /* this page asks for itself again, for one that shows progress */
void page_begin(struct req *r, const char *title, const char *nav);
void page_end(struct req *r);
void form_begin(struct req *r, const char *action, const char *more);   /* with the CSRF field in it */
int sessions_count(void);
void sessions_forget_others(const struct session *keep);
void web_stop_soon(void);                                  /* after this answer has gone: leave */
const char *web_url(void);
struct webcert;
const char *web_https_state(void);                         /* on, off, broken, seed: as in the status file */
const struct webcert *web_cert(void);                      /* the HTTPS certificate as last looked at (docs/web.md#https) */
int web_acme_busy(void);                                   /* the ACME client is asking for one now */
void web_acme_stop(void);                                  /* stop it and wait for it: an upload wins */
void web_cert_reload(void);                                /* look at the folder again now, after a change */
void redirect_plain(struct req *r, const char *path);      /* to path over plain HTTP, at the name the browser used */

/* run a program and wait up to wait_ms for it; its output (both kinds) in out.
 * The exit status, or -1. With wait_ms 0 it is left running by itself, after
 * delay seconds. */
int run_program(char *const argv[], int wait_ms, char *out, size_t outn, int delay);
void run_apply(const char *what, int wait_ms, int delay);
int save_file(const char *path, const char *text, int mode);   /* atomic; 0 or -1 */
char *load_file(const char *path, size_t max);                 /* malloc'd, or NULL */

/* ---------- tls.c: HTTPS (docs/web.md#https) ---------- */

int tls_load(const char *dir);           /* (re)load the folder's certificate and key if they changed; 1 if HTTPS can be served */
int tls_ready(void);
int tls_broken(void);                     /* a certificate is installed but its key or file is no good */
int tls_accept(struct conn *c, long long deadline_ms);   /* the handshake; 0, or -1 */
void tls_close(struct conn *c);
ssize_t conn_recv(struct conn *c, void *buf, size_t n, long long deadline_ms);   /* >0, 0 at the end, -1 */
int conn_send(struct conn *c, const void *p, size_t n, long long deadline_ms);  /* all of it: 0, or -1 */
const char *tls_error(void);             /* OpenSSL's last error, one line */
/* an uploaded certificate chain and its key (PEM), checked and put in the folder. 0, or -1 and why */
int tls_upload(const char *dir, const char *chain, size_t clen, const char *key, size_t klen, const char **why);
#ifdef OPENSSL_X509_H
/* a chain and its key into the folder, the state file saying where they came from. 0, or -1 and why */
int tls_store(const char *dir, STACK_OF(X509) *chain, EVP_PKEY *key, const char *source, const char *directory, long long tried,
              const char **why);
#endif

/* ---------- acme.c: the ACME client, in a child process ---------- */

/* Ask the CA at directory for a certificate for ip (and the DNS name it resolves back to, if
 * any), answering HTTP-01 through files in chal_dir; certs: the owner's trusted roots. On
 * success the certificate and key are in dir; either way the state file says how it went. 0 or -1 */
int acme_run(const char *dir, const char *directory, const char *ip, const char *chal_dir, const char *certs);
void acme_dns_name(const char *ip, char *out, size_t n);
int tls_rng_ready(void);                 /* the random number generator is seeded: keys can be made */

/* ---------- ctrl.c ---------- */

/* a command to baresip over t48ctrl: 0 and its data in out; -2 and its reason
 * in out; -1 when there is no phone service */
int sip_cmd(const char *command, const char *params, char *out, size_t outn);

/* ---------- pages.c ---------- */

struct route {
    const char *method, *path;
    void (*handler)(struct req *r);
};
extern const struct route routes[];
void page_overview(struct req *r);

const char *web_theme(void);   /* the theme the phone is in, for <html data-theme> */

/* ---------- assets.c ---------- */

extern const char asset_css[], asset_js[];
struct asset_font { const char *name; const unsigned char *data; unsigned len; };   /* served as /fonts/NAME */
extern const struct asset_font asset_fonts[];   /* the last has no name */

#endif
