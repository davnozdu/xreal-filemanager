/* xreal_rc_glass: receives UDP remote key events from the phone and injects
 * them straight into /dev/input/event0 on XREAL One Pro glasses via evdev_write.
 * Works across ALL glasses apps (launcher, filemanager, player, plex, keyboard). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define RC_PORT  8769
#define RC_MAGIC 0x58524331u /* "XRC1" */

enum {
    GLASS_KEY_UP   = 103,
    GLASS_KEY_DOWN = 108,
    GLASS_KEY_MODE = 373,
    GLASS_KEY_ALT  = 431,
    RC_MACRO_2X_ALT = 0xFF01,
    RC_MACRO_4X_X   = 0xFF02,
};

struct rc_packet {
    uint32_t magic;
    uint16_t code;
    uint16_t value;
};

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int sig) { (void)sig; g_stop = 1; }

static void inject_key(int fd, uint16_t code, int32_t value) {
    struct input_event ev[2];
    memset(ev, 0, sizeof(ev));
    gettimeofday(&ev[0].time, NULL);
    ev[0].type = EV_KEY;
    ev[0].code = code;
    ev[0].value = value;
    ev[1].time = ev[0].time;
    ev[1].type = EV_SYN;
    ev[1].code = SYN_REPORT;
    ev[1].value = 0;
    (void)!write(fd, ev, sizeof(ev));
}

static void tap_key(int fd, uint16_t code, int count) {
    for (int i = 0; i < count; i++) {
        inject_key(fd, code, 1);
        usleep(45000);
        inject_key(fd, code, 0);
        if (i + 1 < count) usleep(85000);
    }
}

int main(int argc, char **argv) {
    int port = RC_PORT;
    if (argc >= 2) port = atoi(argv[1]);

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    int efd = open("/dev/input/event0", O_WRONLY);
    if (efd < 0) {
        fprintf(stderr, "xreal_rc_glass: open /dev/input/event0: %s\n", strerror(errno));
        return 1;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        fprintf(stderr, "xreal_rc_glass: socket: %s\n", strerror(errno));
        close(efd);
        return 1;
    }
    int one = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "xreal_rc_glass: bind :%d: %s\n", port, strerror(errno));
        close(sock);
        close(efd);
        return 1;
    }

    while (!g_stop) {
        struct rc_packet pkt;
        ssize_t n = recv(sock, &pkt, sizeof(pkt), 0);
        if (n < (ssize_t)sizeof(pkt)) continue;
        if (ntohl(pkt.magic) != RC_MAGIC) continue;
        uint16_t code = ntohs(pkt.code);
        uint16_t val = ntohs(pkt.value);

        if (code == RC_MACRO_2X_ALT) {
            if (val == 1) tap_key(efd, GLASS_KEY_ALT, 2);
        } else if (code == RC_MACRO_4X_X) {
            if (val == 1) tap_key(efd, GLASS_KEY_MODE, 4);
        } else if (code == GLASS_KEY_UP || code == GLASS_KEY_DOWN ||
                   code == GLASS_KEY_MODE || code == GLASS_KEY_ALT) {
            if (val <= 2) inject_key(efd, code, (int32_t)val);
        }
    }

    close(sock);
    close(efd);
    return 0;
}
