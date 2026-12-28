/**
 * xrdp: A Remote Desktop Protocol server.
 *
 * [MS-RDPEUDP] reliable transport (versions 1 and 2), server side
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
 * This is a pure state machine: it does no I/O and reads no clocks.
 * The caller passes in received datagrams and the current time, and the
 * connection sends datagrams and delivers data through callbacks. This
 * keeps it testable without sockets.
 */

#if !defined(XRDP_RDPEUDP_CONN_H)
#define XRDP_RDPEUDP_CONN_H

struct rdpeudp_syn;
struct rdpeudp_conn;

enum rdpeudp_conn_state
{
    RDPEUDP_SYN_RECEIVED, /* SYN+ACK sent, waiting for the client's ACK */
    RDPEUDP_ESTABLISHED,
    RDPEUDP_CLOSED
};

struct rdpeudp_conn_callbacks
{
    /* Sends a datagram to the client */
    void (*send_datagram)(void *user, const char *data, int len);
    /* Delivers in-order data from the client's byte stream */
    void (*recv_data)(void *user, const char *data, int len);
    /* Reports a state change (to ESTABLISHED or CLOSED) */
    void (*state_changed)(void *user, enum rdpeudp_conn_state state);
};

/**
 * Accepts a client SYN and sends the SYN+ACK
 *
 * @param syn The parsed client SYN
 * @param isn Our initial sequence number (random)
 * @param now_ms Current time in milliseconds (wrapping counter)
 * @param cb Callbacks
 * @param user Passed to the callbacks
 * @return the connection, or NULL if the SYN is not acceptable
 */
struct rdpeudp_conn *
rdpeudp_conn_accept(const struct rdpeudp_syn *syn, unsigned int isn,
                    unsigned int now_ms,
                    const struct rdpeudp_conn_callbacks *cb, void *user);

void
rdpeudp_conn_delete(struct rdpeudp_conn *self);

/**
 * Processes a datagram from the client
 */
void
rdpeudp_conn_recv(struct rdpeudp_conn *self, const char *data, int len,
                  unsigned int now_ms);

/**
 * Queues data for the client's byte stream
 *
 * Each call starts a new Source Packet, and data no longer than
 * rdpeudp_conn_get_max_payload() goes in exactly one.
 *
 * @return 0 for success, non-zero if the connection is closed or the
 *         queue is full
 */
int
rdpeudp_conn_send(struct rdpeudp_conn *self, const char *data, int len,
                  unsigned int now_ms);

/**
 * Runs any timers which have expired
 */
void
rdpeudp_conn_check_timers(struct rdpeudp_conn *self, unsigned int now_ms);

/**
 * Returns milliseconds until the next timer, or -1 if none is running
 */
int
rdpeudp_conn_get_timeout(const struct rdpeudp_conn *self,
                         unsigned int now_ms);

enum rdpeudp_conn_state
rdpeudp_conn_get_state(const struct rdpeudp_conn *self);

/**
 * Negotiated [MS-RDPEUDP] protocol version
 */
unsigned int
rdpeudp_conn_get_version(const struct rdpeudp_conn *self);

/**
 * Bytes queued but not yet sent, for flow control by the caller
 */
unsigned int
rdpeudp_conn_get_send_queue_bytes(const struct rdpeudp_conn *self);

/**
 * Largest payload in one of our Source Packets
 */
unsigned int
rdpeudp_conn_get_max_payload(const struct rdpeudp_conn *self);

/**
 * Closes the connection. No more datagrams are sent or processed
 */
void
rdpeudp_conn_close(struct rdpeudp_conn *self, const char *reason);

#endif
