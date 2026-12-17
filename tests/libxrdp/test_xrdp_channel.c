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
 * Test static virtual channel PDU parsing in xrdp_channel_process()
 */

#if defined(HAVE_CONFIG_H)
#include "config_ac.h"
#endif

#include "libxrdp.h"
#include "os_calls.h"
#include "list.h"
#include "string_calls.h"

#include "test_libxrdp.h"

/* First static channel has MCS channel ID MCS_GLOBAL_CHANNEL + 1 */
#define TEST_CHANID (MCS_GLOBAL_CHANNEL + 1)

static struct xrdp_rdp *rdp_layer;
static struct xrdp_sec *sec_layer;
static struct xrdp_mcs *mcs_layer;
static struct xrdp_session *session;
static struct xrdp_channel *chan_layer;

/* What the session callback was last called with */
static int callback_count;
static intptr_t callback_size;
static intptr_t callback_total;

/******************************************************************************/
static int
test_callback(struct xrdp_process *id, int msg,
              intptr_t param1, intptr_t param2,
              intptr_t param3, intptr_t param4)
{
    if (msg == 0x5555)
    {
        ++callback_count;
        callback_size = param2;
        callback_total = param4;
    }
    return 0;
}

/******************************************************************************/
static void
setup(void)
{
    struct mcs_channel_item *item;

    rdp_layer = (struct xrdp_rdp *)g_malloc(sizeof(struct xrdp_rdp), 1);
    sec_layer = (struct xrdp_sec *)g_malloc(sizeof(struct xrdp_sec), 1);
    mcs_layer = (struct xrdp_mcs *)g_malloc(sizeof(struct xrdp_mcs), 1);
    session = (struct xrdp_session *)g_malloc(sizeof(struct xrdp_session), 1);

    session->callback = test_callback;
    rdp_layer->session = session;
    sec_layer->rdp_layer = rdp_layer;

    mcs_layer->channel_list = list_create();
    mcs_layer->channel_list->auto_free = 1;
    item = (struct mcs_channel_item *)
           g_malloc(sizeof(struct mcs_channel_item), 1);
    g_strncpy(item->name, "cliprdr", sizeof(item->name) - 1);
    item->chanid = TEST_CHANID;
    list_add_item(mcs_layer->channel_list, (tintptr)item);

    chan_layer = xrdp_channel_create(sec_layer, mcs_layer);

    callback_count = 0;
    callback_size = -1;
    callback_total = -1;
}

/******************************************************************************/
static void
teardown(void)
{
    xrdp_channel_delete(chan_layer);
    list_delete(mcs_layer->channel_list);
    g_free(session);
    g_free(mcs_layer);
    g_free(sec_layer);
    g_free(rdp_layer);
}

/******************************************************************************/
/* Make a heap stream holding exactly 'len' bytes so that a sanitizer
 * catches any read past the end */
static struct stream *
make_exact_stream(const char *data, int len)
{
    struct stream *s;
    make_stream(s);
    init_stream(s, len);
    if (len > 0)
    {
        out_uint8a(s, data, len);
    }
    s_mark_end(s);
    s->p = s->data;
    return s;
}

/******************************************************************************/
/* A PDU too short to hold the 8-byte CHANNEL_PDU_HEADER must be rejected
 * without reading past the end of the stream or calling the session
 * callback with a negative length */
START_TEST(test_channel_process__short_header__fail)
{
    static const char pdu[] = { 0x41, 0x41, 0x41, 0x41, 0x41, 0x41, 0x41 };
    int len;

    for (len = 0; len <= (int)sizeof(pdu); ++len)
    {
        struct stream *s = make_exact_stream(pdu, len);
        int rv = xrdp_channel_process(chan_layer, s, TEST_CHANID);
        ck_assert_int_ne(rv, 0);
        ck_assert_int_eq(callback_count, 0);
        free_stream(s);
    }
}
END_TEST

/******************************************************************************/
START_TEST(test_channel_process__header_only__zero_length)
{
    static const char pdu[] =
    {
        0x00, 0x00, 0x00, 0x00, /* length */
        0x03, 0x00, 0x00, 0x00  /* flags: FIRST | LAST */
    };
    struct stream *s = make_exact_stream(pdu, sizeof(pdu));

    int rv = xrdp_channel_process(chan_layer, s, TEST_CHANID);
    ck_assert_int_eq(rv, 0);
    ck_assert_int_eq(callback_count, 1);
    ck_assert_int_eq(callback_size, 0);
    ck_assert_int_eq(callback_total, 0);
    free_stream(s);
}
END_TEST

/******************************************************************************/
START_TEST(test_channel_process__header_and_data__happy_path)
{
    static const char pdu[] =
    {
        0x08, 0x00, 0x00, 0x00, /* length */
        0x03, 0x00, 0x00, 0x00, /* flags: FIRST | LAST */
        1, 2, 3, 4, 5, 6, 7, 8
    };
    struct stream *s = make_exact_stream(pdu, sizeof(pdu));

    int rv = xrdp_channel_process(chan_layer, s, TEST_CHANID);
    ck_assert_int_eq(rv, 0);
    ck_assert_int_eq(callback_count, 1);
    ck_assert_int_eq(callback_size, 8);
    ck_assert_int_eq(callback_total, 8);
    free_stream(s);
}
END_TEST

/******************************************************************************/
Suite *
make_suite_test_xrdp_channel(void)
{
    Suite *s;
    TCase *tc;

    s = suite_create("XrdpChannel");

    tc = tcase_create("xrdp_channel_process");
    tcase_add_checked_fixture(tc, setup, teardown);
    tcase_add_test(tc, test_channel_process__short_header__fail);
    tcase_add_test(tc, test_channel_process__header_only__zero_length);
    tcase_add_test(tc, test_channel_process__header_and_data__happy_path);
    suite_add_tcase(s, tc);

    return s;
}
