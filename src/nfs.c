#define _GNU_SOURCE
#include "nfs.h"
#include "smb_fuse.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int nfs_is_smb(const struct nfs_config *cfg) {
    if (!cfg) return 0;
    return !strcasecmp(cfg->proto, "smb") || !strcasecmp(cfg->proto, "smb2") ||
           !strcasecmp(cfg->proto, "smb3") || !strcasecmp(cfg->proto, "cifs");
}

static void trim_inplace(char *s) {
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) s[--len] = '\0';
    /* Strip surrounding single or double quotes if present */
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') || (s[0] == '\'' && s[len - 1] == '\''))) {
        s[len - 1] = '\0';
        memmove(s, s + 1, len - 1);
    }
}

static int mkdir_p(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

int nfs_load_config(const char *conf_path, struct nfs_config *cfg, char *err, size_t err_cap) {
    memset(cfg, 0, sizeof(*cfg));
    snprintf(cfg->proto, sizeof(cfg->proto), "nfs");
    snprintf(cfg->mountpoint, sizeof(cfg->mountpoint), "%s", DEFAULT_NFS_MOUNTPOINT);
    snprintf(cfg->version, sizeof(cfg->version), "3");
    snprintf(cfg->auth, sizeof(cfg->auth), "sys");
    snprintf(cfg->options, sizeof(cfg->options), "nolock,soft,timeo=30,retrans=2,tcp");

    FILE *f = fopen(conf_path, "r");
    if (!f) {
        if (err && err_cap) snprintf(err, err_cap, "Missing config %s", conf_path);
        return -1;
    }

    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p || *p == '#' || *p == ';') continue;

        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = p;
        char *val = eq + 1;
        trim_inplace(key);
        trim_inplace(val);

        if (!strcasecmp(key, "PROTO")) snprintf(cfg->proto, sizeof(cfg->proto), "%s", val);
        else if (!strcasecmp(key, "SERVER") || !strcasecmp(key, "HOST")) snprintf(cfg->server, sizeof(cfg->server), "%s", val);
        else if (!strcasecmp(key, "EXPORT") || !strcasecmp(key, "SHARE") || !strcasecmp(key, "PATH")) snprintf(cfg->export_path, sizeof(cfg->export_path), "%s", val);
        else if (!strcasecmp(key, "MOUNTPOINT") || !strcasecmp(key, "MOUNT")) snprintf(cfg->mountpoint, sizeof(cfg->mountpoint), "%s", val);
        else if (!strcasecmp(key, "VERSION") || !strcasecmp(key, "VERS")) snprintf(cfg->version, sizeof(cfg->version), "%s", val);
        else if (!strcasecmp(key, "AUTH") || !strcasecmp(key, "SEC")) snprintf(cfg->auth, sizeof(cfg->auth), "%s", val);
        else if (!strcasecmp(key, "DOMAIN") || !strcasecmp(key, "WORKGROUP")) snprintf(cfg->domain, sizeof(cfg->domain), "%s", val);
        else if (!strcasecmp(key, "USER") || !strcasecmp(key, "USERNAME")) snprintf(cfg->user, sizeof(cfg->user), "%s", val);
        else if (!strcasecmp(key, "PASS") || !strcasecmp(key, "PASSWORD")) snprintf(cfg->password, sizeof(cfg->password), "%s", val);
        else if (!strcasecmp(key, "UID")) snprintf(cfg->uid, sizeof(cfg->uid), "%s", val);
        else if (!strcasecmp(key, "GID")) snprintf(cfg->gid, sizeof(cfg->gid), "%s", val);
        else if (!strcasecmp(key, "OPTIONS") || !strcasecmp(key, "OPTS")) snprintf(cfg->options, sizeof(cfg->options), "%s", val);
    }
    fclose(f);

    /* Strip trailing slash on mountpoint (except root) */
    size_t mplen = strlen(cfg->mountpoint);
    while (mplen > 1 && cfg->mountpoint[mplen - 1] == '/') cfg->mountpoint[--mplen] = '\0';

    if (!cfg->server[0] || !cfg->export_path[0]) {
        if (err && err_cap) snprintf(err, err_cap, "Set SERVER and EXPORT in %s", conf_path);
        return -1;
    }
    cfg->loaded = 1;
    return 0;
}

int nfs_save_config(const char *conf_path, const struct nfs_config *cfg) {
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s.tmp", conf_path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    FILE *f = fdopen(fd, "w");
    if (!f) { close(fd); unlink(tmp); return -1; }
    fprintf(f, "# XREAL File Manager network share config (manual mount only)\n");
    fprintf(f, "PROTO=%s\n", cfg->proto[0] ? cfg->proto : "smb");
    fprintf(f, "SERVER=%s\n", cfg->server);
    fprintf(f, "EXPORT=%s\n", cfg->export_path);
    fprintf(f, "MOUNTPOINT=%s\n", cfg->mountpoint[0] ? cfg->mountpoint : DEFAULT_NFS_MOUNTPOINT);
    fprintf(f, "USER=%s\n", cfg->user);
    fprintf(f, "PASSWORD=%s\n", cfg->password);
    fprintf(f, "DOMAIN=%s\n", cfg->domain);
    fprintf(f, "VERSION=%s\n", cfg->version[0] ? cfg->version : "3");
    fprintf(f, "AUTH=%s\n", cfg->auth[0] ? cfg->auth : "sys");
    fprintf(f, "OPTIONS=%s\n", cfg->options[0] ? cfg->options : "nolock,soft,timeo=30,retrans=2,tcp");
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    chmod(tmp, 0600);
    return rename(tmp, conf_path);
}

int nfs_is_mounted(const char *mountpoint) {
    if (!mountpoint || !mountpoint[0]) return 0;
    char target[512];
    snprintf(target, sizeof(target), "%s", mountpoint);
    size_t tlen = strlen(target);
    while (tlen > 1 && target[tlen - 1] == '/') target[--tlen] = '\0';

    FILE *f = fopen("/proc/mounts", "r");
    if (!f) return 0;
    char line[1024];
    int mounted = 0;
    while (fgets(line, sizeof(line), f)) {
        char dev[256], mp[512], fstype[64];
        if (sscanf(line, "%255s %511s %63s", dev, mp, fstype) == 3) {
            if (strcmp(mp, target) == 0) {
                mounted = 1;
                break;
            }
        }
    }
    fclose(f);
    return mounted;
}

static int run_cmd_timeout(char *const argv[], int timeout_sec, char *err, size_t err_cap) {
    int pfd[2];
    if (pipe(pfd) != 0) {
        if (err && err_cap) snprintf(err, err_cap, "pipe error: %s", strerror(errno));
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        if (err && err_cap) snprintf(err, err_cap, "fork error: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDERR_FILENO);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        execvp(argv[0], argv);
        dprintf(STDERR_FILENO, "exec %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, fcntl(pfd[0], F_GETFL, 0) | O_NONBLOCK);

    char out[512] = "";
    size_t used = 0;
    int status = 0;
    int done = 0;
    struct timespec ts0, ts1;
    clock_gettime(CLOCK_MONOTONIC, &ts0);

    for (;;) {
        char tmp[128];
        ssize_t n = read(pfd[0], tmp, sizeof(tmp));
        while (n > 0) {
            if (used + 1 < sizeof(out)) {
                size_t copy = (size_t)n;
                if (used + copy >= sizeof(out)) copy = sizeof(out) - 1 - used;
                memcpy(out + used, tmp, copy);
                used += copy;
                out[used] = '\0';
            }
            n = read(pfd[0], tmp, sizeof(tmp));
        }

        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            done = 1;
            break;
        }
        clock_gettime(CLOCK_MONOTONIC, &ts1);
        if (ts1.tv_sec - ts0.tv_sec >= timeout_sec) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            close(pfd[0]);
            if (err && err_cap) snprintf(err, err_cap, "Timeout (%d s)", timeout_sec);
            return -1;
        }
        usleep(50000);
    }

    /* Drain any remaining bytes */
    for (;;) {
        char tmp[128];
        ssize_t n = read(pfd[0], tmp, sizeof(tmp));
        if (n <= 0) break;
        if (used + 1 < sizeof(out)) {
            size_t copy = (size_t)n;
            if (used + copy >= sizeof(out)) copy = sizeof(out) - 1 - used;
            memcpy(out + used, tmp, copy);
            used += copy;
            out[used] = '\0';
        }
    }
    close(pfd[0]);

    if (done && WIFEXITED(status) && WEXITSTATUS(status) == 0) return 0;

    /* Take first non-empty line for UI */
    char *nl = strpbrk(out, "\r\n");
    if (nl) *nl = '\0';
    trim_inplace(out);
    if (err && err_cap) {
        if (out[0]) snprintf(err, err_cap, "%s", out);
        else snprintf(err, err_cap, "Command %s failed (code %d)", argv[0],
                      WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    }
    return -1;
}

static void append_opt(char *opts, size_t cap, const char *piece) {
    if (!piece || !piece[0]) return;
    size_t len = strlen(opts);
    if (len > 0 && len + 1 < cap) {
        opts[len++] = ',';
        opts[len] = '\0';
    }
    snprintf(opts + len, cap - len, "%s", piece);
}

static int do_mount_once(const struct nfs_config *cfg, int include_sec, char *err, size_t err_cap) {
    char source[800];
    char opts[1024] = "";
    char piece[256];

    if (strcasecmp(cfg->proto, "cifs") == 0) {
        snprintf(source, sizeof(source), "//%s/%s", cfg->server,
                 cfg->export_path[0] == '/' ? cfg->export_path + 1 : cfg->export_path);
        if (cfg->user[0]) {
            snprintf(piece, sizeof(piece), "username=%s", cfg->user);
            append_opt(opts, sizeof(opts), piece);
        }
        if (cfg->password[0]) {
            snprintf(piece, sizeof(piece), "password=%s", cfg->password);
            append_opt(opts, sizeof(opts), piece);
        }
        if (cfg->version[0]) {
            snprintf(piece, sizeof(piece), "vers=%s", cfg->version);
            append_opt(opts, sizeof(opts), piece);
        }
        if (cfg->uid[0]) {
            snprintf(piece, sizeof(piece), "uid=%s", cfg->uid);
            append_opt(opts, sizeof(opts), piece);
        }
        if (cfg->gid[0]) {
            snprintf(piece, sizeof(piece), "gid=%s", cfg->gid);
            append_opt(opts, sizeof(opts), piece);
        }
        if (cfg->options[0]) append_opt(opts, sizeof(opts), cfg->options);

        char *argv[] = {"mount", "-t", "cifs", "-o", opts, source, (char *)cfg->mountpoint, NULL};
        return run_cmd_timeout(argv, 12, err, err_cap);
    }

    /* Default: NFS */
    snprintf(source, sizeof(source), "%s:%s", cfg->server, cfg->export_path);
    if (cfg->version[0]) {
        snprintf(piece, sizeof(piece), "vers=%s", cfg->version);
        append_opt(opts, sizeof(opts), piece);
    }
    if (include_sec && cfg->auth[0]) {
        snprintf(piece, sizeof(piece), "sec=%s", cfg->auth);
        append_opt(opts, sizeof(opts), piece);
    }
    if (cfg->options[0]) append_opt(opts, sizeof(opts), cfg->options);

    char *argv[] = {"mount", "-t", "nfs", "-o", opts, source, (char *)cfg->mountpoint, NULL};
    return run_cmd_timeout(argv, 12, err, err_cap);
}

int nfs_mount(const struct nfs_config *cfg, char *err, size_t err_cap) {
    if (!cfg || !cfg->loaded) {
        if (err && err_cap) snprintf(err, err_cap, "Network config not loaded");
        return -1;
    }
    if (nfs_is_mounted(cfg->mountpoint)) {
        return 0;
    }
    if (mkdir_p(cfg->mountpoint) != 0) {
        if (err && err_cap) snprintf(err, err_cap, "mkdir %s: %s", cfg->mountpoint, strerror(errno));
        return -1;
    }
    if (nfs_is_smb(cfg)) {
        return smb_fuse_mount(cfg, err, err_cap);
    }
    if (do_mount_once(cfg, 1, err, err_cap) == 0) return 0;

    /* BusyBox mount on some kernels rejects explicit sec=sys; retry cleanly without it */
    if (strcasecmp(cfg->proto, "nfs") == 0 && strcasecmp(cfg->auth, "sys") == 0) {
        char retry_err[256] = "";
        if (do_mount_once(cfg, 0, retry_err, sizeof(retry_err)) == 0) return 0;
        if (retry_err[0] && err && err_cap) snprintf(err, err_cap, "%s", retry_err);
    }
    return -1;
}

int nfs_umount(const char *mountpoint, char *err, size_t err_cap) {
    if (!mountpoint || !mountpoint[0]) return -1;
    if (!nfs_is_mounted(mountpoint)) return 0;
    char *argv[] = {"umount", (char *)mountpoint, NULL};
    return run_cmd_timeout(argv, 8, err, err_cap);
}
