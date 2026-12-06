#define _GNU_SOURCE
#include "fs.h"
#include "keys.h"
#include "nfs.h"
#include "osd.h"
#include "pos.h"
#include "probe.h"
#include "ui.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PLAYER_BIN   "/usrdata/opt/packages/player/xreal_miniplay"
#define PID_FILE     "/tmp/xreal_filemanager.pid"
#define LOG_FILE     "/tmp/xreal_filemanager.log"
#define PLAYER_LOG   "/tmp/xreal_fm_player.log"

enum {
    ALT_HOLD_MS  = 550,
    IDLE_EXIT_MS = 10 * 60 * 1000,
    VISIBLE_ROWS = 14,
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
    ACT_COPY = 1,
    ACT_CUT,
    ACT_PASTE,
    ACT_GOTO_NFS,
    ACT_SETTINGS,
    ACT_EXIT_APP,
    ACT_CLOSE_MENU,
};

static struct osd g_osd;
static int g_kfd = -1;
static pid_t g_pilot_pid = 0;
static volatile sig_atomic_t g_quit = 0;

static char g_fm_conf[512] = DEFAULT_FM_CONF;
static char g_nfs_conf[512] = DEFAULT_NFS_CONF;
static char g_pos_file[512] = DEFAULT_POS_FILE;
static struct pos_store g_pos;

/* xreal_miniplay status record on --status-fd (matches xreal-one-pro-player) */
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
        if (osd_open(&g_osd, 1) == 0) return 0;
        usleep(200000);
    }
    fm_log("osd_open failed");
    keys_ungrab(g_kfd);
    return -1;
}

static void screen_close(void) {
    keys_ungrab(g_kfd);
    osd_close(&g_osd);
}

static int pending[16];
static int pending_count = 0;
static int64_t alt_down_at = 0;
static int alt_hold_fired = 0;
static int64_t last_key_at = 0;

static void reset_input_state(void) {
    pending_count = 0;
    alt_down_at = 0;
    alt_hold_fired = 0;
    last_key_at = now_ms();
    /* Drain stale input events */
    struct input_event ev;
    while (g_kfd >= 0 && read(g_kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {}
}

static void pump_keys(void) {
    struct input_event ev;
    while (g_kfd >= 0 && read(g_kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        if (ev.type != EV_KEY) continue;
        last_key_at = now_ms();

        if (ev.code == KEY_CODE_ALT) {
            if (ev.value == 1) {
                alt_down_at = last_key_at;
                alt_hold_fired = 0;
            } else if (ev.value == 0) {
                if (alt_down_at && !alt_hold_fired && pending_count < 16) {
                    pending[pending_count++] = EV_BACK;
                }
                alt_down_at = 0;
                alt_hold_fired = 0;
            }
            continue;
        }
        if (ev.code == KEY_CODE_MODE) {
            if (ev.value == 1 && pending_count < 16) pending[pending_count++] = EV_OK;
            continue;
        }
        if (ev.code == KEY_CODE_UP && (ev.value == 1 || ev.value == 2)) {
            if (pending_count < 16) pending[pending_count++] = EV_UP;
            continue;
        }
        if (ev.code == KEY_CODE_DOWN && (ev.value == 1 || ev.value == 2)) {
            if (pending_count < 16) pending[pending_count++] = EV_DOWN;
            continue;
        }
    }
}

static int next_event(int timeout_ms) {
    int64_t until = now_ms() + timeout_ms;
    for (;;) {
        if (g_quit) return EV_IDLE;
        pump_keys();

        int64_t now = now_ms();
        if (alt_down_at && !alt_hold_fired && now - alt_down_at >= ALT_HOLD_MS) {
            alt_hold_fired = 1;
            return EV_CTX_MENU;
        }
        if (pending_count > 0) {
            int e = pending[0];
            memmove(pending, pending + 1, (size_t)--pending_count * sizeof(pending[0]));
            return e;
        }
        if (now - last_key_at > IDLE_EXIT_MS) return EV_IDLE;

        int wait = (int)(until - now);
        if (alt_down_at && !alt_hold_fired) {
            int left = (int)(alt_down_at + ALT_HOLD_MS - now);
            if (left < wait) wait = left;
        }
        if (wait < 0) wait = 0;
        if (wait == 0 && timeout_ms == 0) return EV_NONE;

        struct pollfd p = {.fd = g_kfd, .events = POLLIN};
        int ready = poll(&p, 1, wait);
        if (ready > 0 && (p.revents & POLLIN)) continue;
        if (ready > 0) usleep(50000);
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
    ui_draw_overlay(&g_osd, "Запуск плеера...", filepath, 0);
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
                        if (s.phase < 0) continue; /* audio track info record */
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

static void load_dir(struct ui_state *st, const char *dir, const char *select_name) {
    struct fs_list nl;
    if (fs_list_dir(dir, st->settings.sort, st->settings.show_hidden, &nl) != 0) {
        fm_log("fs_list_dir(%s) failed: %s", dir, strerror(errno));
        return;
    }
    fs_list_free(&st->list);
    st->list = nl;
    snprintf(st->cwd, sizeof(st->cwd), "%s", dir);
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

/* ------------------------------------------------------------------ Settings Screen */

static void run_settings(struct ui_state *st) {
    int cursor = 0;
    const int item_count = 7;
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
                load_dir(st, st->cwd, NULL);
            } else if (cursor == 1) {
                st->settings.remember_pos = !st->settings.remember_pos;
                fm_settings_save(g_fm_conf, &st->settings);
            } else if (cursor == 2) {
                st->settings.show_hidden = !st->settings.show_hidden;
                fm_settings_save(g_fm_conf, &st->settings);
                load_dir(st, st->cwd, NULL);
            } else if (cursor == 3) {
                refresh_nfs_status(st);
                char err[256] = "";
                if (!st->nfs_mounted) {
                    if (!st->nfs_cfg.loaded) {
                        ui_draw_settings(&g_osd, st, cursor);
                        ui_draw_overlay(&g_osd, "Нет настроек NFS", st->nfs_conf_err, 1);
                        osd_present(&g_osd);
                        next_event(2500);
                        continue;
                    }
                    ui_draw_settings(&g_osd, st, cursor);
                    ui_draw_overlay(&g_osd, "Монтирование тома...", st->nfs_cfg.server, 0);
                    osd_present(&g_osd);
                    if (nfs_mount(&st->nfs_cfg, err, sizeof(err)) == 0) {
                        st->nfs_mounted = nfs_is_mounted(st->nfs_cfg.mountpoint);
                        fm_log("NFS mounted at %s", st->nfs_cfg.mountpoint);
                        ui_draw_settings(&g_osd, st, cursor);
                        ui_draw_overlay(&g_osd, "Том смонтирован", st->nfs_cfg.mountpoint, 0);
                        osd_present(&g_osd);
                        next_event(1600);
                    } else {
                        fm_log("NFS mount failed: %s", err);
                        ui_draw_settings(&g_osd, st, cursor);
                        ui_draw_overlay(&g_osd, "Ошибка монтирования", err, 1);
                        osd_present(&g_osd);
                        next_event(3500);
                    }
                } else {
                    ui_draw_settings(&g_osd, st, cursor);
                    ui_draw_overlay(&g_osd, "Размонтирование тома...", st->nfs_cfg.mountpoint, 0);
                    osd_present(&g_osd);
                    /* Leave mountpoint before unmounting if currently inside it */
                    size_t mplen = strlen(st->nfs_cfg.mountpoint);
                    if (strncmp(st->cwd, st->nfs_cfg.mountpoint, mplen) == 0) {
                        load_dir(st, DEFAULT_START_DIR, NULL);
                    }
                    if (nfs_umount(st->nfs_cfg.mountpoint, err, sizeof(err)) == 0) {
                        st->nfs_mounted = 0;
                        fm_log("NFS unmounted: %s", st->nfs_cfg.mountpoint);
                        ui_draw_settings(&g_osd, st, cursor);
                        ui_draw_overlay(&g_osd, "Том размонтирован", st->nfs_cfg.mountpoint, 0);
                        osd_present(&g_osd);
                        next_event(1500);
                    } else {
                        fm_log("NFS umount failed: %s", err);
                        ui_draw_settings(&g_osd, st, cursor);
                        ui_draw_overlay(&g_osd, "Ошибка размонтирования", err, 1);
                        osd_present(&g_osd);
                        next_event(3000);
                    }
                }
            } else if (cursor == 4) {
                refresh_nfs_status(st);
                if (st->nfs_mounted) {
                    load_dir(st, st->nfs_cfg.mountpoint, NULL);
                    return;
                } else {
                    ui_draw_settings(&g_osd, st, cursor);
                    ui_draw_overlay(&g_osd, "Том не смонтирован", "Сначала нажмите 'Смонтировать том'", 1);
                    osd_present(&g_osd);
                    next_event(2200);
                }
            } else if (cursor == 5) {
                load_dir(st, DEFAULT_START_DIR, NULL);
                return;
            } else if (cursor == 6) {
                return;
            }
        }
    }
}

/* ------------------------------------------------------------------ Context Menu */

static void run_context_menu(struct ui_state *st) {
    const struct fs_entry *sel = (st->list.count > 0 && st->cursor < st->list.count)
                                 ? &st->list.items[st->cursor] : NULL;
    int can_clip = sel && !sel->is_parent;

    struct ctx_menu_item items[8];
    int n = 0;
    if (can_clip) {
        items[n++] = (struct ctx_menu_item){ACT_COPY, "Копировать"};
        items[n++] = (struct ctx_menu_item){ACT_CUT,  "Вырезать"};
    }
    if (st->clip.mode != CLIP_NONE) {
        items[n++] = (struct ctx_menu_item){ACT_PASTE, "Вставить сюда"};
    }
    if (st->nfs_mounted) {
        items[n++] = (struct ctx_menu_item){ACT_GOTO_NFS, "Перейти в том NFS"};
    }
    items[n++] = (struct ctx_menu_item){ACT_SETTINGS,   "Настройки"};
    items[n++] = (struct ctx_menu_item){ACT_EXIT_APP,   "Выход из менеджера"};
    items[n++] = (struct ctx_menu_item){ACT_CLOSE_MENU, "Закрыть"};

    int cursor = 0;
    const char *subj = can_clip ? sel->name : st->cwd;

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
            } else if (act == ACT_COPY && can_clip) {
                st->clip.mode = CLIP_COPY;
                snprintf(st->clip.path, sizeof(st->clip.path), "%s", sel->path);
                snprintf(st->clip.name, sizeof(st->clip.name), "%s", sel->name);
                show_notice(st, "Скопировано в буфер", sel->name, 0, 1200);
                return;
            } else if (act == ACT_CUT && can_clip) {
                st->clip.mode = CLIP_CUT;
                snprintf(st->clip.path, sizeof(st->clip.path), "%s", sel->path);
                snprintf(st->clip.name, sizeof(st->clip.name), "%s", sel->name);
                show_notice(st, "Вырезано в буфер", sel->name, 0, 1200);
                return;
            } else if (act == ACT_PASTE && st->clip.mode != CLIP_NONE) {
                char err[256] = "";
                ui_draw_browser(&g_osd, st);
                ui_draw_overlay(&g_osd,
                                st->clip.mode == CLIP_COPY ? "Копирование..." : "Перемещение...",
                                st->clip.name, 0);
                osd_present(&g_osd);
                int rc = (st->clip.mode == CLIP_COPY)
                         ? fs_copy(st->clip.path, st->cwd, err, sizeof(err))
                         : fs_move(st->clip.path, st->cwd, err, sizeof(err));
                if (rc == 0) {
                    char done_name[256];
                    snprintf(done_name, sizeof(done_name), "%s", st->clip.name);
                    if (st->clip.mode == CLIP_CUT) st->clip.mode = CLIP_NONE;
                    load_dir(st, st->cwd, done_name);
                    show_notice(st, "Готово", done_name, 0, 1200);
                } else {
                    show_notice(st, "Ошибка операции", err, 1, 3000);
                }
                return;
            } else if (act == ACT_GOTO_NFS && st->nfs_mounted) {
                load_dir(st, st->nfs_cfg.mountpoint, NULL);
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
    fm_settings_load(g_fm_conf, &st.settings);
    pos_load(g_pos_file, &g_pos);

    /* Never auto-mount NFS: only read config & check whether already mounted. */
    refresh_nfs_status(&st);

    struct stat dst;
    const char *start = (stat(st.settings.start_dir, &dst) == 0 && S_ISDIR(dst.st_mode))
                        ? st.settings.start_dir : "/";
    load_dir(&st, start, NULL);
    reset_input_state();

    fm_log("started in %s (sort=%d, nfs_mounted=%d)", st.cwd, (int)st.settings.sort, st.nfs_mounted);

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
        }

        int ev = next_event(overflow > 0 ? 90 : 500);
        if (ev == EV_IDLE) break;
        if (ev == EV_NONE) continue;

        dirty = 1;
        if (ev == EV_UP && st.list.count > 0) {
            st.cursor = (st.cursor + st.list.count - 1) % st.list.count;
            clamp_scroll(&st);
            st.marquee_offset = 0;
            marquee_start = now_ms();
        } else if (ev == EV_DOWN && st.list.count > 0) {
            st.cursor = (st.cursor + 1) % st.list.count;
            clamp_scroll(&st);
            st.marquee_offset = 0;
            marquee_start = now_ms();
        } else if (ev == EV_CTX_MENU) {
            run_context_menu(&st);
            st.marquee_offset = 0;
            marquee_start = now_ms();
        } else if (ev == EV_BACK) {
            if (strcmp(st.cwd, "/") != 0) {
                char prev_name[256] = "";
                const char *sl = strrchr(st.cwd, '/');
                if (sl && sl[1]) snprintf(prev_name, sizeof(prev_name), "%s", sl + 1);
                char parent[1024];
                snprintf(parent, sizeof(parent), "%s", st.cwd);
                char *psl = strrchr(parent, '/');
                if (psl == parent) parent[1] = '\0';
                else if (psl) *psl = '\0';
                load_dir(&st, parent, prev_name);
                st.marquee_offset = 0;
                marquee_start = now_ms();
            }
        } else if (ev == EV_OK && st.list.count > 0) {
            struct fs_entry sel = st.list.items[st.cursor];
            if (sel.is_dir) {
                char prev_name[256] = "";
                if (sel.is_parent) {
                    const char *sl = strrchr(st.cwd, '/');
                    if (sl && sl[1]) snprintf(prev_name, sizeof(prev_name), "%s", sl + 1);
                }
                load_dir(&st, sel.path, prev_name);
                st.marquee_offset = 0;
                marquee_start = now_ms();
            } else {
                /* Smart short probe before opening in player */
                ui_draw_browser(&g_osd, &st);
                ui_draw_overlay(&g_osd, "Проверка формата...", sel.name, 0);
                osd_present(&g_osd);

                struct probe_result pr;
                int ok = probe_video_file(sel.path, &pr);
                if (ok) {
                    fm_log("probe OK (%s %dx%d): %s", pr.codec, pr.width, pr.height, sel.path);
                    launch_player(&st, sel.path);
                } else {
                    fm_log("probe REJECT (%s): %s", pr.reason, sel.path);
                    show_notice(&st, "Формат не поддерживается", pr.reason, 1, 3200);
                }
                st.marquee_offset = 0;
                marquee_start = now_ms();
            }
        }
    }

    fs_list_free(&st.list);
    screen_close();
    close(g_kfd);
    unlink(PID_FILE);
    pilot_continue();
    return 0;
}
