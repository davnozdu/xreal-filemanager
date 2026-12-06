#ifndef XREAL_FM_SMB_FUSE_H
#define XREAL_FM_SMB_FUSE_H

#include "nfs.h"
#include <stddef.h>

/* Mount an SMB2/SMB3 share onto cfg->mountpoint via kernel /dev/fuse + libsmb2.
 * Spawns a detached background daemon that serves the mountpoint until umount.
 * Waits for connection + mount confirmation and returns 0 on success, -1 on error. */
int smb_fuse_mount(const struct nfs_config *cfg, char *err, size_t err_cap);

#endif
