// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * t48-shell: USB serial ports for apps (API level 8, issue #74,
 * docs/app-protocol.md#serial-ports).
 *
 * The kernel makes /dev/ttyUSBn (FTDI, CH34x, CP210x, PL2303) and /dev/ttyACMn
 * (CDC-ACM) when an adapter goes in, root's alone. The shell looks in sysfs
 * for them while an app that may have them is running, tells the app what each
 * one is, and opens the one it asks for on its behalf: the app runs as its own
 * user and could not open it itself. The open port is passed to the app over
 * its socket (app.c), so a port is only ever the app's that asked for it.
 *
 * Opening raises DTR on most adapters, which resets many boards, so a port is
 * opened when the app asks and never before. It is set raw, 8N1, with the
 * modem lines ignored, so that the app starts from a known state; exclusive,
 * so that nobody else can open it as well; and an FTDI adapter's latency
 * timer goes from 16 ms to 1, which audio over serial needs.
 *
 * T48_SYS and T48_DEV (default /sys and /dev) are for tests/serial/.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include "shell.h"

static struct shell_port ports[PORTS_MAX];
static int next_id;

static const char *sys_dir(void) { const char *s = getenv("T48_SYS"); return s ? s : "/sys"; }
static const char *dev_dir(void) { const char *s = getenv("T48_DEV"); return s ? s : "/dev"; }

/* one line of a sysfs file, without its newline: 1, or 0 if there is none */
static int read_attr(const char *dir, const char *name, char *out, size_t n)
{
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int ok = fgets(out, (int)n, f) != NULL;
    fclose(f);
    if (!ok) { out[0] = 0; return 0; }
    out[strcspn(out, "\n")] = 0;
    /* only printable ASCII reaches an app or a log */
    for (char *c = out; *c; c++) if (*c < 32 || *c > 126) *c = '?';
    return 1;
}

static int is_port_name(const char *n)
{
    return (!strncmp(n, "ttyUSB", 6) && n[6]) || (!strncmp(n, "ttyACM", 6) && n[6]);
}

/* What the device says about a port: from its tty device, through the USB
 * interface, to the USB device, which has the vendor and product. A ttyUSB's
 * device is the adapter's port under the interface, a ttyACM's the interface. */
static void describe(struct shell_port *p)
{
    char link[PATH_MAX], dir[PATH_MAX], v[64];
    snprintf(link, sizeof link, "%s/class/tty/%s/device", sys_dir(), p->name);
    if (!realpath(link, dir)) return;
    char drv[PATH_MAX];
    snprintf(link, sizeof link, "%s/driver", dir);
    if (realpath(link, drv)) {
        const char *b = strrchr(drv, '/');
        snprintf(p->driver, sizeof p->driver, "%s", b ? b + 1 : drv);
    }
    for (int up = 0; up < 4; up++) {
        if (read_attr(dir, "bInterfaceNumber", v, sizeof v)) p->iface = (int)strtol(v, NULL, 16);
        if (read_attr(dir, "idVendor", v, sizeof v)) {
            p->vid = (unsigned)strtoul(v, NULL, 16);
            if (read_attr(dir, "idProduct", v, sizeof v)) p->pid = (unsigned)strtoul(v, NULL, 16);
            read_attr(dir, "manufacturer", p->manufacturer, sizeof p->manufacturer);
            read_attr(dir, "product", p->product, sizeof p->product);
            read_attr(dir, "serial", p->serial, sizeof p->serial);
            return;
        }
        char *slash = strrchr(dir, '/');
        if (!slash || slash == dir) return;
        *slash = 0;
    }
}

/* The inode of the port's node in sysfs. The kernel makes a new node for each
 * device, so an adapter taken out and put back (or another put in its place)
 * between two looks has a new one, though it has the same name. */
static unsigned long long node_of(const char *name)
{
    char path[PATH_MAX];
    struct stat st;
    snprintf(path, sizeof path, "%s/class/tty/%s", sys_dir(), name);
    return stat(path, &st) == 0 ? (unsigned long long)st.st_ino : 0;
}

int ports_scan(void)
{
    char path[PATH_MAX];
    int seen[PORTS_MAX] = {0}, changed = 0;
    snprintf(path, sizeof path, "%s/class/tty", sys_dir());
    DIR *d = opendir(path);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (!is_port_name(e->d_name) || strlen(e->d_name) >= sizeof ports[0].name) continue;
        int i, free_at = -1;
        unsigned long long node = node_of(e->d_name);
        for (i = 0; i < PORTS_MAX; i++) {
            if (ports[i].id && ports[i].present && !strcmp(ports[i].name, e->d_name)) {
                if (ports[i].node == node) break;
                /* the same name on a new device: the old port has gone, this is another */
                ports[i].present = 0;
                logmsg("port %d: %s gone", ports[i].id, ports[i].name);
                changed = 1;
                continue;
            }
            if (!ports[i].id && free_at < 0) free_at = i;
        }
        if (i == PORTS_MAX) {
            if (free_at < 0) continue;   /* more ports than anyone will plug in */
            i = free_at;
            memset(&ports[i], 0, sizeof ports[i]);
            ports[i].id = ++next_id;
            if (next_id >= 65535) next_id = 0;
            ports[i].present = 1;
            ports[i].node = node;
            snprintf(ports[i].name, sizeof ports[i].name, "%s", e->d_name);
            describe(&ports[i]);
            logmsg("port %d: %s, %04x:%04x %s, %s", ports[i].id, ports[i].name, ports[i].vid, ports[i].pid,
                   ports[i].driver[0] ? ports[i].driver : "no driver", ports[i].product[0] ? ports[i].product : "no name");
            changed = 1;
        }
        seen[i] = 1;
    }
    if (d) closedir(d);
    for (int i = 0; i < PORTS_MAX; i++)
        if (ports[i].id && ports[i].present && !seen[i]) {
            ports[i].present = 0;
            logmsg("port %d: %s gone", ports[i].id, ports[i].name);
            changed = 1;
        }
    return changed;
}

struct shell_port *ports_all(void) { return ports; }

void ports_drop_gone(void)
{
    for (int i = 0; i < PORTS_MAX; i++)
        if (ports[i].id && !ports[i].present && !ports[i].told) memset(&ports[i], 0, sizeof ports[i]);
}

void ports_untell(void)
{
    for (int i = 0; i < PORTS_MAX; i++) ports[i].told = 0;
    ports_drop_gone();
}

/* FTDI adapters hold what they receive for up to 16 ms before sending it on;
 * 1 ms is what audio over serial needs. Only root may change it. */
static void low_latency(const struct shell_port *p)
{
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/class/tty/%s/device/latency_timer", sys_dir(), p->name);
    int fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd < 0) return;   /* not an FTDI adapter */
    if (write(fd, "1", 1) != 1) logmsg("port %d: latency timer: %s", p->id, strerror(errno));
    close(fd);
}

int ports_open(int id, int *result)
{
    struct shell_port *p = NULL;
    for (int i = 0; i < PORTS_MAX; i++)
        if (ports[i].id == id && ports[i].present) p = &ports[i];
    if (!p) { *result = T48_PORT_GONE; return -1; }

    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", dev_dir(), p->name);
    /* without O_NONBLOCK an open can wait for a carrier that never comes */
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        logmsg("port %d: %s: %s", p->id, path, strerror(errno));
        *result = errno == ENOENT || errno == ENODEV || errno == ENXIO ? T48_PORT_GONE : T48_PORT_FAILED;
        return -1;
    }
    struct termios t;
    if (tcgetattr(fd, &t) < 0) {
        logmsg("port %d: %s is not a terminal", p->id, path);
        close(fd);
        *result = T48_PORT_FAILED;
        return -1;
    }
    if (ioctl(fd, TIOCEXCL) < 0) logmsg("port %d: exclusive: %s", p->id, strerror(errno));
    cfmakeraw(&t);
    t.c_cflag &= ~(tcflag_t)(CSTOPB | PARENB | CRTSCTS);
    t.c_cflag |= CLOCAL | CREAD | CS8;
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(fd, TCSANOW, &t) < 0) logmsg("port %d: settings: %s", p->id, strerror(errno));
    tcflush(fd, TCIOFLUSH);
    /* the app's from here: a plain blocking terminal, as if it had opened it */
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    low_latency(p);
    *result = T48_PORT_OK;
    return fd;
}

/* for the simulator's tests: the ports the shell knows are plugged in, by name */
const char *ports_shown(void)
{
    static char b[PORTS_MAX * 17 + 2];
    b[0] = 0;
    for (int i = 0; i < PORTS_MAX; i++)
        if (ports[i].id && ports[i].present) {
            if (b[0]) strcat(b, ",");
            strcat(b, ports[i].name);
        }
    return b[0] ? b : "-";
}
