/*
 * wlvid snapshot: build a small "palette image" from a video/gif for color-scheme
 * generators (walrs / pywal / matugen ...).
 *
 * Instead of one (possibly black / fade-in) frame it samples N frames spread over the
 * whole clip and tiles them into one PNG (2x2 by default), so the extracted palette
 * represents the entire animation. Works offline: no Wayland, no daemon, and the
 * running daemon's memory is not touched.
 */
#define _GNU_SOURCE
#include "wlvid.h"

#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>

/* ---------- minimal PNG writer (stored deflate blocks, no zlib dependency) ---------- */

static uint32_t crc_table[256];

static void crc_init(void) {
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[n] = c;
    }
}

static uint32_t crc_update(uint32_t crc, const uint8_t *buf, size_t len) {
    uint32_t c = crc;
    for (size_t i = 0; i < len; i++) c = crc_table[(c ^ buf[i]) & 0xFF] ^ (c >> 8);
    return c;
}

static void be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static bool put_chunk(FILE *f, const char *type, const uint8_t *data, uint32_t len) {
    uint8_t hdr[8];
    be32(hdr, len);
    memcpy(hdr + 4, type, 4);
    uint32_t crc = crc_update(0xFFFFFFFFu, (const uint8_t *)type, 4);
    if (len) crc = crc_update(crc, data, len);
    crc ^= 0xFFFFFFFFu;
    uint8_t tail[4];
    be32(tail, crc);
    return fwrite(hdr, 1, 8, f) == 8 && (len == 0 || fwrite(data, 1, len, f) == len) &&
           fwrite(tail, 1, 4, f) == 4;
}

static bool write_png_rgb(const char *path, const uint8_t *rgb, int w, int h) {
    crc_init();
    size_t row = (size_t)w * 3;
    size_t raw_len = (row + 1) * (size_t)h;
    uint8_t *raw = malloc(raw_len);
    if (!raw) return false;
    for (int y = 0; y < h; y++) {
        raw[(size_t)y * (row + 1)] = 0; /* filter: none */
        memcpy(raw + (size_t)y * (row + 1) + 1, rgb + (size_t)y * row, row);
    }

    size_t blocks = (raw_len + 65534) / 65535;
    size_t z_len = 2 + raw_len + blocks * 5 + 4;
    uint8_t *z = malloc(z_len);
    if (!z) { free(raw); return false; }
    size_t o = 0;
    z[o++] = 0x78; z[o++] = 0x01;
    uint32_t a = 1, b = 0;
    for (size_t off = 0; off < raw_len; off += 65535) {
        size_t n = raw_len - off < 65535 ? raw_len - off : 65535;
        z[o++] = (off + n >= raw_len) ? 1 : 0;
        z[o++] = (uint8_t)(n & 0xFF); z[o++] = (uint8_t)(n >> 8);
        z[o++] = (uint8_t)(~n & 0xFF); z[o++] = (uint8_t)((~n >> 8) & 0xFF);
        memcpy(z + o, raw + off, n);
        o += n;
        for (size_t i = 0; i < n; i++) { a = (a + raw[off + i]) % 65521u; b = (b + a) % 65521u; }
    }
    be32(z + o, (b << 16) | a);
    o += 4;
    free(raw);

    char tmp[PATH_MAX + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) { free(z); return false; }
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    uint8_t ihdr[13];
    be32(ihdr, (uint32_t)w); be32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0; /* 8-bit RGB */
    bool ok = fwrite(sig, 1, 8, f) == 8 && put_chunk(f, "IHDR", ihdr, 13) &&
              put_chunk(f, "IDAT", z, (uint32_t)o) && put_chunk(f, "IEND", NULL, 0);
    ok = (fclose(f) == 0) && ok;
    free(z);
    if (ok) ok = rename(tmp, path) == 0; /* atomic: readers never see a half-written file */
    if (!ok) unlink(tmp);
    return ok;
}

/* ---------- frame grabbing ---------- */

static bool grab_frame(AVFormatContext *fmt, AVCodecContext *cc, AVStream *st, double target, AVFrame *out) {
    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc(), *last = av_frame_alloc();
    bool got = false, draining = false;
    int decoded = 0;
    if (!pkt || !fr || !last) goto done;

    while (!got) {
        int r = avcodec_receive_frame(cc, fr);
        if (r == 0) {
            double t = target;
            if (fr->best_effort_timestamp != AV_NOPTS_VALUE) {
                int64_t start = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
                t = (double)(fr->best_effort_timestamp - start) * av_q2d(st->time_base);
            }
            if (t + 0.0005 >= target || ++decoded > 90) {
                av_frame_move_ref(out, fr);
                got = true;
            } else {
                av_frame_unref(last);          /* keep the newest pre-target frame as a fallback */
                av_frame_move_ref(last, fr);
            }
            continue;
        }
        if (r == AVERROR(EAGAIN)) {
            if (draining) break;
            if (av_read_frame(fmt, pkt) < 0) {
                avcodec_send_packet(cc, NULL);
                draining = true;
                continue;
            }
            if (pkt->stream_index == st->index) avcodec_send_packet(cc, pkt);
            av_packet_unref(pkt);
            continue;
        }
        break; /* EOF or error */
    }
    if (!got && last->data[0]) {
        av_frame_move_ref(out, last);
        got = true;
    }
done:
    av_packet_free(&pkt);
    av_frame_free(&fr);
    av_frame_free(&last);
    return got;
}

static bool blit_tile(const AVFrame *f, uint8_t *mosaic, int mosaic_w, int tx, int ty, int tw, int th) {
    struct SwsContext *sws = sws_getContext(f->width, f->height, (enum AVPixelFormat)f->format,
                                            tw, th, AV_PIX_FMT_RGB24, SWS_AREA, NULL, NULL, NULL);
    if (!sws) return false;

    const AVPixFmtDescriptor *pd = av_pix_fmt_desc_get((enum AVPixelFormat)f->format);
    if (pd && !(pd->flags & AV_PIX_FMT_FLAG_RGB)) {
        bool bt601 = f->colorspace == AVCOL_SPC_SMPTE170M || f->colorspace == AVCOL_SPC_BT470BG ||
                     (f->colorspace == AVCOL_SPC_UNSPECIFIED && f->height < 720);
        bool full = f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P ||
                    f->format == AV_PIX_FMT_YUVJ422P || f->format == AV_PIX_FMT_YUVJ444P;
        sws_setColorspaceDetails(sws, sws_getCoefficients(bt601 ? SWS_CS_ITU601 : SWS_CS_ITU709),
                                 full ? 1 : 0, sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
    }
    uint8_t *dst[4] = { mosaic + ((size_t)ty * (size_t)mosaic_w + (size_t)tx) * 3, NULL, NULL, NULL };
    int dst_stride[4] = { mosaic_w * 3, 0, 0, 0 };
    sws_scale(sws, (const uint8_t *const *)f->data, f->linesize, 0, f->height, dst, dst_stride);
    sws_freeContext(sws);
    return true;
}

static void copy_tile(uint8_t *mosaic, int mosaic_w, int sx, int sy, int dx, int dy, int tw, int th) {
    for (int y = 0; y < th; y++)
        memcpy(mosaic + ((size_t)(dy + y) * (size_t)mosaic_w + (size_t)dx) * 3,
               mosaic + ((size_t)(sy + y) * (size_t)mosaic_w + (size_t)sx) * 3, (size_t)tw * 3);
}

static void snap_usage(void) {
    fprintf(stderr,
        "Usage: wlvid snapshot [OPTIONS] <video_or_gif> <output.png>\n\n"
        "Builds a palette image (tiled frames sampled across the clip) for walrs/pywal.\n"
        "  -n, --frames <N>   Frames to sample, rounded up to a full grid (default 4 = 2x2)\n"
        "  -w, --width <PX>   Width of each tile (default 320)\n"
        "  -h, --help\n");
}

int snapshot_main(int argc, char **argv) {
    int frames = 4, tile_w = 320;
    static const struct option lo[] = {
        {"frames", required_argument, 0, 'n'}, {"width", required_argument, 0, 'w'},
        {"help", no_argument, 0, 'h'}, {0, 0, 0, 0}
    };
    int c;
    optind = 1;
    while ((c = getopt_long(argc, argv, "n:w:h", lo, NULL)) != -1) {
        switch (c) {
        case 'n': frames = atoi(optarg); break;
        case 'w': tile_w = atoi(optarg); break;
        default:  snap_usage(); return c == 'h' ? 0 : 1;
        }
    }
    if (argc - optind != 2 || frames < 1 || frames > 36 || tile_w < 16 || tile_w > 1920) {
        snap_usage();
        return 1;
    }
    const char *in = argv[optind], *out_path = argv[optind + 1];

    int cols = 1;
    while (cols * cols < frames) cols++;
    int rows = (frames + cols - 1) / cols;
    frames = cols * rows;

    av_log_set_level(AV_LOG_ERROR);
    AVFormatContext *fmt = NULL;
    AVCodecContext *cc = NULL;
    uint8_t *mosaic = NULL;
    AVFrame *fr = NULL;
    int rc = 1;

    if (avformat_open_input(&fmt, in, NULL, NULL) < 0 || avformat_find_stream_info(fmt, NULL) < 0) {
        fprintf(stderr, "wlvid snapshot: cannot open %s\n", in);
        goto end;
    }
    const AVCodec *codec = NULL;
    int vi = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    if (vi < 0 || !codec) { fprintf(stderr, "wlvid snapshot: no video stream in %s\n", in); goto end; }
    for (unsigned i = 0; i < fmt->nb_streams; i++)
        if ((int)i != vi) fmt->streams[i]->discard = AVDISCARD_ALL;
    AVStream *st = fmt->streams[vi];

    cc = avcodec_alloc_context3(codec);
    if (!cc || avcodec_parameters_to_context(cc, st->codecpar) < 0) goto end;
    cc->pkt_timebase = st->time_base;
    cc->thread_count = 4;
    if (avcodec_open2(cc, codec, NULL) < 0) { fprintf(stderr, "wlvid snapshot: cannot open decoder\n"); goto end; }

    int vw = st->codecpar->width, vh = st->codecpar->height;
    if (vw <= 0 || vh <= 0) goto end;
    int tile_h = (int)((double)tile_w * vh / vw + 0.5);
    if (tile_h < 2) tile_h = 2;
    int mw = tile_w * cols, mh = tile_h * rows;
    mosaic = calloc((size_t)mw * (size_t)mh, 3);
    fr = av_frame_alloc();
    if (!mosaic || !fr) goto end;

    double duration = fmt->duration > 0 ? (double)fmt->duration / AV_TIME_BASE : 0.0;
    bool seekable = duration > 0.0;
    int filled = 0;

    for (int i = 0; i < frames; i++) {
        int tx = (i % cols) * tile_w, ty = (i / cols) * tile_h;
        /* centers of equal slices: 12.5/37.5/62.5/87.5 % for 4 frames (skips black intro/outro) */
        double target = seekable ? duration * ((double)i + 0.5) / frames : 0.0;

        bool ok = false;
        if (seekable && i > 0 &&
            av_seek_frame(fmt, -1, (int64_t)(target * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD) >= 0) {
            avcodec_flush_buffers(cc);
            av_frame_unref(fr);
            ok = grab_frame(fmt, cc, st, target, fr);
        } else if (i == 0) {
            if (seekable && target > 0.0 &&
                av_seek_frame(fmt, -1, (int64_t)(target * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD) >= 0)
                avcodec_flush_buffers(cc);
            av_frame_unref(fr);
            ok = grab_frame(fmt, cc, st, seekable ? target : 0.0, fr);
        }
        if (ok && blit_tile(fr, mosaic, mw, tx, ty, tile_w, tile_h)) {
            filled++;
            av_frame_unref(fr);
        } else if (filled > 0) {
            /* cannot seek (short gif, broken index): repeat the first tile instead of leaving black */
            copy_tile(mosaic, mw, 0, 0, tx, ty, tile_w, tile_h);
        } else if (i == frames - 1) {
            fprintf(stderr, "wlvid snapshot: could not decode any frame from %s\n", in);
            goto end;
        }
    }

    if (!write_png_rgb(out_path, mosaic, mw, mh)) {
        fprintf(stderr, "wlvid snapshot: cannot write %s: %s\n", out_path, strerror(errno));
        goto end;
    }
    rc = 0;
end:
    free(mosaic);
    av_frame_free(&fr);
    avcodec_free_context(&cc);
    avformat_close_input(&fmt);
    return rc;
}
