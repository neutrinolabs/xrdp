/**
 * xrdp: A Remote Desktop Protocol server.
 *
 * UDP listener for [MS-RDPBCGR] multitransport side channels
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * How it works
 * ------------
 * Every RDP connection is handled by a forked child, but there is only one
 * UDP port. The listening process owns the UDP socket, and routes each
 * client's first datagram (an [MS-RDPEUDP] SYN) to the right child:
 *
 * - Before forking, the listener picks the child's multitransport
 *   security cookie, and keeps its SHA-256 hash. A version 3 client SYN
 *   carries that hash, so it identifies the child exactly.
 * - Version 1 and 2 SYNs carry no hash. They go to the newest child whose
 *   TCP connection came from the same IP address. The child checks the
 *   cookie itself later, in the [MS-RDPEMT] Tunnel Create Request.
 *
 * For each routed client the listener creates a new UDP socket bound to
 * the same local address and port, and connected to the client. The kernel
 * delivers that client's later datagrams to the connected socket rather
 * than to the listening one. The connected socket and the SYN are passed to
 * the child over a socketpair created at fork time.
 */

#if defined(HAVE_CONFIG_H)
#include <config_ac.h>
#endif

#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>

#include "xrdp.h"
#include "ms-rdpbcgr.h"
#include "ms-rdpeudp.h"
#include "string_calls.h"

/* How long to ignore further SYNs from a client we've routed. Clients
 * retransmit their SYN, and copies queued on the listening socket before
 * the connected socket existed would otherwise be routed again */
#define RECENT_PEER_MS 10000

/* Largest datagram we accept. [MS-RDPEUDP] MTUs are at most 1232 */
#define MAX_DATAGRAM 2048

/* A forked child which may be sent a UDP side channel */
struct mt_child
{
    int pid;
    int ctrl_sck; /* Our end of a socketpair to the child */
    char client_ip[MAX_PEER_ADDRSTRLEN];
    char cookie_hash[RDPUDP_COOKIE_HASH_SIZE];
    unsigned int seq; /* Fork order: higher is newer */
};

/* A client we have recently routed */
struct mt_recent_peer
{
    struct sockaddr_storage addr;
    socklen_t addr_len;
    int lsck;
    unsigned int when; /* g_get_elapsed_ms() */
};

struct xrdp_mt_listen
{
    struct list *udp_scks; /* Listening UDP sockets (intptr_t) */
    struct list *children; /* struct mt_child * */
    struct list *recent_peers; /* struct mt_recent_peer * */
    unsigned int fork_seq;
};

/*****************************************************************************/
/* Lets a UDP socket share its address and port with the per-client
 * connected sockets */
static int
set_reuse(int sck)
{
    int option_value = 1;

#if defined(__linux__)
    /* On Linux, SO_REUSEADDR is enough for UDP. SO_REUSEPORT would form a
     * load balancing group, which we don't want */
    return setsockopt(sck, SOL_SOCKET, SO_REUSEADDR,
                      &option_value, sizeof(option_value));
#else
    /* The BSDs need SO_REUSEPORT to bind a unicast UDP address twice */
    if (setsockopt(sck, SOL_SOCKET, SO_REUSEADDR,
                   &option_value, sizeof(option_value)) != 0)
    {
        return -1;
    }
    return setsockopt(sck, SOL_SOCKET, SO_REUSEPORT,
                      &option_value, sizeof(option_value));
#endif
}

/*****************************************************************************/
/* Asks for the destination address of each datagram, so we can reply from
 * the address the client sent to */
static void
set_recv_dst_addr(int sck, int family)
{
    int option_value = 1;

    if (family == AF_INET6)
    {
#if defined(IPV6_RECVPKTINFO)
        setsockopt(sck, IPPROTO_IPV6, IPV6_RECVPKTINFO,
                   &option_value, sizeof(option_value));
#endif
        /* A dual-stack socket also receives IPv4 datagrams */
    }
#if defined(IP_PKTINFO)
    setsockopt(sck, IPPROTO_IP, IP_PKTINFO,
               &option_value, sizeof(option_value));
#elif defined(IP_RECVDSTADDR)
    setsockopt(sck, IPPROTO_IP, IP_RECVDSTADDR,
               &option_value, sizeof(option_value));
#endif
}

/*****************************************************************************/
static void
set_non_blocking_cloexec(int sck)
{
    int flags = fcntl(sck, F_GETFL);
    if (flags != -1)
    {
        fcntl(sck, F_SETFL, flags | O_NONBLOCK);
    }
    flags = fcntl(sck, F_GETFD);
    if (flags != -1)
    {
        fcntl(sck, F_SETFD, flags | FD_CLOEXEC);
    }
}

/*****************************************************************************/
/* Converts a socket address to a numeric IP address. IPv4 addresses mapped
 * into IPv6 are given in IPv4 form, so a client matches whichever socket
 * family it arrived on */
static void
addr_to_ip(const struct sockaddr *addr, socklen_t addr_len,
           char *ip, unsigned int ip_size)
{
    const char *mapped_prefix = "::ffff:";

    if (getnameinfo(addr, addr_len, ip, ip_size, NULL, 0,
                    NI_NUMERICHOST) != 0)
    {
        ip[0] = '\0';
        return;
    }
    if (g_strncasecmp(ip, mapped_prefix, g_strlen(mapped_prefix)) == 0 &&
            g_strchr(ip, '.') != NULL)
    {
        g_memmove(ip, ip + g_strlen(mapped_prefix),
                  g_strlen(ip) - g_strlen(mapped_prefix) + 1);
    }
}

/*****************************************************************************/
static int
addr_port(const struct sockaddr *addr)
{
    if (addr->sa_family == AF_INET)
    {
        return ntohs(((const struct sockaddr_in *)addr)->sin_port);
    }
    if (addr->sa_family == AF_INET6)
    {
        return ntohs(((const struct sockaddr_in6 *)addr)->sin6_port);
    }
    return 0;
}

/*****************************************************************************/
struct xrdp_mt_listen *
xrdp_mt_listen_create(void)
{
    struct xrdp_mt_listen *self;

    self = g_new0(struct xrdp_mt_listen, 1);
    if (self != NULL)
    {
        self->udp_scks = list_create();
        self->children = list_create();
        self->recent_peers = list_create();
        if (self->udp_scks == NULL || self->children == NULL ||
                self->recent_peers == NULL)
        {
            xrdp_mt_listen_delete(self);
            return NULL;
        }
        self->children->auto_free = 1;
        self->recent_peers->auto_free = 1;
    }
    return self;
}

/*****************************************************************************/
static void
close_all_sockets(struct xrdp_mt_listen *self)
{
    int index;

    for (index = 0; index < self->udp_scks->count; ++index)
    {
        g_sck_close((int)list_get_item(self->udp_scks, index));
    }
    list_clear(self->udp_scks);

    for (index = 0; index < self->children->count; ++index)
    {
        struct mt_child *child;
        child = (struct mt_child *)list_get_item(self->children, index);
        g_sck_close(child->ctrl_sck);
    }
    list_clear(self->children);
}

/*****************************************************************************/
void
xrdp_mt_listen_delete(struct xrdp_mt_listen *self)
{
    if (self != NULL)
    {
        if (self->udp_scks != NULL && self->children != NULL)
        {
            close_all_sockets(self);
        }
        list_delete(self->udp_scks);
        list_delete(self->children);
        list_delete(self->recent_peers);
        g_free(self);
    }
}

/*****************************************************************************/
/* Opens a UDP socket on one address
 * returns the socket, or -1 */
static int
open_udp_socket(int family, const char *address, const char *port,
                int v6only)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    int sck;
    int error;

    g_memset(&hints, 0, sizeof(hints));
    hints.ai_family = family;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    hints.ai_flags = AI_PASSIVE | AI_NUMERICHOST | AI_NUMERICSERV;
    error = getaddrinfo(address, port, &hints, &res);
    if (error != 0)
    {
        LOG(LOG_LEVEL_ERROR, "Can't resolve UDP address [%s] port [%s]: %s",
            address, port, gai_strerror(error));
        return -1;
    }

    sck = socket(res->ai_family, SOCK_DGRAM, IPPROTO_UDP);
    if (sck < 0)
    {
        freeaddrinfo(res);
        return -1;
    }

    if (res->ai_family == AF_INET6)
    {
        setsockopt(sck, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only));
    }
    set_reuse(sck);
    set_recv_dst_addr(sck, res->ai_family);
    set_non_blocking_cloexec(sck);

    if (bind(sck, res->ai_addr, res->ai_addrlen) != 0)
    {
        LOG(LOG_LEVEL_ERROR, "Can't bind UDP address [%s] port [%s]: %s",
            address, port, g_get_strerror());
        g_sck_close(sck);
        sck = -1;
    }

    freeaddrinfo(res);
    return sck;
}

/*****************************************************************************/
int
xrdp_mt_listen_add(struct xrdp_mt_listen *self, int mode,
                   const char *address, const char *port)
{
    int sck = -1;

    switch (mode)
    {
        case TRANS_MODE_TCP:
            /* Like the TCP listener, prefer a dual-stack socket for the
             * wildcard address */
            if (g_strcmp(address, "0.0.0.0") == 0)
            {
#if defined(XRDP_ENABLE_IPV6)
                sck = open_udp_socket(AF_INET6, "::", port, 0);
#endif
                if (sck < 0)
                {
                    sck = open_udp_socket(AF_INET, address, port, 0);
                }
            }
            else
            {
                sck = open_udp_socket(AF_UNSPEC, address, port, 0);
            }
            break;

        case TRANS_MODE_TCP4:
            sck = open_udp_socket(AF_INET, address, port, 0);
            break;

        case TRANS_MODE_TCP6:
            sck = open_udp_socket(AF_INET6, address, port, 1);
            break;

        default:
            /* No UDP for UNIX domain or vsock listeners */
            return 0;
    }

    if (sck < 0)
    {
        return 1;
    }

    LOG(LOG_LEVEL_INFO, "Listening for UDP side channels on port %s on %s",
        port, address);
    list_add_item(self->udp_scks, (intptr_t)sck);
    return 0;
}

/*****************************************************************************/
int
xrdp_mt_listen_count(const struct xrdp_mt_listen *self)
{
    return (self == NULL) ? 0 : self->udp_scks->count;
}

/*****************************************************************************/
int
xrdp_mt_listen_prefork(struct xrdp_mt_listen *self,
                       struct xrdp_mt_fork_info *info)
{
    int scks[2];

    g_memset(info, 0, sizeof(*info));
    info->ctrl_scks[0] = -1;
    info->ctrl_scks[1] = -1;
    if (self == NULL || self->udp_scks->count == 0)
    {
        return 0;
    }

    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, scks) != 0)
    {
        LOG(LOG_LEVEL_WARNING, "Can't create a socketpair for UDP side "
            "channels: %s", g_get_strerror());
        return 1;
    }
    set_non_blocking_cloexec(scks[0]);
    set_non_blocking_cloexec(scks[1]);
    info->ctrl_scks[0] = scks[0];
    info->ctrl_scks[1] = scks[1];

    /* The cookie lets the client prove it owns this connection when it
     * opens the side channel, so it has to be unpredictable */
    g_random(info->cookie, sizeof(info->cookie));
    return 0;
}

/*****************************************************************************/
void
xrdp_mt_listen_postfork_parent(struct xrdp_mt_listen *self,
                               struct xrdp_mt_fork_info *info,
                               int pid, int client_sck)
{
    struct mt_child *child;
    struct sockaddr_storage addr;
    socklen_t addr_len = sizeof(addr);

    if (info->ctrl_scks[0] < 0)
    {
        return;
    }

    g_sck_close(info->ctrl_scks[1]);
    info->ctrl_scks[1] = -1;

    if (pid <= 0 || (child = g_new0(struct mt_child, 1)) == NULL)
    {
        g_sck_close(info->ctrl_scks[0]);
        info->ctrl_scks[0] = -1;
        return;
    }

    child->pid = pid;
    child->ctrl_sck = info->ctrl_scks[0];
    child->seq = ++self->fork_seq;
    if (getpeername(client_sck, (struct sockaddr *)&addr, &addr_len) == 0)
    {
        addr_to_ip((struct sockaddr *)&addr, addr_len,
                   child->client_ip, sizeof(child->client_ip));
    }
    if (libxrdp_rdpeudp_cookie_hash(info->cookie, child->cookie_hash) != 0)
    {
        /* The child can still be found by IP address */
        g_memset(child->cookie_hash, 0, sizeof(child->cookie_hash));
    }
    list_add_item(self->children, (intptr_t)child);
    info->ctrl_scks[0] = -1;
}

/*****************************************************************************/
int
xrdp_mt_listen_postfork_child(struct xrdp_mt_listen *self,
                              struct xrdp_mt_fork_info *info)
{
    int ctrl_sck = info->ctrl_scks[1];

    /* The child must not keep the listening sockets, or the parent's ends
     * of other children's socketpairs */
    if (info->ctrl_scks[0] >= 0)
    {
        g_sck_close(info->ctrl_scks[0]);
    }
    if (self != NULL)
    {
        xrdp_mt_listen_delete(self);
    }
    return ctrl_sck;
}

/*****************************************************************************/
void
xrdp_mt_listen_child_exited(struct xrdp_mt_listen *self, int pid)
{
    int index;

    if (self == NULL)
    {
        return;
    }
    for (index = 0; index < self->children->count; ++index)
    {
        struct mt_child *child;
        child = (struct mt_child *)list_get_item(self->children, index);
        if (child->pid == pid)
        {
            g_sck_close(child->ctrl_sck);
            list_remove_item(self->children, index);
            return;
        }
    }
}

/*****************************************************************************/
int
xrdp_mt_listen_get_wait_objs(struct xrdp_mt_listen *self,
                             intptr_t *objs, int *count, int max_count)
{
    int index;

    if (self == NULL)
    {
        return 0;
    }
    for (index = 0; index < self->udp_scks->count; ++index)
    {
        if (*count >= max_count)
        {
            return 1;
        }
        objs[(*count)++] = list_get_item(self->udp_scks, index);
    }
    return 0;
}

/*****************************************************************************/
/* Picks the child to receive a client SYN, or NULL */
static struct mt_child *
find_child(struct xrdp_mt_listen *self, const struct rdpeudp_syn *syn,
           const char *client_ip)
{
    struct mt_child *best = NULL;
    int index;

    if (syn->has_cookie_hash)
    {
        for (index = 0; index < self->children->count; ++index)
        {
            struct mt_child *child;
            child = (struct mt_child *)list_get_item(self->children, index);
            if (g_memcmp(child->cookie_hash, syn->cookie_hash,
                         RDPUDP_COOKIE_HASH_SIZE) == 0)
            {
                return child;
            }
        }
        /* An unknown hash makes the connection fall back to version 2
         * ([MS-RDPEUDP] 2.2.2.9) */
    }

    for (index = 0; index < self->children->count; ++index)
    {
        struct mt_child *child;
        child = (struct mt_child *)list_get_item(self->children, index);
        if (g_strcmp(child->client_ip, client_ip) == 0 &&
                (best == NULL || child->seq > best->seq))
        {
            best = child;
        }
    }
    return best;
}

/*****************************************************************************/
/* Returns non-zero if we routed this client recently. Forgets old
 * entries */
static int
is_recent_peer(struct xrdp_mt_listen *self, int lsck,
               const struct sockaddr_storage *addr, socklen_t addr_len)
{
    unsigned int now = g_get_elapsed_ms();
    int index = 0;

    while (index < self->recent_peers->count)
    {
        struct mt_recent_peer *peer;
        peer = (struct mt_recent_peer *)
               list_get_item(self->recent_peers, index);
        if (now - peer->when > RECENT_PEER_MS)
        {
            list_remove_item(self->recent_peers, index);
            continue;
        }
        if (peer->lsck == lsck && peer->addr_len == addr_len &&
                g_memcmp(&peer->addr, addr, addr_len) == 0)
        {
            return 1;
        }
        ++index;
    }
    return 0;
}

/*****************************************************************************/
static void
add_recent_peer(struct xrdp_mt_listen *self, int lsck,
                const struct sockaddr_storage *addr, socklen_t addr_len)
{
    struct mt_recent_peer *peer = g_new0(struct mt_recent_peer, 1);

    if (peer != NULL)
    {
        g_memcpy(&peer->addr, addr, addr_len);
        peer->addr_len = addr_len;
        peer->lsck = lsck;
        peer->when = g_get_elapsed_ms();
        list_add_item(self->recent_peers, (intptr_t)peer);
    }
}

/*****************************************************************************/
/* Creates a socket bound to the address the client sent to, and connected
 * to the client
 * returns the socket, or -1 */
static int
make_client_socket(int lsck,
                   const struct sockaddr_storage *local, socklen_t local_len,
                   const struct sockaddr_storage *peer, socklen_t peer_len)
{
    int sck;
    int v6only = 0;
    socklen_t v6only_len = sizeof(v6only);

    sck = socket(local->ss_family, SOCK_DGRAM, IPPROTO_UDP);
    if (sck < 0)
    {
        return -1;
    }
    if (local->ss_family == AF_INET6)
    {
        getsockopt(lsck, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, &v6only_len);
        setsockopt(sck, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only));
    }
    set_reuse(sck);
    set_non_blocking_cloexec(sck);
    if (bind(sck, (const struct sockaddr *)local, local_len) != 0 ||
            connect(sck, (const struct sockaddr *)peer, peer_len) != 0)
    {
        LOG(LOG_LEVEL_WARNING, "Can't create a UDP socket for a client: %s",
            g_get_strerror());
        g_sck_close(sck);
        return -1;
    }
    return sck;
}

/*****************************************************************************/
/* Works out which local address a datagram was sent to. Starts with the
 * listening socket's own address, and fills in a specific IP address from
 * the packet info if we have it */
static void
get_dst_addr(int lsck, struct msghdr *msg,
             struct sockaddr_storage *local, socklen_t *local_len)
{
    struct cmsghdr *cmsg;

    *local_len = sizeof(*local);
    if (getsockname(lsck, (struct sockaddr *)local, local_len) != 0)
    {
        *local_len = 0;
        return;
    }

    for (cmsg = CMSG_FIRSTHDR(msg); cmsg != NULL;
            cmsg = CMSG_NXTHDR(msg, cmsg))
    {
#if defined(IPV6_PKTINFO)
        if (local->ss_family == AF_INET6 &&
                cmsg->cmsg_level == IPPROTO_IPV6 &&
                cmsg->cmsg_type == IPV6_PKTINFO)
        {
            struct in6_pktinfo pi;
            g_memcpy(&pi, CMSG_DATA(cmsg), sizeof(pi));
            ((struct sockaddr_in6 *)local)->sin6_addr = pi.ipi6_addr;
        }
#endif
#if defined(IP_PKTINFO)
        if (local->ss_family == AF_INET &&
                cmsg->cmsg_level == IPPROTO_IP &&
                cmsg->cmsg_type == IP_PKTINFO)
        {
            struct in_pktinfo pi;
            g_memcpy(&pi, CMSG_DATA(cmsg), sizeof(pi));
            ((struct sockaddr_in *)local)->sin_addr = pi.ipi_addr;
        }
#elif defined(IP_RECVDSTADDR)
        if (local->ss_family == AF_INET &&
                cmsg->cmsg_level == IPPROTO_IP &&
                cmsg->cmsg_type == IP_RECVDSTADDR)
        {
            g_memcpy(&((struct sockaddr_in *)local)->sin_addr,
                     CMSG_DATA(cmsg), sizeof(struct in_addr));
        }
#endif
    }
}

/*****************************************************************************/
/* Reads and routes one datagram from a listening socket
 * returns 0 if there may be more to read */
static int
process_datagram(struct xrdp_mt_listen *self, int lsck)
{
    char data[MAX_DATAGRAM];
    union
    {
        struct cmsghdr cm;
        char buf[256];
    } control;
    struct sockaddr_storage peer;
    struct sockaddr_storage local;
    socklen_t local_len;
    struct iovec iov;
    struct msghdr msg;
    struct rdpeudp_syn syn;
    struct mt_child *child;
    char client_ip[MAX_PEER_ADDRSTRLEN];
    int len;
    int sck;

    g_memset(&msg, 0, sizeof(msg));
    iov.iov_base = data;
    iov.iov_len = sizeof(data);
    msg.msg_name = &peer;
    msg.msg_namelen = sizeof(peer);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.buf;
    msg.msg_controllen = sizeof(control.buf);

    len = recvmsg(lsck, &msg, 0);
    if (len < 0)
    {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        {
            LOG(LOG_LEVEL_WARNING, "UDP receive failed: %s",
                g_get_strerror());
        }
        return 1;
    }

    addr_to_ip((struct sockaddr *)&peer, msg.msg_namelen,
               client_ip, sizeof(client_ip));

    if ((msg.msg_flags & MSG_TRUNC) != 0 ||
            libxrdp_rdpeudp_parse_syn(data, len, &syn) != 0)
    {
        LOG_DEVEL(LOG_LEVEL_DEBUG, "Ignoring a %d byte UDP datagram from %s",
                  len, client_ip);
        return 0;
    }

    if (is_recent_peer(self, lsck, &peer, msg.msg_namelen))
    {
        LOG_DEVEL(LOG_LEVEL_DEBUG, "Ignoring a repeated [MS-RDPEUDP] SYN "
                  "from %s", client_ip);
        return 0;
    }

    child = find_child(self, &syn, client_ip);
    if (child == NULL)
    {
        LOG(LOG_LEVEL_INFO, "No connection matches the UDP side channel "
            "from %s:%d", client_ip, addr_port((struct sockaddr *)&peer));
        return 0;
    }

    get_dst_addr(lsck, &msg, &local, &local_len);
    sck = (local_len == 0) ? -1 :
          make_client_socket(lsck, &local, local_len, &peer, msg.msg_namelen);
    if (sck < 0)
    {
        return 0;
    }
    add_recent_peer(self, lsck, &peer, msg.msg_namelen);

    LOG(LOG_LEVEL_INFO, "Passing the UDP side channel from %s:%d to "
        "process %d (matched by %s)", client_ip,
        addr_port((struct sockaddr *)&peer), child->pid,
        (syn.has_cookie_hash &&
         g_memcmp(child->cookie_hash, syn.cookie_hash,
                  RDPUDP_COOKIE_HASH_SIZE) == 0) ?
        "cookie hash" : "IP address");

    if (g_sck_send_fd_set(child->ctrl_sck, data, len, &sck, 1) != len)
    {
        LOG(LOG_LEVEL_WARNING, "Can't pass a UDP side channel to "
            "process %d: %s", child->pid, g_get_strerror());
    }
    /* The child has its own copy now */
    g_sck_close(sck);
    return 0;
}

/*****************************************************************************/
void
xrdp_mt_listen_check_wait_objs(struct xrdp_mt_listen *self)
{
    int index;

    if (self == NULL)
    {
        return;
    }
    for (index = 0; index < self->udp_scks->count; ++index)
    {
        int lsck = (int)list_get_item(self->udp_scks, index);
        int count;

        if (!g_sck_can_recv(lsck, 0))
        {
            continue;
        }
        /* Don't let a flood starve the TCP listener */
        for (count = 0; count < 64; ++count)
        {
            if (process_datagram(self, lsck) != 0)
            {
                break;
            }
        }
    }
}

/*****************************************************************************/
int
xrdp_mt_listen_child_recv(int ctrl_sck, char *data, int data_size,
                          int *udp_sck)
{
    int fds[1];
    unsigned int fdcount = 0;
    int len;

    *udp_sck = -1;
    len = g_sck_recv_fd_set(ctrl_sck, data, data_size, fds, 1, &fdcount);
    if (len == 0 || (len < 0 && !g_sck_last_error_would_block(ctrl_sck)))
    {
        /* On the BSDs, a datagram socketpair reads as closed (or reset)
         * once the other end is closed. Linux never reports it */
        return 0;
    }
    if (len < 0 || fdcount != 1)
    {
        if (fdcount == 1)
        {
            g_sck_close(fds[0]);
        }
        return -1;
    }
    *udp_sck = fds[0];
    return len;
}
