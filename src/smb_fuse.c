#define _GNU_SOURCE
#include "smb_fuse.h"

#ifdef __linux__

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "smb2/smb2.h"
#include "smb2/libsmb2.h"
#include "smb2/libsmb2-raw.h"
#include "smb2/libsmb2-share-enum.h"

enum {
    SMB_INODE_MAX      = 4096,
    SMB_FH_MAX         = 64,
    SMB_DH_MAX         = 16,
    SMB_SHARE_MAX      = 48,
    SMB_ATTR_TTL_MS    = 10000,
    SMB_READAHEAD_SIZE = 1024 * 1024, /* 1 MB sequential read-ahead in RAM */
    SMB_MAX_WRITE      = 131072,
    SMB_FUSE_BUF_SIZE  = SMB_MAX_WRITE + 4096,
};

struct smb_share_conn {
    char name[128];
    struct smb2_context *smb2;
    uint32_t max_read;
};

struct smb_inode {
    uint64_t ino;
    int share_idx;     /* -1 = virtual server root listing all shares */
    char path[1024];   /* path relative to that share ("" = share root) */
    struct smb2_stat_64 st;
    int64_t cached_at;
    int valid;
};

struct smb_fh {
    int used;
    int share_idx;
    struct smb2fh *fh;
    uint64_t ino;
    uint8_t *ra_buf;
    uint64_t ra_off;
    size_t ra_len;
    size_t ra_cap;
};

struct smb_dirent_item {
    uint64_t ino;
    uint32_t type;
    char name[256];
};

struct smb_dh {
    int used;
    struct smb_dirent_item *entries;
    int count;
};

struct smb_daemon {
    struct nfs_config cfg;
    int root_mode; /* 1 = EXPORT=/ (virtual root listing all shares) */
    struct smb_share_conn shares[SMB_SHARE_MAX];
    int share_count;
    int fuse_fd;
    struct smb_inode *inodes;
    int inode_count;
    struct smb_fh fhs[SMB_FH_MAX];
    struct smb_dh dhs[SMB_DH_MAX];
};

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static struct smb2_context *connect_share_ctx(const struct nfs_config *cfg, const char *share,
                                              char *err, size_t err_cap) {
    struct smb2_context *smb2 = smb2_init_context();
    if (!smb2) {
        if (err && err_cap) snprintf(err, err_cap, "smb2_init_context failed");
        return NULL;
    }
    smb2_set_security_mode(smb2, SMB2_NEGOTIATE_SIGNING_ENABLED);
    if (cfg->domain[0]) smb2_set_domain(smb2, cfg->domain);
    if (cfg->user[0]) {
        smb2_set_user(smb2, cfg->user);
        smb2_set_password(smb2, cfg->password);
    } else {
        smb2_set_user(smb2, "Guest");
        smb2_set_password(smb2, "");
    }
    if (smb2_connect_share(smb2, cfg->server, share, NULL) < 0) {
        if (err && err_cap) snprintf(err, err_cap, "%s", smb2_get_error(smb2));
        smb2_destroy_context(smb2);
        return NULL;
    }
    return smb2;
}

static struct smb2_context *get_share_ctx(struct smb_daemon *d, int share_idx, uint32_t *max_read_out) {
    if (share_idx < 0 || share_idx >= d->share_count) return NULL;
    struct smb_share_conn *sc = &d->shares[share_idx];
    if (!sc->smb2) {
        sc->smb2 = connect_share_ctx(&d->cfg, sc->name, NULL, 0);
        if (!sc->smb2) return NULL;
        sc->max_read = smb2_get_max_read_size(sc->smb2);
        if (sc->max_read < 65536) sc->max_read = 65536;
    }
    if (max_read_out) *max_read_out = sc->max_read;
    return sc->smb2;
}

static struct smb_inode *inode_by_ino(struct smb_daemon *d, uint64_t ino) {
    if (ino == 0 || ino > (uint64_t)d->inode_count) return NULL;
    return &d->inodes[ino - 1];
}

static struct smb_inode *inode_get_or_add(struct smb_daemon *d, int share_idx, const char *path) {
    for (int i = 0; i < d->inode_count; i++) {
        if (d->inodes[i].share_idx == share_idx && strcmp(d->inodes[i].path, path) == 0) {
            return &d->inodes[i];
        }
    }
    int slot = d->inode_count;
    if (slot >= SMB_INODE_MAX) {
        /* Keep root and top-level share inodes pinned */
        int min_evict = 1 + (d->root_mode ? d->share_count : 0);
        if (min_evict >= SMB_INODE_MAX) min_evict = 1;
        slot = min_evict + (rand() % (SMB_INODE_MAX - min_evict));
    } else {
        d->inode_count++;
    }
    struct smb_inode *n = &d->inodes[slot];
    memset(n, 0, sizeof(*n));
    n->ino = (uint64_t)(slot + 1);
    n->share_idx = share_idx;
    snprintf(n->path, sizeof(n->path), "%s", path);
    return n;
}

static void inode_invalidate_path(struct smb_daemon *d, int share_idx, const char *path) {
    for (int i = 0; i < d->inode_count; i++) {
        if (d->inodes[i].share_idx == share_idx && strcmp(d->inodes[i].path, path) == 0) {
            d->inodes[i].valid = 0;
            return;
        }
    }
}

static void fill_fuse_attr(struct fuse_attr *a, uint64_t ino, const struct smb2_stat_64 *st) {
    memset(a, 0, sizeof(*a));
    a->ino = ino;
    a->size = st->smb2_size;
    a->blocks = (st->smb2_size + 511) / 512;
    a->atime = st->smb2_atime;
    a->mtime = st->smb2_mtime;
    a->ctime = st->smb2_ctime;
    a->atimensec = (uint32_t)st->smb2_atime_nsec;
    a->mtimensec = (uint32_t)st->smb2_mtime_nsec;
    a->ctimensec = (uint32_t)st->smb2_ctime_nsec;
    a->nlink = st->smb2_nlink ? st->smb2_nlink : 1;
    a->uid = 0;
    a->gid = 0;
    a->blksize = 65536;
    if (st->smb2_type == SMB2_TYPE_DIRECTORY) {
        a->mode = S_IFDIR | 0755;
        if (a->nlink < 2) a->nlink = 2;
    } else {
        a->mode = S_IFREG | 0644;
    }
}

static int refresh_inode_stat(struct smb_daemon *d, struct smb_inode *n) {
    int64_t now = mono_ms();
    if (n->valid && now - n->cached_at < SMB_ATTR_TTL_MS) return 0;

    struct smb2_stat_64 st;
    memset(&st, 0, sizeof(st));
    /* Virtual server root OR root of any share is always a directory */
    if (n->share_idx < 0 || n->path[0] == '\0') {
        st.smb2_type = SMB2_TYPE_DIRECTORY;
        st.smb2_nlink = 2;
        n->st = st;
        n->cached_at = now;
        n->valid = 1;
        return 0;
    }
    struct smb2_context *smb2 = get_share_ctx(d, n->share_idx, NULL);
    if (!smb2) return -EIO;
    int rc = smb2_stat(smb2, n->path, &st);
    if (rc < 0) return rc;
    n->st = st;
    n->cached_at = now;
    n->valid = 1;
    return 0;
}

static void join_path(const char *parent, const char *name, char *out, size_t cap) {
    if (!parent || !parent[0]) snprintf(out, cap, "%s", name);
    else snprintf(out, cap, "%s/%s", parent, name);
}

/* ------------------------------------------------------------------ FUSE reply helpers */

static void fuse_reply_err(int fd, uint64_t unique, int err) {
    struct fuse_out_header oh;
    oh.len = sizeof(oh);
    oh.error = err > 0 ? -err : err;
    oh.unique = unique;
    (void)!write(fd, &oh, sizeof(oh));
}

static void fuse_reply_buf(int fd, uint64_t unique, const void *buf, size_t len) {
    struct fuse_out_header oh;
    oh.len = (uint32_t)(sizeof(oh) + len);
    oh.error = 0;
    oh.unique = unique;
    struct iovec iov[2] = {
        { .iov_base = &oh, .iov_len = sizeof(oh) },
        { .iov_base = (void *)buf, .iov_len = len },
    };
    (void)!writev(fd, iov, len ? 2 : 1);
}

static int smb_err_to_errno(int rc) {
    if (rc >= 0) return 0;
    int e = -rc;
    if (e > 0 && e < 200) return e;
    return EIO;
}

/* ------------------------------------------------------------------ FUSE handlers */

static void handle_init(struct smb_daemon *d, const struct fuse_in_header *ih, const void *arg) {
    const struct fuse_init_in *in = arg;
    struct fuse_init_out out;
    memset(&out, 0, sizeof(out));
    out.major = FUSE_KERNEL_VERSION;
    out.minor = in->minor < 23 ? in->minor : 23;
    out.max_readahead = SMB_READAHEAD_SIZE;
    out.flags = in->flags & (FUSE_ASYNC_READ | FUSE_BIG_WRITES);
    out.max_write = SMB_MAX_WRITE;
    fuse_reply_buf(d->fuse_fd, ih->unique, &out, sizeof(out));
}

static void handle_getattr(struct smb_daemon *d, const struct fuse_in_header *ih) {
    struct smb_inode *n = inode_by_ino(d, ih->nodeid);
    if (!n) { fuse_reply_err(d->fuse_fd, ih->unique, ENOENT); return; }
    int rc = refresh_inode_stat(d, n);
    if (rc < 0) { fuse_reply_err(d->fuse_fd, ih->unique, smb_err_to_errno(rc)); return; }
    struct fuse_attr_out out;
    memset(&out, 0, sizeof(out));
    out.attr_valid = 5;
    fill_fuse_attr(&out.attr, n->ino, &n->st);
    fuse_reply_buf(d->fuse_fd, ih->unique, &out, sizeof(out));
}

static void handle_lookup(struct smb_daemon *d, const struct fuse_in_header *ih, const char *name) {
    struct smb_inode *parent = inode_by_ino(d, ih->nodeid);
    if (!parent) { fuse_reply_err(d->fuse_fd, ih->unique, ENOENT); return; }

    struct smb_inode *n = NULL;
    if (parent->share_idx < 0) {
        /* Virtual server root: lookup a share name */
        int found = -1;
        for (int i = 0; i < d->share_count; i++) {
            if (strcmp(d->shares[i].name, name) == 0) { found = i; break; }
        }
        if (found < 0) { fuse_reply_err(d->fuse_fd, ih->unique, ENOENT); return; }
        n = inode_get_or_add(d, found, "");
    } else {
        char full[1024];
        join_path(parent->path, name, full, sizeof(full));
        n = inode_get_or_add(d, parent->share_idx, full);
    }

    int rc = refresh_inode_stat(d, n);
    if (rc < 0) { fuse_reply_err(d->fuse_fd, ih->unique, smb_err_to_errno(rc)); return; }

    struct fuse_entry_out out;
    memset(&out, 0, sizeof(out));
    out.nodeid = n->ino;
    out.generation = 1;
    out.entry_valid = 5;
    out.attr_valid = 5;
    fill_fuse_attr(&out.attr, n->ino, &n->st);
    fuse_reply_buf(d->fuse_fd, ih->unique, &out, sizeof(out));
}

static void handle_opendir(struct smb_daemon *d, const struct fuse_in_header *ih) {
    struct smb_inode *dir_n = inode_by_ino(d, ih->nodeid);
    if (!dir_n) { fuse_reply_err(d->fuse_fd, ih->unique, ENOENT); return; }

    int slot = -1;
    for (int i = 0; i < SMB_DH_MAX; i++) {
        if (!d->dhs[i].used) { slot = i; break; }
    }
    if (slot < 0) { fuse_reply_err(d->fuse_fd, ih->unique, EMFILE); return; }

    struct smb_dh *dh = &d->dhs[slot];
    memset(dh, 0, sizeof(*dh));
    dh->used = 1;

    /* Virtual server root: return all discovered shares as directories */
    if (dir_n->share_idx < 0) {
        int cap = d->share_count + 2;
        dh->entries = malloc((size_t)cap * sizeof(*dh->entries));
        if (!dh->entries) {
            dh->used = 0;
            fuse_reply_err(d->fuse_fd, ih->unique, ENOMEM);
            return;
        }
        dh->entries[dh->count++] = (struct smb_dirent_item){ .ino = 1, .type = DT_DIR, .name = "." };
        dh->entries[dh->count++] = (struct smb_dirent_item){ .ino = 1, .type = DT_DIR, .name = ".." };
        for (int i = 0; i < d->share_count; i++) {
            struct smb_inode *sn = inode_get_or_add(d, i, "");
            refresh_inode_stat(d, sn);
            struct smb_dirent_item *it = &dh->entries[dh->count++];
            it->ino = sn->ino;
            it->type = DT_DIR;
            snprintf(it->name, sizeof(it->name), "%s", d->shares[i].name);
        }
        struct fuse_open_out out;
        memset(&out, 0, sizeof(out));
        out.fh = (uint64_t)(slot + 1);
        fuse_reply_buf(d->fuse_fd, ih->unique, &out, sizeof(out));
        return;
    }

    struct smb2_context *smb2 = get_share_ctx(d, dir_n->share_idx, NULL);
    if (!smb2) {
        dh->used = 0;
        fuse_reply_err(d->fuse_fd, ih->unique, EIO);
        return;
    }

    struct smb2dir *sdir = smb2_opendir(smb2, dir_n->path);
    if (!sdir) {
        dh->used = 0;
        fuse_reply_err(d->fuse_fd, ih->unique, EIO);
        return;
    }

    int cap = 64;
    dh->entries = malloc((size_t)cap * sizeof(*dh->entries));
    if (!dh->entries) {
        smb2_closedir(smb2, sdir);
        dh->used = 0;
        fuse_reply_err(d->fuse_fd, ih->unique, ENOMEM);
        return;
    }

    int64_t now = mono_ms();
    struct smb2dirent *ent;
    while ((ent = smb2_readdir(smb2, sdir)) != NULL) {
        if (dh->count >= cap) {
            cap *= 2;
            struct smb_dirent_item *ne = realloc(dh->entries, (size_t)cap * sizeof(*ne));
            if (!ne) break;
            dh->entries = ne;
        }
        struct smb_dirent_item *it = &dh->entries[dh->count++];
        snprintf(it->name, sizeof(it->name), "%s", ent->name);
        it->type = (ent->st.smb2_type == SMB2_TYPE_DIRECTORY) ? DT_DIR : DT_REG;

        if (!strcmp(ent->name, ".") || !strcmp(ent->name, "..")) {
            it->ino = dir_n->ino;
        } else {
            char cpath[1024];
            join_path(dir_n->path, ent->name, cpath, sizeof(cpath));
            struct smb_inode *cn = inode_get_or_add(d, dir_n->share_idx, cpath);
            cn->st = ent->st;
            cn->cached_at = now;
            cn->valid = 1;
            it->ino = cn->ino;
        }
    }
    smb2_closedir(smb2, sdir);

    struct fuse_open_out out;
    memset(&out, 0, sizeof(out));
    out.fh = (uint64_t)(slot + 1);
    fuse_reply_buf(d->fuse_fd, ih->unique, &out, sizeof(out));
}

static void handle_readdir(struct smb_daemon *d, const struct fuse_in_header *ih, const void *arg) {
    const struct fuse_read_in *in = arg;
    int slot = (int)in->fh - 1;
    if (slot < 0 || slot >= SMB_DH_MAX || !d->dhs[slot].used) {
        fuse_reply_err(d->fuse_fd, ih->unique, EBADF);
        return;
    }
    struct smb_dh *dh = &d->dhs[slot];
    size_t max_sz = in->size;
    if (max_sz > 65536) max_sz = 65536;
    uint8_t *buf = malloc(max_sz);
    if (!buf) { fuse_reply_err(d->fuse_fd, ih->unique, ENOMEM); return; }

    size_t pos = 0;
    for (int i = (int)in->offset; i < dh->count; i++) {
        const struct smb_dirent_item *it = &dh->entries[i];
        size_t nlen = strlen(it->name);
        size_t ent_sz = FUSE_DIRENT_ALIGN(FUSE_NAME_OFFSET + nlen);
        if (pos + ent_sz > max_sz) break;
        struct fuse_dirent *de = (struct fuse_dirent *)(buf + pos);
        memset(de, 0, ent_sz);
        de->ino = it->ino;
        de->off = (uint64_t)(i + 1);
        de->namelen = (uint32_t)nlen;
        de->type = it->type;
        memcpy(de->name, it->name, nlen);
        pos += ent_sz;
    }
    fuse_reply_buf(d->fuse_fd, ih->unique, buf, pos);
    free(buf);
}

static void handle_releasedir(struct smb_daemon *d, const struct fuse_in_header *ih, const void *arg) {
    const struct fuse_release_in *in = arg;
    int slot = (int)in->fh - 1;
    if (slot >= 0 && slot < SMB_DH_MAX && d->dhs[slot].used) {
        free(d->dhs[slot].entries);
        d->dhs[slot].entries = NULL;
        d->dhs[slot].count = 0;
        d->dhs[slot].used = 0;
    }
    fuse_reply_buf(d->fuse_fd, ih->unique, NULL, 0);
}

static int alloc_fh_slot(struct smb_daemon *d, int share_idx, struct smb2fh *sfh,
                         uint64_t ino, uint32_t max_read) {
    for (int i = 0; i < SMB_FH_MAX; i++) {
        if (!d->fhs[i].used) {
            memset(&d->fhs[i], 0, sizeof(d->fhs[i]));
            d->fhs[i].used = 1;
            d->fhs[i].share_idx = share_idx;
            d->fhs[i].fh = sfh;
            d->fhs[i].ino = ino;
            d->fhs[i].ra_cap = max_read < SMB_READAHEAD_SIZE ? max_read : SMB_READAHEAD_SIZE;
            if (d->fhs[i].ra_cap < 65536) d->fhs[i].ra_cap = 65536;
            d->fhs[i].ra_buf = malloc(d->fhs[i].ra_cap);
            return i;
        }
    }
    return -1;
}

static void handle_open(struct smb_daemon *d, const struct fuse_in_header *ih, const void *arg) {
    const struct fuse_open_in *in = arg;
    struct smb_inode *n = inode_by_ino(d, ih->nodeid);
    if (!n || n->share_idx < 0) { fuse_reply_err(d->fuse_fd, ih->unique, ENOENT); return; }

    uint32_t max_read = 65536;
    struct smb2_context *smb2 = get_share_ctx(d, n->share_idx, &max_read);
    if (!smb2) { fuse_reply_err(d->fuse_fd, ih->unique, EIO); return; }

    int acc = in->flags & O_ACCMODE;
    int flags = (acc == O_WRONLY) ? O_WRONLY : (acc == O_RDWR) ? O_RDWR : O_RDONLY;
    if (in->flags & O_TRUNC) flags |= O_TRUNC;

    struct smb2fh *sfh = smb2_open(smb2, n->path, flags);
    if (!sfh) { fuse_reply_err(d->fuse_fd, ih->unique, EACCES); return; }

    int slot = alloc_fh_slot(d, n->share_idx, sfh, n->ino, max_read);
    if (slot < 0) {
        smb2_close(smb2, sfh);
        fuse_reply_err(d->fuse_fd, ih->unique, EMFILE);
        return;
    }

    struct fuse_open_out out;
    memset(&out, 0, sizeof(out));
    out.fh = (uint64_t)(slot + 1);
    fuse_reply_buf(d->fuse_fd, ih->unique, &out, sizeof(out));
}

static void handle_create(struct smb_daemon *d, const struct fuse_in_header *ih, const void *arg) {
    const struct fuse_create_in *in = arg;
    const char *name = (const char *)(in + 1);
    struct smb_inode *parent = inode_by_ino(d, ih->nodeid);
    if (!parent || parent->share_idx < 0) { fuse_reply_err(d->fuse_fd, ih->unique, EROFS); return; }

    uint32_t max_read = 65536;
    struct smb2_context *smb2 = get_share_ctx(d, parent->share_idx, &max_read);
    if (!smb2) { fuse_reply_err(d->fuse_fd, ih->unique, EIO); return; }

    char full[1024];
    join_path(parent->path, name, full, sizeof(full));
    struct smb2fh *sfh = smb2_open(smb2, full, O_CREAT | O_RDWR | O_TRUNC);
    if (!sfh) { fuse_reply_err(d->fuse_fd, ih->unique, EACCES); return; }

    struct smb_inode *n = inode_get_or_add(d, parent->share_idx, full);
    n->valid = 0;
    refresh_inode_stat(d, n);

    int slot = alloc_fh_slot(d, parent->share_idx, sfh, n->ino, max_read);
    if (slot < 0) {
        smb2_close(smb2, sfh);
        fuse_reply_err(d->fuse_fd, ih->unique, EMFILE);
        return;
    }

    struct {
        struct fuse_entry_out entry;
        struct fuse_open_out open;
    } out;
    memset(&out, 0, sizeof(out));
    out.entry.nodeid = n->ino;
    out.entry.generation = 1;
    out.entry.entry_valid = 5;
    out.entry.attr_valid = 5;
    fill_fuse_attr(&out.entry.attr, n->ino, &n->st);
    out.open.fh = (uint64_t)(slot + 1);
    fuse_reply_buf(d->fuse_fd, ih->unique, &out, sizeof(out));
}

static void handle_read(struct smb_daemon *d, const struct fuse_in_header *ih, const void *arg) {
    const struct fuse_read_in *in = arg;
    int slot = (int)in->fh - 1;
    if (slot < 0 || slot >= SMB_FH_MAX || !d->fhs[slot].used) {
        fuse_reply_err(d->fuse_fd, ih->unique, EBADF);
        return;
    }
    struct smb_fh *f = &d->fhs[slot];
    struct smb2_context *smb2 = get_share_ctx(d, f->share_idx, NULL);
    if (!smb2) { fuse_reply_err(d->fuse_fd, ih->unique, EIO); return; }

    uint64_t off = in->offset;
    uint32_t req = in->size;

    /* Fast path: serve from 1 MB RAM read-ahead buffer */
    if (f->ra_buf && f->ra_len > 0 && off >= f->ra_off && off < f->ra_off + f->ra_len) {
        size_t delta = (size_t)(off - f->ra_off);
        size_t avail = f->ra_len - delta;
        if (avail >= req || f->ra_len < f->ra_cap) {
            size_t give = avail < req ? avail : req;
            fuse_reply_buf(d->fuse_fd, ih->unique, f->ra_buf + delta, give);
            return;
        }
    }

    if (f->ra_buf) {
        uint32_t fetch = (uint32_t)f->ra_cap;
        int n = smb2_pread(smb2, f->fh, f->ra_buf, fetch, off);
        if (n < 0) {
            fuse_reply_err(d->fuse_fd, ih->unique, smb_err_to_errno(n));
            return;
        }
        f->ra_off = off;
        f->ra_len = (size_t)n;
        size_t give = f->ra_len < req ? f->ra_len : req;
        fuse_reply_buf(d->fuse_fd, ih->unique, f->ra_buf, give);
        return;
    }

    uint8_t *tmp = malloc(req);
    if (!tmp) { fuse_reply_err(d->fuse_fd, ih->unique, ENOMEM); return; }
    int n = smb2_pread(smb2, f->fh, tmp, req, off);
    if (n < 0) fuse_reply_err(d->fuse_fd, ih->unique, smb_err_to_errno(n));
    else fuse_reply_buf(d->fuse_fd, ih->unique, tmp, (size_t)n);
    free(tmp);
}

static void handle_write(struct smb_daemon *d, const struct fuse_in_header *ih, const void *arg) {
    const struct fuse_write_in *in = arg;
    const uint8_t *data = (const uint8_t *)(in + 1);
    int slot = (int)in->fh - 1;
    if (slot < 0 || slot >= SMB_FH_MAX || !d->fhs[slot].used) {
        fuse_reply_err(d->fuse_fd, ih->unique, EBADF);
        return;
    }
    struct smb_fh *f = &d->fhs[slot];
    struct smb2_context *smb2 = get_share_ctx(d, f->share_idx, NULL);
    if (!smb2) { fuse_reply_err(d->fuse_fd, ih->unique, EIO); return; }

    f->ra_len = 0;
    int n = smb2_pwrite(smb2, f->fh, data, in->size, in->offset);
    if (n < 0) {
        fuse_reply_err(d->fuse_fd, ih->unique, smb_err_to_errno(n));
        return;
    }
    struct smb_inode *inode = inode_by_ino(d, f->ino);
    if (inode) inode->valid = 0;

    struct fuse_write_out out;
    memset(&out, 0, sizeof(out));
    out.size = (uint32_t)n;
    fuse_reply_buf(d->fuse_fd, ih->unique, &out, sizeof(out));
}

static void handle_release(struct smb_daemon *d, const struct fuse_in_header *ih, const void *arg) {
    const struct fuse_release_in *in = arg;
    int slot = (int)in->fh - 1;
    if (slot >= 0 && slot < SMB_FH_MAX && d->fhs[slot].used) {
        struct smb2_context *smb2 = get_share_ctx(d, d->fhs[slot].share_idx, NULL);
        if (smb2 && d->fhs[slot].fh) smb2_close(smb2, d->fhs[slot].fh);
        free(d->fhs[slot].ra_buf);
        memset(&d->fhs[slot], 0, sizeof(d->fhs[slot]));
    }
    fuse_reply_buf(d->fuse_fd, ih->unique, NULL, 0);
}

static void handle_setattr(struct smb_daemon *d, const struct fuse_in_header *ih, const void *arg) {
    const struct fuse_setattr_in *in = arg;
    struct smb_inode *n = inode_by_ino(d, ih->nodeid);
    if (!n) { fuse_reply_err(d->fuse_fd, ih->unique, ENOENT); return; }
    if ((in->valid & FATTR_SIZE) && n->share_idx >= 0) {
        struct smb2_context *smb2 = get_share_ctx(d, n->share_idx, NULL);
        if (!smb2) { fuse_reply_err(d->fuse_fd, ih->unique, EIO); return; }
        int rc = smb2_truncate(smb2, n->path, in->size);
        if (rc < 0) { fuse_reply_err(d->fuse_fd, ih->unique, smb_err_to_errno(rc)); return; }
        n->valid = 0;
    }
    int rc = refresh_inode_stat(d, n);
    if (rc < 0) { fuse_reply_err(d->fuse_fd, ih->unique, smb_err_to_errno(rc)); return; }
    struct fuse_attr_out out;
    memset(&out, 0, sizeof(out));
    out.attr_valid = 5;
    fill_fuse_attr(&out.attr, n->ino, &n->st);
    fuse_reply_buf(d->fuse_fd, ih->unique, &out, sizeof(out));
}

static void handle_mkdir(struct smb_daemon *d, const struct fuse_in_header *ih, const void *arg) {
    const struct fuse_mkdir_in *in = arg;
    const char *name = (const char *)(in + 1);
    struct smb_inode *parent = inode_by_ino(d, ih->nodeid);
    if (!parent || parent->share_idx < 0) { fuse_reply_err(d->fuse_fd, ih->unique, EROFS); return; }
    struct smb2_context *smb2 = get_share_ctx(d, parent->share_idx, NULL);
    if (!smb2) { fuse_reply_err(d->fuse_fd, ih->unique, EIO); return; }

    char full[1024];
    join_path(parent->path, name, full, sizeof(full));
    int rc = smb2_mkdir(smb2, full);
    if (rc < 0) { fuse_reply_err(d->fuse_fd, ih->unique, smb_err_to_errno(rc)); return; }
    struct smb_inode *n = inode_get_or_add(d, parent->share_idx, full);
    n->valid = 0;
    refresh_inode_stat(d, n);
    struct fuse_entry_out out;
    memset(&out, 0, sizeof(out));
    out.nodeid = n->ino;
    out.generation = 1;
    out.entry_valid = 5;
    out.attr_valid = 5;
    fill_fuse_attr(&out.attr, n->ino, &n->st);
    fuse_reply_buf(d->fuse_fd, ih->unique, &out, sizeof(out));
}

static void handle_unlink_or_rmdir(struct smb_daemon *d, const struct fuse_in_header *ih,
                                   const char *name, int is_dir) {
    struct smb_inode *parent = inode_by_ino(d, ih->nodeid);
    if (!parent || parent->share_idx < 0) { fuse_reply_err(d->fuse_fd, ih->unique, EROFS); return; }
    struct smb2_context *smb2 = get_share_ctx(d, parent->share_idx, NULL);
    if (!smb2) { fuse_reply_err(d->fuse_fd, ih->unique, EIO); return; }

    char full[1024];
    join_path(parent->path, name, full, sizeof(full));
    int rc = is_dir ? smb2_rmdir(smb2, full) : smb2_unlink(smb2, full);
    if (rc < 0) { fuse_reply_err(d->fuse_fd, ih->unique, smb_err_to_errno(rc)); return; }
    inode_invalidate_path(d, parent->share_idx, full);
    fuse_reply_buf(d->fuse_fd, ih->unique, NULL, 0);
}

static void handle_rename(struct smb_daemon *d, const struct fuse_in_header *ih, const void *arg) {
    const struct fuse_rename_in *in = arg;
    const char *oldname = (const char *)(in + 1);
    const char *newname = oldname + strlen(oldname) + 1;
    struct smb_inode *oldp = inode_by_ino(d, ih->nodeid);
    struct smb_inode *newp = inode_by_ino(d, in->newdir);
    if (!oldp || !newp || oldp->share_idx < 0 || newp->share_idx < 0) {
        fuse_reply_err(d->fuse_fd, ih->unique, EROFS);
        return;
    }
    if (oldp->share_idx != newp->share_idx) {
        /* Cross-share move: return EXDEV so fs_move falls back to copy+delete */
        fuse_reply_err(d->fuse_fd, ih->unique, EXDEV);
        return;
    }
    struct smb2_context *smb2 = get_share_ctx(d, oldp->share_idx, NULL);
    if (!smb2) { fuse_reply_err(d->fuse_fd, ih->unique, EIO); return; }

    char oldfull[1024], newfull[1024];
    join_path(oldp->path, oldname, oldfull, sizeof(oldfull));
    join_path(newp->path, newname, newfull, sizeof(newfull));
    int rc = smb2_rename(smb2, oldfull, newfull);
    if (rc < 0) { fuse_reply_err(d->fuse_fd, ih->unique, smb_err_to_errno(rc)); return; }
    inode_invalidate_path(d, oldp->share_idx, oldfull);
    inode_invalidate_path(d, newp->share_idx, newfull);
    fuse_reply_buf(d->fuse_fd, ih->unique, NULL, 0);
}

static void handle_statfs(struct smb_daemon *d, const struct fuse_in_header *ih) {
    struct fuse_statfs_out out;
    memset(&out, 0, sizeof(out));
    out.st.bsize = 65536;
    out.st.namelen = 255;
    out.st.frsize = 65536;
    if (!d->root_mode && d->share_count > 0 && d->shares[0].smb2) {
        struct smb2_statvfs vfs;
        if (smb2_statvfs(d->shares[0].smb2, "", &vfs) == 0) {
            out.st.blocks = vfs.f_blocks;
            out.st.bfree = vfs.f_bfree;
            out.st.bavail = vfs.f_bavail;
            if (vfs.f_bsize) out.st.bsize = vfs.f_bsize;
            if (vfs.f_frsize) out.st.frsize = vfs.f_frsize;
        }
    }
    fuse_reply_buf(d->fuse_fd, ih->unique, &out, sizeof(out));
}

static void run_fuse_loop(struct smb_daemon *d) {
    uint8_t *buf = malloc(SMB_FUSE_BUF_SIZE);
    if (!buf) return;

    for (;;) {
        ssize_t n = read(d->fuse_fd, buf, SMB_FUSE_BUF_SIZE);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            if (errno == ENODEV) break;
            break;
        }
        if (n < (ssize_t)sizeof(struct fuse_in_header)) continue;

        const struct fuse_in_header *ih = (const struct fuse_in_header *)buf;
        const void *arg = buf + sizeof(*ih);

        switch (ih->opcode) {
            case FUSE_INIT:       handle_init(d, ih, arg); break;
            case FUSE_LOOKUP:     handle_lookup(d, ih, (const char *)arg); break;
            case FUSE_GETATTR:    handle_getattr(d, ih); break;
            case FUSE_SETATTR:    handle_setattr(d, ih, arg); break;
            case FUSE_OPENDIR:    handle_opendir(d, ih); break;
            case FUSE_READDIR:    handle_readdir(d, ih, arg); break;
            case FUSE_RELEASEDIR: handle_releasedir(d, ih, arg); break;
            case FUSE_OPEN:       handle_open(d, ih, arg); break;
            case FUSE_CREATE:     handle_create(d, ih, arg); break;
            case FUSE_READ:       handle_read(d, ih, arg); break;
            case FUSE_WRITE:      handle_write(d, ih, arg); break;
            case FUSE_RELEASE:    handle_release(d, ih, arg); break;
            case FUSE_MKDIR:      handle_mkdir(d, ih, arg); break;
            case FUSE_UNLINK:     handle_unlink_or_rmdir(d, ih, (const char *)arg, 0); break;
            case FUSE_RMDIR:      handle_unlink_or_rmdir(d, ih, (const char *)arg, 1); break;
            case FUSE_RENAME:     handle_rename(d, ih, arg); break;
            case FUSE_STATFS:     handle_statfs(d, ih); break;
            case FUSE_FLUSH:
            case FUSE_FSYNC:
            case FUSE_FSYNCDIR:
            case FUSE_ACCESS:
                fuse_reply_buf(d->fuse_fd, ih->unique, NULL, 0);
                break;
            case FUSE_FORGET:
                break;
            case FUSE_DESTROY:
                fuse_reply_buf(d->fuse_fd, ih->unique, NULL, 0);
                free(buf);
                return;
            default:
                fuse_reply_err(d->fuse_fd, ih->unique, ENOSYS);
                break;
        }
    }
    free(buf);
}

static void report_and_exit(int pipe_fd, int ok, const char *msg) {
    char buf[256];
    snprintf(buf, sizeof(buf), "%c%s", ok ? '0' : '1', msg ? msg : "");
    (void)!write(pipe_fd, buf, strlen(buf));
    close(pipe_fd);
    if (!ok) _exit(1);
}

int smb_fuse_mount(const struct nfs_config *cfg, char *err, size_t err_cap) {
    int pfd[2];
    if (pipe(pfd) != 0) {
        if (err && err_cap) snprintf(err, err_cap, "pipe: %s", strerror(errno));
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        if (err && err_cap) snprintf(err, err_cap, "fork: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        setsid();
        pid_t grand = fork();
        if (grand < 0) report_and_exit(pfd[1], 0, "fork daemon failed");
        if (grand > 0) _exit(0);

        signal(SIGPIPE, SIG_IGN);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, 0);
            dup2(devnull, 1);
            dup2(devnull, 2);
            if (devnull > 2) close(devnull);
        }

        struct smb_daemon *d = calloc(1, sizeof(*d));
        d->cfg = *cfg;

        const char *share = cfg->export_path;
        while (*share == '/') share++;

        char msg[240] = "";
        if (!share[0]) {
            /* Root mode (EXPORT=/): enumerate all disk shares on the SMB server */
            d->root_mode = 1;
            struct smb2_context *ipc = connect_share_ctx(cfg, "IPC$", msg, sizeof(msg));
            if (!ipc) {
                free(d);
                report_and_exit(pfd[1], 0, msg);
            }
            struct smb2_share_enum_reply *rep = smb2_share_enum_sync(ipc, SMB2_SHARE_INFO_1);
            if (!rep) {
                snprintf(msg, sizeof(msg), "%s", smb2_get_error(ipc));
                smb2_disconnect_share(ipc);
                smb2_destroy_context(ipc);
                free(d);
                report_and_exit(pfd[1], 0, msg);
            }
            for (uint32_t i = 0; i < rep->entries_read && d->share_count < SMB_SHARE_MAX; i++) {
                const char *sn = rep->share_info.info_1[i].netname;
                uint32_t stype = rep->share_info.info_1[i].type;
                if (!sn || !sn[0]) continue;
                size_t slen = strlen(sn);
                if (sn[slen - 1] == '$') continue;
                if ((stype & 0x0fffffffu) != 0) continue; /* STYPE_DISKTREE */
                snprintf(d->shares[d->share_count++].name, sizeof(d->shares[0].name), "%s", sn);
            }
            smb2_free_data(ipc, rep);
            smb2_disconnect_share(ipc);
            smb2_destroy_context(ipc);
            if (d->share_count == 0) {
                free(d);
                report_and_exit(pfd[1], 0, "No visible SMB shares found on server");
            }
        } else {
            /* Single share mode */
            d->root_mode = 0;
            snprintf(d->shares[0].name, sizeof(d->shares[0].name), "%s", share);
            d->shares[0].smb2 = connect_share_ctx(cfg, share, msg, sizeof(msg));
            if (!d->shares[0].smb2) {
                free(d);
                report_and_exit(pfd[1], 0, msg);
            }
            d->shares[0].max_read = smb2_get_max_read_size(d->shares[0].smb2);
            if (d->shares[0].max_read < 65536) d->shares[0].max_read = 65536;
            d->share_count = 1;
        }

        int ffd = open("/dev/fuse", O_RDWR);
        if (ffd < 0) {
            snprintf(msg, sizeof(msg), "open /dev/fuse: %s", strerror(errno));
            for (int i = 0; i < d->share_count; i++) {
                if (d->shares[i].smb2) {
                    smb2_disconnect_share(d->shares[i].smb2);
                    smb2_destroy_context(d->shares[i].smb2);
                }
            }
            free(d);
            report_and_exit(pfd[1], 0, msg);
        }

        char mopts[160];
        snprintf(mopts, sizeof(mopts),
                 "fd=%d,rootmode=40000,user_id=0,group_id=0,max_read=131072", ffd);
        if (mount("smb2", cfg->mountpoint, "fuse.smb2", MS_NODEV | MS_NOSUID, mopts) != 0) {
            snprintf(msg, sizeof(msg), "mount fuse.smb2: %s", strerror(errno));
            close(ffd);
            for (int i = 0; i < d->share_count; i++) {
                if (d->shares[i].smb2) {
                    smb2_disconnect_share(d->shares[i].smb2);
                    smb2_destroy_context(d->shares[i].smb2);
                }
            }
            free(d);
            report_and_exit(pfd[1], 0, msg);
        }

        d->fuse_fd = ffd;
        d->inodes = calloc(SMB_INODE_MAX, sizeof(*d->inodes));
        /* Root inode = 1: virtual root (-1) in root_mode, or share 0 in single-share mode */
        inode_get_or_add(d, d->root_mode ? -1 : 0, "");
        if (d->root_mode) {
            for (int i = 0; i < d->share_count; i++) {
                inode_get_or_add(d, i, "");
            }
        }

        report_and_exit(pfd[1], 1, "OK");

        run_fuse_loop(d);

        for (int i = 0; i < SMB_FH_MAX; i++) {
            if (d->fhs[i].used) {
                struct smb2_context *s = (d->fhs[i].share_idx >= 0) ? d->shares[d->fhs[i].share_idx].smb2 : NULL;
                if (s && d->fhs[i].fh) smb2_close(s, d->fhs[i].fh);
                free(d->fhs[i].ra_buf);
            }
        }
        for (int i = 0; i < SMB_DH_MAX; i++) {
            if (d->dhs[i].used) free(d->dhs[i].entries);
        }
        for (int i = 0; i < d->share_count; i++) {
            if (d->shares[i].smb2) {
                smb2_disconnect_share(d->shares[i].smb2);
                smb2_destroy_context(d->shares[i].smb2);
            }
        }
        free(d->inodes);
        free(d);
        close(ffd);
        _exit(0);
    }

    close(pfd[1]);
    (void)waitpid(pid, NULL, 0);

    fcntl(pfd[0], F_SETFL, fcntl(pfd[0], F_GETFL, 0) | O_NONBLOCK);
    char resp[256] = "";
    size_t used = 0;
    int64_t deadline = mono_ms() + 12000;
    while (mono_ms() < deadline) {
        ssize_t n = read(pfd[0], resp + used, sizeof(resp) - 1 - used);
        if (n > 0) {
            used += (size_t)n;
            resp[used] = '\0';
        } else if (n == 0) {
            break;
        } else if (errno == EAGAIN || errno == EINTR) {
            usleep(50000);
        } else {
            break;
        }
    }
    close(pfd[0]);

    if (used > 0 && resp[0] == '0') return 0;
    if (err && err_cap) {
        if (used > 1) snprintf(err, err_cap, "%s", resp + 1);
        else snprintf(err, err_cap, "SMB connection timed out");
    }
    return -1;
}

#else
#include <stdio.h>
int smb_fuse_mount(const struct nfs_config *cfg, char *err, size_t err_cap) {
    (void)cfg;
    if (err && err_cap) snprintf(err, err_cap, "FUSE SMB is only available on Linux/glasses");
    return -1;
}
#endif
