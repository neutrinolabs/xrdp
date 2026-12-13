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
 * A multitransport connection stacks three layers on a UDP socket:
 * the [MS-RDPEUDP] reliable transport, TLS (the client is the TLS
 * client), and the [MS-RDPEMT] tunnel. The client opens the tunnel with
 * a Tunnel Create Request carrying the request ID and security cookie
 * of our Initiate Multitransport Request, which authenticates it.
 */

#if !defined(XRDP_RDPEMT_H)
#define XRDP_RDPEMT_H

#include "arch.h"

struct rdpeudp_syn;
struct source_info;
struct xrdp_rdpemt;

enum xrdp_rdpemt_state
{
    RDPEMT_TLS_HANDSHAKE,
    RDPEMT_WAIT_CREATE_REQUEST, /* TLS is up, the tunnel isn't */
    RDPEMT_TUNNEL_OPEN,
    RDPEMT_CLOSED
};

struct xrdp_rdpemt_params
{
    /* TLS settings, as for the main connection. The strings must stay
     * valid while the connection exists */
    const char *key_file;
    const char *cert_file;
    long ssl_protocols;
    const char *tls_ciphers;
    /* From our Initiate Multitransport Request PDU */
    unsigned int request_id;
    const char *cookie; /* MULTITRANSPORT_COOKIE_LEN bytes */
    /* Receives the HigherLayerData of each Tunnel Data PDU */
    void (*tunnel_data)(void *user, const char *data, int len);
    void *user;
    /* Optional. Output beyond the backlog allowance is charged to
     * si->cur_source (see struct source_info in trans.h) */
    struct source_info *si;
};

/* A parsed RDP_TUNNEL_HEADER */
struct rdpemt_header
{
    int action;
    int flags;
    int payload_length;
    int header_length;
};

/**
 * Accepts a client's [MS-RDPEUDP] connection
 *
 * @param sck UDP socket connected to the client. Owned by the
 *            connection if this succeeds
 * @param syn The client's SYN
 * @return The connection, or NULL
 */
struct xrdp_rdpemt *
xrdp_rdpemt_create(int sck, const struct rdpeudp_syn *syn,
                   const struct xrdp_rdpemt_params *params);

/**
 * Closes the socket and frees the connection
 *
 * @param reason Logged, if the connection wasn't closed already
 */
void
xrdp_rdpemt_delete(struct xrdp_rdpemt *self, const char *reason);

/**
 * Adds the socket to a wait list, and shortens *timeout to the next
 * timer
 */
void
xrdp_rdpemt_get_wait_objs(struct xrdp_rdpemt *self, tbus *objs, int *count,
                          int *timeout);

/**
 * Processes datagrams and timers
 */
void
xrdp_rdpemt_check_wait_objs(struct xrdp_rdpemt *self);

enum xrdp_rdpemt_state
xrdp_rdpemt_get_state(const struct xrdp_rdpemt *self);

/**
 * Queues a Tunnel Data PDU. Small PDUs are packed together into TLS
 * records, so call xrdp_rdpemt_flush() before waiting for events
 *
 * @return 0 for success, non-zero if the tunnel isn't open
 */
int
xrdp_rdpemt_send_data(struct xrdp_rdpemt *self, const char *data, int len);

/**
 * Sends what xrdp_rdpemt_send_data() has queued
 */
void
xrdp_rdpemt_flush(struct xrdp_rdpemt *self);

/**
 * @return bytes of output not yet given to the socket
 */
int
xrdp_rdpemt_get_backlog(const struct xrdp_rdpemt *self);

/**
 * Parses an RDP_TUNNEL_HEADER at the start of data
 *
 * @return the length of the whole PDU, 0 if more data is needed to
 *         tell, or -1 if the header is invalid
 */
int
xrdp_rdpemt_parse_header(const char *data, int len, struct rdpemt_header *h);

#endif
