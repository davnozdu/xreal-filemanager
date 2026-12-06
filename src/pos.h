#ifndef XREAL_FM_POS_H
#define XREAL_FM_POS_H

#include <stdint.h>

#define DEFAULT_POS_FILE "/usrdata/opt/var/filemanager_positions.tsv"
#define MAX_SAVED_POSITIONS 80

struct pos_entry {
    int64_t pos_ms;
    int64_t duration_ms;
    char path[1024];
};

struct pos_store {
    struct pos_entry items[MAX_SAVED_POSITIONS];
    int count;
};

/* Load saved playback positions (most recent first, at most 80). */
void pos_load(const char *file, struct pos_store *store);

/* Save playback positions atomically (tmp + fsync + rename). */
int pos_save(const char *file, const struct pos_store *store);

/* Return saved position in ms for path, or 0 if not found. */
int64_t pos_get(const struct pos_store *store, const char *path);

/* Insert or move path to top (most recent), trimming list to 80 entries. */
void pos_set(struct pos_store *store, const char *path, int64_t pos_ms, int64_t duration_ms);

/* Remove saved position for path (e.g. when finished watching). */
void pos_remove(struct pos_store *store, const char *path);

#endif
