/**
 * xrdp: A Remote Desktop Protocol server.
 *
 * Copyright (C) Jay Sorg 2019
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
 * MS-RDPEGFX
 */

/**
 *
 * @file xrdp_egfx.c
 * @brief Stream functions for the EGFX extension to the MSRDP protocol.
 * @author Jay Sorg, Christopher Pitstick
 *
 */

#if defined(HAVE_CONFIG_H)
#include <config_ac.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(XRDP_BULK)
#include "bulk_rdp8_compress.h"
#endif

#include "arch.h"
#include "os_calls.h"
#include "parse.h"
#include "xrdp_egfx.h"
#include "libxrdp.h"
#include "xrdp_channel.h"
#include "xrdp_mm.h"
#include <limits.h>

#define MAX_PART_SIZE 0xFFFF
#define PACKET_COMPR_TYPE_RDP8 0x04 /* MS-RDPEGFX 2.2.5.3 */

// Sanity limit on the number of RDPGFX_CAPSET structures in a
// RDPGFX_CAPS_ADVERTISE_PDU ([MS-RDPEGFX] 2.2.2.18. The document
// itself suggests no limit
#define MAX_CAPSSETCOUNT 1024

/* if you want to dump the uncompressed and compressed data for debugging */
#if 0

#define SAVE_UDATA(_data, _data_bytes) save_udata(_data, _data_bytes)
#define SAVE_CDATA(_data, _data_bytes) save_cdata(_data, _data_bytes)

static int g_udata_index = 0;

/******************************************************************************/
static int
save_udata(const char *udata, int udata_bytes)
{
    char filename[256];
    int fd;
    int rv;

    g_snprintf(filename, 256, "/tmp/udata%4.4X.bin", g_udata_index++);
    fd = g_file_open_ex(filename, 1, 1, 1, 1);
    if (fd == -1)
    {
        return 1;
    }
    rv = g_file_write(fd, udata, udata_bytes) == udata_bytes;
    g_file_close(fd);
    return rv;
}

static int g_cdata_index = 0;

/******************************************************************************/
static int
save_cdata(const char *cdata, int cdata_bytes)
{
    char filename[256];
    int fd;
    int rv;

    g_snprintf(filename, 256, "/tmp/cdata%4.4X.bin", g_cdata_index++);
    fd = g_file_open_ex(filename, 1, 1, 1, 1);
    if (fd == -1)
    {
        return 1;
    }
    rv = g_file_write(fd, cdata, cdata_bytes) == cdata_bytes;
    g_file_close(fd);
    return rv;
}

#else

#define SAVE_UDATA(_data, _data_bytes)
#define SAVE_CDATA(_data, _data_bytes)

#endif

#if defined(XRDP_BULK)
/******************************************************************************/
static int
egfx_bulk_compress(struct xrdp_egfx_bulk *bulk, char **cdata, int *cdata_bytes,
                   int *cflags, const char *data, int data_bytes)
{
    if (bulk == NULL || bulk->handle == NULL)
    {
        return RDP8_ERROR_PARAM;
    }
    if (bulk->flush)
    {
        *cflags |= BULK_PACKET_FLUSHED;
        bulk->flush = 0;
    }
    return rdp8_compress(bulk->handle, cdata, cdata_bytes, cflags,
                         data, data_bytes);
}
#endif

/******************************************************************************/
int
xrdp_egfx_send_data(struct xrdp_egfx *egfx, const char *data, int bytes)
{
    int error;
    int to_send;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_send_data:");

    if (bytes <= 1500)
    {
        error = libxrdp_drdynvc_data(egfx->session, egfx->channel_id,
                                     data, bytes);
    }
    else
    {
        error = libxrdp_drdynvc_data_first(egfx->session, egfx->channel_id,
                                           data, 1500, bytes);
        data += 1500;
        bytes -= 1500;
        while ((bytes > 0) && (error == 0))
        {
            to_send = bytes;
            if (to_send > 1500)
            {
                to_send = 1500;
            }
            error = libxrdp_drdynvc_data(egfx->session, egfx->channel_id,
                                         data, to_send);
            data += to_send;
            bytes -= to_send;
        }
    }
    return error;
}

/******************************************************************************/
int
xrdp_egfx_send_s(struct xrdp_egfx *egfx, struct stream *s)
{
    int error;
    int bytes;

    if (s == NULL)
    {
        return 1;
    }
    bytes = (int) (s->end - s->data);
    error = xrdp_egfx_send_data(egfx, s->data, bytes);
    return error;
}

/******************************************************************************/
struct stream *
xrdp_egfx_create_surface(struct xrdp_egfx_bulk *bulk, int surface_id,
                         int width, int height, int pixel_format)
{
    int bytes;
    struct stream *s;
#if defined(XRDP_BULK)
    char *cdata;
    int cdata_bytes;
    int error;
    int cflags;
#endif

    LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_create_surface:");
    make_stream(s);
    init_stream(s, 8192);
    /* RDP_SEGMENTED_DATA */
    out_uint8(s, 0xE0); /* descriptor = SINGLE */
    /* RDP8_BULK_ENCODED_DATA */
    s_push_layer(s, mcs_hdr, 0);
    out_uint8(s, PACKET_COMPR_TYPE_RDP8); /* may be replaced later */
    s_push_layer(s, iso_hdr, 8); /* RDPGFX_HEADER, pduLength, set later */
    out_uint16_le(s, surface_id);
    out_uint16_le(s, width);
    out_uint16_le(s, height);
    out_uint8(s, pixel_format);
    s_mark_end(s);
    bytes = (int) (s->end - s->iso_hdr);
    s_pop_layer(s, iso_hdr);
    out_uint16_le(s, XR_RDPGFX_CMDID_CREATESURFACE); /* cmdId */
    out_uint16_le(s, 0); /* flags = 0 */
    out_uint32_le(s, bytes);
#if defined(XRDP_BULK)
    cflags = BULK_PACKET_COMPR_TYPE_RDP8 | BULK_PACKET_COMPRESSED;
    SAVE_UDATA(s->iso_hdr, bytes);
    error = egfx_bulk_compress(bulk, &cdata, &cdata_bytes, &cflags,
                               s->iso_hdr, bytes);
    if (error == RDP8_ERROR_NONE)
    {
        SAVE_CDATA(cdata, cdata_bytes);
        LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_create_surface: bytes %d "
                  "cdata_bytes %d", bytes, cdata_bytes);
        /* replace flags and data */
        s->mcs_hdr[0] = cflags;
        s_pop_layer(s, iso_hdr);
        out_uint8a(s, cdata, cdata_bytes);
        s_mark_end(s);
    }
#endif
    return s;
}

/******************************************************************************/
int
xrdp_egfx_send_create_surface(struct xrdp_egfx *egfx, int surface_id,
                              int width, int height, int pixel_format)
{
    int error;
    struct stream *s;

    LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_send_create_surface:");
    s = xrdp_egfx_create_surface(egfx->bulk, surface_id, width, height,
                                 pixel_format);
    error = xrdp_egfx_send_s(egfx, s);
    LOG_DEVEL(LOG_LEVEL_DEBUG, "xrdp_egfx_send_create_surface: xrdp_egfx_send_s "
              "error %d", error);
    free_stream(s);
    return error;
}

/******************************************************************************/
struct stream *
xrdp_egfx_delete_surface(struct xrdp_egfx_bulk *bulk, int surface_id)
{
    int bytes;
    struct stream *s;
#if defined(XRDP_BULK)
    char *cdata;
    int cdata_bytes;
    int error;
    int cflags;
#endif

    LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_delete_surface:");
    make_stream(s);
    init_stream(s, 8192);
    /* RDP_SEGMENTED_DATA */
    out_uint8(s, 0xE0); /* descriptor = SINGLE */
    /* RDP8_BULK_ENCODED_DATA */
    s_push_layer(s, mcs_hdr, 0);
    out_uint8(s, PACKET_COMPR_TYPE_RDP8); /* may be replaced later */
    s_push_layer(s, iso_hdr, 8); /* RDPGFX_HEADER, pduLength, set later */
    out_uint16_le(s, surface_id);
    s_mark_end(s);
    bytes = (int) (s->end - s->iso_hdr);
    s_pop_layer(s, iso_hdr);
    out_uint16_le(s, XR_RDPGFX_CMDID_DELETESURFACE); /* cmdId */
    out_uint16_le(s, 0); /* flags = 0 */
    out_uint32_le(s, bytes);
#if defined(XRDP_BULK)
    cflags = BULK_PACKET_COMPR_TYPE_RDP8 | BULK_PACKET_COMPRESSED;
    SAVE_UDATA(s->iso_hdr, bytes);
    error = egfx_bulk_compress(bulk, &cdata, &cdata_bytes, &cflags,
                               s->iso_hdr, bytes);
    if (error == RDP8_ERROR_NONE)
    {
        SAVE_CDATA(cdata, cdata_bytes);
        LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_delete_surface: bytes %d "
                  "cdata_bytes %d", bytes, cdata_bytes);
        /* replace flags and data */
        s->mcs_hdr[0] = cflags;
        s_pop_layer(s, iso_hdr);
        out_uint8a(s, cdata, cdata_bytes);
        s_mark_end(s);
    }
#endif
    return s;
}

/******************************************************************************/
int
xrdp_egfx_send_delete_surface(struct xrdp_egfx *egfx, int surface_id)
{
    int error;
    struct stream *s;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_send_delete_surface:");
    s = xrdp_egfx_delete_surface(egfx->bulk, surface_id);
    error = xrdp_egfx_send_s(egfx, s);
    LOG_DEVEL(LOG_LEVEL_DEBUG, "xrdp_egfx_send_delete_surface: xrdp_egfx_send_s "
              "error %d", error);
    free_stream(s);
    return error;
}

/******************************************************************************/
struct stream *
xrdp_egfx_map_surface(struct xrdp_egfx_bulk *bulk, int surface_id,
                      int x, int y)
{
    int bytes;
    struct stream *s;
#if defined(XRDP_BULK)
    char *cdata;
    int cdata_bytes;
    int error;
    int cflags;
#endif

    LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_map_surface:");
    make_stream(s);
    init_stream(s, 8192);
    /* RDP_SEGMENTED_DATA */
    out_uint8(s, 0xE0); /* descriptor = SINGLE */
    /* RDP8_BULK_ENCODED_DATA */
    s_push_layer(s, mcs_hdr, 0);
    out_uint8(s, PACKET_COMPR_TYPE_RDP8); /* may be replaced later */
    s_push_layer(s, iso_hdr, 8); /* RDPGFX_HEADER, pduLength, set later */
    out_uint16_le(s, surface_id);
    out_uint16_le(s, 0);
    out_uint32_le(s, x);
    out_uint32_le(s, y);
    s_mark_end(s);
    bytes = (int) (s->end - s->iso_hdr);
    s_pop_layer(s, iso_hdr);
    out_uint16_le(s, XR_RDPGFX_CMDID_MAPSURFACETOOUTPUT); /* cmdId */
    out_uint16_le(s, 0); /* flags = 0 */
    out_uint32_le(s, bytes);
#if defined(XRDP_BULK)
    cflags = BULK_PACKET_COMPR_TYPE_RDP8 | BULK_PACKET_COMPRESSED;
    SAVE_UDATA(s->iso_hdr, bytes);
    error = egfx_bulk_compress(bulk, &cdata, &cdata_bytes, &cflags,
                               s->iso_hdr, bytes);
    if (error == RDP8_ERROR_NONE)
    {
        SAVE_CDATA(cdata, cdata_bytes);
        LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_map_surface: bytes %d "
                  "cdata_bytes %d", bytes, cdata_bytes);
        /* replace flags and data */
        s->mcs_hdr[0] = cflags;
        s_pop_layer(s, iso_hdr);
        out_uint8a(s, cdata, cdata_bytes);
        s_mark_end(s);
    }
#endif
    return s;
}

/******************************************************************************/
int
xrdp_egfx_send_map_surface(struct xrdp_egfx *egfx, int surface_id,
                           int x, int y)
{
    int error;
    struct stream *s;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_send_map_surface:");
    s = xrdp_egfx_map_surface(egfx->bulk, surface_id, x, y);
    error = xrdp_egfx_send_s(egfx, s);
    LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_send_map_surface: xrdp_egfx_send_s "
        "error %d", error);
    free_stream(s);
    return error;
}

/******************************************************************************/
struct stream *
xrdp_egfx_fill_surface(struct xrdp_egfx_bulk *bulk, int surface_id,
                       int fill_color, int num_rects,
                       const struct xrdp_egfx_rect *rects)
{
    int bytes;
    int index;
    struct stream *s;
#if defined(XRDP_BULK)
    char *cdata;
    int cdata_bytes;
    int error;
    int cflags;
#endif

    LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_fill_surface:");
    make_stream(s);
    init_stream(s, 1024 + num_rects * 8);
    /* RDP_SEGMENTED_DATA */
    out_uint8(s, 0xE0); /* descriptor = SINGLE */
    /* RDP8_BULK_ENCODED_DATA */
    s_push_layer(s, mcs_hdr, 0);
    out_uint8(s, PACKET_COMPR_TYPE_RDP8); /* may be replaced later */
    s_push_layer(s, iso_hdr, 8); /* RDPGFX_HEADER, pduLength, set later */
    out_uint16_le(s, surface_id);
    out_uint32_le(s, fill_color);
    out_uint16_le(s, num_rects);
    for (index = 0; index < num_rects; index++)
    {
        out_uint16_le(s, rects[index].x1);
        out_uint16_le(s, rects[index].y1);
        out_uint16_le(s, rects[index].x2);
        out_uint16_le(s, rects[index].y2);
    }
    s_mark_end(s);
    bytes = (int) (s->end - s->iso_hdr);
    s_pop_layer(s, iso_hdr);
    out_uint16_le(s, XR_RDPGFX_CMDID_SOLIDFILL); /* cmdId */
    out_uint16_le(s, 0); /* flags = 0 */
    out_uint32_le(s, bytes);
#if defined(XRDP_BULK)
    cflags = BULK_PACKET_COMPR_TYPE_RDP8 | BULK_PACKET_COMPRESSED;
    SAVE_UDATA(s->iso_hdr, bytes);
    error = egfx_bulk_compress(bulk, &cdata, &cdata_bytes, &cflags,
                               s->iso_hdr, bytes);
    if (error == RDP8_ERROR_NONE)
    {
        SAVE_CDATA(cdata, cdata_bytes);
        LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_fill_surface: bytes %d "
                  "cdata_bytes %d", bytes, cdata_bytes);
        /* replace flags and data */
        s->mcs_hdr[0] = cflags;
        s_pop_layer(s, iso_hdr);
        out_uint8a(s, cdata, cdata_bytes);
        s_mark_end(s);
    }
#endif
    return s;
}

/******************************************************************************/
int
xrdp_egfx_send_fill_surface(struct xrdp_egfx *egfx, int surface_id,
                            int fill_color, int num_rects,
                            const struct xrdp_egfx_rect *rects)
{
    int error;
    struct stream *s;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_send_fill_surface:");
    s = xrdp_egfx_fill_surface(egfx->bulk, surface_id, fill_color,
                               num_rects, rects);
    error = xrdp_egfx_send_s(egfx, s);
    LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_send_fill_surface: xrdp_egfx_send_s "
        "error %d", error);
    free_stream(s);
    return error;
}

/******************************************************************************/
struct stream *
xrdp_egfx_surface_to_surface(struct xrdp_egfx_bulk *bulk, int src_surface_id,
                             int dst_surface_id,
                             const struct xrdp_egfx_rect *src_rect,
                             int num_dst_points,
                             const struct xrdp_egfx_point *dst_points)
{
    int bytes;
    int index;
    struct stream *s;
#if defined(XRDP_BULK)
    char *cdata;
    int cdata_bytes;
    int error;
    int cflags;
#endif

    LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_surface_to_surface:");
    make_stream(s);
    init_stream(s, 1024 + num_dst_points * 4);
    /* RDP_SEGMENTED_DATA */
    out_uint8(s, 0xE0); /* descriptor = SINGLE */
    /* RDP8_BULK_ENCODED_DATA */
    s_push_layer(s, mcs_hdr, 0);
    out_uint8(s, PACKET_COMPR_TYPE_RDP8); /* may be replaced later */
    s_push_layer(s, iso_hdr, 8); /* RDPGFX_HEADER, pduLength, set later */
    out_uint16_le(s, src_surface_id);
    out_uint16_le(s, dst_surface_id);
    out_uint16_le(s, src_rect->x1);
    out_uint16_le(s, src_rect->y1);
    out_uint16_le(s, src_rect->x2);
    out_uint16_le(s, src_rect->y2);
    out_uint16_le(s, num_dst_points);
    for (index = 0; index < num_dst_points; index++)
    {
        out_uint16_le(s, dst_points[index].x);
        out_uint16_le(s, dst_points[index].y);
    }
    s_mark_end(s);
    bytes = (int) (s->end - s->iso_hdr);
    s_pop_layer(s, iso_hdr);
    out_uint16_le(s, XR_RDPGFX_CMDID_SURFACETOSURFACE); /* cmdId */
    out_uint16_le(s, 0); /* flags = 0 */
    out_uint32_le(s, bytes);
#if defined(XRDP_BULK)
    cflags = BULK_PACKET_COMPR_TYPE_RDP8 | BULK_PACKET_COMPRESSED;
    SAVE_UDATA(s->iso_hdr, bytes);
    error = egfx_bulk_compress(bulk, &cdata, &cdata_bytes, &cflags,
                               s->iso_hdr, bytes);
    if (error == RDP8_ERROR_NONE)
    {
        SAVE_CDATA(cdata, cdata_bytes);
        LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_surface_to_surface: bytes %d "
                  "cdata_bytes %d", bytes, cdata_bytes);
        /* replace flags and data */
        s->mcs_hdr[0] = cflags;
        s_pop_layer(s, iso_hdr);
        out_uint8a(s, cdata, cdata_bytes);
        s_mark_end(s);
    }
#endif
    return s;
}

/******************************************************************************/
int
xrdp_egfx_send_surface_to_surface(struct xrdp_egfx *egfx, int src_surface_id,
                                  int dst_surface_id,
                                  const struct xrdp_egfx_rect *src_rect,
                                  int num_dst_points,
                                  const struct xrdp_egfx_point *dst_points)
{
    int error;
    struct stream *s;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_send_surface_to_surface:");
    s = xrdp_egfx_surface_to_surface(egfx->bulk, src_surface_id,
                                     dst_surface_id, src_rect,
                                     num_dst_points, dst_points);
    error = xrdp_egfx_send_s(egfx, s);
    LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_send_surface_to_surface: xrdp_egfx_send_s "
        "error %d", error);
    free_stream(s);
    return error;
}

/******************************************************************************/
struct stream *
xrdp_egfx_frame_start(struct xrdp_egfx_bulk *bulk, int frame_id, int timestamp)
{
    int bytes;
    struct stream *s;
#if defined(XRDP_BULK)
    char *cdata;
    int cdata_bytes;
    int error;
    int cflags;
#endif

    LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_frame_start:");
    make_stream(s);
    init_stream(s, 8192);
    /* RDP_SEGMENTED_DATA */
    out_uint8(s, 0xE0); /* descriptor = SINGLE */
    /* RDP8_BULK_ENCODED_DATA */
    s_push_layer(s, mcs_hdr, 0);
    out_uint8(s, PACKET_COMPR_TYPE_RDP8); /* may be replaced later */
    s_push_layer(s, iso_hdr, 8); /* RDPGFX_HEADER, pduLength, set later */
    out_uint32_le(s, timestamp);
    out_uint32_le(s, frame_id);
    s_mark_end(s);
    bytes = (int) (s->end - s->iso_hdr);
    s_pop_layer(s, iso_hdr);
    out_uint16_le(s, XR_RDPGFX_CMDID_STARTFRAME); /* cmdId */
    out_uint16_le(s, 0); /* flags = 0 */
    out_uint32_le(s, bytes);
#if defined(XRDP_BULK)
    cflags = BULK_PACKET_COMPR_TYPE_RDP8 | BULK_PACKET_COMPRESSED;
    SAVE_UDATA(s->iso_hdr, bytes);
    error = egfx_bulk_compress(bulk, &cdata, &cdata_bytes, &cflags,
                               s->iso_hdr, bytes);
    if (error == RDP8_ERROR_NONE)
    {
        SAVE_CDATA(cdata, cdata_bytes);
        LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_frame_start: bytes %d "
                  "cdata_bytes %d", bytes, cdata_bytes);
        /* replace flags and data */
        s->mcs_hdr[0] = cflags;
        s_pop_layer(s, iso_hdr);
        out_uint8a(s, cdata, cdata_bytes);
        s_mark_end(s);
    }
#endif
    return s;
}

/******************************************************************************/
int
xrdp_egfx_send_frame_start(struct xrdp_egfx *egfx, int frame_id, int timestamp)
{
    int error;
    struct stream *s;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_send_frame_start:");
    s = xrdp_egfx_frame_start(egfx->bulk, frame_id, timestamp);
    error = xrdp_egfx_send_s(egfx, s);
    if (error != 0)
    {
        LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_send_frame_start: xrdp_egfx_send_s "
            "error %d", error);
    }
    free_stream(s);
    return error;
}

/******************************************************************************/
struct stream *
xrdp_egfx_frame_end(struct xrdp_egfx_bulk *bulk, int frame_id)
{
    int bytes;
    struct stream *s;
#if defined(XRDP_BULK)
    char *cdata;
    int cdata_bytes;
    int error;
    int cflags;
#endif

    LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_frame_end:");
    make_stream(s);
    init_stream(s, 8192);
    /* RDP_SEGMENTED_DATA */
    out_uint8(s, 0xE0); /* descriptor = SINGLE */
    /* RDP8_BULK_ENCODED_DATA */
    s_push_layer(s, mcs_hdr, 0);
    out_uint8(s, PACKET_COMPR_TYPE_RDP8); /* may be replaced later */
    s_push_layer(s, iso_hdr, 8); /* RDPGFX_HEADER, pduLength, set later */
    out_uint32_le(s, frame_id);
    s_mark_end(s);
    bytes = (int) (s->end - s->iso_hdr);
    s_pop_layer(s, iso_hdr);
    out_uint16_le(s, XR_RDPGFX_CMDID_ENDFRAME); /* cmdId */
    out_uint16_le(s, 0); /* flags = 0 */
    out_uint32_le(s, bytes);
#if defined(XRDP_BULK)
    cflags = BULK_PACKET_COMPR_TYPE_RDP8 | BULK_PACKET_COMPRESSED;
    SAVE_UDATA(s->iso_hdr, bytes);
    error = egfx_bulk_compress(bulk, &cdata, &cdata_bytes, &cflags,
                               s->iso_hdr, bytes);
    if (error == RDP8_ERROR_NONE)
    {
        SAVE_CDATA(cdata, cdata_bytes);
        LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_frame_end: bytes %d "
                  "cdata_bytes %d", bytes, cdata_bytes);
        /* replace flags and data */
        s->mcs_hdr[0] = cflags;
        s_pop_layer(s, iso_hdr);
        out_uint8a(s, cdata, cdata_bytes);
        s_mark_end(s);
    }
#endif
    return s;
}

/******************************************************************************/
int
xrdp_egfx_send_frame_end(struct xrdp_egfx *egfx, int frame_id)
{
    int error;
    struct stream *s;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_send_frame_end:");
    s = xrdp_egfx_frame_end(egfx->bulk, frame_id);
    error = xrdp_egfx_send_s(egfx, s);
    if (error != 0)
    {
        LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_send_frame_end: xrdp_egfx_send_s "
            "error %d", error);
    }
    free_stream(s);
    return error;
}

/******************************************************************************/
struct stream *
xrdp_egfx_capsconfirm(struct xrdp_egfx_bulk *bulk, int version, int lflags)
{
    int bytes;
    struct stream *s;
#if defined(XRDP_BULK)
    char *cdata;
    int cdata_bytes;
    int error;
    int cflags;
#endif

    LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_capsconfirm:");
    make_stream(s);
    init_stream(s, 8192);
    /* RDP_SEGMENTED_DATA */
    out_uint8(s, 0xE0); /* descriptor = SINGLE */
    /* RDP8_BULK_ENCODED_DATA */
    s_push_layer(s, mcs_hdr, 0);
    out_uint8(s, PACKET_COMPR_TYPE_RDP8); /* may be replaced later */
    s_push_layer(s, iso_hdr, 8); /* RDPGFX_HEADER, pduLength, set later */
    out_uint32_le(s, version); /* version */
    out_uint32_le(s, 4); /* capsDataLength */
    out_uint32_le(s, lflags);
    s_mark_end(s);
    bytes = (int) (s->end - s->iso_hdr);
    s_pop_layer(s, iso_hdr);
    out_uint16_le(s, XR_RDPGFX_CMDID_CAPSCONFIRM); /* cmdId */
    out_uint16_le(s, 0); /* flags = 0 */
    out_uint32_le(s, bytes);
#if defined(XRDP_BULK)
    cflags = BULK_PACKET_COMPR_TYPE_RDP8 | BULK_PACKET_COMPRESSED;
    SAVE_UDATA(s->iso_hdr, bytes);
    error = egfx_bulk_compress(bulk, &cdata, &cdata_bytes, &cflags,
                               s->iso_hdr, bytes);
    if (error == RDP8_ERROR_NONE)
    {
        SAVE_CDATA(cdata, cdata_bytes);
        LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_capsconfirm: bytes %d "
                  "cdata_bytes %d", bytes, cdata_bytes);
        /* replace flags and data */
        s->mcs_hdr[0] = cflags;
        s_pop_layer(s, iso_hdr);
        out_uint8a(s, cdata, cdata_bytes);
        s_mark_end(s);
    }
#endif
    return s;
}

/******************************************************************************/
int
xrdp_egfx_send_capsconfirm(struct xrdp_egfx *egfx, int version, int flags)
{
    int error;
    struct stream *s;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_send_capsconfirm:");
    s = xrdp_egfx_capsconfirm(egfx->bulk, version, flags);
    error = xrdp_egfx_send_s(egfx, s);
    LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_send_capsconfirm: xrdp_egfx_send_s "
        "error %d", error);
    free_stream(s);
    return error;
}

#if defined(XRDP_BULK)
/******************************************************************************/
static int
egfx_bulk_skip_codec(const struct xrdp_egfx_bulk *bulk, int codec_id)
{
    if (bulk == NULL || codec_id < 0 || codec_id >= 32)
    {
        return 0;
    }
    return (bulk->skip_codec_mask & (1u << codec_id)) != 0;
}
#endif

/******************************************************************************/
struct stream *
xrdp_egfx_wire_to_surface1(struct xrdp_egfx_bulk *bulk, int surface_id,
                           int codec_id, int pixel_format,
                           struct xrdp_egfx_rect *dest_rect,
                           void *bitmap_data, int bitmap_data_length)
{
    int bytes;
    int index;
    int segment_size;
    int calc_segment_count;
    int segment_count;
    struct stream *s;
    char *bitmap_data8;
#if defined(XRDP_BULK)
    char *cdata;
    int cdata_bytes;
    int error;
    int cflags;
#endif

    LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_wire_to_surface1:");
    make_stream(s);
    calc_segment_count = bitmap_data_length / MAX_PART_SIZE;
    if ((bitmap_data_length % MAX_PART_SIZE) != 0)
    {
        calc_segment_count++; /* one for the remainder */
    }
    calc_segment_count++; /* one for the first segment */
    bytes = bitmap_data_length + 8192;
    bytes += 5 * (bitmap_data_length / MAX_PART_SIZE);
    init_stream(s, bytes);
    /* RDP_SEGMENTED_DATA */
    out_uint8(s, 0xE1); /* descriptor = MULTIPART */
    out_uint16_le(s, calc_segment_count); /* segmentCount */
    out_uint32_le(s, 25 + bitmap_data_length); /* uncompressedSize */
    /* RDP_DATA_SEGMENT */
    s_push_layer(s, mcs_hdr, 0);
    out_uint32_le(s, 1 + 25); /* segmentArray size, may be replaced later */
    /* RDP8_BULK_ENCODED_DATA */
    out_uint8(s, PACKET_COMPR_TYPE_RDP8); /* may be replaced later */
    /* RDPGFX_HEADER */
    s_push_layer(s, sec_hdr, 0);
    out_uint16_le(s, XR_RDPGFX_CMDID_WIRETOSURFACE_1); /* cmdId */
    out_uint16_le(s, 0); /* flags = 0 */
    out_uint32_le(s, 25 + bitmap_data_length); /* pduLength */
    out_uint16_le(s, surface_id);
    out_uint16_le(s, codec_id);
    out_uint8(s, pixel_format);
    out_uint16_le(s, dest_rect->x1);
    out_uint16_le(s, dest_rect->y1);
    out_uint16_le(s, dest_rect->x2);
    out_uint16_le(s, dest_rect->y2);
    out_uint32_le(s, bitmap_data_length);
#if defined(XRDP_BULK)
    bytes = (int) (s->p - s->sec_hdr);
    cflags = BULK_PACKET_COMPR_TYPE_RDP8 | BULK_PACKET_COMPRESSED;
    SAVE_UDATA(s->sec_hdr, bytes);
    error = egfx_bulk_compress(bulk, &cdata, &cdata_bytes, &cflags,
                               s->sec_hdr, bytes);
    if (error == RDP8_ERROR_NONE)
    {
        SAVE_CDATA(cdata, cdata_bytes);
        LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_wire_to_surface1: bytes %d "
                  "cdata_bytes %d", bytes, cdata_bytes);
        s_pop_layer(s, mcs_hdr);
        out_uint32_le(s, 1 + cdata_bytes); /* segmentArray size */
        out_uint8(s, cflags);
        s_pop_layer(s, sec_hdr);
        out_uint8a(s, cdata, cdata_bytes);
    }
#endif
    segment_count = 1;
    index = 0;
    bitmap_data8 = (char *) bitmap_data;
    while (index < bitmap_data_length)
    {
        segment_size = bitmap_data_length - index;
        if (segment_size > MAX_PART_SIZE)
        {
            segment_size = MAX_PART_SIZE;
        }
#if defined(XRDP_BULK)
        cflags = BULK_PACKET_COMPR_TYPE_RDP8;
        if (!egfx_bulk_skip_codec(bulk, codec_id))
        {
            cflags |= BULK_PACKET_COMPRESSED;
        }
        SAVE_UDATA(bitmap_data8 + index, segment_size);
        error = egfx_bulk_compress(bulk, &cdata, &cdata_bytes, &cflags,
                                   bitmap_data8 + index, segment_size);
        if (error == RDP8_ERROR_NONE)
        {
            SAVE_CDATA(cdata, cdata_bytes);
            LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_wire_to_surface1: bytes %d "
                      "cdata_bytes %d cflags 0x%2.2X",
                      segment_size, cdata_bytes, cflags);
            /* RDP_DATA_SEGMENT */
            out_uint32_le(s, 1 + cdata_bytes); /* segmentArray size */
            /* RDP8_BULK_ENCODED_DATA */
            out_uint8(s, cflags);
            out_uint8a(s, cdata, cdata_bytes);
            LOG_DEVEL(LOG_LEVEL_TRACE, "  segment index %d segment_size %d "
                      "cdata_bytes %d", segment_count, segment_size,
                      cdata_bytes);
        }
        else
#endif
        {
            /* RDP_DATA_SEGMENT */
            out_uint32_le(s, 1 + segment_size); /* segmentArray size */
            /* RDP8_BULK_ENCODED_DATA */
            out_uint8(s, PACKET_COMPR_TYPE_RDP8);
            out_uint8a(s, bitmap_data8 + index, segment_size);
            LOG_DEVEL(LOG_LEVEL_TRACE, "  segment index %d segment_size %d",
                      segment_count, segment_size);
        }
        index += segment_size;
        segment_count++;
    }
    s_mark_end(s);
    if (calc_segment_count != segment_count)
    {
        LOG(LOG_LEVEL_ERROR, "xrdp_egfx_wire_to_surface1: segment_count mismatch");
    }
    return s;
}

/******************************************************************************/
int
xrdp_egfx_send_wire_to_surface1(struct xrdp_egfx *egfx, int surface_id,
                                int codec_id, int pixel_format,
                                struct xrdp_egfx_rect *dest_rect,
                                void *bitmap_data, int bitmap_data_length)
{
    int error;
    struct stream *s;

    LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_send_wire_to_surface1:");
    s = xrdp_egfx_wire_to_surface1(egfx->bulk, surface_id, codec_id,
                                   pixel_format, dest_rect,
                                   bitmap_data, bitmap_data_length);
    error = xrdp_egfx_send_s(egfx, s);
    LOG_DEVEL(LOG_LEVEL_DEBUG, "xrdp_egfx_send_wire_to_surface1: xrdp_egfx_send_s "
              "error %d", error);
    free_stream(s);
    return error;
}

/******************************************************************************/
struct stream *
xrdp_egfx_wire_to_surface2(struct xrdp_egfx_bulk *bulk, int surface_id,
                           int codec_id, int codec_context_id,
                           int pixel_format,
                           void *bitmap_data, int bitmap_data_length)
{
    int bytes;
    int index;
    int segment_size;
    int calc_segment_count;
    int segment_count;
    struct stream *s;
    char *bitmap_data8;
#if defined(XRDP_BULK)
    char *cdata;
    int cdata_bytes;
    int error;
    int cflags;
#endif

    LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_wire_to_surface2:");
    make_stream(s);
    calc_segment_count = bitmap_data_length / MAX_PART_SIZE;
    if ((bitmap_data_length % MAX_PART_SIZE) != 0)
    {
        calc_segment_count++; /* one for the remainder */
    }
    calc_segment_count++; /* one for the first segment */
    bytes = bitmap_data_length + 8192;
    bytes += 5 * (bitmap_data_length / MAX_PART_SIZE);
    init_stream(s, bytes);
    /* RDP_SEGMENTED_DATA */
    out_uint8(s, 0xE1); /* descriptor = MULTIPART */
    out_uint16_le(s, calc_segment_count); /* segmentCount */
    out_uint32_le(s, 21 + bitmap_data_length); /* uncompressedSize */
    /* RDP_DATA_SEGMENT */
    s_push_layer(s, mcs_hdr, 0);
    out_uint32_le(s, 1 + 21); /* segmentArray size, may be replaced later */
    /* RDP8_BULK_ENCODED_DATA */
    out_uint8(s, PACKET_COMPR_TYPE_RDP8); /* may be replaced later */
    /* RDPGFX_HEADER */
    s_push_layer(s, sec_hdr, 0);
    out_uint16_le(s, XR_RDPGFX_CMDID_WIRETOSURFACE_2); /* cmdId */
    out_uint16_le(s, 0); /* flags = 0 */
    out_uint32_le(s, 21 + bitmap_data_length); /* pduLength */
    out_uint16_le(s, surface_id);
    out_uint16_le(s, codec_id);
    out_uint32_le(s, codec_context_id);
    out_uint8(s, pixel_format);
    out_uint32_le(s, bitmap_data_length);
#if defined(XRDP_BULK)
    bytes = (int) (s->p - s->sec_hdr);
    cflags = BULK_PACKET_COMPR_TYPE_RDP8 | BULK_PACKET_COMPRESSED;
    SAVE_UDATA(s->sec_hdr, bytes);
    error = egfx_bulk_compress(bulk, &cdata, &cdata_bytes, &cflags,
                               s->sec_hdr, bytes);
    if (error == RDP8_ERROR_NONE)
    {
        SAVE_CDATA(cdata, cdata_bytes);
        s_pop_layer(s, mcs_hdr);
        out_uint32_le(s, 1 + cdata_bytes); /* segmentArray size */
        out_uint8(s, cflags);
        s_pop_layer(s, sec_hdr);
        out_uint8a(s, cdata, cdata_bytes);
    }
#endif
    segment_count = 1;
    index = 0;
    bitmap_data8 = (char *) bitmap_data;
    while (index < bitmap_data_length)
    {
        segment_size = bitmap_data_length - index;
        if (segment_size > MAX_PART_SIZE)
        {
            segment_size = MAX_PART_SIZE;
        }
#if defined(XRDP_BULK)
        cflags = BULK_PACKET_COMPR_TYPE_RDP8;
        if (!egfx_bulk_skip_codec(bulk, codec_id))
        {
            cflags |= BULK_PACKET_COMPRESSED;
        }
        SAVE_UDATA(bitmap_data8 + index, segment_size);
        error = egfx_bulk_compress(bulk, &cdata, &cdata_bytes, &cflags,
                                   bitmap_data8 + index, segment_size);
        if (error == RDP8_ERROR_NONE)
        {
            SAVE_CDATA(cdata, cdata_bytes);
            LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_wire_to_surface2: bytes %d "
                      "cdata_bytes %d cflags 0x%2.2X",
                      segment_size, cdata_bytes, cflags);
            /* RDP_DATA_SEGMENT */
            out_uint32_le(s, 1 + cdata_bytes); /* segmentArray size */
            /* RDP8_BULK_ENCODED_DATA */
            out_uint8(s, cflags);
            out_uint8a(s, cdata, cdata_bytes);
            LOG_DEVEL(LOG_LEVEL_TRACE, "  segment index %d segment_size %d "
                      "cdata_bytes %d", segment_count, segment_size,
                      cdata_bytes);
        }
        else
#endif
        {
            /* RDP_DATA_SEGMENT */
            out_uint32_le(s, 1 + segment_size); /* segmentArray size */
            /* RDP8_BULK_ENCODED_DATA */
            out_uint8(s, PACKET_COMPR_TYPE_RDP8);
            out_uint8a(s, bitmap_data8 + index, segment_size);
            LOG_DEVEL(LOG_LEVEL_TRACE, "  segment index %d segment_size %d",
                      segment_count, segment_size);
        }
        index += segment_size;
        segment_count++;
    }
    s_mark_end(s);
    if (calc_segment_count != segment_count)
    {
        LOG(LOG_LEVEL_ERROR, "xrdp_egfx_wire_to_surface2: segment_count mismatch");
    }
    return s;
}

/******************************************************************************/
int
xrdp_egfx_send_wire_to_surface2(struct xrdp_egfx *egfx, int surface_id,
                                int codec_id, int codec_context_id,
                                int pixel_format,
                                void *bitmap_data, int bitmap_data_length)
{
    int error;
    struct stream *s;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_send_wire_to_surface2:");
    s = xrdp_egfx_wire_to_surface2(egfx->bulk, surface_id, codec_id,
                                   codec_context_id, pixel_format,
                                   bitmap_data, bitmap_data_length);
    error = xrdp_egfx_send_s(egfx, s);
    LOG_DEVEL(LOG_LEVEL_DEBUG, "xrdp_egfx_send_wire_to_surface2: xrdp_egfx_send_s "
              "error %d", error);
    free_stream(s);
    return error;
}

/******************************************************************************/
struct stream *
xrdp_egfx_reset_graphics(struct xrdp_egfx_bulk *bulk, int width, int height,
                         int monitor_count, struct monitor_info *mi)
{
    int bytes;
    int index;
    struct stream *s;
#if defined(XRDP_BULK)
    char *cdata;
    int cdata_bytes;
    int error;
    int cflags;
#endif

    LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_reset_graphics:");
    if (monitor_count > 16)
    {
        return NULL;
    }
    make_stream(s);
    /* this should always be enough because limited to 16 monitors
       and message is always 340 bytes */
    init_stream(s, 8192);
    /* RDP_SEGMENTED_DATA */
    out_uint8(s, 0xE0); /* descriptor = SINGLE */
    /* RDP8_BULK_ENCODED_DATA */
    s_push_layer(s, mcs_hdr, 0);
    out_uint8(s, PACKET_COMPR_TYPE_RDP8); /* may be replaced later */
    /* RDPGFX_HEADER */
    s_push_layer(s, iso_hdr, 0);
    out_uint16_le(s, XR_RDPGFX_CMDID_RESETGRAPHICS); /* cmdId */
    out_uint16_le(s, 0); /* flags = 0 */
    out_uint32_le(s, 340); /* pduLength */
    out_uint32_le(s, width);
    out_uint32_le(s, height);
    /*
        TODO: Fix hack where working around 0 monitors is necessary.

        In cases where multi-mon is not used for XRDP, internally 0 monitors
        are represented, even though we implicitly have one: The entire session!

        Some Microsoft clients (Mainly the Mac OS one) require that at least
        one monitor be transmitted for EGFX to function, which is why this
        change was necessary.

        See https://github.com/neutrinolabs/xrdp/pull/2338#discussion_r944685856
        https://github.com/neutrinolabs/xrdp/issues/2503
    */
    out_uint32_le(s, monitor_count == 0 ? 1 : monitor_count);
    if (monitor_count == 0)
    {
        out_uint32_le(s, 0);
        out_uint32_le(s, 0);
        out_uint32_le(s, width - 1);
        out_uint32_le(s, height - 1);
        out_uint32_le(s, 1);
        monitor_count = 1;
    }
    else
    {
        for (index = 0; index < monitor_count; ++index)
        {
            out_uint32_le(s, mi[index].left);
            out_uint32_le(s, mi[index].top);
            out_uint32_le(s, mi[index].right);
            out_uint32_le(s, mi[index].bottom);
            out_uint32_le(s, mi[index].is_primary);
            LOG(LOG_LEVEL_INFO, "xrdp_egfx_reset_graphics: (index %d) "
                "monitor left %d top %d right %d bottom %d is_primary %d",
                index, mi[index].left, mi[index].top,
                mi[index].right, mi[index].bottom,
                mi[index].is_primary);
        }
    }
    LOG(LOG_LEVEL_INFO, "xrdp_egfx_reset_graphics: width %d height %d "
        "monitorcount %d", width, height, monitor_count);
    if (monitor_count < 16)
    {
        bytes = 340 - (20 + (monitor_count * 20));
        out_uint8s(s, bytes);
    }
    s_mark_end(s);
#if defined(XRDP_BULK)
    bytes = (int) (s->end - s->iso_hdr);
    cflags = BULK_PACKET_COMPR_TYPE_RDP8 | BULK_PACKET_COMPRESSED;
    SAVE_UDATA(s->iso_hdr, bytes);
    error = egfx_bulk_compress(bulk, &cdata, &cdata_bytes, &cflags,
                               s->iso_hdr, bytes);
    if (error == RDP8_ERROR_NONE)
    {
        SAVE_CDATA(cdata, cdata_bytes);
        LOG_DEVEL(LOG_LEVEL_TRACE, "xrdp_egfx_reset_graphics: bytes %d "
                  "cdata_bytes %d", bytes, cdata_bytes);
        /* replace flags and data */
        s->mcs_hdr[0] = cflags;
        s_pop_layer(s, iso_hdr);
        out_uint8a(s, cdata, cdata_bytes);
        s_mark_end(s);
    }
#endif
    return s;
}

/******************************************************************************/
int
xrdp_egfx_send_reset_graphics(struct xrdp_egfx *egfx, int width, int height,
                              int monitor_count, struct monitor_info *mi)
{
    int error;
    struct stream *s;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_send_reset_graphics:");
    s = xrdp_egfx_reset_graphics(egfx->bulk, width, height, monitor_count, mi);
    error = xrdp_egfx_send_s(egfx, s);
    LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_send_reset_graphics: xrdp_egfx_send_s "
        "error %d", error);
    free_stream(s);
    return error;
}

/******************************************************************************/
/* RDPGFX_CMDID_FRAMEACKNOWLEDGE */
static int
xrdp_egfx_process_frame_ack(struct xrdp_egfx *egfx, struct stream *s)
{
    uint32_t queueDepth;
    uint32_t intframeId;
    uint32_t totalFramesDecoded;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_process_frame_ack:");
    if (!s_check_rem(s, 12))
    {
        return 1;
    }
    in_uint32_le(s, queueDepth);
    in_uint32_le(s, intframeId);
    in_uint32_le(s, totalFramesDecoded);
    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_process_frame_ack: queueDepth %d"
        " intframeId %d totalFramesDecoded %d",
        queueDepth, intframeId, totalFramesDecoded);
    if (egfx->frame_ack != NULL)
    {
        egfx->frame_ack(egfx->user, queueDepth, intframeId, totalFramesDecoded);
    }
    return 0;
}

/******************************************************************************/
/* RDPGFX_CMDID_CAPSADVERTISE */
static int
xrdp_egfx_process_capsadvertise(struct xrdp_egfx *egfx, struct stream *s)
{
    int index;
    int capsSetCount = 0;
    int caps_count = 0;
    int version;
    uint32_t capsDataLength; // unsigned to avoid negative value injection
    int flags;
    char *holdp;
    int versions[MAX_CAPSSETCOUNT];
    int flagss[MAX_CAPSSETCOUNT];
    int rv = 0;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_process_capsadvertise:");
    if (egfx->caps_advertise == NULL)
    {
        return 0;
    }
    if (s_check_rem(s, 2))
    {
        in_uint16_le(s, capsSetCount);
    }
    if ((capsSetCount < 1) || (capsSetCount > MAX_CAPSSETCOUNT))
    {
        rv = 1;
    }
    else
    {
        for (index = 0; index < capsSetCount; index++)
        {
            if (!s_check_rem(s, 8))
            {
                rv = 1;
                break;
            }
            in_uint32_le(s, version);
            in_uint32_le(s, capsDataLength);
            if (!s_check_rem(s, capsDataLength))
            {
                rv = 1;
                break;
            }
            holdp = s->p;
            // This implicity excludes caps version 101.
            if (capsDataLength == 4)
            {
                in_uint32_le(s, flags);
                versions[caps_count] = version;
                flagss[caps_count] = flags;
                caps_count++;
            }
            s->p = holdp + capsDataLength;
        }
    }
    if (rv == 0 && caps_count > 0)
    {
        egfx->caps_advertise(egfx->user, caps_count, versions, flagss);
    }
    return rv;
}

/******************************************************************************/
static int
xrdp_egfx_process(struct xrdp_egfx *egfx, struct stream *s)
{
    int error;
    int cmdId;
    int flags;
    int pduLength;
    char *holdp;
    char *holdend;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_process:");
    error = 0;
    while (s_check_rem(s, 8))
    {
        // Read the RDPGFX_HEADER
        in_uint16_le(s, cmdId);
        in_uint16_le(s, flags);
        in_uint32_le(s, pduLength);
        LOG(LOG_LEVEL_TRACE, "xrdp_egfx_process: cmdId 0x%x flags %d"
            " pduLength %d", cmdId, flags, pduLength);
        // Correct the pduLength field for the size of the header,
        // keeping the value +ve.
        pduLength = (pduLength < 8) ? INT_MAX : pduLength - 8;

        // Check the passed length is within the overall stream
        if (!s_check_rem(s, pduLength))
        {
            return 1;
        }
        // Save s->p and s>end for the next message, and temporarily
        // restrict s->end to the end of this message.
        holdp = s->p + pduLength;
        holdend = s->end;
        s->end = holdp;

        switch (cmdId)
        {
            case XR_RDPGFX_CMDID_FRAMEACKNOWLEDGE:
                error = xrdp_egfx_process_frame_ack(egfx, s);
                break;
            case XR_RDPGFX_CMDID_CAPSADVERTISE:
                error = xrdp_egfx_process_capsadvertise(egfx, s);
                break;
            case XR_RDPGFX_CMDID_QOEFRAMEACKNOWLEDGE:
                break;
            /*
               TODO: Handle Cache Import PDU here.
               https://github.com/neutrinolabs/xrdp/issues/2502
               case XR_RDPGFX_CMDID_CACHEIMPORTOFFER:
               2.2.2.16 RDPGFX_CACHE_IMPORT_OFFER_PDU
               Reply with
               2.2.2.17 RDPGFX_CACHE_IMPORT_REPLY_PDU
            */
            default:
                LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_process:"
                    " unknown cmdId 0x%x", cmdId);
                break;
        }
        // Move the stream past the processed message
        s->p = holdp;
        s->end = holdend;

        if (error != 0)
        {
            LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_process: error %d", error);
            break;
        }
    }
    return error;
}

/******************************************************************************/
/* from client */
static int
xrdp_egfx_open_response(struct xrdp_process *id, int chan_id,
                        int creation_status)
{
    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_open_response:");
    return 0;
}

/******************************************************************************/
/* from client */
static int
xrdp_egfx_close_response(struct xrdp_process *id, int chan_id)
{
    UNUSED_VAR(id);
    UNUSED_VAR(chan_id);
    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_close_response:");
    return 0;
}

/******************************************************************************/
/* from client */
static int
xrdp_egfx_data(struct xrdp_process *id, int chan_id, struct stream *s)
{
    struct xrdp_wm *wm;
    struct xrdp_mm *mm;
    struct xrdp_egfx *egfx;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_data:");

    if (id == NULL)
    {
        return 0;
    }

    wm = id->wm;
    if (wm == NULL)
    {
        return 0;
    }

    mm = wm->mm;
    if (mm == NULL)
    {
        return 0;
    }

    egfx = mm->egfx;
    if (egfx == NULL)
    {
        return 0;
    }

    return xrdp_egfx_process(egfx, s);
}

/******************************************************************************/
int
xrdp_egfx_create(struct xrdp_mm *mm, struct xrdp_egfx **egfx)
{
    int error;
    struct xrdp_drdynvc_procs procs;
    struct xrdp_egfx *self;
    struct xrdp_process *process;
#if defined(XRDP_BULK)
    struct xrdp_tconfig_gfx *config;
#endif

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_create:");

    self = g_new0(struct xrdp_egfx, 1);
    if (self == NULL)
    {
        return 1;
    }
    self->bulk = g_new0(struct xrdp_egfx_bulk, 1);
    if (self->bulk == NULL)
    {
        g_free(self);
        return 1;
    }
#if defined(XRDP_BULK)
    config = mm->wm->gfx_config;
    self->bulk->skip_codec_mask = config->bulk.skip_codec_mask;
    if (config->bulk.enabled)
    {
        int bulk_flags;
        bulk_flags = BULK_PACKET_COMPR_TYPE_RDP8
                     | (config->bulk.bucket_depth << BULK_BUCKET_DEPTH_SHIFT);
        error = rdp8_compress_create_ex(bulk_flags,
                                        &(self->bulk->handle));
        if (error == RDP8_ERROR_NONE)
        {
            LOG(LOG_LEVEL_INFO, "xrdp_egfx_create: "
                "rdp8_compress_create_ex ok");
        }
        else
        {
            LOG(LOG_LEVEL_INFO, "xrdp_egfx_create: "
                "rdp8_compress_create_ex failed error %d", error);
            self->bulk->handle = NULL;
        }
    }
    else
    {
        /* ok if handle = nil, no bulk compresson */
        LOG(LOG_LEVEL_INFO, "xrdp_egfx_create: rdp8_compress_create disabled "
            "in config");
    }
#endif
    procs.open_response = xrdp_egfx_open_response;
    procs.close_response = xrdp_egfx_close_response;
    procs.data_first = NULL; // Defragging handled elsewhere
    procs.data = xrdp_egfx_data;
    process = mm->wm->pro_layer;
    error = libxrdp_drdynvc_open(process->session,
                                 "Microsoft::Windows::RDS::Graphics",
                                 1, /* WTS_CHANNEL_OPTION_DYNAMIC */
                                 &procs, &(self->channel_id));
    LOG(LOG_LEVEL_INFO, "xrdp_egfx_create: error %d channel_id %d",
        error, self->channel_id);
    self->session = process->session;
    self->surface_id = 0;
    *egfx = self;
    return 0;
}

/******************************************************************************/
int
xrdp_egfx_shutdown_delete_surface(struct xrdp_egfx *egfx)
{
    int error;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_shutdown_delete_surface:");

    if (egfx == 0)
    {
        LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_shutdown_delete_surface:"
            " EGFX is already null!");
        return 0;
    }

    error = xrdp_egfx_send_delete_surface(egfx, egfx->surface_id);
    if (error != 0)
    {
        LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_shutdown_delete_surface:"
            " xrdp_egfx_send_delete_surface failed %d", error);
    }
    return error;
}

/******************************************************************************/
int
xrdp_egfx_shutdown_close_connection(struct xrdp_egfx *egfx)
{
    int error;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_shutdown_close_connection:");

    if (egfx == 0)
    {
        LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_shutdown_close_connection:"
            " EGFX is already null!");
        return 0;
    }

    error = libxrdp_drdynvc_close(egfx->session, egfx->channel_id);
    if (error != 0)
    {
        LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_shutdown_close_connection:"
            " libxrdp_drdynvc_close failed %d", error);
        return error;
    }

    // Ignore any messages we haven't processed yet
    egfx->caps_advertise = NULL;
    egfx->frame_ack = NULL;

    return error;
}

/******************************************************************************/
int
xrdp_egfx_shutdown_delete(struct xrdp_egfx *egfx)
{
    int error = 0;
#if defined(XRDP_BULK)
    struct rdp8_stats stats;
#endif

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_delete:");

    if (egfx == 0)
    {
        LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_delete: EGFX is already null!");
        return 0;
    }
#if defined(XRDP_BULK)
    if (rdp8_get_stats(egfx->bulk->handle, &stats) == RDP8_ERROR_NONE)
    {
        float ratio = stats.ubytes;
        ratio = stats.cbytes != 0 ? ratio / stats.cbytes : 0.0;
        LOG(LOG_LEVEL_INFO, "xrdp_egfx_delete: bulk stats ubytes %lld "
            "cbytes %lld cbytes_count %d ratio %f",
            stats.ubytes, stats.cbytes, stats.cbytes_count, ratio);
        LOG(LOG_LEVEL_INFO, "xrdp_egfx_delete: bulk stats nbytes %lld "
            "nbytes_count %d",
            stats.nbytes, stats.nbytes_count);
    }
    rdp8_compress_destroy(egfx->bulk->handle);
#endif
    g_free(egfx->bulk);
    g_free(egfx);

    return error;
}

/******************************************************************************/
int
xrdp_egfx_shutdown_full(struct xrdp_egfx *egfx)
{
    int error;

    LOG(LOG_LEVEL_TRACE, "xrdp_egfx_shutdown_full:");

    if (egfx == 0)
    {
        LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_shutdown_full: EGFX is already null!");
        return 0;
    }

    error = xrdp_egfx_shutdown_delete_surface(egfx);
    if (error != 0)
    {
        LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_shutdown_full:"
            " xrdp_egfx_shutdown_delete_surface failed %d", error);
        xrdp_egfx_shutdown_delete(egfx);
        return error;
    }

    error = xrdp_egfx_shutdown_close_connection(egfx);
    if (error != 0)
    {
        LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_shutdown_full:"
            " xrdp_egfx_shutdown_close_connection failed %d", error);
        xrdp_egfx_shutdown_delete(egfx);
        return error;
    }

    error = xrdp_egfx_shutdown_delete(egfx);
    if (error != 0)
    {
        LOG(LOG_LEVEL_DEBUG, "xrdp_egfx_shutdown_full:"
            " xrdp_egfx_shutdown_delete failed %d", error);
        return error;
    }

    return error;
}
