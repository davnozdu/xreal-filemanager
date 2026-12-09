#define _GNU_SOURCE
#include "discover.h"
#include "fs.h"
#include "kbd.h"
#include "keys.h"
#include "nfs.h"
#include "osd.h"
#include "pos.h"
#include "probe.h"
#include "ui.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PLAYER_BIN   "/usrdata/opt/packages/player/xreal_miniplay"
#define PID_FILE     "/tmp/xreal_filemanager.pid"
#define LOG_FILE     "/tmp/xreal_filemanager.log"
#define PLAYER_LOG   "/tmp/xreal_fm_player.log"
/* the folder (and the item under the cursor) the file manager was last in: it opens there next time */
#define LAST_FILE    "/usrdata/opt/var/filemanager_last.txt"

enum {
    ALT_DOUBLE_MS = 380,
    ALT_HOLD_MS   = 600,
    IDLE_EXIT_MS  = 10 * 60 * 1000,
    VISIBLE_ROWS  = 14,
};

enum input_event_id {
    EV_NONE = 0,
    EV_UP,
    EV_DOWN,
    EV_OK,
    EV_BACK,
    EV_CTX_MENU,
    EV_IDLE,
};

enum ctx_action {
    ACT_DELETE = 1,
    ACT_COPY,
    ACT_CUT,
    ACT_PASTE,
    ACT_GOTO_NET,
    ACT_SETTINGS,
    ACT_EXIT_APP,
    ACT_CLOSE_MENU,
};

static struct osd g_osd;
static int g_kfd = -1;
static int g_rcfd = -1;
static pid_t g_pilot_pid = 0;

struct rc_udp_pkt {
    uint32_t magic;
    uint16_t code;
    uint16_t value;
};

static int rc_udp_open(void) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    fcntl(s, F_SETFL, O_NONBLOCK);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(8770);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(s);
        return -1;
    }
    return s;
}
static volatile sig_atomic_t g_quit = 0;

static char g_fm_conf[512] = DEFAULT_FM_CONF;
static char g_nfs_conf[512] = DEFAULT_NFS_CONF;
static char g_pos_file[512] = DEFAULT_POS_FILE;
static struct pos_store g_pos;

/* xreal_miniplay status record on --status-fd */
struct player_status {
    int64_t position_ms, duration_ms;
    int32_t phase, volume, width, height;
    int32_t seekable, reserved;
};
enum { PHASE_STARTING = 0, PHASE_PLAYING, PHASE_PAUSED, PHASE_ENDED, PHASE_STOPPED, PHASE_ERROR };

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void fm_log(const char *fmt, ...) {
    FILE *f = fopen(LOG_FILE, "a");
    if (!f) return;
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    fprintf(f, "[%02d:%02d:%02d] ", tm.tm_hour, tm.tm_min, tm.tm_sec);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

/* ------------------------------------------------------------------ Pilot & PID */

static pid_t find_pilot(void) {
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *e;
    pid_t found = 0;
    while (!found && (e = readdir(d))) {
        pid_t pid = (pid_t)atoi(e->d_name);
        if (pid <= 0) continue;
        char path[64], comm[32] = "";
        snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (fgets(comm, sizeof(comm), f) && !strcmp(comm, "pilot\n")) found = pid;
        fclose(f);
    }
    closedir(d);
    return found;
}

static void pilot_continue(void) {
    if (g_pilot_pid > 0 && find_pilot() == g_pilot_pid) kill(g_pilot_pid, SIGCONT);
    g_pilot_pid = 0;
}

static void on_term(int sig) {
    (void)sig;
    g_quit = 1;
}

static void on_fatal(int sig) {
    pilot_continue();
    signal(sig, SIG_DFL);
    raise(sig);
}

static void pilot_pause(void) {
    g_pilot_pid = find_pilot();
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    signal(SIGSEGV, on_fatal);
    signal(SIGABRT, on_fatal);
    signal(SIGBUS, on_fatal);
    if (g_pilot_pid > 0) {
        kill(g_pilot_pid, SIGSTOP);
        fm_log("pilot %d stopped", (int)g_pilot_pid);
    }
}

static int single_instance(void) {
    FILE *f = fopen(PID_FILE, "r");
    if (f) {
        int other = 0;
        if (fscanf(f, "%d", &other) == 1 && other > 0 && other != getpid() && kill(other, 0) == 0) {
            fclose(f);
            return 0;
        }
        fclose(f);
    }
    f = fopen(PID_FILE, "w");
    if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
    return 1;
}

/* ------------------------------------------------------------------ Screen & Input */

static int screen_open(void) {
    for (int i = 0; i < 20; i++) {
        if (keys_grab(g_kfd) == 0) break;
        if (i == 19) { fm_log("buttons stay busy"); return -1; }
        usleep(100000);
    }
    for (int i = 0; i < 10; i++) {
        if (osd_open(&g_osd, 1) == 0) {
            if (g_rcfd < 0) g_rcfd = rc_udp_open();
            kbd_rc_fd = g_rcfd;   /* the keyboard reads the remote through our socket */
            return 0;
        }
        usleep(200000);
    }
    fm_log("osd_open failed");
    keys_ungrab(g_kfd);
    return -1;
}

static void screen_close(void) {
    if (g_rcfd >= 0) { close(g_rcfd); g_rcfd = -1; }
    kbd_rc_fd = -1;
    keys_ungrab(g_kfd);
    osd_close(&g_osd);
}

static int pending[16];
static int pending_count = 0;
static int64_t alt_down_at = 0;
static int alt_hold_fired = 0;
static int alt_taps = 0;
static int64_t alt_deadline = 0;
static int64_t last_key_at = 0;
/* X gives OK on release, but only for a press we saw: the X that opened us (launcher menu) or closed the player
 * is released here, and that release alone must not open the item under the cursor */
static int mode_pressed = 0;

static void reset_input_state(void) {
    pending_count = 0;
    alt_down_at = 0;
    alt_hold_fired = 0;
    alt_taps = 0;
    alt_deadline = 0;
    mode_pressed = 0;
    last_key_at = now_ms();
    struct input_event ev;
    while (g_kfd >= 0 && read(g_kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {}
}

static void handle_raw_key(uint16_t code, int32_t value) {
    last_key_at = now_ms();
    if (code == KEY_CODE_ALT) {
        if (value == 1) {
            alt_down_at = last_key_at;
            alt_hold_fired = 0;
        } else if (value == 0) {
            if (alt_down_at && !alt_hold_fired) {
                alt_taps++;
                if (alt_taps >= 2) {
                    alt_taps = 0;
                    alt_deadline = 0;
                    if (pending_count < 16) pending[pending_count++] = EV_CTX_MENU;
                } else {
                    alt_deadline = last_key_at + ALT_DOUBLE_MS;
                }
            }
            alt_down_at = 0;
            alt_hold_fired = 0;
        }
        return;
    }
    if (code == KEY_CODE_MODE) {
        if (value == 1) mode_pressed = 1;
        else if (value == 0 && mode_pressed) {
            mode_pressed = 0;
            if (pending_count < 16) pending[pending_count++] = EV_OK;
        }
        return;
    }
    if (code == KEY_CODE_UP && (value == 1 || value == 2)) {
        if (pending_count < 16) pending[pending_count++] = EV_UP;
        return;
    }
    if (code == KEY_CODE_DOWN && (value == 1 || value == 2)) {
        if (pending_count < 16) pending[pending_count++] = EV_DOWN;
        return;
    }
}

static void pump_keys(void) {
    struct input_event ev;
    while (g_kfd >= 0 && read(g_kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        if (ev.type != EV_KEY) continue;
        handle_raw_key(ev.code, ev.value);
    }
    struct rc_udp_pkt pkt;
    while (g_rcfd >= 0 && recv(g_rcfd, &pkt, sizeof(pkt), 0) == (ssize_t)sizeof(pkt)) {
        if (ntohl(pkt.magic) != 0x58524331u) continue;
        handle_raw_key(ntohs(pkt.code), (int32_t)ntohs(pkt.value));
    }
}

static int next_event(int timeout_ms) {
    int64_t until = now_ms() + timeout_ms;
    for (;;) {
        if (g_quit) return EV_IDLE;
        pump_keys();

        int64_t now = now_ms();
        /* Also keep ALT hold as an alias for Context Menu */
        if (alt_down_at && !alt_hold_fired && now - alt_down_at >= ALT_HOLD_MS) {
            alt_hold_fired = 1;
            alt_taps = 0;
            alt_deadline = 0;
            return EV_CTX_MENU;
        }
        if (pending_count > 0) {
            int e = pending[0];
            memmove(pending, pending + 1, (size_t)--pending_count * sizeof(pending[0]));
            return e;
        }
        if (alt_taps == 1 && now >= alt_deadline && !alt_down_at) {
            alt_taps = 0;
            alt_deadline = 0;
            return EV_BACK;
        }
        if (now - last_key_at > IDLE_EXIT_MS) return EV_IDLE;

        int wait = (int)(until - now);
        if (alt_down_at && !alt_hold_fired) {
            int left = (int)(alt_down_at + ALT_HOLD_MS - now);
            if (left < wait) wait = left;
        }
        if (alt_taps == 1 && !alt_down_at) {
            int left = (int)(alt_deadline - now);
            if (left < wait) wait = left;
        }
        if (wait < 0) wait = 0;
        if (wait == 0 && timeout_ms == 0) return EV_NONE;

        struct pollfd pfds[2];
        int nfds = 0;
        if (g_kfd >= 0) { pfds[nfds].fd = g_kfd; pfds[nfds].events = POLLIN; nfds++; }
        if (g_rcfd >= 0) { pfds[nfds].fd = g_rcfd; pfds[nfds].events = POLLIN; nfds++; }
        int ready = poll(pfds, (nfds_t)nfds, wait);
        if (ready > 0) {
            int got_in = 0;
            for (int i = 0; i < nfds; i++) if (pfds[i].revents & POLLIN) got_in = 1;
            if (got_in) continue;
            usleep(50000);
        }
        if (now_ms() >= until) return EV_NONE;
    }
}

static void show_notice(const struct ui_state *st, const char *title, const char *sub,
                        int is_error, int ms) {
    ui_draw_browser(&g_osd, st);
    ui_draw_overlay(&g_osd, title, sub, is_error);
    osd_present(&g_osd);
    int64_t end = now_ms() + ms;
    while (now_ms() < end && !g_quit) {
        int ev = next_event(100);
        if (ev == EV_OK || ev == EV_BACK || ev == EV_UP || ev == EV_DOWN) break;
    }
}

static int confirm_delete(const struct ui_state *st, const char *name) {
    int yes = 0; /* default to Cancel for safety */
    for (;;) {
        ui_draw_confirm(&g_osd, st, "DELETE ITEM?", name, yes);
        osd_present(&g_osd);
        int ev = next_event(500);
        if (ev == EV_IDLE || ev == EV_BACK) return 0;
        if (ev == EV_UP || ev == EV_DOWN) yes = !yes;
        else if (ev == EV_OK) return yes;
    }
}

/* ------------------------------------------------------------------ Player */

static void stop_other_players(void) {
    DIR *d = opendir("/proc");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        pid_t pid = (pid_t)atoi(e->d_name);
        if (pid <= 0 || pid == getpid()) continue;
        char path[64], comm[64] = "";
        snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        int match = fgets(comm, sizeof(comm), f) && !strncmp(comm, "xreal_miniplay", 14);
        fclose(f);
        if (match) kill(pid, SIGTERM);
    }
    closedir(d);
    usleep(200000);
}

static void launch_player(struct ui_state *st, const char *filepath) {
    int64_t start_ms = 0;
    if (st->settings.remember_pos) {
        int64_t saved = pos_get(&g_pos, filepath);
        if (saved > 5000) start_ms = saved;
    }

    ui_draw_browser(&g_osd, st);
    ui_draw_overlay(&g_osd, "Starting Player...", filepath, 0);
    osd_present(&g_osd);

    stop_other_players();
    screen_close();

    int st_fds[2] = {-1, -1};
    if (pipe(st_fds) != 0) st_fds[0] = st_fds[1] = -1;
    if (st_fds[0] >= 0) fcntl(st_fds[0], F_SETFL, fcntl(st_fds[0], F_GETFL, 0) | O_NONBLOCK);
    if (st_fds[1] >= 0) fcntl(st_fds[1], F_SETFL, fcntl(st_fds[1], F_GETFL, 0) | O_NONBLOCK);

    pid_t pid = fork();
    if (pid == 0) {
        int log = open(PLAYER_LOG, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (log >= 0 && lseek(log, 0, SEEK_END) > (1 << 20)) (void)!ftruncate(log, 0);
        if (log >= 0) {
            dprintf(log, "\n===== FM PLAY %s (start_ms=%lld)\n", filepath, (long long)start_ms);
            dup2(log, 1);
            dup2(log, 2);
            close(log);
        }
        if (st_fds[0] >= 0) close(st_fds[0]);

        pid_t helper = fork();
        if (helper == 0) {
            execl("/bin/sh", "sh", "/usrdata/opt/bin/pilot-off.sh", (char *)NULL);
            _exit(127);
        }
        if (helper > 0) (void)waitpid(helper, NULL, 0);

        setenv("LD_LIBRARY_PATH", "/lib:/usr/lib:/usrdata/pilot/bin", 1);
        FILE *pf = fopen("/usrdata/opt/ffmpeg60/preload", "r");
        if (pf) {
            char preload[512] = "";
            if (fgets(preload, sizeof(preload), pf)) {
                preload[strcspn(preload, "\r\n")] = '\0';
                if (preload[0]) setenv("LD_PRELOAD", preload, 1);
            }
            fclose(pf);
        }

        char start_arg[32], status_arg[16];
        snprintf(start_arg, sizeof(start_arg), "%lld", (long long)start_ms);
        snprintf(status_arg, sizeof(status_arg), "%d", st_fds[1]);
        if (st_fds[1] >= 0) {
            execl(PLAYER_BIN, "xreal_miniplay", "--hwdecode", "--report-audio",
                  "--start-ms", start_arg, "--status-fd", status_arg, filepath, (char *)NULL);
        } else {
            execl(PLAYER_BIN, "xreal_miniplay", "--hwdecode", "--report-audio",
                  "--start-ms", start_arg, filepath, (char *)NULL);
        }
        _exit(127);
    }

    if (st_fds[1] >= 0) close(st_fds[1]);
    int sfd = st_fds[0];
    struct player_status pst = {.position_ms = start_ms, .duration_ms = 0, .phase = PHASE_STARTING};
    int finished = 0;

    if (pid > 0) {
        int status = 0;
        for (;;) {
            if (sfd >= 0) {
                struct pollfd p = {.fd = sfd, .events = POLLIN};
                if (poll(&p, 1, 500) > 0) {
                    struct player_status s;
                    ssize_t n;
                    while ((n = read(sfd, &s, sizeof(s))) == (ssize_t)sizeof(s)) {
                        if (s.phase < 0) continue;
                        if (s.position_ms >= 0) pst.position_ms = s.position_ms;
                        if (s.duration_ms > 0) pst.duration_ms = s.duration_ms;
                        pst.phase = s.phase;
                        if (s.phase == PHASE_ENDED) finished = 1;
                    }
                    if (n == 0) { close(sfd); sfd = -1; }
                }
            } else {
                usleep(200000);
            }
            if (waitpid(pid, &status, WNOHANG) == pid) {
                fm_log("player exited (status=%d, pos=%lld/%lld, finished=%d) for %s",
                       WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                       (long long)pst.position_ms, (long long)pst.duration_ms, finished, filepath);
                break;
            }
        }
    }
    if (sfd >= 0) close(sfd);

    if (st->settings.remember_pos) {
        if (pst.duration_ms > 0 &&
            (pst.position_ms >= pst.duration_ms * 95 / 100 || pst.position_ms > pst.duration_ms - 15000)) {
            finished = 1;
        }
        if (finished) {
            pos_remove(&g_pos, filepath);
            pos_save(g_pos_file, &g_pos);
        } else if (pst.position_ms > 5000) {
            pos_set(&g_pos, filepath, pst.position_ms, pst.duration_ms);
            pos_save(g_pos_file, &g_pos);
        }
    }

    if (screen_open() != 0) {
        fm_log("failed to reopen screen after player");
        g_quit = 1;
        return;
    }
    /* Present twice so VO immediately flips away from the player's last frame */
    ui_draw_browser(&g_osd, st);
    osd_present(&g_osd);
    reset_input_state();
}

/* ------------------------------------------------------------------ Directory helpers */

static void clamp_scroll(struct ui_state *st) {
    if (st->list.count <= 0) {
        st->cursor = 0;
        st->scroll = 0;
        return;
    }
    if (st->cursor < 0) st->cursor = 0;
    if (st->cursor >= st->list.count) st->cursor = st->list.count - 1;
    if (st->cursor < st->scroll) st->scroll = st->cursor;
    if (st->cursor >= st->scroll + VISIBLE_ROWS) st->scroll = st->cursor - VISIBLE_ROWS + 1;
    if (st->scroll < 0) st->scroll = 0;
}

static void refresh_nfs_status(struct ui_state *st) {
    st->nfs_conf_err[0] = '\0';
    nfs_load_config(g_nfs_conf, &st->nfs_cfg, st->nfs_conf_err, sizeof(st->nfs_conf_err));
    st->nfs_mounted = nfs_is_mounted(st->nfs_cfg.mountpoint);
}

static const char *cursor_name(const struct ui_state *st) {
    return (st->list.count > 0 && st->cursor >= 0 && st->cursor < st->list.count) ? st->list.items[st->cursor].name : NULL;
}

/* LAST_FILE: line 1 = folder, line 2 = the item under the cursor */
static void last_save(const struct ui_state *st, int with_cursor) {
    static char saved_dir[1024];
    if (!st->cwd[0] || (!with_cursor && !strcmp(st->cwd, saved_dir))) return;
    const char *sel = (st->list.count > 0 && st->cursor >= 0 && st->cursor < st->list.count &&
                       !st->list.items[st->cursor].is_parent) ? st->list.items[st->cursor].name : "";
    static char saved[1024 + 256 + 2];
    char now[sizeof saved];
    snprintf(now, sizeof now, "%s\n%s\n", st->cwd, sel);
    if (!strcmp(now, saved)) return;
    FILE *f = fopen(LAST_FILE ".tmp", "w");
    if (!f) return;
    fputs(now, f);
    if (fclose(f) == 0 && rename(LAST_FILE ".tmp", LAST_FILE) == 0) {
        snprintf(saved, sizeof saved, "%s", now);
        snprintf(saved_dir, sizeof saved_dir, "%s", st->cwd);
    }
}

static int last_load(char *dir, size_t dcap, char *name, size_t ncap) {
    dir[0] = name[0] = '\0';
    FILE *f = fopen(LAST_FILE, "r");
    if (!f) return 0;
    if (fgets(dir, (int)dcap, f)) dir[strcspn(dir, "\r\n")] = '\0';
    if (fgets(name, (int)ncap, f)) name[strcspn(name, "\r\n")] = '\0';
    fclose(f);
    return dir[0] == '/';
}

static int is_under(const char *path, const char *root) {
    size_t n = strlen(root);
    while (n > 1 && root[n - 1] == '/') n--;
    return n && !strncmp(path, root, n) && (path[n] == '\0' || path[n] == '/');
}

static void load_dir(struct ui_state *st, const char *dir_in, const char *select_name) {
    /* callers pass st->cwd itself (re-read after sort / delete / paste): copy before cwd is overwritten */
    char dir[sizeof st->cwd], sel[256] = "";
    snprintf(dir, sizeof dir, "%s", dir_in);
    if (select_name) snprintf(sel, sizeof sel, "%s", select_name);
    select_name = sel;
    if (st->cwd[0] && g_osd.enabled > 0) {
        ui_draw_browser(&g_osd, st);
        ui_draw_overlay(&g_osd, "Loading Folder...", dir, 0);
        osd_present(&g_osd);
    }
    struct fs_list nl;
    if (fs_list_dir(dir, st->settings.sort, st->settings.show_hidden, &nl) != 0) {
        fm_log("fs_list_dir(%s) failed: %s", dir, strerror(errno));
        return;
    }
    fs_list_free(&st->list);
    st->list = nl;
    snprintf(st->cwd, sizeof(st->cwd), "%s", dir);
    st->top_focus = TOP_NONE;
    st->cursor = 0;
    st->scroll = 0;
    if (select_name && select_name[0]) {
        for (int i = 0; i < st->list.count; i++) {
            if (strcmp(st->list.items[i].name, select_name) == 0) {
                st->cursor = i;
                break;
            }
        }
    }
    clamp_scroll(st);
}

/* ------------------------------------------------------------------ Network Discovery & Connection Editor */

static int run_picker(const char *title, const char *subtitle,
                      const char *const *items, int count) {
    int cursor = 0, scroll = 0;
    const int vis = 12;
    for (;;) {
        ui_draw_picker(&g_osd, title, subtitle, items, count, cursor, scroll);
        osd_present(&g_osd);
        int ev = next_event(500);
        if (ev == EV_IDLE || ev == EV_BACK) return -1;
        if (count <= 0) continue;
        if (ev == EV_UP) {
            cursor = (cursor + count - 1) % count;
            if (cursor < scroll) scroll = cursor;
            if (cursor >= scroll + vis) scroll = cursor - vis + 1;
        } else if (ev == EV_DOWN) {
            cursor = (cursor + 1) % count;
            if (cursor < scroll) scroll = cursor;
            if (cursor >= scroll + vis) scroll = cursor - vis + 1;
        } else if (ev == EV_OK) {
            return cursor;
        }
    }
}

static void run_connection_editor(struct ui_state *st) {
    int cursor = 0;
    const int n = 6;
    for (;;) {
        char l0[128], l1[160], l2[160], l3[160], l4[160];
        snprintf(l0, sizeof(l0), "Protocol: %s (press X to toggle SMB / NFS)",
                 nfs_is_smb(&st->nfs_cfg) ? "SMB (SMB2/3, kernel cifs or FUSE)" : "NFS (Kernel)");
        snprintf(l1, sizeof(l1), "Server IP: %s", st->nfs_cfg.server[0] ? st->nfs_cfg.server : "(empty)");
        snprintf(l2, sizeof(l2), "Share / Export: %s", st->nfs_cfg.export_path[0] ? st->nfs_cfg.export_path : "(empty)");
        snprintf(l3, sizeof(l3), "Username: %s", st->nfs_cfg.user[0] ? st->nfs_cfg.user : "(Guest)");
        snprintf(l4, sizeof(l4), "Password: %s", st->nfs_cfg.password[0] ? "********" : "(empty)");
        const char *items[6] = {l0, l1, l2, l3, l4, "Save & Back"};

        ui_draw_picker(&g_osd, "EDIT CONNECTION (AIRMOUSE KEYBOARD)",
                       "Press X on any field to edit with AirMouse / button keyboard",
                       items, n, cursor, 0);
        osd_present(&g_osd);

        int ev = next_event(500);
        if (ev == EV_IDLE || ev == EV_BACK) {
            nfs_save_config(g_nfs_conf, &st->nfs_cfg);
            refresh_nfs_status(st);
            return;
        }
        if (ev == EV_UP) cursor = (cursor + n - 1) % n;
        else if (ev == EV_DOWN) cursor = (cursor + 1) % n;
        else if (ev == EV_OK) {
            if (cursor == 0) {
                snprintf(st->nfs_cfg.proto, sizeof(st->nfs_cfg.proto), "%s",
                         nfs_is_smb(&st->nfs_cfg) ? "nfs" : "smb");
            } else if (cursor == 1) {
                char buf[256];
                snprintf(buf, sizeof(buf), "%s", st->nfs_cfg.server);
                if (kbd_run(&g_osd, g_kfd, buf, sizeof(buf))) {
                    snprintf(st->nfs_cfg.server, sizeof(st->nfs_cfg.server), "%s", buf);
                }
                reset_input_state();
            } else if (cursor == 2) {
                char buf[512];
                snprintf(buf, sizeof(buf), "%s", st->nfs_cfg.export_path);
                if (kbd_run(&g_osd, g_kfd, buf, sizeof(buf))) {
                    snprintf(st->nfs_cfg.export_path, sizeof(st->nfs_cfg.export_path), "%s", buf);
                }
                reset_input_state();
            } else if (cursor == 3) {
                char buf[128];
                snprintf(buf, sizeof(buf), "%s", st->nfs_cfg.user);
                if (kbd_run(&g_osd, g_kfd, buf, sizeof(buf))) {
                    snprintf(st->nfs_cfg.user, sizeof(st->nfs_cfg.user), "%s", buf);
                }
                reset_input_state();
            } else if (cursor == 4) {
                char buf[128];
                snprintf(buf, sizeof(buf), "%s", st->nfs_cfg.password);
                if (kbd_run(&g_osd, g_kfd, buf, sizeof(buf))) {
                    snprintf(st->nfs_cfg.password, sizeof(st->nfs_cfg.password), "%s", buf);
                }
                reset_input_state();
            } else if (cursor == 5) {
                nfs_save_config(g_nfs_conf, &st->nfs_cfg);
                refresh_nfs_status(st);
                return;
            }
        }
    }
}

static void run_network_scan(struct ui_state *st) {
    ui_draw_overlay(&g_osd, "Scanning Network...", "mDNS / NetBIOS broadcast + LAN scan", 0);
    osd_present(&g_osd);

    struct net_server servers[MAX_DISCOVERED_SERVERS];
    int scount = discover_servers(st->nfs_cfg.server, servers, MAX_DISCOVERED_SERVERS);
    if (scount <= 0) {
        ui_draw_overlay(&g_osd, "No Servers Found", "Check Wi-Fi/USB network or edit IP manually", 1);
        osd_present(&g_osd);
        next_event(2500);
        return;
    }

    char labels[MAX_DISCOVERED_SERVERS][160];
    const char *ptrs[MAX_DISCOVERED_SERVERS];
    for (int i = 0; i < scount; i++) {
        snprintf(labels[i], sizeof(labels[i]), "%-16s   [%s%s%s]",
                 servers[i].ip,
                 servers[i].has_smb ? "SMB" : "",
                 (servers[i].has_smb && servers[i].has_nfs) ? " + " : "",
                 servers[i].has_nfs ? "NFS" : "");
        ptrs[i] = labels[i];
    }

    int pick = run_picker("DISCOVERED SERVERS", "Select a server to browse its shares", ptrs, scount);
    if (pick < 0) return;

    const struct net_server *srv = &servers[pick];
    snprintf(st->nfs_cfg.server, sizeof(st->nfs_cfg.server), "%s", srv->ip);
    if (srv->has_smb) {
        snprintf(st->nfs_cfg.proto, sizeof(st->nfs_cfg.proto), "smb");
        ui_draw_overlay(&g_osd, "Listing SMB Shares...", srv->ip, 0);
        osd_present(&g_osd);

        struct smb_share_item shares[MAX_DISCOVERED_SHARES];
        char err[160] = "";
        int sh_count = discover_smb_shares(&st->nfs_cfg, srv->ip, shares, MAX_DISCOVERED_SHARES,
                                           err, sizeof(err));
        if (sh_count > 0) {
            char slabels[MAX_DISCOVERED_SHARES][192];
            const char *sptrs[MAX_DISCOVERED_SHARES];
            for (int i = 0; i < sh_count; i++) {
                if (shares[i].remark[0]) {
                    snprintf(slabels[i], sizeof(slabels[i]), "/%s   (%s)", shares[i].name, shares[i].remark);
                } else {
                    snprintf(slabels[i], sizeof(slabels[i]), "/%s", shares[i].name);
                }
                sptrs[i] = slabels[i];
            }
            int sp = run_picker("SELECT SMB SHARE", srv->ip, sptrs, sh_count);
            if (sp >= 0) {
                snprintf(st->nfs_cfg.export_path, sizeof(st->nfs_cfg.export_path), "/%s", shares[sp].name);
                nfs_save_config(g_nfs_conf, &st->nfs_cfg);
                refresh_nfs_status(st);
                ui_draw_overlay(&g_osd, "Share Saved", st->nfs_cfg.export_path, 0);
                osd_present(&g_osd);
                next_event(1300);
            }
            return;
        }
        /* Share enumeration failed (e.g. auth needed): save IP and open Connection Editor */
        nfs_save_config(g_nfs_conf, &st->nfs_cfg);
        refresh_nfs_status(st);
        ui_draw_overlay(&g_osd, "Server Saved", err[0] ? err : "Enter Share/User/Password in Editor", 1);
        osd_present(&g_osd);
        next_event(2200);
        run_connection_editor(st);
    } else {
        snprintf(st->nfs_cfg.proto, sizeof(st->nfs_cfg.proto), "nfs");
        nfs_save_config(g_nfs_conf, &st->nfs_cfg);
        refresh_nfs_status(st);
        run_connection_editor(st);
    }
}

/* ------------------------------------------------------------------ Settings Screen */

static void run_settings(struct ui_state *st) {
    int cursor = 0;
    const int item_count = 8;
    refresh_nfs_status(st);

    for (;;) {
        ui_draw_settings(&g_osd, st, cursor);
        osd_present(&g_osd);

        int ev = next_event(500);
        if (ev == EV_IDLE || ev == EV_BACK) return;
        if (ev == EV_UP) {
            cursor = (cursor + item_count - 1) % item_count;
        } else if (ev == EV_DOWN) {
            cursor = (cursor + 1) % item_count;
        } else if (ev == EV_OK) {
            if (cursor == 0) {
                st->settings.sort = (enum sort_mode)((st->settings.sort + 1) % SORT_MODE_COUNT);
                fm_settings_save(g_fm_conf, &st->settings);
                load_dir(st, st->cwd, cursor_name(st));
            } else if (cursor == 1) {
                st->settings.remember_pos = !st->settings.remember_pos;
                fm_settings_save(g_fm_conf, &st->settings);
            } else if (cursor == 2) {
                st->settings.show_hidden = !st->settings.show_hidden;
                fm_settings_save(g_fm_conf, &st->settings);
                load_dir(st, st->cwd, cursor_name(st));
            } else if (cursor == 3) {
                refresh_nfs_status(st);
                char err[256] = "";
                if (!st->nfs_mounted) {
                    if (!st->nfs_cfg.loaded) {
                        ui_draw_settings(&g_osd, st, cursor);
                        ui_draw_overlay(&g_osd, "No Network Config", st->nfs_conf_err, 1);
                        osd_present(&g_osd);
                        next_event(2500);
                        continue;
                    }
                    ui_draw_settings(&g_osd, st, cursor);
                    ui_draw_overlay(&g_osd, "Mounting Volume...", st->nfs_cfg.server, 0);
                    osd_present(&g_osd);
                    if (nfs_mount(&st->nfs_cfg, err, sizeof(err)) == 0) {
                        st->nfs_mounted = nfs_is_mounted(st->nfs_cfg.mountpoint);
                        fm_log("Network volume mounted at %s", st->nfs_cfg.mountpoint);
                        ui_draw_settings(&g_osd, st, cursor);
                        ui_draw_overlay(&g_osd, "Volume Mounted", st->nfs_cfg.mountpoint, 0);
                        osd_present(&g_osd);
                        next_event(1400);
                    } else {
                        fm_log("Mount failed: %s", err);
                        ui_draw_settings(&g_osd, st, cursor);
                        ui_draw_overlay(&g_osd, "Mount Failed", err, 1);
                        osd_present(&g_osd);
                        next_event(3500);
                    }
                } else {
                    ui_draw_settings(&g_osd, st, cursor);
                    ui_draw_overlay(&g_osd, "Unmounting Volume...", st->nfs_cfg.mountpoint, 0);
                    osd_present(&g_osd);
                    if (ui_in_network_share(st)) {
                        load_dir(st, DEFAULT_START_DIR, NULL);
                    }
                    if (nfs_umount(st->nfs_cfg.mountpoint, err, sizeof(err)) == 0) {
                        st->nfs_mounted = 0;
                        fs_cache_invalidate(NULL);
                        fm_log("Network volume unmounted: %s", st->nfs_cfg.mountpoint);
                        ui_draw_settings(&g_osd, st, cursor);
                        ui_draw_overlay(&g_osd, "Volume Unmounted", st->nfs_cfg.mountpoint, 0);
                        osd_present(&g_osd);
                        next_event(1400);
                    } else {
                        fm_log("Umount failed: %s", err);
                        ui_draw_settings(&g_osd, st, cursor);
                        ui_draw_overlay(&g_osd, "Unmount Failed", err, 1);
                        osd_present(&g_osd);
                        next_event(3000);
                    }
                }
            } else if (cursor == 4) {
                run_network_scan(st);
            } else if (cursor == 5) {
                run_connection_editor(st);
            } else if (cursor == 6) {
                refresh_nfs_status(st);
                if (st->nfs_mounted) {
                    load_dir(st, st->nfs_cfg.mountpoint, NULL);
                    return;
                } else {
                    ui_draw_settings(&g_osd, st, cursor);
                    ui_draw_overlay(&g_osd, "Volume Not Mounted", "Select 'Mount Network Volume' first", 1);
                    osd_present(&g_osd);
                    next_event(2200);
                }
            } else if (cursor == 7) {
                return;
            }
        }
    }
}

/* ------------------------------------------------------------------ Context Menu */

static void run_context_menu(struct ui_state *st) {
    const struct fs_entry *sel = (st->top_focus == TOP_NONE && st->list.count > 0 && st->cursor < st->list.count)
                                 ? &st->list.items[st->cursor] : NULL;
    int can_copy = sel && !sel->is_parent;
    int can_mod  = can_copy && fs_can_modify_item(sel->path, st->nfs_cfg.mountpoint, st->nfs_mounted);
    int can_paste = st->clip.mode != CLIP_NONE &&
                    fs_is_writable_dir(st->cwd, st->nfs_cfg.mountpoint, st->nfs_mounted);

    struct ctx_menu_item items[8];
    int n = 0;
    if (can_mod) {
        items[n++] = (struct ctx_menu_item){ACT_DELETE, "Delete"};
    }
    if (can_copy) {
        items[n++] = (struct ctx_menu_item){ACT_COPY,   "Copy"};
    }
    if (can_mod) {
        items[n++] = (struct ctx_menu_item){ACT_CUT,    "Cut"};
    }
    if (can_paste) {
        items[n++] = (struct ctx_menu_item){ACT_PASTE,  "Paste here"};
    }
    if (st->nfs_mounted) {
        items[n++] = (struct ctx_menu_item){ACT_GOTO_NET,
            ui_in_network_share(st) ? "Go to Local Folder" : "Go to Network Share"};
    }
    items[n++] = (struct ctx_menu_item){ACT_SETTINGS,   "Settings"};
    items[n++] = (struct ctx_menu_item){ACT_EXIT_APP,   "Exit File Manager"};
    items[n++] = (struct ctx_menu_item){ACT_CLOSE_MENU, "Close"};

    int cursor = 0;
    const char *subj = can_copy ? sel->name : st->cwd;

    for (;;) {
        ui_draw_context_menu(&g_osd, st, items, n, cursor, subj);
        osd_present(&g_osd);

        int ev = next_event(500);
        if (ev == EV_IDLE) { g_quit = 1; return; }
        if (ev == EV_BACK) return;
        if (ev == EV_UP) {
            cursor = (cursor + n - 1) % n;
        } else if (ev == EV_DOWN) {
            cursor = (cursor + 1) % n;
        } else if (ev == EV_OK) {
            int act = items[cursor].id;
            if (act == ACT_CLOSE_MENU) {
                return;
            } else if (act == ACT_DELETE && can_mod) {
                if (!fs_can_modify_item(sel->path, st->nfs_cfg.mountpoint, st->nfs_mounted)) {
                    show_notice(st, "System Partition Protected", "Delete allowed only in /media_data & Share", 1, 2600);
                    return;
                }
                char target_path[1024], target_name[256];
                snprintf(target_path, sizeof(target_path), "%s", sel->path);
                snprintf(target_name, sizeof(target_name), "%s", sel->name);
                if (confirm_delete(st, target_name)) {
                    char err[256] = "";
                    ui_draw_browser(&g_osd, st);
                    ui_draw_overlay(&g_osd, "Deleting...", target_name, 0);
                    osd_present(&g_osd);
                    if (fs_delete(target_path, err, sizeof(err)) == 0) {
                        fs_cache_invalidate(st->cwd);
                        int old_cur = st->cursor;
                        load_dir(st, st->cwd, NULL);
                        if (old_cur >= st->list.count) old_cur = st->list.count - 1;
                        if (old_cur >= 0) st->cursor = old_cur;
                        clamp_scroll(st);
                        show_notice(st, "Deleted", target_name, 0, 1200);
                    } else {
                        show_notice(st, "Delete Failed", err, 1, 3000);
                    }
                }
                return;
            } else if (act == ACT_COPY && can_copy) {
                st->clip.mode = CLIP_COPY;
                snprintf(st->clip.path, sizeof(st->clip.path), "%s", sel->path);
                snprintf(st->clip.name, sizeof(st->clip.name), "%s", sel->name);
                show_notice(st, "Copied to Clipboard", sel->name, 0, 1100);
                return;
            } else if (act == ACT_CUT && can_mod) {
                st->clip.mode = CLIP_CUT;
                snprintf(st->clip.path, sizeof(st->clip.path), "%s", sel->path);
                snprintf(st->clip.name, sizeof(st->clip.name), "%s", sel->name);
                show_notice(st, "Cut to Clipboard", sel->name, 0, 1100);
                return;
            } else if (act == ACT_PASTE && can_paste) {
                if (!fs_is_writable_dir(st->cwd, st->nfs_cfg.mountpoint, st->nfs_mounted)) {
                    show_notice(st, "System Partition Protected", "Paste allowed only in /media_data & Share", 1, 2600);
                    return;
                }
                if (st->clip.mode == CLIP_CUT &&
                    !fs_can_modify_item(st->clip.path, st->nfs_cfg.mountpoint, st->nfs_mounted)) {
                    show_notice(st, "System Partition Protected", "Cannot move files out of system partition", 1, 2600);
                    return;
                }
                char err[256] = "";
                ui_draw_browser(&g_osd, st);
                ui_draw_overlay(&g_osd,
                                st->clip.mode == CLIP_COPY ? "Copying..." : "Moving...",
                                st->clip.name, 0);
                osd_present(&g_osd);
                int rc = (st->clip.mode == CLIP_COPY)
                         ? fs_copy(st->clip.path, st->cwd, err, sizeof(err))
                         : fs_move(st->clip.path, st->cwd, err, sizeof(err));
                if (rc == 0) {
                    fs_cache_invalidate(NULL);
                    char done_name[256];
                    snprintf(done_name, sizeof(done_name), "%s", st->clip.name);
                    if (st->clip.mode == CLIP_CUT) st->clip.mode = CLIP_NONE;
                    load_dir(st, st->cwd, done_name);
                    show_notice(st, "Done", done_name, 0, 1100);
                } else {
                    show_notice(st, "Operation Failed", err, 1, 3000);
                }
                return;
            } else if (act == ACT_GOTO_NET && st->nfs_mounted) {
                if (ui_in_network_share(st)) load_dir(st, DEFAULT_START_DIR, NULL);
                else load_dir(st, st->nfs_cfg.mountpoint, NULL);
                return;
            } else if (act == ACT_SETTINGS) {
                run_settings(st);
                return;
            } else if (act == ACT_EXIT_APP) {
                g_quit = 1;
                return;
            }
        }
    }
}

/* ------------------------------------------------------------------ Main */

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--conf") && i + 1 < argc) {
            snprintf(g_fm_conf, sizeof(g_fm_conf), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--nfs-conf") && i + 1 < argc) {
            snprintf(g_nfs_conf, sizeof(g_nfs_conf), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--pos-file") && i + 1 < argc) {
            snprintf(g_pos_file, sizeof(g_pos_file), "%s", argv[++i]);
        }
    }

    if (!single_instance()) return 0;
    pilot_pause();

    g_kfd = keys_open();
    if (g_kfd < 0) {
        fm_log("cannot open /dev/input/event0");
        pilot_continue();
        return 1;
    }
    if (screen_open() != 0) {
        close(g_kfd);
        pilot_continue();
        return 1;
    }

    struct ui_state st;
    memset(&st, 0, sizeof(st));
    st.top_focus = TOP_NONE;
    fm_settings_load(g_fm_conf, &st.settings);
    pos_load(g_pos_file, &g_pos);

    /* Never auto-mount: only read config & check whether already mounted. */
    refresh_nfs_status(&st);

    /* open where we were last time; a network share that is not mounted now (we never auto-mount) would only
     * show its empty mountpoint, so then (or if the folder is gone) start in the configured start folder */
    struct stat dst;
    char last_dir[1024], last_name[256];
    if (last_load(last_dir, sizeof last_dir, last_name, sizeof last_name) &&
        !(st.nfs_cfg.mountpoint[0] && is_under(last_dir, st.nfs_cfg.mountpoint) && !st.nfs_mounted) &&
        stat(last_dir, &dst) == 0 && S_ISDIR(dst.st_mode))
        load_dir(&st, last_dir, last_name);
    if (!st.cwd[0] && stat(st.settings.start_dir, &dst) == 0 && S_ISDIR(dst.st_mode))
        load_dir(&st, st.settings.start_dir, NULL);
    if (!st.cwd[0]) load_dir(&st, "/", NULL);
    reset_input_state();

    fm_log("started in %s (sort=%d, mounted=%d)", st.cwd, (int)st.settings.sort, st.nfs_mounted);

    int64_t marquee_start = now_ms();
    int dirty = 1;

    while (!g_quit) {
        int overflow = ui_selected_overflow(&st);
        int new_off = ui_calc_marquee_offset(overflow, now_ms() - marquee_start);
        if (new_off != st.marquee_offset) {
            st.marquee_offset = new_off;
            dirty = 1;
        }
        if (dirty) {
            ui_draw_browser(&g_osd, &st);
            osd_present(&g_osd);
            dirty = 0;
            last_save(&st, 0);   /* a new folder: at once; the cursor: before the player and on exit */
        }

        int ev = next_event(overflow > 0 ? 90 : 500);
        if (ev == EV_IDLE) break;
        if (ev == EV_NONE) continue;

        dirty = 1;
        if (ev == EV_UP) {
            if (st.top_focus == TOP_NONE) {
                if (st.cursor > 0) {
                    st.cursor--;
                    clamp_scroll(&st);
                } else {
                    /* Move focus up into the FAR top bar */
                    st.top_focus = TOP_SETTINGS;
                }
            } else if (st.top_focus == TOP_SETTINGS) {
                st.top_focus = TOP_NETWORK;
            } else {
                /* Wrap to bottom of file list */
                if (st.list.count > 0) {
                    st.top_focus = TOP_NONE;
                    st.cursor = st.list.count - 1;
                    clamp_scroll(&st);
                } else {
                    st.top_focus = TOP_SETTINGS;
                }
            }
            st.marquee_offset = 0;
            marquee_start = now_ms();
        } else if (ev == EV_DOWN) {
            if (st.top_focus == TOP_NETWORK) {
                st.top_focus = TOP_SETTINGS;
            } else if (st.top_focus == TOP_SETTINGS) {
                if (st.list.count > 0) {
                    st.top_focus = TOP_NONE;
                    st.cursor = 0;
                    clamp_scroll(&st);
                } else {
                    st.top_focus = TOP_NETWORK;
                }
            } else {
                if (st.cursor + 1 < st.list.count) {
                    st.cursor++;
                    clamp_scroll(&st);
                } else {
                    /* Wrap to top action bar */
                    st.top_focus = TOP_NETWORK;
                }
            }
            st.marquee_offset = 0;
            marquee_start = now_ms();
        } else if (ev == EV_CTX_MENU) {
            run_context_menu(&st);
            st.marquee_offset = 0;
            marquee_start = now_ms();
        } else if (ev == EV_BACK) {
            if (st.top_focus != TOP_NONE) {
                st.top_focus = TOP_NONE;
            } else if (strcmp(st.cwd, "/") != 0) {
                char prev_name[256] = "";
                const char *sl = strrchr(st.cwd, '/');
                if (sl && sl[1]) snprintf(prev_name, sizeof(prev_name), "%s", sl + 1);
                char parent[1024];
                snprintf(parent, sizeof(parent), "%s", st.cwd);
                char *psl = strrchr(parent, '/');
                if (psl == parent) parent[1] = '\0';
                else if (psl) *psl = '\0';
                load_dir(&st, parent, prev_name);
            }
            st.marquee_offset = 0;
            marquee_start = now_ms();
        } else if (ev == EV_OK) {
            if (st.top_focus == TOP_NETWORK) {
                refresh_nfs_status(&st);
                if (st.nfs_mounted) {
                    if (ui_in_network_share(&st)) load_dir(&st, DEFAULT_START_DIR, NULL);
                    else load_dir(&st, st.nfs_cfg.mountpoint, NULL);
                } else if (st.nfs_cfg.loaded) {
                    char err[256] = "";
                    ui_draw_browser(&g_osd, &st);
                    ui_draw_overlay(&g_osd, "Mounting Volume...", st.nfs_cfg.server, 0);
                    osd_present(&g_osd);
                    if (nfs_mount(&st.nfs_cfg, err, sizeof(err)) == 0) {
                        st.nfs_mounted = nfs_is_mounted(st.nfs_cfg.mountpoint);
                        fs_cache_invalidate(NULL);
                        fm_log("Network volume mounted via top button at %s", st.nfs_cfg.mountpoint);
                        load_dir(&st, st.nfs_cfg.mountpoint, NULL);
                    } else {
                        fm_log("Mount failed: %s", err);
                        show_notice(&st, "Mount Failed", err, 1, 3200);
                    }
                } else {
                    run_settings(&st);
                }
                st.marquee_offset = 0;
                marquee_start = now_ms();
            } else if (st.top_focus == TOP_SETTINGS) {
                run_settings(&st);
                st.marquee_offset = 0;
                marquee_start = now_ms();
            } else if (st.list.count > 0) {
                struct fs_entry sel = st.list.items[st.cursor];
                if (sel.is_dir) {
                    char prev_name[256] = "";
                    if (sel.is_parent) {
                        const char *sl = strrchr(st.cwd, '/');
                        if (sl && sl[1]) snprintf(prev_name, sizeof(prev_name), "%s", sl + 1);
                    }
                    load_dir(&st, sel.path, prev_name);
                } else {
                    /* Smart short probe before opening in player */
                    ui_draw_browser(&g_osd, &st);
                    ui_draw_overlay(&g_osd, "Checking Format...", sel.name, 0);
                    osd_present(&g_osd);

                    struct probe_result pr;
                    int ok = probe_video_file(sel.path, &pr);
                    if (ok) {
                        fm_log("probe OK (%s %dx%d): %s", pr.codec, pr.width, pr.height, sel.path);
                        last_save(&st, 1);
                        launch_player(&st, sel.path);
                    } else {
                        fm_log("probe REJECT (%s): %s", pr.reason, sel.path);
                        show_notice(&st, "Unsupported Format", pr.reason, 1, 3200);
                    }
                }
                st.marquee_offset = 0;
                marquee_start = now_ms();
            }
        }
    }

    last_save(&st, 1);
    fs_list_free(&st.list);
    fm_log("exiting to launcher");
    /* Wait until temple buttons are released so the launcher menu does not receive
     * a stray press/release immediately upon reopening. */
    for (int i = 0; i < 40; i++) {
        if (!keys_is_down(g_kfd, KEY_CODE_MODE) && !keys_is_down(g_kfd, KEY_CODE_ALT)) break;
        usleep(25000);
    }
    reset_input_state();
    alarm(3); /* guard against vendor binder/VO deadlock on close */
    screen_close();
    if (g_rcfd >= 0) close(g_rcfd);
    close(g_kfd);
    unlink(PID_FILE);
    pilot_continue();
    /* Use _exit() to bypass hanging vendor libdisplayservice/binder atexit destructors */
    _exit(0);
}
