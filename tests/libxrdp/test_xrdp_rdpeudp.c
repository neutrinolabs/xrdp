#if defined(HAVE_CONFIG_H)
#include "config_ac.h"
#endif

#include "libxrdp.h"
#include "ms-rdpeudp.h"
#include "os_calls.h"

#include "test_libxrdp.h"

/* Tests for parsing a client [MS-RDPEUDP] SYN */

static struct stream *s;

static void setup(void)
{
    make_stream(s);
    init_stream(s, RDPUDP_MAX_MTU);
}

static void teardown(void)
{
    free_stream(s);
}

/* Writes the start of a client SYN (3.1.5.1.1) */
static void
out_syn_start(int flags)
{
    out_uint32_be(s, RDPUDP_SYN_SOURCE_ACK); /* snSourceAck */
    out_uint16_be(s, 64); /* uReceiveWindowSize */
    out_uint16_be(s, RDPUDP_FLAG_SYN | flags); /* uFlags */
    out_uint32_be(s, 0x12345678); /* snInitialSequenceNumber */
    out_uint16_be(s, RDPUDP_MAX_MTU); /* uUpStreamMtu */
    out_uint16_be(s, 1200); /* uDownStreamMtu */
}

/* Pads the SYN to the MTU, as clients do */
static int
end_syn(void)
{
    int len = (int)(s->p - s->data);
    out_uint8s(s, RDPUDP_MAX_MTU - len);
    s_mark_end(s);
    return (int)(s->end - s->data);
}

START_TEST(test_parse_syn__version_1)
{
    struct rdpeudp_syn syn;
    int len;

    out_syn_start(0);
    len = end_syn();

    ck_assert_int_eq(libxrdp_rdpeudp_parse_syn(s->data, len, &syn), 0);
    ck_assert_uint_eq(syn.flags, RDPUDP_FLAG_SYN);
    ck_assert_uint_eq(syn.receive_window, 64);
    ck_assert_uint_eq(syn.initial_sequence_number, 0x12345678);
    ck_assert_uint_eq(syn.up_stream_mtu, RDPUDP_MAX_MTU);
    ck_assert_uint_eq(syn.down_stream_mtu, 1200);
    ck_assert_uint_eq(syn.version, RDPUDP_PROTOCOL_VERSION_1);
    ck_assert_int_eq(syn.has_cookie_hash, 0);
}
END_TEST

START_TEST(test_parse_syn__version_2_with_correlation_id)
{
    struct rdpeudp_syn syn;
    int len;
    int i;

    out_syn_start(RDPUDP_FLAG_CORRELATION_ID | RDPUDP_FLAG_SYNEX);
    for (i = 0; i < 16; ++i)
    {
        out_uint8(s, i + 1); /* uCorrelationId */
    }
    out_uint8s(s, 16); /* uReserved */
    out_uint16_be(s, RDPUDP_VERSION_INFO_VALID); /* uSynExFlags */
    out_uint16_be(s, RDPUDP_PROTOCOL_VERSION_2); /* uUdpVer */
    len = end_syn();

    ck_assert_int_eq(libxrdp_rdpeudp_parse_syn(s->data, len, &syn), 0);
    ck_assert_uint_eq(syn.version, RDPUDP_PROTOCOL_VERSION_2);
    ck_assert_int_eq(syn.correlation_id[0], 1);
    ck_assert_int_eq(syn.correlation_id[15], 16);
    ck_assert_int_eq(syn.has_cookie_hash, 0);
}
END_TEST

START_TEST(test_parse_syn__version_3_with_cookie_hash)
{
    struct rdpeudp_syn syn;
    char cookie[16];
    char hash[RDPUDP_COOKIE_HASH_SIZE];
    int len;

    g_memset(cookie, 0x5a, sizeof(cookie));
    ck_assert_int_eq(libxrdp_rdpeudp_cookie_hash(cookie, hash), 0);

    out_syn_start(RDPUDP_FLAG_SYNEX);
    out_uint16_be(s, RDPUDP_VERSION_INFO_VALID); /* uSynExFlags */
    out_uint16_be(s, RDPUDP_PROTOCOL_VERSION_3); /* uUdpVer */
    out_uint8a(s, hash, sizeof(hash)); /* cookieHash */
    len = end_syn();

    ck_assert_int_eq(libxrdp_rdpeudp_parse_syn(s->data, len, &syn), 0);
    ck_assert_uint_eq(syn.version, RDPUDP_PROTOCOL_VERSION_3);
    ck_assert_int_eq(syn.has_cookie_hash, 1);
    ck_assert_int_eq(g_memcmp(syn.cookie_hash, hash, sizeof(hash)), 0);
}
END_TEST

/* A cookie and the cookieHash mstsc (Windows 11 24H2) sent for it */
START_TEST(test_cookie_hash__matches_mstsc)
{
    static const unsigned char cookie[16] =
    {
        0x38, 0xa9, 0x24, 0x4e, 0xe2, 0x11, 0x3a, 0x42,
        0x59, 0xdb, 0xda, 0x7e, 0x37, 0x6f, 0x93, 0xcf
    };
    static const unsigned char expected[RDPUDP_COOKIE_HASH_SIZE] =
    {
        0x42, 0x71, 0xab, 0xe6, 0xba, 0x25, 0xe9, 0x19,
        0xb7, 0x45, 0x80, 0x79, 0x59, 0x6d, 0x16, 0x47,
        0x25, 0x43, 0x26, 0xaa, 0xc6, 0x86, 0x09, 0x95,
        0x3c, 0x9b, 0x2d, 0xf7, 0xbb, 0x2f, 0xa5, 0x0d
    };
    char hash[RDPUDP_COOKIE_HASH_SIZE];

    ck_assert_int_eq(libxrdp_rdpeudp_cookie_hash((const char *)cookie,
                     hash), 0);
    ck_assert_int_eq(g_memcmp(hash, expected, sizeof(hash)), 0);
}
END_TEST

START_TEST(test_parse_syn__synex_version_not_valid)
{
    struct rdpeudp_syn syn;
    int len;

    /* Without RDPUDP_VERSION_INFO_VALID, uUdpVer is ignored, so there is
     * no cookie hash to read */
    out_syn_start(RDPUDP_FLAG_SYNEX);
    out_uint16_be(s, 0); /* uSynExFlags */
    out_uint16_be(s, RDPUDP_PROTOCOL_VERSION_3); /* uUdpVer */
    len = end_syn();

    ck_assert_int_eq(libxrdp_rdpeudp_parse_syn(s->data, len, &syn), 0);
    ck_assert_uint_eq(syn.version, RDPUDP_PROTOCOL_VERSION_1);
    ck_assert_int_eq(syn.has_cookie_hash, 0);
}
END_TEST

START_TEST(test_parse_syn__cookie_hash_truncated)
{
    struct rdpeudp_syn syn;
    int len;

    out_syn_start(RDPUDP_FLAG_SYNEX);
    out_uint16_be(s, RDPUDP_VERSION_INFO_VALID); /* uSynExFlags */
    out_uint16_be(s, RDPUDP_PROTOCOL_VERSION_3); /* uUdpVer */
    out_uint8s(s, RDPUDP_COOKIE_HASH_SIZE - 1);
    s_mark_end(s);
    len = (int)(s->end - s->data);

    ck_assert_int_ne(libxrdp_rdpeudp_parse_syn(s->data, len, &syn), 0);
}
END_TEST

START_TEST(test_parse_syn__syn_ack_is_not_a_client_syn)
{
    struct rdpeudp_syn syn;
    int len;

    out_syn_start(RDPUDP_FLAG_ACK);
    len = end_syn();

    ck_assert_int_ne(libxrdp_rdpeudp_parse_syn(s->data, len, &syn), 0);
}
END_TEST

START_TEST(test_parse_syn__data_datagram_is_not_a_syn)
{
    struct rdpeudp_syn syn;
    int len;

    out_uint32_be(s, 0x12345678); /* snSourceAck */
    out_uint16_be(s, 64); /* uReceiveWindowSize */
    out_uint16_be(s, RDPUDP_FLAG_ACK | RDPUDP_FLAG_DATA); /* uFlags */
    out_uint8s(s, 32);
    s_mark_end(s);
    len = (int)(s->end - s->data);

    ck_assert_int_ne(libxrdp_rdpeudp_parse_syn(s->data, len, &syn), 0);
}
END_TEST

START_TEST(test_parse_syn__too_short)
{
    struct rdpeudp_syn syn;
    int len;

    out_syn_start(0);
    s_mark_end(s);
    len = (int)(s->end - s->data);

    /* Lose the end of RDPUDP_SYNDATA_PAYLOAD */
    ck_assert_int_ne(libxrdp_rdpeudp_parse_syn(s->data, len - 1, &syn), 0);
    ck_assert_int_ne(libxrdp_rdpeudp_parse_syn(s->data, 0, &syn), 0);
}
END_TEST

/******************************************************************************/
Suite *
make_suite_test_xrdp_rdpeudp(void)
{
    Suite *suite;
    TCase *tc;

    suite = suite_create("xrdp_rdpeudp");

    tc = tcase_create("libxrdp_rdpeudp_parse_syn");
    tcase_add_checked_fixture(tc, setup, teardown);
    tcase_add_test(tc, test_parse_syn__version_1);
    tcase_add_test(tc, test_parse_syn__version_2_with_correlation_id);
    tcase_add_test(tc, test_parse_syn__version_3_with_cookie_hash);
    tcase_add_test(tc, test_cookie_hash__matches_mstsc);
    tcase_add_test(tc, test_parse_syn__synex_version_not_valid);
    tcase_add_test(tc, test_parse_syn__cookie_hash_truncated);
    tcase_add_test(tc, test_parse_syn__syn_ack_is_not_a_client_syn);
    tcase_add_test(tc, test_parse_syn__data_datagram_is_not_a_syn);
    tcase_add_test(tc, test_parse_syn__too_short);
    suite_add_tcase(suite, tc);

    return suite;
}
