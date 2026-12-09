#ifndef XREAL_FM_NFS_H
#define XREAL_FM_NFS_H

#include <stddef.h>

#define DEFAULT_NFS_CONF "/usrdata/opt/var/nfs.conf"
#define DEFAULT_NFS_MOUNTPOINT "/mnt/nfs"

struct nfs_config {
    char proto[16];       /* "nfs" (default) or "smb" / "cifs" */
    char server[256];     /* e.g. 192.168.0.205 */
    char export_path[512];/* e.g. /Multimedia */
    char mountpoint[512]; /* e.g. /mnt/nfs */
    char version[16];     /* e.g. 3 or 4 */
    char auth[32];        /* e.g. sys, krb5, krb5i, krb5p, none */
    char domain[128];     /* optional SMB domain / workgroup */
    char user[128];       /* optional username */
    char password[128];   /* optional password */
    char uid[32];         /* optional uid */
    char gid[32];         /* optional gid */
    char options[512];    /* extra mount -o options */
    int loaded;           /* 1 if file existed and had server + export */
};

int nfs_is_smb(const struct nfs_config *cfg);

/* Load / save network connection config (separate file, chmod 600). Returns 0 on success. */
int nfs_load_config(const char *conf_path, struct nfs_config *cfg, char *err, size_t err_cap);
int nfs_save_config(const char *conf_path, const struct nfs_config *cfg);

/* Returns 1 if mountpoint is currently mounted (from /proc/mounts), 0 otherwise. */
int nfs_is_mounted(const char *mountpoint);

/* File system type at mountpoint ("nfs4", "cifs", "fuse..."), "" if not mounted. */
const char *nfs_mount_type(const char *mountpoint);

/* Manually mount the configured NFS volume. Never called automatically.
 * Returns 0 on success, -1 on error (with human-readable reason in err). */
int nfs_mount(const struct nfs_config *cfg, char *err, size_t err_cap);

/* Unmount the NFS volume. Returns 0 on success, -1 on error. */
int nfs_umount(const char *mountpoint, char *err, size_t err_cap);

#endif
