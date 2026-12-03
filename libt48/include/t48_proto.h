// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * The T48 app protocol, API level 9: what goes over the socket between the
 * shell and an app. The written description is docs/app-protocol.md; this
 * header is the same thing for C programs.
 *
 * Every message is a 4-byte header followed by `len` bytes of payload. All
 * numbers are little endian. A side that receives a type it does not know
 * skips it.
 */
#ifndef T48_PROTO_H
#define T48_PROTO_H

#include <stdint.h>

/* 2 added THEME and the font file; a level 1 app or shell skips both.
 * 3 added flipping (FLIPINFO, FLIP, FLIPPED, the flip buffers), times on KEY
 * and TOUCH, and the soft keys; an older app or shell sees none of it.
 * 4 added sound (the sound ring); nothing on the socket changed.
 * 5 added the lamps (LAMPS, LAMP_PATTERN), for an app with the "lamps" permission.
 * 6 added screens of other sizes: HELLO's flags, and the screen's own size for an
 * app whose manifest says "screen": "any". An older app takes the HELLO it knows.
 * 7 added the microphone (the mic ring, MIC), for an app with the "audio-in" permission;
 * and the phone keys (HOOK, SPEAKER, HEADSET, MUTE, HOLD, TRANSFER, REDIAL and
 * MESSAGE as KEY), ROUTE, and incoming calls shown by the app (CALLS, CALL,
 * CALL_DO), for an app with the "override-phone" permission.
 * 8 added serial ports (PORT, PORT_OPEN, PORT_OPENED, an open port passed over the
 * socket), for an app with the "serial" permission.
 * 9 added modules, which only the manifest and the environment describe.
 * 10 added the app's own volume: VOLUME, and VOLUP and VOLDOWN as KEY to an app
 * that has sent it. An older shell skips VOLUME and keeps the volume keys. */
#define T48_API_LEVEL 10
#define T48_API_MODULES 9   /* the level a module needs ("module_of" in its manifest): older shells refuse it */

/* The shell starts the app with these in its environment. */
#define T48_ENV_SOCKET "T48_SOCKET_FD"   /* number of the socket file descriptor */
#define T48_ENV_BUFFER "T48_BUFFER_FD"   /* number of the screen buffer file descriptor */
#define T48_ENV_APP_ID "T48_APP_ID"      /* the id from the manifest */
#define T48_ENV_APP_DATA "T48_APP_DATA"  /* the app's own writable folder */
#define T48_ENV_MODULES "T48_MODULES"    /* level 9: the folders of the app's installed modules, with colons between; unset for none */
#define T48_ENV_FONTS "T48_FONTS_FD"     /* level 2: number of the font file's descriptor (struct t48_fonts_hdr) */
#define T48_ENV_FLIP "T48_FLIP_FD"       /* level 3: number of the flip buffers' descriptor (struct t48_msg_flipinfo) */
#define T48_ENV_SOUND "T48_SOUND_FD"     /* level 4: number of the sound ring's descriptor (struct t48_sound_ring);
                                          * only for an app whose manifest has the "audio-out" permission */
#define T48_ENV_MIC "T48_MIC_FD"         /* level 7: number of the microphone ring's descriptor (struct t48_mic_ring);
                                          * only for an app whose manifest has the "audio-in" permission */

struct t48_msg_hdr {
    uint16_t type;
    uint16_t len;   /* payload bytes after this header */
};

/* shell to app */
#define T48_MSG_HELLO 1     /* struct t48_msg_hello; always first */
#define T48_MSG_SETTING 2   /* "key=value", no terminator; zero or more, before START */
#define T48_MSG_START 3     /* no payload: the app is in front, draw now */
#define T48_MSG_KEY 4       /* struct t48_msg_key */
#define T48_MSG_TOUCH 5     /* struct t48_msg_touch */
#define T48_MSG_PAUSE 6     /* no payload: off the screen; frozen after one second */
#define T48_MSG_RESUME 7    /* no payload: in front again, redraw everything */
#define T48_MSG_QUIT 8      /* no payload: exit within one second or be killed */
#define T48_MSG_THEME 9     /* level 2: struct t48_msg_theme; before START, and whenever the owner changes the look */
#define T48_MSG_FLIPINFO 10 /* level 3: struct t48_msg_flipinfo; before START */
#define T48_MSG_FLIPPED 11  /* level 3: struct t48_msg_flipped: the answer to FLIP */
#define T48_MSG_CALL 12     /* level 7: struct t48_msg_call: a call is ringing, or has gone (to an app that sent CALLS 1) */
#define T48_MSG_PORT 13         /* level 8: struct t48_msg_port: a serial port came or went */
#define T48_MSG_PORT_OPENED 14  /* level 8: struct t48_msg_port_opened, the answer to PORT_OPEN; the port with it */

/* app to shell */
#define T48_MSG_READY 0x81   /* struct t48_msg_ready; the answer to START */
#define T48_MSG_DAMAGE 0x82  /* struct t48_msg_rect: this part of the buffer changed */
#define T48_MSG_PAUSED 0x83  /* no payload: optional answer to PAUSE, "freeze me now" */
/* 0x84 is not used */
#define T48_MSG_FLIP 0x85    /* level 3: struct t48_msg_flip: show this flip buffer at the next refresh */
#define T48_MSG_LAMPS 0x86         /* level 5: struct t48_msg_lamps: these lamps to these levels now, those back to the phone */
#define T48_MSG_LAMP_PATTERN 0x87  /* level 5: struct t48_msg_lamp_pattern, then its keys: the shell fades these lamps by itself */

#define T48_MSG_MIC 0x88           /* level 7: struct t48_msg_mic: start or stop the microphone */
#define T48_MSG_ROUTE 0x89         /* level 7: struct t48_msg_route: where the app is heard and hears from */
#define T48_MSG_CALLS 0x8a         /* level 7: struct t48_msg_calls: the app shows incoming calls itself, or not */
#define T48_MSG_CALL_DO 0x8b       /* level 7: struct t48_msg_call_do: answer or reject the ringing call, ring or not */
#define T48_MSG_PORT_OPEN 0x8c     /* level 8: struct t48_msg_port_open: give me this serial port */
#define T48_MSG_VOLUME 0x8d        /* level 10: struct t48_msg_volume: play my sound at this volume */

#define T48_FORMAT_XRGB8888 0  /* one 32-bit word per pixel, 0x00RRGGBB */

struct t48_msg_hello {
    uint16_t api;       /* the shell's API level */
    uint16_t width;     /* pixels */
    uint16_t height;
    uint16_t format;    /* T48_FORMAT_* */
    uint32_t stride;    /* bytes from one row to the next */
    uint32_t size;      /* bytes to map from the buffer descriptor */
    uint32_t flags;     /* level 6: T48_HELLO_*; a shell older than that sends the message without it */
};
#define T48_HELLO_V1_SIZE 16   /* the message before level 6 */
#define T48_HELLO_TOUCH 1      /* the screen takes touches */
#define T48_HELLO_SOFTKEYS 2   /* there are four soft keys under the screen (T48_KEY_SOFT1 to 4) */
#define T48_HELLO_PHONE 4      /* level 7: this app has the phone keys ("override-phone") */

struct t48_msg_ready {
    uint16_t api;       /* the API level the app was written for */
};

struct t48_msg_key {
    uint16_t code;      /* T48_KEY_* */
    uint8_t state;      /* 1 pressed, 0 released */
    uint8_t pad;
};

struct t48_msg_touch {
    uint8_t state;      /* T48_TOUCH_* */
    uint8_t pad;
    int16_t x, y;       /* screen pixels */
};

/* Level 3. An app that answered READY with 3 or more gets KEY and TOUCH in
 * these longer forms: the same start, then when it happened, in microseconds
 * of CLOCK_MONOTONIC. */
struct t48_msg_key3 {
    uint16_t code;
    uint8_t state;
    uint8_t pad[5];
    uint64_t time_us;
};

struct t48_msg_touch3 {
    uint8_t state;
    uint8_t pad;
    int16_t x, y;
    uint16_t pad2;
    uint64_t time_us;
};

/* Flipping (level 3). T48_ENV_FLIP names a descriptor holding `count` pictures
 * of the screen one after another, each `size` bytes, laid out as HELLO says
 * (width, height, stride, format). The app draws a whole picture into one and
 * sends FLIP; the shell shows it at the screen's next refresh, without
 * tearing, and answers FLIPPED. On the phone the screen is pointed at the
 * buffer itself: nothing is copied. count 0: this shell cannot flip. */
struct t48_msg_flipinfo {
    uint16_t count;     /* buffers */
    uint16_t pad;
    uint32_t size;      /* bytes from one buffer to the next */
    uint32_t period_us; /* one refresh of the screen, in microseconds */
};

struct t48_msg_flip {
    uint16_t buffer;    /* 0 to count - 1 */
    uint16_t pad;
};

struct t48_msg_flipped {
    uint16_t buffer;    /* the buffer of the FLIP this answers */
    uint16_t pad;
    uint32_t frame;     /* the screen's refreshes, counted: a step of more than one is a missed refresh */
    uint64_t time_us;   /* when it reached the screen: microseconds of CLOCK_MONOTONIC */
};

/* Lamps (level 5), for an app whose manifest has the "lamps" permission, while
 * it is in front. A lamp the app has set is the app's until it gives it back,
 * is paused or goes; the phone then shows on it what it would have shown all
 * along. PAUSE takes every lamp back at once: set them again after RESUME.
 * Levels are 0 to 255 as the eye takes them, so a fade is a plain count. A
 * lamp that can only be on or off is on from 128. */
#define T48_LAMP_MESSAGE 0   /* red, at the top right of the case; on or off only, and slow: a few changes a second */
#define T48_LAMP_HEADSET 1   /* green, in the Headset key */
#define T48_LAMP_MUTE 2      /* red, in the Mute key, under Headset */
#define T48_LAMP_SPEAKER 3   /* green, in the Speaker key, under Mute */
#define T48_LAMPS 4
#define T48_LAMP_KEYS 32     /* the most keys in one pattern */

struct t48_msg_lamps {
    uint8_t set;                /* bit n: lamp n to level[n], now; a pattern on it ends */
    uint8_t release;            /* bit n: lamp n back to the phone */
    uint8_t level[T48_LAMPS];
};

/* A pattern: from where the lamp is now, a straight fade to each key's level
 * over that key's time, one after another. ms 0 is a jump. At the end the lamp
 * stays at the last level, or with T48_LAMP_LOOP starts again from the first
 * key. The shell does the fading, fifty steps a second. */
#define T48_LAMP_LOOP 1

struct t48_lamp_key {
    uint16_t ms;                /* how long the fade to this level takes */
    uint8_t level;
    uint8_t pad;
};

struct t48_msg_lamp_pattern {
    uint8_t mask;               /* bit n: lamp n runs this pattern, all in step */
    uint8_t flags;              /* T48_LAMP_* */
    uint16_t count;             /* keys that follow: 1 to T48_LAMP_KEYS */
    /* struct t48_lamp_key key[count] */
};

/* Serial ports (level 8), for an app whose manifest has the "serial" permission
 * and that answered READY with 8 or more. After READY the shell sends a PORT
 * for each USB serial port that is plugged in, and another whenever one comes
 * or goes. The app asks for one by its id with PORT_OPEN; the shell opens it
 * and answers PORT_OPENED, with the open port passed alongside on the socket
 * (SCM_RIGHTS) when the result is T48_PORT_OK. It is then the app's: an
 * ordinary terminal, raw, 8 bits, no parity, one stop bit, the modem lines
 * ignored, at the speed it had; set it with termios. Nobody else can open it
 * while the app has it. It closes when the app does, or goes. An id is not
 * used again while the shell runs: a port taken out and put back has a new
 * one. Strings are NUL padded, and empty when the device does not say. */
#define T48_PORT_OK 0        /* the port comes with this message */
#define T48_PORT_GONE 1      /* no port has that id now */
#define T48_PORT_FAILED 2    /* it could not be opened */
#define T48_PORT_REFUSED 3   /* the app has not got the "serial" permission */

struct t48_msg_port {
    uint16_t id;
    uint8_t present;        /* 1: plugged in; 0: gone (only id is filled in) */
    uint8_t iface;          /* the USB interface it is on, for a device with more than one port */
    uint16_t vid, pid;      /* the USB vendor and product */
    char name[16];          /* the kernel's name for it: "ttyUSB0", "ttyACM0" */
    char driver[16];        /* "ftdi_sio", "ch341-uart", "cp210x", "pl2303", "cdc_acm" */
    char manufacturer[32];  /* as the device says */
    char product[32];
    char serial[32];
};

struct t48_msg_port_open {
    uint16_t id;
    uint16_t pad;
};

struct t48_msg_port_opened {
    uint16_t id;
    uint16_t result;        /* T48_PORT_* */
};

/* The look: colours by what they are for, shapes, and the font family. A later
 * level may add to the end: take the part you know. Colours are 0x00RRGGBB. */
#define T48_EDGE_NONE 0     /* a key or a plain button is a flat fill */
#define T48_EDGE_OUTLINE 1  /* it has a one-pixel outline */
#define T48_EDGE_LIP 2      /* it has a darker lip under it, like a key cap */
#define T48_ROWS_BLOCK 0    /* each row of a list is a box */
#define T48_ROWS_RULED 1    /* rows are parted by rules */
#define T48_ROWS_SOFT 2     /* each row is a slightly lighter box */

struct t48_msg_theme {
    char name[16];          /* "switchboard", "directory" or "twotone", NUL padded */
    char font[16];          /* the family to use from the font file: "b612", "plex", "figtree" */
    uint8_t radius;         /* corners of buttons and boxes, in pixels */
    uint8_t key_radius;     /* corners of a keypad key; 100 is a round key */
    uint8_t edge;           /* T48_EDGE_* */
    uint8_t rows;           /* T48_ROWS_* */
    uint8_t head_rule;      /* 1: a rule under the header */
    uint8_t dark;           /* 1: light ink on a dark ground */
    uint8_t pad[2];
    uint32_t bg, panel, line;                /* the ground, a quiet box on it, a rule */
    uint32_t text, dim, faint;               /* ink on the ground */
    uint32_t key, on_key, on_key_dim;        /* a key or plain button, and ink on it */
    uint32_t edge_colour;                    /* the outline, for T48_EDGE_OUTLINE */
    uint32_t accent, on_accent;              /* lit: switched on, or wants attention */
    uint32_t good, on_good, bad, on_bad;     /* go and stop */
    uint32_t sel, on_sel, on_sel_dim;        /* the selected row */
    uint32_t head, on_head, on_head_dim;     /* the header */
    uint32_t first, on_first;                /* the one button that matters most */
    uint32_t ground_ring, ground_call, ground_hold;   /* the shell's ground while a call rings, is up, is held */
};

/* The font file (T48_ENV_FONTS): map it read-only. This header, then `families`
 * of struct t48_fonts_family, then the tables they point at. Offsets are from
 * the start of the file. A face's glyphs are 95 of struct t48_fonts_glyph, for
 * ASCII 32 to 126; its coverage is one byte a pixel, 0 to 255, row by row. */
#define T48_FONTS_MAGIC "T48F"
enum { T48_FACE_TINY, T48_FACE_SMALL, T48_FACE_NORMAL, T48_FACE_BOLD, T48_FACE_MONO, T48_FACE_HEAD, T48_FACE_BIG,
       T48_FACE_HUGE, T48_FACES };   /* 12 fixed, 15, 19, 19 bold, 15 fixed, 26 bold, 40 bold, 104 bold (digits only) */

struct t48_fonts_hdr {
    char magic[4];
    uint16_t version;       /* 1 */
    uint16_t families;
};

struct t48_fonts_family {
    char name[16];
    struct {
        int16_t ascent, height;     /* pixels above the baseline; from one line to the next */
        uint32_t glyphs, coverage;  /* offsets */
    } face[T48_FACES];
};

struct t48_fonts_glyph {
    int16_t adv, w, h, xoff, yoff;  /* advance; the box of coverage and where it sits from the pen and the top */
    uint16_t pad;
    uint32_t off;                   /* into the face's coverage */
};

/* Sound (level 4). T48_ENV_SOUND names a descriptor to map shared and
 * writable: this header, then at `data` a ring of `frames` samples, signed
 * 16-bit, one channel, `rate` a second. The app is the only writer of the
 * samples and of `wr`; the audio service takes them 20 ms at a time and is the
 * only writer of the rest. Nothing is copied on the way and no message is
 * sent. `wr` and `rd` count samples and wrap at 2^32; sample k is at
 * data[k % frames]; wr - rd are waiting and must never pass `frames`.
 *
 * To wait for room: set `waiting` to 1 and sleep in futex(FUTEX_WAIT) on `rd`
 * with a timeout. The service wakes it after each take. While `state` is
 * T48_SOUND_OFF nothing is taken: throw the samples away at the rate they
 * would have played. */
#define T48_SOUND_MAGIC 0x53383454u   /* "T48S" */
#define T48_SOUND_RATE 16000
#define T48_SOUND_OFF 0       /* nobody is taking: the app is off the screen, or there is no audio service */
#define T48_SOUND_PLAYING 1   /* what is written is played */
#define T48_SOUND_HELD 2      /* taken at the same rate and not played: a call is ringing or up */

struct t48_sound_ring {
    uint32_t magic;       /* T48_SOUND_MAGIC */
    uint32_t rate;        /* samples a second: 16000 */
    uint32_t frames;      /* samples the ring holds: a power of two */
    uint32_t data;        /* where the samples start, in bytes from the start of the file */
    /* the audio service's */
    uint32_t rd;          /* samples taken */
    uint32_t state;       /* T48_SOUND_* */
    uint32_t delay;       /* samples between leaving the ring and reaching the loudspeaker */
    uint32_t dry;         /* times the ring ran empty while it was being played */
    /* the app's */
    uint32_t wr;          /* samples written */
    uint32_t waiting;     /* not 0: wake me when rd moves */
};

/* Microphone (level 7), for an app whose manifest has the "audio-in"
 * permission. T48_ENV_MIC names a descriptor to map shared and writable: this
 * header, then at `data` a ring of `frames` samples, signed 16-bit, one
 * channel, `rate` a second. The app asks with MIC; while it is on and the app
 * is in front, the audio service writes 20 ms at a time and then moves `wr`.
 * It never waits for the app and reads nothing back but `waiting`: where the
 * app has read to is the app's own business, and one that falls more than
 * `frames` behind has lost the oldest. `wr` counts samples and wraps at 2^32;
 * sample k is at data[k % frames].
 *
 * To wait for samples: set `waiting` to 1 and sleep in futex(FUTEX_WAIT) on
 * `wr` with a timeout. The service wakes it after each write. */
#define T48_MIC_MAGIC 0x4d383454u     /* "T48M" */
#define T48_MIC_RATE 16000
#define T48_MIC_OFF 0         /* nothing is written: not asked for, off the screen, or no audio service */
#define T48_MIC_ON 1          /* the microphone is being written */
#define T48_MIC_HELD 2        /* silence is written at the same rate: a call is ringing or up */

struct t48_mic_ring {
    uint32_t magic;       /* T48_MIC_MAGIC */
    uint32_t rate;        /* samples a second: 16000 */
    uint32_t frames;      /* samples the ring holds: a power of two */
    uint32_t data;        /* where the samples start, in bytes from the start of the file */
    /* the audio service's */
    uint32_t wr;          /* samples written */
    uint32_t state;       /* T48_MIC_* */
    /* the app's */
    uint32_t waiting;     /* not 0: wake me when wr moves */
};

struct t48_msg_mic {
    uint8_t on;           /* 1: start, 0: stop */
    uint8_t pad[3];
};

/* The phone keys, routes and calls (level 7), for an app whose manifest has
 * the "override-phone" permission. While it is in front, lifting the handset
 * and the Speaker, Headset, Mute, Hold, Transfer, Redial and Message keys come
 * to it as KEY (T48_KEY_HOOK and on, below) instead of starting a call; Home
 * stays the shell's, and the volume keys do unless it holds its own volume
 * (VOLUME, level 10). HOOK's press is the handset lifted and its release the
 * handset put down; after START and RESUME a lifted handset is sent as a
 * press. PAUSE means every phone key is up.
 *
 * A call that comes in while it is in front does not pause it. An app that
 * has sent CALLS 1 is sent CALL (ringing, with who) and decides: CALL_DO
 * answers it (the phone then takes the screen for the call and the app is
 * paused until it ends), rejects it (the caller hears busy), or sounds or
 * silences the ringer, which is silent until asked. CALL (gone) says it
 * stopped ringing: answered, rejected, or the caller gave up. Any other app
 * with the permission has the call rejected for it: the caller hears busy,
 * and the call list has it as missed.
 *
 * ROUTE says where the app's sound is played and its microphone heard while
 * no call is up: the loudspeaker and the base microphone (the default), the
 * handset, or the headset. Off the screen it goes back to the loudspeaker. */
#define T48_ROUTE_SPEAKER 0
#define T48_ROUTE_HANDSET 1
#define T48_ROUTE_HEADSET 2

struct t48_msg_route {
    uint8_t route;        /* T48_ROUTE_* */
    uint8_t pad[3];
};

#define T48_CALL_GONE 0       /* CALL: no call is ringing (any more) */
#define T48_CALL_RINGING 1    /* CALL: a call is ringing */

struct t48_msg_call {
    uint8_t state;        /* T48_CALL_* */
    uint8_t pad[3];
    char number[64];      /* who is calling, as the call list shows it; zero-terminated */
    char name[64];        /* their name, from the contacts or the call; "" if none */
};

struct t48_msg_calls {
    uint8_t on;           /* 1: this app shows incoming calls; 0 (the default): it does not */
    uint8_t pad[3];
};

#define T48_CALL_ANSWER 1     /* CALL_DO: answer it, on `route` (T48_ROUTE_*) */
#define T48_CALL_REJECT 2     /* CALL_DO: turn it away: the caller hears busy */
#define T48_CALL_RING 3       /* CALL_DO: sound the ringer */
#define T48_CALL_QUIET 4      /* CALL_DO: silence it again */

struct t48_msg_call_do {
    uint8_t act;          /* T48_CALL_ANSWER and on */
    uint8_t route;        /* ANSWER: T48_ROUTE_* */
    uint8_t pad[2];
};

/* The volume (level 10). An app may hold its own volume. Once it has sent
 * VOLUME, how loud its sound is played, 0 (silent) to 15 (a full-scale sample
 * on the loudspeaker's limit), the shell applies that level while the app is
 * in front, and sends it the volume keys as KEY (T48_KEY_VOLUP,
 * T48_KEY_VOLDOWN) instead of changing the owner's Apps volume. The app keeps
 * the level itself, sends VOLUME again when it changes, and shows it: the shell
 * shows nothing. Until it sends VOLUME, and for an app below level 10, the
 * shell keeps the volume keys and its sound plays at the owner's Apps volume. */
#define T48_VOLUME_MAX 15

struct t48_msg_volume {
    uint8_t level;        /* 0 to T48_VOLUME_MAX */
    uint8_t pad[3];
};

struct t48_msg_rect {
    uint16_t x, y, w, h;
};

/* Key codes. Digits, star and hash are their ASCII characters. */
#define T48_KEY_STAR '*'
#define T48_KEY_HASH '#'
#define T48_KEY_UP 0x100
#define T48_KEY_DOWN 0x101
#define T48_KEY_LEFT 0x102
#define T48_KEY_RIGHT 0x103
#define T48_KEY_OK 0x104
#define T48_KEY_BACK 0x105   /* a short press on X; a long press is Home and never reaches the app */
#define T48_KEY_SOFT1 0x110  /* level 3: the four soft keys under the screen of a phone that has them, left to right */
#define T48_KEY_SOFT2 0x111
#define T48_KEY_SOFT3 0x112
#define T48_KEY_SOFT4 0x113
#define T48_KEY_HOOK 0x120     /* level 7, "override-phone": press, the handset lifted; release, put down */
#define T48_KEY_SPEAKER 0x121  /* level 7, "override-phone": the Speaker key */
#define T48_KEY_HEADSET 0x122  /* level 7, "override-phone": the Headset key */
#define T48_KEY_MUTE 0x123     /* level 7, "override-phone": the Mute key */
#define T48_KEY_HOLD 0x124     /* level 7, "override-phone": the Hold key */
#define T48_KEY_TRANSFER 0x125 /* level 7, "override-phone": the Transfer key */
#define T48_KEY_REDIAL 0x126   /* level 7, "override-phone": the Redial key */
#define T48_KEY_MESSAGE 0x127  /* level 7, "override-phone": the Message key */
#define T48_KEY_VOLUP 0x130    /* level 10: the volume keys, to an app that has sent VOLUME */
#define T48_KEY_VOLDOWN 0x131

#define T48_TOUCH_UP 0
#define T48_TOUCH_DOWN 1
#define T48_TOUCH_MOVE 2

#endif
