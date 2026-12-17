#if defined(HAVE_CONFIG_H)
#include "config_ac.h"
#endif

#include "libxrdp.h"
#include "os_calls.h"
#include "ms-rdpbcgr.h"

#include "test_libxrdp.h"

/* Bytes before the first client data block in a GCC Conference Create
 * Request (skipped by xrdp_sec_process_mcs_data()) */
#define CCR_HEADER_BYTES 23

/* Required fields of TS_UD_CS_CORE, not including the TS_UD_HEADER */
#define CS_CORE_REQUIRED_BYTES 128

static struct xrdp_sec *sec_layer;
static struct xrdp_rdp *rdp_layer;

static void setup(void)
{
    rdp_layer = (struct xrdp_rdp *)g_malloc(sizeof(struct xrdp_rdp), 1);
    sec_layer = (struct xrdp_sec *)g_malloc(sizeof(struct xrdp_sec), 1);
    sec_layer->rdp_layer = rdp_layer;
    init_stream(&sec_layer->client_mcs_data, 8192);
}

static void teardown(void)
{
    g_free(sec_layer->client_mcs_data.data);
    g_free(sec_layer);
    g_free(rdp_layer);
}

/* Write the TS_UD_CS_CORE required fields, with the given colorDepth */
static void
out_cs_core_required(struct stream *s, int color_depth)
{
    out_uint32_le(s, 0x00080004); /* version */
    out_uint16_le(s, 1024); /* desktopWidth */
    out_uint16_le(s, 768); /* desktopHeight */
    out_uint16_le(s, color_depth); /* colorDepth */
    out_uint16_le(s, 0xaa03); /* SASSequence */
    out_uint32_le(s, 0x409); /* keyboardLayout */
    out_uint32_le(s, 0); /* clientBuild */
    out_uint8s(s, INFO_CLIENT_NAME_BYTES_UTF16); /* clientName */
    out_uint32_le(s, 4); /* keyboardType */
    out_uint32_le(s, 0); /* keyboardSubType */
    out_uint32_le(s, 12); /* keyboardFunctionKey */
    out_uint8s(s, 64); /* imeFileName */
}

/* The fields of one block must not be read from the next block */
START_TEST(test_xrdp_sec_process_mcs_data__block_parser_stays_in_block)
{
    struct stream *s = &sec_layer->client_mcs_data;

    out_uint8s(s, CCR_HEADER_BYTES);

    /* TS_UD_CS_CORE with only the required fields */
    out_uint16_le(s, SEC_TAG_CLI_INFO);
    out_uint16_le(s, 4 + CS_CORE_REQUIRED_BYTES);
    out_cs_core_required(s, RNS_UD_COLOR_8BPP);

    /* TS_UD_CS_CLUSTER. Read as the optional TS_UD_CS_CORE fields,
     * redirectedSessionId would be highColorDepth */
    out_uint16_le(s, SEC_TAG_CLI_4);
    out_uint16_le(s, 12);
    out_uint32_le(s, 0); /* Flags */
    out_uint32_le(s, 16); /* RedirectedSessionID */
    s_mark_end(s);

    ck_assert_int_eq(xrdp_sec_process_mcs_data(sec_layer), 0);
    ck_assert_int_eq(rdp_layer->client_info.bpp, 8);
}
END_TEST

START_TEST(test_xrdp_sec_process_mcs_data__invalid_high_color_depth__fail)
{
    struct stream *s = &sec_layer->client_mcs_data;

    out_uint8s(s, CCR_HEADER_BYTES);
    out_uint16_le(s, SEC_TAG_CLI_INFO);
    out_uint16_le(s, 4 + CS_CORE_REQUIRED_BYTES + 10);
    out_cs_core_required(s, RNS_UD_COLOR_8BPP);
    out_uint16_le(s, RNS_UD_COLOR_8BPP); /* postBeta2ColorDepth */
    out_uint16_le(s, 1); /* clientProductId */
    out_uint32_le(s, 0); /* serialNumber */
    out_uint16_le(s, 32); /* highColorDepth: not a valid value */
    s_mark_end(s);

    ck_assert_int_ne(xrdp_sec_process_mcs_data(sec_layer), 0);
}
END_TEST

START_TEST(test_xrdp_sec_process_mcs_data__no_usable_color_depth__fail)
{
    struct stream *s = &sec_layer->client_mcs_data;

    /* colorDepth other than 4 or 8 bpp, and no optional fields to
     * supply another */
    out_uint8s(s, CCR_HEADER_BYTES);
    out_uint16_le(s, SEC_TAG_CLI_INFO);
    out_uint16_le(s, 4 + CS_CORE_REQUIRED_BYTES);
    out_cs_core_required(s, RNS_UD_COLOR_16BPP_565);
    s_mark_end(s);

    ck_assert_int_ne(xrdp_sec_process_mcs_data(sec_layer), 0);
}
END_TEST

START_TEST(test_xrdp_sec_process_mcs_data__high_color_depth__ok)
{
    struct stream *s = &sec_layer->client_mcs_data;

    out_uint8s(s, CCR_HEADER_BYTES);
    out_uint16_le(s, SEC_TAG_CLI_INFO);
    out_uint16_le(s, 4 + CS_CORE_REQUIRED_BYTES + 10);
    out_cs_core_required(s, RNS_UD_COLOR_8BPP);
    out_uint16_le(s, RNS_UD_COLOR_8BPP); /* postBeta2ColorDepth */
    out_uint16_le(s, 1); /* clientProductId */
    out_uint32_le(s, 0); /* serialNumber */
    out_uint16_le(s, 16); /* highColorDepth */
    s_mark_end(s);

    ck_assert_int_eq(xrdp_sec_process_mcs_data(sec_layer), 0);
    ck_assert_int_eq(rdp_layer->client_info.bpp, 16);
}
END_TEST

/******************************************************************************/
Suite *
make_suite_test_xrdp_sec_process_mcs_data(void)
{
    Suite *s;
    TCase *tc;

    s = suite_create("XrdpSecProcessMcsData");

    tc = tcase_create("xrdp_sec_process_mcs_data");
    tcase_add_checked_fixture(tc, setup, teardown);
    tcase_add_test(tc, test_xrdp_sec_process_mcs_data__block_parser_stays_in_block);
    tcase_add_test(tc, test_xrdp_sec_process_mcs_data__invalid_high_color_depth__fail);
    tcase_add_test(tc, test_xrdp_sec_process_mcs_data__no_usable_color_depth__fail);
    tcase_add_test(tc, test_xrdp_sec_process_mcs_data__high_color_depth__ok);

    suite_add_tcase(s, tc);

    return s;
}
