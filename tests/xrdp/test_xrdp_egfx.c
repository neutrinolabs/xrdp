/**
 * xrdp: A Remote Desktop Protocol server.
 *
 * Copyright (C) Jay Sorg 2004-2021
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
 * Test driver for XRDP routines
 *
 * If you want to run this driver under valgrind to check for memory leaks,
 * use the following command line:-
 *
 * CK_FORK=no valgrind --leak-check=full --show-leak-kinds=all \
 *     .libs/test_xrdp
 *
 * without the 'CK_FORK=no', memory still allocated by the test driver will
 * be logged
 */

#if defined(HAVE_CONFIG_H)
#include "config_ac.h"
#endif

#include "log.h"
#include "os_calls.h"
#include <stdlib.h>
#include "xrdp_egfx.h"
#include "test_xrdp.h"

START_TEST(test_xrdp_egfx_send_create_surface__happy_path)
{
    struct xrdp_egfx_bulk *bulk = g_new0(struct xrdp_egfx_bulk, 1);

    const int surface_id = 0xFF;
    const int width = 640;
    const int height = 480;
    const int pixel_format = 32;

    struct stream *s = xrdp_egfx_create_surface(
                           bulk, surface_id, width, height, pixel_format);
    s->p = s->data;

    unsigned char descriptor;
    in_uint8(s, descriptor);
    ck_assert_int_eq(0xE0, descriptor);

    free_stream(s);
    g_free(bulk);
}
END_TEST

/******************************************************************************/
/**
 * Check a built PDU against the expected bytes, then free it
 *
 * The expected bytes are laid out as in MS-RDPEGFX section 2.2 :
 * RDP_SEGMENTED_DATA descriptor, RDP8_BULK_ENCODED_DATA header,
 * then the RDPGFX_HEADER and the command body, all little-endian.
 */
static void
check_pdu(struct stream *s, const unsigned char *expected, size_t len)
{
    ck_assert_ptr_ne(s, NULL);
    ck_assert_uint_eq((size_t)(s->end - s->data), len);
    ck_assert_mem_eq(s->data, expected, len);
    free_stream(s);
}

/******************************************************************************/
START_TEST(test_xrdp_egfx_create_surface__bytes)
{
    struct xrdp_egfx_bulk bulk = {0};
    static const unsigned char expected[] =
    {
        0xE0, 0x04,             /* SINGLE descriptor, RDP8 header */
        0x09, 0x00, 0x00, 0x00, /* CREATESURFACE, flags */
        0x0F, 0x00, 0x00, 0x00, /* pduLength */
        0x01, 0x00,             /* surfaceId */
        0x80, 0x02,             /* width 640 */
        0xE0, 0x01,             /* height 480 */
        0x20                    /* pixelFormat XRGB */
    };

    check_pdu(xrdp_egfx_create_surface(&bulk, 1, 640, 480,
                                       XR_PIXEL_FORMAT_XRGB_8888),
              expected, sizeof(expected));
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_delete_surface__bytes)
{
    struct xrdp_egfx_bulk bulk = {0};
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x0A, 0x00, 0x00, 0x00, /* DELETESURFACE, flags */
        0x0A, 0x00, 0x00, 0x00, /* pduLength */
        0x01, 0x00              /* surfaceId */
    };

    check_pdu(xrdp_egfx_delete_surface(&bulk, 1),
              expected, sizeof(expected));
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_map_surface__bytes)
{
    struct xrdp_egfx_bulk bulk = {0};
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x0F, 0x00, 0x00, 0x00, /* MAPSURFACETOOUTPUT, flags */
        0x14, 0x00, 0x00, 0x00, /* pduLength */
        0x01, 0x00,             /* surfaceId */
        0x00, 0x00,             /* reserved */
        0x0A, 0x00, 0x00, 0x00, /* outputOriginX */
        0x14, 0x00, 0x00, 0x00  /* outputOriginY */
    };

    check_pdu(xrdp_egfx_map_surface(&bulk, 1, 10, 20),
              expected, sizeof(expected));
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_fill_surface__bytes)
{
    struct xrdp_egfx_bulk bulk = {0};
    const struct xrdp_egfx_rect rects[2] =
    {
        {0, 0, 10, 20},
        {5, 6, 7, 8}
    };
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x04, 0x00, 0x00, 0x00, /* SOLIDFILL, flags */
        0x20, 0x00, 0x00, 0x00, /* pduLength */
        0x01, 0x00,             /* surfaceId */
        0x33, 0x22, 0x11, 0xFF, /* fillPixel */
        0x02, 0x00,             /* fillRectCount */
        0x00, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x14, 0x00,
        0x05, 0x00, 0x06, 0x00, 0x07, 0x00, 0x08, 0x00
    };

    check_pdu(xrdp_egfx_fill_surface(&bulk, 1, 0xFF112233, 2, rects),
              expected, sizeof(expected));
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_fill_surface__no_rects)
{
    struct xrdp_egfx_bulk bulk = {0};
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x04, 0x00, 0x00, 0x00,
        0x10, 0x00, 0x00, 0x00,
        0x01, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00              /* fillRectCount */
    };

    check_pdu(xrdp_egfx_fill_surface(&bulk, 1, 0, 0, NULL),
              expected, sizeof(expected));
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_surface_to_surface__bytes)
{
    struct xrdp_egfx_bulk bulk = {0};
    const struct xrdp_egfx_rect src_rect = {1, 2, 3, 4};
    const struct xrdp_egfx_point dst_points[2] = {{10, 11}, {12, 13}};
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x05, 0x00, 0x00, 0x00, /* SURFACETOSURFACE, flags */
        0x1E, 0x00, 0x00, 0x00, /* pduLength */
        0x01, 0x00,             /* surfaceIdSrc */
        0x02, 0x00,             /* surfaceIdDest */
        0x01, 0x00, 0x02, 0x00, 0x03, 0x00, 0x04, 0x00, /* rectSrc */
        0x02, 0x00,             /* destPtsCount */
        0x0A, 0x00, 0x0B, 0x00,
        0x0C, 0x00, 0x0D, 0x00
    };

    check_pdu(xrdp_egfx_surface_to_surface(&bulk, 1, 2, &src_rect,
                                           2, dst_points),
              expected, sizeof(expected));
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_frame_start__bytes)
{
    struct xrdp_egfx_bulk bulk = {0};
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x0B, 0x00, 0x00, 0x00, /* STARTFRAME, flags */
        0x10, 0x00, 0x00, 0x00, /* pduLength */
        0x04, 0x03, 0x02, 0x01, /* timestamp */
        0x07, 0x00, 0x00, 0x00  /* frameId */
    };

    check_pdu(xrdp_egfx_frame_start(&bulk, 7, 0x01020304),
              expected, sizeof(expected));
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_frame_end__bytes)
{
    struct xrdp_egfx_bulk bulk = {0};
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x0C, 0x00, 0x00, 0x00, /* ENDFRAME, flags */
        0x0C, 0x00, 0x00, 0x00, /* pduLength */
        0x07, 0x00, 0x00, 0x00  /* frameId */
    };

    check_pdu(xrdp_egfx_frame_end(&bulk, 7), expected, sizeof(expected));
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_capsconfirm__version)
{
    /* The flags field is deliberately not checked, see issue #3942 */
    struct xrdp_egfx_bulk bulk = {0};
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x13, 0x00, 0x00, 0x00, /* CAPSCONFIRM, flags */
        0x14, 0x00, 0x00, 0x00, /* pduLength */
        0x02, 0x00, 0x0A, 0x00, /* version 10.0 */
        0x04, 0x00, 0x00, 0x00  /* capsDataLength */
    };
    struct stream *s;

    s = xrdp_egfx_capsconfirm(&bulk, XR_RDPGFX_CAPVERSION_10, 0);
    ck_assert_ptr_ne(s, NULL);
    ck_assert_uint_eq((size_t)(s->end - s->data), sizeof(expected) + 4);
    ck_assert_mem_eq(s->data, expected, sizeof(expected));
    free_stream(s);
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_wire_to_surface1__bytes)
{
    struct xrdp_egfx_bulk bulk = {0};
    struct xrdp_egfx_rect dest_rect = {0, 0, 2, 2};
    unsigned char data[4] = {0xAA, 0xBB, 0xCC, 0xDD};
    static const unsigned char expected[] =
    {
        0xE1,                   /* MULTIPART descriptor */
        0x02, 0x00,             /* segmentCount */
        0x1D, 0x00, 0x00, 0x00, /* uncompressedSize */
        /* segment 1: header and fixed fields */
        0x1A, 0x00, 0x00, 0x00, /* segment size */
        0x04,                   /* RDP8 header */
        0x01, 0x00, 0x00, 0x00, /* WIRETOSURFACE_1, flags */
        0x1D, 0x00, 0x00, 0x00, /* pduLength */
        0x01, 0x00,             /* surfaceId */
        0x00, 0x00,             /* codecId UNCOMPRESSED */
        0x20,                   /* pixelFormat */
        0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, /* destRect */
        0x04, 0x00, 0x00, 0x00, /* bitmapDataLength */
        /* segment 2: bitmap data */
        0x05, 0x00, 0x00, 0x00,
        0x04,
        0xAA, 0xBB, 0xCC, 0xDD
    };

    check_pdu(xrdp_egfx_wire_to_surface1(&bulk, 1,
                                         XR_RDPGFX_CODECID_UNCOMPRESSED,
                                         XR_PIXEL_FORMAT_XRGB_8888,
                                         &dest_rect, data, sizeof(data)),
              expected, sizeof(expected));
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_wire_to_surface1__splits_large_data)
{
    /* One byte more than a part can hold forces a second data segment */
    enum { DATA_LEN = 0xFFFF + 2 };
    struct xrdp_egfx_bulk bulk = {0};
    struct xrdp_egfx_rect dest_rect = {0, 0, 1, 1};
    unsigned char *data = (unsigned char *)g_malloc(DATA_LEN, 0);
    struct stream *s;
    uint32_t v32;
    uint16_t v16;

    ck_assert_ptr_ne(data, NULL);
    memset(data, 0x5A, DATA_LEN);
    s = xrdp_egfx_wire_to_surface1(&bulk, 1, XR_RDPGFX_CODECID_PLANAR,
                                   XR_PIXEL_FORMAT_XRGB_8888,
                                   &dest_rect, data, DATA_LEN);
    ck_assert_ptr_ne(s, NULL);
    /* descriptor + count + size, then three segments (4 byte size and
     * RDP8 header each) */
    ck_assert_uint_eq((size_t)(s->end - s->data),
                      (size_t)(7 + (5 + 25) + (5 + 0xFFFF) + (5 + 2)));
    s->p = s->data + 1;
    in_uint16_le(s, v16);
    ck_assert_uint_eq(v16, 3);
    in_uint32_le(s, v32);
    ck_assert_uint_eq(v32, 25 + DATA_LEN);
    /* sizes of the second and third segments */
    s->p = s->data + 7 + 30;
    in_uint32_le(s, v32);
    ck_assert_uint_eq(v32, 1 + 0xFFFF);
    s->p = s->data + 7 + 30 + 5 + 0xFFFF;
    in_uint32_le(s, v32);
    ck_assert_uint_eq(v32, 1 + 2);
    /* the payload survives the split */
    ck_assert_uint_eq((unsigned char)s->end[-1], 0x5A);
    ck_assert_uint_eq((unsigned char)s->data[7 + 30 + 5], 0x5A);

    free_stream(s);
    g_free(data);
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_wire_to_surface2__bytes)
{
    struct xrdp_egfx_bulk bulk = {0};
    unsigned char data[2] = {0xAA, 0xBB};
    static const unsigned char expected[] =
    {
        0xE1,
        0x02, 0x00,
        0x17, 0x00, 0x00, 0x00, /* uncompressedSize */
        0x16, 0x00, 0x00, 0x00, /* segment size */
        0x04,
        0x02, 0x00, 0x00, 0x00, /* WIRETOSURFACE_2, flags */
        0x17, 0x00, 0x00, 0x00, /* pduLength */
        0x01, 0x00,             /* surfaceId */
        0x03, 0x00,             /* codecId CAVIDEO */
        0x05, 0x00, 0x00, 0x00, /* codecContextId */
        0x20,                   /* pixelFormat */
        0x02, 0x00, 0x00, 0x00, /* bitmapDataLength */
        0x03, 0x00, 0x00, 0x00,
        0x04,
        0xAA, 0xBB
    };

    check_pdu(xrdp_egfx_wire_to_surface2(&bulk, 1,
                                         XR_RDPGFX_CODECID_CAVIDEO, 5,
                                         XR_PIXEL_FORMAT_XRGB_8888,
                                         data, sizeof(data)),
              expected, sizeof(expected));
}
END_TEST

/******************************************************************************/
/* Reset graphics PDUs are always 340 bytes long, padded with zeros */
static void
put_le32(unsigned char *buf, size_t offset, uint32_t value)
{
    buf[offset] = value & 0xFF;
    buf[offset + 1] = (value >> 8) & 0xFF;
    buf[offset + 2] = (value >> 16) & 0xFF;
    buf[offset + 3] = (value >> 24) & 0xFF;
}

/******************************************************************************/
START_TEST(test_xrdp_egfx_reset_graphics__no_monitors)
{
    /* No monitors means one implicit monitor covering the session */
    struct xrdp_egfx_bulk bulk = {0};
    unsigned char expected[2 + 340] = {0xE0, 0x04, 0x0E};

    put_le32(expected, 6, 340);     /* pduLength */
    put_le32(expected, 10, 1920);   /* width */
    put_le32(expected, 14, 1080);   /* height */
    put_le32(expected, 18, 1);      /* monitorCount */
    put_le32(expected, 30, 1919);   /* right */
    put_le32(expected, 34, 1079);   /* bottom */
    put_le32(expected, 38, 1);      /* flags PRIMARY */

    check_pdu(xrdp_egfx_reset_graphics(&bulk, 1920, 1080, 0, NULL),
              expected, sizeof(expected));
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_reset_graphics__two_monitors)
{
    struct xrdp_egfx_bulk bulk = {0};
    struct monitor_info mi[2] = {{0}};
    unsigned char expected[2 + 340] = {0xE0, 0x04, 0x0E};

    mi[0].right = 1919;
    mi[0].bottom = 1079;
    mi[0].is_primary = 1;
    mi[1].left = 1920;
    mi[1].right = 3839;
    mi[1].bottom = 1079;

    put_le32(expected, 6, 340);
    put_le32(expected, 10, 3840);
    put_le32(expected, 14, 1080);
    put_le32(expected, 18, 2);
    put_le32(expected, 30, 1919);   /* monitor 0 right */
    put_le32(expected, 34, 1079);   /* monitor 0 bottom */
    put_le32(expected, 38, 1);      /* monitor 0 flags */
    put_le32(expected, 42, 1920);   /* monitor 1 left */
    put_le32(expected, 50, 3839);   /* monitor 1 right */
    put_le32(expected, 54, 1079);   /* monitor 1 bottom */

    check_pdu(xrdp_egfx_reset_graphics(&bulk, 3840, 1080, 2, mi),
              expected, sizeof(expected));
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_reset_graphics__too_many_monitors)
{
    struct xrdp_egfx_bulk bulk = {0};
    struct monitor_info mi[17] = {{0}};

    ck_assert_ptr_eq(xrdp_egfx_reset_graphics(&bulk, 1920, 1080, 17, mi),
                     NULL);
}
END_TEST

/******************************************************************************/
/* As check_pdu(), for an array of expected bytes */
#define CHECK_STREAM(s, expected) \
    check_pdu((s), (expected), sizeof(expected))

/******************************************************************************/
/* Sets up a stream for reading a PDU from the client */
static void
set_in_stream(struct stream *s, const unsigned char *data, int len)
{
    g_memset(s, 0, sizeof(*s));
    s->data = (char *)data;
    s->p = s->data;
    s->end = s->data + len;
    s->size = len;
}

/******************************************************************************/
struct caps_result
{
    int calls;
    int num_caps;
    int versions[8];
    int flags[8];
};

static int
test_caps_advertise(void *user, int num_caps, int *version, int *flags)
{
    struct caps_result *result = (struct caps_result *)user;
    int i;

    ++result->calls;
    result->num_caps = num_caps;
    for (i = 0; i < num_caps && i < 8; ++i)
    {
        result->versions[i] = version[i];
        result->flags[i] = flags[i];
    }
    return 0;
}

/******************************************************************************/
struct ack_result
{
    int calls;
    uint32_t queue_depth;
    int frame_id;
    int frames_decoded;
};

static int
test_frame_ack(void *user, uint32_t queue_depth, int frame_id,
               int frames_decoded)
{
    struct ack_result *result = (struct ack_result *)user;

    ++result->calls;
    result->queue_depth = queue_depth;
    result->frame_id = frame_id;
    result->frames_decoded = frames_decoded;
    return 0;
}

/******************************************************************************/
/* RDPGFX_CAPS_CONFIRM_PDU */
START_TEST(test_xrdp_egfx_capsconfirm)
{
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x13, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00,
        0x01, 0x07, 0x0A, 0x00, /* version */
        0x04, 0x00, 0x00, 0x00, /* capsDataLength */
        0x20, 0x00, 0x00, 0x00  /* flags */
    };

    CHECK_STREAM(xrdp_egfx_capsconfirm(NULL, XR_RDPGFX_CAPVERSION_107,
                                       XR_RDPGFX_CAPS_FLAG_AVC_DISABLED),
                 expected);
}
END_TEST

/******************************************************************************/
/* RDPGFX_CAPS_CONFIRM_PDU containing RDPGFX_CAPSET_VERSION101 */
START_TEST(test_xrdp_egfx_capsconfirm_version101)
{
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x13, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00,
        0x00, 0x01, 0x0A, 0x00, /* version */
        0x10, 0x00, 0x00, 0x00, /* capsDataLength */
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* reserved */
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };

    /* The flags are ignored for this version */
    CHECK_STREAM(xrdp_egfx_capsconfirm(NULL, XR_RDPGFX_CAPVERSION_101,
                                       0x12345678),
                 expected);
}
END_TEST

/******************************************************************************/
/* Checks the fixed part of a RDPGFX_RESET_GRAPHICS_PDU. The PDU is always
   340 bytes long, whatever the number of monitors */
static void
check_reset_graphics(struct stream *s, int width, int height,
                     int monitor_count)
{
    unsigned char *p;
    int i;

    ck_assert_ptr_nonnull(s);
    ck_assert_int_eq((int)(s->end - s->data), 2 + 340);
    p = (unsigned char *)s->data;
    ck_assert_int_eq(p[0], 0xE0);
    ck_assert_int_eq(p[1], 0x04);
    p += 2;
    /* cmdId */
    ck_assert_int_eq(p[0] | (p[1] << 8), XR_RDPGFX_CMDID_RESETGRAPHICS);
    /* flags */
    ck_assert_int_eq(p[2] | (p[3] << 8), 0);
    /* pduLength */
    ck_assert_int_eq(p[4] | (p[5] << 8) | (p[6] << 16) | (p[7] << 24), 340);
    ck_assert_int_eq(p[8] | (p[9] << 8) | (p[10] << 16) | (p[11] << 24),
                     width);
    ck_assert_int_eq(p[12] | (p[13] << 8) | (p[14] << 16) | (p[15] << 24),
                     height);
    ck_assert_int_eq(p[16] | (p[17] << 8) | (p[18] << 16) | (p[19] << 24),
                     monitor_count);
    /* Everything after the monitor definitions is padding */
    for (i = 20 + monitor_count * 20; i < 340; ++i)
    {
        ck_assert_msg(p[i] == 0, "pad byte %d is 0x%02x", i, p[i]);
    }
}

/******************************************************************************/
START_TEST(test_xrdp_egfx_reset_graphics_max_monitors)
{
    static const unsigned char expected_last_monitor[] =
    {
        0x00, 0x3C, 0x00, 0x00, /* left */
        0x00, 0x00, 0x00, 0x00, /* top */
        0xFF, 0x3F, 0x00, 0x00, /* right */
        0xFF, 0x02, 0x00, 0x00, /* bottom */
        0x00, 0x00, 0x00, 0x00  /* flags */
    };
    struct monitor_info mi[17];
    struct stream *s;
    int i;

    g_memset(mi, 0, sizeof(mi));
    for (i = 0; i < 17; ++i)
    {
        mi[i].left = i * 1024;
        mi[i].right = mi[i].left + 1023;
        mi[i].bottom = 767;
        mi[i].is_primary = (i == 0);
    }

    /* 16 monitors exactly fill the PDU */
    s = xrdp_egfx_reset_graphics(NULL, 16 * 1024, 768, 16, mi);
    check_reset_graphics(s, 16 * 1024, 768, 16);
    ck_assert_int_eq(g_memcmp(s->data + 2 + 20 + 15 * 20,
                              expected_last_monitor,
                              sizeof(expected_last_monitor)), 0);
    free_stream(s);

    /* More than that can't be sent */
    ck_assert_ptr_null(xrdp_egfx_reset_graphics(NULL, 17 * 1024, 768,
                       17, mi));
}
END_TEST

/******************************************************************************/
/* RDPGFX_DELETE_ENCODING_CONTEXT_PDU */
START_TEST(test_xrdp_egfx_delete_encoding_context)
{
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x03, 0x00, 0x00, 0x00, 0x0E, 0x00, 0x00, 0x00,
        0x05, 0x00,             /* surfaceId */
        0xD4, 0xC3, 0xB2, 0xA1  /* codecContextId */
    };

    CHECK_STREAM(xrdp_egfx_delete_encoding_context(NULL, 5, 0xA1B2C3D4),
                 expected);
}
END_TEST

/******************************************************************************/
/* RDPGFX_SURFACE_TO_CACHE_PDU */
START_TEST(test_xrdp_egfx_surface_to_cache)
{
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x06, 0x00, 0x00, 0x00, 0x1C, 0x00, 0x00, 0x00,
        0x05, 0x00,             /* surfaceId */
        0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, /* cacheKey */
        0x02, 0x01,             /* cacheSlot */
        0x01, 0x00, 0x02, 0x00, 0x03, 0x00, 0x04, 0x00 /* rectSrc */
    };
    static const struct xrdp_egfx_rect src_rect = {1, 2, 3, 4};

    CHECK_STREAM(xrdp_egfx_surface_to_cache(NULL, 5, 0x1122334455667788ULL,
                                            0x0102, &src_rect),
                 expected);
}
END_TEST

/******************************************************************************/
/* RDPGFX_CACHE_TO_SURFACE_PDU */
START_TEST(test_xrdp_egfx_cache_to_surface)
{
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x07, 0x00, 0x00, 0x00, 0x16, 0x00, 0x00, 0x00,
        0x02, 0x01,             /* cacheSlot */
        0x05, 0x00,             /* surfaceId */
        0x02, 0x00,             /* destPtsCount */
        0x0A, 0x00, 0x14, 0x00,
        0x1E, 0x00, 0x28, 0x00
    };
    static const unsigned char expected_no_points[] =
    {
        0xE0, 0x04,
        0x07, 0x00, 0x00, 0x00, 0x0E, 0x00, 0x00, 0x00,
        0x02, 0x01,             /* cacheSlot */
        0x05, 0x00,             /* surfaceId */
        0x00, 0x00              /* destPtsCount */
    };
    static const struct xrdp_egfx_point pts[] =
    {
        {10, 20}, {30, 40}
    };

    CHECK_STREAM(xrdp_egfx_cache_to_surface(NULL, 0x0102, 5, 2, pts),
                 expected);
    CHECK_STREAM(xrdp_egfx_cache_to_surface(NULL, 0x0102, 5, 0, NULL),
                 expected_no_points);

    /* destPtsCount is a 16-bit field */
    ck_assert_ptr_null(xrdp_egfx_cache_to_surface(NULL, 0x0102, 5, -1, pts));
    ck_assert_ptr_null(xrdp_egfx_cache_to_surface(NULL, 0x0102, 5,
                       0x10000, pts));
}
END_TEST

/******************************************************************************/
/* RDPGFX_EVICT_CACHE_ENTRY_PDU */
START_TEST(test_xrdp_egfx_evict_cache_entry)
{
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x08, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x00, 0x00,
        0x02, 0x01              /* cacheSlot */
    };

    CHECK_STREAM(xrdp_egfx_evict_cache_entry(NULL, 0x0102), expected);
}
END_TEST

/******************************************************************************/
/* RDPGFX_CACHE_IMPORT_REPLY_PDU */
START_TEST(test_xrdp_egfx_cache_import_reply)
{
    static const unsigned char expected_none[] =
    {
        0xE0, 0x04,
        0x11, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x00, 0x00,
        0x00, 0x00              /* importedEntriesCount */
    };
    static const unsigned char expected_two[] =
    {
        0xE0, 0x04,
        0x11, 0x00, 0x00, 0x00, 0x0E, 0x00, 0x00, 0x00,
        0x02, 0x00,             /* importedEntriesCount */
        0x01, 0x00,             /* cacheSlots */
        0x03, 0x02
    };
    static const uint16_t slots[] = {1, 0x0203};

    CHECK_STREAM(xrdp_egfx_cache_import_reply(NULL, 0, NULL), expected_none);
    CHECK_STREAM(xrdp_egfx_cache_import_reply(NULL, 2, slots), expected_two);

    /* Can't import more entries than the client is allowed to offer */
    ck_assert_ptr_null(xrdp_egfx_cache_import_reply(NULL, -1, slots));
    ck_assert_ptr_null(
        xrdp_egfx_cache_import_reply(NULL,
                                     XR_RDPGFX_CACHE_IMPORT_OFFER_LIMIT,
                                     slots));
}
END_TEST

/******************************************************************************/
/* RDPGFX_MAP_SURFACE_TO_WINDOW_PDU */
START_TEST(test_xrdp_egfx_map_surface_to_window)
{
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x15, 0x00, 0x00, 0x00, 0x1A, 0x00, 0x00, 0x00,
        0x05, 0x00,             /* surfaceId */
        0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, /* windowId */
        0x20, 0x03, 0x00, 0x00, /* mappedWidth */
        0x58, 0x02, 0x00, 0x00  /* mappedHeight */
    };

    CHECK_STREAM(xrdp_egfx_map_surface_to_window(NULL, 5,
                 0x1122334455667788ULL,
                 800, 600),
                 expected);
}
END_TEST

/******************************************************************************/
/* RDPGFX_MAP_SURFACE_TO_SCALED_OUTPUT_PDU */
START_TEST(test_xrdp_egfx_map_surface_to_scaled_output)
{
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x17, 0x00, 0x00, 0x00, 0x1C, 0x00, 0x00, 0x00,
        0x05, 0x00,             /* surfaceId */
        0x00, 0x00,             /* reserved */
        0x10, 0x00, 0x00, 0x00, /* outputOriginX */
        0x20, 0x00, 0x00, 0x00, /* outputOriginY */
        0x80, 0x07, 0x00, 0x00, /* targetWidth */
        0x38, 0x04, 0x00, 0x00  /* targetHeight */
    };

    CHECK_STREAM(xrdp_egfx_map_surface_to_scaled_output(NULL, 5, 0x10, 0x20,
                 1920, 1080),
                 expected);
}
END_TEST

/******************************************************************************/
/* RDPGFX_MAP_SURFACE_TO_SCALED_WINDOW_PDU */
START_TEST(test_xrdp_egfx_map_surface_to_scaled_window)
{
    static const unsigned char expected[] =
    {
        0xE0, 0x04,
        0x18, 0x00, 0x00, 0x00, 0x22, 0x00, 0x00, 0x00,
        0x05, 0x00,             /* surfaceId */
        0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, /* windowId */
        0x20, 0x03, 0x00, 0x00, /* mappedWidth */
        0x58, 0x02, 0x00, 0x00, /* mappedHeight */
        0x40, 0x06, 0x00, 0x00, /* targetWidth */
        0xB0, 0x04, 0x00, 0x00  /* targetHeight */
    };

    CHECK_STREAM(xrdp_egfx_map_surface_to_scaled_window(NULL, 5,
                 0x1122334455667788ULL,
                 800, 600, 1600, 1200),
                 expected);
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_caps_confirm_flags)
{
    const int thin = XR_RDPGFX_CAPS_FLAG_THINCLIENT;
    const int small = XR_RDPGFX_CAPS_FLAG_SMALL_CACHE;
    const int avc420 = XR_RDPGFX_CAPS_FLAG_AVC420_ENABLED;
    const int avc_off = XR_RDPGFX_CAPS_FLAG_AVC_DISABLED;
    const int avc_thin = XR_RDPGFX_CAPS_FLAG_AVC_THINCLIENT;
    const int no_scale = XR_RDPGFX_CAPS_FLAG_SCALEDMAP_DISABLE;

    /* Version 8 has no codec flags */
    ck_assert_int_eq(
        xrdp_egfx_caps_confirm_flags(XR_RDPGFX_CAPVERSION_8, thin, 0),
        thin);
    ck_assert_int_eq(
        xrdp_egfx_caps_confirm_flags(XR_RDPGFX_CAPVERSION_8, small, 1),
        small);

    /* Version 8.1 says whether AVC420 will be used */
    ck_assert_int_eq(
        xrdp_egfx_caps_confirm_flags(XR_RDPGFX_CAPVERSION_81,
                                     small | avc420, 1),
        small | avc420);
    ck_assert_int_eq(
        xrdp_egfx_caps_confirm_flags(XR_RDPGFX_CAPVERSION_81,
                                     small | avc420, 0),
        small);
    ck_assert_int_eq(
        xrdp_egfx_caps_confirm_flags(XR_RDPGFX_CAPVERSION_81, thin, 0),
        thin);

    /* Version 10.1 has no flags */
    ck_assert_int_eq(
        xrdp_egfx_caps_confirm_flags(XR_RDPGFX_CAPVERSION_101, 0x1234, 0),
        0);
    ck_assert_int_eq(
        xrdp_egfx_caps_confirm_flags(XR_RDPGFX_CAPVERSION_101, 0x1234, 1),
        0);

    /* Version 10 and later say whether AVC is not being used */
    ck_assert_int_eq(
        xrdp_egfx_caps_confirm_flags(XR_RDPGFX_CAPVERSION_10, 0, 1),
        0);
    ck_assert_int_eq(
        xrdp_egfx_caps_confirm_flags(XR_RDPGFX_CAPVERSION_10, 0, 0),
        avc_off);
    ck_assert_int_eq(
        xrdp_egfx_caps_confirm_flags(XR_RDPGFX_CAPVERSION_102,
                                     small | avc_off, 0),
        small | avc_off);
    ck_assert_int_eq(
        xrdp_egfx_caps_confirm_flags(XR_RDPGFX_CAPVERSION_107,
                                     small | avc_thin | no_scale, 1),
        small | avc_thin | no_scale);
    /* AVC_THINCLIENT can't be set along with AVC_DISABLED */
    ck_assert_int_eq(
        xrdp_egfx_caps_confirm_flags(XR_RDPGFX_CAPVERSION_107,
                                     small | avc_thin | no_scale, 0),
        small | avc_off | no_scale);
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_get_max_cache_slots)
{
    struct xrdp_egfx egfx;

    g_memset(&egfx, 0, sizeof(egfx));
    /* Capabilities not confirmed */
    ck_assert_int_eq(xrdp_egfx_get_max_cache_slots(&egfx), 0);

    egfx.caps_version = XR_RDPGFX_CAPVERSION_8;
    egfx.caps_flags = 0;
    ck_assert_int_eq(xrdp_egfx_get_max_cache_slots(&egfx), 25600);
    egfx.caps_flags = XR_RDPGFX_CAPS_FLAG_THINCLIENT;
    ck_assert_int_eq(xrdp_egfx_get_max_cache_slots(&egfx), 4096);

    egfx.caps_version = XR_RDPGFX_CAPVERSION_81;
    egfx.caps_flags = XR_RDPGFX_CAPS_FLAG_SMALL_CACHE |
                      XR_RDPGFX_CAPS_FLAG_AVC420_ENABLED;
    ck_assert_int_eq(xrdp_egfx_get_max_cache_slots(&egfx), 4096);
    egfx.caps_flags = XR_RDPGFX_CAPS_FLAG_AVC420_ENABLED;
    ck_assert_int_eq(xrdp_egfx_get_max_cache_slots(&egfx), 25600);

    egfx.caps_version = XR_RDPGFX_CAPVERSION_101;
    egfx.caps_flags = 0;
    ck_assert_int_eq(xrdp_egfx_get_max_cache_slots(&egfx), 25600);

    /* Version 10.3 always has the small cache */
    egfx.caps_version = XR_RDPGFX_CAPVERSION_103;
    egfx.caps_flags = 0;
    ck_assert_int_eq(xrdp_egfx_get_max_cache_slots(&egfx), 4096);

    egfx.caps_version = XR_RDPGFX_CAPVERSION_107;
    egfx.caps_flags = XR_RDPGFX_CAPS_FLAG_AVC_DISABLED;
    ck_assert_int_eq(xrdp_egfx_get_max_cache_slots(&egfx), 25600);
    egfx.caps_flags |= XR_RDPGFX_CAPS_FLAG_SMALL_CACHE;
    ck_assert_int_eq(xrdp_egfx_get_max_cache_slots(&egfx), 4096);
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_scaled_map_supported)
{
    struct xrdp_egfx egfx;

    g_memset(&egfx, 0, sizeof(egfx));
    ck_assert_int_eq(xrdp_egfx_scaled_map_supported(&egfx), 0);

    egfx.caps_version = XR_RDPGFX_CAPVERSION_106;
    ck_assert_int_eq(xrdp_egfx_scaled_map_supported(&egfx), 0);

    egfx.caps_version = XR_RDPGFX_CAPVERSION_107;
    ck_assert_int_eq(xrdp_egfx_scaled_map_supported(&egfx), 1);

    egfx.caps_flags = XR_RDPGFX_CAPS_FLAG_SCALEDMAP_DISABLE;
    ck_assert_int_eq(xrdp_egfx_scaled_map_supported(&egfx), 0);
}
END_TEST

/******************************************************************************/
/* Cache slots the client doesn't have are rejected before anything
   is sent */
START_TEST(test_xrdp_egfx_send_cache_checks)
{
    static const struct xrdp_egfx_rect src_rect = {1, 2, 3, 4};
    static const struct xrdp_egfx_point pt = {10, 20};
    struct xrdp_egfx egfx;

    /* There's no session in this structure, so anything which
       gets past the checks will fail the test by crashing */
    g_memset(&egfx, 0, sizeof(egfx));

    /* Cache slots are one-based */
    egfx.caps_version = XR_RDPGFX_CAPVERSION_107;
    egfx.caps_flags = XR_RDPGFX_CAPS_FLAG_SMALL_CACHE;
    ck_assert_int_ne(xrdp_egfx_send_surface_to_cache(&egfx, 1, 99, 0,
                     &src_rect), 0);
    ck_assert_int_ne(xrdp_egfx_send_surface_to_cache(&egfx, 1, 99, 4097,
                     &src_rect), 0);
    ck_assert_int_ne(xrdp_egfx_send_cache_to_surface(&egfx, 0, 1, 1, &pt), 0);
    ck_assert_int_ne(xrdp_egfx_send_cache_to_surface(&egfx, 4097, 1, 1, &pt),
                     0);
    ck_assert_int_ne(xrdp_egfx_send_evict_cache_entry(&egfx, 0), 0);
    ck_assert_int_ne(xrdp_egfx_send_evict_cache_entry(&egfx, 4097), 0);
}
END_TEST

/******************************************************************************/
/* A scaled mapping isn't sent to a client which has said
   it doesn't support them */
START_TEST(test_xrdp_egfx_send_scaled_output_check)
{
    struct xrdp_egfx egfx;

    /* There's no session in this structure, so anything which
       gets past the check will fail the test by crashing */
    g_memset(&egfx, 0, sizeof(egfx));
    egfx.caps_version = XR_RDPGFX_CAPVERSION_107;
    egfx.caps_flags = XR_RDPGFX_CAPS_FLAG_SCALEDMAP_DISABLE;
    ck_assert_int_ne(
        xrdp_egfx_send_map_surface_to_scaled_output(&egfx, 1, 0, 0,
                800, 600), 0);
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_send_scaled_window_check)
{
    struct xrdp_egfx egfx;

    /* There's no session in this structure, so anything which
       gets past the check will fail the test by crashing */
    g_memset(&egfx, 0, sizeof(egfx));
    egfx.caps_version = XR_RDPGFX_CAPVERSION_107;
    egfx.caps_flags = XR_RDPGFX_CAPS_FLAG_SCALEDMAP_DISABLE;
    ck_assert_int_ne(
        xrdp_egfx_send_map_surface_to_scaled_window(&egfx, 1, 99, 400, 300,
                800, 600), 0);
}
END_TEST

/******************************************************************************/
/* RDPGFX_CAPS_ADVERTISE_PDU */
START_TEST(test_xrdp_egfx_process_caps_advertise)
{
    static const unsigned char pdu[] =
    {
        0x12, 0x00, 0x00, 0x00, 0x56, 0x00, 0x00, 0x00,
        0x05, 0x00,             /* capsSetCount */
        /* RDPGFX_CAPSET_VERSION8 */
        0x04, 0x00, 0x08, 0x00, 0x04, 0x00, 0x00, 0x00,
        0x02, 0x00, 0x00, 0x00,
        /* RDPGFX_CAPSET_VERSION101 */
        0x00, 0x01, 0x0A, 0x00, 0x10, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        /* A capability set we don't know about, with more data
           than we are able to make use of */
        0x00, 0x00, 0x0B, 0x00, 0x08, 0x00, 0x00, 0x00,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        /* RDPGFX_CAPSET_VERSION101 of the wrong length */
        0x00, 0x01, 0x0A, 0x00, 0x04, 0x00, 0x00, 0x00,
        0xFF, 0xFF, 0xFF, 0xFF,
        /* RDPGFX_CAPSET_VERSION107 */
        0x01, 0x07, 0x0A, 0x00, 0x04, 0x00, 0x00, 0x00,
        0x20, 0x00, 0x00, 0x00
    };
    struct xrdp_egfx egfx;
    struct caps_result result;
    struct stream s;

    ck_assert_int_eq((int)sizeof(pdu), 0x56);

    g_memset(&egfx, 0, sizeof(egfx));
    g_memset(&result, 0, sizeof(result));
    egfx.user = &result;
    egfx.caps_advertise = test_caps_advertise;

    set_in_stream(&s, pdu, sizeof(pdu));
    ck_assert_int_eq(xrdp_egfx_process(&egfx, &s), 0);

    ck_assert_int_eq(result.calls, 1);
    ck_assert_int_eq(result.num_caps, 3);
    ck_assert_int_eq(result.versions[0], XR_RDPGFX_CAPVERSION_8);
    ck_assert_int_eq(result.flags[0], XR_RDPGFX_CAPS_FLAG_SMALL_CACHE);
    ck_assert_int_eq(result.versions[1], XR_RDPGFX_CAPVERSION_101);
    ck_assert_int_eq(result.flags[1], 0);
    ck_assert_int_eq(result.versions[2], XR_RDPGFX_CAPVERSION_107);
    ck_assert_int_eq(result.flags[2], XR_RDPGFX_CAPS_FLAG_AVC_DISABLED);
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_process_caps_advertise_bad)
{
    /* Two capability sets promised, but only one present */
    static const unsigned char pdu_short[] =
    {
        0x12, 0x00, 0x00, 0x00, 0x16, 0x00, 0x00, 0x00,
        0x02, 0x00,             /* capsSetCount */
        0x04, 0x00, 0x08, 0x00, 0x04, 0x00, 0x00, 0x00,
        0x02, 0x00, 0x00, 0x00
    };
    /* capsDataLength runs off the end of the PDU */
    static const unsigned char pdu_bad_length[] =
    {
        0x12, 0x00, 0x00, 0x00, 0x16, 0x00, 0x00, 0x00,
        0x01, 0x00,             /* capsSetCount */
        0x04, 0x00, 0x08, 0x00, 0x05, 0x00, 0x00, 0x00,
        0x02, 0x00, 0x00, 0x00
    };
    static const unsigned char pdu_no_sets[] =
    {
        0x12, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x00, 0x00,
        0x00, 0x00              /* capsSetCount */
    };
    static const unsigned char pdu_no_count[] =
    {
        0x12, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00
    };
    struct xrdp_egfx egfx;
    struct caps_result result;
    struct stream s;

    g_memset(&egfx, 0, sizeof(egfx));
    g_memset(&result, 0, sizeof(result));
    egfx.user = &result;
    egfx.caps_advertise = test_caps_advertise;

    set_in_stream(&s, pdu_short, sizeof(pdu_short));
    ck_assert_int_ne(xrdp_egfx_process(&egfx, &s), 0);
    set_in_stream(&s, pdu_bad_length, sizeof(pdu_bad_length));
    ck_assert_int_ne(xrdp_egfx_process(&egfx, &s), 0);
    set_in_stream(&s, pdu_no_sets, sizeof(pdu_no_sets));
    ck_assert_int_ne(xrdp_egfx_process(&egfx, &s), 0);
    set_in_stream(&s, pdu_no_count, sizeof(pdu_no_count));
    ck_assert_int_ne(xrdp_egfx_process(&egfx, &s), 0);

    ck_assert_int_eq(result.calls, 0);
}
END_TEST

/******************************************************************************/
/* RDPGFX_FRAME_ACKNOWLEDGE_PDU */
START_TEST(test_xrdp_egfx_process_frame_ack)
{
    /* Two acks in the same message. The second one is asking
       for acks to be suspended */
    static const unsigned char pdu[] =
    {
        0x0D, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00,
        0x02, 0x00, 0x00, 0x00, /* queueDepth */
        0x44, 0x33, 0x22, 0x11, /* frameId */
        0x10, 0x00, 0x00, 0x00, /* totalFramesDecoded */

        0x0D, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00,
        0xFF, 0xFF, 0xFF, 0xFF, /* queueDepth */
        0x45, 0x33, 0x22, 0x11, /* frameId */
        0x11, 0x00, 0x00, 0x00  /* totalFramesDecoded */
    };
    struct xrdp_egfx egfx;
    struct ack_result result;
    struct stream s;

    g_memset(&egfx, 0, sizeof(egfx));
    g_memset(&result, 0, sizeof(result));
    egfx.user = &result;
    egfx.frame_ack = test_frame_ack;

    /* First PDU only */
    set_in_stream(&s, pdu, 20);
    ck_assert_int_eq(xrdp_egfx_process(&egfx, &s), 0);
    ck_assert_int_eq(result.calls, 1);
    ck_assert_int_eq(result.queue_depth, 2);
    ck_assert_int_eq(result.frame_id, 0x11223344);
    ck_assert_int_eq(result.frames_decoded, 16);

    /* Both PDUs */
    g_memset(&result, 0, sizeof(result));
    set_in_stream(&s, pdu, sizeof(pdu));
    ck_assert_int_eq(xrdp_egfx_process(&egfx, &s), 0);
    ck_assert_int_eq(result.calls, 2);
    ck_assert_int_eq(result.queue_depth == XR_SUSPEND_FRAME_ACKNOWLEDGEMENT,
                     1);
    ck_assert_int_eq(result.frame_id, 0x11223345);
    ck_assert_int_eq(result.frames_decoded, 17);
}
END_TEST

/******************************************************************************/
START_TEST(test_xrdp_egfx_process_bad_pdu)
{
    /* frame ack which is too short */
    static const unsigned char pdu_short_ack[] =
    {
        0x0D, 0x00, 0x00, 0x00, 0x0C, 0x00, 0x00, 0x00,
        0x02, 0x00, 0x00, 0x00
    };
    /* pduLength smaller than the RDPGFX_HEADER */
    static const unsigned char pdu_small_length[] =
    {
        0x0D, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00,
        0x02, 0x00, 0x00, 0x00
    };
    /* pduLength bigger than the data received */
    static const unsigned char pdu_big_length[] =
    {
        0x0D, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00,
        0x02, 0x00, 0x00, 0x00
    };
    struct xrdp_egfx egfx;
    struct ack_result result;
    struct stream s;

    g_memset(&egfx, 0, sizeof(egfx));
    g_memset(&result, 0, sizeof(result));
    egfx.user = &result;
    egfx.frame_ack = test_frame_ack;

    set_in_stream(&s, pdu_short_ack, sizeof(pdu_short_ack));
    ck_assert_int_ne(xrdp_egfx_process(&egfx, &s), 0);
    set_in_stream(&s, pdu_small_length, sizeof(pdu_small_length));
    ck_assert_int_ne(xrdp_egfx_process(&egfx, &s), 0);
    set_in_stream(&s, pdu_big_length, sizeof(pdu_big_length));
    ck_assert_int_ne(xrdp_egfx_process(&egfx, &s), 0);

    ck_assert_int_eq(result.calls, 0);
}
END_TEST

/******************************************************************************/
/* PDUs we don't act on are skipped, and don't stop us
   processing what comes after them */
START_TEST(test_xrdp_egfx_process_ignored_pdus)
{
    static const unsigned char pdu[] =
    {
        /* RDPGFX_QOE_FRAME_ACKNOWLEDGE_PDU */
        0x16, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00,
        0x44, 0x33, 0x22, 0x11, /* frameId */
        0x00, 0x10, 0x00, 0x00, /* timestamp */
        0x01, 0x00,             /* timeDiffSE */
        0x02, 0x00,             /* timeDiffEDR */
        /* Not a PDU the client can send */
        0xEE, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x00, 0x00,
        0x01, 0x02,
        /* RDPGFX_FRAME_ACKNOWLEDGE_PDU */
        0x0D, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00,
        0x02, 0x00, 0x00, 0x00, /* queueDepth */
        0x44, 0x33, 0x22, 0x11, /* frameId */
        0x10, 0x00, 0x00, 0x00  /* totalFramesDecoded */
    };
    struct xrdp_egfx egfx;
    struct ack_result result;
    struct stream s;

    g_memset(&egfx, 0, sizeof(egfx));
    g_memset(&result, 0, sizeof(result));
    egfx.user = &result;
    egfx.frame_ack = test_frame_ack;

    set_in_stream(&s, pdu, sizeof(pdu));
    ck_assert_int_eq(xrdp_egfx_process(&egfx, &s), 0);
    ck_assert_int_eq(result.calls, 1);
    ck_assert_int_eq(result.frame_id, 0x11223344);
}
END_TEST

/******************************************************************************/
/* RDPGFX_CACHE_IMPORT_OFFER_PDU */
START_TEST(test_xrdp_egfx_process_cache_import_offer)
{
    static const unsigned char pdu[] =
    {
        0x10, 0x00, 0x00, 0x00, 0x22, 0x00, 0x00, 0x00,
        0x02, 0x00,             /* cacheEntriesCount */
        0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, /* cacheKey */
        0x00, 0x10, 0x00, 0x00, /* bitmapLength */
        0x89, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, /* cacheKey */
        0x00, 0x20, 0x00, 0x00  /* bitmapLength */
    };
    /* Two entries promised, but only one present */
    static const unsigned char pdu_short[] =
    {
        0x10, 0x00, 0x00, 0x00, 0x16, 0x00, 0x00, 0x00,
        0x02, 0x00,             /* cacheEntriesCount */
        0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, /* cacheKey */
        0x00, 0x10, 0x00, 0x00  /* bitmapLength */
    };
    static const unsigned char pdu_no_count[] =
    {
        0x10, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00
    };
    struct xrdp_egfx egfx;
    struct stream s;
    unsigned char *pdu_too_many;
    const int too_many = XR_RDPGFX_CACHE_IMPORT_OFFER_LIMIT;
    const int too_many_len = 8 + 2 + too_many * 12;

    ck_assert_int_eq((int)sizeof(pdu), 0x22);

    /* Capabilities haven't been confirmed, so the offer is checked,
       but no reply is sent. That's just as well, as there's no session
       here to send it on */
    g_memset(&egfx, 0, sizeof(egfx));

    set_in_stream(&s, pdu, sizeof(pdu));
    ck_assert_int_eq(xrdp_egfx_process(&egfx, &s), 0);

    set_in_stream(&s, pdu_short, sizeof(pdu_short));
    ck_assert_int_ne(xrdp_egfx_process(&egfx, &s), 0);
    set_in_stream(&s, pdu_no_count, sizeof(pdu_no_count));
    ck_assert_int_ne(xrdp_egfx_process(&egfx, &s), 0);

    /* The number of entries is limited, even if they are all present */
    pdu_too_many = g_new0(unsigned char, too_many_len);
    ck_assert_ptr_nonnull(pdu_too_many);
    pdu_too_many[0] = 0x10;
    pdu_too_many[4] = too_many_len & 0xFF;
    pdu_too_many[5] = (too_many_len >> 8) & 0xFF;
    pdu_too_many[6] = (too_many_len >> 16) & 0xFF;
    pdu_too_many[8] = too_many & 0xFF;
    pdu_too_many[9] = (too_many >> 8) & 0xFF;
    set_in_stream(&s, pdu_too_many, too_many_len);
    ck_assert_int_ne(xrdp_egfx_process(&egfx, &s), 0);
    g_free(pdu_too_many);
}
END_TEST

/******************************************************************************/
Suite *
make_suite_egfx_base_functions(void)
{
    Suite *s;
    TCase *tc_process_monitors;
    TCase *tc_caps;
    TCase *tc_process;

    s = suite_create("test_xrdp_egfx_base_functions");

    tc_process_monitors = tcase_create("xrdp_egfx_base_functions");
    tcase_add_test(tc_process_monitors,
                   test_xrdp_egfx_send_create_surface__happy_path);
    tcase_add_test(tc_process_monitors, test_xrdp_egfx_create_surface__bytes);
    tcase_add_test(tc_process_monitors, test_xrdp_egfx_delete_surface__bytes);
    tcase_add_test(tc_process_monitors, test_xrdp_egfx_map_surface__bytes);
    tcase_add_test(tc_process_monitors, test_xrdp_egfx_fill_surface__bytes);
    tcase_add_test(tc_process_monitors,
                   test_xrdp_egfx_fill_surface__no_rects);
    tcase_add_test(tc_process_monitors,
                   test_xrdp_egfx_surface_to_surface__bytes);
    tcase_add_test(tc_process_monitors, test_xrdp_egfx_frame_start__bytes);
    tcase_add_test(tc_process_monitors, test_xrdp_egfx_frame_end__bytes);
    tcase_add_test(tc_process_monitors, test_xrdp_egfx_capsconfirm__version);
    tcase_add_test(tc_process_monitors,
                   test_xrdp_egfx_wire_to_surface1__bytes);
    tcase_add_test(tc_process_monitors,
                   test_xrdp_egfx_wire_to_surface1__splits_large_data);
    tcase_add_test(tc_process_monitors,
                   test_xrdp_egfx_wire_to_surface2__bytes);
    tcase_add_test(tc_process_monitors,
                   test_xrdp_egfx_reset_graphics__no_monitors);
    tcase_add_test(tc_process_monitors,
                   test_xrdp_egfx_reset_graphics__two_monitors);
    tcase_add_test(tc_process_monitors,
                   test_xrdp_egfx_reset_graphics__too_many_monitors);

    tcase_add_test(tc_process_monitors, test_xrdp_egfx_capsconfirm);
    tcase_add_test(tc_process_monitors, test_xrdp_egfx_capsconfirm_version101);
    tcase_add_test(tc_process_monitors,
                   test_xrdp_egfx_reset_graphics_max_monitors);
    tcase_add_test(tc_process_monitors,
                   test_xrdp_egfx_delete_encoding_context);
    tcase_add_test(tc_process_monitors, test_xrdp_egfx_surface_to_cache);
    tcase_add_test(tc_process_monitors, test_xrdp_egfx_cache_to_surface);
    tcase_add_test(tc_process_monitors, test_xrdp_egfx_evict_cache_entry);
    tcase_add_test(tc_process_monitors, test_xrdp_egfx_cache_import_reply);
    tcase_add_test(tc_process_monitors, test_xrdp_egfx_map_surface_to_window);
    tcase_add_test(tc_process_monitors,
                   test_xrdp_egfx_map_surface_to_scaled_output);
    tcase_add_test(tc_process_monitors,
                   test_xrdp_egfx_map_surface_to_scaled_window);
    suite_add_tcase(s, tc_process_monitors);

    tc_caps = tcase_create("xrdp_egfx_capabilities");
    tcase_add_test(tc_caps, test_xrdp_egfx_caps_confirm_flags);
    tcase_add_test(tc_caps, test_xrdp_egfx_get_max_cache_slots);
    tcase_add_test(tc_caps, test_xrdp_egfx_scaled_map_supported);
    tcase_add_test(tc_caps, test_xrdp_egfx_send_cache_checks);
    tcase_add_test(tc_caps, test_xrdp_egfx_send_scaled_output_check);
    tcase_add_test(tc_caps, test_xrdp_egfx_send_scaled_window_check);
    suite_add_tcase(s, tc_caps);

    tc_process = tcase_create("xrdp_egfx_process");
    tcase_add_test(tc_process, test_xrdp_egfx_process_caps_advertise);
    tcase_add_test(tc_process, test_xrdp_egfx_process_caps_advertise_bad);
    tcase_add_test(tc_process, test_xrdp_egfx_process_frame_ack);
    tcase_add_test(tc_process, test_xrdp_egfx_process_bad_pdu);
    tcase_add_test(tc_process, test_xrdp_egfx_process_ignored_pdus);
    tcase_add_test(tc_process, test_xrdp_egfx_process_cache_import_offer);
    suite_add_tcase(s, tc_process);

    return s;
}

