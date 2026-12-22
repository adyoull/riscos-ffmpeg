/*
 * libavcodec/reelhwdec.c (h264_reelhw, patches 0033 and 0037) with a
 * stand-in for riscos-reelhwaccel's hwvideo: a decoder that takes QUEUE
 * packets, and has a picture done only every RUN looks (hwvideo_receive).
 *   - wait 1 (as ffmpeg uses it): every picture, AVERROR(EAGAIN) only for
 *     more packets, never after the end of the stream was sent;
 *   - wait 0 (as Reel uses it on the i.MX6): every picture too, no call
 *     staying to wait, AVERROR(EAGAIN) after the end until AVERROR_EOF;
 *   - drop_before with wait 0: the pictures before it given back here, and
 *     hwvideo not told (its catching up waits);
 *   - a decoder that stops: an error after 5 s of looking, but not after
 *     5 s without a look (a paused player).
 *
 *   reelhw_test CLIP   (an H.264 clip)
 */
#include <stdio.h>
#include <string.h>
#include <hwvideo.h>
#include "libavcodec/avcodec.h"
#include "libavcodec/codec_internal.h"
#include "libavformat/avformat.h"
#include "libavutil/opt.h"

extern const FFCodec ff_h264_reelhw_decoder;

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int64_t now_us = 1000000;
int64_t __wrap_av_gettime_relative(void) { return now_us; }

/* ---- hwvideo's stand-in ---- */
#define QUEUE 5
#define RUN   10
struct hwvideo { int unused; };
struct hwvideo_frame { int64_t pts; };
static struct hwvideo dec;
static uint8_t pixels[4096 * 64];
static int64_t queue[QUEUE], drop_given;
static int queued, run_left, eos, stuck, held, looks, width, height;

void hwvideo_config_init(hwvideo_config *c) { memset(c, 0, sizeof *c); }
int hwvideo_open(hwvideo **d, const hwvideo_config *c)
{
    *d = &dec;
    width = c->width; height = c->height;
    queued = eos = held = 0;
    run_left = RUN;
    drop_given = HWVIDEO_NOPTS;
    return HWVIDEO_OK;
}
void hwvideo_close(hwvideo *d) { (void)d; }
const char *hwvideo_open_error(void) { return "?"; }
const char *hwvideo_error(const hwvideo *d) { (void)d; return "?"; }
void hwvideo_get_caps(const hwvideo *d, hwvideo_caps *caps) { (void)d; memset(caps, 0, sizeof *caps); caps->name = "coda"; }
int hwvideo_send(hwvideo *d, const void *data, size_t len, int64_t pts, int64_t dts, unsigned flags)
{
    (void)d; (void)data; (void)len; (void)dts; (void)flags;
    if (queued == QUEUE)
        return HWVIDEO_AGAIN;
    queue[queued++] = pts;
    return HWVIDEO_OK;
}
int hwvideo_send_eos(hwvideo *d) { (void)d; eos = 1; return HWVIDEO_OK; }
int hwvideo_flush(hwvideo *d) { (void)d; queued = eos = 0; return HWVIDEO_OK; }
int hwvideo_skip(hwvideo *d, int mode) { (void)d; (void)mode; return HWVIDEO_OK; }
int hwvideo_drop_before(hwvideo *d, int64_t pts) { (void)d; drop_given = pts; return HWVIDEO_OK; }
int hwvideo_receive(hwvideo *d, hwvideo_frame **out)
{
    (void)d;
    looks++;
    now_us += 1000;
    if (!queued)
        return eos ? HWVIDEO_EOF : HWVIDEO_AGAIN;
    if (stuck || --run_left > 0)
        return HWVIDEO_AGAIN;
    run_left = RUN;
    *out = calloc(1, sizeof **out);
    (*out)->pts = queue[0];
    memmove(queue, queue + 1, --queued * sizeof queue[0]);
    held++;
    return HWVIDEO_OK;
}
void hwvideo_frame_release(hwvideo_frame *f) { held--; free(f); }
void hwvideo_frame_info_get(const hwvideo_frame *f, hwvideo_frame_info *info)
{
    memset(info, 0, sizeof *info);
    info->width = width; info->height = height;
    info->pts = f->pts;
    info->layout = HWVIDEO_LAYOUT_I420;
}
int hwvideo_frame_planes(const hwvideo_frame *f, const uint8_t *planes[3], int strides[3])
{
    (void)f;
    for (int i = 0; i < 3; i++) { planes[i] = pixels; strides[i] = 64; }
    return HWVIDEO_OK;
}
int hwvideo_frame_buffer(const hwvideo_frame *f, hwvideo_buffer *b) { (void)f; (void)b; return HWVIDEO_UNSUPPORTED; }
int hwvideo_frame_to_i420(hwvideo_frame *f, uint8_t *const planes[3], const int strides[3])
{
    (void)f; (void)planes; (void)strides;
    return HWVIDEO_UNSUPPORTED;
}

/* ---- */

static AVCodecContext *open_dec(AVStream *st, int wait)
{
    AVCodecContext *c = avcodec_alloc_context3(&ff_h264_reelhw_decoder.p);
    AVDictionary *o = NULL;
    avcodec_parameters_to_context(c, st->codecpar);
    c->pkt_timebase = st->time_base;
    if (wait >= 0)
        av_dict_set_int(&o, "wait", wait, 0);
    CHECK(avcodec_open2(c, &ff_h264_reelhw_decoder.p, &o) >= 0 && !av_dict_count(o), "open, wait %d", wait);
    av_dict_free(&o);
    return c;
}

typedef struct { int packets, pictures, again_at_end, most_looks, err; int64_t first; } run_t;

/* takes what there is: the last avcodec_receive_frame's result */
static int take(AVCodecContext *c, AVFrame *f, run_t *r)
{
    for (;;) {
        int l0 = looks, ret = avcodec_receive_frame(c, f);
        if (looks - l0 > r->most_looks)
            r->most_looks = looks - l0;
        if (ret < 0)
            return ret;
        if (!r->pictures++)
            r->first = f->pts;
        av_frame_unref(f);
    }
}

static run_t decode_all(AVFormatContext *fc, int vs, int wait, int64_t drop)
{
    run_t r = { 0 };
    AVCodecContext *c = open_dec(fc->streams[vs], wait);
    AVPacket *p = av_packet_alloc();
    AVFrame *f = av_frame_alloc();
    int ret;
    av_seek_frame(fc, vs, 0, AVSEEK_FLAG_BACKWARD);
    if (drop != AV_NOPTS_VALUE)
        av_opt_set_int(c, "drop_before", drop, AV_OPT_SEARCH_CHILDREN);
    while (av_read_frame(fc, p) >= 0) {
        if (p->stream_index == vs) {
            r.packets++;
            while ((ret = avcodec_send_packet(c, p)) == AVERROR(EAGAIN))
                take(c, f, &r);
            CHECK(ret >= 0, "send: %s", av_err2str(ret));
        }
        av_packet_unref(p);
    }
    avcodec_send_packet(c, NULL);
    while ((ret = take(c, f, &r)) == AVERROR(EAGAIN) && r.again_at_end < 100000)
        r.again_at_end++;
    r.err = ret;
    av_frame_free(&f);
    av_packet_free(&p);
    avcodec_free_context(&c);
    return r;
}

/* the decoder stopped: the looks it takes, STEP us apart, until an error (at most MOST) */
static int until_error(AVFormatContext *fc, int vs, int64_t step, int most)
{
    AVCodecContext *c = open_dec(fc->streams[vs], 0);
    AVPacket *p = av_packet_alloc();
    AVFrame *f = av_frame_alloc();
    int n = 0, full = 0;
    av_seek_frame(fc, vs, 0, AVSEEK_FLAG_BACKWARD);
    stuck = 1;
    while (!full && av_read_frame(fc, p) >= 0) {
        if (p->stream_index == vs && avcodec_send_packet(c, p) == AVERROR(EAGAIN))
            full = 1;
        av_packet_unref(p);
    }
    while (n < most && avcodec_receive_frame(c, f) == AVERROR(EAGAIN)) {
        n++;
        now_us += step;
    }
    stuck = 0;
    av_frame_free(&f);
    av_packet_free(&p);
    avcodec_free_context(&c);
    return n;
}

int main(int argc, char **argv)
{
    AVFormatContext *fc = NULL;
    run_t w, n, d;
    int vs, looked;
    int64_t from;
    if (argc < 2 || avformat_open_input(&fc, argv[1], NULL, NULL) < 0 || avformat_find_stream_info(fc, NULL) < 0)
        return 2;
    vs = av_find_best_stream(fc, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    w = decode_all(fc, vs, -1, AV_NOPTS_VALUE);
    printf("  waiting (as by default): %d packets, %d pictures, %d looks in a call at most, EAGAIN %d times at the end\n", w.packets,
           w.pictures, w.most_looks, w.again_at_end);
    CHECK(w.pictures == w.packets && !w.again_at_end && w.err == AVERROR_EOF && !held, "wait 1: %d of %d pictures, %d EAGAIN at the end, %d held",
          w.pictures, w.packets, w.again_at_end, held);
    n = decode_all(fc, vs, 0, AV_NOPTS_VALUE);
    printf("  wait 0: %d pictures, %d looks in a call at most, EAGAIN %d times at the end\n", n.pictures, n.most_looks, n.again_at_end);
    CHECK(n.pictures == n.packets && n.again_at_end > 0 && n.err == AVERROR_EOF && !held && n.most_looks <= 3 && w.most_looks > 5,
          "wait 0: %d of %d pictures, %d EAGAIN at the end, %d looks in a call, %d held", n.pictures, n.packets, n.again_at_end,
          n.most_looks, held);
    from = av_rescale_q(2, (AVRational){ 1, 1 }, fc->streams[vs]->time_base);
    d = decode_all(fc, vs, 0, from);
    printf("  ... from 2 s: %d pictures, the first at %.2f s\n", d.pictures, d.first * av_q2d(fc->streams[vs]->time_base));
    CHECK(d.pictures > 0 && d.pictures < n.pictures && d.first >= from && d.err == AVERROR_EOF && !held && drop_given == HWVIDEO_NOPTS,
          "wait 0, drop_before: %d pictures, the first at %lld (from %lld), %d held, hwvideo %s", d.pictures, (long long)d.first,
          (long long)from, held, drop_given == HWVIDEO_NOPTS ? "not told" : "told");
    decode_all(fc, vs, 1, from);
    CHECK(drop_given == from, "wait 1, drop_before: hwvideo not told");
    looked = until_error(fc, vs, 100000, 200);
    printf("  stopped: an error after %.1f s of looks", looked * 0.1);
    CHECK(looked >= 45 && looked <= 55, "stopped: an error after %d looks 0.1 s apart", looked);
    looked = until_error(fc, vs, 6000000, 20);
    printf("; %s with 6 s between them\n", looked == 20 ? "none" : "one");
    CHECK(looked == 20, "looks 6 s apart: an error after %d", looked);
    avformat_close_input(&fc);
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return !!fails;
}
