#define _GNU_SOURCE
#include "fs.h"
#include "nfs.h"
#include "pos.h"
#include "probe.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

static void test_nfs_config(const char *tmp) {
    char path[512];
    snprintf(path, sizeof(path), "%s/nfs.conf", tmp);
    FILE *f = fopen(path, "w");
    assert(f);
    fprintf(f, "# comment\n");
    fprintf(f, "SERVER = 192.168.0.205\n");
    fprintf(f, "EXPORT = \"/Multimedia/Films\"\n");
    fprintf(f, "MOUNTPOINT = /mnt/nfs/\n");
    fprintf(f, "VERSION = 3\n");
    fprintf(f, "AUTH = krb5i\n");
    fprintf(f, "USER = davnozdu\n");
    fprintf(f, "PASSWORD = secret\n");
    fclose(f);

    struct nfs_config cfg;
    char err[128] = "";
    assert(nfs_load_config(path, &cfg, err, sizeof(err)) == 0);
    assert(cfg.loaded == 1);
    assert(strcmp(cfg.server, "192.168.0.205") == 0);
    assert(strcmp(cfg.export_path, "/Multimedia/Films") == 0);
    assert(strcmp(cfg.mountpoint, "/mnt/nfs") == 0);
    assert(strcmp(cfg.version, "3") == 0);
    assert(strcmp(cfg.auth, "krb5i") == 0);
    assert(strcmp(cfg.user, "davnozdu") == 0);
    assert(strcmp(cfg.password, "secret") == 0);
    printf("[PASS] test_nfs_config\n");
}

static void write_dummy(const char *path, const char *data, time_t mtime) {
    FILE *f = fopen(path, "wb");
    assert(f);
    fwrite(data, 1, strlen(data), f);
    fclose(f);
    struct utimbuf ut = {.actime = mtime, .modtime = mtime};
    utime(path, &ut);
}

static void test_fs_sort_and_copy_move(const char *tmp) {
    char dir[512], sub[512], f1[512], f2[512], f3[512];
    snprintf(dir, sizeof(dir), "%s/browse", tmp);
    snprintf(sub, sizeof(sub), "%s/subdir", dir);
    assert(mkdir(dir, 0755) == 0);
    assert(mkdir(sub, 0755) == 0);

    snprintf(f1, sizeof(f1), "%s/old.txt", dir);
    snprintf(f2, sizeof(f2), "%s/new.txt", dir);
    snprintf(f3, sizeof(f3), "%s/mid.txt", dir);
    write_dummy(f1, "a", 1000000);
    write_dummy(f2, "bbbbbb", 3000000);
    write_dummy(f3, "ccc", 2000000);
    struct utimbuf ut_sub = {.actime = 2500000, .modtime = 2500000};
    utime(sub, &ut_sub);

    /* Default sort: newest first, mixed folders and files (".." stays at top) */
    struct fm_settings s;
    fm_settings_default(&s);
    assert(s.sort == SORT_DATE_DESC);

    struct fs_list list;
    assert(fs_list_dir(dir, s.sort, 0, &list) == 0);
    /* Expect: "..", "new.txt" (3M), "subdir" (2.5M), "mid.txt" (2M), "old.txt" (1M) */
    assert(list.count == 5);
    assert(strcmp(list.items[0].name, "..") == 0);
    assert(strcmp(list.items[1].name, "new.txt") == 0);
    assert(strcmp(list.items[2].name, "subdir") == 0);
    assert(strcmp(list.items[3].name, "mid.txt") == 0);
    assert(strcmp(list.items[4].name, "old.txt") == 0);
    fs_list_free(&list);

    /* Copy new.txt into subdir */
    char err[128] = "";
    assert(fs_copy(f2, sub, err, sizeof(err)) == 0);
    char copied[512];
    snprintf(copied, sizeof(copied), "%s/new.txt", sub);
    struct stat st;
    assert(stat(copied, &st) == 0 && st.st_size == 6);

    /* Move old.txt into subdir */
    assert(fs_move(f1, sub, err, sizeof(err)) == 0);
    char moved[512];
    snprintf(moved, sizeof(moved), "%s/old.txt", sub);
    assert(stat(moved, &st) == 0 && st.st_size == 1);
    assert(stat(f1, &st) != 0);

    /* Delete moved file */
    assert(fs_delete(moved, err, sizeof(err)) == 0);
    assert(stat(moved, &st) != 0);

    /* A taken name is never overwritten: "stem (2).ext", the extension kept (also for a copy in place) */
    char p2[512], p3[512];
    assert(fs_copy(f2, sub, err, sizeof(err)) == 0);            /* subdir/new.txt exists */
    snprintf(p2, sizeof(p2), "%s/new (2).txt", sub);
    assert(stat(p2, &st) == 0 && st.st_size == 6);
    assert(stat(copied, &st) == 0 && st.st_size == 6);
    assert(fs_copy(f2, dir, err, sizeof(err)) == 0);            /* the same folder */
    snprintf(p3, sizeof(p3), "%s/new (2).txt", dir);
    assert(stat(p3, &st) == 0 && st.st_size == 6);
    write_dummy(f1, "zz", 1000000);                              /* a new old.txt, then a move onto */
    assert(fs_copy(f3, sub, err, sizeof(err)) == 0);            /* subdir/mid.txt */
    assert(fs_move(f3, sub, err, sizeof(err)) == 0);            /* -> subdir/mid (2).txt, not over it */
    snprintf(p3, sizeof(p3), "%s/mid (2).txt", sub);
    assert(stat(p3, &st) == 0 && st.st_size == 3);
    snprintf(p3, sizeof(p3), "%s/mid.txt", sub);
    assert(stat(p3, &st) == 0 && st.st_size == 3);

    printf("[PASS] test_fs_sort_and_copy_move\n");
}

static void test_probe_rejects_text(const char *tmp) {
    char txt[512];
    snprintf(txt, sizeof(txt), "%s/not_a_video.txt", tmp);
    write_dummy(txt, "hello world this is plain text, not a video stream\n", 2000000);

    struct probe_result pr;
    int ok = probe_video_file(txt, &pr);
    assert(ok == 0);
    assert(pr.playable == 0);
    assert(pr.reason[0] != '\0');
    printf("[PASS] test_probe_rejects_text (reason: %s)\n", pr.reason);
}

static void test_pos_store_80_lru(const char *tmp) {
    char pfile[512];
    snprintf(pfile, sizeof(pfile), "%s/positions.tsv", tmp);

    struct fm_settings s;
    fm_settings_default(&s);
    assert(s.remember_pos == 1); /* enabled by default */

    struct pos_store store;
    pos_load(pfile, &store);
    assert(store.count == 0);

    /* Insert 95 files -> must keep only the 80 most recent */
    for (int i = 1; i <= 95; i++) {
        char fpath[128];
        snprintf(fpath, sizeof(fpath), "/mnt/nfs/video_%03d.mkv", i);
        pos_set(&store, fpath, (int64_t)i * 10000, 3600000);
    }
    assert(store.count == MAX_SAVED_POSITIONS);
    assert(pos_get(&store, "/mnt/nfs/video_001.mkv") == 0);   /* evicted */
    assert(pos_get(&store, "/mnt/nfs/video_015.mkv") == 0);   /* evicted */
    assert(pos_get(&store, "/mnt/nfs/video_016.mkv") == 160000);
    assert(pos_get(&store, "/mnt/nfs/video_095.mkv") == 950000);

    /* Persist & reload */
    assert(pos_save(pfile, &store) == 0);
    struct pos_store loaded;
    pos_load(pfile, &loaded);
    assert(loaded.count == MAX_SAVED_POSITIONS);
    assert(pos_get(&loaded, "/mnt/nfs/video_095.mkv") == 950000);

    /* Remove on finish */
    pos_remove(&loaded, "/mnt/nfs/video_095.mkv");
    assert(pos_get(&loaded, "/mnt/nfs/video_095.mkv") == 0);
    assert(loaded.count == MAX_SAVED_POSITIONS - 1);

    printf("[PASS] test_pos_store_80_lru\n");
}

const char *fm_test_mounts;
static void test_system_protection(const char *tmp) {
    char mounts[1024];
    snprintf(mounts, sizeof mounts, "%s/mounts", tmp);
    fm_test_mounts = mounts;
    assert(!fs_is_writable_dir("/media_data", NULL, 0));
    FILE *f = fopen(mounts, "w");
    assert(f);
    fputs("/dev/root / ext4 rw 0 0\n/dev/test /media_data_old ext4 rw 0 0\n", f);
    fflush(f);
    assert(!fs_can_modify_item("/media_data/a.mp4", NULL, 0));
    fputs("/dev/test /media_data ext4 rw 0 0\n", f);
    fclose(f);
    assert(!fs_is_writable_dir("/media_data/../etc", NULL, 0));
    assert(fs_is_writable_dir("/", "/mnt/nfs", 1) == 0);
    assert(fs_is_writable_dir("/etc", "/mnt/nfs", 1) == 0);
    assert(fs_is_writable_dir("/usrdata/opt", "/mnt/nfs", 1) == 0);
    assert(fs_is_writable_dir("/media_data", "/mnt/nfs", 0) == 1);
    assert(fs_is_writable_dir("/media_data/movies", "/mnt/nfs", 0) == 1);
    assert(fs_is_writable_dir("/mnt/nfs", "/mnt/nfs", 0) == 0);
    assert(fs_is_writable_dir("/mnt/nfs", "/mnt/nfs", 1) == 1);
    assert(fs_is_writable_dir("/mnt/nfs/Films", "/mnt/nfs", 1) == 1);

    assert(fs_can_modify_item("/media_data", "/mnt/nfs", 1) == 0);
    assert(fs_can_modify_item("/media_data/a.mp4", "/mnt/nfs", 1) == 1);
    assert(fs_can_modify_item("/etc/passwd", "/mnt/nfs", 1) == 0);
    assert(fs_can_modify_item("/mnt/nfs", "/mnt/nfs", 1) == 0);
    assert(fs_can_modify_item("/mnt/nfs/Films/a.mkv", "/mnt/nfs", 1) == 1);
    printf("[PASS] test_system_protection\n");
}

int main(void) {
    char tmpl[] = "/tmp/xreal_fm_test_XXXXXX";
    char *tmp = mkdtemp(tmpl);
    assert(tmp != NULL);

    test_nfs_config(tmp);
    test_fs_sort_and_copy_move(tmp);
    test_probe_rejects_text(tmp);
    test_pos_store_80_lru(tmp);
    test_system_protection(tmp);

    printf("ALL TESTS PASSED\n");
    return 0;
}
