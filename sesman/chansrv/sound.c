/**
 * xrdp: A Remote Desktop Protocol server.
 *
 * Copyright (C) Jay Sorg 2009-2014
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

#if defined(HAVE_CONFIG_H)
#include <config_ac.h>
#endif

#include <stdio.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <errno.h>
#include <signal.h>
#include <sys/un.h>

#include "sound.h"
#include "thread_calls.h"
#include "dechunker.h"
#include "defines.h"
#include "fifo.h"
#include "xrdp_constants.h"
#include "xrdp_sockets.h"
#include "chansrv_common.h"
#include "chansrv_config.h"
#include "list.h"
#include "audin.h"

#if defined(XRDP_FDK_AAC)
#include <fdk-aac/aacenc_lib.h>
static HANDLE_AACENCODER g_fdk_aac_encoder = 0;

#if defined(AACENCODER_LIB_VL0)
#define AACENCODER_LIB_VER_GTEQ(vl0, vl1, vl2) \
    ((AACENCODER_LIB_VL0 > vl0) || \
     (AACENCODER_LIB_VL0 == vl0 && AACENCODER_LIB_VL1 > vl1) || \
     (AACENCODER_LIB_VL0 == vl0 && AACENCODER_LIB_VL1 == vl1 && AACENCODER_LIB_VL2 >= vl2))
#else
#define AACENCODER_LIB_VER_GTEQ(vl0, vl1, vl2) 0
#endif // AACENCODER_LIB_VL0
#endif // XRDP_FDK_AAC

/* The sound server (pulseaudio-module-xrdp, pipewire-module-xrdp) sends
   16 bit stereo at 44100 Hz, but Opus only runs at 8, 12, 16, 24 or
   48 kHz, so the audio is resampled to 48000 Hz (ratio 160 / 147) before
   it is encoded. Each chunk is 60 ms: 2646 frames in, 2880 frames out. */
#define OPUS_RS_UP 160
#define OPUS_RS_DOWN 147
#define OPUS_RS_TAPS 32 /* filter taps per output frame */
#define OPUS_IN_FRAMES 2646
#define OPUS_OUT_FRAMES 2880
/* input frames the encoder (6.5 ms look ahead) and the resampler
   (16 frames) still hold when a stream ends */
#define OPUS_TAIL_FRAMES 320

#if defined(XRDP_OPUS)
#include <math.h>
#include <opus/opus.h>
static OpusEncoder *g_opus_encoder = 0;

struct opus_resampler
{
    int have_coef;
    /* polyphase windowed-sinc low pass filter, one row per phase */
    float coef[OPUS_RS_UP][OPUS_RS_TAPS];
    /* input frames not consumed yet, starting with the filter history */
    opus_int16 in[(OPUS_RS_TAPS - 1 + OPUS_IN_FRAMES) * 2];
    int in_frames;
    /* position of the next output frame in 'in', in 1 / OPUS_RS_UP frames */
    int pos;
};
static struct opus_resampler g_opus_rs;
#endif

#if defined(XRDP_MP3LAME)
#include <lame/lame.h>
static lame_global_flags *g_lame_encoder = 0;
#endif

extern int g_rdpsnd_chan_id;    /* in chansrv.c */
extern char g_display_str[];    /* in chansrv.c */
extern struct config_chansrv *g_cfg; /* in chansrv.c */

/* audio out: sound_server -> xrdp -> NeutrinoRDP */
static struct trans *g_audio_l_trans_out = 0; /* listener */
static struct trans *g_audio_c_trans_out = 0; /* connection */

/* audio in:  sound_server <- xrdp <- NeutrinoRDP */
static struct trans *g_audio_l_trans_in = 0;  /* listener */
static struct trans *g_audio_c_trans_in = 0;  /* connection */

static unsigned int g_training_sent_time = 0;
static int    g_cBlockNo = 0;
static int    g_bytes_in_stream = 0;
struct fifo  *g_in_fifo;
int    g_bytes_in_fifo = 0;
static int    g_time_diff = 0;
static int    g_best_time_diff = 0;


static struct stream *g_stream_inp = NULL;

#define MAX_BBUF_SIZE (1024 * 16)
static char g_buffer[MAX_BBUF_SIZE];
static int g_buf_index = 0;
/* audio went to g_buffer since the last close */
static int g_buf_unflushed = 0;
static unsigned int g_sent_time[256];

static int g_bbuf_size = 1024 * 8; /* set by sound_set_bbuf_size() */

static struct list *g_ack_time_diff = 0;

struct xr_wave_format_ex
{
    int wFormatTag;
    int nChannels;
    int nSamplesPerSec;
    int nAvgBytesPerSec;
    int nBlockAlign;
    int wBitsPerSample;
    int cbSize;
    tui8 *data;
};

/* output formats */

static tui8 g_pcm_22050_data[] = { 0 };
static struct xr_wave_format_ex g_pcm_22050 =
{
    WAVE_FORMAT_PCM, /* wFormatTag */
    2,               /* num of channels */
    22050,           /* samples per sec */
    88200,           /* avg bytes per sec */
    4,               /* block align */
    16,              /* bits per sample */
    0,               /* data size */
    g_pcm_22050_data /* data */
};

static tui8 g_pcm_44100_data[] = { 0 };
static struct xr_wave_format_ex g_pcm_44100 =
{
    WAVE_FORMAT_PCM, /* wFormatTag */
    2,               /* num of channels */
    44100,           /* samples per sec */
    176400,          /* avg bytes per sec */
    4,               /* block align */
    16,              /* bits per sample */
    0,               /* data size */
    g_pcm_44100_data /* data */
};

#if defined(XRDP_FDK_AAC)
static tui8 g_fdk_aac_44100_data[] = { 0 };
static struct xr_wave_format_ex g_fdk_aac_44100 =
{
    WAVE_FORMAT_AAC,     /* wFormatTag */
    2,                   /* num of channels */
    44100,               /* samples per sec */
    12000,               /* avg bytes per sec */
    4,                   /* block align */
    16,                  /* bits per sample */
    0,                   /* data size */
    g_fdk_aac_44100_data /* data */
};
#endif

#if defined(XRDP_OPUS)
/* Opus only supports 8, 12, 16, 24 and 48 kHz; clients reject other rates */
static tui8 g_opus_48000_data[] = { 0 };
static struct xr_wave_format_ex g_opus_48000 =
{
    WAVE_FORMAT_OPUS, /* wFormatTag */
    2,                /* num of channels */
    48000,            /* samples per sec */
    192000,           /* avg bytes per sec */
    4,                /* block align */
    16,               /* bits per sample */
    0,                /* data size */
    g_opus_48000_data /* data */
};
#endif

#if defined(XRDP_MP3LAME)
static tui8 g_mp3lame_44100_data[] = { 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0xb6, 0x00, 0x01, 0x00, 0x71, 0x05 };
static struct xr_wave_format_ex g_mp3lame_44100 =
{
    WAVE_FORMAT_MPEGLAYER3, /* wFormatTag */
    2,                      /* num of channels */
    44100,                  /* samples per sec */
    176400,                 /* avg bytes per sec */
    4,                      /* block align */
    0,                      /* bits per sample */
    12,                     /* data size */
    g_mp3lame_44100_data    /* data */
};
#endif

static struct xr_wave_format_ex *g_wave_outp_formats[] =
{
    &g_pcm_44100,
    &g_pcm_22050,
#if defined(XRDP_FDK_AAC)
    &g_fdk_aac_44100,
#endif
#if defined(XRDP_OPUS)
    &g_opus_48000,
#endif
#if defined(XRDP_MP3LAME)
    &g_mp3lame_44100,
#endif
    0
};

static int g_client_does_fdk_aac = 0;
static int g_client_fdk_aac_index = 0;

static int g_client_does_opus = 0;
static int g_client_opus_index = 0;

static int g_client_does_mp3lame = 0;
static int g_client_mp3lame_index = 0;

/* index into list from client */
static int g_current_client_format_index = 0;

/* index into list from server */
static int g_current_server_format_index = 0;

static int sound_sndsrvr_source_data_in(struct trans *trans);
static int sound_start_source_listener(void);
static int sound_start_sink_listener(void);

/*****************************************************************************/
static int
sound_send_server_output_formats(void)
{
    struct stream *s;
    int bytes;
    int index;
    int num_formats;
    char *size_ptr;

    num_formats = sizeof(g_wave_outp_formats) /
                  sizeof(g_wave_outp_formats[0]) - 1;
    LOG_DEVEL(LOG_LEVEL_DEBUG, "sound_send_server_output_formats: num_formats %d", num_formats);

    make_stream(s);
    init_stream(s, 8182);
    out_uint16_le(s, SNDC_FORMATS);
    size_ptr = s->p;
    out_uint16_le(s, 0);                    /* size, set later */
    out_uint32_le(s, 0);                    /* dwFlags */
    out_uint32_le(s, 0);                    /* dwVolume */
    out_uint32_le(s, 0);                    /* dwPitch */
    out_uint16_le(s, 0);                    /* wDGramPort */
    out_uint16_le(s, num_formats);          /* wNumberOfFormats */
    out_uint8(s, g_cBlockNo);               /* cLastBlockConfirmed */
    out_uint16_le(s, 5);                    /* wVersion */
    out_uint8(s, 0);                        /* bPad */

    /* sndFormats */
    /*
        wFormatTag      2 byte offset 0
        nChannels       2 byte offset 2
        nSamplesPerSec  4 byte offset 4
        nAvgBytesPerSec 4 byte offset 8
        nBlockAlign     2 byte offset 12
        wBitsPerSample  2 byte offset 14
        cbSize          2 byte offset 16
        data            variable offset 18
    */

    /*  examples
        01 00 02 00 44 ac 00 00 10 b1 02 00 04 00 10 00 ....D...........
        00 00
        01 00 02 00 22 56 00 00 88 58 01 00 04 00 10 00 ...."V...X......
        00 00
    */

    for (index = 0; index < num_formats; index++)
    {
        out_uint16_le(s, g_wave_outp_formats[index]->wFormatTag);
        out_uint16_le(s, g_wave_outp_formats[index]->nChannels);
        out_uint32_le(s, g_wave_outp_formats[index]->nSamplesPerSec);
        out_uint32_le(s, g_wave_outp_formats[index]->nAvgBytesPerSec);
        out_uint16_le(s, g_wave_outp_formats[index]->nBlockAlign);
        out_uint16_le(s, g_wave_outp_formats[index]->wBitsPerSample);
        bytes = g_wave_outp_formats[index]->cbSize;
        out_uint16_le(s, bytes);
        if (bytes > 0)
        {
            out_uint8p(s, g_wave_outp_formats[index]->data, bytes);
        }
    }

    s_mark_end(s);
    bytes = (int)((s->end - s->data) - 4);
    size_ptr[0] = bytes;
    size_ptr[1] = bytes >> 8;
    bytes = (int)(s->end - s->data);
    send_channel_data(g_rdpsnd_chan_id, s->data, bytes);
    free_stream(s);
    return 0;
}

/*****************************************************************************/
static int
sound_send_training(void)
{
    struct stream *s;
    int bytes;
    unsigned int time;
    char *size_ptr;

    make_stream(s);
    init_stream(s, 8182);
    out_uint16_le(s, SNDC_TRAINING);
    size_ptr = s->p;
    out_uint16_le(s, 0); /* size, set later */
    time = g_get_elapsed_ms();
    g_training_sent_time = time;
    out_uint16_le(s, time);
    out_uint16_le(s, 1024);
    out_uint8s(s, (1024 - 4));
    s_mark_end(s);
    bytes = (int)((s->end - s->data) - 4);
    size_ptr[0] = bytes;
    size_ptr[1] = bytes >> 8;
    bytes = (int)(s->end - s->data);
    send_channel_data(g_rdpsnd_chan_id, s->data, bytes);
    free_stream(s);
    return 0;
}

/*****************************************************************************/
static int
sound_process_output_format(int aindex, int wFormatTag, int nChannels,
                            int nSamplesPerSec, int nAvgBytesPerSec,
                            int nBlockAlign, int wBitsPerSample,
                            int cbSize, char *data)
{
    LOG(LOG_LEVEL_INFO, "sound_process_output_format:");
    LOG(LOG_LEVEL_INFO, "      wFormatNo       %d", aindex);
    LOG(LOG_LEVEL_INFO, "      wFormatTag      %s", audin_wave_format_tag_to_str(wFormatTag));
    LOG(LOG_LEVEL_INFO, "      nChannels       %d", nChannels);
    LOG(LOG_LEVEL_INFO, "      nSamplesPerSec  %d", nSamplesPerSec);
    LOG(LOG_LEVEL_INFO, "      nAvgBytesPerSec %d", nAvgBytesPerSec);
    LOG(LOG_LEVEL_INFO, "      nBlockAlign     %d", nBlockAlign);
    LOG(LOG_LEVEL_INFO, "      wBitsPerSample  %d", wBitsPerSample);
    LOG(LOG_LEVEL_INFO, "      cbSize          %d", cbSize);

    LOG_DEVEL_HEXDUMP(LOG_LEVEL_TRACE, "", data, cbSize);

    /* select CD quality audio */
    if (wFormatTag == g_pcm_44100.wFormatTag &&
            nChannels == g_pcm_44100.nChannels &&
            nSamplesPerSec == g_pcm_44100.nSamplesPerSec &&
            nAvgBytesPerSec == g_pcm_44100.nAvgBytesPerSec &&
            nBlockAlign == g_pcm_44100.nBlockAlign &&
            wBitsPerSample == g_pcm_44100.wBitsPerSample)
    {
        g_current_client_format_index = aindex;
        g_current_server_format_index = 0;
    }
#if 0
    for (lindex = 0; lindex < NUM_BUILT_IN; lindex++)
    {
        if (wFormatTag == g_wave_formats[lindex]->wFormatTag &&
                nChannels == g_wave_formats[lindex]->nChannels &&
                nSamplesPerSec == g_wave_formats[lindex]->nSamplesPerSec &&
                nAvgBytesPerSec == g_wave_formats[lindex]->nAvgBytesPerSec &&
                nBlockAlign == g_wave_formats[lindex]->nBlockAlign &&
                wBitsPerSample == g_wave_formats[lindex]->wBitsPerSample)
        {
            g_current_client_format_index = aindex;
            g_current_server_format_index = lindex;
        }
    }
#endif

    switch (wFormatTag)
    {
        case WAVE_FORMAT_AAC:
            LOG_DEVEL(LOG_LEVEL_INFO, "wFormatTag, fdk aac");
            g_client_does_fdk_aac = 1;
            g_client_fdk_aac_index = aindex;
            break;
        case WAVE_FORMAT_MPEGLAYER3:
            LOG_DEVEL(LOG_LEVEL_INFO, "wFormatTag, mp3");
            g_client_does_mp3lame = 1;
            g_client_mp3lame_index = aindex;
            break;
        case WAVE_FORMAT_OPUS:
            LOG_DEVEL(LOG_LEVEL_INFO, "wFormatTag, opus");
            g_client_does_opus = 1;
            g_client_opus_index = aindex;
            break;
    }

    return 0;
}

/*****************************************************************************/
/* bytes of audio per wave PDU, for the format the client chose: the
   encoders need whole frames of their own size, and a chunk cut at
   another size would be padded with silence */
static void
sound_set_bbuf_size(void)
{
    if (g_client_does_fdk_aac)
    {
        g_bbuf_size = 4096;
    }
    else if (g_client_does_opus)
    {
        g_bbuf_size = OPUS_IN_FRAMES * 4;
    }
    else if (g_client_does_mp3lame)
    {
        g_bbuf_size = 11520;
    }
    else
    {
        g_bbuf_size = 1024 * 8;
    }
    /* drop what is buffered for a previous client */
    g_buf_index = 0;
    g_buf_unflushed = 0;
}

/*****************************************************************************/
/*
    0000 07 02 26 00 03 00 80 00 ff ff ff ff 00 00 00 00 ..&.............
    0010 00 00 01 00 00 02 00 00 01 00 02 00 44 ac 00 00 ............D...
    0020 10 b1 02 00 04 00 10 00 00 00
*/

// Parse CLIENT_AUDIO_VERSION_AND_FORMATS ([MS-RDPEA] 2.2.2.2)
static int
sound_process_output_formats(struct stream *s)
{
    int num_formats;
    int index;
    int wFormatTag;
    int nChannels;
    int nSamplesPerSec;
    int nAvgBytesPerSec;
    int nBlockAlign;
    int wBitsPerSample;
    int cbSize;
    char *data;

    // Check we've got the 5 32-bits words up to the start of the
    // sndFormats
    if (!s_check_rem(s, 20))
    {
        return 1;
    }

    in_uint8s(s, 14);
    in_uint16_le(s, num_formats); // wNumberOfFormats
    in_uint8s(s, 4);

    if (num_formats > 0)
    {
        for (index = 0; index < num_formats; index++)
        {
            if (!s_check_rem_and_log(s, 18, "Reading AUDIO_FORMAT"))
            {
                return 1;
            }
            in_uint16_le(s, wFormatTag);
            in_uint16_le(s, nChannels);
            in_uint32_le(s, nSamplesPerSec);
            in_uint32_le(s, nAvgBytesPerSec);
            in_uint16_le(s, nBlockAlign);
            in_uint16_le(s, wBitsPerSample);
            in_uint16_le(s, cbSize);
            if (!s_check_rem_and_log(s, cbSize, "Reading AUDIO_FORMAT data"))
            {
                return 1;
            }
            in_uint8p(s, data, cbSize);
            sound_process_output_format(index, wFormatTag, nChannels, nSamplesPerSec,
                                        nAvgBytesPerSec, nBlockAlign, wBitsPerSample,
                                        cbSize, data);
        }
        sound_set_bbuf_size();
        sound_send_training();
    }

    return 0;
}

#if defined(XRDP_FDK_AAC)

/*****************************************************************************/
static int
sound_wave_compress_fdk_aac(char *data, int data_bytes, int *format_index)
{
    int rv;
    int cdata_bytes;
    char *cdata;

    AACENC_ERROR error;
    int aot;
    int sample_rate;
    int mode;
    int bitrate;
    int afterburner;
    int channel_order;
    AACENC_InfoStruct info;
    AACENC_BufDesc in_buf;
    AACENC_BufDesc out_buf;
    AACENC_InArgs in_args;
    AACENC_OutArgs out_args;
    void *in_buffer;
    int in_identifier;
    int in_size;
    int in_elem_size;
    void *out_buffer;
    int out_identifier;
    int out_size;
    int out_elem_size;

    rv = data_bytes;

    if (g_client_does_fdk_aac == 0)
    {
        return rv;
    }

    if (g_fdk_aac_encoder == 0)
    {
        /* init fdk aac encoder */
        LOG_DEVEL(LOG_LEVEL_INFO, "sound_wave_compress_fdk_aac: using fdk aac");

        error = aacEncOpen(&g_fdk_aac_encoder, 0, 2);
        if (error != AACENC_OK)
        {
            LOG_DEVEL(LOG_LEVEL_ERROR, "sound_wave_compress_fdk_aac: aacEncOpen() failed");
            return rv;
        }

        aot = 2; /* MPEG-4 AAC Low Complexity. */
        error = aacEncoder_SetParam(g_fdk_aac_encoder, AACENC_AOT, aot);
        if (error != AACENC_OK)
        {
            LOG_DEVEL(LOG_LEVEL_INFO, "sound_wave_compress_fdk_aac: aacEncoder_SetParam() "
                      "AACENC_AOT failed");
        }

        sample_rate = g_fdk_aac_44100.nSamplesPerSec;
        error = aacEncoder_SetParam(g_fdk_aac_encoder, AACENC_SAMPLERATE,
                                    sample_rate);
        if (error != AACENC_OK)
        {
            LOG_DEVEL(LOG_LEVEL_INFO, "sound_wave_compress_fdk_aac: aacEncoder_SetParam() "
                      "AACENC_SAMPLERATE failed");
        }

        mode = MODE_2;
        error = aacEncoder_SetParam(g_fdk_aac_encoder,
                                    AACENC_CHANNELMODE, mode);
        if (error != AACENC_OK)
        {
            LOG_DEVEL(LOG_LEVEL_INFO, "sound_wave_compress_fdk_aac: aacEncoder_SetParam() "
                      "AACENC_CHANNELMODE failed");
        }

        channel_order = 1; /* WAVE file format channel ordering */
        error = aacEncoder_SetParam(g_fdk_aac_encoder, AACENC_CHANNELORDER,
                                    channel_order);
        if (error != AACENC_OK)
        {
            LOG_DEVEL(LOG_LEVEL_INFO, "sound_wave_compress_fdk_aac: aacEncoder_SetParam() "
                      "AACENC_CHANNELORDER failed");
        }

        /* bytes rate to bit rate */
        bitrate = g_fdk_aac_44100.nAvgBytesPerSec * 8;
        error = aacEncoder_SetParam(g_fdk_aac_encoder, AACENC_BITRATE,
                                    bitrate);
        if (error != AACENC_OK)
        {
            LOG_DEVEL(LOG_LEVEL_INFO, "sound_wave_compress_fdk_aac: aacEncoder_SetParam() "
                      "AACENC_BITRATE failed");
        }

        error = aacEncoder_SetParam(g_fdk_aac_encoder, AACENC_TRANSMUX, 0);
        if (error != AACENC_OK)
        {
            LOG_DEVEL(LOG_LEVEL_INFO, "sound_wave_compress_fdk_aac: aacEncoder_SetParam() "
                      "AACENC_TRANSMUX failed");
        }

        afterburner = 1;
        error = aacEncoder_SetParam(g_fdk_aac_encoder, AACENC_AFTERBURNER,
                                    afterburner);
        if (error != AACENC_OK)
        {
            LOG_DEVEL(LOG_LEVEL_INFO, "sound_wave_compress_fdk_aac: aacEncoder_SetParam() "
                      "AACENC_AFTERBURNER failed");
        }

        error = aacEncEncode(g_fdk_aac_encoder, NULL, NULL, NULL, NULL);
        if (error != AACENC_OK)
        {
            LOG_DEVEL(LOG_LEVEL_INFO, "sound_wave_compress_fdk_aac: Unable to initialize "
                      "the encoder");
        }

        g_memset(&info, 0, sizeof(info));
        error = aacEncInfo(g_fdk_aac_encoder, &info);
        if (error != AACENC_OK)
        {
            LOG_DEVEL(LOG_LEVEL_INFO, "sound_wave_compress_fdk_aac: aacEncInfo failed");
        }

        LOG_DEVEL(LOG_LEVEL_INFO, "sound_wave_compress_fdk_aac:");
        LOG_DEVEL(LOG_LEVEL_INFO, "  AACENC_InfoStruct");
        LOG_DEVEL(LOG_LEVEL_INFO, "    maxOutBufBytes %d", info.maxOutBufBytes);
        LOG_DEVEL(LOG_LEVEL_INFO, "    maxAncBytes %d", info.maxAncBytes);
        LOG_DEVEL(LOG_LEVEL_INFO, "    inBufFillLevel %d", info.inBufFillLevel);
        LOG_DEVEL(LOG_LEVEL_INFO, "    inputChannels %d", info.inputChannels);
        LOG_DEVEL(LOG_LEVEL_INFO, "    frameLength %d", info.frameLength);
#if AACENCODER_LIB_VER_GTEQ(4, 0, 0)
        LOG_DEVEL(LOG_LEVEL_INFO, "    nDelay %d", info.nDelay);
        LOG_DEVEL(LOG_LEVEL_INFO, "    nDelayCore %d", info.nDelayCore);
#else
        LOG_DEVEL(LOG_LEVEL_INFO, "    encoderDelay %d", info.encoderDelay);
#endif
        LOG_DEVEL(LOG_LEVEL_INFO, "    confBuf");
        LOG_DEVEL(LOG_LEVEL_INFO, "    confSize %d", info.confSize);
    }

    rv = data_bytes;
    cdata_bytes = data_bytes;
    cdata = (char *) g_malloc(cdata_bytes, 0);
    if (data_bytes < g_bbuf_size)
    {
        g_memset(data + data_bytes, 0, g_bbuf_size - data_bytes);
        data_bytes = g_bbuf_size;
    }

    in_buffer = data;
    in_identifier = IN_AUDIO_DATA;
    in_size = data_bytes;
    in_elem_size = 2;

    g_memset(&in_args, 0, sizeof(in_args));
    in_args.numInSamples = data_bytes / 2;
    g_memset(&in_buf, 0, sizeof(in_buf));
    in_buf.numBufs = 1;
    in_buf.bufs = &in_buffer;
    in_buf.bufferIdentifiers = &in_identifier;
    in_buf.bufSizes = &in_size;
    in_buf.bufElSizes = &in_elem_size;

    out_buffer = cdata;
    out_identifier = OUT_BITSTREAM_DATA;
    out_size = cdata_bytes;
    out_elem_size = 1;

    g_memset(&out_buf, 0, sizeof(out_buf));
    out_buf.numBufs = 1;
    out_buf.bufs = &out_buffer;
    out_buf.bufferIdentifiers = &out_identifier;
    out_buf.bufSizes = &out_size;
    out_buf.bufElSizes = &out_elem_size;

    g_memset(&out_args, 0, sizeof(out_args));
    error = aacEncEncode(g_fdk_aac_encoder, &in_buf, &out_buf,
                         &in_args, &out_args);
    if (error == AACENC_OK)
    {
        cdata_bytes = out_args.numOutBytes;
        LOG_DEVEL(LOG_LEVEL_DEBUG, "sound_wave_compress_fdk_aac: aacEncEncode ok "
                  "cdata_bytes %d", cdata_bytes);
        *format_index = g_client_fdk_aac_index;
        g_memcpy(data, cdata, cdata_bytes);
        rv = cdata_bytes;
    }
    else
    {
        LOG_DEVEL(LOG_LEVEL_ERROR, "sound_wave_compress_fdk_aac: aacEncEncode failed");
    }
    g_free(cdata);

    return rv;
}

#else

/*****************************************************************************/
static int
sound_wave_compress_fdk_aac(char *data, int data_bytes, int *format_index)
{
    return data_bytes;
}

#endif

#if defined(XRDP_OPUS)

/*****************************************************************************/
/* modified Bessel function of the first kind, order 0, for the Kaiser window */
static double
opus_rs_bessel_i0(double x)
{
    double sum = 1.0;
    double term = 1.0;
    int k;

    for (k = 1; k < 32; k++)
    {
        term *= (x / (2 * k)) * (x / (2 * k));
        sum += term;
    }
    return sum;
}

/*****************************************************************************/
static void
opus_rs_reset(struct opus_resampler *rs)
{
    /* start with silence as the filter history, so every 2646 frames in
       give exactly 2880 frames out */
    g_memset(rs->in, 0, sizeof(rs->in));
    rs->in_frames = OPUS_RS_TAPS - 1;
    rs->pos = 0;
}

/*****************************************************************************/
static void
opus_rs_init(struct opus_resampler *rs)
{
    /* low pass at 21 kHz: below the Nyquist frequency of the input
       (22.05 kHz), Kaiser window beta 7, about 70 dB stop band */
    const double cutoff = 2 * 21000.0 / 44100.0;
    const double beta = 7.0;
    const double half = OPUS_RS_TAPS / 2;
    double sum;
    double x;
    double t;
    double c;
    int phase;
    int tap;

    for (phase = 0; phase < OPUS_RS_UP; phase++)
    {
        sum = 0;
        for (tap = 0; tap < OPUS_RS_TAPS; tap++)
        {
            /* distance between this output frame and input frame 'tap' */
            x = (double) phase / OPUS_RS_UP + (half - 1) - tap;
            t = x / half;
            c = cutoff;
            if (x != 0)
            {
                c = sin(M_PI * cutoff * x) / (M_PI * x);
            }
            c *= opus_rs_bessel_i0(beta * sqrt(MAX(0.0, 1 - t * t))) /
                 opus_rs_bessel_i0(beta);
            rs->coef[phase][tap] = c;
            sum += c;
        }
        /* unity gain at DC for every phase */
        for (tap = 0; tap < OPUS_RS_TAPS; tap++)
        {
            rs->coef[phase][tap] /= sum;
        }
    }
    rs->have_coef = 1;
    opus_rs_reset(rs);
}

/*****************************************************************************/
/* resample 44100 Hz stereo to 48000 Hz, returns the number of frames out */
static int
opus_rs_process(struct opus_resampler *rs, const opus_int16 *in,
                int in_frames, opus_int16 *out, int max_out_frames)
{
    const opus_int16 *src;
    const float *coef;
    float left;
    float right;
    int out_frames;
    int used;
    int index;
    int tap;

    in_frames = MIN(in_frames, (int) (sizeof(rs->in) / 4) - rs->in_frames);
    g_memcpy(rs->in + rs->in_frames * 2, in, in_frames * 4);
    rs->in_frames += in_frames;

    out_frames = 0;
    while (out_frames < max_out_frames)
    {
        index = rs->pos / OPUS_RS_UP;
        if (index + OPUS_RS_TAPS > rs->in_frames)
        {
            break;
        }
        src = rs->in + index * 2;
        coef = rs->coef[rs->pos % OPUS_RS_UP];
        left = 0;
        right = 0;
        for (tap = 0; tap < OPUS_RS_TAPS; tap++)
        {
            left += coef[tap] * src[tap * 2];
            right += coef[tap] * src[tap * 2 + 1];
        }
        left = MAX(-32768.0f, MIN(32767.0f, left));
        right = MAX(-32768.0f, MIN(32767.0f, right));
        out[out_frames * 2] = (opus_int16) lrintf(left);
        out[out_frames * 2 + 1] = (opus_int16) lrintf(right);
        out_frames++;
        rs->pos += OPUS_RS_DOWN;
    }

    /* drop the input frames no output frame needs any more */
    used = rs->pos / OPUS_RS_UP;
    rs->in_frames -= used;
    g_memmove(rs->in, rs->in + used * 2, rs->in_frames * 4);
    rs->pos -= used * OPUS_RS_UP;
    return out_frames;
}

/*****************************************************************************/
static int
sound_wave_compress_opus(char *data, int data_bytes, int *format_index)
{
    static opus_int16 pcm[OPUS_OUT_FRAMES * 2];
    unsigned char *cdata;
    int cdata_bytes;
    int rv;
    int error;
    int data_bytes_org;
    int frames;

    if (g_client_does_opus == 0)
    {
        return data_bytes;
    }
    if (g_opus_encoder == 0)
    {
        /* NB (narrowband)       8 kHz
           MB (medium-band)     12 kHz
           WB (wideband)        16 kHz
           SWB (super-wideband) 24 kHz
           FB (fullband)        48 kHz */
        g_opus_encoder = opus_encoder_create(g_opus_48000.nSamplesPerSec,
                                             g_opus_48000.nChannels,
                                             OPUS_APPLICATION_AUDIO,
                                             &error);
        if (g_opus_encoder == 0)
        {
            LOG_DEVEL(LOG_LEVEL_ERROR, "sound_wave_compress_opus: opus_encoder_create failed");
            return data_bytes;
        }
    }
    if (!g_opus_rs.have_coef)
    {
        opus_rs_init(&g_opus_rs);
    }
    data_bytes_org = data_bytes;
    rv = data_bytes;
    cdata_bytes = data_bytes;
    cdata = (unsigned char *) g_malloc(cdata_bytes, 0);
    if (data_bytes < g_bbuf_size)
    {
        g_memset(data + data_bytes, 0, g_bbuf_size - data_bytes);
        data_bytes = g_bbuf_size;
    }
    /* Opus takes 2.5, 5, 10, 20, 40 or 60 ms frames; this is 60 ms */
    frames = opus_rs_process(&g_opus_rs, (opus_int16 *) data, data_bytes / 4,
                             pcm, OPUS_OUT_FRAMES);
    if (frames < OPUS_OUT_FRAMES)
    {
        g_memset(pcm + frames * 2, 0, (OPUS_OUT_FRAMES - frames) * 4);
    }
    cdata_bytes = opus_encode(g_opus_encoder, pcm, OPUS_OUT_FRAMES,
                              cdata, cdata_bytes);
    if (cdata_bytes < 0)
    {
        LOG(LOG_LEVEL_ERROR, "sound_wave_compress_opus: opus_encode failed: %s",
            opus_strerror(cdata_bytes));
    }
    else if ((cdata_bytes > 0) && (cdata_bytes < data_bytes_org))
    {
        *format_index = g_client_opus_index;
        g_memcpy(data, cdata, cdata_bytes);
        rv = cdata_bytes;
    }
    g_free(cdata);
    return rv;
}

#else

/*****************************************************************************/
static int
sound_wave_compress_opus(char *data, int data_bytes, int *format_index)
{
    return data_bytes;
}

#endif

#if defined(XRDP_MP3LAME)

/*****************************************************************************/
static int
sound_wave_compress_mp3lame(char *data, int data_bytes, int *format_index)
{
    int rv;
    int cdata_bytes;
    int odata_bytes;
    unsigned char *cdata;

    cdata = NULL;
    rv = data_bytes;

    if (g_client_does_mp3lame == 0)
    {
        return rv;
    }

    if (g_lame_encoder == 0)
    {
        /* init mp3 lame encoder */
        LOG_DEVEL(LOG_LEVEL_INFO, "sound_wave_compress_mp3lame: using mp3lame");

        g_lame_encoder = lame_init();
        if (g_lame_encoder == 0)
        {
            LOG_DEVEL(LOG_LEVEL_INFO, "sound_wave_compress_mp3lame: lame_init() failed");
            return rv;
        }
        lame_set_num_channels(g_lame_encoder, g_mp3lame_44100.nChannels);
        lame_set_in_samplerate(g_lame_encoder, g_mp3lame_44100.nSamplesPerSec);
        //lame_set_brate(g_lame_encoder, 64);
        lame_set_quality(g_lame_encoder, 7);
        if (lame_init_params(g_lame_encoder) == -1)
        {
            LOG_DEVEL(LOG_LEVEL_ERROR, "sound_wave_compress_mp3lame: lame_init_params() failed");
            return rv;
        }

        LOG_DEVEL(LOG_LEVEL_INFO, "sound_wave_compress_mp3lame: lame config:");
        LOG_DEVEL(LOG_LEVEL_INFO, "                             brate            : %d", lame_get_brate(g_lame_encoder));
        LOG_DEVEL(LOG_LEVEL_INFO, "                             compression ratio: %f", lame_get_compression_ratio(g_lame_encoder));
        LOG_DEVEL(LOG_LEVEL_INFO, "                             encoder delay    : %d", lame_get_encoder_delay(g_lame_encoder));
        LOG_DEVEL(LOG_LEVEL_INFO, "                             frame size       : %d", lame_get_framesize(g_lame_encoder));
        LOG_DEVEL(LOG_LEVEL_INFO, "                             encoder padding  : %d", lame_get_encoder_padding(g_lame_encoder));
        LOG_DEVEL(LOG_LEVEL_INFO, "                             mode             : %d", lame_get_mode(g_lame_encoder));
    }

    odata_bytes = data_bytes;
    cdata_bytes = data_bytes;
    cdata = (unsigned char *) g_malloc(cdata_bytes, 0);
    if (data_bytes < g_bbuf_size)
    {
        g_memset(data + data_bytes, 0, g_bbuf_size - data_bytes);
        data_bytes = g_bbuf_size;
    }
    cdata_bytes = lame_encode_buffer_interleaved(g_lame_encoder,
                  (short int *) data,
                  data_bytes / 4,
                  cdata,
                  cdata_bytes);
    if (cdata_bytes < 0)
    {
        LOG_DEVEL(LOG_LEVEL_ERROR, "sound_wave_compress: lame_encode_buffer_interleaved() "
                  "failed, error %d", cdata_bytes);
        return rv;
    }
    if ((cdata_bytes > 0) && (cdata_bytes < odata_bytes))
    {
        *format_index = g_client_mp3lame_index;
        g_memcpy(data, cdata, cdata_bytes);
        rv = cdata_bytes;
    }

    g_free(cdata);
    return rv;
}

#else

/*****************************************************************************/
static int
sound_wave_compress_mp3lame(char *data, int data_bytes, int *format_index)
{
    return data_bytes;
}

#endif

/*****************************************************************************/
static int
sound_wave_compress(char *data, int data_bytes, int *format_index)
{
    if (g_client_does_fdk_aac)
    {
        return sound_wave_compress_fdk_aac(data, data_bytes, format_index);
    }
    else if (g_client_does_opus)
    {
        return sound_wave_compress_opus(data, data_bytes, format_index);
    }
    else if (g_client_does_mp3lame)
    {
        return sound_wave_compress_mp3lame(data, data_bytes, format_index);
    }
    return data_bytes;
}

/*****************************************************************************/
/* send wave message to client */
static int
sound_send_wave_data_chunk(char *data, int data_bytes)
{
    struct stream *s;
    int bytes;
    unsigned int time;
    int format_index;
    char *size_ptr;

    LOG_DEVEL(LOG_LEVEL_DEBUG, "sound_send_wave_data_chunk: data_bytes %d", data_bytes);

    if ((data_bytes < 4) || (data_bytes > 128 * 1024))
    {
        LOG_DEVEL(LOG_LEVEL_ERROR, "sound_send_wave_data_chunk: bad data_bytes %d", data_bytes);
        return 1;
    }

    /* compress, if available */
    format_index = g_current_client_format_index;
    data_bytes = sound_wave_compress(data, data_bytes, &format_index);

    LOG(LOG_LEVEL_TRACE, "sound_send_wave_data_chunk: wFormatNo %d", format_index);

    /* part one of 2 PDU wave info */

    LOG_DEVEL(LOG_LEVEL_DEBUG, "sound_send_wave_data_chunk: sending %d bytes", data_bytes);

    make_stream(s);
    init_stream(s, 16 + data_bytes); /* some extra space */
    out_uint16_le(s, SNDC_WAVE);
    size_ptr = s->p;
    out_uint16_le(s, 0); /* size, set later */
    time = g_get_elapsed_ms();
    out_uint16_le(s, time);
    out_uint16_le(s, format_index); /* wFormatNo */
    g_cBlockNo++;
    out_uint8(s, g_cBlockNo);
    g_sent_time[g_cBlockNo & 0xff] = time;

    LOG_DEVEL(LOG_LEVEL_DEBUG, "sound_send_wave_data_chunk: sending time %d, g_cBlockNo %d",
              time & 0xffff, g_cBlockNo & 0xff);

    out_uint8s(s, 3);
    out_uint8a(s, data, 4);
    s_mark_end(s);
    bytes = (int)((s->end - s->data) - 4);
    bytes += data_bytes;
    bytes -= 4;
    size_ptr[0] = bytes;
    size_ptr[1] = bytes >> 8;
    bytes = (int)(s->end - s->data);
    send_channel_data(g_rdpsnd_chan_id, s->data, bytes);

    /* part two of 2 PDU wave info
       even is zero, we have to send this */
    init_stream(s, data_bytes);
    out_uint32_le(s, 0);
    out_uint8a(s, data + 4, data_bytes - 4);
    s_mark_end(s);
    bytes = (int)(s->end - s->data);
    send_channel_data(g_rdpsnd_chan_id, s->data, bytes);

    free_stream(s);
    return 0;
}

/*****************************************************************************/
/* send wave message to client, buffer first */
static int
sound_send_wave_data(char *data, int data_bytes)
{
    int space_left;
    int chunk_bytes;
    int data_index;
    int error;
    int res;

    LOG_DEVEL(LOG_LEVEL_DEBUG, "sound_send_wave_data: sending %d bytes", data_bytes);
    if (g_time_diff > g_best_time_diff + 250)
    {
        data_bytes = data_bytes / 4;
        data_bytes = data_bytes & ~3;
        g_memset(data, 0, data_bytes);
        g_time_diff = 0;
    }
    data_index = 0;
    error = 0;
    if (data_bytes > 0)
    {
        g_buf_unflushed = 1;
    }
    while (data_bytes > 0)
    {
        space_left = g_bbuf_size - g_buf_index;
        chunk_bytes = MIN(space_left, data_bytes);
        if (chunk_bytes < 1)
        {
            LOG_DEVEL(LOG_LEVEL_DEBUG, "sound_send_wave_data: error");
            error = 1;
            break;
        }
        g_memcpy(g_buffer + g_buf_index, data + data_index, chunk_bytes);
        g_buf_index += chunk_bytes;
        if (g_buf_index >= g_bbuf_size)
        {
            g_buf_index = 0;
            res = sound_send_wave_data_chunk(g_buffer, g_bbuf_size);
            if (res == 2)
            {
                /* don't need to error on this */
                LOG_DEVEL(LOG_LEVEL_ERROR, "sound_send_wave_data: dropped, no room");
                break;
            }
            else if (res != 0)
            {
                LOG_DEVEL(LOG_LEVEL_DEBUG, "sound_send_wave_data: error");
                error = 1;
                break;
            }
        }
        data_bytes -= chunk_bytes;
        data_index += chunk_bytes;
    }

    return error;
}

/*****************************************************************************/
/* the stream ends: send the audio that is still buffered, the last chunk
   is rarely full */
static int
sound_send_wave_data_flush(void)
{
    int rv;
#if defined(XRDP_OPUS)
    int space_left;
#endif

    if (!g_buf_unflushed)
    {
        return 0;
    }
    g_buf_unflushed = 0;
#if defined(XRDP_OPUS)
    /* the silence the encoder adds after the end of the sound */
    space_left = (g_buf_index > 0) ? g_bbuf_size - g_buf_index : 0;
#endif
    rv = 0;
    if (g_buf_index > 0)
    {
        /* fill the chunk up with silence: the encoders size their output
           by the chunk they get, and only take whole chunks */
        g_memset(g_buffer + g_buf_index, 0, g_bbuf_size - g_buf_index);
        g_buf_index = 0;
        rv = sound_send_wave_data_chunk(g_buffer, g_bbuf_size);
    }
#if defined(XRDP_OPUS)
    if (rv == 0 && g_client_does_opus && space_left < OPUS_TAIL_FRAMES * 4)
    {
        /* not enough silence to push the end out of the encoder: send a
           chunk of silence */
        g_memset(g_buffer, 0, g_bbuf_size);
        rv = sound_send_wave_data_chunk(g_buffer, g_bbuf_size);
    }
#endif
    return rv;
}

/*****************************************************************************/
/* send close message to client */
static int
sound_send_close(void)
{
    struct stream *s;
    int bytes;
    char *size_ptr;

    LOG_DEVEL(LOG_LEVEL_DEBUG, "sound_send_close:");

    g_best_time_diff = 0;
    g_buf_index = 0;
#if defined(XRDP_OPUS)
    opus_rs_reset(&g_opus_rs);
#endif

    /* send close msg */
    make_stream(s);
    init_stream(s, 8182);
    out_uint16_le(s, SNDC_CLOSE);
    size_ptr = s->p;
    out_uint16_le(s, 0); /* size, set later */
    s_mark_end(s);
    bytes = (int)((s->end - s->data) - 4);
    size_ptr[0] = bytes;
    size_ptr[1] = bytes >> 8;
    bytes = (int)(s->end - s->data);
    send_channel_data(g_rdpsnd_chan_id, s->data, bytes);
    free_stream(s);
    return 0;
}

/*****************************************************************************/
/* from client */
static int
sound_process_training(struct stream *s)
{
    int time_diff;

    time_diff = g_get_elapsed_ms() - g_training_sent_time;
    LOG(LOG_LEVEL_INFO, "sound_process_training: round trip time %u", time_diff);
    return 0;
}

/*****************************************************************************/
/* from client */
static int
sound_process_wave_confirm(struct stream *s)
{
    int wTimeStamp;
    int cConfirmedBlockNo;
    unsigned int time;
    int time_diff;
    int index;
    int acc;

    time = g_get_elapsed_ms();
    if (!s_check_rem_and_log(s, 3, "Parsing SNDWAV_CONFIRM"))
    {
        return 1;
    }
    in_uint16_le(s, wTimeStamp);
    in_uint8(s, cConfirmedBlockNo);
    time_diff = time - g_sent_time[cConfirmedBlockNo & 0xff];

    LOG(LOG_LEVEL_TRACE, "sound_process_wave_confirm: wTimeStamp %d, "
        "cConfirmedBlockNo %d time diff %d",
        wTimeStamp, cConfirmedBlockNo, time_diff);

    acc = 0;
    list_add_item(g_ack_time_diff, time_diff);
    if (g_ack_time_diff->count >= 50)
    {
        while (g_ack_time_diff->count > 50)
        {
            list_remove_item(g_ack_time_diff, 0);
        }
        for (index = 0; index < g_ack_time_diff->count; index++)
        {
            acc += list_get_item(g_ack_time_diff, index);
        }
        acc = acc / g_ack_time_diff->count;
        if ((g_best_time_diff < 1) || (g_best_time_diff > acc))
        {
            g_best_time_diff = acc;
        }
    }
    g_time_diff = acc;
    return 0;
}

/*****************************************************************************/
/* process message in from the audio source, eg pulse, alsa
   on it's way to the client. returns error */
static int
process_pcm_message(int id, int size, struct stream *s)
{
    static int sending_silence = 0;
    static unsigned int silence_start_time = 0;
    switch (id)
    {
        case 0:
            if ((g_client_does_fdk_aac || g_client_does_mp3lame) && sending_silence)
            {
                if ((g_get_elapsed_ms() - silence_start_time) < g_cfg->msec_do_not_send)
                {
                    /* do not send data within msec_do_not_send msec after SNDC_CLOSE is sent, to avoid stutter. setting from sesman.ini */
                    return 0;
                }
                sending_silence = 0;
            }
            return sound_send_wave_data(s->p, size);
            break;
        case 1:
            sound_send_wave_data_flush();
            if ((g_client_does_fdk_aac || g_client_does_mp3lame) && sending_silence == 0)
            {
                /* workaround for mstsc.exe. send silence data before send close */
                int send_silence_times = g_client_does_fdk_aac ? g_cfg->num_silent_frames_aac : g_cfg->num_silent_frames_mp3;  /* setting from sesman.ini */
                char *buf = (char *) g_malloc(g_bbuf_size, 0);
                if (buf != NULL)
                {
                    int i;
                    silence_start_time = g_get_elapsed_ms();
                    sending_silence = 1;
                    for (i = 0; i < send_silence_times; i++)
                    {
                        g_memset(buf, 0, g_bbuf_size);
                        sound_send_wave_data_chunk(buf, g_bbuf_size);
                    }
                    free(buf);
                    g_time_diff = 0;
                }
            }
            return sound_send_close();
            break;
        default:
            LOG_DEVEL(LOG_LEVEL_ERROR, "process_pcm_message: unknown id %d", id);
            break;
    }
    return 1;
}

/*****************************************************************************/

/* data in from sound_server_sink */

static int
sound_sndsrvr_sink_data_in(struct trans *trans)
{
    struct stream *s;
    int id;
    int size;
    int error;

    if (trans == 0)
    {
        return 0;
    }

    if (trans != g_audio_c_trans_out)
    {
        return 1;
    }

    s = trans_get_in_s(trans);
    in_uint32_le(s, id);
    in_uint32_le(s, size);

    if ((id & ~3) || (size > 128 * 1024 + 8) || (size < 8))
    {
        LOG_DEVEL(LOG_LEVEL_ERROR, "sound_sndsrvr_sink_data_in: bad message id %d size %d", id, size);
        return 1;
    }

    LOG_DEVEL(LOG_LEVEL_DEBUG, "sound_sndsrvr_sink_data_in: good message id %d size %d", id, size);

    error = trans_force_read(trans, size - 8);

    if (error == 0)
    {
        /* here, the entire message block is read in, process it */
        error = process_pcm_message(id, size - 8, s);
    }

    return error;
}

/*****************************************************************************/

/* incoming connection on unix domain socket - sound_server_sink -> xrdp */

static int
sound_sndsrvr_sink_conn_in(struct trans *trans, struct trans *new_trans)
{
    LOG_DEVEL(LOG_LEVEL_INFO, "sound_sndsrvr_sink_conn_in:");

    if (trans == 0)
    {
        return 1;
    }

    if (trans != g_audio_l_trans_out)
    {
        return 1;
    }

    if (g_audio_c_trans_out != 0) /* if already set, error */
    {
        return 1;
    }

    if (new_trans == 0)
    {
        return 1;
    }

    g_audio_c_trans_out = new_trans;
    g_audio_c_trans_out->trans_data_in = sound_sndsrvr_sink_data_in;
    g_audio_c_trans_out->header_size = 8;
    trans_delete(g_audio_l_trans_out);
    g_audio_l_trans_out = 0;

    return 0;
}

/*****************************************************************************/

/* incoming connection on unix domain socket - sound_server_source -> xrdp */

static int
sound_sndsrvr_source_conn_in(struct trans *trans, struct trans *new_trans)
{
    LOG_DEVEL(LOG_LEVEL_INFO, "sound_sndsrvr_source_conn_in: client connected");

    if (trans == 0)
    {
        return 1;
    }

    if (trans != g_audio_l_trans_in)
    {
        return 1;
    }

    if (g_audio_c_trans_in != 0) /* if already set, error */
    {
        return 1;
    }

    if (new_trans == 0)
    {
        return 1;
    }

    g_audio_c_trans_in = new_trans;
    g_audio_c_trans_in->trans_data_in = sound_sndsrvr_source_data_in;
    g_audio_c_trans_in->header_size = 8;
    trans_delete(g_audio_l_trans_in);
    g_audio_l_trans_in = 0;

    return 0;
}

/*****************************************************************************/
/* Item destructor for g_in_fifo
 */
static void
in_fifo_item_destructor(void *item, void *closure)
{
    xstream_free((struct stream *)item);
}

/*****************************************************************************/
int
sound_init(void)
{
    LOG_DEVEL(LOG_LEVEL_INFO, "sound_init:");

    /* init sound output */
    sound_send_server_output_formats();
    sound_start_sink_listener();

    /* init sound input */
    sound_start_source_listener();

    /* save data from sound_server_source */
    g_in_fifo = fifo_create(in_fifo_item_destructor);

    g_client_does_fdk_aac = 0;
    g_client_fdk_aac_index = 0;

    g_client_does_opus = 0;
    g_client_opus_index = 0;
#if defined(XRDP_OPUS)
    opus_rs_reset(&g_opus_rs);
#endif

    g_client_does_mp3lame = 0;
    g_client_mp3lame_index = 0;

    if (g_ack_time_diff == 0)
    {
        g_ack_time_diff = list_create();
    }
    list_clear(g_ack_time_diff);

#if defined(XRDP_FDK_AAC) || defined(XRDP_MP3LAME)
    LOG(LOG_LEVEL_INFO, "num_silent_frames_aac: %d", g_cfg->num_silent_frames_aac);
    LOG(LOG_LEVEL_INFO, "num_silent_frames_mp3: %d", g_cfg->num_silent_frames_mp3);
    LOG(LOG_LEVEL_INFO, "msec_do_not_send: %d", g_cfg->msec_do_not_send);
#endif

    return 0;
}

/*****************************************************************************/
int
sound_deinit(void)
{
    LOG_DEVEL(LOG_LEVEL_DEBUG, "sound_deinit:");
    if (g_audio_l_trans_out != 0)
    {
        trans_delete(g_audio_l_trans_out);
        g_audio_l_trans_out = 0;
    }

    if (g_audio_c_trans_out != 0)
    {
        trans_delete(g_audio_c_trans_out);
        g_audio_c_trans_out = 0;
    }

    if (g_audio_l_trans_in != 0)
    {
        trans_delete(g_audio_l_trans_in);
        g_audio_l_trans_in = 0;
    }

    if (g_audio_c_trans_in != 0)
    {
        trans_delete(g_audio_c_trans_in);
        g_audio_c_trans_in = 0;
    }

#if defined(XRDP_MP3LAME)
    if (g_lame_encoder)
    {
        lame_close(g_lame_encoder);
        g_lame_encoder = 0;
        g_client_does_mp3lame = 0;
    }
#endif

    fifo_delete(g_in_fifo, NULL);
    g_in_fifo = NULL;

    return 0;
}

/*****************************************************************************/

/* data in from client ( client -> xrdp -> chansrv ) */
static int
process_sound_data_pdu(struct stream *s)
{
    int code;
    int body_size;
    if (!s_check_rem_and_log(s, 4, "Reading sound data PDU"))
    {
        return 1;
    }
    // Read RDPSND PDU Header (SNDPROLOG) [MS-RDPEA] 2.2.1
    in_uint8(s, code);
    in_uint8s(s, 1);
    in_uint16_le(s, body_size);

    // [MS-RDPEA] 2.2.1: The body_size is the size of the data following
    // the header, unless the code is SNDC_WAVE. We won't be receiving
    // SNDC_WAVE, but we'll apply the check anyway
    if (code != SNDC_WAVE)
    {
        if (!s_check_rem_and_log(s, body_size, "Parsing SNDPROLOG bodySize"))
        {
            return 1;
        }

        // Fold the body_size into the stream for ease of checking limits
        s->end = s->p + body_size;
    }
    switch (code)
    {
        case SNDC_WAVECONFIRM:
            sound_process_wave_confirm(s);
            break;

        case SNDC_TRAINING:
            sound_process_training(s);
            break;

        case SNDC_FORMATS:
            sound_process_output_formats(s);
            break;

        default:
            LOG_DEVEL(LOG_LEVEL_ERROR,
                      "process_sound_data_pdu: unknown code %d size %d",
                      code, body_size);
            break;
    }

    return 0;
}

/*****************************************************************************/

/* data in from client ( client -> xrdp -> chansrv ) */
int
sound_data_in(struct stream *s,
              struct vc_dechunker *dc,
              int chan_id, int chan_flags,
              int total_length)
{
    int rv;
    enum vc_dechunker_status dechunker_status;
    struct stream *dc_s;
    dechunker_status = vc_dechunker_process_chunk(
                           dc, s, chan_flags, total_length);
    switch (dechunker_status)
    {
        case E_VC_INLINE_CHUNK:
            rv = process_sound_data_pdu(s);
            break;

        case E_VC_IN_PROGRESS:
            return 0;
            break;

        case E_VC_READY:
            dc_s = vc_dechunker_get_stream(dc);
            rv = process_sound_data_pdu(dc_s);
            free_stream(dc_s);
            break;

        case E_VC_ERROR:
            // Error has been logged
            return 1;

        default:
            LOG(LOG_LEVEL_ERROR, "Dechunker returned unknown error %d",
                (int)dechunker_status);
            rv = 1;
    }

    return rv;
}

/*****************************************************************************/
int
sound_get_wait_objs(tbus *objs, int *count, int *timeout)
{
    int lcount;

    lcount = *count;

    if (g_audio_l_trans_out != 0)
    {
        objs[lcount] = g_audio_l_trans_out->sck;
        lcount++;
    }

    if (g_audio_c_trans_out != 0)
    {
        objs[lcount] = g_audio_c_trans_out->sck;
        lcount++;
    }

    if (g_audio_l_trans_in != 0)
    {
        objs[lcount] = g_audio_l_trans_in->sck;
        lcount++;
    }

    if (g_audio_c_trans_in != 0)
    {
        objs[lcount] = g_audio_c_trans_in->sck;
        lcount++;
    }

    *count = lcount;
    return 0;
}

/*****************************************************************************/
int
sound_check_wait_objs(void)
{
    if (g_audio_l_trans_out != 0)
    {
        if (trans_check_wait_objs(g_audio_l_trans_out) != 0)
        {
            LOG_DEVEL(LOG_LEVEL_DEBUG, "sound_check_wait_objs: g_audio_l_trans_out returned non-zero");
            trans_delete(g_audio_l_trans_out);
            g_audio_l_trans_out = 0;
        }
    }

    if (g_audio_c_trans_out != 0)
    {
        if (trans_check_wait_objs(g_audio_c_trans_out) != 0)
        {
            LOG_DEVEL(LOG_LEVEL_DEBUG, "sound_check_wait_objs: g_audio_c_trans_out returned non-zero");
            trans_delete(g_audio_c_trans_out);
            g_audio_c_trans_out = 0;
            sound_start_sink_listener();
        }
    }

    if (g_audio_l_trans_in != 0)
    {
        if (trans_check_wait_objs(g_audio_l_trans_in) != 0)
        {
            LOG_DEVEL(LOG_LEVEL_DEBUG, "sound_check_wait_objs: g_audio_l_trans_in returned non-zero");
            trans_delete(g_audio_l_trans_in);
            g_audio_l_trans_in = 0;
        }
    }

    if (g_audio_c_trans_in != 0)
    {
        if (trans_check_wait_objs(g_audio_c_trans_in) != 0)
        {
            LOG_DEVEL(LOG_LEVEL_DEBUG, "sound_check_wait_objs: g_audio_c_trans_in returned non-zero");
            trans_delete(g_audio_c_trans_in);
            g_audio_c_trans_in = 0;
            sound_start_source_listener();
        }
    }

    return 0;
}

/******************************************************************************
 **                                                                          **
 **                       Microphone related code                            **
 **                                                                          **
 ******************************************************************************/

/**
 *
 *****************************************************************************/

/**
 * Got a command from sound_server_source
 *****************************************************************************/

static int
sound_sndsrvr_source_data_in(struct trans *trans)
{
    struct stream *ts = NULL;
    struct stream *s  = NULL;

    tui16    bytes_req   = 0;
    int      bytes_read  = 0;
    int      cmd;
    int      i;

    if (trans == 0)
    {
        return 0;
    }

    if (trans != g_audio_c_trans_in)
    {
        return 1;
    }

    ts = trans_get_in_s(trans);
    if (trans_force_read(trans, 3))
    {
        LOG(LOG_LEVEL_ERROR, "sound.c: error reading from transport");
    }

    ts->p = ts->data + 8;
    in_uint8(ts, cmd);
    in_uint16_le(ts, bytes_req);
    LOG_DEVEL(LOG_LEVEL_DEBUG, "sound_sndsrvr_source_data_in: bytes_req %d", bytes_req);

    xstream_new(s, bytes_req + 2);

    if (cmd == PA_CMD_SEND_DATA)
    {
        /* set real len later */
        out_uint16_le(s, 0);

        while (bytes_read < bytes_req)
        {
            if (g_stream_inp == NULL)
            {
                g_stream_inp = (struct stream *) fifo_remove_item(g_in_fifo);
                if (g_stream_inp != NULL)
                {
                    g_bytes_in_fifo -= g_stream_inp->size;
                    LOG_DEVEL(LOG_LEVEL_DEBUG, "  g_bytes_in_fifo %d", g_bytes_in_fifo);
                }
            }

            if (g_stream_inp == NULL)
            {
                /* no more data, send what we have */
                break;
            }
            else
            {
                if (g_bytes_in_stream == 0)
                {
                    g_bytes_in_stream = g_stream_inp->size;
                }

                i = bytes_req - bytes_read;

                if (i < g_bytes_in_stream)
                {
                    //coverity[COPY_PASTE_ERROR:FALSE]
                    xstream_copyin(s, &g_stream_inp->data[g_stream_inp->size - g_bytes_in_stream], i);
                    bytes_read += i;
                    g_bytes_in_stream -= i;
                }
                else
                {
                    xstream_copyin(s, &g_stream_inp->data[g_stream_inp->size - g_bytes_in_stream], g_bytes_in_stream);
                    bytes_read += g_bytes_in_stream;
                    g_bytes_in_stream = 0;
                    xstream_free(g_stream_inp);
                    g_stream_inp = NULL;
                }
            }
        }

        if (bytes_read)
        {
            s->data[0] = (char) (bytes_read & 0xff);
            s->data[1] = (char) ((bytes_read >> 8) & 0xff);
        }

        s_mark_end(s);

        trans_force_write_s(trans, s);
    }
    else if (cmd == PA_CMD_START_REC)
    {
        audin_start();
    }
    else if (cmd == PA_CMD_STOP_REC)
    {
        audin_stop();
    }

    xstream_free(s);

    return 0;
}

/**
 * Start a listener for microphone redirection connections
 *****************************************************************************/
static int
sound_start_source_listener(void)
{
    char port[XRDP_SOCKETS_MAXPATH];

    g_audio_l_trans_in = trans_create(TRANS_MODE_UNIX, 128 * 1024, 8192);
    g_audio_l_trans_in->is_term = g_is_term;
    g_snprintf(port, sizeof(port), CHANSRV_PORT_IN_STR, g_getuid(),
               g_display_str);
    g_audio_l_trans_in->trans_conn_in = sound_sndsrvr_source_conn_in;
    if (trans_listen(g_audio_l_trans_in, port) != 0)
    {
        LOG_DEVEL(LOG_LEVEL_ERROR, "trans_listen failed");
    }
    return 0;
}

/**
 * Start a listener for speaker redirection connections
 *****************************************************************************/
static int
sound_start_sink_listener(void)
{
    char port[XRDP_SOCKETS_MAXPATH];

    g_audio_l_trans_out = trans_create(TRANS_MODE_UNIX, 128 * 1024, 8192);
    g_audio_l_trans_out->is_term = g_is_term;
    g_snprintf(port, sizeof(port), CHANSRV_PORT_OUT_STR, g_getuid(),
               g_display_str);
    g_audio_l_trans_out->trans_conn_in = sound_sndsrvr_sink_conn_in;
    if (trans_listen(g_audio_l_trans_out, port) != 0)
    {
        LOG_DEVEL(LOG_LEVEL_ERROR, "trans_listen failed");
    }
    return 0;
}

