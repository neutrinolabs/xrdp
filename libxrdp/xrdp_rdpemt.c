/**
 * xrdp: A Remote Desktop Protocol server.
 *
 * [MS-RDPEMT] multitransport connection over [MS-RDPEUDP]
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
 * TLS records and datagrams
 * -------------------------
 * [MS-RDPEMT] 1.4 says only that TLS is "embedded in" Source Packets.
 * mstsc sends its ClientHello as one whole record in one datagram, and
 * we do the same: each TLS record we send goes in its own Source
 * Packet, and records are kept small enough to fit. That works whether
 * a client reads the datagrams as a byte stream or one record at a
 * time. We read what clients send as a byte stream. We write at most
 * max_fragment bytes of plaintext at a time, so our records fit even
 * when the TLS library can't limit their size (LibreSSL). Handshake
 * records are the library's, and may then span datagrams.
 *
 * Backpressure
 * ------------
 * Ciphertext goes to [MS-RDPEUDP] only while its unsent queue is below
 * RDPEUDP_QUEUE_TARGET; the rest waits here. Like a socket send buffer,
 * BACKLOG_ALLOWANCE unsent bytes are free. Output beyond that is charged
 * to the input it came from (struct source_info), so xrdp stops reading
 * that input until the backlog drains, as it does for TCP. GFX output
 * has no input source: frame acknowledgements bound it instead.
 */

#if defined(HAVE_CONFIG_H)
#include <config_ac.h>
#endif

#include "libxrdp.h"
#include "ms-rdpemt.h"
#include "ms-rdpeudp.h"
#include "string_calls.h"
#include "xrdp_rdpemt.h"
#include "xrdp_rdpeudp_conn.h"

/* TLS adds at most this to a record: a 5 byte header, and with
 * AES-CBC and SHA-384, a 16 byte IV, a 48 byte MAC and 16 bytes of
 * padding */
#define TLS_RECORD_OVERHEAD 128
#define TLS_RECORD_HEADER 5

/* Largest tunnel PDU: a 255 byte header and a 65535 byte payload */
#define MAX_TUNNEL_PDU (255 + 65535)

/* See "Backpressure" above. The queue target is about two full send
 * windows, so the link stays busy */
#define RDPEUDP_QUEUE_TARGET (512 * 1024)
#define BACKLOG_ALLOWANCE (1024 * 1024)

/* Unsent output charged to an input source, oldest first */
struct source_charge
{
    struct source_charge *next;
    enum xrdp_source source;
    int bytes;
};

struct xrdp_rdpemt
{
    enum xrdp_rdpemt_state state;
    int sck;
    struct rdpeudp_conn *conn;
    struct ssl_tls *tls;
    unsigned int request_id;
    char cookie[MULTITRANSPORT_COOKIE_LEN];
    char peer[MAX_PEER_ADDRSTRLEN + 8]; /* address:port */
    int tls_input; /* Ciphertext arrived since we last ran TLS */

    /* Ciphertext from TLS, not yet given to [MS-RDPEUDP]. It starts at
     * tls_out + tls_out_start */
    char *tls_out;
    int tls_out_start;
    int tls_out_len;
    int tls_out_size;

    /* Plaintext from TLS, not yet a whole tunnel PDU */
    char *tunnel_in;
    int tunnel_in_len;

    /* Tunnel PDUs for TLS, packed up to one record */
    char *tunnel_out;
    int tunnel_out_len;
    int max_fragment;

    void (*tunnel_data)(void *user, const char *data, int len);
    void *user;

    struct source_info *si;
    struct source_charge *charges;
    struct source_charge *charges_tail;
    int charged;
};

/*****************************************************************************/
int
xrdp_rdpemt_parse_header(const char *data, int len, struct rdpemt_header *h)
{
    const unsigned char *p = (const unsigned char *)data;

    if (len < RDPTUNNEL_HEADER_SIZE)
    {
        return 0;
    }
    h->action = p[0] & 0x0f;
    h->flags = p[0] >> 4;
    h->payload_length = p[1] | (p[2] << 8);
    h->header_length = p[3];
    if (h->header_length < RDPTUNNEL_HEADER_SIZE)
    {
        return -1;
    }
    return h->header_length + h->payload_length;
}

/*****************************************************************************/
/* Compares without leaking where the first difference is */
static int
secrets_differ(const char *a, const char *b, int len)
{
    int diff = 0;
    int i;

    for (i = 0; i < len; ++i)
    {
        diff |= a[i] ^ b[i];
    }
    return diff != 0;
}

/*****************************************************************************/
static void
close_connection(struct xrdp_rdpemt *self, const char *reason)
{
    if (self->state != RDPEMT_CLOSED)
    {
        self->state = RDPEMT_CLOSED;
        if (self->conn != NULL)
        {
            rdpeudp_conn_close(self->conn, reason);
        }
    }
}

/*****************************************************************************/
/* Moves ciphertext from TLS into Source Packets, a record in each, while
 * the [MS-RDPEUDP] queue is below its target */
static void
flush_tls(struct xrdp_rdpemt *self)
{
    int len;
    int record;
    const unsigned char *p;

    while (1)
    {
        if (self->tls_out_start > 0)
        {
            g_memmove(self->tls_out, self->tls_out + self->tls_out_start,
                      self->tls_out_len);
            self->tls_out_start = 0;
        }
        if (self->tls_out_size - self->tls_out_len < 4096)
        {
            int size = self->tls_out_size * 2 + 4096;
            char *buf = (char *)g_malloc(size, 0);
            if (buf == NULL)
            {
                close_connection(self, "out of memory");
                return;
            }
            if (self->tls_out_len > 0)
            {
                g_memcpy(buf, self->tls_out, self->tls_out_len);
            }
            g_free(self->tls_out);
            self->tls_out = buf;
            self->tls_out_size = size;
        }
        len = ssl_tls_mem_get(self->tls, self->tls_out + self->tls_out_len,
                              self->tls_out_size - self->tls_out_len);
        if (len <= 0)
        {
            break;
        }
        self->tls_out_len += len;
    }

    while (self->tls_out_len >= TLS_RECORD_HEADER &&
            rdpeudp_conn_get_send_queue_bytes(self->conn) <
            RDPEUDP_QUEUE_TARGET)
    {
        p = (const unsigned char *)self->tls_out + self->tls_out_start;
        record = TLS_RECORD_HEADER + ((p[3] << 8) | p[4]);
        if (record > self->tls_out_len)
        {
            break; /* OpenSSL writes whole records, so this won't happen */
        }
        if (rdpeudp_conn_send(self->conn, (const char *)p, record,
                              g_get_elapsed_ms()) != 0)
        {
            close_connection(self, "the [MS-RDPEUDP] connection failed");
            return;
        }
        self->tls_out_start += record;
        self->tls_out_len -= record;
    }
    if (self->tls_out_len == 0)
    {
        self->tls_out_start = 0;
    }
}

/*****************************************************************************/
/* Output not yet given to the [MS-RDPEUDP] socket */
static int
get_backlog(const struct xrdp_rdpemt *self)
{
    return self->tunnel_out_len + self->tls_out_len +
           (int)rdpeudp_conn_get_send_queue_bytes(self->conn);
}

/*****************************************************************************/
/* Charges the part of a PDU just queued which is beyond the allowance to
 * the input being processed */
static void
charge_source(struct xrdp_rdpemt *self, int len)
{
    enum xrdp_source source;
    int over;
    struct source_charge *c;

    if (self->si == NULL)
    {
        return;
    }
    source = self->si->cur_source;
    if (source == XRDP_SOURCE_NONE || source == XRDP_SOURCE_CLIENT)
    {
        /* Replies to the client never hold back reading from it */
        return;
    }
    over = get_backlog(self) - BACKLOG_ALLOWANCE - self->charged;
    if (over <= 0)
    {
        return;
    }
    if (over > len)
    {
        over = len;
    }

    c = self->charges_tail;
    if (c == NULL || c->source != source)
    {
        c = g_new0(struct source_charge, 1);
        if (c == NULL)
        {
            return;
        }
        c->source = source;
        if (self->charges_tail == NULL)
        {
            self->charges = c;
        }
        else
        {
            self->charges_tail->next = c;
        }
        self->charges_tail = c;
    }
    c->bytes += over;
    self->si->source[source] += over;
    self->charged += over;
}

/*****************************************************************************/
/* Releases charges, oldest first, as the backlog drains to the
 * allowance. With all set, releases them all */
static void
discharge_sources(struct xrdp_rdpemt *self, int all)
{
    int keep = 0;

    if (!all && self->state != RDPEMT_CLOSED)
    {
        keep = get_backlog(self) - BACKLOG_ALLOWANCE;
        keep = (keep < 0) ? 0 : keep;
    }
    while (self->charged > keep && self->charges != NULL)
    {
        struct source_charge *c = self->charges;
        int d = MIN(c->bytes, self->charged - keep);

        c->bytes -= d;
        self->charged -= d;
        self->si->source[c->source] -= d;
        if (c->bytes == 0)
        {
            self->charges = c->next;
            if (self->charges == NULL)
            {
                self->charges_tail = NULL;
            }
            g_free(c);
        }
    }
}

/*****************************************************************************/
/* Writes plaintext to TLS, a record of at most max_fragment bytes at a
 * time, so each record fits in one Source Packet */
static int
tls_write(struct xrdp_rdpemt *self, const char *data, int len)
{
    int chunk;

    while (len > 0)
    {
        chunk = MIN(len, self->max_fragment);
        if (ssl_tls_mem_write(self->tls, data, chunk) != 0)
        {
            return 1;
        }
        data += chunk;
        len -= chunk;
    }
    return 0;
}

/*****************************************************************************/
/* Writes a tunnel PDU in records of its own. The packed PDUs in
 * tunnel_out must have been written first */
static void
send_tunnel_pdu(struct xrdp_rdpemt *self, int action, const char *payload,
                int payload_len)
{
    char *p = self->tunnel_out;
    int first = MIN(payload_len, self->max_fragment - RDPTUNNEL_HEADER_SIZE);

    /* The header shares a record with the start of the payload */
    p[0] = (char)action; /* Flags are zero */
    p[1] = (char)(payload_len & 0xff);
    p[2] = (char)((payload_len >> 8) & 0xff);
    p[3] = RDPTUNNEL_HEADER_SIZE;
    g_memcpy(p + RDPTUNNEL_HEADER_SIZE, payload, first);
    if (tls_write(self, p, RDPTUNNEL_HEADER_SIZE + first) != 0 ||
            tls_write(self, payload + first, payload_len - first) != 0)
    {
        close_connection(self, "TLS write failed");
    }
}

/*****************************************************************************/
static void
process_create_request(struct xrdp_rdpemt *self, const char *payload,
                       int len)
{
    struct stream ls = {0};
    struct stream *s = &ls;
    unsigned int request_id;
    const char *cookie;
    char response[RDPTUNNEL_CREATERESPONSE_SIZE] = {0}; /* S_OK */

    if (len < RDPTUNNEL_CREATEREQUEST_SIZE)
    {
        close_connection(self, "short Tunnel Create Request");
        return;
    }
    s->data = (char *)payload;
    s->p = s->data;
    s->end = s->data + len;
    in_uint32_le(s, request_id);
    in_uint8s(s, 4); /* Reserved */
    cookie = s->p;

    /* Windows closes the connection on a mismatch ([MS-RDPEMT] <3>) */
    if (request_id != self->request_id ||
            secrets_differ(cookie, self->cookie, MULTITRANSPORT_COOKIE_LEN))
    {
        LOG(LOG_LEVEL_WARNING, "[MS-RDPEMT] Tunnel Create Request from %s "
            "doesn't match our Initiate Multitransport Request",
            self->peer);
        close_connection(self, "wrong request ID or security cookie");
        return;
    }

    send_tunnel_pdu(self, RDPTUNNEL_ACTION_CREATERESPONSE, response,
                    sizeof(response));
    if (self->state != RDPEMT_CLOSED)
    {
        self->state = RDPEMT_TUNNEL_OPEN;
        LOG(LOG_LEVEL_INFO, "[MS-RDPEMT] tunnel open to %s: the UDP side "
            "channel is ready", self->peer);
    }
}

/*****************************************************************************/
static void
process_tunnel_pdu(struct xrdp_rdpemt *self, const struct rdpemt_header *h,
                   const char *pdu)
{
    const char *payload = pdu + h->header_length;

    switch (self->state)
    {
        case RDPEMT_WAIT_CREATE_REQUEST:
            if (h->action != RDPTUNNEL_ACTION_CREATEREQUEST)
            {
                close_connection(self, "no Tunnel Create Request");
                return;
            }
            process_create_request(self, payload, h->payload_length);
            break;

        case RDPEMT_TUNNEL_OPEN:
            if (h->action == RDPTUNNEL_ACTION_DATA)
            {
                /* Subheaders carry network autodetection, which we
                 * don't use. HeaderLength skips them */
                if (self->tunnel_data != NULL && h->payload_length > 0)
                {
                    self->tunnel_data(self->user, payload, h->payload_length);
                }
            }
            else
            {
                LOG(LOG_LEVEL_WARNING, "[MS-RDPEMT] ignoring a tunnel PDU "
                    "with action %d", h->action);
            }
            break;

        default:
            break;
    }
}

/*****************************************************************************/
/* Splits plaintext into tunnel PDUs */
static void
process_plaintext(struct xrdp_rdpemt *self)
{
    struct rdpemt_header h;
    int pdu_len;
    int used = 0;

    while (self->state != RDPEMT_CLOSED)
    {
        pdu_len = xrdp_rdpemt_parse_header(self->tunnel_in + used,
                                           self->tunnel_in_len - used, &h);
        if (pdu_len < 0)
        {
            close_connection(self, "invalid tunnel PDU header");
            return;
        }
        if (pdu_len == 0 || pdu_len > self->tunnel_in_len - used)
        {
            break;
        }
        process_tunnel_pdu(self, &h, self->tunnel_in + used);
        used += pdu_len;
    }
    self->tunnel_in_len -= used;
    g_memmove(self->tunnel_in, self->tunnel_in + used, self->tunnel_in_len);
}

/*****************************************************************************/
/* Runs TLS on what has arrived */
static void
process_tls(struct xrdp_rdpemt *self)
{
    int status;
    int len;

    self->tls_input = 0;

    if (self->state == RDPEMT_TLS_HANDSHAKE)
    {
        status = ssl_tls_mem_handshake(self->tls);
        flush_tls(self);
        if (status < 0)
        {
            close_connection(self, "TLS handshake failed");
            return;
        }
        if (status > 0)
        {
            return;
        }
        LOG(LOG_LEVEL_INFO, "TLS over UDP with %s: %s, %s", self->peer,
            ssl_get_version(self->tls), ssl_get_cipher_name(self->tls));
        self->state = RDPEMT_WAIT_CREATE_REQUEST;
    }

    while (self->state != RDPEMT_CLOSED)
    {
        len = ssl_tls_mem_read(self->tls, self->tunnel_in + self->tunnel_in_len,
                               MAX_TUNNEL_PDU - self->tunnel_in_len);
        if (len < 0)
        {
            close_connection(self, "TLS closed or failed");
            break;
        }
        if (len == 0)
        {
            break;
        }
        self->tunnel_in_len += len;
        process_plaintext(self);
        if (self->tunnel_in_len == MAX_TUNNEL_PDU)
        {
            close_connection(self, "tunnel PDU too long"); /* Can't happen */
        }
    }
    if (self->state != RDPEMT_CLOSED)
    {
        flush_tls(self);
    }
}

/*****************************************************************************/
static void
conn_send_datagram(void *user, const char *data, int len)
{
    struct xrdp_rdpemt *self = (struct xrdp_rdpemt *)user;

    /* A datagram the socket can't take is lost, and RDPEUDP recovers */
    if (g_sck_send(self->sck, data, len, 0) != len)
    {
        LOG_DEVEL(LOG_LEVEL_DEBUG, "Couldn't send a %d byte datagram", len);
    }
}

/*****************************************************************************/
static void
conn_recv_data(void *user, const char *data, int len)
{
    struct xrdp_rdpemt *self = (struct xrdp_rdpemt *)user;

    /* TLS runs once the datagrams in hand are processed */
    if (self->state != RDPEMT_CLOSED)
    {
        if (ssl_tls_mem_put(self->tls, data, len) != 0)
        {
            close_connection(self, "out of memory");
            return;
        }
        self->tls_input = 1;
    }
}

/*****************************************************************************/
static void
conn_state_changed(void *user, enum rdpeudp_conn_state state)
{
    struct xrdp_rdpemt *self = (struct xrdp_rdpemt *)user;

    if (state == RDPEUDP_CLOSED)
    {
        self->state = RDPEMT_CLOSED;
    }
}

/*****************************************************************************/
struct xrdp_rdpemt *
xrdp_rdpemt_create(int sck, const struct rdpeudp_syn *syn,
                   const struct xrdp_rdpemt_params *params)
{
    static const struct rdpeudp_conn_callbacks callbacks =
    {
        conn_send_datagram, conn_recv_data, conn_state_changed
    };
    struct xrdp_rdpemt *self;
    unsigned short port = 0;
    unsigned int isn;
    int max_fragment;
    char ip[MAX_PEER_ADDRSTRLEN];

    self = g_new0(struct xrdp_rdpemt, 1);
    if (self == NULL)
    {
        return NULL;
    }
    self->sck = sck;
    self->state = RDPEMT_TLS_HANDSHAKE;
    self->request_id = params->request_id;
    g_memcpy(self->cookie, params->cookie, MULTITRANSPORT_COOKIE_LEN);
    self->tunnel_data = params->tunnel_data;
    self->user = params->user;
    self->si = params->si;
    g_sck_get_peer_ip_address(sck, ip, sizeof(ip), &port);
    g_snprintf(self->peer, sizeof(self->peer), "%s:%u", ip, port);
    self->tunnel_in = (char *)g_malloc(MAX_TUNNEL_PDU, 0);
    self->tls = ssl_tls_mem_create(params->key_file, params->cert_file);
    if (self->tunnel_in == NULL || self->tls == NULL)
    {
        xrdp_rdpemt_delete(self, NULL);
        return NULL;
    }

    g_random((char *)&isn, sizeof(isn));
    self->conn = rdpeudp_conn_accept(syn, isn, g_get_elapsed_ms(),
                                     &callbacks, self);
    if (self->conn == NULL)
    {
        self->sck = -1; /* Not ours: the caller closes it */
        xrdp_rdpemt_delete(self, NULL);
        return NULL;
    }

    /* Keep each TLS record within one Source Packet */
    max_fragment = (int)rdpeudp_conn_get_max_payload(self->conn) -
                   TLS_RECORD_OVERHEAD;
    self->max_fragment = max_fragment;
    self->tunnel_out = (char *)g_malloc(max_fragment, 0);
    if (self->tunnel_out == NULL ||
            ssl_tls_mem_accept(self->tls, params->ssl_protocols,
                               params->tls_ciphers, max_fragment) != 0)
    {
        self->sck = -1;
        xrdp_rdpemt_delete(self, NULL);
        return NULL;
    }
    return self;
}

/*****************************************************************************/
void
xrdp_rdpemt_delete(struct xrdp_rdpemt *self, const char *reason)
{
    if (self == NULL)
    {
        return;
    }
    discharge_sources(self, 1);
    if (self->conn != NULL)
    {
        if (reason != NULL)
        {
            rdpeudp_conn_close(self->conn, reason);
        }
        rdpeudp_conn_delete(self->conn);
    }
    ssl_tls_delete(self->tls);
    if (self->sck >= 0)
    {
        g_sck_close(self->sck);
    }
    g_free(self->tls_out);
    g_free(self->tunnel_in);
    g_free(self->tunnel_out);
    g_free(self);
}

/*****************************************************************************/
void
xrdp_rdpemt_get_wait_objs(struct xrdp_rdpemt *self, tbus *objs, int *count,
                          int *timeout)
{
    int wait;

    xrdp_rdpemt_flush(self);
    objs[(*count)++] = self->sck;
    wait = rdpeudp_conn_get_timeout(self->conn, g_get_elapsed_ms());
    if (wait >= 0 && (*timeout < 0 || wait < *timeout))
    {
        *timeout = wait;
    }
}

/*****************************************************************************/
void
xrdp_rdpemt_check_wait_objs(struct xrdp_rdpemt *self)
{
    char data[2048];
    int len;
    int i;

    /* Bound the work per call, so TCP isn't starved */
    for (i = 0; i < 64 && self->state != RDPEMT_CLOSED &&
            g_sck_can_recv(self->sck, 0); ++i)
    {
        len = g_sck_recv(self->sck, data, sizeof(data), 0);
        if (len <= 0)
        {
            /* A connected UDP socket reports ICMP errors, such as port
             * unreachable. The keepalive timer decides when to give up */
            break;
        }
        rdpeudp_conn_recv(self->conn, data, len, g_get_elapsed_ms());
    }
    if (self->tls_input && self->state != RDPEMT_CLOSED)
    {
        process_tls(self);
    }
    rdpeudp_conn_check_timers(self->conn, g_get_elapsed_ms());
    /* ACKs may have made room */
    if (self->state == RDPEMT_TUNNEL_OPEN)
    {
        flush_tls(self);
    }
    discharge_sources(self, 0);
}

/*****************************************************************************/
enum xrdp_rdpemt_state
xrdp_rdpemt_get_state(const struct xrdp_rdpemt *self)
{
    return self->state;
}

/*****************************************************************************/
/* Passes the packed tunnel PDUs to TLS */
static void
write_tunnel_out(struct xrdp_rdpemt *self)
{
    if (self->tunnel_out_len > 0)
    {
        if (tls_write(self, self->tunnel_out, self->tunnel_out_len) != 0)
        {
            close_connection(self, "TLS write failed");
        }
        self->tunnel_out_len = 0;
        /* So the backlog counts it */
        flush_tls(self);
    }
}

/*****************************************************************************/
int
xrdp_rdpemt_send_data(struct xrdp_rdpemt *self, const char *data, int len)
{
    int pdu_len = RDPTUNNEL_HEADER_SIZE + len;
    char *p;

    if (self->state != RDPEMT_TUNNEL_OPEN || len < 0 || len > 0xffff)
    {
        return 1;
    }
    if (self->tunnel_out_len + pdu_len > self->max_fragment)
    {
        write_tunnel_out(self);
    }
    if (pdu_len > self->max_fragment)
    {
        /* Too big to pack: it gets records of its own */
        send_tunnel_pdu(self, RDPTUNNEL_ACTION_DATA, data, len);
        flush_tls(self);
    }
    else
    {
        p = self->tunnel_out + self->tunnel_out_len;
        p[0] = RDPTUNNEL_ACTION_DATA; /* Flags are zero */
        p[1] = (char)(len & 0xff);
        p[2] = (char)((len >> 8) & 0xff);
        p[3] = RDPTUNNEL_HEADER_SIZE;
        g_memcpy(p + RDPTUNNEL_HEADER_SIZE, data, len);
        self->tunnel_out_len += pdu_len;
    }
    if (self->state != RDPEMT_TUNNEL_OPEN)
    {
        return 1;
    }
    charge_source(self, pdu_len);
    return 0;
}

/*****************************************************************************/
void
xrdp_rdpemt_flush(struct xrdp_rdpemt *self)
{
    if (self->state == RDPEMT_TUNNEL_OPEN)
    {
        write_tunnel_out(self);
        if (self->state == RDPEMT_TUNNEL_OPEN)
        {
            flush_tls(self);
        }
    }
}

/*****************************************************************************/
int
xrdp_rdpemt_get_backlog(const struct xrdp_rdpemt *self)
{
    return get_backlog(self);
}
