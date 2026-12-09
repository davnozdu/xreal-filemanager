#define _GNU_SOURCE
#include "discover.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include "smb2/smb2.h"
#include "smb2/libsmb2.h"
#include "smb2/libsmb2-raw.h"
#include "smb2/libsmb2-share-enum.h"
#endif

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int find_or_add_server(struct net_server *list, int *count, int max_out, const char *ip) {
    for (int i = 0; i < *count; i++) {
        if (strcmp(list[i].ip, ip) == 0) return i;
    }
    if (*count >= max_out) return -1;
    int idx = (*count)++;
    memset(&list[idx], 0, sizeof(list[idx]));
    snprintf(list[idx].ip, sizeof(list[idx].ip), "%s", ip);
    return idx;
}

/* Send mDNS PTR query for a service like "_smb._tcp.local" to 224.0.0.251:5353 */
static void send_mdns_query(int sock, const char *service) {
    uint8_t pkt[128];
    memset(pkt, 0, sizeof(pkt));
    pkt[5] = 1; /* QDCOUNT = 1 */
    size_t pos = 12;

    const char *p = service;
    while (*p && pos + 2 < sizeof(pkt) - 6) {
        const char *dot = strchr(p, '.');
        size_t len = dot ? (size_t)(dot - p) : strlen(p);
        if (len == 0 || len > 63) break;
        pkt[pos++] = (uint8_t)len;
        memcpy(pkt + pos, p, len);
        pos += len;
        if (!dot) break;
        p = dot + 1;
    }
    pkt[pos++] = 0;    /* root label */
    pkt[pos++] = 0x00; pkt[pos++] = 0x0c; /* QTYPE = PTR */
    pkt[pos++] = 0x00; pkt[pos++] = 0x01; /* QCLASS = IN */

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(5353);
    inet_pton(AF_INET, "224.0.0.251", &dst.sin_addr);
    (void)sendto(sock, pkt, pos, 0, (struct sockaddr *)&dst, sizeof(dst));
}

/* Send NetBIOS Node Status wildcard broadcast to 255.255.255.255:137 */
static void send_nbns_broadcast(int sock, uint32_t bcast_addr) {
    static const uint8_t pkt[50] = {
        0x13, 0x37, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x20, /* encoded "*" (CKAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA) */
        0x43, 0x4b, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
        0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
        0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41,
        0x00, 0x00, 0x21, 0x00, 0x01 /* NBSTAT IN */
    };
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(137);
    dst.sin_addr.s_addr = bcast_addr;
    (void)sendto(sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&dst, sizeof(dst));
}

static void collect_broadcast_candidates(char ips[][64], int *ip_count, int max_ips) {
    int msock = socket(AF_INET, SOCK_DGRAM, 0);
    int nsock = socket(AF_INET, SOCK_DGRAM, 0);
    if (msock >= 0) {
        int one = 1;
        setsockopt(msock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        fcntl(msock, F_SETFL, O_NONBLOCK);
        send_mdns_query(msock, "_smb._tcp.local");
        send_mdns_query(msock, "_nfs._tcp.local");
    }
    if (nsock >= 0) {
        int one = 1;
        setsockopt(nsock, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
        fcntl(nsock, F_SETFL, O_NONBLOCK);
        send_nbns_broadcast(nsock, htonl(INADDR_BROADCAST));
    }

    int64_t end = mono_ms() + 350;
    while (mono_ms() < end) {
        struct pollfd pfds[2];
        int nfds = 0;
        if (msock >= 0) { pfds[nfds].fd = msock; pfds[nfds].events = POLLIN; nfds++; }
        if (nsock >= 0) { pfds[nfds].fd = nsock; pfds[nfds].events = POLLIN; nfds++; }
        if (nfds == 0) break;
        int wait = (int)(end - mono_ms());
        if (wait <= 0) break;
        if (poll(pfds, (nfds_t)nfds, wait) <= 0) continue;

        for (int i = 0; i < nfds; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;
            uint8_t buf[512];
            struct sockaddr_in from;
            socklen_t flen = sizeof(from);
            while (recvfrom(pfds[i].fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &flen) > 0) {
                char ip[64];
                if (inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip))) {
                    int exists = 0;
                    for (int k = 0; k < *ip_count; k++) {
                        if (strcmp(ips[k], ip) == 0) { exists = 1; break; }
                    }
                    if (!exists && *ip_count < max_ips) {
                        snprintf(ips[(*ip_count)++], 64, "%s", ip);
                    }
                }
                flen = sizeof(from);
            }
        }
    }
    if (msock >= 0) close(msock);
    if (nsock >= 0) close(nsock);
}

static void add_subnet_candidates(char ips[][64], int *ip_count, int max_ips, const char *extra_ip) {
    /* Always include extra_ip (e.g. saved server IP) first */
    if (extra_ip && extra_ip[0] && *ip_count < max_ips) {
        int exists = 0;
        for (int k = 0; k < *ip_count; k++) {
            if (strcmp(ips[k], extra_ip) == 0) { exists = 1; break; }
        }
        if (!exists) snprintf(ips[(*ip_count)++], 64, "%s", extra_ip);
    }

    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa) != 0) return;

    uint32_t chosen_prefix = 0;
    uint32_t self_ip = 0;
    for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
        if (!(p->ifa_flags & IFF_UP) || (p->ifa_flags & IFF_LOOPBACK)) continue;
        uint32_t addr = ntohl(((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr);
        /* Skip 169.254.x.x USB link-local and the USB tunnel's xtun0 (198.18.0.0/15) */
        if ((addr >> 16) == 0xa9fe || (addr >> 17) == (0xc612u >> 1)) continue;
        chosen_prefix = addr & 0xffffff00u;
        self_ip = addr;
        break;
    }
    freeifaddrs(ifa);

    /* If only USB link-local exists, scan the /24 of extra_ip (e.g. 192.168.0.x) */
    if (!chosen_prefix && extra_ip && extra_ip[0]) {
        struct in_addr ia;
        if (inet_pton(AF_INET, extra_ip, &ia) == 1) {
            chosen_prefix = ntohl(ia.s_addr) & 0xffffff00u;
        }
    }
    /* USB tunnel: the phone tells its own network (/tmp/xbulk.lan "192.168.0.143/24") */
    uint32_t phone_prefix = 0;
    FILE *lf = fopen("/tmp/xbulk.lan", "r");
    if (lf) {
        char line[64] = "";
        if (fgets(line, sizeof(line), lf)) {
            char *slash = strchr(line, '/');
            if (slash) *slash = '\0';
            struct in_addr ia;
            if (inet_pton(AF_INET, line, &ia) == 1) phone_prefix = ntohl(ia.s_addr) & 0xffffff00u;
        }
        fclose(lf);
    }
    if (!chosen_prefix) chosen_prefix = phone_prefix;
    if (!chosen_prefix) return;
    if (phone_prefix == chosen_prefix) phone_prefix = 0;

    for (uint32_t host = 1; host <= 254 && *ip_count < max_ips; host++) {
        uint32_t ipn = chosen_prefix | host;
        if (ipn == self_ip) continue;
        struct in_addr ia = {.s_addr = htonl(ipn)};
        char ip[64];
        if (!inet_ntop(AF_INET, &ia, ip, sizeof(ip))) continue;
        int exists = 0;
        for (int k = 0; k < *ip_count; k++) {
            if (strcmp(ips[k], ip) == 0) { exists = 1; break; }
        }
        if (!exists) snprintf(ips[(*ip_count)++], 64, "%s", ip);
        /* a second network (the phone's), interleaved */
        if (phone_prefix && *ip_count < max_ips) {
            ia.s_addr = htonl(phone_prefix | host);
            if (inet_ntop(AF_INET, &ia, ip, sizeof(ip))) snprintf(ips[(*ip_count)++], 64, "%s", ip);
        }
    }
}

static void probe_port_batch(char ips[][64], int start, int end, uint16_t port,
                             struct net_server *out, int *out_count, int max_out) {
    int n = end - start;
    if (n <= 0) return;
    struct pollfd pfds[64];
    int idx_map[64];
    int nfds = 0;

    for (int i = start; i < end && nfds < 64; i++) {
        int s = socket(AF_INET, SOCK_STREAM, 0);
        if (s < 0) continue;
        fcntl(s, F_SETFL, O_NONBLOCK);
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(port);
        if (inet_pton(AF_INET, ips[i], &sa.sin_addr) != 1) {
            close(s);
            continue;
        }
        int rc = connect(s, (struct sockaddr *)&sa, sizeof(sa));
        if (rc == 0) {
            int slot = find_or_add_server(out, out_count, max_out, ips[i]);
            if (slot >= 0) {
                if (port == 445) out[slot].has_smb = 1;
                if (port == 2049) out[slot].has_nfs = 1;
            }
            close(s);
        } else if (errno == EINPROGRESS) {
            pfds[nfds].fd = s;
            pfds[nfds].events = POLLOUT;
            pfds[nfds].revents = 0;
            idx_map[nfds] = i;
            nfds++;
        } else {
            close(s);
        }
    }

    int64_t deadline = mono_ms() + 300;
    int remaining = nfds;
    while (remaining > 0) {
        int wait = (int)(deadline - mono_ms());
        if (wait <= 0) break;
        int ready = poll(pfds, (nfds_t)nfds, wait);
        if (ready <= 0) break;
        for (int i = 0; i < nfds; i++) {
            if (pfds[i].fd < 0 || !pfds[i].revents) continue;
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (getsockopt(pfds[i].fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                int slot = find_or_add_server(out, out_count, max_out, ips[idx_map[i]]);
                if (slot >= 0) {
                    if (port == 445) out[slot].has_smb = 1;
                    if (port == 2049) out[slot].has_nfs = 1;
                }
            }
            close(pfds[i].fd);
            pfds[i].fd = -1;
            remaining--;
        }
    }
    for (int i = 0; i < nfds; i++) {
        if (pfds[i].fd >= 0) close(pfds[i].fd);
    }
}

/* Over the USB tunnel a non-blocking connect is "connected" at once (the phone answers
 * later), so a scan needs the real result: a blocking connect with a 2 s timeout per
 * address, 64 at a time. */
struct probe_job { const char *ip; uint16_t port; int ok; };

static void *probe_one(void *arg) {
    struct probe_job *j = arg;
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return NULL;
    struct timeval tv = {2, 0};
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons(j->port)};
    if (inet_pton(AF_INET, j->ip, &sa.sin_addr) == 1 && connect(s, (struct sockaddr *)&sa, sizeof(sa)) == 0)
        j->ok = 1;
    close(s);
    return NULL;
}

static void probe_blocking_batch(char ips[][64], int start, int end,
                                 struct net_server *out, int *out_count, int max_out) {
    struct probe_job jobs[128];
    pthread_t th[128];
    int started[128] = {0};
    int n = 0;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64 * 1024);
    for (int i = start; i < end && n < 128; i++) {
        for (int p = 0; p < 2; p++, n++) {
            jobs[n] = (struct probe_job){.ip = ips[i], .port = p ? 2049 : 445};
            started[n] = pthread_create(&th[n], &at, probe_one, &jobs[n]) == 0;
        }
    }
    pthread_attr_destroy(&at);
    for (int k = 0; k < n; k++) {
        if (!started[k]) continue;
        pthread_join(th[k], NULL);
        if (!jobs[k].ok) continue;
        int slot = find_or_add_server(out, out_count, max_out, jobs[k].ip);
        if (slot >= 0) {
            if (jobs[k].port == 445) out[slot].has_smb = 1;
            if (jobs[k].port == 2049) out[slot].has_nfs = 1;
        }
    }
}

int discover_servers(const char *extra_ip, struct net_server *out, int max_out) {
    char (*ips)[64] = calloc(520, 64);
    if (!ips) return 0;
    int ip_count = 0;

    /* 1. mDNS + NetBIOS UDP broadcast discovery */
    collect_broadcast_candidates(ips, &ip_count, 520);

    /* 2. Add local /24 subnet + configured server IP */
    add_subnet_candidates(ips, &ip_count, 520, extra_ip);

    /* 3. Fast parallel TCP probe on port 445 (SMB) and 2049 (NFS) */
    int out_count = 0;
    int tunnel = access("/tmp/xbulk.app", F_OK) == 0;
    for (int i = 0; i < ip_count; i += 64) {
        int end = i + 64 < ip_count ? i + 64 : ip_count;
        if (tunnel) {
            probe_blocking_batch(ips, i, end, out, &out_count, max_out);
        } else {
            probe_port_batch(ips, i, end, 445, out, &out_count, max_out);
            probe_port_batch(ips, i, end, 2049, out, &out_count, max_out);
        }
    }

    free(ips);
    return out_count;
}

#ifdef __linux__
int discover_smb_shares(const struct nfs_config *cfg, const char *server_ip,
                        struct smb_share_item *out, int max_out,
                        char *err, size_t err_cap) {
    struct smb2_context *smb2 = smb2_init_context();
    if (!smb2) {
        if (err && err_cap) snprintf(err, err_cap, "smb2_init failed");
        return -1;
    }
    smb2_set_security_mode(smb2, SMB2_NEGOTIATE_SIGNING_ENABLED);
    if (cfg && cfg->domain[0]) smb2_set_domain(smb2, cfg->domain);
    if (cfg && cfg->user[0]) {
        smb2_set_user(smb2, cfg->user);
        smb2_set_password(smb2, cfg->password);
    } else {
        smb2_set_user(smb2, "Guest");
        smb2_set_password(smb2, "");
    }

    if (smb2_connect_share(smb2, server_ip, "IPC$", NULL) < 0) {
        if (err && err_cap) snprintf(err, err_cap, "%s", smb2_get_error(smb2));
        smb2_destroy_context(smb2);
        return -1;
    }

    struct smb2_share_enum_reply *rep = smb2_share_enum_sync(smb2, SMB2_SHARE_INFO_1);
    if (!rep) {
        if (err && err_cap) snprintf(err, err_cap, "%s", smb2_get_error(smb2));
        smb2_disconnect_share(smb2);
        smb2_destroy_context(smb2);
        return -1;
    }

    int count = 0;
    for (uint32_t i = 0; i < rep->entries_read && count < max_out; i++) {
        const char *name = rep->share_info.info_1[i].netname;
        const char *remark = rep->share_info.info_1[i].remark;
        uint32_t type = rep->share_info.info_1[i].type;
        if (!name || !name[0]) continue;
        /* Skip hidden/admin shares ending in '$' or non-disk shares */
        size_t nlen = strlen(name);
        if (name[nlen - 1] == '$') continue;
        if ((type & 0x0fffffffu) != 0) continue; /* STYPE_DISKTREE == 0 */
        memset(&out[count], 0, sizeof(out[count]));
        snprintf(out[count].name, sizeof(out[count].name), "%s", name);
        if (remark) snprintf(out[count].remark, sizeof(out[count].remark), "%s", remark);
        count++;
    }

    smb2_free_data(smb2, rep);
    smb2_disconnect_share(smb2);
    smb2_destroy_context(smb2);
    return count;
}
#else
int discover_smb_shares(const struct nfs_config *cfg, const char *server_ip,
                        struct smb_share_item *out, int max_out,
                        char *err, size_t err_cap) {
    (void)cfg; (void)server_ip; (void)out; (void)max_out;
    if (err && err_cap) snprintf(err, err_cap, "SMB share enum only on Linux/glasses");
    return -1;
}
#endif
