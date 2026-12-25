#if defined(HAVE_CONFIG_H)
#include "config_ac.h"
#endif

#include "libxrdp.h"
#include "os_calls.h"
#include "trans.h"
#include "ms-rdpbcgr.h"

#include "test_libxrdp.h"

/* Bytes before the TS_SHAREDATAHEADER in a PDU sent without RDP
 * encryption, when the MCS userData length is under 128:
 * TPKT (4), X.224 data TPDU (3) and MCS Send Data Indication (7) */
#define SHARE_HEADER_OFFSET 14

static int sck[2];
static struct trans *trans;
static struct xrdp_session *session;

static void setup(void)
{
    ck_assert_int_eq(g_sck_local_socketpair(sck), 0);
    trans = trans_create(TRANS_MODE_UNIX, 8192, 8192);
    trans->sck = sck[0];
    trans->status = TRANS_STATUS_UP;
    session = libxrdp_init(NULL, trans, "/dev/null");
}

static void teardown(void)
{
    libxrdp_exit(session);
    trans_delete(trans); /* closes sck[0] */
    g_sck_close(sck[1]);
}

/* Read the next TPKT sent by the server, and return the pduType2 of the
 * data PDU it carries. For a control PDU, also return the action */
static int
read_data_pdu(int *action)
{
    unsigned char data[128];
    int length;

    ck_assert_int_eq(g_sck_can_recv(sck[1], 100), 1);
    ck_assert_int_eq(g_sck_recv(sck[1], data, 4, 0), 4);
    length = (data[2] << 8) | data[3];
    ck_assert_int_gt(length, SHARE_HEADER_OFFSET + 18);
    ck_assert_int_le(length, (int)sizeof(data));
    ck_assert_int_eq(g_sck_recv(sck[1], data + 4, length - 4, 0), length - 4);

    if (data[SHARE_HEADER_OFFSET + 14] == PDUTYPE2_CONTROL)
    {
        *action = data[SHARE_HEADER_OFFSET + 18] |
                  (data[SHARE_HEADER_OFFSET + 19] << 8);
    }
    return data[SHARE_HEADER_OFFSET + 14];
}

/* [MS-RDPBCGR] 1.3.1.1 - the server Synchronize and Control (Cooperate)
 * PDUs follow the Confirm Active PDU, without waiting for the client */
START_TEST(test_xrdp_rdp_finalization__confirm_active__sync_and_cooperate)
{
    struct stream *s;
    int action = 0;

    make_stream(s);
    init_stream(s, 64);
    out_uint32_le(s, 0); /* shareId */
    out_uint16_le(s, 1002); /* originatorId */
    out_uint16_le(s, 0); /* lengthSourceDescriptor */
    out_uint16_le(s, 4); /* lengthCombinedCapabilities */
    out_uint16_le(s, 0); /* numberCapabilities */
    out_uint16_le(s, 0); /* pad */
    s_mark_end(s);
    s->p = s->data;

    ck_assert_int_eq(xrdp_caps_process_confirm_active(session->rdp, s), 0);

    ck_assert_int_eq(read_data_pdu(&action), PDUTYPE2_SYNCHRONISE);
    ck_assert_int_eq(read_data_pdu(&action), PDUTYPE2_CONTROL);
    ck_assert_int_eq(action, RDP_CTL_COOPERATE);
    ck_assert_int_eq(g_sck_can_recv(sck[1], 0), 0);

    free_stream(s);
}
END_TEST

/* The only response to Control (Request Control) is Granted Control */
START_TEST(test_xrdp_rdp_finalization__request_control__granted_control)
{
    struct stream *s;
    int action = 0;

    make_stream(s);
    init_stream(s, 64);
    out_uint32_le(s, 0); /* shareID */
    out_uint8(s, 0); /* pad1 */
    out_uint8(s, 1); /* streamID */
    out_uint16_le(s, 26); /* uncompressedLength */
    out_uint8(s, PDUTYPE2_CONTROL); /* pduType2 */
    out_uint8(s, 0); /* compressedType */
    out_uint16_le(s, 0); /* compressedLength */
    out_uint16_le(s, RDP_CTL_REQUEST_CONTROL); /* action */
    out_uint16_le(s, 0); /* grantId */
    out_uint32_le(s, 0); /* controlId */
    s_mark_end(s);
    s->p = s->data;

    ck_assert_int_eq(xrdp_rdp_process_data(session->rdp, s), 0);

    ck_assert_int_eq(read_data_pdu(&action), PDUTYPE2_CONTROL);
    ck_assert_int_eq(action, RDP_CTL_GRANT_CONTROL);
    ck_assert_int_eq(g_sck_can_recv(sck[1], 0), 0);

    free_stream(s);
}
END_TEST

/******************************************************************************/
Suite *
make_suite_test_xrdp_rdp_finalization(void)
{
    Suite *s;
    TCase *tc;

    s = suite_create("XrdpRdpFinalization");

    tc = tcase_create("xrdp_rdp_finalization");
    tcase_add_checked_fixture(tc, setup, teardown);
    tcase_add_test(tc, test_xrdp_rdp_finalization__confirm_active__sync_and_cooperate);
    tcase_add_test(tc, test_xrdp_rdp_finalization__request_control__granted_control);
    suite_add_tcase(s, tc);

    return s;
}
