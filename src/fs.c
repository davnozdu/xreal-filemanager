#define _GNU_SOURCE
#include "fs.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const char *sort_mode_label(enum sort_mode m) {
    switch (m) {
        case SORT_DATE_DESC: return "Date (newest)";
        case SORT_DATE_ASC:  return "Date (oldest)";
        case SORT_NAME_ASC:  return "Name (A-Z)";
        case SORT_SIZE_DESC: return "Size (largest)";
        default:             return "Date (newest)";
    }
}

void fm_settings_default(struct fm_settings *s) {
    memset(s, 0, sizeof(*s));
    s->sort = SORT_DATE_DESC;
    s->show_hidden = 0;
    s->remember_pos = 1;
    snprintf(s->start_dir, sizeof(s->start_dir), "%s", DEFAULT_START_DIR);
}

void fm_settings_load(const char *path, struct fm_settings *s) {
    fm_settings_default(s);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[600];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (!line[0] || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *k = line, *v = eq + 1;
        if (!strcmp(k, "SORT")) {
            if (!strcmp(v, "date_desc")) s->sort = SORT_DATE_DESC;
            else if (!strcmp(v, "date_asc")) s->sort = SORT_DATE_ASC;
            else if (!strcmp(v, "name_asc")) s->sort = SORT_NAME_ASC;
            else if (!strcmp(v, "size_desc")) s->sort = SORT_SIZE_DESC;
        } else if (!strcmp(k, "SHOW_HIDDEN")) {
            s->show_hidden = atoi(v) != 0;
        } else if (!strcmp(k, "REMEMBER_POS")) {
            s->remember_pos = atoi(v) != 0;
        } else if (!strcmp(k, "START_DIR") && v[0]) {
            snprintf(s->start_dir, sizeof(s->start_dir), "%s", v);
        }
    }
    fclose(f);
}

int fm_settings_save(const char *path, const struct fm_settings *s) {
    const char *sort_str = "date_desc";
    if (s->sort == SORT_DATE_ASC) sort_str = "date_asc";
    else if (s->sort == SORT_NAME_ASC) sort_str = "name_asc";
    else if (s->sort == SORT_SIZE_DESC) sort_str = "size_desc";

    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f, "# XREAL File Manager settings\n");
    fprintf(f, "SORT=%s\n", sort_str);
    fprintf(f, "SHOW_HIDDEN=%d\n", s->show_hidden ? 1 : 0);
    fprintf(f, "REMEMBER_POS=%d\n", s->remember_pos ? 1 : 0);
    fprintf(f, "START_DIR=%s\n", s->start_dir);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    return rename(tmp, path);
}

void fs_list_free(struct fs_list *list) {
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

static int list_push(struct fs_list *list, const struct fs_entry *e) {
    if (list->count >= list->cap) {
        int ncap = list->cap ? list->cap * 2 : 64;
        struct fs_entry *nitems = realloc(list->items, (size_t)ncap * sizeof(*nitems));
        if (!nitems) return -1;
        list->items = nitems;
        list->cap = ncap;
    }
    list->items[list->count++] = *e;
    return 0;
}

static enum sort_mode g_sort_mode = SORT_DATE_DESC;

static int cmp_entries(const void *pa, const void *pb) {
    const struct fs_entry *a = pa;
    const struct fs_entry *b = pb;
    if (a->is_parent != b->is_parent) return a->is_parent ? -1 : 1;

    int r = 0;
    switch (g_sort_mode) {
        case SORT_DATE_DESC:
            if (a->mtime != b->mtime) r = (b->mtime > a->mtime) ? 1 : -1;
            break;
        case SORT_DATE_ASC:
            if (a->mtime != b->mtime) r = (a->mtime > b->mtime) ? 1 : -1;
            break;
        case SORT_SIZE_DESC:
            if (a->size != b->size) r = (b->size > a->size) ? 1 : -1;
            break;
        case SORT_NAME_ASC:
        default:
            break;
    }
    if (r != 0) return r;
    return strcasecmp(a->name, b->name);
}

/* ------------------------------------------------------------------ RAM Dir Cache + Parallel lstat */

enum {
    DIR_CACHE_SLOTS = 6,
    DIR_CACHE_TTL_S = 60,
    STAT_THREADS    = 16,
};

struct dir_cache_slot {
    char dir[1024];
    enum sort_mode sort;
    int show_hidden;
    time_t saved_at;
    struct fs_entry *items;
    int count;
};

static struct dir_cache_slot g_dcache[DIR_CACHE_SLOTS];

void fs_cache_invalidate(const char *dir) {
    for (int i = 0; i < DIR_CACHE_SLOTS; i++) {
        if (!g_dcache[i].items) continue;
        if (!dir || strcmp(g_dcache[i].dir, dir) == 0) {
            free(g_dcache[i].items);
            memset(&g_dcache[i], 0, sizeof(g_dcache[i]));
        }
    }
}

static int cache_lookup(const char *dir, enum sort_mode sort, int show_hidden, struct fs_list *out) {
    time_t now = time(NULL);
    for (int i = 0; i < DIR_CACHE_SLOTS; i++) {
        struct dir_cache_slot *s = &g_dcache[i];
        if (!s->items) continue;
        if (now - s->saved_at > DIR_CACHE_TTL_S) {
            free(s->items);
            memset(s, 0, sizeof(*s));
            continue;
        }
        if (s->sort == sort && s->show_hidden == show_hidden && strcmp(s->dir, dir) == 0) {
            size_t bytes = (size_t)s->count * sizeof(struct fs_entry);
            out->items = bytes ? malloc(bytes) : NULL;
            if (bytes && !out->items) return 0;
            if (bytes) memcpy(out->items, s->items, bytes);
            out->count = s->count;
            out->cap = s->count;
            s->saved_at = now;
            return 1;
        }
    }
    return 0;
}

static void cache_store(const char *dir, enum sort_mode sort, int show_hidden, const struct fs_list *list) {
    if (list->count <= 0) return;
    int slot = -1;
    time_t oldest = 0;
    for (int i = 0; i < DIR_CACHE_SLOTS; i++) {
        if (!g_dcache[i].items || strcmp(g_dcache[i].dir, dir) == 0) { slot = i; break; }
        if (slot < 0 || g_dcache[i].saved_at < oldest) {
            slot = i;
            oldest = g_dcache[i].saved_at;
        }
    }
    if (slot < 0) slot = 0;
    free(g_dcache[slot].items);
    memset(&g_dcache[slot], 0, sizeof(g_dcache[slot]));

    size_t bytes = (size_t)list->count * sizeof(struct fs_entry);
    g_dcache[slot].items = malloc(bytes);
    if (!g_dcache[slot].items) return;
    memcpy(g_dcache[slot].items, list->items, bytes);
    snprintf(g_dcache[slot].dir, sizeof(g_dcache[slot].dir), "%s", dir);
    g_dcache[slot].sort = sort;
    g_dcache[slot].show_hidden = show_hidden;
    g_dcache[slot].saved_at = time(NULL);
    g_dcache[slot].count = list->count;
}

struct stat_job {
    struct fs_entry *items;
    int count;
    int next_idx;
    pthread_mutex_t mu;
};

static void *stat_worker(void *arg) {
    struct stat_job *job = arg;
    for (;;) {
        pthread_mutex_lock(&job->mu);
        int start = job->next_idx;
        int end = start + 16;
        if (end > job->count) end = job->count;
        job->next_idx = end;
        pthread_mutex_unlock(&job->mu);
        if (start >= end) break;

        for (int i = start; i < end; i++) {
            struct fs_entry *e = &job->items[i];
            if (e->is_parent) continue;
            struct stat st;
            if (lstat(e->path, &st) == 0) {
                e->is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
                e->size = (int64_t)st.st_size;
                e->mtime = st.st_mtime;
            }
        }
    }
    return NULL;
}

int fs_list_dir(const char *dir, enum sort_mode sort, int show_hidden, struct fs_list *out) {
    memset(out, 0, sizeof(*out));
    if (cache_lookup(dir, sort, show_hidden, out)) return 0;

    DIR *d = opendir(dir);
    if (!d) return -1;

    /* Add ".." when not at root */
    if (strcmp(dir, "/") != 0) {
        struct fs_entry parent;
        memset(&parent, 0, sizeof(parent));
        snprintf(parent.name, sizeof(parent.name), "..");
        snprintf(parent.path, sizeof(parent.path), "%s", dir);
        char *sl = strrchr(parent.path, '/');
        if (sl == parent.path) parent.path[1] = '\0';
        else if (sl) *sl = '\0';
        else snprintf(parent.path, sizeof(parent.path), "/");
        parent.is_dir = 1;
        parent.is_parent = 1;
        list_push(out, &parent);
    }

    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (!show_hidden && de->d_name[0] == '.') continue;

        struct fs_entry e;
        memset(&e, 0, sizeof(e));
        snprintf(e.name, sizeof(e.name), "%s", de->d_name);
        if (!strcmp(dir, "/")) snprintf(e.path, sizeof(e.path), "/%s", de->d_name);
        else snprintf(e.path, sizeof(e.path), "%s/%s", dir, de->d_name);
        if (de->d_type == DT_DIR) e.is_dir = 1;
        if (list_push(out, &e) != 0) break;
    }
    closedir(d);

    /* Fetch metadata: parallel 16-thread lstat for large directories (huge NFS speedup!) */
    if (out->count > 64) {
        struct stat_job job = {
            .items = out->items,
            .count = out->count,
            .next_idx = 0,
            .mu = PTHREAD_MUTEX_INITIALIZER,
        };
        pthread_t threads[STAT_THREADS];
        int spawned = 0;
        for (int t = 0; t < STAT_THREADS; t++) {
            if (pthread_create(&threads[t], NULL, stat_worker, &job) == 0) spawned++;
        }
        for (int t = 0; t < spawned; t++) pthread_join(threads[t], NULL);
        pthread_mutex_destroy(&job.mu);
    } else {
        for (int i = 0; i < out->count; i++) {
            if (out->items[i].is_parent) continue;
            struct stat st;
            if (lstat(out->items[i].path, &st) == 0) {
                out->items[i].is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
                out->items[i].size = (int64_t)st.st_size;
                out->items[i].mtime = st.st_mtime;
            }
        }
    }

    g_sort_mode = sort;
    if (out->count > 1) qsort(out->items, (size_t)out->count, sizeof(out->items[0]), cmp_entries);
    cache_store(dir, sort, show_hidden, out);
    return 0;
}

static const char *base_name(const char *path) {
    const char *sl = strrchr(path, '/');
    return sl ? sl + 1 : path;
}

static int copy_file_raw(const char *src, const char *dst, char *err, size_t err_cap) {
    struct stat st;
    if (stat(src, &st) != 0) {
        if (err && err_cap) snprintf(err, err_cap, "stat: %s", strerror(errno));
        return -1;
    }
    int in = open(src, O_RDONLY);
    if (in < 0) {
        if (err && err_cap) snprintf(err, err_cap, "open src: %s", strerror(errno));
        return -1;
    }
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 0777);
    if (out < 0) {
        close(in);
        if (err && err_cap) snprintf(err, err_cap, "open dst: %s", strerror(errno));
        return -1;
    }

    size_t bsz = 256 * 1024;
    char *buf = malloc(bsz);
    if (!buf) {
        close(in);
        close(out);
        if (err && err_cap) snprintf(err, err_cap, "Out of memory");
        return -1;
    }

    int rc = 0;
    for (;;) {
        ssize_t r = read(in, buf, bsz);
        if (r == 0) break;
        if (r < 0) {
            if (errno == EINTR) continue;
            if (err && err_cap) snprintf(err, err_cap, "read: %s", strerror(errno));
            rc = -1;
            break;
        }
        ssize_t off = 0;
        while (off < r) {
            ssize_t w = write(out, buf + off, (size_t)(r - off));
            if (w < 0) {
                if (errno == EINTR) continue;
                if (err && err_cap) snprintf(err, err_cap, "write: %s", strerror(errno));
                rc = -1;
                break;
            }
            off += w;
        }
        if (rc != 0) break;
    }
    free(buf);
    close(in);
    if (rc == 0) fsync(out);
    close(out);
    if (rc != 0) unlink(dst);
    return rc;
}

static int copy_recursive(const char *src, const char *dst, char *err, size_t err_cap) {
    struct stat st;
    if (lstat(src, &st) != 0) {
        if (err && err_cap) snprintf(err, err_cap, "stat: %s", strerror(errno));
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        return copy_file_raw(src, dst, err, err_cap);
    }
    if (mkdir(dst, st.st_mode & 0777) != 0 && errno != EEXIST) {
        if (err && err_cap) snprintf(err, err_cap, "mkdir: %s", strerror(errno));
        return -1;
    }
    DIR *d = opendir(src);
    if (!d) {
        if (err && err_cap) snprintf(err, err_cap, "opendir: %s", strerror(errno));
        return -1;
    }
    struct dirent *de;
    int rc = 0;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char ssub[1024], dsub[1024];
        snprintf(ssub, sizeof(ssub), "%s/%s", src, de->d_name);
        snprintf(dsub, sizeof(dsub), "%s/%s", dst, de->d_name);
        if (copy_recursive(ssub, dsub, err, err_cap) != 0) {
            rc = -1;
            break;
        }
    }
    closedir(d);
    return rc;
}

static int remove_recursive(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path);
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char sub[1024];
        snprintf(sub, sizeof(sub), "%s/%s", path, de->d_name);
        remove_recursive(sub);
    }
    closedir(d);
    return rmdir(path);
}

/* dst_dir/<name of src>; a name that is taken (the same folder too) becomes "stem (2).ext", "stem (3).ext", ...
 * so a paste never overwrites anything */
static int build_dst_path(const char *src, const char *dst_dir, char *dst, size_t dst_cap,
                          int allow_rename_on_same, char *err, size_t err_cap) {
    const char *name = base_name(src);
    const char *dir = strcmp(dst_dir, "/") ? dst_dir : "";
    snprintf(dst, dst_cap, "%s/%s", dir, name);

    /* Prevent copying/moving a directory into itself */
    size_t slen = strlen(src);
    if (strncmp(dst, src, slen) == 0 && (dst[slen] == '/' || dst[slen] == '\0')) {
        if (dst[slen] == '/') {
            if (err && err_cap) snprintf(err, err_cap, "Cannot paste folder into itself");
            return -1;
        }
        if (!allow_rename_on_same) {
            if (err && err_cap) snprintf(err, err_cap, "File is already in this folder");
            return -1;
        }
    }
    struct stat st;
    if (lstat(dst, &st) != 0) return 0;
    int is_dir = lstat(src, &st) == 0 && S_ISDIR(st.st_mode);
    const char *dot = is_dir ? NULL : strrchr(name, '.');
    if (dot == name) dot = NULL;                       /* ".hidden" has no extension */
    int stem = dot ? (int)(dot - name) : (int)strlen(name);
    for (int n = 2; n < 1000; n++) {
        snprintf(dst, dst_cap, "%s/%.*s (%d)%s", dir, stem, name, n, dot ? dot : "");
        if (lstat(dst, &st) != 0) return 0;
    }
    if (err && err_cap) snprintf(err, err_cap, "Too many copies of %s", name);
    return -1;
}

int fs_copy(const char *src, const char *dst_dir, char *err, size_t err_cap) {
    char dst[1024];
    if (build_dst_path(src, dst_dir, dst, sizeof(dst), 1, err, err_cap) != 0) return -1;
    return copy_recursive(src, dst, err, err_cap);
}

int fs_move(const char *src, const char *dst_dir, char *err, size_t err_cap) {
    char dst[1024];
    if (build_dst_path(src, dst_dir, dst, sizeof(dst), 0, err, err_cap) != 0) return -1;
    if (rename(src, dst) == 0) return 0;
    if (errno != EXDEV) {
        if (err && err_cap) snprintf(err, err_cap, "rename: %s", strerror(errno));
        return -1;
    }
    if (copy_recursive(src, dst, err, err_cap) != 0) return -1;
    if (remove_recursive(src) != 0) {
        if (err && err_cap) snprintf(err, err_cap, "Copied, but failed to remove source");
        return -1;
    }
    return 0;
}

int fs_delete(const char *path, char *err, size_t err_cap) {
    if (!path || !path[0] || strcmp(path, "/") == 0) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid path");
        return -1;
    }
    if (remove_recursive(path) != 0) {
        if (err && err_cap) snprintf(err, err_cap, "Delete failed: %s", strerror(errno));
        return -1;
    }
    return 0;
}

static int is_under_root(const char *path, const char *root, int strict_child) {
    if (!path || !path[0] || !root || !root[0]) return 0;
    /* Reject unresolved parent components even when realpath fails. */
    if (strstr(path, "/../") || (strlen(path) >= 3 && !strcmp(path + strlen(path) - 3, "/.."))) return 0;
    /* realpath() may write up to PATH_MAX bytes into its buffer */
    char rpath[PATH_MAX], rroot[PATH_MAX];
    const char *p = realpath(path, rpath) ? rpath : path;
    const char *r = realpath(root, rroot) ? rroot : root;
    size_t rlen = strlen(r);
    while (rlen > 1 && r[rlen - 1] == '/') rlen--;
    if (strncmp(p, r, rlen) != 0) return 0;
    if (p[rlen] == '\0') return strict_child ? 0 : 1;
    return p[rlen] == '/';
}

/* Without the media mount this directory lives on the small system partition. */
#ifdef FM_TEST
extern const char *fm_test_mounts;
#define FM_MOUNTS fm_test_mounts
#else
#define FM_MOUNTS "/proc/mounts"
#endif
static int media_mounted(void) {
    FILE *f = fopen(FM_MOUNTS, "r");
    if (!f) return 0;
    char *line = NULL;
    size_t cap = 0;
    int ok = 0;
    while (getline(&line, &cap, f) >= 0) {
        char *mount = strchr(line, ' ');
        if (mount && !strncmp(mount, " " DEFAULT_START_DIR " ", sizeof(" " DEFAULT_START_DIR " ") - 1)) {
            ok = 1;
            break;
        }
    }
    free(line);
    fclose(f);
    return ok;
}

int fs_is_writable_dir(const char *dir, const char *net_mp, int net_mounted) {
    if (is_under_root(dir, DEFAULT_START_DIR, 0)) return media_mounted();
    if (net_mounted && net_mp && net_mp[0] && is_under_root(dir, net_mp, 0)) return 1;
    return 0;
}

int fs_can_modify_item(const char *path, const char *net_mp, int net_mounted) {
    if (is_under_root(path, DEFAULT_START_DIR, 1)) return media_mounted();
    if (net_mounted && net_mp && net_mp[0] && is_under_root(path, net_mp, 1)) return 1;
    return 0;
}

void fs_format_size(int64_t bytes, char *buf, size_t cap) {
    if (bytes < 0) { snprintf(buf, cap, "-"); return; }
    if (bytes < 1024) snprintf(buf, cap, "%lld B", (long long)bytes);
    else if (bytes < 1024LL * 1024) snprintf(buf, cap, "%.1f KB", (double)bytes / 1024.0);
    else if (bytes < 1024LL * 1024 * 1024) snprintf(buf, cap, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    else snprintf(buf, cap, "%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
}

void fs_format_date(time_t t, char *buf, size_t cap) {
    struct tm tm;
    if (!localtime_r(&t, &tm)) {
        snprintf(buf, cap, "----.--.--");
        return;
    }
    snprintf(buf, cap, "%04d-%02d-%02d %02d:%02d",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
}
