/* xreal_rc_glass: receives UDP remote key events from the phone and injects
 * them straight into /dev/input/event0 on XREAL One Pro glasses via evdev_write.
 * Works across ALL glasses apps (launcher, filemanager, player, plex, youtube, iptv).
 *
 * Features:
 *   - Standard buttons: UP (+), DOWN (-), MODE (X), ALT
 *   - 1-click macros: 2x ALT (context menu), 4x X (launcher menu)
 *   - Player-aware Left/Right and D-pad Up/Down: while xreal_miniplay runs they go to it over UDP
 *     127.0.0.1:8770 (codes 0xFF03..0xFF06: seek by seek_step / by 1 min); otherwise they navigate UP/DOWN.
 *   - Live seek_step update (10s / 30s / 60s) in /usrdata/xreal_miniplay.conf. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define RC_PORT          8769
#define RC_LOCAL_PORT    8770
#define RC_MAGIC         0x58524331u /* "XRC1" */
#define PLAYER_CONF_PATH "/usrdata/xreal_miniplay.conf"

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
    RC_CMD_SET_SEEK_STEP = 0xFF10,
};

struct rc_packet {
    uint32_t magic;
    uint16_t code;
    uint16_t value;
};

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int sig) { (void)sig; g_stop = 1; }

static int g_local_sock = -1;
static struct sockaddr_in g_local_dst;

static void forward_local(uint16_t code, uint16_t value) {
    if (g_local_sock < 0) return;
    struct rc_packet lp;
    lp.magic = htonl(RC_MAGIC);
    lp.code = htons(code);
    lp.value = htons(value);
    (void)sendto(g_local_sock, &lp, sizeof(lp), 0,
                 (const struct sockaddr *)&g_local_dst, sizeof(g_local_dst));
}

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

    /* Also forward to local foreground app (127.0.0.1:8770) because Linux evdev_write
     * returns -EBUSY whenever an app holds EVIOCGRAB on /dev/input/event0. */
    forward_local(code, (uint16_t)value);
}

static void tap_key(int fd, uint16_t code, int count) {
    for (int i = 0; i < count; i++) {
        inject_key(fd, code, 1);
        usleep(45000);
        inject_key(fd, code, 0);
        if (i + 1 < count) usleep(85000);
    }
}

static int is_player_running(void) {
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *e;
    int found = 0;
    while (!found && (e = readdir(d))) {
        int pid = atoi(e->d_name);
        if (pid <= 0) continue;
        char path[64], comm[64] = "";
        snprintf(path, sizeof(path), "/proc/%d/comm", pid);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (fgets(comm, sizeof(comm), f) && !strncmp(comm, "xreal_miniplay", 14)) found = 1;
        fclose(f);
    }
    closedir(d);
    return found;
}

/* the shared on-screen keyboard (xreal-kbd) is open: it takes the D-pad codes as they are (rows / keys) */
static int keyboard_open(void) { return access("/tmp/xreal_kbd.active", F_OK) == 0; }

/* somebody holds the temple buttons (launcher menu, an app, a keyboard): event0 cannot be grabbed now.
 * Home (4 x X) is only for the launcher's idle state: in a menu or an app four X taps are four OKs. */
static int buttons_taken(void) {
    int fd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    if (fd < 0) return 1;
    int busy = ioctl(fd, EVIOCGRAB, 1) != 0;
    if (!busy) ioctl(fd, EVIOCGRAB, 0);
    close(fd);
    return busy;
}

static void update_player_seek_step(int sec) {
    if (sec < 1 || sec > 1200) return;
    char lines[64][128];
    int n = 0;
    int replaced = 0;

    FILE *f = fopen(PLAYER_CONF_PATH, "r");
    if (f) {
        while (n < 63 && fgets(lines[n], sizeof(lines[n]), f)) {
            if (!strncmp(lines[n], "seek_step=", 10)) {
                snprintf(lines[n], sizeof(lines[n]), "seek_step=%d\n", sec);
                replaced = 1;
            }
            n++;
        }
        fclose(f);
    }
    if (!replaced && n < 64) {
        snprintf(lines[n++], sizeof(lines[0]), "seek_step=%d\n", sec);
    }

    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s.tmp", PLAYER_CONF_PATH);
    FILE *out = fopen(tmp, "w");
    if (!out) return;
    for (int i = 0; i < n; i++) fputs(lines[i], out);
    fflush(out);
    fsync(fileno(out));
    fclose(out);
    rename(tmp, PLAYER_CONF_PATH);
}

int main(int argc, char **argv) {
    int port = RC_PORT;
    if (argc >= 2) port = atoi(argv[1]);

    /* no SA_RESTART: a signal must break the blocking recv() so the loop sees g_stop (signal() restarts it,
     * and then "S55-rc-bridge stop" never stopped the bridge) */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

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

    g_local_sock = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&g_local_dst, 0, sizeof(g_local_dst));
    g_local_dst.sin_family = AF_INET;
    g_local_dst.sin_port = htons(RC_LOCAL_PORT);
    g_local_dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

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
            if (val == 1 && !buttons_taken()) tap_key(efd, GLASS_KEY_MODE, 4);
        } else if ((code == RC_MACRO_SEEK_FWD || code == RC_MACRO_SEEK_BACK ||
                    code == RC_DPAD_UP || code == RC_DPAD_DOWN) && keyboard_open()) {
            if (val <= 2) forward_local(code, val);
        } else if (code == RC_MACRO_SEEK_FWD || code == RC_MACRO_SEEK_BACK) {
            if (is_player_running()) {
                if (val == 1 || val == 2) forward_local(code, val);
            } else if (val <= 2) {
                inject_key(efd, (code == RC_MACRO_SEEK_FWD) ? GLASS_KEY_DOWN : GLASS_KEY_UP, (int32_t)val);
            }
        } else if (code == RC_DPAD_UP || code == RC_DPAD_DOWN) {
            if (is_player_running()) {
                if (val == 1 || val == 2) forward_local(code, val);
            } else if (val <= 2) {
                inject_key(efd, (code == RC_DPAD_UP) ? GLASS_KEY_UP : GLASS_KEY_DOWN, (int32_t)val);
            }
        } else if (code == RC_CMD_SET_SEEK_STEP) {
            update_player_seek_step((int)val);
            forward_local(RC_CMD_SET_SEEK_STEP, val);
        } else if (code == GLASS_KEY_UP || code == GLASS_KEY_DOWN ||
                   code == GLASS_KEY_MODE || code == GLASS_KEY_ALT) {
            if (val <= 2) inject_key(efd, code, (int32_t)val);
        }
    }

    close(sock);
    close(efd);
    return 0;
}
