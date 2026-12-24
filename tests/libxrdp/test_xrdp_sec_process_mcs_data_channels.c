/**
 * xrdp: A Remote Desktop Protocol server.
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
 * Test TS_UD_CS_NET processing in xrdp_sec_process_mcs_data()
 */

#if defined(HAVE_CONFIG_H)
#include "config_ac.h"
#endif

#include "libxrdp.h"
#include "os_calls.h"
#include "list.h"
#include "string_calls.h"

#include "test_libxrdp.h"

/* Bytes skipped before the client data blocks */
#define CCR_HEADER_LEN 23

static struct xrdp_rdp *rdp_layer;
static struct xrdp_sec *sec_layer;
static struct xrdp_mcs *mcs_layer;

/******************************************************************************/
static void
setup(void)
{
    rdp_layer = (struct xrdp_rdp *)g_malloc(sizeof(struct xrdp_rdp), 1);
    sec_layer = (struct xrdp_sec *)g_malloc(sizeof(struct xrdp_sec), 1);
    mcs_layer = (struct xrdp_mcs *)g_malloc(sizeof(struct xrdp_mcs), 1);

    rdp_layer->client_info.channels_allowed = 1;
    /* These tests send no TS_UD_CS_CORE, which would set the colour
     * depth. xrdp_sec_process_mcs_data() rejects an unusable one */
    rdp_layer->client_info.bpp = 16;
    sec_layer->rdp_layer = rdp_layer;
    sec_layer->mcs_layer = mcs_layer;
    mcs_layer->channel_list = list_create();
    mcs_layer->channel_list->auto_free = 1;

    init_stream(&sec_layer->client_mcs_data, 8192);
    out_uint8s(&sec_layer->client_mcs_data, CCR_HEADER_LEN);
}

/******************************************************************************/
static void
teardown(void)
{
    g_free(sec_layer->client_mcs_data.data);
    list_delete(mcs_layer->channel_list);
    g_free(mcs_layer);
    g_free(sec_layer);
    g_free(rdp_layer);
}

/******************************************************************************/
/* Add a TS_UD_CS_NET block with 'count' channels to the client data */
static void
add_cs_net(int count)
{
    struct stream *s = &sec_layer->client_mcs_data;
    int index;

    out_uint16_le(s, SEC_TAG_CLI_CHANNELS);
    out_uint16_le(s, 4 + 4 + count * 12);
    out_uint32_le(s, count);
    for (index = 0; index < count; ++index)
    {
        char name[CHANNEL_NAME_LEN + 1] = {0};
        g_snprintf(name, sizeof(name), "chan%d", index);
        out_uint8a(s, name, CHANNEL_NAME_LEN + 1);
        out_uint32_le(s, 0);
    }
}

/******************************************************************************/
START_TEST(test_cs_net__single_block__happy_path)
{
    add_cs_net(3);
    s_mark_end(&sec_layer->client_mcs_data);

    int rv = xrdp_sec_process_mcs_data(sec_layer);
    ck_assert_int_eq(rv, 0);
    ck_assert_int_eq(mcs_layer->channel_list->count, 3);
}
END_TEST

/******************************************************************************/
START_TEST(test_cs_net__too_many_channels__fail)
{
    add_cs_net(MAX_STATIC_CHANNELS + 1);
    s_mark_end(&sec_layer->client_mcs_data);

    int rv = xrdp_sec_process_mcs_data(sec_layer);
    ck_assert_int_ne(rv, 0);
    ck_assert_int_eq(mcs_layer->channel_list->count, 0);
}
END_TEST

/******************************************************************************/
/* A second TS_UD_CS_NET must not add more channels to the list */
START_TEST(test_cs_net__duplicate_block__fail)
{
    add_cs_net(MAX_STATIC_CHANNELS);
    add_cs_net(MAX_STATIC_CHANNELS);
    s_mark_end(&sec_layer->client_mcs_data);

    int rv = xrdp_sec_process_mcs_data(sec_layer);
    ck_assert_int_ne(rv, 0);
    ck_assert_int_le(mcs_layer->channel_list->count, MAX_STATIC_CHANNELS);
}
END_TEST

/******************************************************************************/
Suite *
make_suite_test_xrdp_sec_process_mcs_data_channels(void)
{
    Suite *s;
    TCase *tc;

    s = suite_create("XrdpSecProcessMcsDataChannels");

    tc = tcase_create("xrdp_sec_process_mcs_data_channels");
    tcase_add_checked_fixture(tc, setup, teardown);
    tcase_add_test(tc, test_cs_net__single_block__happy_path);
    tcase_add_test(tc, test_cs_net__too_many_channels__fail);
    tcase_add_test(tc, test_cs_net__duplicate_block__fail);
    suite_add_tcase(s, tc);

    return s;
}
