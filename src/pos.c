#define _GNU_SOURCE
#include "pos.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void pos_load(const char *file, struct pos_store *store) {
    memset(store, 0, sizeof(*store));
    FILE *f = fopen(file, "r");
    if (!f) return;

    char line[1200];
    while (store->count < MAX_SAVED_POSITIONS && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (!line[0] || line[0] == '#') continue;

        char *t1 = strchr(line, '\t');
        if (!t1) continue;
        *t1 = '\0';
        char *t2 = strchr(t1 + 1, '\t');
        if (!t2) continue;
        *t2 = '\0';

        int64_t pms = strtoll(line, NULL, 10);
        int64_t dms = strtoll(t1 + 1, NULL, 10);
        const char *path = t2 + 1;
        if (!path[0] || pms <= 0) continue;

        struct pos_entry *e = &store->items[store->count++];
        e->pos_ms = pms;
        e->duration_ms = dms;
        snprintf(e->path, sizeof(e->path), "%s", path);
    }
    fclose(f);
}

int pos_save(const char *file, const struct pos_store *store) {
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s.tmp", file);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;

    int limit = store->count;
    if (limit > MAX_SAVED_POSITIONS) limit = MAX_SAVED_POSITIONS;
    for (int i = 0; i < limit; i++) {
        fprintf(f, "%lld\t%lld\t%s\n",
                (long long)store->items[i].pos_ms,
                (long long)store->items[i].duration_ms,
                store->items[i].path);
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    return rename(tmp, file);
}

int64_t pos_get(const struct pos_store *store, const char *path) {
    if (!store || !path || !path[0]) return 0;
    for (int i = 0; i < store->count; i++) {
        if (strcmp(store->items[i].path, path) == 0) {
            return store->items[i].pos_ms;
        }
    }
    return 0;
}

void pos_remove(struct pos_store *store, const char *path) {
    if (!store || !path || !path[0]) return;
    for (int i = 0; i < store->count; i++) {
        if (strcmp(store->items[i].path, path) == 0) {
            if (i + 1 < store->count) {
                memmove(&store->items[i], &store->items[i + 1],
                        (size_t)(store->count - i - 1) * sizeof(store->items[0]));
            }
            store->count--;
            return;
        }
    }
}

void pos_set(struct pos_store *store, const char *path, int64_t pos_ms, int64_t duration_ms) {
    if (!store || !path || !path[0]) return;
    if (pos_ms <= 0) {
        pos_remove(store, path);
        return;
    }

    /* Remove existing entry if present so it moves to the front (LRU) */
    pos_remove(store, path);

    int keep = store->count;
    if (keep >= MAX_SAVED_POSITIONS) keep = MAX_SAVED_POSITIONS - 1;
    if (keep > 0) {
        memmove(&store->items[1], &store->items[0],
                (size_t)keep * sizeof(store->items[0]));
    }
    store->items[0].pos_ms = pos_ms;
    store->items[0].duration_ms = duration_ms;
    snprintf(store->items[0].path, sizeof(store->items[0].path), "%s", path);
    store->count = keep + 1;
}
