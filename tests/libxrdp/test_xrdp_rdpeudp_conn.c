#if defined(HAVE_CONFIG_H)
#include "config_ac.h"
#endif

#include "libxrdp.h"
#include "ms-rdpeudp.h"
#include "os_calls.h"
#include "string_calls.h"
#include "xrdp_rdpeudp_conn.h"

#include "test_libxrdp.h"

/* Tests for the [MS-RDPEUDP] reliable transport, against a simulated
 * client. Nothing here touches a socket or a clock */

#define SERVER_ISN 1000u
#define CLIENT_ISN 5000u
#define MAX_SENT 512

/* A datagram the server sent, as the client sees it */
struct sent
{
    unsigned int source_ack;
    unsigned int window;
    unsigned int flags;
    int len;
    unsigned char vector[256];
    unsigned int vector_size;
    unsigned int aoa;
    unsigned int coded;
    unsigned int seq;
    int payload_len;
    char payload[RDPUDP_MAX_MTU];
    char raw[RDPUDP_MAX_MTU];
};

static struct sent *sent;
static int sent_count;
static char *delivered;
static int delivered_len;
static enum rdpeudp_conn_state last_state;
static int state_changes;
static struct rdpeudp_conn *conn;

/*****************************************************************************/
static void
cb_send(void *user, const char *data, int len)
{
    struct stream ls = {0};
    struct stream *s = &ls;
    struct sent *d;

    ck_assert_int_lt(sent_count, MAX_SENT);
    ck_assert_int_le(len, RDPUDP_MAX_MTU);
    d = &sent[sent_count++];
    g_memset(d, 0, sizeof(*d));
    g_memcpy(d->raw, data, len);
    d->len = len;

    s->data = (char *)data;
    s->p = s->data;
    s->end = s->data + len;
    in_uint32_be(s, d->source_ack);
    in_uint16_be(s, d->window);
    in_uint16_be(s, d->flags);
    if ((d->flags & RDPUDP_FLAG_SYN) != 0)
    {
        return;
    }
    if ((d->flags & RDPUDP_FLAG_ACK) != 0)
    {
        in_uint16_be(s, d->vector_size);
        ck_assert_uint_le(d->vector_size, sizeof(d->vector));
        in_uint8a(s, d->vector, d->vector_size);
        /* Padding to a DWORD */
        in_uint8s(s, (4 - ((2 + d->vector_size) & 3)) & 3);
        ck_assert_int_eq((s->p - s->data) % 4, 0);
    }
    if ((d->flags & RDPUDP_FLAG_ACK_OF_ACKS) != 0)
    {
        in_uint32_be(s, d->aoa);
    }
    if ((d->flags & RDPUDP_FLAG_DATA) != 0)
    {
        in_uint32_be(s, d->coded);
        in_uint32_be(s, d->seq);
        d->payload_len = (int)(s->end - s->p);
        in_uint8a(s, d->payload, d->payload_len);
    }
    ck_assert_ptr_eq(s->p, s->end);
}

/*****************************************************************************/
static void
cb_recv(void *user, const char *data, int len)
{
    ck_assert_int_le(delivered_len + len, 1024 * 1024);
    g_memcpy(delivered + delivered_len, data, len);
    delivered_len += len;
}

/*****************************************************************************/
static void
cb_state(void *user, enum rdpeudp_conn_state state)
{
    last_state = state;
    ++state_changes;
}

static const struct rdpeudp_conn_callbacks callbacks =
{
    cb_send, cb_recv, cb_state
};

/*****************************************************************************/
static void
setup(void)
{
    sent = g_new0(struct sent, MAX_SENT);
    sent_count = 0;
    delivered = (char *)g_malloc(1024 * 1024, 1);
    delivered_len = 0;
    last_state = RDPEUDP_SYN_RECEIVED;
    state_changes = 0;
    conn = NULL;
}

/*****************************************************************************/
static void
teardown(void)
{
    rdpeudp_conn_delete(conn);
    g_free(sent);
    g_free(delivered);
}

/*****************************************************************************/
/* Accepts a client SYN */
static void
accept_syn(int flags, unsigned int version, unsigned int now)
{
    struct rdpeudp_syn syn = {0};

    syn.flags = RDPUDP_FLAG_SYN | flags;
    syn.receive_window = 64;
    syn.initial_sequence_number = CLIENT_ISN;
    syn.up_stream_mtu = RDPUDP_MAX_MTU;
    syn.down_stream_mtu = RDPUDP_MAX_MTU;
    syn.version = version;
    conn = rdpeudp_conn_accept(&syn, SERVER_ISN, now, &callbacks, NULL);
}

/*****************************************************************************/
/* Sends a datagram from the client. vector may be NULL for no ACK */
static void
client_send(unsigned int flags, unsigned int source_ack, unsigned int window,
            const unsigned char *vector, unsigned int vector_size,
            unsigned int seq, const char *payload, int payload_len,
            unsigned int now)
{
    char data[2048];
    struct stream ls = {0};
    struct stream *s = &ls;

    s->data = data;
    s->p = data;
    s->size = sizeof(data);
    if (vector != NULL)
    {
        flags |= RDPUDP_FLAG_ACK;
    }
    if (payload != NULL)
    {
        flags |= RDPUDP_FLAG_DATA;
    }
    out_uint32_be(s, source_ack);
    out_uint16_be(s, window);
    out_uint16_be(s, flags);
    if (vector != NULL)
    {
        out_uint16_be(s, vector_size);
        out_uint8a(s, vector, vector_size);
        out_uint8s(s, (4 - ((2 + vector_size) & 3)) & 3);
    }
    if (payload != NULL)
    {
        out_uint32_be(s, seq); /* snCoded */
        out_uint32_be(s, seq); /* snSourceStart */
        out_uint8a(s, payload, payload_len);
    }
    s_mark_end(s);
    rdpeudp_conn_recv(conn, s->data, (int)(s->end - s->data), now);
}

/*****************************************************************************/
/* Client data, acknowledging everything up to source_ack */
static void
client_data(unsigned int source_ack, unsigned int seq, const char *payload,
            unsigned int now)
{
    static const unsigned char no_vector[1] = {0};
    client_send(0, source_ack, 64, no_vector, 0, seq, payload,
                g_strlen(payload), now);
}

/*****************************************************************************/
/* Accepts a SYN and completes the handshake */
static void
establish(unsigned int version)
{
    static const unsigned char no_vector[1] = {0};

    accept_syn(RDPUDP_FLAG_SYNEX, version, 0);
    ck_assert_ptr_nonnull(conn);
    client_send(0, SERVER_ISN, 64, no_vector, 0, 0, NULL, 0, 10);
    ck_assert_int_eq(rdpeudp_conn_get_state(conn), RDPEUDP_ESTABLISHED);
    sent_count = 0;
}

/*****************************************************************************/
/* An ACK vector element for count packets. Vectors list packets newest
 * first, and a run length of n means n + 1 packets, as mstsc sends them */
static unsigned char
elem(int received, unsigned int count)
{
    return (unsigned char)(((received ? 0 : 3) << 6) | (count - 1));
}

/*****************************************************************************/
/* Acknowledges our Source Packets from last down to SERVER_ISN + 1 */
static void
client_ack_all_window(unsigned int last, unsigned int window,
                      unsigned int now)
{
    unsigned char v[64];
    unsigned int n = 0;
    unsigned int left = last - SERVER_ISN;

    while (left > 0)
    {
        unsigned int count = (left > 64) ? 64 : left;
        ck_assert_uint_lt(n, sizeof(v));
        v[n++] = elem(1, count);
        left -= count;
    }
    client_send(0, last, window, v, n, 0, NULL, 0, now);
}

/*****************************************************************************/
static void
client_ack_all(unsigned int last, unsigned int now)
{
    client_ack_all_window(last, 64, now);
}

/*****************************************************************************/
START_TEST(test_handshake__synack)
{
    unsigned int isn;
    unsigned int up;
    unsigned int down;
    unsigned int synex_flags;
    unsigned int version;
    struct stream ls = {0};
    struct stream *s = &ls;

    accept_syn(RDPUDP_FLAG_SYNEX, RDPUDP_PROTOCOL_VERSION_2, 0);
    ck_assert_ptr_nonnull(conn);
    ck_assert_int_eq(rdpeudp_conn_get_state(conn), RDPEUDP_SYN_RECEIVED);
    ck_assert_int_eq(sent_count, 1);

    /* 3.1.5.1.3 */
    ck_assert_uint_eq(sent[0].source_ack, CLIENT_ISN);
    ck_assert_uint_eq(sent[0].flags, RDPUDP_FLAG_SYN | RDPUDP_FLAG_ACK |
                      RDPUDP_FLAG_SYNEX);
    ck_assert_int_eq(sent[0].len, RDPUDP_MAX_MTU); /* Padded */

    s->data = sent[0].raw + RDPUDP_FEC_HEADER_SIZE;
    s->p = s->data;
    s->end = sent[0].raw + sent[0].len;
    in_uint32_be(s, isn);
    in_uint16_be(s, up);
    in_uint16_be(s, down);
    in_uint16_be(s, synex_flags);
    in_uint16_be(s, version);
    ck_assert_uint_eq(isn, SERVER_ISN);
    ck_assert_uint_eq(up, RDPUDP_MAX_MTU);
    ck_assert_uint_eq(down, RDPUDP_MAX_MTU);
    ck_assert_uint_eq(synex_flags, RDPUDP_VERSION_INFO_VALID);
    ck_assert_uint_eq(version, RDPUDP_PROTOCOL_VERSION_2);
}
END_TEST

START_TEST(test_handshake__version_1_without_synex)
{
    accept_syn(0, RDPUDP_PROTOCOL_VERSION_1, 0);
    ck_assert_ptr_nonnull(conn);
    ck_assert_uint_eq(rdpeudp_conn_get_version(conn),
                      RDPUDP_PROTOCOL_VERSION_1);
    /* No RDPUDP_SYNDATAEX_PAYLOAD in the reply */
    ck_assert_uint_eq(sent[0].flags, RDPUDP_FLAG_SYN | RDPUDP_FLAG_ACK);
}
END_TEST

START_TEST(test_handshake__version_3_answered_with_2)
{
    accept_syn(RDPUDP_FLAG_SYNEX, RDPUDP_PROTOCOL_VERSION_3, 0);
    ck_assert_ptr_nonnull(conn);
    ck_assert_uint_eq(rdpeudp_conn_get_version(conn),
                      RDPUDP_PROTOCOL_VERSION_2);
}
END_TEST

START_TEST(test_handshake__lossy_rejected)
{
    accept_syn(RDPUDP_FLAG_SYNLOSSY, RDPUDP_PROTOCOL_VERSION_1, 0);
    ck_assert_ptr_null(conn);
    ck_assert_int_eq(sent_count, 0);
}
END_TEST

START_TEST(test_handshake__established_on_ack)
{
    static const unsigned char no_vector[1] = {0};

    accept_syn(RDPUDP_FLAG_SYNEX, RDPUDP_PROTOCOL_VERSION_2, 0);
    /* A datagram without ACK doesn't complete the handshake */
    client_send(0, SERVER_ISN, 64, NULL, 0, 0, NULL, 0, 5);
    ck_assert_int_eq(rdpeudp_conn_get_state(conn), RDPEUDP_SYN_RECEIVED);
    client_send(0, SERVER_ISN, 64, no_vector, 0, 0, NULL, 0, 10);
    ck_assert_int_eq(rdpeudp_conn_get_state(conn), RDPEUDP_ESTABLISHED);
    ck_assert_int_eq(last_state, RDPEUDP_ESTABLISHED);
    ck_assert_int_eq(state_changes, 1);
}
END_TEST

START_TEST(test_handshake__repeated_syn_answered)
{
    accept_syn(RDPUDP_FLAG_SYNEX, RDPUDP_PROTOCOL_VERSION_2, 0);
    client_send(RDPUDP_FLAG_SYN, RDPUDP_SYN_SOURCE_ACK, 64, NULL, 0, 0,
                NULL, 0, 100);
    ck_assert_int_eq(sent_count, 2);
    ck_assert_uint_eq(sent[1].flags & RDPUDP_FLAG_SYN, RDPUDP_FLAG_SYN);
}
END_TEST

START_TEST(test_handshake__synack_retried_then_closed)
{
    accept_syn(RDPUDP_FLAG_SYNEX, RDPUDP_PROTOCOL_VERSION_2, 0);
    ck_assert_int_eq(rdpeudp_conn_get_timeout(conn, 0), 800);
    rdpeudp_conn_check_timers(conn, 799);
    ck_assert_int_eq(sent_count, 1);
    rdpeudp_conn_check_timers(conn, 800);
    rdpeudp_conn_check_timers(conn, 1600);
    rdpeudp_conn_check_timers(conn, 2400);
    ck_assert_int_eq(sent_count, 4);
    ck_assert_int_eq(rdpeudp_conn_get_state(conn), RDPEUDP_SYN_RECEIVED);
    rdpeudp_conn_check_timers(conn, 3200);
    ck_assert_int_eq(rdpeudp_conn_get_state(conn), RDPEUDP_CLOSED);
    ck_assert_int_eq(rdpeudp_conn_get_timeout(conn, 3200), -1);
}
END_TEST

START_TEST(test_recv__in_order)
{
    establish(RDPUDP_PROTOCOL_VERSION_2);
    client_data(SERVER_ISN, CLIENT_ISN + 1, "hello ", 20);
    client_data(SERVER_ISN, CLIENT_ISN + 2, "world", 30);
    ck_assert_int_eq(delivered_len, 11);
    ck_assert_mem_eq(delivered, "hello world", 11);

    /* The second packet triggers an ACK */
    ck_assert_int_eq(sent_count, 1);
    ck_assert_uint_eq(sent[0].flags, RDPUDP_FLAG_ACK);
    ck_assert_uint_eq(sent[0].source_ack, CLIENT_ISN + 2);
    ck_assert_uint_eq(sent[0].vector_size, 1);
    ck_assert_uint_eq(sent[0].vector[0], elem(1, 2));
}
END_TEST

START_TEST(test_recv__first_seq_equal_to_isn)
{
    establish(RDPUDP_PROTOCOL_VERSION_2);
    client_data(SERVER_ISN, CLIENT_ISN, "a", 20);
    client_data(SERVER_ISN, CLIENT_ISN + 1, "b", 30);
    ck_assert_int_eq(delivered_len, 2);
    ck_assert_mem_eq(delivered, "ab", 2);
}
END_TEST

START_TEST(test_recv__out_of_order)
{
    establish(RDPUDP_PROTOCOL_VERSION_2);
    client_data(SERVER_ISN, CLIENT_ISN + 1, "a", 20);
    client_data(SERVER_ISN, CLIENT_ISN + 3, "c", 30);
    ck_assert_int_eq(delivered_len, 1);

    /* A gap is acknowledged at once */
    ck_assert_int_eq(sent_count, 1);
    ck_assert_uint_eq(sent[0].source_ack, CLIENT_ISN + 3);
    ck_assert_uint_eq(sent[0].vector_size, 3);
    ck_assert_uint_eq(sent[0].vector[0], elem(1, 1));
    ck_assert_uint_eq(sent[0].vector[1], elem(0, 1));
    ck_assert_uint_eq(sent[0].vector[2], elem(1, 1));
    ck_assert_uint_eq(sent[0].window, 63);

    client_data(SERVER_ISN, CLIENT_ISN + 2, "b", 40);
    ck_assert_int_eq(delivered_len, 3);
    ck_assert_mem_eq(delivered, "abc", 3);
}
END_TEST

START_TEST(test_recv__duplicate_ignored_and_acked)
{
    establish(RDPUDP_PROTOCOL_VERSION_2);
    client_data(SERVER_ISN, CLIENT_ISN + 1, "a", 20);
    client_data(SERVER_ISN, CLIENT_ISN + 1, "a", 30);
    ck_assert_int_eq(delivered_len, 1);
    ck_assert_int_eq(sent_count, 1);
}
END_TEST

START_TEST(test_recv__outside_window_dropped)
{
    establish(RDPUDP_PROTOCOL_VERSION_2);
    client_data(SERVER_ISN, CLIENT_ISN + 1 + 64, "x", 20);
    ck_assert_int_eq(delivered_len, 0);
    ck_assert_int_eq(sent_count, 0);
}
END_TEST

START_TEST(test_recv__ack_of_acks_shortens_vector)
{
    int i;

    establish(RDPUDP_PROTOCOL_VERSION_2);
    for (i = 1; i <= 4; ++i)
    {
        client_data(SERVER_ISN, CLIENT_ISN + i, "x", 20 + i);
    }
    ck_assert_uint_eq(sent[sent_count - 1].vector[0], elem(1, 4));

    /* The client has seen our ACK up to CLIENT_ISN + 4 */
    {
        char data[64];
        struct stream ls = {0};
        struct stream *s = &ls;

        s->data = data;
        s->p = data;
        s->size = sizeof(data);
        out_uint32_be(s, SERVER_ISN);
        out_uint16_be(s, 64);
        out_uint16_be(s, RDPUDP_FLAG_ACK | RDPUDP_FLAG_ACK_OF_ACKS |
                      RDPUDP_FLAG_DATA);
        out_uint16_be(s, 0);
        out_uint8s(s, 2);
        out_uint32_be(s, CLIENT_ISN + 4); /* snResetSeqNum */
        out_uint32_be(s, CLIENT_ISN + 5);
        out_uint32_be(s, CLIENT_ISN + 5);
        out_uint8(s, 'y');
        s_mark_end(s);
        rdpeudp_conn_recv(conn, s->data, (int)(s->end - s->data), 40);
    }
    client_data(SERVER_ISN, CLIENT_ISN + 6, "z", 50);
    ck_assert_uint_eq(sent[sent_count - 1].source_ack, CLIENT_ISN + 6);
    ck_assert_uint_eq(sent[sent_count - 1].vector_size, 1);
    ck_assert_uint_eq(sent[sent_count - 1].vector[0], elem(1, 2));
}
END_TEST

START_TEST(test_recv__delayed_ack)
{
    establish(RDPUDP_PROTOCOL_VERSION_1);
    client_data(SERVER_ISN, CLIENT_ISN + 1, "a", 100);
    ck_assert_int_eq(sent_count, 0);
    /* Version 1: 200 ms (3.1.6.3) */
    ck_assert_int_eq(rdpeudp_conn_get_timeout(conn, 100), 200);
    rdpeudp_conn_check_timers(conn, 299);
    ck_assert_int_eq(sent_count, 0);
    rdpeudp_conn_check_timers(conn, 300);
    ck_assert_int_eq(sent_count, 1);
    ck_assert_uint_eq(sent[0].flags, RDPUDP_FLAG_ACK |
                      RDPUDP_FLAG_ACKDELAYED);
    ck_assert_uint_eq(sent[0].source_ack, CLIENT_ISN + 1);
}
END_TEST

START_TEST(test_recv__congestion_notification_until_cwr)
{
    static const unsigned char no_vector[1] = {0};
    int i;

    establish(RDPUDP_PROTOCOL_VERSION_2);
    /* CLIENT_ISN + 1 is lost, and three later packets arrive */
    for (i = 2; i <= 4; ++i)
    {
        client_data(SERVER_ISN, CLIENT_ISN + i, "x", 20 + i);
    }
    ck_assert_uint_eq(sent[sent_count - 1].flags & RDPUDP_FLAG_CN,
                      RDPUDP_FLAG_CN);
    client_send(RDPUDP_FLAG_CWR, SERVER_ISN, 64, no_vector, 0,
                CLIENT_ISN + 1, "y", 1, 30);
    ck_assert_int_eq(delivered_len, 4);
    client_data(SERVER_ISN, CLIENT_ISN + 5, "x", 40);
    client_data(SERVER_ISN, CLIENT_ISN + 6, "x", 50);
    ck_assert_uint_eq(sent[sent_count - 1].flags & RDPUDP_FLAG_CN, 0);
}
END_TEST

/*****************************************************************************/
/* Fills buf with a pattern, so reassembly can be checked */
static void
fill(char *buf, int len)
{
    int i;
    for (i = 0; i < len; ++i)
    {
        buf[i] = (char)(i * 7 + i / 251);
    }
}

START_TEST(test_send__fragments_and_window)
{
    char buf[20000];
    int i;
    int total = 0;

    establish(RDPUDP_PROTOCOL_VERSION_2);
    fill(buf, sizeof(buf));
    ck_assert_int_eq(rdpeudp_conn_send(conn, buf, sizeof(buf), 100), 0);

    /* The initial congestion window is 10 packets */
    ck_assert_int_eq(sent_count, 10);
    for (i = 0; i < sent_count; ++i)
    {
        ck_assert_uint_eq(sent[i].flags & RDPUDP_FLAG_DATA, RDPUDP_FLAG_DATA);
        ck_assert_uint_eq(sent[i].seq, SERVER_ISN + 1 + i);
        ck_assert_uint_eq(sent[i].coded, SERVER_ISN + 1 + i);
        ck_assert_int_le(sent[i].len, RDPUDP_MAX_MTU);
        ck_assert_mem_eq(sent[i].payload, buf + total, sent[i].payload_len);
        total += sent[i].payload_len;
    }
    ck_assert_uint_gt(rdpeudp_conn_get_send_queue_bytes(conn), 0);

    /* Acknowledging them all opens the window */
    {
        unsigned char v[1] = {0};
        v[0] = elem(1, 10);
        client_send(0, SERVER_ISN + 10, 64, v, 1, 0, NULL, 0, 150);
    }
    ck_assert_int_gt(sent_count, 10);

    /* Acknowledge until everything has gone */
    for (i = 0; i < 20 && rdpeudp_conn_get_send_queue_bytes(conn) > 0; ++i)
    {
        client_ack_all(sent[sent_count - 1].seq, 200 + i * 50);
    }
    ck_assert_uint_eq(rdpeudp_conn_get_send_queue_bytes(conn), 0);
    for (i = 10; i < sent_count; ++i)
    {
        if ((sent[i].flags & RDPUDP_FLAG_DATA) != 0)
        {
            ck_assert_mem_eq(sent[i].payload, buf + total,
                             sent[i].payload_len);
            total += sent[i].payload_len;
        }
    }
    ck_assert_int_eq(total, sizeof(buf));
}
END_TEST

START_TEST(test_send__respects_peer_window)
{
    static const unsigned char no_vector[1] = {0};
    char buf[10000];

    establish(RDPUDP_PROTOCOL_VERSION_2);
    client_send(0, SERVER_ISN, 3, no_vector, 0, 0, NULL, 0, 20);
    fill(buf, sizeof(buf));
    rdpeudp_conn_send(conn, buf, sizeof(buf), 100);
    ck_assert_int_eq(sent_count, 3);
}
END_TEST

/* mstsc's ACK windows drop by the packets it holds unread. We keep those
 * plus the packets in flight within the buffer its SYN gave (64) */
START_TEST(test_send__waits_for_client_to_read)
{
    static const unsigned char no_vector[1] = {0};
    char buf[1100 * 30];

    establish(RDPUDP_PROTOCOL_VERSION_2);
    client_send(0, SERVER_ISN, 1024, no_vector, 0, 0, NULL, 0, 20);
    fill(buf, sizeof(buf));
    rdpeudp_conn_send(conn, buf, sizeof(buf), 100);
    ck_assert_int_eq(sent_count, 10); /* INITIAL_CWND */

    /* All acked, but 60 wait unread: room for 4, though cwnd is 20 */
    client_ack_all_window(SERVER_ISN + 10, 1024 - 60, 200);
    ck_assert_int_eq(sent_count, 14);

    /* The client reads them, and the rest goes */
    client_ack_all_window(SERVER_ISN + 14, 1024, 300);
    ck_assert_int_gt(sent_count, 14);
    ck_assert_uint_eq(rdpeudp_conn_get_send_queue_bytes(conn), 0);
}
END_TEST

/* With the window closed and nothing in flight no ACK will come, so the
 * sender probes with one packet, backing off */
START_TEST(test_send__probes_closed_window)
{
    static const unsigned char no_vector[1] = {0};
    char buf[1100 * 30];
    unsigned int now;

    establish(RDPUDP_PROTOCOL_VERSION_2);
    client_send(0, SERVER_ISN, 1024, no_vector, 0, 0, NULL, 0, 20);
    fill(buf, sizeof(buf));
    rdpeudp_conn_send(conn, buf, sizeof(buf), 100);
    ck_assert_int_eq(sent_count, 10);
    client_ack_all_window(SERVER_ISN + 10, 1024 - 64, 105);
    ck_assert_int_eq(sent_count, 10); /* 64 unread: closed */

    ck_assert_int_eq(rdpeudp_conn_get_timeout(conn, 105), 20);
    now = 125;
    rdpeudp_conn_check_timers(conn, now);
    ck_assert_int_eq(sent_count, 11);
    ck_assert_uint_eq(sent[10].seq, SERVER_ISN + 11);

    /* Still closed: the next probe waits twice as long */
    client_ack_all_window(SERVER_ISN + 11, 1024 - 64, 130);
    ck_assert_int_eq(sent_count, 11);
    ck_assert_int_eq(rdpeudp_conn_get_timeout(conn, 130), 40);

    /* The client has read it all */
    client_ack_all_window(SERVER_ISN + 11, 1024, 140);
    ck_assert_int_gt(sent_count, 11);
}
END_TEST

/* The last packets of a burst are lost. A tail loss probe resends the
 * last, and RACK finds the other from its ACK (RFC 8985) */
START_TEST(test_send__tail_loss_probe)
{
    char buf[1100 * 3];
    unsigned char v[2];
    unsigned int now;

    establish(RDPUDP_PROTOCOL_VERSION_2);
    fill(buf, sizeof(buf));
    rdpeudp_conn_send(conn, buf, 1100 * 3, 100);
    ck_assert_int_eq(sent_count, 3);

    /* Only 1 arrives */
    v[0] = elem(1, 1);
    client_send(0, SERVER_ISN + 1, 64, v, 1, 0, NULL, 0, 110);
    ck_assert_int_eq(sent_count, 3);

    /* Two round trips later, well before the 300 ms retransmit timer */
    now = 110 + (unsigned int)rdpeudp_conn_get_timeout(conn, 110);
    ck_assert_uint_le(now, 140);
    rdpeudp_conn_check_timers(conn, now);
    ck_assert_int_eq(sent_count, 4);
    ck_assert_uint_eq(sent[3].seq, SERVER_ISN + 3);

    /* 3 and 1 arrive. 2 was sent before 3, more than a round trip and a
     * reordering window ago, so it is lost */
    v[0] = elem(1, 1);
    v[1] = elem(0, 1);
    client_send(0, SERVER_ISN + 3, 64, v, 2, 0, NULL, 0, now + 10);
    ck_assert_int_eq(sent_count, 5);
    ck_assert_uint_eq(sent[4].seq, SERVER_ISN + 2);
}
END_TEST

START_TEST(test_send__fast_retransmit)
{
    char buf[1100 * 5];
    unsigned char v[3];
    int before;

    establish(RDPUDP_PROTOCOL_VERSION_2);
    fill(buf, sizeof(buf));
    rdpeudp_conn_send(conn, buf, 1100 * 5, 100);
    ck_assert_int_eq(sent_count, 5);

    /* SERVER_ISN + 2 lost, 3, 4 and 5 received. Newest first */
    v[0] = elem(1, 3);
    v[1] = elem(0, 1);
    v[2] = elem(1, 1);
    before = sent_count;
    client_send(0, SERVER_ISN + 5, 64, v, 3, 0, NULL, 0, 150);
    ck_assert_int_eq(sent_count, before + 1);
    ck_assert_uint_eq(sent[before].seq, SERVER_ISN + 2);
    ck_assert_uint_eq(sent[before].coded, SERVER_ISN + 6);
    ck_assert_mem_eq(sent[before].payload, sent[1].payload,
                     sent[1].payload_len);
    /* The sender tells the client it has reacted (3.1.1.8) */
    ck_assert_uint_eq(sent[before].flags & RDPUDP_FLAG_CWR, RDPUDP_FLAG_CWR);
}
END_TEST

START_TEST(test_send__mstsc_reordered_acks)
{
    char buf[8000];
    unsigned char v[4];
    int before;
    unsigned int now;

    establish(RDPUDP_PROTOCOL_VERSION_2);
    fill(buf, sizeof(buf));
    rdpeudp_conn_send(conn, buf, 1100 * 6, 100);
    ck_assert_int_eq(sent_count, 6);

    /* These are the ACKs mstsc sent when 1 to 6 arrived as 5, 2, 3, 6,
     * then 4 and 1 were lost (sequence numbers from SERVER_ISN). They
     * come within RACK's reordering window: the round trip is 10 ms */
    v[0] = 0x00; /* 5 received */
    v[1] = 0xc3; /* 4 3 2 1 not yet */
    client_send(0, SERVER_ISN + 5, 64, v, 2, 0, NULL, 0, 101);
    v[0] = 0x00; /* 2 */
    v[1] = 0xc0; /* 1 not yet */
    client_send(0, SERVER_ISN + 2, 64, v, 2, 0, NULL, 0, 102);
    ck_assert_int_eq(sent_count, 6);
    v[0] = 0x01; /* 3 2 */
    v[1] = 0xc0; /* 1 not yet */
    client_send(0, SERVER_ISN + 3, 64, v, 2, 0, NULL, 0, 103);

    /* 2, 3 and 5 are acked after 1, so 1 is lost (3.1.1.4.1) */
    before = 6;
    ck_assert_int_eq(sent_count, before + 1);
    ck_assert_uint_eq(sent[before].seq, SERVER_ISN + 1);
    ck_assert_mem_eq(sent[before].payload, sent[0].payload,
                     sent[0].payload_len);

    /* Only 5 and 6 are acked after 4: not lost yet */
    v[0] = 0x01; /* 6 5 */
    v[1] = 0xc0; /* 4 not yet */
    v[2] = 0x01; /* 3 2 */
    v[3] = 0xc0; /* 1 not yet */
    client_send(0, SERVER_ISN + 6, 64, v, 4, 0, NULL, 0, 104);
    ck_assert_int_eq(sent_count, before + 1);

    /* But it is once RACK's reordering window has passed (RFC 8985) */
    now = 104 + (unsigned int)rdpeudp_conn_get_timeout(conn, 104);
    ck_assert_uint_lt(now, 120);
    rdpeudp_conn_check_timers(conn, now);
    ck_assert_int_eq(sent_count, before + 2);
    ck_assert_uint_eq(sent[before + 1].seq, SERVER_ISN + 4);

    /* Once 1 and 4 arrive, nothing is left in flight */
    v[0] = 0x05; /* 6 to 1 */
    client_send(0, SERVER_ISN + 6, 64, v, 1, 0, NULL, 0, 200);
    /* Only the keepalive timer is left */
    ck_assert_int_gt(rdpeudp_conn_get_timeout(conn, 200), 15000);
}
END_TEST

START_TEST(test_send__retransmit_timer_then_close)
{
    char buf[100];
    int timeout;
    unsigned int now = 100;
    int i;

    establish(RDPUDP_PROTOCOL_VERSION_2);
    fill(buf, sizeof(buf));
    rdpeudp_conn_send(conn, buf, sizeof(buf), now);
    ck_assert_int_eq(sent_count, 1);

    /* The handshake measured a 10 ms round trip. First a tail loss probe
     * (RFC 8985 7.2): two round trips, plus the client's delayed ACK
     * (3.1.6.3) as it is the only packet. It doesn't back off */
    timeout = rdpeudp_conn_get_timeout(conn, now);
    ck_assert_int_eq(timeout, 2 * 10 + 50);
    now += (unsigned int)timeout;
    rdpeudp_conn_check_timers(conn, now);
    ck_assert_int_eq(sent_count, 2);
    ck_assert_uint_eq(sent[1].seq, SERVER_ISN + 1);
    ck_assert_uint_eq(sent[1].flags & RDPUDP_FLAG_CWR, 0);

    /* Then the retransmit timer, with the minimum for version 2 */
    timeout = rdpeudp_conn_get_timeout(conn, now);
    ck_assert_int_eq(timeout, 300);

    for (i = 0; i < 5; ++i)
    {
        now += (unsigned int)rdpeudp_conn_get_timeout(conn, now);
        rdpeudp_conn_check_timers(conn, now);
        ck_assert_int_eq(rdpeudp_conn_get_state(conn), RDPEUDP_ESTABLISHED);
        ck_assert_uint_eq(sent[sent_count - 1].seq, SERVER_ISN + 1);
        ck_assert_uint_eq(sent[sent_count - 1].flags & RDPUDP_FLAG_CWR,
                          RDPUDP_FLAG_CWR);
    }
    /* Time-outs double */
    ck_assert_int_eq(rdpeudp_conn_get_timeout(conn, now), 300 * 32);
    now += (unsigned int)rdpeudp_conn_get_timeout(conn, now);
    rdpeudp_conn_check_timers(conn, now);
    ck_assert_int_eq(rdpeudp_conn_get_state(conn), RDPEUDP_CLOSED);
}
END_TEST

START_TEST(test_send__closed_refuses_data)
{
    establish(RDPUDP_PROTOCOL_VERSION_2);
    rdpeudp_conn_close(conn, "test");
    ck_assert_int_ne(rdpeudp_conn_send(conn, "x", 1, 20), 0);
    ck_assert_int_eq(sent_count, 0);
}
END_TEST

START_TEST(test_send__congestion_notification_halves_window)
{
    char buf[30000];
    unsigned char v[1];
    int before;

    establish(RDPUDP_PROTOCOL_VERSION_2);
    fill(buf, sizeof(buf));
    rdpeudp_conn_send(conn, buf, sizeof(buf), 100);
    ck_assert_int_eq(sent_count, 10);

    /* The client acks the first two, reporting congestion */
    v[0] = elem(1, 2);
    before = sent_count;
    client_send(RDPUDP_FLAG_CN, SERVER_ISN + 2, 64, v, 1, 0, NULL, 0, 150);
    /* 8 in flight: the window is now 4, so nothing more goes */
    ck_assert_int_eq(sent_count, before);

    /* More acks let data flow again, and the next packet carries CWR */
    v[0] = elem(1, 8);
    client_send(0, SERVER_ISN + 10, 64, v, 1, 0, NULL, 0, 200);
    ck_assert_int_gt(sent_count, before);
    ck_assert_uint_eq(sent[before].flags & RDPUDP_FLAG_CWR, RDPUDP_FLAG_CWR);
}
END_TEST

START_TEST(test_keepalive_and_idle_close)
{
    unsigned int now = 10;

    establish(RDPUDP_PROTOCOL_VERSION_2);
    /* The SYN+ACK went at 0 */
    ck_assert_int_eq(rdpeudp_conn_get_timeout(conn, now), 16000 - 10);
    now = 16000;
    rdpeudp_conn_check_timers(conn, now);
    ck_assert_int_eq(sent_count, 1);
    ck_assert_uint_eq(sent[0].flags, RDPUDP_FLAG_ACK);

    /* Nothing from the client for 65 seconds */
    while (rdpeudp_conn_get_state(conn) == RDPEUDP_ESTABLISHED &&
            now < 100000)
    {
        now += (unsigned int)rdpeudp_conn_get_timeout(conn, now);
        rdpeudp_conn_check_timers(conn, now);
    }
    ck_assert_int_eq(rdpeudp_conn_get_state(conn), RDPEUDP_CLOSED);
    ck_assert_uint_eq(now, 10 + 65000);
    ck_assert_int_eq(last_state, RDPEUDP_CLOSED);
}
END_TEST

START_TEST(test_ignores_garbage)
{
    char junk[5] = {1, 2, 3, 4, 5};
    const unsigned char bad_vector[12] =
    {
        0, 0, 0x03, 0xe8, 0, 64, 0, RDPUDP_FLAG_ACK, 0x08, 0x00, 0, 0
    };

    establish(RDPUDP_PROTOCOL_VERSION_2);
    rdpeudp_conn_recv(conn, junk, sizeof(junk), 20);
    /* uAckVectorSize says 2048, but the datagram ends */
    rdpeudp_conn_recv(conn, (const char *)bad_vector, sizeof(bad_vector),
                      20);
    ck_assert_int_eq(rdpeudp_conn_get_state(conn), RDPEUDP_ESTABLISHED);
    ck_assert_int_eq(sent_count, 0);
}
END_TEST

START_TEST(test_sequence_wraparound)
{
    struct rdpeudp_syn syn = {0};
    static const unsigned char no_vector[1] = {0};
    char buf[5000];
    unsigned char v[1];

    syn.flags = RDPUDP_FLAG_SYN | RDPUDP_FLAG_SYNEX;
    syn.receive_window = 64;
    syn.initial_sequence_number = 0xfffffffe;
    syn.up_stream_mtu = RDPUDP_MAX_MTU;
    syn.down_stream_mtu = RDPUDP_MAX_MTU;
    syn.version = RDPUDP_PROTOCOL_VERSION_2;
    conn = rdpeudp_conn_accept(&syn, 0xfffffffd, 0, &callbacks, NULL);
    client_send(0, 0xfffffffd, 64, no_vector, 0, 0, NULL, 0, 10);
    sent_count = 0;

    client_data(0xfffffffd, 0xffffffff, "a", 20);
    client_data(0xfffffffd, 0, "b", 30);
    client_data(0xfffffffd, 1, "c", 40);
    ck_assert_int_eq(delivered_len, 3);
    ck_assert_mem_eq(delivered, "abc", 3);

    fill(buf, sizeof(buf));
    sent_count = 0;
    rdpeudp_conn_send(conn, buf, 1100 * 4, 50);
    ck_assert_int_eq(sent_count, 4);
    ck_assert_uint_eq(sent[0].seq, 0xfffffffe);
    ck_assert_uint_eq(sent[3].seq, 1);
    v[0] = elem(1, 4);
    client_send(0, 1, 64, v, 1, 0, NULL, 0, 60);
    ck_assert_uint_eq(rdpeudp_conn_get_send_queue_bytes(conn), 0);
    /* Everything is acked: only the keepalive timer is left */
    ck_assert_int_eq(rdpeudp_conn_get_timeout(conn, 60), 16000 - 10);
}
END_TEST

/*****************************************************************************/
Suite *
make_suite_test_xrdp_rdpeudp_conn(void)
{
    Suite *s;
    TCase *tc;

    s = suite_create("xrdp_rdpeudp_conn");

    tc = tcase_create("handshake");
    tcase_add_checked_fixture(tc, setup, teardown);
    tcase_add_test(tc, test_handshake__synack);
    tcase_add_test(tc, test_handshake__version_1_without_synex);
    tcase_add_test(tc, test_handshake__version_3_answered_with_2);
    tcase_add_test(tc, test_handshake__lossy_rejected);
    tcase_add_test(tc, test_handshake__established_on_ack);
    tcase_add_test(tc, test_handshake__repeated_syn_answered);
    tcase_add_test(tc, test_handshake__synack_retried_then_closed);
    suite_add_tcase(s, tc);

    tc = tcase_create("receive");
    tcase_add_checked_fixture(tc, setup, teardown);
    tcase_add_test(tc, test_recv__in_order);
    tcase_add_test(tc, test_recv__first_seq_equal_to_isn);
    tcase_add_test(tc, test_recv__out_of_order);
    tcase_add_test(tc, test_recv__duplicate_ignored_and_acked);
    tcase_add_test(tc, test_recv__outside_window_dropped);
    tcase_add_test(tc, test_recv__ack_of_acks_shortens_vector);
    tcase_add_test(tc, test_recv__delayed_ack);
    tcase_add_test(tc, test_recv__congestion_notification_until_cwr);
    suite_add_tcase(s, tc);

    tc = tcase_create("send");
    tcase_add_checked_fixture(tc, setup, teardown);
    tcase_add_test(tc, test_send__fragments_and_window);
    tcase_add_test(tc, test_send__respects_peer_window);
    tcase_add_test(tc, test_send__waits_for_client_to_read);
    tcase_add_test(tc, test_send__probes_closed_window);
    tcase_add_test(tc, test_send__tail_loss_probe);
    tcase_add_test(tc, test_send__fast_retransmit);
    tcase_add_test(tc, test_send__mstsc_reordered_acks);
    tcase_add_test(tc, test_send__retransmit_timer_then_close);
    tcase_add_test(tc, test_send__closed_refuses_data);
    tcase_add_test(tc, test_send__congestion_notification_halves_window);
    suite_add_tcase(s, tc);

    tc = tcase_create("other");
    tcase_add_checked_fixture(tc, setup, teardown);
    tcase_add_test(tc, test_keepalive_and_idle_close);
    tcase_add_test(tc, test_ignores_garbage);
    tcase_add_test(tc, test_sequence_wraparound);
    suite_add_tcase(s, tc);

    return s;
}
