#if defined(HAVE_CONFIG_H)
#include "config_ac.h"
#endif

#include <sys/socket.h>
#include <openssl/ssl.h>

#include "libxrdp.h"
#include "ms-rdpemt.h"
#include "ms-rdpeudp.h"
#include "os_calls.h"
#include "xrdp_rdpemt.h"

#include "test_libxrdp.h"

/* Tests for the [MS-RDPEMT] connection: a simulated client runs
 * [MS-RDPEUDP], TLS and the tunnel against it over a socketpair */

#define CLIENT_ISN 7000u
#define REQUEST_ID 7u

static const char cookie[MULTITRANSPORT_COOKIE_LEN] =
{
    (char)0xe2, (char)0xf0, (char)0xd1, 0x08, 0x56, 0x7f, (char)0xb4, 0x3a,
    (char)0xdc, (char)0xf4, (char)0xb3, (char)0xdc, 0x16, (char)0x92, 0x1e, 0x3a
};

static int client_sck;
static struct xrdp_rdpemt *emt;
static SSL_CTX *client_ctx;
static SSL *client_ssl;
static BIO *client_in;
static BIO *client_out;

/* Client side [MS-RDPEUDP] state */
static unsigned int server_isn;
static unsigned int client_seq; /* Last Source sequence number sent */
static unsigned int server_highest; /* Highest Source Packet received */
static unsigned int server_reset; /* The server's last snResetSeqNum */
static int data_datagrams; /* From the server */
static int whole_records; /* Data datagrams holding exactly one record */

/* Plaintext the client received */
static char plain[8192];
static int plain_len;

/* Tunnel Data PDU payloads the server received */
static char tunnel_in[256];
static int tunnel_in_len;
static int tunnel_in_pdus;

static struct source_info si;

static void
tunnel_data(void *user, const char *data, int len)
{
    ck_assert_ptr_eq(user, &tunnel_in);
    ck_assert_int_le(tunnel_in_len + len, (int)sizeof(tunnel_in));
    g_memcpy(tunnel_in + tunnel_in_len, data, len);
    tunnel_in_len += len;
    ++tunnel_in_pdus;
}

/*****************************************************************************/
static void
setup(void)
{
    int sv[2];
    int i;
    int bufsize = 512 * 1024;
    struct rdpeudp_syn syn = {0};
    struct xrdp_rdpemt_params params = {0};

    ck_assert_int_eq(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv), 0);
    client_sck = sv[0];
    /* Room for a full send window, so nothing is dropped. FreeBSD's
     * default for datagram sockets is far smaller */
    for (i = 0; i < 2; ++i)
    {
        setsockopt(sv[i], SOL_SOCKET, SO_SNDBUF, &bufsize, sizeof(bufsize));
        setsockopt(sv[i], SOL_SOCKET, SO_RCVBUF, &bufsize, sizeof(bufsize));
    }

    syn.flags = RDPUDP_FLAG_SYN | RDPUDP_FLAG_SYNEX;
    syn.receive_window = 64;
    syn.initial_sequence_number = CLIENT_ISN;
    syn.up_stream_mtu = RDPUDP_MAX_MTU;
    syn.down_stream_mtu = RDPUDP_MAX_MTU;
    syn.version = RDPUDP_PROTOCOL_VERSION_2;

    params.key_file = TEST_DATA_DIR "/test_rdpemt_key.pem";
    params.cert_file = TEST_DATA_DIR "/test_rdpemt_cert.pem";
    params.ssl_protocols = 0;
    params.tls_ciphers = "";
    params.request_id = REQUEST_ID;
    params.cookie = cookie;
    params.tunnel_data = tunnel_data;
    params.user = &tunnel_in;
    params.si = &si;
    emt = xrdp_rdpemt_create(sv[1], &syn, &params);
    ck_assert_ptr_nonnull(emt);

    client_ctx = SSL_CTX_new(SSLv23_client_method());
    ck_assert_ptr_nonnull(client_ctx);
    client_ssl = SSL_new(client_ctx);
    client_in = BIO_new(BIO_s_mem());
    client_out = BIO_new(BIO_s_mem());
    BIO_set_mem_eof_return(client_in, -1);
    SSL_set_bio(client_ssl, client_in, client_out);
    SSL_set_connect_state(client_ssl);

    client_seq = CLIENT_ISN;
    server_highest = 0;
    data_datagrams = 0;
    whole_records = 0;
    plain_len = 0;
    tunnel_in_len = 0;
    tunnel_in_pdus = 0;
    g_memset(&si, 0, sizeof(si));
}

/*****************************************************************************/
static void
teardown(void)
{
    xrdp_rdpemt_delete(emt, NULL);
    SSL_free(client_ssl);
    SSL_CTX_free(client_ctx);
    g_sck_close(client_sck);
}

/*****************************************************************************/
static void
put_be32(unsigned char *p, unsigned int v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

static unsigned int
get_be32(const unsigned char *p)
{
    return ((unsigned int)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

/*****************************************************************************/
/* Sends a client datagram: an ACK of everything up to server_highest,
 * and optionally a Source Packet */
static void
client_send(const char *payload, int len)
{
    unsigned char d[2048];
    int pos = 0;
    int flags = RDPUDP_FLAG_ACK;

    if (payload != NULL)
    {
        flags |= RDPUDP_FLAG_DATA;
    }
    put_be32(d, server_highest);
    d[4] = 0;
    d[5] = 64; /* uReceiveWindowSize */
    d[6] = (unsigned char)(flags >> 8);
    d[7] = (unsigned char)flags;
    /* Everything after the server's reset point has arrived. Newest
     * first, n + 1 packets per element, as mstsc sends them */
    {
        unsigned int left = server_highest - server_reset;
        int count = 0;

        pos = 10;
        while (left > 0)
        {
            unsigned int run = (left > 64) ? 64 : left;
            ck_assert_int_lt(count, 512);
            d[pos++] = (unsigned char)(run - 1);
            left -= run;
            ++count;
        }
        d[8] = (unsigned char)(count >> 8);
        d[9] = (unsigned char)count;
        while ((pos & 3) != 0)
        {
            d[pos++] = 0;
        }
    }
    if (payload != NULL)
    {
        ++client_seq;
        put_be32(d + pos, client_seq); /* snCoded */
        put_be32(d + pos + 4, client_seq); /* snSourceStart */
        pos += 8;
        g_memcpy(d + pos, payload, len);
        pos += len;
    }
    ck_assert_int_eq(send(client_sck, d, pos, 0), pos);
}

/*****************************************************************************/
/* Sends the client's TLS output as Source Packets */
static void
client_flush_tls(void)
{
    char buf[1000];
    int len;

    while ((len = BIO_read(client_out, buf, sizeof(buf))) > 0)
    {
        client_send(buf, len);
    }
}

/*****************************************************************************/
/* Reads the server's datagrams. Returns how many were read */
static int
client_recv(void)
{
    unsigned char d[2048];
    int len;
    int count = 0;
    int flags;
    int pos;

    while (g_sck_can_recv(client_sck, 0))
    {
        len = (int)recv(client_sck, d, sizeof(d), 0);
        ck_assert_int_gt(len, 8);
        ++count;
        flags = (d[6] << 8) | d[7];
        if ((flags & RDPUDP_FLAG_SYN) != 0)
        {
            server_isn = get_be32(d + 8);
            server_highest = server_isn;
            server_reset = server_isn;
            continue;
        }
        pos = 8;
        if ((flags & RDPUDP_FLAG_ACK) != 0)
        {
            int size = (d[pos] << 8) | d[pos + 1];
            pos += (2 + size + 3) & ~3;
        }
        if ((flags & RDPUDP_FLAG_ACK_OF_ACKS) != 0)
        {
            server_reset = get_be32(d + pos);
            pos += 4;
        }
        if ((flags & RDPUDP_FLAG_DATA) != 0)
        {
            unsigned int seq = get_be32(d + pos + 4);
            int payload = len - (pos + 8);
            const unsigned char *p = d + pos + 8;

            pos += 8;
            if ((int)(seq - server_highest) <= 0)
            {
                continue; /* A retransmission, if a test ran slowly */
            }
            /* No loss on a socketpair: packets come in order */
            ck_assert_uint_eq(seq, server_highest + 1);
            server_highest = seq;
            ++data_datagrams;
            if (payload >= 5 && 5 + ((p[3] << 8) | p[4]) == payload)
            {
                ++whole_records;
            }
            BIO_write(client_in, p, payload);
        }
    }
    return count;
}

/*****************************************************************************/
/* Runs both sides until neither has anything to do */
static void
run(void)
{
    int i;
    int status;
    char buf[1024];

    for (i = 0; i < 100; ++i)
    {
        int busy = 0;

        xrdp_rdpemt_check_wait_objs(emt);
        if (client_recv() > 0)
        {
            busy = 1;
            client_send(NULL, 0); /* Acknowledge */
        }
        if (!SSL_is_init_finished(client_ssl))
        {
            SSL_do_handshake(client_ssl);
        }
        else
        {
            while ((status = SSL_read(client_ssl, buf, sizeof(buf))) > 0)
            {
                ck_assert_int_le(plain_len + status, (int)sizeof(plain));
                g_memcpy(plain + plain_len, buf, status);
                plain_len += status;
            }
        }
        if (BIO_ctrl_pending(client_out) > 0)
        {
            busy = 1;
            client_flush_tls();
        }
        if (!busy && !g_sck_can_recv(client_sck, 0))
        {
            xrdp_rdpemt_check_wait_objs(emt);
            if (!g_sck_can_recv(client_sck, 0))
            {
                break;
            }
        }
    }
}

/*****************************************************************************/
/* Completes the [MS-RDPEUDP] handshake and TLS */
static void
connect_tls(void)
{
    client_recv(); /* SYN+ACK */
    client_send(NULL, 0);
    xrdp_rdpemt_check_wait_objs(emt);
    SSL_do_handshake(client_ssl);
    client_flush_tls();
    run();
    ck_assert_int_eq(SSL_is_init_finished(client_ssl), 1);
    ck_assert_int_eq(xrdp_rdpemt_get_state(emt), RDPEMT_WAIT_CREATE_REQUEST);
}

/*****************************************************************************/
static void
send_create_request(unsigned int request_id, const char *c)
{
    char pdu[RDPTUNNEL_HEADER_SIZE + RDPTUNNEL_CREATEREQUEST_SIZE] = {0};

    pdu[0] = RDPTUNNEL_ACTION_CREATEREQUEST;
    pdu[1] = RDPTUNNEL_CREATEREQUEST_SIZE;
    pdu[3] = RDPTUNNEL_HEADER_SIZE;
    pdu[4] = (char)request_id;
    pdu[5] = (char)(request_id >> 8);
    pdu[6] = (char)(request_id >> 16);
    pdu[7] = (char)(request_id >> 24);
    g_memcpy(pdu + 12, c, MULTITRANSPORT_COOKIE_LEN);
    ck_assert_int_eq(SSL_write(client_ssl, pdu, sizeof(pdu)), sizeof(pdu));
    client_flush_tls();
    run();
}

/*****************************************************************************/
START_TEST(test_parse_header__spec_examples)
{
    /* [MS-RDPEMT] 4.1 and 4.2 */
    static const char request[4] = {0x00, 0x18, 0x00, 0x04};
    static const char response[4] = {0x01, 0x04, 0x00, 0x04};
    struct rdpemt_header h;

    ck_assert_int_eq(xrdp_rdpemt_parse_header(request, 4, &h), 28);
    ck_assert_int_eq(h.action, RDPTUNNEL_ACTION_CREATEREQUEST);
    ck_assert_int_eq(h.flags, 0);
    ck_assert_int_eq(h.payload_length, 24);
    ck_assert_int_eq(h.header_length, 4);

    ck_assert_int_eq(xrdp_rdpemt_parse_header(response, 4, &h), 8);
    ck_assert_int_eq(h.action, RDPTUNNEL_ACTION_CREATERESPONSE);
}
END_TEST

START_TEST(test_parse_header__subheaders_and_errors)
{
    static const char data[6] = {0x22, 0x10, 0x01, 0x06, 0x02, 0x00};
    static const char bad[4] = {0x02, 0x00, 0x00, 0x03};
    struct rdpemt_header h;

    ck_assert_int_eq(xrdp_rdpemt_parse_header(data, 6, &h), 6 + 0x110);
    ck_assert_int_eq(h.action, RDPTUNNEL_ACTION_DATA);
    ck_assert_int_eq(h.flags, 2);
    ck_assert_int_eq(h.header_length, 6);
    ck_assert_int_eq(xrdp_rdpemt_parse_header(data, 3, &h), 0);
    ck_assert_int_eq(xrdp_rdpemt_parse_header(bad, 4, &h), -1);
}
END_TEST

START_TEST(test_tls_handshake)
{
    connect_tls();
    /* Each TLS record from the server is in its own datagram. LibreSSL
     * can't limit the size of handshake records, so those may span
     * datagrams there */
    ck_assert_int_gt(data_datagrams, 0);
#if !defined(LIBRESSL_VERSION_NUMBER)
    ck_assert_int_eq(whole_records, data_datagrams);
#endif
}
END_TEST

START_TEST(test_tunnel_create__accepted)
{
    static const char expected[8] = {0x01, 0x04, 0x00, 0x04, 0, 0, 0, 0};

    connect_tls();
    send_create_request(REQUEST_ID, cookie);
    ck_assert_int_eq(xrdp_rdpemt_get_state(emt), RDPEMT_TUNNEL_OPEN);
    /* [MS-RDPEMT] 4.2 */
    ck_assert_int_eq(plain_len, sizeof(expected));
    ck_assert_mem_eq(plain, expected, sizeof(expected));
}
END_TEST

START_TEST(test_tunnel_create__wrong_cookie)
{
    char wrong[MULTITRANSPORT_COOKIE_LEN];

    g_memcpy(wrong, cookie, sizeof(wrong));
    wrong[15] ^= 1;
    connect_tls();
    send_create_request(REQUEST_ID, wrong);
    ck_assert_int_eq(xrdp_rdpemt_get_state(emt), RDPEMT_CLOSED);
    ck_assert_int_eq(plain_len, 0);
}
END_TEST

START_TEST(test_tunnel_create__wrong_request_id)
{
    connect_tls();
    send_create_request(REQUEST_ID + 1, cookie);
    ck_assert_int_eq(xrdp_rdpemt_get_state(emt), RDPEMT_CLOSED);
}
END_TEST

START_TEST(test_tunnel__data_before_create_closes)
{
    static const char pdu[6] = {RDPTUNNEL_ACTION_DATA, 2, 0, 4, 'h', 'i'};

    connect_tls();
    ck_assert_int_eq(SSL_write(client_ssl, pdu, sizeof(pdu)), sizeof(pdu));
    client_flush_tls();
    run();
    ck_assert_int_eq(xrdp_rdpemt_get_state(emt), RDPEMT_CLOSED);
}
END_TEST

START_TEST(test_tunnel__pdu_split_across_records)
{
    char pdu[RDPTUNNEL_HEADER_SIZE + RDPTUNNEL_CREATEREQUEST_SIZE] = {0};

    connect_tls();
    pdu[0] = RDPTUNNEL_ACTION_CREATEREQUEST;
    pdu[1] = RDPTUNNEL_CREATEREQUEST_SIZE;
    pdu[3] = RDPTUNNEL_HEADER_SIZE;
    pdu[4] = REQUEST_ID;
    g_memcpy(pdu + 12, cookie, MULTITRANSPORT_COOKIE_LEN);
    /* Two TLS records, in two datagrams */
    ck_assert_int_eq(SSL_write(client_ssl, pdu, 3), 3);
    client_flush_tls();
    run();
    ck_assert_int_eq(xrdp_rdpemt_get_state(emt), RDPEMT_WAIT_CREATE_REQUEST);
    ck_assert_int_eq(SSL_write(client_ssl, pdu + 3, sizeof(pdu) - 3),
                     sizeof(pdu) - 3);
    client_flush_tls();
    run();
    ck_assert_int_eq(xrdp_rdpemt_get_state(emt), RDPEMT_TUNNEL_OPEN);
}
END_TEST

START_TEST(test_tunnel__send_data)
{
    static char big[3000];
    int i;
    int pos;

    connect_tls();
    send_create_request(REQUEST_ID, cookie);
    plain_len = 0;
    data_datagrams = 0;
    whole_records = 0;

    for (i = 0; i < (int)sizeof(big); ++i)
    {
        big[i] = (char)i;
    }
    /* Small PDUs are packed, a big one takes several records */
    ck_assert_int_eq(xrdp_rdpemt_send_data(emt, "abc", 3), 0);
    ck_assert_int_eq(xrdp_rdpemt_send_data(emt, "de", 2), 0);
    ck_assert_int_eq(xrdp_rdpemt_send_data(emt, big, sizeof(big)), 0);
    ck_assert_int_eq(xrdp_rdpemt_send_data(emt, "f", 1), 0);
    xrdp_rdpemt_flush(emt);
    run();

    ck_assert_int_eq(plain_len, 4 * RDPTUNNEL_HEADER_SIZE + 6 + sizeof(big));
    ck_assert_mem_eq(plain, "\x02\x03\x00\x04" "abc" "\x02\x02\x00\x04" "de",
                     4 + 3 + 4 + 2);
    pos = 4 + 3 + 4 + 2;
    ck_assert_mem_eq(plain + pos, "\x02\xb8\x0b\x04", 4); /* 3000 bytes */
    ck_assert_mem_eq(plain + pos + 4, big, sizeof(big));
    pos += 4 + sizeof(big);
    ck_assert_mem_eq(plain + pos, "\x02\x01\x00\x04" "f", 5);
    /* Each datagram still holds one whole record */
    ck_assert_int_ge(data_datagrams, 3);
    ck_assert_int_eq(whole_records, data_datagrams);
}
END_TEST

START_TEST(test_tunnel__send_data_needs_open_tunnel)
{
    connect_tls();
    ck_assert_int_ne(xrdp_rdpemt_send_data(emt, "abc", 3), 0);
}
END_TEST

START_TEST(test_tunnel__recv_data)
{
    /* The second PDU has a 2-byte subheader, which isn't passed on */
    static const char pdus[] =
    {
        RDPTUNNEL_ACTION_DATA, 2, 0, 4, 'h', 'i',
        RDPTUNNEL_ACTION_DATA, 3, 0, 6, 2, 0x7f, 'y', 'o', 'u'
    };

    connect_tls();
    send_create_request(REQUEST_ID, cookie);
    ck_assert_int_eq(SSL_write(client_ssl, pdus, sizeof(pdus)), sizeof(pdus));
    client_flush_tls();
    run();
    ck_assert_int_eq(xrdp_rdpemt_get_state(emt), RDPEMT_TUNNEL_OPEN);
    ck_assert_int_eq(tunnel_in_pdus, 2);
    ck_assert_int_eq(tunnel_in_len, 5);
    ck_assert_mem_eq(tunnel_in, "hiyou", 5);
}
END_TEST

/* Reads and acknowledges the server's datagrams, without decrypting */
static void
client_drain(void)
{
    int i;

    for (i = 0; i < 100000; ++i)
    {
        xrdp_rdpemt_check_wait_objs(emt);
        if (client_recv() == 0)
        {
            break;
        }
        client_send(NULL, 0);
        (void)BIO_reset(client_in);
    }
}

START_TEST(test_backpressure__charges_source_until_drained)
{
    static char chunk[1500];
    int i;
    int backlog;

    connect_tls();
    send_create_request(REQUEST_ID, cookie);

    /* The client acknowledges nothing: 12 MB is more than the
     * [MS-RDPEUDP] send queue may hold, yet the tunnel stays open */
    si.cur_source = XRDP_SOURCE_CHANSRV;
    for (i = 0; i < 8000; ++i)
    {
        ck_assert_int_eq(xrdp_rdpemt_send_data(emt, chunk, sizeof(chunk)), 0);
    }
    xrdp_rdpemt_flush(emt);
    si.cur_source = XRDP_SOURCE_NONE;
    ck_assert_int_eq(xrdp_rdpemt_get_state(emt), RDPEMT_TUNNEL_OPEN);

    /* All but about 1 MB is charged to chansrv. Charges count plaintext,
     * and the backlog is mostly ciphertext, a few percent bigger */
    backlog = xrdp_rdpemt_get_backlog(emt);
    ck_assert_int_gt(backlog, 11 * 1024 * 1024);
    ck_assert_int_le(si.source[XRDP_SOURCE_CHANSRV], backlog - 1024 * 1024);
    ck_assert_int_ge(si.source[XRDP_SOURCE_CHANSRV],
                     (backlog - 1024 * 1024) / 100 * 95);

    /* Once the client reads it all, nothing is charged */
    client_drain();
    ck_assert_int_eq(xrdp_rdpemt_get_state(emt), RDPEMT_TUNNEL_OPEN);
    ck_assert_int_eq(xrdp_rdpemt_get_backlog(emt), 0);
    ck_assert_int_eq(si.source[XRDP_SOURCE_CHANSRV], 0);
}
END_TEST

START_TEST(test_backpressure__not_charged_to_client_or_none)
{
    static char chunk[1500];
    int i;

    connect_tls();
    send_create_request(REQUEST_ID, cookie);
    for (i = 0; i < 2000; ++i)
    {
        si.cur_source = (i & 1) ? XRDP_SOURCE_CLIENT : XRDP_SOURCE_NONE;
        ck_assert_int_eq(xrdp_rdpemt_send_data(emt, chunk, sizeof(chunk)), 0);
    }
    xrdp_rdpemt_flush(emt);
    ck_assert_int_gt(xrdp_rdpemt_get_backlog(emt), 2 * 1024 * 1024);
    for (i = 0; i < XRDP_SOURCE_MAX_COUNT; ++i)
    {
        ck_assert_int_eq(si.source[i], 0);
    }
}
END_TEST

START_TEST(test_backpressure__delete_releases_charges)
{
    static char chunk[1500];
    int i;

    connect_tls();
    send_create_request(REQUEST_ID, cookie);
    si.cur_source = XRDP_SOURCE_MOD;
    for (i = 0; i < 2000; ++i)
    {
        ck_assert_int_eq(xrdp_rdpemt_send_data(emt, chunk, sizeof(chunk)), 0);
    }
    ck_assert_int_gt(si.source[XRDP_SOURCE_MOD], 0);
    xrdp_rdpemt_delete(emt, NULL);
    emt = NULL;
    ck_assert_int_eq(si.source[XRDP_SOURCE_MOD], 0);
}
END_TEST

START_TEST(test_tls_garbage_closes)
{
    static const char junk[] = "this is not a ClientHello";

    client_recv(); /* SYN+ACK */
    client_send(NULL, 0);
    client_send(junk, sizeof(junk));
    xrdp_rdpemt_check_wait_objs(emt);
    ck_assert_int_eq(xrdp_rdpemt_get_state(emt), RDPEMT_CLOSED);
}
END_TEST

/*****************************************************************************/
Suite *
make_suite_test_xrdp_rdpemt(void)
{
    Suite *s;
    TCase *tc;

    s = suite_create("xrdp_rdpemt");

    tc = tcase_create("header");
    tcase_add_test(tc, test_parse_header__spec_examples);
    tcase_add_test(tc, test_parse_header__subheaders_and_errors);
    suite_add_tcase(s, tc);

    tc = tcase_create("connection");
    tcase_add_checked_fixture(tc, setup, teardown);
    tcase_add_test(tc, test_tls_handshake);
    tcase_add_test(tc, test_tunnel_create__accepted);
    tcase_add_test(tc, test_tunnel_create__wrong_cookie);
    tcase_add_test(tc, test_tunnel_create__wrong_request_id);
    tcase_add_test(tc, test_tunnel__data_before_create_closes);
    tcase_add_test(tc, test_tunnel__pdu_split_across_records);
    tcase_add_test(tc, test_tunnel__send_data);
    tcase_add_test(tc, test_tunnel__send_data_needs_open_tunnel);
    tcase_add_test(tc, test_tunnel__recv_data);
    tcase_add_test(tc, test_backpressure__charges_source_until_drained);
    tcase_add_test(tc, test_backpressure__not_charged_to_client_or_none);
    tcase_add_test(tc, test_backpressure__delete_releases_charges);
    tcase_add_test(tc, test_tls_garbage_closes);
    suite_add_tcase(s, tc);

    return s;
}
