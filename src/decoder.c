/*
 * decoder.c - FFmpeg demux/decode with optional VA-API, fps cap and looping.
 *
 * Data flow for one frame:
 *   av_read_frame -> avcodec_send_packet -> avcodec_receive_frame
 *     -> (fps filter: drop too-close frames)
 *     -> (VA-API only) av_hwframe_transfer_data: GPU surface -> system memory (NV12)
 *     -> VideoFrame pointing at YUV420P / NV12 planes, or swscale -> RGBA for anything else
 *
 * Why the GPU->RAM copy: true zero-copy would need vaExportSurfaceHandle + EGLImage/dmabuf
 * import. That is a large, driver-sensitive piece of work, so for now frames take the
 * simple route and the YUV->RGB conversion still happens on the GPU, in the shader.
 *
 * Ownership: VideoFrame pointers reference d->frame / d->sw_frame / d->rgba_frame and are
 * valid until decoder_release_frame().
 */
#define _GNU_SOURCE
#include "wlvid.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>

struct HwContext {
    AVBufferRef *vaapi_ctx;
};

struct Decoder {
    AVFormatContext   *fmt_ctx;
    AVCodecContext    *codec_ctx;
    struct SwsContext *sws_ctx;      /* only for formats the shader cannot handle directly */

    AVPacket *pkt;
    AVFrame  *frame;                 /* raw decoder output (GPU surface when VA-API is used) */
    AVFrame  *sw_frame;              /* VA-API frame downloaded to system memory */
    AVFrame  *rgba_frame;            /* swscale output (fallback path) */

    int video_stream_idx;
    enum AVPixelFormat hw_pix_fmt;   /* AV_PIX_FMT_VAAPI when hardware decoding is active */
    enum AVPixelFormat sws_src_fmt;  /* parameters sws_ctx was built for: rebuilt on change */
    ColorMatrix sws_cm;
    int sws_w, sws_h;

    double time_base;                /* stream time base in seconds per tick */
    double default_dur;              /* 1/fps guess used when a frame carries no duration */
    double prev_pts;                 /* pts of the previous decoded frame (duration fallback) */
    double last_emitted_pts;         /* pts of the last frame handed out (fps filter) */
    bool loop;
    bool verbose;
    bool draining;                   /* flush packet sent, collecting the remaining frames */
};

HwContext *hwctx_create(HwdecMode mode, bool verbose) {
    if (mode == HWDEC_NONE) return NULL;

    HwContext *hw = calloc(1, sizeof(HwContext));
    if (!hw) return NULL;

    if (av_hwdevice_ctx_create(&hw->vaapi_ctx, AV_HWDEVICE_TYPE_VAAPI, NULL, NULL, 0) < 0) {
        if (mode == HWDEC_VAAPI)
            fprintf(stderr, "wlvid: failed to initialize VA-API\n");
        else if (verbose)
            fprintf(stderr, "wlvid: VA-API unavailable, using CPU decoding\n");
        free(hw);
        return NULL;
    }

    if (verbose)
        fprintf(stderr, "wlvid: shared VA-API context initialized\n");
    return hw;
}

void hwctx_destroy(HwContext *hw) {
    if (!hw) return;
    av_buffer_unref(&hw->vaapi_ctx);
    free(hw);
}

/* libavcodec callback: from the list of formats the decoder can output, pick the VA-API
 * surface format. If the stream cannot use it, fall back to FFmpeg's default (software). */
static enum AVPixelFormat get_vaapi_format(AVCodecContext *ctx, const enum AVPixelFormat *pix_fmts) {
    Decoder *d = (Decoder *)ctx->opaque;
    for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
        if (*p == d->hw_pix_fmt)
            return *p;
    }
    return avcodec_default_get_format(ctx, pix_fmts);
}

/* Does this codec have a VA-API hw config at all? Still images/animations never do. */
static bool codec_supports_vaapi(const AVCodec *codec) {
    if (codec->id == AV_CODEC_ID_GIF || codec->id == AV_CODEC_ID_PNG || codec->id == AV_CODEC_ID_WEBP)
        return false;
    for (int i = 0;; i++) {
        const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
        if (!cfg)
            return false;
        if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) &&
            cfg->device_type == AV_HWDEVICE_TYPE_VAAPI)
            return true;
    }
}

Decoder *decoder_create(const char *path, HwContext *hw, bool loop, bool verbose) {
    Decoder *d = calloc(1, sizeof(Decoder));
    if (!d) return NULL;

    d->loop = loop;
    d->verbose = verbose;
    d->hw_pix_fmt = AV_PIX_FMT_NONE;
    d->sws_src_fmt = AV_PIX_FMT_NONE;
    d->sws_cm = (ColorMatrix)-1;
    d->prev_pts = -1.0;
    d->last_emitted_pts = -1.0;

    if (!verbose)
        av_log_set_level(AV_LOG_ERROR);

    d->fmt_ctx = avformat_alloc_context();
    if (!d->fmt_ctx) goto fail;
    /* Small probe limits = fast start and less RAM; wallpapers are short, simple files. */
    d->fmt_ctx->probesize = 512 * 1024;
    d->fmt_ctx->max_analyze_duration = 500000;   /* 0.5 s, in AV_TIME_BASE units */

    if (avformat_open_input(&d->fmt_ctx, path, NULL, NULL) < 0) {
        fprintf(stderr, "wlvid: cannot open media file: %s\n", path);
        goto fail;
    }
    if (avformat_find_stream_info(d->fmt_ctx, NULL) < 0) {
        fprintf(stderr, "wlvid: cannot read stream info\n");
        goto fail;
    }

    const AVCodec *codec = NULL;
    d->video_stream_idx = av_find_best_stream(d->fmt_ctx, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    if (d->video_stream_idx < 0 || !codec) {
        fprintf(stderr, "wlvid: no video stream found\n");
        goto fail;
    }

    /* Discard audio/subtitle/attachment packets in the demuxer: they are never decoded
     * and never buffered. */
    for (unsigned i = 0; i < d->fmt_ctx->nb_streams; i++) {
        if ((int)i != d->video_stream_idx)
            d->fmt_ctx->streams[i]->discard = AVDISCARD_ALL;
    }

    AVStream *st = d->fmt_ctx->streams[d->video_stream_idx];
    d->time_base = av_q2d(st->time_base);

    AVRational fps = av_guess_frame_rate(d->fmt_ctx, st, NULL);
    if (fps.num > 0 && fps.den > 0)
        d->default_dur = (double)fps.den / (double)fps.num;
    else
        d->default_dur = 1.0 / 30.0;

    /* Two attempts: first with VA-API (if available), then plain software decoding.
     * avcodec_open2 can fail on the hardware path for unsupported profiles/bit depths
     * (e.g. H.264 High 4:4:4), and we do not want that to be fatal. */
    bool use_hw = hw && hw->vaapi_ctx && codec_supports_vaapi(codec);
    for (int attempt = 0; attempt < 2; attempt++) {
        d->codec_ctx = avcodec_alloc_context3(codec);
        if (!d->codec_ctx) goto fail;
        if (avcodec_parameters_to_context(d->codec_ctx, st->codecpar) < 0)
            goto fail;

        /* without this, frame durations/pts may be interpreted in the wrong unit */
        d->codec_ctx->pkt_timebase = st->time_base;
        d->codec_ctx->opaque = d;
        d->hw_pix_fmt = AV_PIX_FMT_NONE;

        if (use_hw) {
            /* VA-API decodes in the GPU: 1 thread = minimal DPB/RAM */
            d->codec_ctx->thread_count = 1;
            d->hw_pix_fmt = AV_PIX_FMT_VAAPI;
            d->codec_ctx->hw_device_ctx = av_buffer_ref(hw->vaapi_ctx);
            d->codec_ctx->get_format = get_vaapi_format;
        } else {
            /* software decode of H.264/HEVC/AV1 on one thread cannot keep 60 fps */
            long n = sysconf(_SC_NPROCESSORS_ONLN);
            d->codec_ctx->thread_count = (n < 1) ? 1 : (n > 4 ? 4 : (int)n);
        }

        if (avcodec_open2(d->codec_ctx, codec, NULL) >= 0)
            break;

        avcodec_free_context(&d->codec_ctx);
        if (!use_hw) {
            fprintf(stderr, "wlvid: failed to open codec %s\n", codec->name);
            goto fail;
        }
        if (verbose)
            fprintf(stderr, "wlvid: VA-API cannot open this stream, falling back to CPU decoding\n");
        use_hw = false;
    }
    if (!d->codec_ctx) goto fail;

    d->pkt = av_packet_alloc();
    d->frame = av_frame_alloc();
    d->sw_frame = av_frame_alloc();
    if (!d->pkt || !d->frame || !d->sw_frame) goto fail;

    if (verbose) {
        fprintf(stderr, "wlvid: loaded %s (%dx%d, codec=%s, ~%.2f fps, %s)\n",
                path, d->codec_ctx->width, d->codec_ctx->height,
                codec->name, 1.0 / d->default_dur,
                d->hw_pix_fmt == AV_PIX_FMT_VAAPI ? "vaapi" : "cpu");
    }
    return d;

fail:
    decoder_destroy(d);
    return NULL;
}

void decoder_destroy(Decoder *d) {
    if (!d) return;
    sws_freeContext(d->sws_ctx);
    av_frame_free(&d->rgba_frame);
    av_frame_free(&d->sw_frame);
    av_frame_free(&d->frame);
    av_packet_free(&d->pkt);
    avcodec_free_context(&d->codec_ctx);
    avformat_close_input(&d->fmt_ctx);
    free(d);
}

/* Drop references to the last returned frame (and its CPU copy). Must be called after
 * the renderer has consumed the VideoFrame planes. */
void decoder_release_frame(Decoder *d) {
    if (!d) return;
    av_frame_unref(d->frame);
    av_frame_unref(d->sw_frame);
}

/* Seek to the start for looping. Some demuxers (gif, webm without cues) reject a
 * stream-based seek, so retry with avformat_seek_file. Resets all timing state. */
static bool rewind_stream(Decoder *d) {
    if (av_seek_frame(d->fmt_ctx, d->video_stream_idx, 0, AVSEEK_FLAG_BACKWARD) < 0) {
        if (avformat_seek_file(d->fmt_ctx, d->video_stream_idx, INT64_MIN, 0, 0, 0) < 0)
            return false;
    }
    avcodec_flush_buffers(d->codec_ctx);
    d->draining = false;
    d->prev_pts = -1.0;
    d->last_emitted_pts = -1.0;
    return true;
}

/*
 * Choose the YUV->RGB matrix/range the shader should use.
 * Files often leave colorspace "unspecified"; the de-facto convention (used by mpv,
 * browsers, ...) is BT.601 for SD (< 720 lines) and BT.709 for HD and above.
 * "JPEG" range / YUVJ* formats are full range (0..255), everything else is limited
 * (16..235). Getting this wrong shows up as washed-out or crushed contrast.
 */
static ColorMatrix detect_color_matrix(const AVFrame *f) {
    bool full = (f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P);
    bool bt601 = false;
    if (f->colorspace == AVCOL_SPC_BT470BG || f->colorspace == AVCOL_SPC_SMPTE170M)
        bt601 = true;
    else if (f->colorspace == AVCOL_SPC_UNSPECIFIED && f->height < 720)
        bt601 = true;

    if (bt601)
        return full ? CM_BT601_FULL : CM_BT601_LIMITED;
    return full ? CM_BT709_FULL : CM_BT709_LIMITED;
}

/*
 * Pull one decoded frame into d->frame. Returns 1 = got a frame, 0 = EOF (no loop),
 * -1 = error. This is the usual FFmpeg send/receive state machine:
 *
 *   receive_frame -> frame            : done
 *   receive_frame -> EAGAIN           : decoder wants input: read a video packet, send it
 *   no more packets (av_read_frame<0) : send a NULL flush packet, set `draining`
 *   receive_frame -> AVERROR_EOF      : everything drained; rewind if looping
 *
 * loop_guard breaks pathological files that yield no frame right after a rewind
 * (otherwise we would spin forever rewinding).
 */
static int decode_raw_frame(Decoder *d) {
    int loop_guard = 0;

    for (;;) {
        int ret = avcodec_receive_frame(d->codec_ctx, d->frame);
        if (ret == 0)
            return 1;

        if (ret == AVERROR_EOF) {
            if (!d->loop) return 0;
            if (++loop_guard > 2) return -1;
            if (!rewind_stream(d)) return -1;
            continue;
        }
        if (ret != AVERROR(EAGAIN))
            return -1;

        if (d->draining) {
            if (!d->loop) return 0;
            if (++loop_guard > 2) return -1;
            if (!rewind_stream(d)) return -1;
            continue;
        }

        while (true) {
            ret = av_read_frame(d->fmt_ctx, d->pkt);
            if (ret < 0) {
                avcodec_send_packet(d->codec_ctx, NULL);
                d->draining = true;
                break;
            }
            if (d->pkt->stream_index != d->video_stream_idx) {
                av_packet_unref(d->pkt);
                continue;
            }
            ret = avcodec_send_packet(d->codec_ctx, d->pkt);
            av_packet_unref(d->pkt);
            if (ret < 0 && ret != AVERROR(EAGAIN))
                return -1;
            break;
        }
    }
}

int decoder_next_frame(Decoder *d, double min_interval, VideoFrame *out) {
    AVFrame *src = NULL;
    double dur = d->default_dur;

    /* Keep decoding until a frame passes the fps filter (no arbitrary skip limit:
     * with a low fps cap and a high-fps source more than 12 frames may be dropped). */
    for (;;) {
        int r = decode_raw_frame(d);
        if (r <= 0) return r;

        int64_t ts = (d->frame->best_effort_timestamp != AV_NOPTS_VALUE)
                         ? d->frame->best_effort_timestamp
                         : d->frame->pts;
        double pts = (ts != AV_NOPTS_VALUE) ? (double)ts * d->time_base : -1.0;

        double fd = 0.0;
#if LIBAVUTIL_VERSION_MAJOR >= 58
        if (d->frame->duration > 0)
            fd = (double)d->frame->duration * d->time_base;
#else
        if (d->frame->pkt_duration > 0)
            fd = (double)d->frame->pkt_duration * d->time_base;
#endif
        if (fd <= 0.0 && pts >= 0.0 && d->prev_pts >= 0.0 && pts > d->prev_pts)
            fd = pts - d->prev_pts;
        if (fd <= 0.0)
            fd = d->default_dur;

        /* Sanity clamp. GIFs often declare 0-10 ms delays that browsers render as 100 ms
         * (we use 20 ms as a compromise); a 2 s ceiling avoids a stuck wallpaper if a
         * file contains a bogus huge duration. */
        if (fd < 0.008) fd = 0.02;
        if (fd > 2.0)   fd = 2.0;

        d->prev_pts = pts;

        /* fps cap: drop frames that follow the last emitted one too closely. The 0.92
         * factor is tolerance for timestamp jitter, so a 60 fps file (16.67 ms) is not
         * thinned by a 60 fps cap (min_interval 16.67 ms). Frames are decoded before
         * being dropped (inter-frame codecs need that), the saving is in upload+draw. */
        if (min_interval > 0.0 && pts >= 0.0 && d->last_emitted_pts >= 0.0 &&
            pts > d->last_emitted_pts && (pts - d->last_emitted_pts) < min_interval * 0.92) {
            av_frame_unref(d->frame);
            continue;
        }

        if (pts >= 0.0)
            d->last_emitted_pts = pts;
        dur = (min_interval > fd) ? min_interval : fd;
        break;
    }

    /* VA-API: the frame lives in GPU memory; download it (usually NV12). Colour
     * properties are not copied by the transfer, so carry them over by hand. */
    if (d->frame->format == AV_PIX_FMT_VAAPI) {
        av_frame_unref(d->sw_frame);
        if (av_hwframe_transfer_data(d->sw_frame, d->frame, 0) < 0) {
            av_frame_unref(d->frame);
            return -1;
        }
        d->sw_frame->color_range = d->frame->color_range;
        d->sw_frame->colorspace = d->frame->colorspace;
        src = d->sw_frame;
    } else {
        src = d->frame;
    }

    memset(out, 0, sizeof(*out));
    out->width = src->width;
    out->height = src->height;
    out->duration = dur;
    out->color_matrix = detect_color_matrix(src);

    /* Fast paths: 8-bit 4:2:0 planar/semi-planar go straight to the GPU as-is.
     * Everything else (10-bit, 4:2:2/4:4:4, paletted GIF, RGB...) takes the swscale
     * path below, which costs CPU time every frame. For lowest CPU use, re-encode such
     * files to 8-bit yuv420p H.264/HEVC. */
    if (src->format == AV_PIX_FMT_YUV420P || src->format == AV_PIX_FMT_YUVJ420P) {
        out->format = FMT_YUV420P;
        for (int i = 0; i < 3; i++) {
            out->data[i] = src->data[i];
            out->linesize[i] = src->linesize[i];
        }
    } else if (src->format == AV_PIX_FMT_NV12) {
        out->format = FMT_NV12;
        for (int i = 0; i < 2; i++) {
            out->data[i] = src->data[i];
            out->linesize[i] = src->linesize[i];
        }
    } else if (src->format == AV_PIX_FMT_RGBA) {
        out->format = FMT_RGBA;
        out->data[0] = src->data[0];
        out->linesize[0] = src->linesize[0];
    } else {
        if (!d->sws_ctx || d->sws_src_fmt != src->format ||
            d->sws_w != src->width || d->sws_h != src->height) {
            sws_freeContext(d->sws_ctx);
            av_frame_free(&d->rgba_frame);

            d->sws_ctx = sws_getContext(src->width, src->height, (enum AVPixelFormat)src->format,
                                        src->width, src->height, AV_PIX_FMT_RGBA,
                                        SWS_BILINEAR, NULL, NULL, NULL);
            if (!d->sws_ctx) return -1;
            d->sws_cm = (ColorMatrix)-1;

            d->rgba_frame = av_frame_alloc();
            if (!d->rgba_frame) return -1;
            d->rgba_frame->format = AV_PIX_FMT_RGBA;
            d->rgba_frame->width = src->width;
            d->rgba_frame->height = src->height;
            if (av_frame_get_buffer(d->rgba_frame, 32) < 0) return -1;

            d->sws_src_fmt = (enum AVPixelFormat)src->format;
            d->sws_w = src->width;
            d->sws_h = src->height;
        }

        /* swscale assumes BT.601 limited by default -> wrong colors for BT.709 / full range
         * content (typical for 10-bit HEVC/AV1 and anything not 8-bit 4:2:0). */
        const AVPixFmtDescriptor *pd = av_pix_fmt_desc_get((enum AVPixelFormat)src->format);
        if (pd && !(pd->flags & AV_PIX_FMT_FLAG_RGB) && d->sws_cm != out->color_matrix) {
            bool bt601 = (out->color_matrix == CM_BT601_LIMITED || out->color_matrix == CM_BT601_FULL);
            bool full  = (out->color_matrix == CM_BT709_FULL   || out->color_matrix == CM_BT601_FULL);
            sws_setColorspaceDetails(d->sws_ctx,
                                     sws_getCoefficients(bt601 ? SWS_CS_ITU601 : SWS_CS_ITU709),
                                     full ? 1 : 0,
                                     sws_getCoefficients(SWS_CS_DEFAULT), 1,
                                     0, 1 << 16, 1 << 16);
            d->sws_cm = out->color_matrix;
        }

        sws_scale(d->sws_ctx, (const uint8_t *const *)src->data, src->linesize,
                  0, src->height, d->rgba_frame->data, d->rgba_frame->linesize);

        out->format = FMT_RGBA;
        out->data[0] = d->rgba_frame->data[0];
        out->linesize[0] = d->rgba_frame->linesize[0];
    }

    return 1;
}

bool decoder_is_hw(const Decoder *d) {
    return d && d->hw_pix_fmt == AV_PIX_FMT_VAAPI;
}
