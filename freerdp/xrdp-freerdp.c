/**
 * xrdp: A Remote Desktop Protocol server.
 *
 * RDP proxy module using FreeRDP 3 or 2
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
 */

/*
 * This module connects to another RDP server with FreeRDP 3 or 2.
 *
 * FreeRDP decodes everything the remote server sends (bitmaps, drawing
 * orders, codecs) into its own framebuffer with its GDI implementation.
 * The module then sends the changed areas of that framebuffer to xrdp as
 * bitmaps. No drawing orders from the remote server are parsed by xrdp.
 */

#include <freerdp/freerdp.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/graphics.h>
#include <freerdp/input.h>
#include <freerdp/settings.h>
#include <freerdp/codec/color.h>
#include <freerdp/version.h>
#include <winpr/synch.h>

/* Differences between the FreeRDP 2 and 3 APIs used by this module */
#if FREERDP_VERSION_MAJOR < 3
#include <stdlib.h> /* mkdtemp() */
#define FreeRDPGetBytesPerPixel GetBytesPerPixel
/* FreeRDP 2 passes the pointer to pPointer_Set as const */
#define POINTER_SET_CONST const
/* Older FreeRDP 2 releases (e.g. 2.11.5) don't have
 * freerdp_shall_disconnect_context(), and freerdp_shall_disconnect() is
 * deprecated in FreeRDP 3 */
#define SHALL_DISCONNECT(instance) freerdp_shall_disconnect(instance)
#else
#define POINTER_SET_CONST
#define SHALL_DISCONNECT(instance) \
    freerdp_shall_disconnect_context((instance)->context)
#endif

/* WinPR defines Windows message constants that xrdp defines with
 * different values. Our definitions must win, so remove theirs. */
#undef WM_PAINT
#undef WM_KEYDOWN
#undef WM_KEYUP
#undef WM_MOUSEMOVE
#undef WM_LBUTTONUP
#undef WM_LBUTTONDOWN
#undef WM_RBUTTONUP
#undef WM_RBUTTONDOWN

/* WinPR also defines clipboard formats that xrdp_constants.h defines */
#undef CF_MAX
#undef CF_OWNERDISPLAY
#undef CF_DSPTEXT
#undef CF_DSPBITMAP
#undef CF_DSPMETAFILEPICT
#undef CF_DSPENHMETAFILE
#undef CF_PRIVATEFIRST
#undef CF_PRIVATELAST
#undef CF_GDIOBJFIRST
#undef CF_GDIOBJLAST

/* FreeRDP defines these with the same names as ms-rdpbcgr.h, which
 * xrdp_client_info.h includes. They are not used in this file */
#undef ERRINFO_NONE
#undef ERRINFO_RPC_INITIATED_DISCONNECT
#undef ERRINFO_RPC_INITIATED_LOGOFF
#undef ERRINFO_IDLE_TIMEOUT
#undef ERRINFO_LOGON_TIMEOUT
#undef ERRINFO_DISCONNECTED_BY_OTHERCONNECTION
#undef ERRINFO_OUT_OF_MEMORY
#undef ERRINFO_SERVER_DENIED_CONNECTION
#undef ERRINFO_SERVER_INSUFFICIENT_PRIVILEGES
#undef ERRINFO_SERVER_FRESH_CREDENTIALS_REQUIRED
#undef ERRINFO_RPC_INITIATED_DISCONNECT_BYUSER
#undef ERRINFO_LOGOFF_BY_USER
#undef ERRINFO_CLOSE_STACK_ON_DRIVER_NOT_READY
#undef ERRINFO_SERVER_DWM_CRASH
#undef ERRINFO_CLOSE_STACK_ON_DRIVER_FAILURE
#undef ERRINFO_CLOSE_STACK_ON_DRIVER_IFACE_FAILURE
#undef ERRINFO_SERVER_WINLOGON_CRASH
#undef ERRINFO_SERVER_CSRSS_CRASH
#undef TS_CAPS_PROTOCOLVERSION

#if defined(HAVE_CONFIG_H)
#include <config_ac.h>
#endif

#include "xrdp-freerdp.h"
#include "trans.h"
#include "log.h"
#include "os_calls.h"
#include "string_calls.h"

/* Max amount of buffered output data before we stop generating more */
#define MAX_QUEUED_MODULE_OUTPUT_DATA 50000

/* Largest pointer xrdp can send to the client */
#define MAX_POINTER_SIZE 96

/* Largest pointer for clients without new pointer support. These
 * clients can only be sent 24 bpp pointers */
#define MAX_LEGACY_POINTER_SIZE 32

/* Mouse wheel step sent to the remote server */
#define WHEEL_STEP 0x0078


struct mod_context
{
    rdpContext _p; /* must be first */
    struct mod *modi;
};

/* A pointer image ready to be sent to xrdp */
struct xfr_pointer
{
    rdpPointer pointer; /* must be first */
    int width; /* padded width, a multiple of 16 */
    int height;
    int hotx;
    int hoty;
    int bpp; /* 32, or 24 for clients without new pointer support */
    char *data; /* bpp bits per pixel, bottom-up */
    char *mask; /* 1 bpp AND mask, bottom-up */
};

/*****************************************************************************/
static struct mod *
mod_from_context(rdpContext *context)
{
    return ((struct mod_context *)context)->modi;
}

/*****************************************************************************/
static int
get_queued_module_output_data(struct mod *mod)
{
    return (mod->si != NULL) ? mod->si->source[XRDP_SOURCE_MOD] : 0;
}

/*****************************************************************************/
/* Pixel format FreeRDP should draw in, so xrdp can use the framebuffer
 * without converting it. Returns 0 if the colour depth isn't supported */
static UINT32
pixel_format_for_bpp(int bpp)
{
    switch (bpp)
    {
        case 15:
            return PIXEL_FORMAT_RGB15;
        case 16:
            return PIXEL_FORMAT_RGB16;
        case 24:
        case 32:
            /* xrdp holds both of these as 32 bits per pixel */
            return PIXEL_FORMAT_BGRX32;
        default:
            return 0;
    }
}

/*****************************************************************************/
/* Sends part of the FreeRDP framebuffer to xrdp */
static void
paint_area(struct mod *mod, int x, int y, int cx, int cy)
{
    rdpGdi *gdi = mod->inst->context->gdi;
    UINT32 Bpp;
    int line_bytes;
    int j;

    if (gdi == NULL || gdi->primary_buffer == NULL)
    {
        return;
    }

    /* Clip to both the FreeRDP framebuffer and the xrdp screen */
    if (x < 0)
    {
        cx += x;
        x = 0;
    }
    if (y < 0)
    {
        cy += y;
        y = 0;
    }
    if (x + cx > gdi->width)
    {
        cx = gdi->width - x;
    }
    if (y + cy > gdi->height)
    {
        cy = gdi->height - y;
    }
    if (x + cx > mod->width)
    {
        cx = mod->width - x;
    }
    if (y + cy > mod->height)
    {
        cy = mod->height - y;
    }
    if (cx <= 0 || cy <= 0)
    {
        return;
    }

    Bpp = FreeRDPGetBytesPerPixel(gdi->dstFormat);
    if (gdi->stride == gdi->width * Bpp)
    {
        /* xrdp can read the framebuffer directly */
        mod->server_paint_rect(mod, x, y, cx, cy,
                               (char *)gdi->primary_buffer,
                               gdi->width, gdi->height, x, y);
        return;
    }

    /* Copy the area into a buffer without padding at the line ends */
    line_bytes = cx * Bpp;
    if (mod->paint_buf_size < line_bytes * cy)
    {
        g_free(mod->paint_buf);
        mod->paint_buf_size = line_bytes * cy;
        mod->paint_buf = (char *)g_malloc(mod->paint_buf_size, 0);
        if (mod->paint_buf == NULL)
        {
            mod->paint_buf_size = 0;
            LOG(LOG_LEVEL_ERROR, "freerdp: can't allocate paint buffer");
            return;
        }
    }
    for (j = 0; j < cy; j++)
    {
        g_memcpy(mod->paint_buf + j * line_bytes,
                 gdi->primary_buffer + (size_t)(y + j) * gdi->stride + x * Bpp,
                 line_bytes);
    }
    mod->server_paint_rect(mod, x, y, cx, cy, mod->paint_buf, cx, cy, 0, 0);
}

/*****************************************************************************/
/* FreeRDP callbacks                                                         */
/*****************************************************************************/
static BOOL
xfr_begin_paint(rdpContext *context)
{
    HGDI_WND hwnd = context->gdi->primary->hdc->hwnd;

    hwnd->invalid->null = TRUE;
    hwnd->ninvalid = 0;
    return TRUE;
}

/*****************************************************************************/
static BOOL
xfr_end_paint(rdpContext *context)
{
    struct mod *mod = mod_from_context(context);
    HGDI_WND hwnd = context->gdi->primary->hdc->hwnd;
    int i;

    if (hwnd->invalid->null || hwnd->ninvalid <= 0)
    {
        return TRUE;
    }

    mod->server_begin_update(mod);
    for (i = 0; i < hwnd->ninvalid; i++)
    {
        paint_area(mod, hwnd->cinvalid[i].x, hwnd->cinvalid[i].y,
                   hwnd->cinvalid[i].w, hwnd->cinvalid[i].h);
    }
    mod->server_end_update(mod);

    hwnd->invalid->null = TRUE;
    hwnd->ninvalid = 0;
    return TRUE;
}

/*****************************************************************************/
static BOOL
xfr_desktop_resize(rdpContext *context)
{
    rdpSettings *settings = context->settings;
    UINT32 width = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
    UINT32 height = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);

    LOG(LOG_LEVEL_INFO, "freerdp: remote desktop resized to %ux%u",
        width, height);
    return gdi_resize(context->gdi, width, height);
}

/*****************************************************************************/
static BOOL
xfr_pointer_new(rdpContext *context, rdpPointer *pointer)
{
    struct mod *mod = mod_from_context(context);
    struct xfr_pointer *p = (struct xfr_pointer *)pointer;
    UINT32 width = pointer->width;
    UINT32 height = pointer->height;
    UINT32 max_size;
    BYTE *image;
    int src_stride;
    int dst_stride;
    int mask_stride;
    int x;
    int y;

    /* Clients without new pointer support only accept 24 bpp pointers */
    if ((mod->client_info.pointer_flags & 1) != 0)
    {
        p->bpp = 32;
        max_size = MAX_POINTER_SIZE;
    }
    else
    {
        p->bpp = 24;
        max_size = MAX_LEGACY_POINTER_SIZE;
    }

    p->data = NULL;
    p->mask = NULL;

    LOG(LOG_LEVEL_DEBUG, "freerdp: new pointer %ux%u, %u bpp, hotspot %u,%u",
        width, height, pointer->xorBpp, pointer->xPos, pointer->yPos);

    if (width == 0 || height == 0)
    {
        /* Nothing to show. Set() will hide the pointer */
        p->width = 0;
        p->height = 0;
        return TRUE;
    }
    if (width > max_size || height > max_size)
    {
        LOG(LOG_LEVEL_WARNING, "freerdp: pointer %ux%u is larger than "
            "%ux%u and will be cropped", width, height,
            max_size, max_size);
    }

    /* Decode the pointer at its full size into a top-down image with
     * an alpha channel */
    src_stride = (int)width * 4;
    image = (BYTE *)g_malloc((size_t)src_stride * height, 1);
    if (image == NULL)
    {
        return FALSE;
    }
    if (!freerdp_image_copy_from_pointer_data(image, PIXEL_FORMAT_BGRA32,
            src_stride, 0, 0, width, height,
            pointer->xorMaskData, pointer->lengthXorMask,
            pointer->andMaskData, pointer->lengthAndMask,
            pointer->xorBpp, &context->gdi->palette))
    {
        LOG(LOG_LEVEL_ERROR, "freerdp: can't decode pointer");
        g_free(image);
        return FALSE;
    }

    if (width > max_size)
    {
        width = max_size;
    }
    if (height > max_size)
    {
        height = max_size;
    }

    /* The AND mask lines must be a whole number of 16-bit words, so pad
     * the width to a multiple of 16 pixels with transparent pixels */
    p->width = ((int)width + 15) & ~15;
    p->height = (int)height;
    p->hotx = (int)pointer->xPos;
    p->hoty = (int)pointer->yPos;
    if (p->hotx >= p->width)
    {
        p->hotx = p->width - 1;
    }
    if (p->hoty >= p->height)
    {
        p->hoty = p->height - 1;
    }
    dst_stride = p->width * (p->bpp / 8);
    mask_stride = p->width / 8;
    p->data = (char *)g_malloc((size_t)dst_stride * p->height, 1);
    p->mask = (char *)g_malloc((size_t)mask_stride * p->height, 0);
    if (p->data == NULL || p->mask == NULL)
    {
        g_free(p->data);
        g_free(p->mask);
        p->data = NULL;
        p->mask = NULL;
        g_free(image);
        return FALSE;
    }

    /* Start with every pixel transparent, then copy the image in.
     * xrdp expects the lines bottom-up, as they are sent on the wire */
    g_memset(p->mask, 0xff, (size_t)mask_stride * p->height);
    for (y = 0; y < p->height; y++)
    {
        const BYTE *src = image + (size_t)y * src_stride;
        char *dst = p->data + (size_t)(p->height - 1 - y) * dst_stride;
        char *mask = p->mask + (size_t)(p->height - 1 - y) * mask_stride;

        if (p->bpp == 32)
        {
            g_memcpy(dst, src, width * 4);
        }
        for (x = 0; x < (int)width; x++)
        {
            if (src[x * 4 + 3] != 0)
            {
                /* Opaque (or partly opaque) pixel */
                mask[x / 8] &= ~(0x80 >> (x % 8));
                if (p->bpp == 24)
                {
                    /* Drop the alpha channel. Transparent pixels are
                     * left as zero */
                    g_memcpy(dst + x * 3, src + x * 4, 3);
                }
            }
        }
    }

    g_free(image);
    return TRUE;
}

/*****************************************************************************/
static void
xfr_pointer_free(rdpContext *context, rdpPointer *pointer)
{
    struct xfr_pointer *p = (struct xfr_pointer *)pointer;

    g_free(p->data);
    g_free(p->mask);
    p->data = NULL;
    p->mask = NULL;
}

/*****************************************************************************/
static BOOL
xfr_pointer_set(rdpContext *context, POINTER_SET_CONST rdpPointer *pointer)
{
    struct mod *mod = mod_from_context(context);
    const struct xfr_pointer *p = (const struct xfr_pointer *)pointer;

    if (p->data == NULL)
    {
        mod->server_set_pointer_system(mod, SYSPTR_NULL);
        return TRUE;
    }
    mod->server_set_pointer_large(mod, p->hotx, p->hoty, p->data, p->mask,
                                  p->bpp, p->width, p->height);
    return TRUE;
}

/*****************************************************************************/
static BOOL
xfr_pointer_set_null(rdpContext *context)
{
    struct mod *mod = mod_from_context(context);

    mod->server_set_pointer_system(mod, SYSPTR_NULL);
    return TRUE;
}

/*****************************************************************************/
static BOOL
xfr_pointer_set_default(rdpContext *context)
{
    struct mod *mod = mod_from_context(context);

    mod->server_set_pointer_system(mod, SYSPTR_DEFAULT);
    return TRUE;
}

/*****************************************************************************/
static BOOL
xfr_pointer_set_position(rdpContext *context, UINT32 x, UINT32 y)
{
    struct mod *mod = mod_from_context(context);

    mod->server_set_pointer_position(mod, (int)x, (int)y);
    return TRUE;
}

/*****************************************************************************/
static BOOL
xfr_pre_connect(freerdp *instance)
{
    rdpSettings *settings = instance->context->settings;

    /* We are a plain desktop client with no channels for now */
    if (!freerdp_settings_set_uint32(settings, FreeRDP_OsMajorType,
                                     OSMAJORTYPE_UNIX) ||
            !freerdp_settings_set_uint32(settings, FreeRDP_OsMinorType,
                                         OSMINORTYPE_PSEUDO_XSERVER) ||
            !freerdp_settings_set_bool(settings,
                                       FreeRDP_SupportGraphicsPipeline,
                                       FALSE) ||
            !freerdp_settings_set_bool(settings, FreeRDP_DeviceRedirection,
                                       FALSE) ||
            !freerdp_settings_set_bool(settings, FreeRDP_AudioPlayback,
                                       FALSE) ||
            !freerdp_settings_set_bool(settings, FreeRDP_RedirectClipboard,
                                       FALSE))
    {
        return FALSE;
    }
    return TRUE;
}

/*****************************************************************************/
static BOOL
xfr_post_connect(freerdp *instance)
{
    rdpContext *context = instance->context;
    struct mod *mod = mod_from_context(context);
    rdpPointer pointer;

    /* The password is no longer needed */
    g_memset(mod->password, 0, sizeof(mod->password));

    if (!gdi_init(instance, pixel_format_for_bpp(mod->bpp)))
    {
        LOG(LOG_LEVEL_ERROR, "freerdp: gdi_init failed");
        return FALSE;
    }

    context->update->BeginPaint = xfr_begin_paint;
    context->update->EndPaint = xfr_end_paint;
    context->update->DesktopResize = xfr_desktop_resize;

    g_memset(&pointer, 0, sizeof(pointer));
    pointer.size = sizeof(struct xfr_pointer);
    pointer.New = xfr_pointer_new;
    pointer.Free = xfr_pointer_free;
    pointer.Set = xfr_pointer_set;
    pointer.SetNull = xfr_pointer_set_null;
    pointer.SetDefault = xfr_pointer_set_default;
    pointer.SetPosition = xfr_pointer_set_position;
    graphics_register_pointer(context->graphics, &pointer);

    return TRUE;
}

/*****************************************************************************/
static void
xfr_post_disconnect(freerdp *instance)
{
    gdi_free(instance);
}

/*****************************************************************************/
static DWORD
xfr_verify_certificate_ex(freerdp *instance, const char *host, UINT16 port,
                          const char *common_name, const char *subject,
                          const char *issuer, const char *fingerprint,
                          DWORD flags)
{
    /* Like the NeutrinoRDP module, accept the certificate of the remote
     * server. 2 means accept for this session only */
    LOG(LOG_LEVEL_WARNING, "freerdp: accepting certificate of %s:%u "
        "without verification (subject [%s], fingerprint [%s])",
        host, port, subject, fingerprint);
    return 2;
}

/*****************************************************************************/
static DWORD
xfr_verify_changed_certificate_ex(freerdp *instance, const char *host,
                                  UINT16 port, const char *common_name,
                                  const char *subject, const char *issuer,
                                  const char *new_fingerprint,
                                  const char *old_subject,
                                  const char *old_issuer,
                                  const char *old_fingerprint, DWORD flags)
{
    return xfr_verify_certificate_ex(instance, host, port, common_name,
                                     subject, issuer, new_fingerprint, flags);
}

/*****************************************************************************/
/* xrdp module interface                                                     */
/*****************************************************************************/
/* return error */
static int
lxrdp_start(struct mod *mod, int w, int h, int bpp)
{
    rdpSettings *settings = mod->inst->context->settings;

    LOG_DEVEL(LOG_LEVEL_DEBUG, "freerdp: start w %d h %d bpp %d", w, h, bpp);

    if (pixel_format_for_bpp(bpp) == 0)
    {
        LOG(LOG_LEVEL_ERROR, "freerdp: colour depth %d is not supported",
            bpp);
        mod->server_msg(mod, "The FreeRDP proxy does not support "
                        "this colour depth", 0);
        return 1;
    }

    mod->width = w;
    mod->height = h;
    mod->bpp = bpp;

    if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, w) ||
            !freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, h) ||
            !freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32))
    {
        return 1;
    }
    return 0;
}

/*****************************************************************************/
static void
log_connection(struct mod *mod, const char *status)
{
    rdpSettings *settings = mod->inst->context->settings;
    const char *host;

    host = freerdp_settings_get_string(settings, FreeRDP_ServerHostname);
    LOG(LOG_LEVEL_INFO, "FreeRDP proxy connection: status [%s],"
        " RDP client [%s], RDP server [%s:%u], RDP server username [%s],"
        " xrdp pamusername [%s], xrdp process id [%d]",
        status, mod->client_info.client_description,
        (host != NULL) ? host : "",
        freerdp_settings_get_uint32(settings, FreeRDP_ServerPort),
        mod->username, mod->pamusername, g_getpid());
}

#if FREERDP_VERSION_MAJOR < 3
/*
 * FreeRDP 2 sets up a certificate store in its configuration directory
 * on every connection, and the connection fails if it can't. The default
 * directory is under $HOME, which the xrdp user usually doesn't have.
 *
 * Use a private temporary directory for each connection instead. The
 * remote server's certificate is only accepted for the current
 * connection, so nothing needs to be kept in it.
 */

/*****************************************************************************/
static void
remove_config_dir(const char *dir)
{
    /* What FreeRDP 2 creates in the directory */
    static const char *const files[] = { "known_hosts2", NULL };
    static const char *const subdirs[] = { "certs", "server", NULL };
    char path[256];
    int i;

    for (i = 0; files[i] != NULL; i++)
    {
        g_snprintf(path, sizeof(path), "%s/%s", dir, files[i]);
        g_file_delete(path);
    }
    for (i = 0; subdirs[i] != NULL; i++)
    {
        g_snprintf(path, sizeof(path), "%s/%s", dir, subdirs[i]);
        g_remove_dir(path);
    }
    if (!g_remove_dir(dir))
    {
        LOG(LOG_LEVEL_WARNING, "freerdp: can't remove directory %s [%s]",
            dir, g_get_strerror());
    }
}

/*****************************************************************************/
/* dir is a template for mkdtemp(). Returns non-zero for success */
static int
create_config_dir(rdpSettings *settings, char *dir)
{
    if (mkdtemp(dir) == NULL)
    {
        LOG(LOG_LEVEL_ERROR, "freerdp: can't create a temporary directory "
            "[%s]", g_get_strerror());
        return 0;
    }
    if (!freerdp_settings_set_string(settings, FreeRDP_ConfigPath, dir))
    {
        remove_config_dir(dir);
        return 0;
    }
    return 1;
}
#endif

/*****************************************************************************/
/* return error */
static int
lxrdp_connect(struct mod *mod, int fd)
{
    rdpContext *context = mod->inst->context;
    rdpSettings *settings = context->settings;
    UINT32 error;
    BOOL connected;
    char text[256];

    if (fd >= 0)
    {
        LOG(LOG_LEVEL_ERROR,
            "freerdp: can't connect to a file descriptor");
        return 1;
    }

    /* Pass on the keyboard the client reported, so the remote server
     * can choose the same layout */
    if (mod->client_info.keylayout != 0 &&
            !freerdp_settings_set_uint32(settings, FreeRDP_KeyboardLayout,
                                         mod->client_info.keylayout))
    {
        return 1;
    }
    if (mod->client_info.keyboard_type != 0 &&
            (!freerdp_settings_set_uint32(settings, FreeRDP_KeyboardType,
                                          mod->client_info.keyboard_type) ||
             !freerdp_settings_set_uint32(settings, FreeRDP_KeyboardSubType,
                                          mod->client_info.keyboard_subtype)))
    {
        return 1;
    }

    if (!freerdp_settings_set_string(settings, FreeRDP_Username,
                                     mod->username) ||
            !freerdp_settings_set_string(settings, FreeRDP_Password,
                                         mod->password) ||
            (mod->domain[0] != '\0' &&
             !freerdp_settings_set_string(settings, FreeRDP_Domain,
                                          mod->domain)))
    {
        return 1;
    }

#if FREERDP_VERSION_MAJOR < 3
    {
        char config_dir[] = "/tmp/xrdp-freerdp.XXXXXX";

        if (!create_config_dir(settings, config_dir))
        {
            mod->server_msg(mod, "Connection to the remote server failed: "
                            "can't create a temporary directory", 0);
            log_connection(mod, "Failed");
            g_memset(mod->password, 0, sizeof(mod->password));
            (void)freerdp_settings_set_string(settings, FreeRDP_Password,
                                              NULL);
            return 1;
        }
        connected = freerdp_connect(mod->inst);
        remove_config_dir(config_dir);
    }
#else
    connected = freerdp_connect(mod->inst);
#endif

    if (!connected)
    {
        error = freerdp_get_last_error(context);
        LOG(LOG_LEVEL_ERROR, "freerdp: connect failed: %s (%s)",
            freerdp_get_last_error_name(error),
            freerdp_get_last_error_string(error));
        g_snprintf(text, sizeof(text), "Connection to the remote server "
                   "failed: %s", freerdp_get_last_error_string(error));
        mod->server_msg(mod, text, 0);
        log_connection(mod, "Failed");
        /* Clear the password from FreeRDP's copy of the settings too */
        (void)freerdp_settings_set_string(settings, FreeRDP_Password, NULL);
        g_memset(mod->password, 0, sizeof(mod->password));
        return 1;
    }

    (void)freerdp_settings_set_string(settings, FreeRDP_Password, NULL);
    log_connection(mod, "Success");

    // Tell the module manager to start the resize queue
    mod->server_start_resize_queue(mod);
    return 0;
}

/*****************************************************************************/
static void
send_mouse(struct mod *mod, UINT16 flags, long x, long y)
{
    (void)freerdp_input_send_mouse_event(mod->inst->context->input,
                                         flags, (UINT16)x, (UINT16)y);
}

/*****************************************************************************/
static void
send_extended_mouse(struct mod *mod, UINT16 flags, long x, long y)
{
    (void)freerdp_input_send_extended_mouse_event(mod->inst->context->input,
            flags, (UINT16)x, (UINT16)y);
}

/*****************************************************************************/
/* return error */
static int
lxrdp_event(struct mod *mod, int msg, long param1, long param2,
            long param3, long param4)
{
    rdpInput *input;
    int x;
    int y;
    int cx;
    int cy;

    if (mod->inst == NULL || mod->inst->context == NULL ||
            mod->inst->context->input == NULL)
    {
        return 0;
    }
    input = mod->inst->context->input;

    switch (msg)
    {
        case WM_KEYDOWN:
            /* xrdp may receive the lock key state before we are
             * connected. Send it before the first key */
            if (!mod->keyboard_synced)
            {
                (void)freerdp_input_send_synchronize_event(
                    input, mod->keyboard_lock_flags);
                mod->keyboard_synced = 1;
            }
            /* param3 is the scancode, param4 the keyboard flags */
            (void)freerdp_input_send_keyboard_event(input, (UINT16)param4,
                                                    (UINT8)param3);
            break;

        case WM_KEYUP:
            (void)freerdp_input_send_keyboard_event(input, (UINT16)param4,
                                                    (UINT8)param3);
            break;

        case WM_KEYBRD_SYNC:
            (void)freerdp_input_send_synchronize_event(input,
                    (UINT32)param1);
            if (!mod->keyboard_synced)
            {
                mod->keyboard_lock_flags = (int)param1;
            }
            break;

        case WM_MOUSEMOVE:
            send_mouse(mod, PTR_FLAGS_MOVE, param1, param2);
            break;

        case WM_LBUTTONUP:
            send_mouse(mod, PTR_FLAGS_BUTTON1, param1, param2);
            break;

        case WM_LBUTTONDOWN:
            send_mouse(mod, PTR_FLAGS_BUTTON1 | PTR_FLAGS_DOWN,
                       param1, param2);
            break;

        case WM_RBUTTONUP:
            send_mouse(mod, PTR_FLAGS_BUTTON2, param1, param2);
            break;

        case WM_RBUTTONDOWN:
            send_mouse(mod, PTR_FLAGS_BUTTON2 | PTR_FLAGS_DOWN,
                       param1, param2);
            break;

        case WM_BUTTON3UP: /* middle button */
            send_mouse(mod, PTR_FLAGS_BUTTON3, param1, param2);
            break;

        case WM_BUTTON3DOWN:
            send_mouse(mod, PTR_FLAGS_BUTTON3 | PTR_FLAGS_DOWN,
                       param1, param2);
            break;

        case WM_BUTTON4UP: /* wheel up */
            send_mouse(mod, PTR_FLAGS_WHEEL | WHEEL_STEP, param1, param2);
            break;

        case WM_BUTTON5UP: /* wheel down */
            send_mouse(mod, PTR_FLAGS_WHEEL | PTR_FLAGS_WHEEL_NEGATIVE |
                       ((0x100 - WHEEL_STEP) & 0xff), param1, param2);
            break;

        case WM_BUTTON6UP: /* wheel left */
            send_mouse(mod, PTR_FLAGS_HWHEEL | PTR_FLAGS_WHEEL_NEGATIVE |
                       ((0x100 - WHEEL_STEP) & 0xff), param1, param2);
            break;

        case WM_BUTTON7UP: /* wheel right */
            send_mouse(mod, PTR_FLAGS_HWHEEL | WHEEL_STEP, param1, param2);
            break;

        case WM_BUTTON4DOWN:
        case WM_BUTTON5DOWN:
        case WM_BUTTON6DOWN:
        case WM_BUTTON7DOWN:
            /* The wheel is handled on the button up events */
            break;

        case WM_BUTTON8UP:
            send_extended_mouse(mod, PTR_XFLAGS_BUTTON1, param1, param2);
            break;

        case WM_BUTTON8DOWN:
            send_extended_mouse(mod, PTR_XFLAGS_BUTTON1 | PTR_XFLAGS_DOWN,
                                param1, param2);
            break;

        case WM_BUTTON9UP:
            send_extended_mouse(mod, PTR_XFLAGS_BUTTON2, param1, param2);
            break;

        case WM_BUTTON9DOWN:
            send_extended_mouse(mod, PTR_XFLAGS_BUTTON2 | PTR_XFLAGS_DOWN,
                                param1, param2);
            break;

        case WM_INVALIDATE:
            /* We have the whole screen locally, so repaint from it */
            x = (param1 >> 16) & 0xffff;
            y = param1 & 0xffff;
            cx = (param2 >> 16) & 0xffff;
            cy = param2 & 0xffff;
            mod->server_begin_update(mod);
            paint_area(mod, x, y, cx, cy);
            mod->server_end_update(mod);
            break;

        case WM_CHANNEL_DATA:
            /* No channels are forwarded yet */
            break;

        default:
            LOG_DEVEL(LOG_LEVEL_DEBUG, "freerdp: unhandled event %d", msg);
            break;
    }

    return 0;
}

/*****************************************************************************/
/* return error */
static int
lxrdp_signal(struct mod *mod)
{
    return 0;
}

/*****************************************************************************/
/* return error */
static int
lxrdp_end(struct mod *mod)
{
    log_connection(mod, "Disconnect");
    return 0;
}

/*****************************************************************************/
/* return error */
static int
lxrdp_set_param(struct mod *mod, const char *name, const char *value)
{
    rdpSettings *settings = mod->inst->context->settings;
    BOOL ok = TRUE;

    if (g_strcmp(name, "password") == 0 || g_strcmp(name, "pampassword") == 0)
    {
        LOG_DEVEL(LOG_LEVEL_DEBUG, "freerdp: set_param [%s] [******]", name);
    }
    else if (g_strcmp(name, "client_info") != 0)
    {
        LOG_DEVEL(LOG_LEVEL_DEBUG, "freerdp: set_param [%s] [%s]",
                  name, value);
    }

    if (g_strcmp(name, "ip") == 0)
    {
        ok = freerdp_settings_set_string(settings, FreeRDP_ServerHostname,
                                         value);
    }
    else if (g_strcmp(name, "port") == 0)
    {
        ok = freerdp_settings_set_uint32(settings, FreeRDP_ServerPort,
                                         g_atoi(value));
    }
    else if (g_strcmp(name, "username") == 0)
    {
        g_strncpy(mod->username, value, sizeof(mod->username) - 1);
    }
    else if (g_strcmp(name, "domain") == 0)
    {
        g_strncpy(mod->domain, value, sizeof(mod->domain) - 1);
    }
    else if (g_strcmp(name, "password") == 0)
    {
        g_strncpy(mod->password, value, sizeof(mod->password) - 1);
    }
    else if (g_strcmp(name, "pamusername") == 0)
    {
        g_strncpy(mod->pamusername, value, sizeof(mod->pamusername) - 1);
    }
    else if (g_strcmp(name, "client_info") == 0)
    {
        g_memcpy(&(mod->client_info), value, sizeof(mod->client_info));
    }
    else if (g_strcmp(name, "program") == 0)
    {
        ok = freerdp_settings_set_string(settings, FreeRDP_AlternateShell,
                                         value);
    }
    else if (g_strcmp(name, "nla") == 0)
    {
        ok = freerdp_settings_set_bool(settings, FreeRDP_NlaSecurity,
                                       g_text2bool(value));
    }
    else if (g_strcmp(name, "client_name") == 0 ||
             g_strcmp(name, "keylayout") == 0 ||
             g_strcmp(name, "name") == 0 ||
             g_strcmp(name, "lib") == 0 ||
             g_strcmp(name, "pampassword") == 0 ||
             g_strcmp(name, "pamsessionmng") == 0 ||
             g_strncmp(name, "channel.", 8) == 0)
    {
        /* Valid but unused parameters */
    }
    else
    {
        LOG(LOG_LEVEL_WARNING, "freerdp: unknown parameter [%s]", name);
    }

    return ok ? 0 : 1;
}

/*****************************************************************************/
static int
lxrdp_session_change(struct mod *mod, int a, int b)
{
    return 0;
}

/*****************************************************************************/
static int
lxrdp_get_wait_objs(struct mod *mod, tbus *read_objs, int *rcount,
                    tbus *write_objs, int *wcount, int *timeout)
{
    HANDLE handles[MAXIMUM_WAIT_OBJECTS];
    DWORD count;
    DWORD i;
    int fd;

    /*
     * Don't check this module for activity if our queued output data
     * has already reached the limit
     */
    if (get_queued_module_output_data(mod) > MAX_QUEUED_MODULE_OUTPUT_DATA)
    {
        return 0;
    }

    count = freerdp_get_event_handles(mod->inst->context, handles,
                                      MAXIMUM_WAIT_OBJECTS);
    if (count == 0)
    {
        LOG(LOG_LEVEL_ERROR, "freerdp: freerdp_get_event_handles failed");
        return 1;
    }

    for (i = 0; i < count; i++)
    {
        fd = GetEventFileDescriptor(handles[i]);
        if (fd < 0)
        {
            continue;
        }
        if (*rcount >= 32)
        {
            LOG(LOG_LEVEL_ERROR, "freerdp: too many wait objects");
            return 1;
        }
        read_objs[(*rcount)++] = fd;
    }

    return 0;
}

/*****************************************************************************/
static int
lxrdp_check_wait_objs(struct mod *mod)
{
    BOOL ok;

    /*
     * Only process the FreeRDP events if our queued output data
     * has not reached the limit
     */
    if (get_queued_module_output_data(mod) > MAX_QUEUED_MODULE_OUTPUT_DATA)
    {
        return 0;
    }

    /*
     * Attribute any data queued on output trans objects to this module
     */
    if (mod->si != NULL)
    {
        mod->si->cur_source = XRDP_SOURCE_MOD;
    }
    ok = freerdp_check_event_handles(mod->inst->context);
    if (mod->si != NULL)
    {
        mod->si->cur_source = XRDP_SOURCE_NONE;
    }

    if (!ok || SHALL_DISCONNECT(mod->inst))
    {
        LOG(LOG_LEVEL_INFO, "freerdp: remote server disconnected");
        return 1;
    }

    return 0;
}

/*****************************************************************************/
static int
lxrdp_frame_ack(struct mod *mod, int flags, int frame_id)
{
    return 0;
}

/*****************************************************************************/
static int
lxrdp_suppress_output(struct mod *mod, int suppress,
                      int left, int top, int right, int bottom)
{
    return 0;
}

/*****************************************************************************/
static int
lxrdp_server_version_message(struct mod *mod)
{
    return 0;
}

/*****************************************************************************/
static int
lxrdp_server_monitor_resize(struct mod *mod, int width, int height,
                            int num_monitors,
                            const struct monitor_info *monitors,
                            int *in_progress)
{
    /* Resizing is not supported yet */
    *in_progress = 0;
    return 0;
}

/*****************************************************************************/
static int
lxrdp_server_monitor_full_invalidate(struct mod *mod, int width, int height)
{
    mod->server_begin_update(mod);
    paint_area(mod, 0, 0, width, height);
    mod->server_end_update(mod);
    return 0;
}

/*****************************************************************************/
tintptr EXPORT_CC
mod_init(void)
{
    struct mod *mod;
    rdpContext *context;

    mod = (struct mod *)g_malloc(sizeof(struct mod), 1);
    if (mod == NULL)
    {
        return 0;
    }

    LOG(LOG_LEVEL_INFO, "freerdp: using FreeRDP %s",
        freerdp_get_version_string());

    mod->size = sizeof(struct mod);
    mod->version = CURRENT_MOD_VER;
    mod->handle = (tintptr) mod;
    mod->mod_start = lxrdp_start;
    mod->mod_connect = lxrdp_connect;
    mod->mod_event = lxrdp_event;
    mod->mod_signal = lxrdp_signal;
    mod->mod_end = lxrdp_end;
    mod->mod_set_param = lxrdp_set_param;
    mod->mod_session_change = lxrdp_session_change;
    mod->mod_get_wait_objs = lxrdp_get_wait_objs;
    mod->mod_check_wait_objs = lxrdp_check_wait_objs;
    mod->mod_frame_ack = lxrdp_frame_ack;
    mod->mod_suppress_output = lxrdp_suppress_output;
    mod->mod_server_monitor_resize = lxrdp_server_monitor_resize;
    mod->mod_server_monitor_full_invalidate =
        lxrdp_server_monitor_full_invalidate;
    mod->mod_server_version_message = lxrdp_server_version_message;

    mod->inst = freerdp_new();
    if (mod->inst == NULL)
    {
        g_free(mod);
        return 0;
    }
    mod->inst->ContextSize = sizeof(struct mod_context);
    mod->inst->PreConnect = xfr_pre_connect;
    mod->inst->PostConnect = xfr_post_connect;
    mod->inst->PostDisconnect = xfr_post_disconnect;
    mod->inst->VerifyCertificateEx = xfr_verify_certificate_ex;
    mod->inst->VerifyChangedCertificateEx = xfr_verify_changed_certificate_ex;

    if (!freerdp_context_new(mod->inst))
    {
        LOG(LOG_LEVEL_ERROR, "freerdp: freerdp_context_new failed");
        freerdp_free(mod->inst);
        g_free(mod);
        return 0;
    }

    context = mod->inst->context;
    ((struct mod_context *)context)->modi = mod;

    return (tintptr) mod;
}

/*****************************************************************************/
int EXPORT_CC
mod_exit(tintptr handle)
{
    struct mod *mod = (struct mod *) handle;

    if (mod == NULL)
    {
        return 0;
    }

    if (mod->inst != NULL)
    {
        (void)freerdp_disconnect(mod->inst);
        freerdp_context_free(mod->inst);
        freerdp_free(mod->inst);
    }

    g_memset(mod->password, 0, sizeof(mod->password));
    g_free(mod->paint_buf);
    g_free(mod);
    return 0;
}
