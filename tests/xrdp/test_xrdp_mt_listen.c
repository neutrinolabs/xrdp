#if defined(HAVE_CONFIG_H)
#include "config_ac.h"
#endif

#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <unistd.h>

#include "test_xrdp.h"
#include "xrdp.h"
#include "ms-rdpeudp.h"

/* Tests for routing [MS-RDPEUDP] SYNs from the UDP listener to child
 * processes, over real loopback sockets */

#define CHILD_PID 4242

static struct xrdp_mt_listen *mt;
static int udp_port; /* The listener's port */
static int tcp_scks[3]; /* listening, client, server ends */
static int child_ctrl_sck; /* The child's end of the socketpair */
static struct xrdp_mt_fork_info info;

/*****************************************************************************/
static int
local_port(int sck)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    ck_assert_int_eq(getsockname(sck, (struct sockaddr *)&addr, &len), 0);
    return ntohs(addr.sin_port);
}

/*****************************************************************************/
static void
loopback_addr(struct sockaddr_in *addr, int port)
{
    g_memset(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_port = htons(port);
    addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
}

/*****************************************************************************/
/* Makes a TCP connection over loopback, standing in for the RDP client's
 * main connection. The child's client IP comes from it */
static void
make_tcp_connection(void)
{
    struct sockaddr_in addr;

    tcp_scks[0] = socket(AF_INET, SOCK_STREAM, 0);
    loopback_addr(&addr, 0);
    ck_assert_int_eq(bind(tcp_scks[0], (struct sockaddr *)&addr,
                          sizeof(addr)), 0);
    ck_assert_int_eq(listen(tcp_scks[0], 1), 0);
    loopback_addr(&addr, local_port(tcp_scks[0]));
    tcp_scks[1] = socket(AF_INET, SOCK_STREAM, 0);
    ck_assert_int_eq(connect(tcp_scks[1], (struct sockaddr *)&addr,
                             sizeof(addr)), 0);
    tcp_scks[2] = accept(tcp_scks[0], NULL, NULL);
    ck_assert_int_ge(tcp_scks[2], 0);
}

/*****************************************************************************/
static void
setup(void)
{
    intptr_t objs[4];
    int count = 0;

    mt = xrdp_mt_listen_create();
    ck_assert_ptr_nonnull(mt);
    ck_assert_int_eq(xrdp_mt_listen_add(mt, TRANS_MODE_TCP4,
                                        "127.0.0.1", "0"), 0);
    ck_assert_int_eq(xrdp_mt_listen_count(mt), 1);
    ck_assert_int_eq(xrdp_mt_listen_get_wait_objs(mt, objs, &count, 4), 0);
    ck_assert_int_eq(count, 1);
    udp_port = local_port((int)objs[0]);

    /* Pretend to fork a child */
    make_tcp_connection();
    ck_assert_int_eq(xrdp_mt_listen_prefork(mt, &info), 0);
    child_ctrl_sck = dup(info.ctrl_scks[1]);
    xrdp_mt_listen_postfork_parent(mt, &info, CHILD_PID, tcp_scks[2]);
}

/*****************************************************************************/
static void
teardown(void)
{
    int i;

    xrdp_mt_listen_delete(mt);
    g_sck_close(child_ctrl_sck);
    for (i = 0; i < 3; ++i)
    {
        g_sck_close(tcp_scks[i]);
    }
}

/*****************************************************************************/
/* Returns a UDP client socket on loopback */
static int
make_client(void)
{
    struct sockaddr_in addr;
    int sck = socket(AF_INET, SOCK_DGRAM, 0);

    loopback_addr(&addr, udp_port);
    ck_assert_int_eq(connect(sck, (struct sockaddr *)&addr,
                             sizeof(addr)), 0);
    return sck;
}

/*****************************************************************************/
/* Sends a client SYN, of the given version, with a cookie hash for
 * version 3 */
static void
send_syn(int sck, int version, const char *cookie)
{
    struct stream *s;

    make_stream(s);
    init_stream(s, RDPUDP_MAX_MTU);
    out_uint32_be(s, RDPUDP_SYN_SOURCE_ACK);
    out_uint16_be(s, 64);
    out_uint16_be(s, RDPUDP_FLAG_SYN | RDPUDP_FLAG_SYNEX);
    out_uint32_be(s, 1000); /* snInitialSequenceNumber */
    out_uint16_be(s, RDPUDP_MAX_MTU);
    out_uint16_be(s, RDPUDP_MAX_MTU);
    out_uint16_be(s, RDPUDP_VERSION_INFO_VALID);
    out_uint16_be(s, version);
    if (version == RDPUDP_PROTOCOL_VERSION_3)
    {
        char hash[RDPUDP_COOKIE_HASH_SIZE];
        ck_assert_int_eq(libxrdp_rdpeudp_cookie_hash(cookie, hash), 0);
        out_uint8a(s, hash, sizeof(hash));
    }
    out_uint8s(s, RDPUDP_MAX_MTU - (int)(s->p - s->data));
    s_mark_end(s);
    ck_assert_int_eq(send(sck, s->data, RDPUDP_MAX_MTU, 0), RDPUDP_MAX_MTU);
    free_stream(s);
}

/*****************************************************************************/
/* Waits for a socket to be readable */
static int
wait_readable(int sck, int timeout_ms)
{
    struct pollfd pfd = {sck, POLLIN, 0};
    return poll(&pfd, 1, timeout_ms) == 1;
}

/*****************************************************************************/
/* Lets the listener process what's queued */
static void
run_listener(void)
{
    intptr_t objs[4];
    int count = 0;

    xrdp_mt_listen_get_wait_objs(mt, objs, &count, 4);
    wait_readable((int)objs[0], 1000);
    xrdp_mt_listen_check_wait_objs(mt);
}

/*****************************************************************************/
/* Checks the child got the client: the SYN arrives with a socket connected
 * to the client, which works both ways */
static void
check_child_gets_client(int client)
{
    char data[2048];
    int udp_sck = -1;
    int len;

    ck_assert(wait_readable(child_ctrl_sck, 1000));
    len = xrdp_mt_listen_child_recv(child_ctrl_sck, data, sizeof(data),
                                    &udp_sck);
    ck_assert_int_eq(len, RDPUDP_MAX_MTU);
    ck_assert_int_ge(udp_sck, 0);

    /* Server to client */
    ck_assert_int_eq(send(udp_sck, "ping", 4, 0), 4);
    ck_assert(wait_readable(client, 1000));
    ck_assert_int_eq(recv(client, data, sizeof(data), 0), 4);
    ck_assert_int_eq(g_memcmp(data, "ping", 4), 0);

    /* Client to server: arrives on the child's socket, not the listener */
    ck_assert_int_eq(send(client, "pong", 4, 0), 4);
    ck_assert(wait_readable(udp_sck, 1000));
    ck_assert_int_eq(recv(udp_sck, data, sizeof(data), 0), 4);
    ck_assert_int_eq(g_memcmp(data, "pong", 4), 0);

    g_sck_close(udp_sck);
}

/*****************************************************************************/
START_TEST(test_mt_listen__routes_v3_by_cookie_hash)
{
    int client = make_client();

    send_syn(client, RDPUDP_PROTOCOL_VERSION_3, info.cookie);
    run_listener();
    check_child_gets_client(client);
    g_sck_close(client);
}
END_TEST

/*****************************************************************************/
START_TEST(test_mt_listen__routes_v2_by_ip_address)
{
    int client = make_client();

    send_syn(client, RDPUDP_PROTOCOL_VERSION_2, NULL);
    run_listener();
    check_child_gets_client(client);
    g_sck_close(client);
}
END_TEST

/*****************************************************************************/
START_TEST(test_mt_listen__repeated_syn_is_routed_once)
{
    char data[2048];
    int client = make_client();
    int udp_sck = -1;

    send_syn(client, RDPUDP_PROTOCOL_VERSION_3, info.cookie);
    send_syn(client, RDPUDP_PROTOCOL_VERSION_3, info.cookie);
    run_listener();
    ck_assert(wait_readable(child_ctrl_sck, 1000));
    ck_assert_int_gt(xrdp_mt_listen_child_recv(child_ctrl_sck, data,
                     sizeof(data), &udp_sck), 0);
    g_sck_close(udp_sck);
    ck_assert(!wait_readable(child_ctrl_sck, 100));
    g_sck_close(client);
}
END_TEST

/*****************************************************************************/
START_TEST(test_mt_listen__not_routed_after_child_exits)
{
    int client = make_client();
    char data[2048];
    int udp_sck;

    xrdp_mt_listen_child_exited(mt, CHILD_PID);
    send_syn(client, RDPUDP_PROTOCOL_VERSION_3, info.cookie);
    run_listener();
    /* The listener closed its end. On the BSDs that makes ours readable,
     * as closed: it must not deliver a side channel */
    if (wait_readable(child_ctrl_sck, 100))
    {
        ck_assert_int_eq(xrdp_mt_listen_child_recv(child_ctrl_sck, data,
                         sizeof(data), &udp_sck), 0);
        ck_assert_int_eq(udp_sck, -1);
    }
    g_sck_close(client);
}
END_TEST

/*****************************************************************************/
START_TEST(test_mt_listen__ignores_non_syn)
{
    int client = make_client();

    ck_assert_int_eq(send(client, "hello", 5, 0), 5);
    run_listener();
    ck_assert(!wait_readable(child_ctrl_sck, 100));
    g_sck_close(client);
}
END_TEST

/*****************************************************************************/
Suite *
make_suite_test_xrdp_mt_listen(void)
{
    Suite *s;
    TCase *tc;

    s = suite_create("xrdp_mt_listen");

    tc = tcase_create("xrdp_mt_listen_routing");
    tcase_add_checked_fixture(tc, setup, teardown);
    tcase_add_test(tc, test_mt_listen__routes_v3_by_cookie_hash);
    tcase_add_test(tc, test_mt_listen__routes_v2_by_ip_address);
    tcase_add_test(tc, test_mt_listen__repeated_syn_is_routed_once);
    tcase_add_test(tc, test_mt_listen__not_routed_after_child_exits);
    tcase_add_test(tc, test_mt_listen__ignores_non_syn);
    suite_add_tcase(s, tc);

    return s;
}
