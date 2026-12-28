#if defined(HAVE_CONFIG_H)
#include "config_ac.h"
#endif

#include "libxrdp.h"
#include "os_calls.h"

#include "test_libxrdp.h"

/* Tests for the TCP side of [MS-RDPBCGR] multitransport bootstrapping:
 * the client and server GCC data blocks, and the MCS message channel */

#define TEST_STATIC_CHANNELS 2

static struct xrdp_rdp *rdp_layer;
static struct xrdp_sec *sec_layer;
static struct xrdp_mcs *mcs_layer;
static struct xrdp_iso *iso_layer;

static void setup(void)
{
    int i;

    rdp_layer = (struct xrdp_rdp *)g_malloc(sizeof(struct xrdp_rdp), 1);
    sec_layer = (struct xrdp_sec *)g_malloc(sizeof(struct xrdp_sec), 1);
    mcs_layer = (struct xrdp_mcs *)g_malloc(sizeof(struct xrdp_mcs), 1);
    iso_layer = (struct xrdp_iso *)g_malloc(sizeof(struct xrdp_iso), 1);

    sec_layer->rdp_layer = rdp_layer;
    sec_layer->mcs_layer = mcs_layer;
    mcs_layer->sec_layer = sec_layer;
    mcs_layer->iso_layer = iso_layer;
    mcs_layer->channel_list = list_create();
    for (i = 0; i < TEST_STATIC_CHANNELS; ++i)
    {
        list_add_item(mcs_layer->channel_list, 0);
    }
    iso_layer->selectedProtocol = PROTOCOL_SSL;

    /* xrdp_sec_process_mcs_data() checks the colour depth, which the
     * tests' client data doesn't set with a CS_CORE block */
    rdp_layer->client_info.bpp = 16;

    /* A client and server which both want a reliable UDP side channel */
    rdp_layer->client_info.enable_multitransport = 1;
    sec_layer->multitransport.udp_available = 1;
    sec_layer->multitransport.client_msgchannel = 1;
    sec_layer->multitransport.client_flags =
        TRANSPORTTYPE_UDPFECR | TRANSPORTTYPE_UDPFECL |
        TRANSPORTTYPE_UDP_PREFERRED | SOFTSYNC_TCP_TO_UDP;
}

static void teardown(void)
{
    g_free(sec_layer->server_mcs_data.data);
    g_free(sec_layer->client_mcs_data.data);
    list_delete(mcs_layer->channel_list);
    g_free(iso_layer);
    g_free(mcs_layer);
    g_free(sec_layer);
    g_free(rdp_layer);
}

/* Returns a pointer to the body of the server data block with the given
 * type, or NULL if it isn't present. Sets *len to the block length */
static const char *
find_server_block(int type, int *len)
{
    const struct stream *s = &sec_layer->server_mcs_data;
    const char *p;

    /* The server data blocks start with SC_CORE */
    for (p = s->data; p + 4 <= s->end; ++p)
    {
        if ((p[0] & 0xff) == (SEC_TAG_SRV_INFO & 0xff) &&
                (p[1] & 0xff) == (SEC_TAG_SRV_INFO >> 8))
        {
            break;
        }
    }

    while (p + 4 <= s->end)
    {
        int tag = (p[0] & 0xff) | ((p[1] & 0xff) << 8);
        int size = (p[2] & 0xff) | ((p[3] & 0xff) << 8);

        ck_assert_int_ge(size, 4);
        ck_assert(p + size <= s->end);
        if (tag == type)
        {
            *len = size;
            return p + 4;
        }
        p += size;
    }
    return NULL;
}

static int
get_le16(const char *p)
{
    return (p[0] & 0xff) | ((p[1] & 0xff) << 8);
}

static unsigned int
get_le32(const char *p)
{
    return (unsigned int)get_le16(p) | ((unsigned int)get_le16(p + 2) << 16);
}

START_TEST(test_out_gcc_data__multitransport_offered)
{
    const char *p;
    int len = 0;

    ck_assert_int_eq(xrdp_mcs_out_gcc_data(sec_layer), 0);

    /* The message channel follows the static virtual channels */
    ck_assert_int_eq(mcs_layer->msg_chanid,
                     MCS_GLOBAL_CHANNEL + TEST_STATIC_CHANNELS + 1);
    p = find_server_block(SEC_TAG_SRV_MCS_MSGCHANNEL, &len);
    ck_assert_ptr_nonnull(p);
    ck_assert_int_eq(len, 6);
    ck_assert_int_eq(get_le16(p), mcs_layer->msg_chanid);

    /* Only reliable UDP and soft-sync are offered back */
    p = find_server_block(SEC_TAG_SRV_MULTITRANSPORT, &len);
    ck_assert_ptr_nonnull(p);
    ck_assert_int_eq(len, 8);
    ck_assert_uint_eq(get_le32(p),
                      TRANSPORTTYPE_UDPFECR | SOFTSYNC_TCP_TO_UDP);
    ck_assert_uint_eq(sec_layer->multitransport.server_flags,
                      TRANSPORTTYPE_UDPFECR | SOFTSYNC_TCP_TO_UDP);

    /* RDP 10.6, so that Windows clients send a version 3 SYN with a
     * cookieHash */
    p = find_server_block(SEC_TAG_SRV_INFO, &len);
    ck_assert_ptr_nonnull(p);
    ck_assert_uint_eq(get_le32(p), RDP_VERSION_10_6);
}
END_TEST

static void
check_not_offered(void)
{
    const char *p;
    int len = 0;

    ck_assert_int_eq(xrdp_mcs_out_gcc_data(sec_layer), 0);
    ck_assert_int_eq(mcs_layer->msg_chanid, 0);
    /* Without a side channel, the server version stays the same */
    p = find_server_block(SEC_TAG_SRV_INFO, &len);
    ck_assert_ptr_nonnull(p);
    ck_assert_uint_eq(get_le32(p), RDP_VERSION_5_PLUS);
    ck_assert_uint_eq(sec_layer->multitransport.server_flags, 0);
    ck_assert_ptr_null(find_server_block(SEC_TAG_SRV_MCS_MSGCHANNEL, &len));
    ck_assert_ptr_null(find_server_block(SEC_TAG_SRV_MULTITRANSPORT, &len));
    /* Sanity check the block walker found the mandatory blocks */
    ck_assert_ptr_nonnull(find_server_block(SEC_TAG_SRV_CHANNELS, &len));
}

START_TEST(test_out_gcc_data__disabled_in_config)
{
    rdp_layer->client_info.enable_multitransport = 0;
    check_not_offered();
}
END_TEST

START_TEST(test_out_gcc_data__no_udp_listener)
{
    sec_layer->multitransport.udp_available = 0;
    check_not_offered();
}
END_TEST

START_TEST(test_out_gcc_data__standard_rdp_security)
{
    iso_layer->selectedProtocol = PROTOCOL_RDP;
    check_not_offered();
}
END_TEST

START_TEST(test_out_gcc_data__client_without_msgchannel)
{
    sec_layer->multitransport.client_msgchannel = 0;
    check_not_offered();
}
END_TEST

START_TEST(test_out_gcc_data__client_lossy_only)
{
    sec_layer->multitransport.client_flags = TRANSPORTTYPE_UDPFECL;
    check_not_offered();
}
END_TEST

/* We only use the side channel through soft-sync */
START_TEST(test_out_gcc_data__no_softsync_from_client)
{
    sec_layer->multitransport.client_flags = TRANSPORTTYPE_UDPFECR;
    check_not_offered();
}
END_TEST

/* Builds a client GCC user data area (after the 23 bytes of
 * [ITU T.124] ConferenceCreateRequest which the parser skips) */
static struct stream *
client_data_start(void)
{
    struct stream *s = &sec_layer->client_mcs_data;

    init_stream(s, 1024);
    out_uint8s(s, 23);
    return s;
}

START_TEST(test_process_mcs_data__multitransport_blocks)
{
    struct stream *s;

    sec_layer->multitransport.client_msgchannel = 0;
    sec_layer->multitransport.client_flags = 0;

    s = client_data_start();
    out_uint16_le(s, SEC_TAG_CLI_MCS_MSGCHANNEL);
    out_uint16_le(s, 8);
    out_uint32_le(s, 0); /* flags */
    out_uint16_le(s, SEC_TAG_CLI_MULTITRANSPORT);
    out_uint16_le(s, 8);
    out_uint32_le(s, TRANSPORTTYPE_UDPFECR | SOFTSYNC_TCP_TO_UDP);
    s_mark_end(s);

    ck_assert_int_eq(xrdp_sec_process_mcs_data(sec_layer), 0);
    ck_assert_int_eq(sec_layer->multitransport.client_msgchannel, 1);
    ck_assert_uint_eq(sec_layer->multitransport.client_flags,
                      TRANSPORTTYPE_UDPFECR | SOFTSYNC_TCP_TO_UDP);
}
END_TEST

START_TEST(test_process_mcs_data__short_multitransport_block)
{
    struct stream *s;

    sec_layer->multitransport.client_msgchannel = 0;
    sec_layer->multitransport.client_flags = 0;

    /* A truncated CS_MULTITRANSPORT must not read the next block */
    s = client_data_start();
    out_uint16_le(s, SEC_TAG_CLI_MULTITRANSPORT);
    out_uint16_le(s, 4);
    out_uint16_le(s, SEC_TAG_CLI_MCS_MSGCHANNEL);
    out_uint16_le(s, 8);
    out_uint32_le(s, 0); /* flags */
    s_mark_end(s);

    ck_assert_int_eq(xrdp_sec_process_mcs_data(sec_layer), 0);
    ck_assert_uint_eq(sec_layer->multitransport.client_flags, 0);
    ck_assert_int_eq(sec_layer->multitransport.client_msgchannel, 1);
}
END_TEST

/******************************************************************************/
Suite *
make_suite_test_xrdp_multitransport(void)
{
    Suite *s;
    TCase *tc;

    s = suite_create("xrdp_multitransport");

    tc = tcase_create("xrdp_mcs_out_gcc_data");
    tcase_add_checked_fixture(tc, setup, teardown);
    tcase_add_test(tc, test_out_gcc_data__multitransport_offered);
    tcase_add_test(tc, test_out_gcc_data__disabled_in_config);
    tcase_add_test(tc, test_out_gcc_data__no_udp_listener);
    tcase_add_test(tc, test_out_gcc_data__standard_rdp_security);
    tcase_add_test(tc, test_out_gcc_data__client_without_msgchannel);
    tcase_add_test(tc, test_out_gcc_data__client_lossy_only);
    tcase_add_test(tc, test_out_gcc_data__no_softsync_from_client);
    suite_add_tcase(s, tc);

    tc = tcase_create("xrdp_sec_process_mcs_data");
    tcase_add_checked_fixture(tc, setup, teardown);
    tcase_add_test(tc, test_process_mcs_data__multitransport_blocks);
    tcase_add_test(tc, test_process_mcs_data__short_multitransport_block);
    suite_add_tcase(s, tc);

    return s;
}
