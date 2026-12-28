#if defined(HAVE_CONFIG_H)
#include "config_ac.h"
#endif

#include "libxrdp.h"
#include "xrdp_channel.h"
#include "dechunker.h"
#include "string_calls.h"
#include "os_calls.h"

#include "test_libxrdp.h"

/* Tests for [MS-RDPEDYC] soft-sync: moving dynamic virtual channels to
 * the [MS-RDPEMT] tunnel on the UDP side channel */

static struct xrdp_session *session;
static struct xrdp_rdp *rdp_layer;
static struct xrdp_sec *sec_layer;
static struct xrdp_mcs *mcs_layer;
static struct xrdp_channel *chan_layer;
static struct mcs_channel_item drdynvc_item;

/* What the DVC data callback received */
static char received[256];
static int received_len;

/*****************************************************************************/
static int
data_first(struct xrdp_process *id, int chan_id, struct stream *s,
           int total_bytes)
{
    return 0;
}

static int
data(struct xrdp_process *id, int chan_id, struct stream *s)
{
    int len = s_rem(s);

    ck_assert_int_le(received_len + len, (int)sizeof(received));
    g_memcpy(received + received_len, s->p, len);
    received_len += len;
    return 0;
}

/*****************************************************************************/
static void
setup(void)
{
    session = g_new0(struct xrdp_session, 1);
    rdp_layer = g_new0(struct xrdp_rdp, 1);
    sec_layer = g_new0(struct xrdp_sec, 1);
    mcs_layer = g_new0(struct xrdp_mcs, 1);

    rdp_layer->session = session;
    sec_layer->rdp_layer = rdp_layer;
    sec_layer->mcs_layer = mcs_layer;
    mcs_layer->channel_list = list_create();

    /* DRDYNVC is static channel 0, and has done its capabilities */
    g_strcpy(drdynvc_item.name, "drdynvc");
    drdynvc_item.chanid = MCS_GLOBAL_CHANNEL + 1;
    list_add_item(mcs_layer->channel_list, (tintptr)&drdynvc_item);
    chan_layer = xrdp_channel_create(sec_layer, mcs_layer);
    sec_layer->chan_layer = chan_layer;
    chan_layer->drdynvc_channel_id = 0;
    chan_layer->drdynvc_dc = vc_dechunker_init("drdynvc", 1600);
    chan_layer->drdynvc_state = 1;

    /* DVC 1 is open */
    chan_layer->drdynvcs[1].status = XRDP_DRDYNVC_STATUS_OPEN;
    chan_layer->drdynvcs[1].data_first = data_first;
    chan_layer->drdynvcs[1].data = data;

    /* Soft-sync was negotiated, and the client reported success */
    sec_layer->multitransport.server_flags =
        TRANSPORTTYPE_UDPFECR | SOFTSYNC_TCP_TO_UDP;
    sec_layer->multitransport.state = MT_STATE_ACCEPTED;

    received_len = 0;
}

/*****************************************************************************/
static void
teardown(void)
{
    xrdp_channel_delete(chan_layer);
    list_delete(mcs_layer->channel_list);
    g_free(mcs_layer);
    g_free(sec_layer);
    g_free(rdp_layer);
    g_free(session);
}

/*****************************************************************************/
/* Passes a DVC PDU to the channel layer as if it came on DRDYNVC */
static int
recv_on_drdynvc(const char *pdu, int len)
{
    struct stream *s;
    int rv;

    make_stream(s);
    init_stream(s, 64 + len);
    out_uint32_le(s, len); /* CHANNEL_PDU_HEADER length */
    out_uint32_le(s, XR_CHANNEL_FLAG_FIRST | XR_CHANNEL_FLAG_LAST);
    out_uint8a(s, pdu, len);
    s_mark_end(s);
    s->p = s->data;
    rv = xrdp_channel_process(chan_layer, s, MCS_GLOBAL_CHANNEL + 1);
    free_stream(s);
    return rv;
}

/* DYNVC_SOFT_SYNC_RESPONSE switching to the reliable UDP tunnel */
static const char soft_sync_response[10] =
{
    (char)0x90, 0x00, /* Cmd 9, Pad */
    0x01, 0x00, 0x00, 0x00, /* NumberOfTunnels */
    0x01, 0x00, 0x00, 0x00 /* TUNNELTYPE_UDPFECR */
};

/* DYNVC_DATA for channel 1 */
static const char data_hello[7] = {0x30, 0x01, 'h', 'e', 'l', 'l', 'o'};
static const char data_world[7] = {0x30, 0x01, 'w', 'o', 'r', 'l', 'd'};

/*****************************************************************************/
START_TEST(test_soft_sync_request__format)
{
    /* [MS-RDPEDYC] 2.2.5.1, moving channels 1 and 5 */
    static const char expected[] =
    {
        (char)0x80, 0x00, /* Cmd 8, Pad */
        0x16, 0x00, 0x00, 0x00, /* Length: from itself to the end */
        0x03, 0x00, /* TCP_FLUSHED | CHANNEL_LIST_PRESENT */
        0x01, 0x00, /* NumberOfTunnels */
        0x01, 0x00, 0x00, 0x00, /* TUNNELTYPE_UDPFECR */
        0x02, 0x00, /* NumberOfDVCs */
        0x01, 0x00, 0x00, 0x00,
        0x05, 0x00, 0x00, 0x00
    };
    struct stream *s;

    chan_layer->drdynvcs[5].status = XRDP_DRDYNVC_STATUS_OPEN;
    chan_layer->drdynvcs[6].status = XRDP_DRDYNVC_STATUS_CLOSE_SENT;
    make_stream(s);
    init_stream(s, 256);
    ck_assert_int_eq(xrdp_channel_out_soft_sync_request(chan_layer, s), 2);
    ck_assert_int_eq(s->end - s->data, sizeof(expected));
    ck_assert_mem_eq(s->data, expected, sizeof(expected));
    free_stream(s);
}
END_TEST

START_TEST(test_try_soft_sync__waits)
{
    /* No tunnel is open in these tests, so soft-sync never starts. The
     * other conditions are checked first, and none of them sends */
    sec_layer->multitransport.state = MT_STATE_REQUESTED;
    ck_assert_int_eq(xrdp_channel_drdynvc_try_soft_sync(chan_layer), 0);
    sec_layer->multitransport.state = MT_STATE_ACCEPTED;

    sec_layer->multitransport.server_flags = TRANSPORTTYPE_UDPFECR;
    ck_assert_int_eq(xrdp_channel_drdynvc_try_soft_sync(chan_layer), 0);
    sec_layer->multitransport.server_flags |= SOFTSYNC_TCP_TO_UDP;

    ck_assert_int_eq(xrdp_channel_drdynvc_try_soft_sync(chan_layer), 0);
    ck_assert_int_eq(chan_layer->soft_sync_state, SOFT_SYNC_NONE);
    ck_assert_int_eq(chan_layer->drdynvcs[1].on_udp, 0);
}
END_TEST

START_TEST(test_tunnel_data__held_until_response)
{
    chan_layer->soft_sync_state = SOFT_SYNC_REQUESTED;
    chan_layer->drdynvcs[1].on_udp = 1;

    ck_assert_int_eq(xrdp_channel_process_tunnel_data(chan_layer, data_hello,
                     sizeof(data_hello)), 0);
    ck_assert_int_eq(xrdp_channel_process_tunnel_data(chan_layer, data_world,
                     sizeof(data_world)), 0);
    ck_assert_int_eq(received_len, 0);

    ck_assert_int_eq(recv_on_drdynvc(soft_sync_response,
                                     sizeof(soft_sync_response)), 0);
    ck_assert_int_eq(chan_layer->soft_sync_state, SOFT_SYNC_DONE);
    ck_assert_int_eq(received_len, 10);
    ck_assert_mem_eq(received, "helloworld", 10);

    /* From now on, tunnel data is read at once */
    ck_assert_int_eq(xrdp_channel_process_tunnel_data(chan_layer, data_hello,
                     sizeof(data_hello)), 0);
    ck_assert_int_eq(received_len, 15);
}
END_TEST

START_TEST(test_soft_sync_response__unexpected_ignored)
{
    ck_assert_int_eq(recv_on_drdynvc(soft_sync_response,
                                     sizeof(soft_sync_response)), 0);
    ck_assert_int_eq(chan_layer->soft_sync_state, SOFT_SYNC_NONE);
}
END_TEST

START_TEST(test_soft_sync_response__truncated)
{
    static const char short_response[7] =
    {
        (char)0x90, 0x00, 0x02, 0x00, 0x00, 0x00, 0x01
    };

    chan_layer->soft_sync_state = SOFT_SYNC_REQUESTED;
    ck_assert_int_ne(recv_on_drdynvc(short_response, sizeof(short_response)),
                     0);
    ck_assert_int_eq(chan_layer->soft_sync_state, SOFT_SYNC_REQUESTED);
}
END_TEST

START_TEST(test_tunnel_data__held_data_freed_on_delete)
{
    /* Checked by memory tools: nothing leaks */
    chan_layer->soft_sync_state = SOFT_SYNC_REQUESTED;
    ck_assert_int_eq(xrdp_channel_process_tunnel_data(chan_layer, data_hello,
                     sizeof(data_hello)), 0);
}
END_TEST

/*****************************************************************************/
Suite *
make_suite_test_xrdp_soft_sync(void)
{
    Suite *s;
    TCase *tc;

    s = suite_create("xrdp_soft_sync");
    tc = tcase_create("soft_sync");
    tcase_add_checked_fixture(tc, setup, teardown);
    tcase_add_test(tc, test_soft_sync_request__format);
    tcase_add_test(tc, test_try_soft_sync__waits);
    tcase_add_test(tc, test_tunnel_data__held_until_response);
    tcase_add_test(tc, test_soft_sync_response__unexpected_ignored);
    tcase_add_test(tc, test_soft_sync_response__truncated);
    tcase_add_test(tc, test_tunnel_data__held_data_freed_on_delete);
    suite_add_tcase(s, tc);
    return s;
}
