#ifndef XREAL_FM_FS_H
#define XREAL_FM_FS_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define DEFAULT_FM_CONF "/usrdata/opt/var/filemanager.conf"
#define DEFAULT_START_DIR "/media_data"

enum sort_mode {
    SORT_DATE_DESC = 0, /* default: newest first */
    SORT_DATE_ASC  = 1,
    SORT_NAME_ASC  = 2,
    SORT_SIZE_DESC = 3,
    SORT_MODE_COUNT = 4
};

struct fm_settings {
    enum sort_mode sort;
    int show_hidden;
    int remember_pos;   /* 1 = remember last playback position (default: 1) */
    char start_dir[512];
};

struct fs_entry {
    char name[256];
    char path[1024];
    int is_dir;
    int is_parent;
    int64_t size;
    time_t mtime;
};

struct fs_list {
    struct fs_entry *items;
    int count;
    int cap;
};

const char *sort_mode_label(enum sort_mode m);

void fm_settings_default(struct fm_settings *s);
void fm_settings_load(const char *path, struct fm_settings *s);
int fm_settings_save(const char *path, const struct fm_settings *s);

void fs_list_free(struct fs_list *list);
int fs_list_dir(const char *dir, enum sort_mode sort, int show_hidden, struct fs_list *out);
void fs_cache_invalidate(const char *dir); /* NULL = clear all RAM dir cache */

/* Copy, move, or delete src (file or directory). Returns 0 on success. */
int fs_copy(const char *src, const char *dst_dir, char *err, size_t err_cap);
int fs_move(const char *src, const char *dst_dir, char *err, size_t err_cap);
int fs_delete(const char *path, char *err, size_t err_cap);

/* System partition protection: write/delete is ONLY allowed inside /media_data
 * (2 GB user storage) and the mounted network share. Everything else is RO. */
int fs_is_writable_dir(const char *dir, const char *net_mp, int net_mounted);
int fs_can_modify_item(const char *path, const char *net_mp, int net_mounted);

/* Format size/date helpers for UI */
void fs_format_size(int64_t bytes, char *buf, size_t cap);
void fs_format_date(time_t t, char *buf, size_t cap);

#endif
