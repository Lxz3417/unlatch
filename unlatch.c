/*
 * unlatch
 *
 * The Rexus RX106 (YICHIP 3151:3020 dongle) sometimes drops the release
 * report for the forward side button (BTN_EXTRA). The kernel then thinks
 * the button is still held, and KWin blocks pointer focus changes while
 * any pointer button is down, so the desktop feels frozen until the
 * dongle is replugged.
 *
 * This watches the mouse event node. If BTN_EXTRA stays down longer than
 * a normal click, it toggles the dongle's authorized flag (1 -> 0 -> 1)
 * so the kernel re-creates the device. Same effect as unplugging it.
 *
 * Env: UNLATCH_THRESHOLD_MS, UNLATCH_VID, UNLATCH_PID, UNLATCH_DEVNAME.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_VID "3151"
#define DEFAULT_PID "3020"
#define DEFAULT_DEVNAME "YICHIP Wireless Device Mouse"
#define SYS_INPUT "/sys/class/input"
#define SYS_USB_DEV "/sys/bus/usb/devices"
#define LOCK_DIR "/run/unlatch"
#define INSTANCE_LOCK LOCK_DIR "/instance.lock"
#define RESET_LOCK LOCK_DIR "/reset.lock"
#define DEFAULT_THRESHOLD_MS 1500LL

static const char *g_vid = DEFAULT_VID;
static const char *g_pid = DEFAULT_PID;
static const char *g_devname = DEFAULT_DEVNAME;

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static long long env_ll(const char *name, long long def, long long min, long long max) {
    const char *v = getenv(name);
    if (!v || !*v) return def;
    char *end = NULL;
    errno = 0;
    long long x = strtoll(v, &end, 10);
    if (errno != 0 || end == v || *end != '\0' || x < min || x > max) {
        fprintf(stderr, "warning: %s='%s' is not valid, using default %lld\n", name, v, def);
        return def;
    }
    return x;
}

static const char *env_str(const char *name, const char *def) {
    const char *v = getenv(name);
    return (v && *v) ? v : def;
}

static int read_trim(const char *path, char *buf, size_t sz) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sz - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
        buf[--n] = 0;
    return 0;
}

static int has_btn_extra(const char *path) {
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return 0;
    unsigned char bits[(KEY_MAX + 8) / 8] = {0};
    int ok = ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(bits)), bits) >= 0 &&
             (bits[BTN_EXTRA / 8] & (1 << (BTN_EXTRA % 8)));
    close(fd);
    return ok;
}

static int find_event_node_filtered(const char *usbdev, char *out, size_t sz) {
    DIR *d = opendir(SYS_INPUT);
    if (!d) return -1;
    struct dirent *de;
    int found = -1;
    while ((de = readdir(d))) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        char p[512], name[128], real[1024], cand[300];
        snprintf(p, sizeof(p), SYS_INPUT "/%s/device/name", de->d_name);
        if (read_trim(p, name, sizeof(name)) != 0 || strcmp(name, g_devname) != 0) continue;
        if (usbdev) {
            /* make sure this node belongs to the USB device we matched */
            snprintf(p, sizeof(p), SYS_INPUT "/%s/device", de->d_name);
            if (!realpath(p, real)) continue;
            char needle[128];
            snprintf(needle, sizeof(needle), "/%s/", usbdev);
            if (!strstr(real, needle)) continue;
        }
        snprintf(cand, sizeof(cand), "/dev/input/%s", de->d_name);
        if (!has_btn_extra(cand)) continue;
        snprintf(out, sz, "%s", cand);
        found = 0;
        break;
    }
    closedir(d);
    return found;
}

static int find_usb_dev(char *out, size_t sz) {
    DIR *d = opendir(SYS_USB_DEV);
    if (!d) return -1;
    struct dirent *de;
    int found = -1;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        char p[512], v[32], pv[32];
        snprintf(p, sizeof(p), SYS_USB_DEV "/%s/idVendor", de->d_name);
        if (read_trim(p, v, sizeof(v)) != 0) continue;
        snprintf(p, sizeof(p), SYS_USB_DEV "/%s/idProduct", de->d_name);
        if (read_trim(p, pv, sizeof(pv)) != 0) continue;
        if (strcasecmp(v, g_vid) == 0 && strcasecmp(pv, g_pid) == 0) {
            snprintf(out, sz, "%s", de->d_name);
            found = 0;
            break;
        }
    }
    closedir(d);
    return found;
}

static int write_sysfs(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    errno = 0;
    ssize_t n = write(fd, val, strlen(val));
    int e = errno;
    if (close(fd) != 0 && n == (ssize_t)strlen(val)) {
        e = errno;
        n = -1;
    }
    errno = e;
    return (n == (ssize_t)strlen(val)) ? 0 : -1;
}

/* 1 = pressed, 0 = released, -1 = unknown (ioctl failed) */
static int button_pressed(int fd) {
    unsigned char keybits[96] = {0};
    if (ioctl(fd, EVIOCGKEY(sizeof(keybits)), keybits) < 0) return -1;
    return (keybits[BTN_EXTRA / 8] >> (BTN_EXTRA % 8)) & 1;
}

static int set_authorized(const char *dev, const char *val) {
    char p[512];
    snprintf(p, sizeof(p), SYS_USB_DEV "/%s/authorized", dev);
    return write_sysfs(p, val);
}

/*
 * flock on a file under /run/unlatch.
 * Returns fd >= 0 on success, -1 if already held (nonblocking),
 * -2 if the lock file cannot be used.
 */
static int acquire_lock(const char *path, int block) {
    (void)mkdir(LOCK_DIR, 0755);
    int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return -2;
    int flags = block ? LOCK_EX : (LOCK_EX | LOCK_NB);
    if (flock(fd, flags) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return (e == EWOULDBLOCK) ? -1 : -2;
    }
    return fd;
}

static int reset_dongle(const char *dev) {
    char ev[300];
    int rc = -1;
    int lockfd = acquire_lock(RESET_LOCK, 1);
    if (lockfd == -2)
        fprintf(stderr, "reset: lock unavailable (%s), continuing without it\n",
                strerror(errno));

    if (set_authorized(dev, "0") != 0) {
        int e = errno;
        fprintf(stderr, "reset: deauthorize failed: %s (still trying)\n", strerror(e));
    }

    /* wait for the HID node to go away */
    for (int i = 0; i < 100; i++) {
        if (find_event_node_filtered(dev, ev, sizeof(ev)) != 0) break;
        usleep(20000);
    }

    /* reauthorize right away, then wait for the node to come back */
    int last_err = 0;
    for (int i = 0; i < 100; i++) { /* up to 10 seconds */
        if (find_event_node_filtered(dev, ev, sizeof(ev)) == 0) {
            rc = 0;
            break;
        }
        if (set_authorized(dev, "1") != 0) {
            int e = errno;
            if (e != ENOENT && e != last_err) {
                fprintf(stderr, "reset: reauthorize failed: %s (will retry)\n", strerror(e));
                last_err = e;
            }
        } else {
            last_err = 0;
        }
        usleep(100000);
    }
    if (rc != 0)
        fprintf(stderr, "reset: mouse node did not come back within 10 seconds\n");

    if (lockfd >= 0) close(lockfd);
    return rc;
}

/* test mode: do one dongle reset and exit */
static int selftest(void) {
    char dev[300];
    if (find_usb_dev(dev, sizeof(dev)) != 0) {
        fprintf(stderr, "selftest: dongle %s:%s not found\n", g_vid, g_pid);
        return 1;
    }
    fprintf(stderr, "selftest: dongle %s:%s at %s\n", g_vid, g_pid, dev);
    int rc = reset_dongle(dev);
    fprintf(stderr, "selftest: %s\n", rc == 0 ? "OK" : "FAILED");
    return rc == 0 ? 0 : 1;
}

static void print_help(void) {
    printf(
        "unlatch - soft-replug a wireless mouse dongle when BTN_EXTRA gets stuck\n"
        "\n"
        "Usage:\n"
        "  unlatch             run the daemon (normally via systemd)\n"
        "  unlatch --selftest  reset the dongle once to test it\n"
        "\n"
        "Environment:\n"
        "  UNLATCH_THRESHOLD_MS       how long the button must stay down (default 1500)\n"
        "  UNLATCH_VID / UNLATCH_PID  USB id of the dongle (default 3151 / 3020)\n"
        "  UNLATCH_DEVNAME            input device name (default \"YICHIP Wireless Device Mouse\")\n");
}

int main(int argc, char **argv) {
    setvbuf(stderr, NULL, _IOLBF, 0);

    g_vid = env_str("UNLATCH_VID", DEFAULT_VID);
    g_pid = env_str("UNLATCH_PID", DEFAULT_PID);
    g_devname = env_str("UNLATCH_DEVNAME", DEFAULT_DEVNAME);

    if (argc > 1 && strcmp(argv[1], "--selftest") == 0) return selftest();
    if (argc > 1 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
        print_help();
        return 0;
    }
    if (argc > 1) {
        fprintf(stderr, "unknown option: %s (try --selftest or --help)\n", argv[1]);
        return 2;
    }

    long long threshold = env_ll("UNLATCH_THRESHOLD_MS", DEFAULT_THRESHOLD_MS, 200, 60000);

    int inst = acquire_lock(INSTANCE_LOCK, 0);
    if (inst == -1) {
        fprintf(stderr, "another instance is already running, exiting\n");
        return 0;
    }
    if (inst == -2)
        fprintf(stderr, "warning: instance lock unavailable (%s), continuing\n", strerror(errno));

    struct sigaction sa = {0};
    sa.sa_handler = on_sig;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    int fd = -1;
    long long pressed_since = 0;
    long long cooldown_until = 0;
    int suppress = 0;   /* after a reset: don't reset again until the button is released */
    long long grace_until = 0;
    int warned = 0;
    int dev_present = -1; /* -1 unknown, 0 absent, 1 present */

    fprintf(stderr, "start: threshold=%lld ms, id=%s:%s, device='%s'\n",
            threshold, g_vid, g_pid, g_devname);

    while (!g_stop) {
        if (fd < 0) {
            char dev[300], ev[300];
            if (find_usb_dev(dev, sizeof(dev)) == 0 &&
                find_event_node_filtered(dev, ev, sizeof(ev)) == 0) {
                fd = open(ev, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
                if (fd >= 0) {
                    if (dev_present != 1) {
                        fprintf(stderr, "device %s ready (%s)\n", dev, ev);
                        dev_present = 1;
                    }
                    pressed_since = 0;
                    int p = button_pressed(fd);
                    if (p == 1 && !suppress) {
                        pressed_since = now_ms();
                    }
                    /* if suppress is set, leave it for the grace check */
                }
            }
            if (fd < 0) {
                if (dev_present != 0) {
                    fprintf(stderr, "dongle %s:%s not present - waiting...\n", g_vid, g_pid);
                    dev_present = 0;
                }
                usleep(500000);
                continue;
            }
        }

        /* no timeout while idle: zero wake-ups until a button goes down */
        int timeout = -1;
        {
            long long t = now_ms();
            if (suppress) {
                if (warned) {
                    timeout = 2000; /* periodic check in case the release event never arrives */
                } else if (t < grace_until) {
                    timeout = (int)(grace_until - t);
                } else {
                    long long due = grace_until + 3000;
                    timeout = due > t ? (int)(due - t) : 0;
                }
            } else if (pressed_since) {
                long long due = pressed_since + threshold;
                if (cooldown_until > due) due = cooldown_until;
                timeout = due > t ? (int)(due - t) : 0;
            }
        }

        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int r = poll(&pfd, 1, timeout);
        if (r > 0) {
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                close(fd);
                fd = -1;
                pressed_since = 0;
                continue;
            }
            struct input_event evs[64];
            ssize_t n;
            int gone = 0;
            for (;;) {
                n = read(fd, evs, sizeof(evs));
                if (n > 0) {
                    size_t cnt = (size_t)n / sizeof(struct input_event);
                    for (size_t i = 0; i < cnt; i++) {
                        if (evs[i].type == EV_KEY && evs[i].code == BTN_EXTRA) {
                            if (evs[i].value == 1) {
                                if (!suppress && !pressed_since) pressed_since = now_ms();
                            } else if (evs[i].value == 0) {
                                pressed_since = 0;
                                suppress = 0;
                                warned = 0;
                            }
                        }
                    }
                    continue;
                }
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) gone = 1;
            if (n == 0) gone = 1;
            if (gone) {
                close(fd);
                fd = -1;
                pressed_since = 0;
                continue;
            }
        } else if (r < 0 && errno != EINTR) {
            close(fd);
            fd = -1;
            pressed_since = 0;
            continue;
        }

        if (suppress && fd >= 0) {
            long long t = now_ms();
            if (t >= grace_until) {
                int p = button_pressed(fd);
                if (p == 0) {
                    suppress = 0;
                    warned = 0;
                    fprintf(stderr, "button released - armed again\n");
                } else if (!warned && t >= grace_until + 3000) {
                    warned = 1;
                    if (p == 1)
                        fprintf(stderr,
                                "button still reads pressed 3s after reset "
                                "(firmware latched?) - flip the mouse off/on "
                                "if focus is still stuck\n");
                }
                /* p < 0: unreadable state, leave suppress set but avoid busy-looping */
            }
        }

        if (pressed_since && !suppress) {
            long long t = now_ms();
            if (t - pressed_since >= threshold && t >= cooldown_until) {
                char dev[300];
                if (find_usb_dev(dev, sizeof(dev)) == 0) {
                    fprintf(stderr, "BTN_EXTRA held >= %lld ms - resetting dongle %s\n",
                            threshold, dev);
                    close(fd);
                    fd = -1;
                    pressed_since = 0;
                    if (reset_dongle(dev) == 0) {
                        suppress = 1;
                        warned = 0;
                        grace_until = now_ms() + 500;
                        cooldown_until = now_ms() + 2000;
                    } else {
                        cooldown_until = now_ms() + 2000;
                        fprintf(stderr, "dongle reset failed, will try again later\n");
                    }
                } else {
                    cooldown_until = now_ms() + 1000;
                }
            }
        }
    }

    if (fd >= 0) close(fd);
    if (inst >= 0) close(inst);
    return 0;
}
