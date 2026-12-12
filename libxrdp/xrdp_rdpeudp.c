/**
 * xrdp: A Remote Desktop Protocol server.
 *
 * [MS-RDPEUDP] UDP transport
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
 */

#if defined(HAVE_CONFIG_H)
#include <config_ac.h>
#endif

#include "libxrdp.h"
#include "ms-rdpeudp.h"
#include "string_calls.h"
#include "xrdp_rdpeudp_conn.h"

/*****************************************************************************/
int
libxrdp_rdpeudp_parse_syn(const char *data, int len,
                          struct rdpeudp_syn *syn)
{
    struct stream ls = {0};
    struct stream *s = &ls;
    unsigned int source_ack;

    g_memset(syn, 0, sizeof(*syn));
    s->data = (char *)data;
    s->p = s->data;
    s->end = s->data + len;

    /* RDPUDP_FEC_HEADER */
    if (!s_check_rem(s, RDPUDP_FEC_HEADER_SIZE))
    {
        return 1;
    }
    in_uint32_be(s, source_ack);
    in_uint16_be(s, syn->receive_window);
    in_uint16_be(s, syn->flags);

    /* The client's SYN (3.1.5.1.1). A SYN with the ACK flag is a
     * SYN+ACK, which only a server sends */
    if (source_ack != RDPUDP_SYN_SOURCE_ACK ||
            (syn->flags & RDPUDP_FLAG_SYN) == 0 ||
            (syn->flags & RDPUDP_FLAG_ACK) != 0)
    {
        return 1;
    }

    /* RDPUDP_SYNDATA_PAYLOAD */
    if (!s_check_rem(s, RDPUDP_SYNDATA_PAYLOAD_SIZE))
    {
        return 1;
    }
    in_uint32_be(s, syn->initial_sequence_number);
    in_uint16_be(s, syn->up_stream_mtu);
    in_uint16_be(s, syn->down_stream_mtu);

    /* RDPUDP_CORRELATION_ID_PAYLOAD */
    if ((syn->flags & RDPUDP_FLAG_CORRELATION_ID) != 0)
    {
        if (!s_check_rem(s, RDPUDP_CORRELATION_ID_PAYLOAD_SIZE))
        {
            return 1;
        }
        in_uint8a(s, syn->correlation_id, RDPUDP_CORRELATION_ID_SIZE);
        in_uint8s(s, RDPUDP_CORRELATION_ID_PAYLOAD_SIZE -
                  RDPUDP_CORRELATION_ID_SIZE); /* reserved */
    }

    /* RDPUDP_SYNDATAEX_PAYLOAD. Without it, version 1 is in use (1.7) */
    syn->version = RDPUDP_PROTOCOL_VERSION_1;
    if ((syn->flags & RDPUDP_FLAG_SYNEX) != 0)
    {
        int synex_flags;
        int version;

        if (!s_check_rem(s, RDPUDP_SYNDATAEX_PAYLOAD_SIZE))
        {
            return 1;
        }
        in_uint16_be(s, synex_flags);
        in_uint16_be(s, version);
        if ((synex_flags & RDPUDP_VERSION_INFO_VALID) != 0)
        {
            syn->version = version;
        }

        /* The cookie hash is present only for version 3 (2.2.2.9) */
        if (syn->version == RDPUDP_PROTOCOL_VERSION_3)
        {
            if (!s_check_rem(s, RDPUDP_COOKIE_HASH_SIZE))
            {
                return 1;
            }
            in_uint8a(s, syn->cookie_hash, RDPUDP_COOKIE_HASH_SIZE);
            syn->has_cookie_hash = 1;
        }
    }

    /* The rest of the datagram is zero padding */
    return 0;
}

/*****************************************************************************/
int
libxrdp_rdpeudp_cookie_hash(const char *cookie, char *hash)
{
    return ssl_sha256(cookie, MULTITRANSPORT_COOKIE_LEN, hash);
}

/*****************************************************************************/
void
libxrdp_enable_multitransport(struct xrdp_session *session,
                              const char *cookie)
{
    struct xrdp_rdp *rdp = (struct xrdp_rdp *)session->rdp;
    struct xrdp_multitransport *mt = &rdp->sec_layer->multitransport;

    g_memcpy(mt->cookie, cookie, MULTITRANSPORT_COOKIE_LEN);
    mt->udp_available = 1;
}

/*****************************************************************************/
static void
udp_send_datagram(void *user, const char *data, int len)
{
    struct xrdp_multitransport *mt = (struct xrdp_multitransport *)user;

    /* A datagram the socket can't take is lost, and RDPEUDP recovers */
    if (g_sck_send(mt->udp_sck, data, len, 0) != len)
    {
        LOG_DEVEL(LOG_LEVEL_DEBUG, "Couldn't send a %d byte datagram", len);
    }
}

/*****************************************************************************/
static void
udp_recv_data(void *user, const char *data, int len)
{
    struct xrdp_multitransport *mt = (struct xrdp_multitransport *)user;

    /* The client's TLS handshake. [MS-RDPEMT] will take it from here */
    if (mt->udp_bytes_received == 0)
    {
        LOG(LOG_LEVEL_INFO, "[MS-RDPEUDP] first data from the client: %d "
            "bytes, starting 0x%2.2x", len, (unsigned char)data[0]);
    }
    mt->udp_bytes_received += (unsigned int)len;
    LOG_DEVEL_HEXDUMP(LOG_LEVEL_TRACE, "[MS-RDPEUDP] data", data, len);
}

/*****************************************************************************/
static void
udp_state_changed(void *user, enum rdpeudp_conn_state state)
{
    (void)user;
    (void)state;
}

/*****************************************************************************/
void
xrdp_rdpeudp_detach(struct xrdp_multitransport *mt, const char *reason)
{
    if (mt->udp_conn != NULL)
    {
        rdpeudp_conn_close(mt->udp_conn, reason);
        rdpeudp_conn_delete(mt->udp_conn);
        mt->udp_conn = NULL;
        g_sck_close(mt->udp_sck);
        mt->udp_sck = -1;
    }
}

/*****************************************************************************/
int
libxrdp_udp_attach(struct xrdp_session *session, int sck,
                   const char *syn_data, int syn_len)
{
    static const struct rdpeudp_conn_callbacks callbacks =
    {
        udp_send_datagram, udp_recv_data, udp_state_changed
    };
    struct xrdp_rdp *rdp = (struct xrdp_rdp *)session->rdp;
    struct xrdp_multitransport *mt = &rdp->sec_layer->multitransport;
    struct rdpeudp_syn syn;
    struct rdpeudp_conn *conn;
    char peer[MAX_PEER_ADDRSTRLEN];
    char hash[RDPUDP_COOKIE_HASH_SIZE];
    unsigned short port = 0;
    unsigned int isn;

    g_sck_get_peer_ip_address(sck, peer, sizeof(peer), &port);

    if (mt->state != MT_STATE_REQUESTED && mt->state != MT_STATE_ACCEPTED)
    {
        LOG(LOG_LEVEL_WARNING, "Dropping a UDP side channel from %s:%d: "
            "none was requested on this connection", peer, port);
        g_sck_close(sck);
        return 1;
    }
    if (libxrdp_rdpeudp_parse_syn(syn_data, syn_len, &syn) != 0)
    {
        LOG(LOG_LEVEL_WARNING, "Dropping a UDP side channel from %s:%d: "
            "invalid [MS-RDPEUDP] SYN", peer, port);
        g_sck_close(sck);
        return 1;
    }

    if (syn.has_cookie_hash &&
            (libxrdp_rdpeudp_cookie_hash(mt->cookie, hash) != 0 ||
             g_memcmp(hash, syn.cookie_hash, sizeof(hash)) != 0))
    {
        /* The connection falls back to version 2 ([MS-RDPEUDP] 2.2.2.9).
         * The cookie is checked again in the [MS-RDPEMT] Tunnel Create
         * Request */
        LOG(LOG_LEVEL_WARNING, "[MS-RDPEUDP] SYN from %s:%d has the "
            "wrong cookieHash. Using protocol version 2", peer, port);
        syn.version = RDPUDP_PROTOCOL_VERSION_2;
    }
    LOG(LOG_LEVEL_INFO, "UDP side channel from %s:%d: [MS-RDPEUDP] "
        "version 0x%4.4x, %s, MTU %u/%u, receive window %u",
        peer, port, syn.version,
        (syn.flags & RDPUDP_FLAG_SYNLOSSY) ? "lossy" : "reliable",
        syn.up_stream_mtu, syn.down_stream_mtu, syn.receive_window);

    /* A client which retries starts again from a new SYN */
    xrdp_rdpeudp_detach(mt, "the client sent a new SYN");

    g_random((char *)&isn, sizeof(isn));
    mt->udp_sck = sck;
    mt->udp_bytes_received = 0;
    conn = rdpeudp_conn_accept(&syn, isn, g_get_elapsed_ms(), &callbacks, mt);
    if (conn == NULL)
    {
        LOG(LOG_LEVEL_WARNING, "Dropping the UDP side channel from %s:%d",
            peer, port);
        g_sck_close(sck);
        mt->udp_sck = -1;
        return 1;
    }
    mt->udp_conn = conn;
    return 0;
}

/*****************************************************************************/
int
libxrdp_udp_get_wait_objs(struct xrdp_session *session, tbus *objs,
                          int *count, int *timeout)
{
    struct xrdp_rdp *rdp = (struct xrdp_rdp *)session->rdp;
    struct xrdp_multitransport *mt = &rdp->sec_layer->multitransport;
    int wait;

    if (mt->udp_conn == NULL)
    {
        return 0;
    }
    objs[(*count)++] = mt->udp_sck;
    wait = rdpeudp_conn_get_timeout(mt->udp_conn, g_get_elapsed_ms());
    if (wait >= 0 && (*timeout < 0 || wait < *timeout))
    {
        *timeout = wait;
    }
    return 0;
}

/*****************************************************************************/
int
libxrdp_udp_check_wait_objs(struct xrdp_session *session)
{
    struct xrdp_rdp *rdp = (struct xrdp_rdp *)session->rdp;
    struct xrdp_multitransport *mt = &rdp->sec_layer->multitransport;
    char data[2048];
    int len;
    int i;

    if (mt->udp_conn == NULL)
    {
        return 0;
    }

    /* Bound the work per call, so TCP isn't starved */
    for (i = 0; i < 64 && g_sck_can_recv(mt->udp_sck, 0); ++i)
    {
        len = g_sck_recv(mt->udp_sck, data, sizeof(data), 0);
        if (len <= 0)
        {
            /* A connected UDP socket reports ICMP errors, such as port
             * unreachable. The keepalive timer decides when to give up */
            break;
        }
        rdpeudp_conn_recv(mt->udp_conn, data, len, g_get_elapsed_ms());
    }
    rdpeudp_conn_check_timers(mt->udp_conn, g_get_elapsed_ms());

    if (rdpeudp_conn_get_state(mt->udp_conn) == RDPEUDP_CLOSED)
    {
        xrdp_rdpeudp_detach(mt, NULL);
    }
    return 0;
}
