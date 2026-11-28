#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define MAX_TRACKED_FDS 65536
#define PROBE_TIMEOUT_MS 350

#define BAMBU_REQ_MAGIC 0x49434D5052455131ULL /* "ICMPREQ1" */
#define BAMBU_RPL_MAGIC 0x49434D5052504C31ULL /* "ICMPRPL1" */

typedef struct __attribute__((packed)) {
    uint64_t magic;
    uint32_t dst_ip;
    uint8_t ttl;
    uint8_t tos;
    uint8_t hdrincl;
    uint8_t reserved;
} icmp_req_hdr_t;

typedef struct __attribute__((packed)) {
    uint64_t magic;
    uint32_t src_ip;
    uint32_t reserved;
} icmp_rpl_hdr_t;

typedef struct {
    pthread_mutex_t lock;
    int refcnt;
    int orig_type;
    int peer_fd;
    int ttl;
    int tos;
    int hdrincl;
    bool closed;
    bool is_client_proxy;
    bool has_local;
    struct sockaddr_in local_addr;
    bool has_peer;
    struct sockaddr_in peer_addr;
    uint16_t ip_id_seq;
} fake_sock_t;

static pthread_mutex_t g_table_lock = PTHREAD_MUTEX_INITIALIZER;
static fake_sock_t *g_fd_table[MAX_TRACKED_FDS];

static int (*real_socket)(int, int, int) = NULL;
static int (*real_socketpair)(int, int, int, int[2]) = NULL;
static int (*real_close)(int) = NULL;
static int (*real_dup)(int) = NULL;
static int (*real_dup2)(int, int) = NULL;
static int (*real_dup3)(int, int, int) = NULL;
static int (*real_fcntl)(int, int, ...) = NULL;
static int (*real_connect)(int, const struct sockaddr *, socklen_t) = NULL;
static int (*real_bind)(int, const struct sockaddr *, socklen_t) = NULL;
static int (*real_getsockname)(int, struct sockaddr *, socklen_t *) = NULL;
static int (*real_getpeername)(int, struct sockaddr *, socklen_t *) = NULL;
static int (*real_setsockopt)(int, int, int, const void *, socklen_t) = NULL;
static int (*real_getsockopt)(int, int, int, void *, socklen_t *) = NULL;
static ssize_t (*real_send)(int, const void *, size_t, int) = NULL;
static ssize_t (*real_sendto)(int, const void *, size_t, int, const struct sockaddr *, socklen_t) = NULL;
static ssize_t (*real_sendmsg)(int, const struct msghdr *, int) = NULL;
static ssize_t (*real_recv)(int, void *, size_t, int) = NULL;
static ssize_t (*real_recvfrom)(int, void *, size_t, int, struct sockaddr *, socklen_t *) = NULL;
static ssize_t (*real_recvmsg)(int, struct msghdr *, int) = NULL;

static pthread_once_t g_sym_once = PTHREAD_ONCE_INIT;

static void resolve_syms(void) {
    real_socket = dlsym(RTLD_NEXT, "socket");
    real_socketpair = dlsym(RTLD_NEXT, "socketpair");
    real_close = dlsym(RTLD_NEXT, "close");
    real_dup = dlsym(RTLD_NEXT, "dup");
    real_dup2 = dlsym(RTLD_NEXT, "dup2");
    real_dup3 = dlsym(RTLD_NEXT, "dup3");
    real_fcntl = dlsym(RTLD_NEXT, "fcntl");
    real_connect = dlsym(RTLD_NEXT, "connect");
    real_bind = dlsym(RTLD_NEXT, "bind");
    real_getsockname = dlsym(RTLD_NEXT, "getsockname");
    real_getpeername = dlsym(RTLD_NEXT, "getpeername");
    real_setsockopt = dlsym(RTLD_NEXT, "setsockopt");
    real_getsockopt = dlsym(RTLD_NEXT, "getsockopt");
    real_send = dlsym(RTLD_NEXT, "send");
    real_sendto = dlsym(RTLD_NEXT, "sendto");
    real_sendmsg = dlsym(RTLD_NEXT, "sendmsg");
    real_recv = dlsym(RTLD_NEXT, "recv");
    real_recvfrom = dlsym(RTLD_NEXT, "recvfrom");
    real_recvmsg = dlsym(RTLD_NEXT, "recvmsg");
}

static inline void ensure_syms(void) {
    pthread_once(&g_sym_once, resolve_syms);
}

static fake_sock_t *fd_lookup_ref(int fd) {
    if (fd < 0 || fd >= MAX_TRACKED_FDS) return NULL;
    pthread_mutex_lock(&g_table_lock);
    fake_sock_t *fs = g_fd_table[fd];
    if (fs) {
        pthread_mutex_lock(&fs->lock);
        fs->refcnt++;
        pthread_mutex_unlock(&fs->lock);
    }
    pthread_mutex_unlock(&g_table_lock);
    return fs;
}

static void fake_sock_unref(fake_sock_t *fs) {
    if (!fs) return;
    bool destroy = false;
    int pfd = -1;
    pthread_mutex_lock(&fs->lock);
    if (--fs->refcnt <= 0) {
        destroy = true;
        fs->closed = true;
        pfd = fs->peer_fd;
        fs->peer_fd = -1;
    }
    pthread_mutex_unlock(&fs->lock);
    if (destroy) {
        if (pfd >= 0) real_close(pfd);
        pthread_mutex_destroy(&fs->lock);
        free(fs);
    }
}

static void fd_untrack(int fd) {
    if (fd < 0 || fd >= MAX_TRACKED_FDS) return;
    pthread_mutex_lock(&g_table_lock);
    fake_sock_t *fs = g_fd_table[fd];
    g_fd_table[fd] = NULL;
    pthread_mutex_unlock(&g_table_lock);
    if (fs) {
        pthread_mutex_lock(&fs->lock);
        fs->closed = true;
        int pfd = fs->peer_fd;
        pthread_mutex_unlock(&fs->lock);
        if (pfd >= 0) shutdown(pfd, SHUT_RDWR);
        fake_sock_unref(fs);
    }
}

static void fd_dup_track(int oldfd, int newfd) {
    if (newfd < 0 || newfd >= MAX_TRACKED_FDS || oldfd == newfd) return;
    fake_sock_t *fs = fd_lookup_ref(oldfd);
    pthread_mutex_lock(&g_table_lock);
    fake_sock_t *prev = g_fd_table[newfd];
    g_fd_table[newfd] = fs;
    pthread_mutex_unlock(&g_table_lock);
    if (prev) fake_sock_unref(prev);
}

static bool is_af_unix_dgram(int fd) {
    int dom = 0, typ = 0;
    socklen_t l1 = sizeof(dom), l2 = sizeof(typ);
    if (real_getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &dom, &l1) == 0 &&
        real_getsockopt(fd, SOL_SOCKET, SO_TYPE, &typ, &l2) == 0) {
        return (dom == AF_UNIX && typ == SOCK_DGRAM);
    }
    return false;
}

static fake_sock_t *fd_register_inherited(int fd) {
    if (fd < 0 || fd >= MAX_TRACKED_FDS || !is_af_unix_dgram(fd)) return NULL;
    pthread_mutex_lock(&g_table_lock);
    fake_sock_t *fs = g_fd_table[fd];
    if (!fs) {
        fs = (fake_sock_t *)calloc(1, sizeof(fake_sock_t));
        if (fs) {
            pthread_mutex_init(&fs->lock, NULL);
            fs->refcnt = 1;
            fs->orig_type = SOCK_RAW;
            fs->peer_fd = -1;
            fs->ttl = 64;
            fs->is_client_proxy = true;
            g_fd_table[fd] = fs;
        }
    }
    if (fs) {
        pthread_mutex_lock(&fs->lock);
        fs->refcnt++;
        pthread_mutex_unlock(&fs->lock);
    }
    pthread_mutex_unlock(&g_table_lock);
    return fs;
}

static uint16_t inet_checksum(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t sum = 0;
    while (len > 1) {
        uint16_t w = (uint16_t)((p[0] << 8) | p[1]);
        sum += w;
        p += 2;
        len -= 2;
    }
    if (len == 1) {
        sum += (uint32_t)(p[0] << 8);
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }
    return htons((uint16_t)(~sum & 0xFFFFU));
}

static bool is_rfc5737_testnet(struct in_addr addr) {
    uint32_t ip = ntohl(addr.s_addr);
    return ((ip & 0xFFFFFF00U) == 0xC0000200U) || /* 192.0.2.0/24 TEST-NET-1 */
           ((ip & 0xFFFFFF00U) == 0xC6336400U) || /* 198.51.100.0/24 TEST-NET-2 */
           ((ip & 0xFFFFFF00U) == 0xCB007100U);   /* 203.0.113.0/24 TEST-NET-3 */
}

static bool socket_uses_ptp_tun(int sock_fd) {
    struct sockaddr_in local;
    socklen_t llen = sizeof(local);
    if (real_getsockname(sock_fd, (struct sockaddr *)&local, &llen) != 0 ||
        local.sin_family != AF_INET || local.sin_addr.s_addr == 0) {
        return false;
    }
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) != 0 || !ifap) return false;
    bool is_tun = false;
    for (struct ifaddrs *ifa = ifap; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        const struct sockaddr_in *sa = (const struct sockaddr_in *)ifa->ifa_addr;
        if (sa->sin_addr.s_addr == local.sin_addr.s_addr) {
            if (ifa->ifa_flags & IFF_POINTOPOINT) is_tun = true;
            break;
        }
    }
    freeifaddrs(ifap);
    return is_tun;
}

static bool verify_connected_probe(int sock_fd, struct in_addr dst_ip, int rem_ms) {
    if (!socket_uses_ptp_tun(sock_fd)) return true;
    /* TUN proxies (e.g. sing-box) fake-accept TCP locally before remote reply */
    if (is_rfc5737_testnet(dst_ip)) return false;
    const char req[] = "HEAD / HTTP/1.0\r\n\r\n";
    real_send(sock_fd, req, sizeof(req) - 1, MSG_NOSIGNAL);
    struct pollfd pfd = { .fd = sock_fd, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, rem_ms > 50 ? rem_ms : 50);
    if (pr <= 0) return false;
    char tmp[16];
    ssize_t r = real_recv(sock_fd, tmp, sizeof(tmp), MSG_PEEK | MSG_DONTWAIT);
    return (r > 0);
}

static bool probe_ipv4_reachability(struct in_addr dst_ip) {
    static const uint16_t ports[] = { 80, 443, 53, 11111 };
    enum { NPORTS = 4 };
    struct pollfd pfds[NPORTS];
    int nfds = 0;

    for (int i = 0; i < NPORTS; i++) {
        int s = real_socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (s < 0) continue;
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_addr = dst_ip;
        sa.sin_port = htons(ports[i]);
        int rc = real_connect(s, (struct sockaddr *)&sa, sizeof(sa));
        int err = errno;
        if (err == ECONNREFUSED) {
            real_close(s);
            for (int j = 0; j < nfds; j++) real_close(pfds[j].fd);
            return true;
        }
        if (rc == 0) {
            bool ok = verify_connected_probe(s, dst_ip, 150);
            real_close(s);
            if (ok) {
                for (int j = 0; j < nfds; j++) real_close(pfds[j].fd);
                return true;
            }
            continue;
        }
        if (err == EINPROGRESS) {
            pfds[nfds].fd = s;
            pfds[nfds].events = POLLOUT;
            pfds[nfds].revents = 0;
            nfds++;
        } else {
            real_close(s);
        }
    }

    if (nfds == 0) return false;

    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    bool reachable = false;
    int active = nfds;

    while (active > 0) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed_ms = (now.tv_sec - start.tv_sec) * 1000L +
                          (now.tv_nsec - start.tv_nsec) / 1000000L;
        int rem = PROBE_TIMEOUT_MS - (int)elapsed_ms;
        if (rem <= 0) break;

        int pr = poll(pfds, (nfds_t)nfds, rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) break;

        for (int i = 0; i < nfds; i++) {
            if (pfds[i].fd < 0 || pfds[i].revents == 0) continue;
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (real_getsockopt(pfds[i].fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0) {
                if (so_err == ECONNREFUSED) {
                    reachable = true;
                    break;
                }
                if (so_err == 0 && verify_connected_probe(pfds[i].fd, dst_ip, rem)) {
                    reachable = true;
                    break;
                }
            }
            real_close(pfds[i].fd);
            pfds[i].fd = -1;
            active--;
        }
        if (reachable) break;
    }

    for (int i = 0; i < nfds; i++) {
        if (pfds[i].fd >= 0) real_close(pfds[i].fd);
    }
    return reachable;
}

typedef struct {
    fake_sock_t *fs;
    struct in_addr dst_ip;
    uint8_t ttl;
    uint8_t tos;
    uint16_t icmp_id;
    uint16_t icmp_seq;
    size_t payload_len;
    uint8_t payload[];
} probe_job_t;

static void *icmp_probe_worker(void *arg) {
    probe_job_t *job = (probe_job_t *)arg;
    fake_sock_t *fs = job->fs;

    if (probe_ipv4_reachability(job->dst_ip)) {
        size_t icmp_len = 8 + job->payload_len;
        size_t ip_len = (fs->orig_type == SOCK_RAW) ? 20 : 0;
        size_t total_len = sizeof(icmp_rpl_hdr_t) + ip_len + icmp_len;
        uint8_t *pkt = (uint8_t *)calloc(1, total_len);
        if (pkt) {
            icmp_rpl_hdr_t *rpl = (icmp_rpl_hdr_t *)pkt;
            rpl->magic = BAMBU_RPL_MAGIC;
            rpl->src_ip = job->dst_ip.s_addr;
            rpl->reserved = 0;

            uint8_t *ip = pkt + sizeof(icmp_rpl_hdr_t);
            uint8_t *icmp = ip + ip_len;
            icmp[0] = 0; /* Echo Reply */
            icmp[1] = 0; /* Code 0 */
            icmp[2] = 0;
            icmp[3] = 0;
            memcpy(icmp + 4, &job->icmp_id, 2);
            memcpy(icmp + 6, &job->icmp_seq, 2);
            if (job->payload_len > 0) memcpy(icmp + 8, job->payload, job->payload_len);
            uint16_t csum = inet_checksum(icmp, icmp_len);
            memcpy(icmp + 2, &csum, 2);

            pthread_mutex_lock(&fs->lock);
            if (!fs->closed && fs->peer_fd >= 0) {
                if (ip_len == 20) {
                    uint32_t daddr = fs->has_local && fs->local_addr.sin_addr.s_addr != 0
                        ? fs->local_addr.sin_addr.s_addr
                        : job->dst_ip.s_addr;
                    uint16_t tot = htons((uint16_t)(ip_len + icmp_len));
                    uint16_t ipid = htons(++fs->ip_id_seq);
                    ip[0] = 0x45;
                    ip[1] = job->tos;
                    memcpy(ip + 2, &tot, 2);
                    memcpy(ip + 4, &ipid, 2);
                    ip[6] = 0;
                    ip[7] = 0;
                    ip[8] = job->ttl ? job->ttl : 64;
                    ip[9] = IPPROTO_ICMP;
                    ip[10] = 0;
                    ip[11] = 0;
                    memcpy(ip + 12, &job->dst_ip.s_addr, 4);
                    memcpy(ip + 16, &daddr, 4);
                    uint16_t ipcsum = inet_checksum(ip, 20);
                    memcpy(ip + 10, &ipcsum, 2);
                }
                real_send(fs->peer_fd, pkt, total_len, MSG_DONTWAIT);
            }
            pthread_mutex_unlock(&fs->lock);
            free(pkt);
        }
    }

    fake_sock_unref(fs);
    free(job);
    return NULL;
}

static void *peer_reader_thread(void *arg) {
    fake_sock_t *fs = (fake_sock_t *)arg;
    uint8_t *buf = (uint8_t *)malloc(65536);
    if (!buf) {
        fake_sock_unref(fs);
        return NULL;
    }

    while (1) {
        int pfd;
        bool closed;
        pthread_mutex_lock(&fs->lock);
        pfd = fs->peer_fd;
        closed = fs->closed;
        pthread_mutex_unlock(&fs->lock);
        if (closed || pfd < 0) break;

        ssize_t n = real_recv(pfd, buf, 65536, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        if ((size_t)n < sizeof(icmp_req_hdr_t)) continue;

        const icmp_req_hdr_t *req = (const icmp_req_hdr_t *)buf;
        if (req->magic != BAMBU_REQ_MAGIC) continue;

        const uint8_t *icmp = buf + sizeof(icmp_req_hdr_t);
        size_t icmp_len = (size_t)n - sizeof(icmp_req_hdr_t);
        if (req->hdrincl && icmp_len >= 20 && (icmp[0] >> 4) == 4) {
            size_t ihl = (size_t)(icmp[0] & 0x0F) * 4;
            if (ihl < 20 || ihl > icmp_len) continue;
            icmp += ihl;
            icmp_len -= ihl;
        }

        if (icmp_len >= 8 && icmp[0] == 8 && icmp[1] == 0) {
            size_t plen = icmp_len - 8;
            probe_job_t *job = (probe_job_t *)malloc(sizeof(probe_job_t) + plen);
            if (!job) continue;

            pthread_mutex_lock(&fs->lock);
            fs->refcnt++;
            pthread_mutex_unlock(&fs->lock);

            job->fs = fs;
            job->dst_ip.s_addr = req->dst_ip;
            job->ttl = req->ttl ? req->ttl : (uint8_t)(fs->ttl > 0 ? fs->ttl : 64);
            job->tos = req->tos;
            memcpy(&job->icmp_id, icmp + 4, 2);
            memcpy(&job->icmp_seq, icmp + 6, 2);
            job->payload_len = plen;
            if (plen > 0) memcpy(job->payload, icmp + 8, plen);

            pthread_t th;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&th, &attr, icmp_probe_worker, job) != 0) {
                pthread_attr_destroy(&attr);
                fake_sock_unref(fs);
                free(job);
            } else {
                pthread_attr_destroy(&attr);
            }
        }
    }

    free(buf);
    fake_sock_unref(fs);
    return NULL;
}

static ssize_t handle_icmp_send(int fd, fake_sock_t *fs, const uint8_t *buf, size_t len,
                                const struct sockaddr *dest_addr, socklen_t addrlen) {
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    if (dest_addr && addrlen >= sizeof(struct sockaddr_in) && dest_addr->sa_family == AF_INET) {
        memcpy(&dst, dest_addr, sizeof(dst));
    } else {
        pthread_mutex_lock(&fs->lock);
        bool has_p = fs->has_peer;
        dst = fs->peer_addr;
        pthread_mutex_unlock(&fs->lock);
        if (!has_p) {
            errno = EDESTADDRREQ;
            return -1;
        }
    }

    if (len > 65000) {
        errno = EMSGSIZE;
        return -1;
    }

    size_t wire_len = sizeof(icmp_req_hdr_t) + len;
    uint8_t *wire = (uint8_t *)malloc(wire_len);
    if (!wire) {
        errno = ENOMEM;
        return -1;
    }

    icmp_req_hdr_t *req = (icmp_req_hdr_t *)wire;
    req->magic = BAMBU_REQ_MAGIC;
    req->dst_ip = dst.sin_addr.s_addr;
    pthread_mutex_lock(&fs->lock);
    req->ttl = (uint8_t)(fs->ttl > 0 ? fs->ttl : 64);
    req->tos = (uint8_t)fs->tos;
    req->hdrincl = (uint8_t)(fs->hdrincl ? 1 : 0);
    pthread_mutex_unlock(&fs->lock);
    req->reserved = 0;
    if (len > 0) memcpy(wire + sizeof(icmp_req_hdr_t), buf, len);

    ssize_t w = real_send(fd, wire, wire_len, 0);
    int err = errno;
    free(wire);
    if (w < 0) {
        errno = err;
        return -1;
    }
    return (ssize_t)len;
}

static ssize_t handle_icmp_recvmsg(int fd, fake_sock_t *fs, struct msghdr *msg, int flags) {
    (void)fs;
    size_t iov_total = 0;
    for (size_t i = 0; i < msg->msg_iovlen; i++) iov_total += msg->msg_iov[i].iov_len;

    size_t cap = sizeof(icmp_rpl_hdr_t) + (iov_total > 65536 ? iov_total : 65536);
    uint8_t *tmp = (uint8_t *)malloc(cap);
    if (!tmp) {
        errno = ENOMEM;
        return -1;
    }

    struct iovec tiov = { .iov_base = tmp, .iov_len = cap };
    struct msghdr tmsg;
    memset(&tmsg, 0, sizeof(tmsg));
    tmsg.msg_iov = &tiov;
    tmsg.msg_iovlen = 1;

    ssize_t r = real_recvmsg(fd, &tmsg, flags);
    int saved_err = errno;
    if (r < 0) {
        free(tmp);
        errno = saved_err;
        return -1;
    }

    const uint8_t *payload = tmp;
    size_t plen = (size_t)r;
    uint32_t src_ip = htonl(INADDR_LOOPBACK);
    bool has_hdr = false;

    if (plen >= sizeof(icmp_rpl_hdr_t)) {
        const icmp_rpl_hdr_t *rpl = (const icmp_rpl_hdr_t *)tmp;
        if (rpl->magic == BAMBU_RPL_MAGIC) {
            src_ip = rpl->src_ip;
            payload = tmp + sizeof(icmp_rpl_hdr_t);
            plen -= sizeof(icmp_rpl_hdr_t);
            has_hdr = true;
        }
    }

    size_t copied = 0;
    for (size_t i = 0; i < msg->msg_iovlen && copied < plen; i++) {
        size_t chunk = msg->msg_iov[i].iov_len;
        if (chunk > plen - copied) chunk = plen - copied;
        if (chunk > 0) memcpy(msg->msg_iov[i].iov_base, payload + copied, chunk);
        copied += chunk;
    }

    if (has_hdr && msg->msg_name && msg->msg_namelen >= sizeof(struct sockaddr_in)) {
        struct sockaddr_in *sin = (struct sockaddr_in *)msg->msg_name;
        memset(sin, 0, sizeof(*sin));
        sin->sin_family = AF_INET;
        sin->sin_addr.s_addr = src_ip;
        sin->sin_port = 0;
        msg->msg_namelen = sizeof(struct sockaddr_in);
    } else if (!has_hdr) {
        msg->msg_namelen = 0;
    }
    msg->msg_controllen = 0;
    msg->msg_flags = (copied < plen) ? MSG_TRUNC : 0;

    free(tmp);
    return (ssize_t)copied;
}

/* -------------------------------------------------------------------------- */
/* Interposed libc symbols                                                    */
/* -------------------------------------------------------------------------- */

/* Windows resolves the machine's own hostname to its adapter addresses; Debian-style
 * /etc/hosts gives 127.0.1.1, which hides every NIC from the scanner SDK's UDP discovery. */
int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                struct addrinfo **res) {
    static int (*real)(const char *, const char *, const struct addrinfo *, struct addrinfo **);
    if (!real) real = dlsym(RTLD_NEXT, "getaddrinfo");

    char host[256];
    struct ifaddrs *ifa;
    if (!node || gethostname(host, sizeof(host)) != 0 || strcasecmp(node, host) != 0 ||
        (hints && hints->ai_family != AF_UNSPEC && hints->ai_family != AF_INET) ||
        getifaddrs(&ifa) != 0)
        return real(node, service, hints, res);

    struct addrinfo h = hints ? *hints : (struct addrinfo){0};
    h.ai_family = AF_INET;
    h.ai_flags |= AI_NUMERICHOST;
    struct addrinfo *head = NULL, **tail = &head;
    for (struct ifaddrs *i = ifa; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET ||
            (i->ifa_flags & (IFF_UP | IFF_RUNNING | IFF_LOOPBACK | IFF_POINTOPOINT)) !=
                (IFF_UP | IFF_RUNNING))
            continue;
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, ip, sizeof(ip));
        /* glibc frees each addrinfo node on its own, so lists from separate calls chain safely */
        if (real(ip, service, &h, tail) == 0)
            while (*tail) tail = &(*tail)->ai_next;
    }
    freeifaddrs(ifa);
    if (!head) return real(node, service, hints, res);
    *res = head;
    return 0;
}

int socket(int domain, int type, int protocol) {
    ensure_syms();
    int r = real_socket(domain, type, protocol);
    int saved_err = errno;
    if (r < 0 && (saved_err == EACCES || saved_err == EPERM) &&
        domain == AF_INET && protocol == IPPROTO_ICMP &&
        ((type & 0xFF) == SOCK_RAW || (type & 0xFF) == SOCK_DGRAM)) {
        int sv[2];
        int sflags = type & ~0xFF;
        if (real_socketpair(AF_UNIX, SOCK_DGRAM | sflags, 0, sv) == 0) {
            if (sv[0] >= 0 && sv[0] < MAX_TRACKED_FDS) {
                fake_sock_t *fs = (fake_sock_t *)calloc(1, sizeof(fake_sock_t));
                if (fs) {
                    real_fcntl(sv[1], F_SETFD, FD_CLOEXEC);
                    pthread_mutex_init(&fs->lock, NULL);
                    fs->refcnt = 2; /* 1 for fd table, 1 for peer_reader_thread */
                    fs->orig_type = type & 0xFF;
                    fs->peer_fd = sv[1];
                    fs->ttl = 64;
                    pthread_mutex_lock(&g_table_lock);
                    g_fd_table[sv[0]] = fs;
                    pthread_mutex_unlock(&g_table_lock);

                    pthread_t th;
                    pthread_attr_t attr;
                    pthread_attr_init(&attr);
                    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
                    if (pthread_create(&th, &attr, peer_reader_thread, fs) != 0) {
                        pthread_attr_destroy(&attr);
                        fd_untrack(sv[0]);
                        fake_sock_unref(fs);
                        real_close(sv[0]);
                        errno = saved_err;
                        return -1;
                    }
                    pthread_attr_destroy(&attr);
                    return sv[0];
                }
            }
            real_close(sv[0]);
            real_close(sv[1]);
        }
    }
    errno = saved_err;
    return r;
}

int close(int fd) {
    ensure_syms();
    fd_untrack(fd);
    return real_close(fd);
}

int dup(int oldfd) {
    ensure_syms();
    int r = real_dup(oldfd);
    if (r >= 0) fd_dup_track(oldfd, r);
    return r;
}

int dup2(int oldfd, int newfd) {
    ensure_syms();
    int r = real_dup2(oldfd, newfd);
    if (r >= 0) fd_dup_track(oldfd, r);
    return r;
}

int dup3(int oldfd, int newfd, int flags) {
    ensure_syms();
    int r = real_dup3(oldfd, newfd, flags);
    if (r >= 0) fd_dup_track(oldfd, r);
    return r;
}

int fcntl(int fd, int cmd, ...) {
    ensure_syms();
    va_list ap;
    va_start(ap, cmd);
    unsigned long arg = va_arg(ap, unsigned long);
    va_end(ap);

    int r = real_fcntl(fd, cmd, arg);
    if (r >= 0 && (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC)) {
        fd_dup_track(fd, r);
    }
    return r;
}

int bind(int fd, const struct sockaddr *addr, socklen_t addrlen) {
    ensure_syms();
    fake_sock_t *fs = fd_lookup_ref(fd);
    if (!fs && addr && addr->sa_family == AF_INET) fs = fd_register_inherited(fd);
    if (!fs) return real_bind(fd, addr, addrlen);

    int rc = 0;
    if (addr && addrlen >= sizeof(struct sockaddr_in) && addr->sa_family == AF_INET) {
        pthread_mutex_lock(&fs->lock);
        memcpy(&fs->local_addr, addr, sizeof(struct sockaddr_in));
        fs->has_local = true;
        pthread_mutex_unlock(&fs->lock);
    } else {
        errno = EINVAL;
        rc = -1;
    }
    fake_sock_unref(fs);
    return rc;
}

int getsockname(int fd, struct sockaddr *addr, socklen_t *addrlen) {
    ensure_syms();
    fake_sock_t *fs = fd_lookup_ref(fd);
    if (!fs) return real_getsockname(fd, addr, addrlen);

    struct sockaddr_in sa;
    pthread_mutex_lock(&fs->lock);
    if (fs->has_local) sa = fs->local_addr;
    else { memset(&sa, 0, sizeof(sa)); sa.sin_family = AF_INET; }
    pthread_mutex_unlock(&fs->lock);
    fake_sock_unref(fs);

    if (addr && addrlen) {
        socklen_t copy = *addrlen < (socklen_t)sizeof(sa) ? *addrlen : (socklen_t)sizeof(sa);
        if (copy > 0) memcpy(addr, &sa, copy);
        *addrlen = sizeof(sa);
    }
    return 0;
}

int connect(int fd, const struct sockaddr *addr, socklen_t addrlen) {
    ensure_syms();
    fake_sock_t *fs = fd_lookup_ref(fd);
    if (!fs && addr && addr->sa_family == AF_INET) fs = fd_register_inherited(fd);
    if (!fs) return real_connect(fd, addr, addrlen);

    int rc = 0;
    if (addr && addrlen >= sizeof(struct sockaddr_in) && addr->sa_family == AF_INET) {
        pthread_mutex_lock(&fs->lock);
        memcpy(&fs->peer_addr, addr, sizeof(struct sockaddr_in));
        fs->has_peer = true;
        pthread_mutex_unlock(&fs->lock);
    } else {
        errno = EAFNOSUPPORT;
        rc = -1;
    }
    fake_sock_unref(fs);
    return rc;
}

int getpeername(int fd, struct sockaddr *addr, socklen_t *addrlen) {
    ensure_syms();
    fake_sock_t *fs = fd_lookup_ref(fd);
    if (!fs) return real_getpeername(fd, addr, addrlen);

    pthread_mutex_lock(&fs->lock);
    bool has_p = fs->has_peer;
    struct sockaddr_in sa = fs->peer_addr;
    pthread_mutex_unlock(&fs->lock);
    fake_sock_unref(fs);

    if (!has_p) {
        errno = ENOTCONN;
        return -1;
    }
    if (addr && addrlen) {
        socklen_t copy = *addrlen < (socklen_t)sizeof(sa) ? *addrlen : (socklen_t)sizeof(sa);
        if (copy > 0) memcpy(addr, &sa, copy);
        *addrlen = sizeof(sa);
    }
    return 0;
}

int setsockopt(int fd, int level, int optname, const void *optval, socklen_t optlen) {
    ensure_syms();
    fake_sock_t *fs = fd_lookup_ref(fd);
    if (!fs && level == IPPROTO_IP) fs = fd_register_inherited(fd);
    if (!fs) return real_setsockopt(fd, level, optname, optval, optlen);

    int rc = 0;
    if (level == IPPROTO_IP) {
        int val = (optval && optlen >= (socklen_t)sizeof(int)) ? *(const int *)optval : 0;
        pthread_mutex_lock(&fs->lock);
        if (optname == IP_TTL) fs->ttl = val > 0 ? val : 64;
        else if (optname == IP_TOS) fs->tos = val;
        else if (optname == IP_HDRINCL) fs->hdrincl = val ? 1 : 0;
        pthread_mutex_unlock(&fs->lock);
        fake_sock_unref(fs);
        return 0;
    }
    if (level == SOL_SOCKET) {
        rc = real_setsockopt(fd, level, optname, optval, optlen);
        if (rc < 0 && optname != SO_RCVTIMEO && optname != SO_SNDTIMEO &&
            optname != SO_RCVBUF && optname != SO_SNDBUF) {
            rc = 0;
        }
    }
    fake_sock_unref(fs);
    return rc;
}

int getsockopt(int fd, int level, int optname, void *optval, socklen_t *optlen) {
    ensure_syms();
    fake_sock_t *fs = fd_lookup_ref(fd);
    if (!fs) return real_getsockopt(fd, level, optname, optval, optlen);

    if (level == SOL_SOCKET && optname == SO_TYPE) {
        if (optval && optlen && *optlen >= (socklen_t)sizeof(int)) {
            *(int *)optval = fs->orig_type;
            *optlen = sizeof(int);
        }
        fake_sock_unref(fs);
        return 0;
    }
    if (level == SOL_SOCKET && optname == SO_ERROR) {
        if (optval && optlen && *optlen >= (socklen_t)sizeof(int)) {
            *(int *)optval = 0;
            *optlen = sizeof(int);
        }
        fake_sock_unref(fs);
        return 0;
    }
    if (level == IPPROTO_IP) {
        int val = 0;
        pthread_mutex_lock(&fs->lock);
        if (optname == IP_TTL) val = fs->ttl;
        else if (optname == IP_TOS) val = fs->tos;
        else if (optname == IP_HDRINCL) val = fs->hdrincl;
        pthread_mutex_unlock(&fs->lock);
        if (optval && optlen && *optlen >= (socklen_t)sizeof(int)) {
            *(int *)optval = val;
            *optlen = sizeof(int);
        }
        fake_sock_unref(fs);
        return 0;
    }

    int rc = real_getsockopt(fd, level, optname, optval, optlen);
    fake_sock_unref(fs);
    return rc;
}

ssize_t send(int fd, const void *buf, size_t len, int flags) {
    ensure_syms();
    fake_sock_t *fs = fd_lookup_ref(fd);
    if (!fs) return real_send(fd, buf, len, flags);
    ssize_t r = handle_icmp_send(fd, fs, (const uint8_t *)buf, len, NULL, 0);
    fake_sock_unref(fs);
    return r;
}

ssize_t sendto(int fd, const void *buf, size_t len, int flags,
               const struct sockaddr *dest_addr, socklen_t addrlen) {
    ensure_syms();
    fake_sock_t *fs = fd_lookup_ref(fd);
    if (!fs && dest_addr && dest_addr->sa_family == AF_INET) fs = fd_register_inherited(fd);
    if (!fs) return real_sendto(fd, buf, len, flags, dest_addr, addrlen);
    ssize_t r = handle_icmp_send(fd, fs, (const uint8_t *)buf, len, dest_addr, addrlen);
    fake_sock_unref(fs);
    return r;
}

ssize_t sendmsg(int fd, const struct msghdr *msg, int flags) {
    ensure_syms();
    fake_sock_t *fs = fd_lookup_ref(fd);
    if (!fs && msg && msg->msg_name && msg->msg_namelen >= sizeof(struct sockaddr_in) &&
        ((const struct sockaddr *)msg->msg_name)->sa_family == AF_INET) {
        fs = fd_register_inherited(fd);
    }
    if (!fs) return real_sendmsg(fd, msg, flags);
    if (!msg) {
        fake_sock_unref(fs);
        errno = EINVAL;
        return -1;
    }

    size_t total = 0;
    for (size_t i = 0; i < msg->msg_iovlen; i++) total += msg->msg_iov[i].iov_len;
    uint8_t *flat = (uint8_t *)malloc(total ? total : 1);
    if (!flat) {
        fake_sock_unref(fs);
        errno = ENOMEM;
        return -1;
    }
    size_t off = 0;
    for (size_t i = 0; i < msg->msg_iovlen; i++) {
        if (msg->msg_iov[i].iov_len > 0) {
            memcpy(flat + off, msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len);
            off += msg->msg_iov[i].iov_len;
        }
    }
    ssize_t r = handle_icmp_send(fd, fs, flat, total,
                                 (const struct sockaddr *)msg->msg_name,
                                 msg->msg_namelen);
    free(flat);
    fake_sock_unref(fs);
    return r;
}

ssize_t recv(int fd, void *buf, size_t len, int flags) {
    ensure_syms();
    fake_sock_t *fs = fd_lookup_ref(fd);
    if (!fs) return real_recv(fd, buf, len, flags);

    struct iovec iov = { .iov_base = buf, .iov_len = len };
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    ssize_t r = handle_icmp_recvmsg(fd, fs, &msg, flags);
    fake_sock_unref(fs);
    return r;
}

ssize_t recvfrom(int fd, void *buf, size_t len, int flags,
                 struct sockaddr *src_addr, socklen_t *addrlen) {
    ensure_syms();
    fake_sock_t *fs = fd_lookup_ref(fd);
    if (!fs) return real_recvfrom(fd, buf, len, flags, src_addr, addrlen);

    struct iovec iov = { .iov_base = buf, .iov_len = len };
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_name = src_addr;
    msg.msg_namelen = (src_addr && addrlen) ? *addrlen : 0;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    ssize_t r = handle_icmp_recvmsg(fd, fs, &msg, flags);
    if (r >= 0 && addrlen) *addrlen = msg.msg_namelen;
    fake_sock_unref(fs);
    return r;
}

ssize_t recvmsg(int fd, struct msghdr *msg, int flags) {
    ensure_syms();
    fake_sock_t *fs = fd_lookup_ref(fd);
    if (!fs) {
        /* If dup'd fd in client process hasn't sent yet, check magic via PEEK */
        if (is_af_unix_dgram(fd)) {
            uint64_t magic = 0;
            ssize_t p = real_recv(fd, &magic, sizeof(magic), MSG_PEEK | MSG_DONTWAIT);
            if (p == (ssize_t)sizeof(magic) && magic == BAMBU_RPL_MAGIC) {
                fs = fd_register_inherited(fd);
            }
        }
    }
    if (!fs) return real_recvmsg(fd, msg, flags);
    if (!msg) {
        fake_sock_unref(fs);
        errno = EINVAL;
        return -1;
    }
    ssize_t r = handle_icmp_recvmsg(fd, fs, msg, flags);
    fake_sock_unref(fs);
    return r;
}
