#ifndef XREAL_FM_DISCOVER_H
#define XREAL_FM_DISCOVER_H

#include "nfs.h"
#include <stddef.h>

enum {
    MAX_DISCOVERED_SERVERS = 32,
    MAX_DISCOVERED_SHARES  = 48,
};

struct net_server {
    char ip[64];
    char name[128];
    int has_smb;
    int has_nfs;
};

struct smb_share_item {
    char name[128];
    char remark[128];
};

/* Broadcasts mDNS (_smb._tcp.local, _nfs._tcp.local) + NetBIOS (UDP 137) and
 * probes the local /24 subnet (plus extra_ip if set) for SMB (445) & NFS (2049).
 * Everything stays in RAM. Returns number of discovered servers. */
int discover_servers(const char *extra_ip, struct net_server *out, int max_out);

/* Connects to IPC$ on server_ip using libsmb2 and enumerates disk shares.
 * Returns number of shares (>= 0) or -1 on error. */
int discover_smb_shares(const struct nfs_config *cfg, const char *server_ip,
                        struct smb_share_item *out, int max_out,
                        char *err, size_t err_cap);

#endif
