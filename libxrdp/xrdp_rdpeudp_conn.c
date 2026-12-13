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
 * Notes on the parts of [MS-RDPEUDP] which are open to interpretation
 * -------------------------------------------------------------------
 * - ACK vectors. 2.2.2.6 says a vector covers the Source Packets after
 *   the sender's last snResetSeqNum, but not in which order, and 2.2.2.7.1
 *   doesn't say how a run length maps to a count. mstsc, with packets lost
 *   and reordered, lists the packets from snSourceAck downwards, newest
 *   first, and an element with run length n stands for n + 1 packets. Its
 *   snSourceAck is the packet it received last, which isn't always the
 *   highest (3.1.5.1.2 says the highest). We decode vectors that way, and
 *   only treat the packets they mark received as acknowledged. We encode
 *   ours the same way, from the highest packet we've received.
 * - First Source sequence number. 3.1.5.1.4 says it is the Initial
 *   Sequence Number plus one, other sections say it equals the ISN. We
 *   send ISN + 1, and accept either from the client.
 * - Flow control. 3.1.1.7 lets the sender run uReceiveWindowSize packets
 *   past CumAcked. mstsc's SYN says 64 (its receive buffer, 3.1.5.1.1),
 *   but its ACKs say 1024 less the packets it holds that the layer above
 *   hasn't read yet. Running to that window stalls mstsc for good: given
 *   a burst at LAN speed, the layer above its stream stops reading while
 *   hundreds of acked packets wait unread, and with no more data from us
 *   (GFX waits for frame acks) nothing restarts it. So we also keep the
 *   packets in flight plus those the client hasn't read (the drop from
 *   the largest window it has shown) within the buffer its SYN gave.
 *   mstsc sends no ACK when it reads, so when that closes the window with
 *   nothing in flight we probe with one packet, as TCP does.
 * - Retransmits and congestion control are implementation-defined
 *   (3.1.1.5, 3.1.1.8). We use NewReno-style congestion control in
 *   packets, fast retransmit after three later packets are acked
 *   (3.1.1.4.1), and the retransmit timer of 3.1.6.1 with doubling. GFX
 *   sends short bursts, which rarely have three packets after a loss, so
 *   we also use RACK and tail loss probes (RFC 8985).
 */

#if defined(HAVE_CONFIG_H)
#include <config_ac.h>
#endif

#include "libxrdp.h"
#include "ms-rdpeudp.h"
#include "xrdp_rdpeudp_conn.h"

/* Largest datagram we handle */
#define MAX_DATAGRAM 2048

/* Datagrams we buffer out of order, and advertise as our window */
#define RECV_WINDOW 64

/* Most Source Packets we have in flight */
#define SEND_RING 256

/* Bytes the caller may queue before rdpeudp_conn_send() fails */
#define MAX_SEND_QUEUE (8 * 1024 * 1024)

/* Our ACK vector covers at most a run of received packets before the
 * window (one element), and the window itself */
#define MAX_ACK_VECTOR_ELEMENTS (RECV_WINDOW + 1)
/* uAckVectorSize, elements, padding to a DWORD */
#define MAX_ACK_VECTOR_HEADER ((2 + MAX_ACK_VECTOR_ELEMENTS + 3) & ~3)

/* Space we reserve in a datagram for our headers */
#define DATA_OVERHEAD (RDPUDP_FEC_HEADER_SIZE + MAX_ACK_VECTOR_HEADER + \
                       4 /* RDPUDP_ACK_OF_ACKVECTOR_HEADER */ + \
                       8 /* RDPUDP_SOURCE_PAYLOAD_HEADER */)

/* ACK Vector Element states (2.2.1.1) */
#define DATAGRAM_RECEIVED 0
#define DATAGRAM_NOT_YET_RECEIVED 3
#define MAX_RUN_LENGTH 0x3f

/* Timers and limits. Windows values are from the Appendix A notes */
#define SYNACK_RETRY_MS 800 /* <8> */
#define SYNACK_RETRIES 3 /* <8> */
#define MAX_RETRANSMITS 5 /* <9> */
#define MAX_RTO_MS 120000 /* <10> */
#define INITIAL_RTO_MS 1000
#define KEEPALIVE_MS 16000 /* <5>: four per 65 seconds */
#define IDLE_TIMEOUT_MS 65000 /* 3.1.1.9 */
#define ACK_EVERY 2 /* <4>: an ACK for every two Source Packets */
#define LOSS_THRESHOLD 3 /* 3.1.1.4.1 */
#define PROBE_MIN_MS 20 /* Window probes, doubling up to KEEPALIVE_MS */
#define INITIAL_CWND 10
#define MIN_CWND 2

struct out_pkt
{
    int in_use;
    int acked;
    int needs_retransmit;
    int fast_retransmitted; /* Only fast retransmit once per packet */
    int transmissions;
    int timeouts; /* Retransmit timer expiries, which back off */
    unsigned int seq;
    unsigned int sent_ms; /* Last transmission */
    int len;
    char data[RDPUDP_MAX_MTU];
};

/* Data waiting for room in the windows: one future Source Packet */
struct queued_pkt
{
    struct queued_pkt *next;
    unsigned int len;
    char data[1]; /* len bytes */
};

struct in_pkt
{
    int present;
    int len;
    char data[MAX_DATAGRAM];
};

struct rdpeudp_conn
{
    enum rdpeudp_conn_state state;
    struct rdpeudp_conn_callbacks cb;
    void *user;
    unsigned int version;
    unsigned int mtu_up; /* Largest datagram from the client */
    unsigned int mtu_down; /* Largest datagram to the client */
    unsigned int peer_window; /* Client's receive window, in datagrams */
    unsigned int peer_buffer; /* Client's receive buffer, from its SYN */
    unsigned int peer_window_max; /* Largest window the client's ACKs show */

    /* Handshake */
    unsigned int client_isn;
    unsigned int synack_sent_ms;
    int synack_transmissions;
    int client_synex; /* Client sent RDPUDP_SYNDATAEX_PAYLOAD */

    /* Sending */
    unsigned int snd_isn;
    unsigned int snd_una; /* All Source Packets up to this are acked */
    unsigned int snd_nxt; /* Next new Source sequence number */
    unsigned int coded_nxt; /* Next Coded sequence number */
    unsigned int aoa_sent; /* Last snResetSeqNum we sent */
    struct out_pkt *ring; /* SEND_RING slots, indexed by seq */
    struct queued_pkt *queue_head;
    struct queued_pkt *queue_tail;
    unsigned int queue_len; /* Bytes in the queue */

    /* Congestion control, in packets */
    unsigned int cwnd;
    unsigned int cwnd_acc; /* Acks counted towards growth in avoidance */
    unsigned int ssthresh;
    int in_recovery;
    unsigned int recovery_seq;
    int pending_cwr; /* Set CWR on the next Source Packet */
    int cwr_seq_valid;
    unsigned int cwr_seq;

    /* Round trip time */
    int have_rtt;
    unsigned int srtt_ms;
    unsigned int min_rtt_ms;
    unsigned int reo_wnd_mult; /* RACK reordering window, in min_rtt / 4 */
    unsigned int reo_wnd_persist; /* Recoveries before it shrinks again */

    /* Receiving */
    int recv_base_known;
    unsigned int recv_base; /* Next Source sequence number to deliver */
    unsigned int recv_highest; /* snSourceAck */
    unsigned int recv_reset; /* Client's latest snResetSeqNum */
    struct in_pkt *recv_buf; /* RECV_WINDOW slots, indexed by seq */
    unsigned int recv_buffered;
    int unacked_recv; /* Source Packets received since our last ACK */
    int delayed_ack_armed;
    unsigned int delayed_ack_due_ms;
    int rack_valid; /* RACK (RFC 8985): latest send of a packet acked */
    unsigned int rack_xmit_ms;
    unsigned int rack_seq; /* Which packet, for those sent the same ms */
    int tlp_sent; /* A tail loss probe is out, and nothing acked since */
    unsigned int progress_ms; /* Last new data sent or packet acked */
    int probe_armed; /* The client's window is closed: probe it */
    unsigned int probe_due_ms;
    unsigned int probe_interval_ms;
    int send_cn; /* Loss detected, waiting for the client's CWR */

    /* Activity */
    unsigned int last_send_ms;
    unsigned int last_recv_ms;

    /* Statistics */
    unsigned int stat_sent;
    unsigned int stat_retransmitted;
    unsigned int stat_received;
};

/*****************************************************************************/
/* Signed distance between wrapping 32-bit sequence numbers or times */
static int
seq_diff(unsigned int a, unsigned int b)
{
    return (int)(a - b);
}

/*****************************************************************************/
static unsigned int
umin(unsigned int a, unsigned int b)
{
    return (a < b) ? a : b;
}

/*****************************************************************************/
static unsigned int
umax(unsigned int a, unsigned int b)
{
    return (a > b) ? a : b;
}

/*****************************************************************************/
static unsigned int
clamp_mtu(unsigned int mtu)
{
    return umax(RDPUDP_MIN_MTU, umin(mtu, RDPUDP_MAX_MTU));
}

/*****************************************************************************/
static unsigned int
min_rto_ms(const struct rdpeudp_conn *self)
{
    /* 3.1.6.1 */
    return (self->version == RDPUDP_PROTOCOL_VERSION_1) ? 500 : 300;
}

/*****************************************************************************/
static unsigned int
delayed_ack_ms(const struct rdpeudp_conn *self)
{
    /* 3.1.6.3 */
    if (self->version == RDPUDP_PROTOCOL_VERSION_1 || !self->have_rtt)
    {
        return 200;
    }
    return umin(200, umax(50, self->srtt_ms / 2));
}

/*****************************************************************************/
/* Retransmit time-out for a packet whose timer has expired n times
 * (3.1.6.1) */
static unsigned int
rto_ms(const struct rdpeudp_conn *self, int timeouts)
{
    unsigned int rto;

    rto = self->have_rtt ? umax(min_rto_ms(self), 2 * self->srtt_ms) :
          INITIAL_RTO_MS;
    while (timeouts-- > 0 && rto < MAX_RTO_MS)
    {
        rto *= 2;
    }
    return umin(rto, MAX_RTO_MS);
}

/*****************************************************************************/
static void
add_rtt_sample(struct rdpeudp_conn *self, unsigned int sample_ms)
{
    if (!self->have_rtt)
    {
        self->srtt_ms = sample_ms;
        self->min_rtt_ms = sample_ms;
        self->have_rtt = 1;
    }
    else
    {
        self->srtt_ms = (7 * self->srtt_ms + sample_ms) / 8;
        self->min_rtt_ms = umin(self->min_rtt_ms, sample_ms);
    }
}

/*****************************************************************************/
/* Payload bytes in one of our Source Packets */
static unsigned int
max_payload(const struct rdpeudp_conn *self)
{
    return self->mtu_down - DATA_OVERHEAD;
}

/*****************************************************************************/
static unsigned int
in_flight(const struct rdpeudp_conn *self)
{
    return self->snd_nxt - self->snd_una - 1;
}

/*****************************************************************************/
static void
set_state(struct rdpeudp_conn *self, enum rdpeudp_conn_state state)
{
    if (self->state != state)
    {
        self->state = state;
        if (self->cb.state_changed != NULL)
        {
            self->cb.state_changed(self->user, state);
        }
    }
}

/*****************************************************************************/
void
rdpeudp_conn_close(struct rdpeudp_conn *self, const char *reason)
{
    if (self->state != RDPEUDP_CLOSED)
    {
        LOG(LOG_LEVEL_INFO, "[MS-RDPEUDP] connection closed: %s "
            "(sent %u, retransmitted %u, received %u datagrams)",
            reason, self->stat_sent, self->stat_retransmitted,
            self->stat_received);
        set_state(self, RDPEUDP_CLOSED);
    }
}

/*****************************************************************************/
static void
send_datagram(struct rdpeudp_conn *self, struct stream *s, unsigned int now)
{
    s_mark_end(s);
    self->cb.send_datagram(self->user, s->data, (int)(s->end - s->data));
    self->last_send_ms = now;
    ++self->stat_sent;
}

/*****************************************************************************/
/* Writes the SYN+ACK (3.1.5.1.3) */
static void
send_synack(struct rdpeudp_conn *self, unsigned int now)
{
    char data[RDPUDP_MAX_MTU];
    struct stream ls = {0};
    struct stream *s = &ls;
    int flags = RDPUDP_FLAG_SYN | RDPUDP_FLAG_ACK;
    unsigned int pad_to;

    s->data = data;
    s->p = data;
    s->size = sizeof(data);

    if (self->client_synex)
    {
        flags |= RDPUDP_FLAG_SYNEX;
    }

    /* RDPUDP_FEC_HEADER */
    out_uint32_be(s, self->client_isn); /* snSourceAck */
    out_uint16_be(s, RECV_WINDOW); /* uReceiveWindowSize */
    out_uint16_be(s, flags); /* uFlags */
    /* RDPUDP_SYNDATA_PAYLOAD */
    out_uint32_be(s, self->snd_isn); /* snInitialSequenceNumber */
    out_uint16_be(s, self->mtu_up); /* uUpStreamMtu */
    out_uint16_be(s, self->mtu_down); /* uDownStreamMtu */
    if (self->client_synex)
    {
        /* RDPUDP_SYNDATAEX_PAYLOAD */
        out_uint16_be(s, RDPUDP_VERSION_INFO_VALID); /* uSynExFlags */
        out_uint16_be(s, self->version); /* uUdpVer */
    }

    /* Zero padded to the smaller MTU (3.1.5.1.1) */
    pad_to = umin(self->mtu_up, self->mtu_down);
    out_uint8s(s, pad_to - (unsigned int)(s->p - s->data));

    send_datagram(self, s, now);
    self->synack_sent_ms = now;
    ++self->synack_transmissions;
}

/*****************************************************************************/
static int
recv_slot_present(const struct rdpeudp_conn *self, unsigned int seq)
{
    int d = seq_diff(seq, self->recv_base);
    if (d < 0)
    {
        return 1; /* Already delivered */
    }
    if (d >= RECV_WINDOW)
    {
        return 0;
    }
    return self->recv_buf[seq % RECV_WINDOW].present;
}

/*****************************************************************************/
/* Writes our RDPUDP_ACK_VECTOR_HEADER (2.2.2.7): from snSourceAck down to
 * the client's reset point, as far as the elements allow. See the notes
 * at the top */
static void
out_ack_vector(struct rdpeudp_conn *self, struct stream *s)
{
    unsigned char elements[MAX_ACK_VECTOR_ELEMENTS];
    unsigned int count = 0;
    unsigned int seq;
    unsigned int low;
    unsigned int i;

    low = self->recv_reset + 1;
    seq = self->recv_highest;
    while (seq_diff(seq, low) >= 0 && count < MAX_ACK_VECTOR_ELEMENTS)
    {
        int present = recv_slot_present(self, seq);
        unsigned int run = 1;

        while (run <= MAX_RUN_LENGTH &&
                seq_diff(seq - run, low) >= 0 &&
                recv_slot_present(self, seq - run) == present)
        {
            ++run;
        }
        elements[count++] = (unsigned char)
                            (((present ? DATAGRAM_RECEIVED :
                               DATAGRAM_NOT_YET_RECEIVED) << 6) | (run - 1));
        seq -= run;
    }

    out_uint16_be(s, count); /* uAckVectorSize */
    for (i = 0; i < count; ++i)
    {
        out_uint8(s, elements[i]);
    }
    /* Padding to a DWORD boundary */
    out_uint8s(s, (4 - ((2 + count) & 3)) & 3);
}

/*****************************************************************************/
/* Writes the start of a datagram: the FEC header, our ACK vector and an
 * ACK of ACKs if we have a new one */
static void
out_ack_headers(struct rdpeudp_conn *self, struct stream *s, int flags)
{
    int aoa = (self->snd_una != self->aoa_sent);
    unsigned int window = RECV_WINDOW - self->recv_buffered;

    flags |= RDPUDP_FLAG_ACK;
    if (self->send_cn)
    {
        flags |= RDPUDP_FLAG_CN;
    }
    if (aoa)
    {
        flags |= RDPUDP_FLAG_ACK_OF_ACKS;
    }

    /* RDPUDP_FEC_HEADER */
    out_uint32_be(s, self->recv_highest); /* snSourceAck */
    out_uint16_be(s, window); /* uReceiveWindowSize */
    out_uint16_be(s, flags); /* uFlags */
    out_ack_vector(self, s);
    if (aoa)
    {
        /* RDPUDP_ACK_OF_ACKVECTOR_HEADER */
        out_uint32_be(s, self->snd_una); /* snResetSeqNum */
        self->aoa_sent = self->snd_una;
    }

    /* Any datagram acknowledges what we've received */
    self->unacked_recv = 0;
    self->delayed_ack_armed = 0;
}

/*****************************************************************************/
/* Sends an ACK datagram (3.1.5.1.2) */
static void
send_ack(struct rdpeudp_conn *self, int delayed, unsigned int now)
{
    char data[MAX_DATAGRAM];
    struct stream ls = {0};
    struct stream *s = &ls;

    s->data = data;
    s->p = data;
    s->size = sizeof(data);
    out_ack_headers(self, s, delayed ? RDPUDP_FLAG_ACKDELAYED : 0);
    send_datagram(self, s, now);
}

/*****************************************************************************/
/* Sends, or resends, a Source Packet (3.1.5.1.4) */
static void
transmit(struct rdpeudp_conn *self, struct out_pkt *p, unsigned int now)
{
    char data[MAX_DATAGRAM];
    struct stream ls = {0};
    struct stream *s = &ls;
    int flags = RDPUDP_FLAG_DATA;

    s->data = data;
    s->p = data;
    s->size = sizeof(data);

    if (self->pending_cwr)
    {
        /* Tell the client we've reacted to congestion (3.1.1.8) */
        flags |= RDPUDP_FLAG_CWR;
        self->pending_cwr = 0;
        self->cwr_seq_valid = 1;
        self->cwr_seq = p->seq;
    }
    out_ack_headers(self, s, flags);
    /* RDPUDP_SOURCE_PAYLOAD_HEADER */
    out_uint32_be(s, self->coded_nxt); /* snCoded */
    out_uint32_be(s, p->seq); /* snSourceStart */
    out_uint8a(s, p->data, p->len);
    ++self->coded_nxt;

    if (p->transmissions > 0)
    {
        ++self->stat_retransmitted;
    }
    ++p->transmissions;
    p->sent_ms = now;
    p->needs_retransmit = 0;
    send_datagram(self, s, now);
}

/*****************************************************************************/
/* Source Packets the client's receive buffer can take on top of those in
 * flight. See the notes on flow control at the top */
static unsigned int
peer_room(const struct rdpeudp_conn *self)
{
    unsigned int unread = 0;

    if (self->peer_window_max > self->peer_window)
    {
        unread = self->peer_window_max - self->peer_window;
    }
    return self->peer_buffer > unread ? self->peer_buffer - unread : 0;
}

/*****************************************************************************/
/* Sends the first queued Source Packet */
static void
send_queued(struct rdpeudp_conn *self, unsigned int now)
{
    struct out_pkt *p = &self->ring[self->snd_nxt % SEND_RING];
    struct queued_pkt *q = self->queue_head;

    g_memset(p, 0, sizeof(*p) - sizeof(p->data));
    p->in_use = 1;
    p->seq = self->snd_nxt++;
    p->len = (int)q->len;
    g_memcpy(p->data, q->data, q->len);
    self->queue_len -= q->len;
    self->queue_head = q->next;
    if (self->queue_head == NULL)
    {
        self->queue_tail = NULL;
    }
    g_free(q);
    transmit(self, p, now);
    self->progress_ms = now;
}

/*****************************************************************************/
/* Sends what the windows allow: lost packets first, then new data */
static void
send_pending(struct rdpeudp_conn *self, unsigned int now)
{
    unsigned int seq;
    unsigned int limit;

    if (self->state != RDPEUDP_ESTABLISHED)
    {
        return;
    }

    for (seq = self->snd_una + 1; seq_diff(self->snd_nxt, seq) > 0; ++seq)
    {
        struct out_pkt *p = &self->ring[seq % SEND_RING];
        if (p->in_use && !p->acked && p->needs_retransmit)
        {
            transmit(self, p, now);
        }
    }

    /* Flow control (3.1.1.7) and congestion control (3.1.1.8) */
    limit = umin(umin(self->cwnd, self->peer_window), SEND_RING - 1);
    limit = umin(limit, peer_room(self));
    while (self->queue_head != NULL && in_flight(self) < limit)
    {
        send_queued(self, now);
        self->probe_interval_ms = PROBE_MIN_MS; /* The window is open */
    }

    /* With nothing in flight, no ACK will tell us when the window opens:
     * mstsc doesn't send one when it reads. So probe it, like TCP */
    if (self->queue_head != NULL && in_flight(self) == 0)
    {
        if (!self->probe_armed)
        {
            self->probe_armed = 1;
            self->probe_interval_ms = umax(self->probe_interval_ms,
                                           PROBE_MIN_MS);
            self->probe_due_ms = now + self->probe_interval_ms;
        }
    }
    else
    {
        self->probe_armed = 0;
    }
}

/*****************************************************************************/
/* A loss was detected. React once per round trip (3.1.1.8) */
static void
loss_event(struct rdpeudp_conn *self)
{
    if (!self->in_recovery)
    {
        self->ssthresh = umax(in_flight(self) / 2, MIN_CWND);
        self->cwnd = self->ssthresh;
        self->cwnd_acc = 0;
        self->in_recovery = 1;
        self->recovery_seq = self->snd_nxt - 1;
        self->pending_cwr = 1;
    }
}

/*****************************************************************************/
/* Whether p was last sent after the packet seq, sent at sent_ms */
static int
sent_after(const struct out_pkt *p, unsigned int sent_ms, unsigned int seq)
{
    int d = seq_diff(p->sent_ms, sent_ms);

    return d > 0 || (d == 0 && seq_diff(p->seq, seq) > 0);
}

/*****************************************************************************/
static void
on_packet_acked(struct rdpeudp_conn *self, struct out_pkt *p,
                int ack_delayed, unsigned int now)
{
    p->acked = 1;
    p->needs_retransmit = 0;
    if (p->transmissions > 1 && seq_diff(now, p->sent_ms) <
            (int)self->min_rtt_ms)
    {
        /* Too soon to be for the retransmission: it was reordered, not
         * lost. Widen the reordering window (RFC 8985 6.2) */
        self->reo_wnd_mult = umin(self->reo_wnd_mult + 1, 4);
        self->reo_wnd_persist = 16;
    }
    else if (!self->rack_valid || sent_after(p, self->rack_xmit_ms,
                                              self->rack_seq))
    {
        self->rack_xmit_ms = p->sent_ms;
        self->rack_seq = p->seq;
        self->rack_valid = 1;
    }
    self->tlp_sent = 0;
    self->progress_ms = now;

    /* Karn's algorithm: only time packets sent once */
    if (p->transmissions == 1 && !ack_delayed)
    {
        add_rtt_sample(self, now - p->sent_ms);
    }

    if (self->in_recovery)
    {
        return;
    }
    if (self->cwnd < self->ssthresh)
    {
        ++self->cwnd; /* Slow start */
    }
    else if (++self->cwnd_acc >= self->cwnd)
    {
        ++self->cwnd; /* Congestion avoidance */
        self->cwnd_acc = 0;
    }
}

/*****************************************************************************/
/* A round trip plus RACK's reordering window (RFC 8985 6.2) */
static unsigned int
reo_wnd_ms(const struct rdpeudp_conn *self)
{
    unsigned int reo;

    reo = umax(self->reo_wnd_mult, 1) * self->min_rtt_ms / 4;
    return self->srtt_ms + umax(umin(reo, self->srtt_ms), 1);
}

/*****************************************************************************/
/* Marks lost packets for retransmit. A packet is lost if three later
 * packets are acked (3.1.1.4.1), or, as in RACK (RFC 8985), if a packet
 * sent after it is acked and a round trip plus a reordering window has
 * passed since it was sent. RACK finds losses in short bursts too */
static void
detect_losses(struct rdpeudp_conn *self, unsigned int now)
{
    unsigned int seq;
    unsigned int acked_above = 0;

    for (seq = self->snd_nxt - 1; seq_diff(seq, self->snd_una) > 0; --seq)
    {
        struct out_pkt *p = &self->ring[seq % SEND_RING];
        if (!p->in_use || p->needs_retransmit)
        {
            continue;
        }
        if (p->acked)
        {
            ++acked_above;
        }
        else if (acked_above >= LOSS_THRESHOLD && !p->fast_retransmitted)
        {
            p->fast_retransmitted = 1;
            p->needs_retransmit = 1;
            loss_event(self);
        }
        else if (self->have_rtt && self->rack_valid &&
                 !sent_after(p, self->rack_xmit_ms, self->rack_seq) &&
                 p->seq != self->rack_seq &&
                 seq_diff(now, p->sent_ms + reo_wnd_ms(self)) >= 0)
        {
            p->needs_retransmit = 1;
            loss_event(self);
        }
    }
}

/*****************************************************************************/
/* When RACK will next declare a packet lost, if it is waiting to */
static int
next_rack_timer(const struct rdpeudp_conn *self, unsigned int *due)
{
    unsigned int seq;
    int have = 0;

    if (!self->have_rtt || !self->rack_valid)
    {
        return 0;
    }
    for (seq = self->snd_una + 1; seq_diff(self->snd_nxt, seq) > 0; ++seq)
    {
        const struct out_pkt *p = &self->ring[seq % SEND_RING];
        if (p->in_use && !p->acked && !p->needs_retransmit &&
                !sent_after(p, self->rack_xmit_ms, self->rack_seq) &&
                p->seq != self->rack_seq)
        {
            unsigned int t = p->sent_ms + reo_wnd_ms(self);
            if (!have || seq_diff(t, *due) < 0)
            {
                *due = t;
                have = 1;
            }
        }
    }
    return have;
}

/*****************************************************************************/
/* When to send a tail loss probe (RFC 8985 7.2): a burst's last packets
 * may be lost with nothing after them to show it, so after two round
 * trips with no progress, resend the last one and let its ACK show what's
 * missing. Sooner than the retransmit timer's minimum of 300 ms */
static int
next_tlp_timer(const struct rdpeudp_conn *self, unsigned int *due)
{
    unsigned int pto;

    if (!self->have_rtt || self->tlp_sent || in_flight(self) == 0)
    {
        return 0;
    }
    pto = umax(2 * self->srtt_ms, 10);
    if (in_flight(self) == 1)
    {
        pto += delayed_ack_ms(self); /* The client may delay its ACK */
    }
    if (pto >= min_rto_ms(self))
    {
        return 0; /* The retransmit timer will do */
    }
    *due = self->progress_ms + pto;
    return 1;
}

/*****************************************************************************/
static void
ack_seq(struct rdpeudp_conn *self, unsigned int seq, int ack_delayed,
        unsigned int now)
{
    if (seq_diff(seq, self->snd_una) > 0 && seq_diff(self->snd_nxt, seq) > 0)
    {
        struct out_pkt *p = &self->ring[seq % SEND_RING];
        if (p->in_use && p->seq == seq && !p->acked)
        {
            on_packet_acked(self, p, ack_delayed, now);
        }
    }
}

/*****************************************************************************/
/* Processes the client's acknowledgment of our Source Packets */
static void
process_ack(struct rdpeudp_conn *self, unsigned int source_ack,
            const unsigned char *vector, unsigned int vector_size,
            int flags, unsigned int now)
{
    int ack_delayed = (flags & RDPUDP_FLAG_ACKDELAYED) != 0;
    unsigned int total = 0;
    unsigned int seq;
    unsigned int i;

    /* Ignore acknowledgments outside what we've sent (5.1.1) */
    if (seq_diff(source_ack, self->snd_una) < 0 ||
            seq_diff(source_ack, self->snd_nxt) >= 0)
    {
        return;
    }

    for (i = 0; i < vector_size; ++i)
    {
        total += (vector[i] & MAX_RUN_LENGTH) + 1;
    }
    if (total > SEND_RING * 2)
    {
        return; /* Implausible */
    }

    /* Newest first, from snSourceAck down. See the notes at the top */
    seq = source_ack;
    for (i = 0; i < vector_size; ++i)
    {
        unsigned int run = (vector[i] & MAX_RUN_LENGTH) + 1;
        int state = vector[i] >> 6;
        for (; run > 0; --run, --seq)
        {
            if (state == DATAGRAM_RECEIVED)
            {
                ack_seq(self, seq, ack_delayed, now);
            }
        }
    }

    /* Advance the cumulative ACK point */
    while (seq_diff(self->snd_nxt, self->snd_una + 1) > 0)
    {
        struct out_pkt *p = &self->ring[(self->snd_una + 1) % SEND_RING];
        if (!p->in_use || !p->acked)
        {
            break;
        }
        p->in_use = 0;
        ++self->snd_una;
    }
    if (self->in_recovery && seq_diff(self->snd_una, self->recovery_seq) >= 0)
    {
        self->in_recovery = 0;
        if (self->reo_wnd_persist > 0 && --self->reo_wnd_persist == 0)
        {
            self->reo_wnd_mult = 1;
        }
    }

    detect_losses(self, now);

    /* Congestion Notification. Ignore it until the client has seen our
     * CWR (3.1.1.8) */
    if ((flags & RDPUDP_FLAG_CN) != 0 &&
            (!self->cwr_seq_valid || seq_diff(source_ack, self->cwr_seq) >= 0))
    {
        loss_event(self);
    }
}

/*****************************************************************************/
/* Processes a Source Packet from the client */
static void
process_data(struct rdpeudp_conn *self, unsigned int seq,
             const char *payload, int len, unsigned int now)
{
    struct in_pkt *slot;
    int d;
    int gap;
    unsigned int seq2;
    unsigned int above;

    if (!self->recv_base_known)
    {
        /* See the notes at the top of this file */
        if (seq == self->client_isn)
        {
            self->recv_base = seq;
            self->recv_highest = seq - 1;
            self->recv_reset = seq - 1;
        }
        self->recv_base_known = 1;
    }

    d = seq_diff(seq, self->recv_base);
    if (d >= RECV_WINDOW || len > MAX_DATAGRAM)
    {
        return; /* Outside our window: discard without an ACK (3.1.5.3.3) */
    }
    if (d < 0 || self->recv_buf[seq % RECV_WINDOW].present)
    {
        /* A duplicate. Our ACK may have been lost, so send one now */
        send_ack(self, 0, now);
        return;
    }

    slot = &self->recv_buf[seq % RECV_WINDOW];
    slot->present = 1;
    slot->len = len;
    g_memcpy(slot->data, payload, len);
    ++self->recv_buffered;
    if (seq_diff(seq, self->recv_highest) > 0)
    {
        self->recv_highest = seq;
    }

    /* Deliver what's now in order */
    while (self->recv_buf[self->recv_base % RECV_WINDOW].present)
    {
        slot = &self->recv_buf[self->recv_base % RECV_WINDOW];
        slot->present = 0;
        --self->recv_buffered;
        ++self->recv_base;
        if (slot->len > 0 && self->cb.recv_data != NULL)
        {
            self->cb.recv_data(self->user, slot->data, slot->len);
            if (self->state == RDPEUDP_CLOSED)
            {
                return;
            }
        }
    }

    /* A missing packet with three later packets received is lost
     * (3.1.1.4.1). Tell the client until it sends CWR (3.1.1.8) */
    gap = seq_diff(self->recv_highest, self->recv_base) >= 0;
    if (gap)
    {
        above = 0;
        for (seq2 = self->recv_base + 1;
                seq_diff(self->recv_highest, seq2) >= 0; ++seq2)
        {
            above += recv_slot_present(self, seq2);
        }
        if (above >= LOSS_THRESHOLD)
        {
            self->send_cn = 1;
        }
    }

    /* ACK at once when out of order, else every ACK_EVERY packets */
    if (gap || ++self->unacked_recv >= ACK_EVERY)
    {
        send_ack(self, 0, now);
    }
    else if (!self->delayed_ack_armed)
    {
        self->delayed_ack_armed = 1;
        self->delayed_ack_due_ms = now + delayed_ack_ms(self);
    }
}

/*****************************************************************************/
struct rdpeudp_conn *
rdpeudp_conn_accept(const struct rdpeudp_syn *syn, unsigned int isn,
                    unsigned int now_ms,
                    const struct rdpeudp_conn_callbacks *cb, void *user)
{
    struct rdpeudp_conn *self;

    if ((syn->flags & RDPUDP_FLAG_SYNLOSSY) != 0)
    {
        LOG(LOG_LEVEL_WARNING, "[MS-RDPEUDP] lossy connections are not "
            "supported");
        return NULL;
    }

    self = g_new0(struct rdpeudp_conn, 1);
    if (self == NULL)
    {
        return NULL;
    }
    self->ring = g_new0(struct out_pkt, SEND_RING);
    self->recv_buf = g_new0(struct in_pkt, RECV_WINDOW);
    if (self->ring == NULL || self->recv_buf == NULL)
    {
        rdpeudp_conn_delete(self);
        return NULL;
    }

    self->state = RDPEUDP_SYN_RECEIVED;
    self->cb = *cb;
    self->user = user;

    /* We support versions 1 and 2. Without RDPUDP_SYNDATAEX_PAYLOAD,
     * version 1 is in use (3.1.5.1.3) */
    self->client_synex = (syn->flags & RDPUDP_FLAG_SYNEX) != 0;
    self->version = umin(syn->version, RDPUDP_PROTOCOL_VERSION_2);
    if (!self->client_synex || self->version < RDPUDP_PROTOCOL_VERSION_1)
    {
        self->version = RDPUDP_PROTOCOL_VERSION_1;
    }

    /* MTU negotiation (3.1.1.3). We can send and receive 1232 bytes */
    self->mtu_up = clamp_mtu(syn->up_stream_mtu);
    self->mtu_down = clamp_mtu(syn->down_stream_mtu);
    self->peer_window = umax(syn->receive_window, 1);
    self->peer_buffer = self->peer_window;

    self->client_isn = syn->initial_sequence_number;
    self->recv_base = self->client_isn + 1;
    self->recv_highest = self->client_isn;
    self->recv_reset = self->client_isn;

    self->snd_isn = isn;
    self->snd_una = isn;
    self->snd_nxt = isn + 1;
    self->coded_nxt = isn + 1;
    self->aoa_sent = isn;

    self->cwnd = INITIAL_CWND;
    self->ssthresh = SEND_RING;

    self->last_recv_ms = now_ms;
    send_synack(self, now_ms);
    return self;
}

/*****************************************************************************/
void
rdpeudp_conn_delete(struct rdpeudp_conn *self)
{
    if (self != NULL)
    {
        while (self->queue_head != NULL)
        {
            struct queued_pkt *q = self->queue_head;
            self->queue_head = q->next;
            g_free(q);
        }
        g_free(self->ring);
        g_free(self->recv_buf);
        g_free(self);
    }
}

/*****************************************************************************/
void
rdpeudp_conn_recv(struct rdpeudp_conn *self, const char *data, int len,
                  unsigned int now)
{
    struct stream ls = {0};
    struct stream *s = &ls;
    unsigned int source_ack;
    unsigned int window;
    int flags;
    const unsigned char *vector = NULL;
    unsigned int vector_size = 0;

    if (self->state == RDPEUDP_CLOSED || len > MAX_DATAGRAM)
    {
        return;
    }

    s->data = (char *)data;
    s->p = s->data;
    s->end = s->data + len;

    /* RDPUDP_FEC_HEADER */
    if (!s_check_rem(s, RDPUDP_FEC_HEADER_SIZE))
    {
        return;
    }
    in_uint32_be(s, source_ack);
    in_uint16_be(s, window);
    in_uint16_be(s, flags);
    ++self->stat_received;

    if ((flags & RDPUDP_FLAG_SYN) != 0)
    {
        /* A retransmitted SYN: our SYN+ACK may have been lost */
        if (self->state == RDPEUDP_SYN_RECEIVED &&
                (flags & RDPUDP_FLAG_ACK) == 0)
        {
            send_synack(self, now);
        }
        return;
    }

    /* RDPUDP_ACK_VECTOR_HEADER */
    if ((flags & RDPUDP_FLAG_ACK) != 0)
    {
        unsigned int padded;

        if (!s_check_rem(s, 2))
        {
            return;
        }
        in_uint16_be(s, vector_size);
        padded = ((2 + vector_size + 3) & ~3U) - 2;
        if (!s_check_rem(s, padded))
        {
            return;
        }
        vector = (const unsigned char *)s->p;
        in_uint8s(s, padded);
    }

    /* RDPUDP_ACK_OF_ACKVECTOR_HEADER */
    if ((flags & RDPUDP_FLAG_ACK_OF_ACKS) != 0)
    {
        unsigned int reset;

        if (!s_check_rem(s, 4))
        {
            return;
        }
        in_uint32_be(s, reset);
        /* The client can't have had acks beyond what we've received */
        if (seq_diff(reset, self->recv_reset) > 0 &&
                seq_diff(self->recv_base, reset) > 0)
        {
            self->recv_reset = reset;
        }
    }

    self->last_recv_ms = now;
    self->peer_window = umax(window, 1);
    self->peer_window_max = umax(self->peer_window_max, self->peer_window);

    if (self->state == RDPEUDP_SYN_RECEIVED)
    {
        /* Any other datagram from the client acknowledges our SYN+ACK */
        if ((flags & RDPUDP_FLAG_ACK) == 0)
        {
            return;
        }
        if (self->synack_transmissions == 1)
        {
            add_rtt_sample(self, now - self->synack_sent_ms);
        }
        LOG(LOG_LEVEL_INFO, "[MS-RDPEUDP] connection established: version "
            "%u, MTU %u/%u", self->version, self->mtu_up, self->mtu_down);
        set_state(self, RDPEUDP_ESTABLISHED);
        if (self->state != RDPEUDP_ESTABLISHED)
        {
            return;
        }
    }

    if ((flags & RDPUDP_FLAG_CWR) != 0)
    {
        self->send_cn = 0;
    }

    if (vector != NULL)
    {
        process_ack(self, source_ack, vector, vector_size, flags, now);
    }

    if ((flags & RDPUDP_FLAG_DATA) != 0 && (flags & RDPUDP_FLAG_FEC) == 0)
    {
        unsigned int coded;
        unsigned int seq;

        /* RDPUDP_SOURCE_PAYLOAD_HEADER */
        if (!s_check_rem(s, 8))
        {
            return;
        }
        in_uint32_be(s, coded);
        in_uint32_be(s, seq);
        (void)coded;
        process_data(self, seq, s->p, (int)(s->end - s->p), now);
    }
    /* We don't use FEC Packets. They are never acknowledged (3.1.1.4) */

    send_pending(self, now);
}

/*****************************************************************************/
int
rdpeudp_conn_send(struct rdpeudp_conn *self, const char *data, int len,
                  unsigned int now)
{
    unsigned int max = max_payload(self);
    unsigned int left;

    if (self->state == RDPEUDP_CLOSED || len < 0 ||
            self->queue_len + (unsigned int)len > MAX_SEND_QUEUE)
    {
        return 1;
    }

    /* Each call starts a new Source Packet */
    left = (unsigned int)len;
    while (left > 0)
    {
        unsigned int chunk = umin(left, max);
        struct queued_pkt *q;

        q = (struct queued_pkt *)g_malloc(sizeof(*q) + chunk, 0);
        if (q == NULL)
        {
            return 1;
        }
        q->next = NULL;
        q->len = chunk;
        g_memcpy(q->data, data, chunk);
        if (self->queue_tail == NULL)
        {
            self->queue_head = q;
        }
        else
        {
            self->queue_tail->next = q;
        }
        self->queue_tail = q;
        self->queue_len += chunk;
        data += chunk;
        left -= chunk;
    }
    send_pending(self, now);
    return 0;
}

/*****************************************************************************/
/* Finds when the next timer is due */
static int
next_timer(const struct rdpeudp_conn *self, unsigned int *due)
{
    int have = 0;
    unsigned int seq;
    unsigned int t;

#define CONSIDER(t) do { \
        unsigned int t_ = (t); \
        if (!have || seq_diff(t_, *due) < 0) { *due = t_; have = 1; } \
    } while (0)

    switch (self->state)
    {
        case RDPEUDP_SYN_RECEIVED:
            CONSIDER(self->synack_sent_ms + SYNACK_RETRY_MS);
            break;

        case RDPEUDP_ESTABLISHED:
            CONSIDER(self->last_recv_ms + IDLE_TIMEOUT_MS);
            CONSIDER(self->last_send_ms + KEEPALIVE_MS);
            if (self->delayed_ack_armed)
            {
                CONSIDER(self->delayed_ack_due_ms);
            }
            if (self->probe_armed)
            {
                CONSIDER(self->probe_due_ms);
            }
            if (next_rack_timer(self, &t))
            {
                CONSIDER(t);
            }
            if (next_tlp_timer(self, &t))
            {
                CONSIDER(t);
            }
            for (seq = self->snd_una + 1; seq_diff(self->snd_nxt, seq) > 0;
                    ++seq)
            {
                const struct out_pkt *p = &self->ring[seq % SEND_RING];
                if (p->in_use && !p->acked && p->transmissions > 0)
                {
                    CONSIDER(p->sent_ms + rto_ms(self, p->timeouts));
                }
            }
            break;

        default:
            break;
    }
#undef CONSIDER
    return have;
}

/*****************************************************************************/
int
rdpeudp_conn_get_timeout(const struct rdpeudp_conn *self, unsigned int now)
{
    unsigned int due;
    int wait;

    if (!next_timer(self, &due))
    {
        return -1;
    }
    wait = seq_diff(due, now);
    return (wait < 0) ? 0 : wait;
}

/*****************************************************************************/
void
rdpeudp_conn_check_timers(struct rdpeudp_conn *self, unsigned int now)
{
    unsigned int seq;
    unsigned int due;
    int retransmitted = 0;

    if (self->state == RDPEUDP_SYN_RECEIVED)
    {
        if (seq_diff(now, self->synack_sent_ms + SYNACK_RETRY_MS) >= 0)
        {
            if (self->synack_transmissions > SYNACK_RETRIES)
            {
                rdpeudp_conn_close(self, "no response to SYN+ACK");
            }
            else
            {
                send_synack(self, now);
            }
        }
        return;
    }
    if (self->state != RDPEUDP_ESTABLISHED)
    {
        return;
    }

    if (seq_diff(now, self->last_recv_ms + IDLE_TIMEOUT_MS) >= 0)
    {
        rdpeudp_conn_close(self, "nothing received for 65 seconds");
        return;
    }

    /* Retransmit timer (3.1.6.1) */
    for (seq = self->snd_una + 1; seq_diff(self->snd_nxt, seq) > 0; ++seq)
    {
        struct out_pkt *p = &self->ring[seq % SEND_RING];
        if (!p->in_use || p->acked || p->transmissions == 0 ||
                seq_diff(now, p->sent_ms + rto_ms(self, p->timeouts)) < 0)
        {
            continue;
        }
        if (p->timeouts >= MAX_RETRANSMITS)
        {
            rdpeudp_conn_close(self, "retransmit limit reached");
            return;
        }
        if (!retransmitted)
        {
            /* Timeouts are a strong congestion signal */
            self->ssthresh = umax(in_flight(self) / 2, MIN_CWND);
            self->cwnd = MIN_CWND;
            self->cwnd_acc = 0;
            self->pending_cwr = 1; /* 3.1.1.8 */
            retransmitted = 1;
        }
        ++p->timeouts;
        transmit(self, p, now);
    }

    /* RACK's reordering window may have passed */
    if (next_rack_timer(self, &due) && seq_diff(now, due) >= 0)
    {
        detect_losses(self, now);
    }

    /* Tail loss probe */
    if (next_tlp_timer(self, &due) && seq_diff(now, due) >= 0)
    {
        for (seq = self->snd_nxt - 1; seq_diff(seq, self->snd_una) > 0; --seq)
        {
            struct out_pkt *p = &self->ring[seq % SEND_RING];
            if (p->in_use && !p->acked)
            {
                transmit(self, p, now);
                break;
            }
        }
        self->tlp_sent = 1;
    }
    send_pending(self, now); /* What RACK found lost */

    if (self->probe_armed && seq_diff(now, self->probe_due_ms) >= 0)
    {
        /* One Source Packet past the window. Its ACK shows the window */
        if (self->queue_head != NULL && in_flight(self) == 0)
        {
            send_queued(self, now);
        }
        self->probe_armed = 0;
        self->probe_interval_ms = umin(self->probe_interval_ms * 2,
                                       KEEPALIVE_MS);
    }

    if (self->delayed_ack_armed &&
            seq_diff(now, self->delayed_ack_due_ms) >= 0)
    {
        send_ack(self, 1, now); /* 3.1.6.3 */
    }

    if (seq_diff(now, self->last_send_ms + KEEPALIVE_MS) >= 0)
    {
        send_ack(self, 0, now); /* 3.1.1.9 */
    }
}

/*****************************************************************************/
enum rdpeudp_conn_state
rdpeudp_conn_get_state(const struct rdpeudp_conn *self)
{
    return self->state;
}

/*****************************************************************************/
unsigned int
rdpeudp_conn_get_version(const struct rdpeudp_conn *self)
{
    return self->version;
}

/*****************************************************************************/
unsigned int
rdpeudp_conn_get_send_queue_bytes(const struct rdpeudp_conn *self)
{
    return self->queue_len;
}

/*****************************************************************************/
unsigned int
rdpeudp_conn_get_max_payload(const struct rdpeudp_conn *self)
{
    return max_payload(self);
}

