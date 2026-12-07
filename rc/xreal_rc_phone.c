/* xreal_rc_phone: runs as root on an Android phone, exclusively grabs the
 * Xiaomi RC Bluetooth remote (/dev/input/event*) so it works even with the
 * phone screen OFF, and forwards mapped buttons via UDP to the XREAL glasses. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/input.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define RC_PORT  8769
#define RC_MAGIC 0x58524331u /* "XRC1" */
#define MAX_DEVS 8

enum {
    GLASS_KEY_UP    = 103,
    GLASS_KEY_DOWN  = 108,
    GLASS_KEY_MODE  = 373,
    GLASS_KEY_ALT   = 431,
    RC_MACRO_2X_ALT = 0xFF01,
    RC_MACRO_4X_X   = 0xFF02,
    RC_MACRO_SEEK_FWD  = 0xFF03,
    RC_MACRO_SEEK_BACK = 0xFF04,
    RC_DPAD_UP         = 0xFF05,
    RC_DPAD_DOWN       = 0xFF06,
};

struct rc_packet {
    uint32_t magic;
    uint16_t code;
    uint16_t value;
};

struct grabbed_dev {
    int fd;
    char path[64];
};

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int sig) { (void)sig; g_stop = 1; }

static int contains_ci(const char *haystack, const char *needle) {
    size_t nlen = strlen(needle);
    if (!nlen) return 1;
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

static uint16_t map_rc_key(uint16_t code) {
    switch (code) {
        /* Volume +/- -> Glasses "+" / "-" (always Volume in player, Up/Down in menus) */
        case KEY_VOLUMEUP:
            return GLASS_KEY_UP;

        case KEY_VOLUMEDOWN:
            return GLASS_KEY_DOWN;

        /* D-pad Up / PgUp -> ±1 min seek in player, cursor Up in menus */
        case KEY_UP:
        case KEY_PAGEUP:
            return RC_DPAD_UP;

        /* D-pad Down / PgDn -> -1 min seek in player, cursor Down in menus */
        case KEY_DOWN:
        case KEY_PAGEDOWN:
            return RC_DPAD_DOWN;

        /* Right / FastForward / Next -> Seek forward in player, DOWN in menus */
        case KEY_RIGHT:
        case KEY_FASTFORWARD:
        case KEY_NEXTSONG:
            return RC_MACRO_SEEK_FWD;

        /* Left / Rewind / Prev -> Seek backward in player, UP in menus */
        case KEY_LEFT:
        case KEY_REWIND:
        case KEY_PREVIOUSSONG:
            return RC_MACRO_SEEK_BACK;

        /* OK / Enter / PlayPause -> Glasses "X" (center button) */
        case KEY_ENTER:
        case KEY_KPENTER:
        case KEY_SELECT:
        case KEY_OK:
        case KEY_PLAYPAUSE:
        case KEY_SPACE:
            return GLASS_KEY_MODE;

        /* Back / Esc -> Glasses "ALT" */
        case KEY_BACK:
        case KEY_ESC:
        case KEY_EXIT:
            return GLASS_KEY_ALT;

        /* Menu / Info / Voice -> Double ALT (Context Menu) */
        case KEY_MENU:
        case KEY_COMPOSE:
        case KEY_INFO:
        case KEY_SEARCH:
        case 438: /* KEY_CONTEXT_MENU */
            return RC_MACRO_2X_ALT;

        /* Home -> 4x X (Launcher Menu) */
        case KEY_HOMEPAGE:
        case KEY_HOME:
            return RC_MACRO_4X_X;

        default:
            return 0;
    }
}

/* Bind UDP socket to the USB interface carrying 169.254.x.x (e.g. eth1) so
 * Android policy routing never sends glasses traffic out wlan0. */
static int bind_to_usb_iface(int sock, char *bound_name, size_t cap) {
    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa) != 0) return -1;
    int ok = -1;
    for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
        if (!(p->ifa_flags & IFF_UP)) continue;
        uint32_t addr = ntohl(((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr);
        if ((addr >> 16) == 0xa9fe) { /* 169.254.x.x */
            if (setsockopt(sock, SOL_SOCKET, SO_BINDTODEVICE,
                           p->ifa_name, (socklen_t)(strlen(p->ifa_name) + 1)) == 0) {
                if (bound_name && cap) snprintf(bound_name, cap, "%s", p->ifa_name);
                ok = 0;
                break;
            }
        }
    }
    freeifaddrs(ifa);
    return ok;
}

static void send_pkt(int sock, const struct sockaddr_in *dst, uint16_t code, uint16_t value) {
    static char cur_iface[32] = "";
    struct rc_packet pkt;
    pkt.magic = htonl(RC_MAGIC);
    pkt.code = htons(code);
    pkt.value = htons(value);
    if (sendto(sock, &pkt, sizeof(pkt), 0, (const struct sockaddr *)dst, sizeof(*dst)) < 0 || !cur_iface[0]) {
        if (bind_to_usb_iface(sock, cur_iface, sizeof(cur_iface)) == 0) {
            fprintf(stderr, "xreal_rc_phone: bound UDP to %s\n", cur_iface);
            (void)sendto(sock, &pkt, sizeof(pkt), 0, (const struct sockaddr *)dst, sizeof(*dst));
        }
    }
}

static void scan_devices(const char *match, struct grabbed_dev *devs, int *count) {
    DIR *d = opendir("/dev/input");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) && *count < MAX_DEVS) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);

        int already = 0;
        for (int i = 0; i < *count; i++) {
            if (strcmp(devs[i].path, path) == 0) { already = 1; break; }
        }
        if (already) continue;

        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        char name[128] = "";
        if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) < 0 || !contains_ci(name, match)) {
            close(fd);
            continue;
        }
        if (ioctl(fd, EVIOCGRAB, 1) != 0) {
            close(fd);
            continue;
        }
        devs[*count].fd = fd;
        snprintf(devs[*count].path, sizeof(devs[*count].path), "%s", path);
        (*count)++;
        fprintf(stderr, "xreal_rc_phone: grabbed %s (%s)\n", path, name);
    }
    closedir(d);
}

int main(int argc, char **argv) {
    const char *target_ip = "169.254.1.1";
    const char *match = "Xiaomi RC";
    int port = RC_PORT;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--ip") && i + 1 < argc) target_ip = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--match") && i + 1 < argc) match = argv[++i];
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return 1;

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, target_ip, &dst.sin_addr);

    struct grabbed_dev devs[MAX_DEVS];
    int count = 0;

    while (!g_stop) {
        scan_devices(match, devs, &count);
        if (count == 0) {
            usleep(1500000);
            continue;
        }

        struct pollfd pfds[MAX_DEVS];
        for (int i = 0; i < count; i++) {
            pfds[i].fd = devs[i].fd;
            pfds[i].events = POLLIN;
            pfds[i].revents = 0;
        }
        int r = poll(pfds, (nfds_t)count, 1500);
        if (r <= 0) continue;

        for (int i = 0; i < count; ) {
            if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                fprintf(stderr, "xreal_rc_phone: disconnected %s\n", devs[i].path);
                ioctl(devs[i].fd, EVIOCGRAB, 0);
                close(devs[i].fd);
                devs[i] = devs[count - 1];
                pfds[i] = pfds[count - 1];
                count--;
                continue;
            }
            if (pfds[i].revents & POLLIN) {
                struct input_event ev;
                ssize_t n;
                int dropped = 0;
                while ((n = read(devs[i].fd, &ev, sizeof(ev))) == (ssize_t)sizeof(ev)) {
                    if (ev.type != EV_KEY) continue;
                    uint16_t mapped = map_rc_key(ev.code);
                    if (mapped) send_pkt(sock, &dst, mapped, (uint16_t)ev.value);
                }
                if (n < 0 && errno != EAGAIN && errno != EINTR) dropped = 1;
                if (dropped) {
                    ioctl(devs[i].fd, EVIOCGRAB, 0);
                    close(devs[i].fd);
                    devs[i] = devs[count - 1];
                    pfds[i] = pfds[count - 1];
                    count--;
                    continue;
                }
            }
            i++;
        }
    }

    for (int i = 0; i < count; i++) {
        ioctl(devs[i].fd, EVIOCGRAB, 0);
        close(devs[i].fd);
    }
    close(sock);
    return 0;
}
