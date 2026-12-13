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
#include "xrdp_rdpemt.h"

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
    char digest[RDPUDP_COOKIE_HASH_SIZE];
    int index;

    if (ssl_sha256(cookie, MULTITRANSPORT_COOKIE_LEN, digest) != 0)
    {
        return 1;
    }
    /* [MS-RDPEUDP] 2.2.2.9 sends the hash as 8 32-bit values in network
     * byte order. Windows takes those values from the digest in little
     * endian order, so each 4-byte group of the digest is reversed on the
     * wire */
    for (index = 0; index < RDPUDP_COOKIE_HASH_SIZE; index += 4)
    {
        hash[index] = digest[index + 3];
        hash[index + 1] = digest[index + 2];
        hash[index + 2] = digest[index + 1];
        hash[index + 3] = digest[index];
    }
    return 0;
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
/* A [MS-RDPEDYC] PDU arrived in a Tunnel Data PDU */
static void
tunnel_data(void *user, const char *data, int len)
{
    struct xrdp_sec *sec = (struct xrdp_sec *)user;

    if (xrdp_channel_process_tunnel_data(sec->chan_layer, data, len) != 0)
    {
        LOG(LOG_LEVEL_WARNING, "Error processing dynamic channel data from "
            "the UDP side channel");
    }
}

/*****************************************************************************/
int
xrdp_rdpeudp_tunnel_open(struct xrdp_multitransport *mt)
{
    return mt->udp != NULL &&
           xrdp_rdpemt_get_state(mt->udp) == RDPEMT_TUNNEL_OPEN;
}

/*****************************************************************************/
int
xrdp_rdpeudp_send_tunnel_data(struct xrdp_multitransport *mt,
                              const char *data, int len)
{
    if (mt->udp == NULL || xrdp_rdpemt_send_data(mt->udp, data, len) != 0)
    {
        LOG(LOG_LEVEL_ERROR, "Can't send dynamic channel data: the UDP side "
            "channel is closed");
        return 1;
    }
    return 0;
}

/*****************************************************************************/
void
xrdp_rdpeudp_detach(struct xrdp_multitransport *mt, const char *reason)
{
    if (mt->udp != NULL)
    {
        xrdp_rdpemt_delete(mt->udp, reason);
        mt->udp = NULL;
    }
}

/*****************************************************************************/
int
libxrdp_udp_attach(struct xrdp_session *session, int sck,
                   const char *syn_data, int syn_len)
{
    struct xrdp_rdp *rdp = (struct xrdp_rdp *)session->rdp;
    struct xrdp_multitransport *mt = &rdp->sec_layer->multitransport;
    struct xrdp_client_info *ci = &rdp->client_info;
    struct xrdp_rdpemt_params params;
    struct rdpeudp_syn syn;
    char peer[MAX_PEER_ADDRSTRLEN];
    char hash[RDPUDP_COOKIE_HASH_SIZE];
    unsigned short port = 0;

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
    LOG(LOG_LEVEL_INFO, "UDP side channel from %s:%d: the client offers "
        "[MS-RDPEUDP] version 0x%4.4x, %s, MTU %u/%u, receive window %u",
        peer, port, syn.version,
        (syn.flags & RDPUDP_FLAG_SYNLOSSY) ? "lossy" : "reliable",
        syn.up_stream_mtu, syn.down_stream_mtu, syn.receive_window);

    /* A client which retries starts again from a new SYN */
    xrdp_rdpeudp_detach(mt, "the client sent a new SYN");

    params.key_file = ci->key_file;
    params.cert_file = ci->certificate;
    params.ssl_protocols = ci->ssl_protocols;
    params.tls_ciphers = ci->tls_ciphers;
    params.request_id = mt->request_id;
    params.cookie = mt->cookie;
    params.tunnel_data = tunnel_data;
    params.user = rdp->sec_layer;
    params.si = &session->si;
    mt->udp = xrdp_rdpemt_create(sck, &syn, &params);
    if (mt->udp == NULL)
    {
        LOG(LOG_LEVEL_WARNING, "Dropping the UDP side channel from %s:%d",
            peer, port);
        g_sck_close(sck);
        return 1;
    }
    return 0;
}

/*****************************************************************************/
int
libxrdp_udp_get_wait_objs(struct xrdp_session *session, tbus *objs,
                          int *count, int *timeout)
{
    struct xrdp_rdp *rdp = (struct xrdp_rdp *)session->rdp;
    struct xrdp_multitransport *mt = &rdp->sec_layer->multitransport;

    if (mt->udp != NULL)
    {
        xrdp_rdpemt_get_wait_objs(mt->udp, objs, count, timeout);
    }
    return 0;
}

/*****************************************************************************/
int
libxrdp_udp_check_wait_objs(struct xrdp_session *session)
{
    struct xrdp_rdp *rdp = (struct xrdp_rdp *)session->rdp;
    struct xrdp_multitransport *mt = &rdp->sec_layer->multitransport;

    if (mt->udp != NULL)
    {
        xrdp_rdpemt_check_wait_objs(mt->udp);
        if (xrdp_rdpemt_get_state(mt->udp) == RDPEMT_CLOSED)
        {
            xrdp_rdpeudp_detach(mt, NULL);
            if (rdp->sec_layer->chan_layer->soft_sync_state != SOFT_SYNC_NONE)
            {
                /* Dynamic channels can't move back to TCP */
                LOG(LOG_LEVEL_ERROR, "The UDP side channel closed after "
                    "dynamic channels moved to it. Disconnecting");
                return 1;
            }
        }
    }
    return 0;
}
