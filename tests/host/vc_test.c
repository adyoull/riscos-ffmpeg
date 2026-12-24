/*
 * reelcore with the Pi's VideoCore decoder (h264_vchiq, patch 0021). The
 * host's FFmpeg has no VCHIQ, so a stand-in plays its part: asked for by
 * name, "h264_vchiq" is FFmpeg's own h264 decoder, and the calls on the
 * context opened that way are wrapped to behave as h264_vchiq does:
 *   - its input fills: every packet is refused once (EAGAIN) before it's
 *     taken, as avcodec_send_packet does while the VideoCore is busy; not a
 *     picture may be lost;
 *   - it refuses the stream at open (AVERROR(ENOSYS), as for High 10 or
 *     1080p with gpu_mem 64): reelcore uses h264 on the ARM;
 *   - REELCORE_NO_VIDEOCORE: it isn't even asked for;
 *   - it gives its pictures in bursts of 16 (the real one holds them while
 *     its input is full, then hands over many at once), refusing packets
 *     while it does: reelcore keeps the packet and leaves pictures in the
 *     decoder rather than push any out of its queue (a picture lost there
 *     was the stutter seen on the Pi: the picture jumping ahead);
 *   - drop_before (patch 0022): pictures before it are given back without
 *     being copied; reelcore sets it when it's behind (a slow machine: each
 *     picture shown takes longer than its time) and on the way to a seek's
 *     picture, and never otherwise;
 *   - it fails part way (AVERROR_EXTERNAL from receive_frame, as when the
 *     VideoCore stops answering): reelcore goes on with h264 on the ARM,
 *     from where it was, to the end;
 *   - h264_reelhw (patch 0033, any machine's hardware decoder) is asked
 *     for first: taken when it opens (h264_vchiq not asked), h264_vchiq
 *     when it refuses; on the ARMX6's VPU (hwvideo's coda, a stand-in
 *     probe) its frames are copied out (zero_copy 0), on a Pi not; and
 *     reelcore_poll_decoder between pictures (as Reel calls it) queues
 *     the pictures the VPU has finished; behind, the VPU is told to skip
 *     non-reference pictures (skip_frame NONREF);
 *   - the VPU isn't waited for (patch 0037's wait 0, vpu_run here): every
 *     picture shown and the end reached with AVERROR(EAGAIN) meaning "not
 *     yet", some sleep between pictures, and a step waited for. (Absent from the host's FFmpeg otherwise, as from a
 *     build without hwvideo.)
 * Media info says which decoder it is, and so do the stats (Reel's
 * picture panel and Media info's Decoded row).
 *
 *   vc_test CLIP   (an H.264 clip)
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "reelcore.h"
#include "fake_sdl_gl.h"
#include "libavcodec/avcodec.h"
#include "libavutil/opt.h"
#ifdef REELCORE_HEVCDEC
#include <hwhevcdec.h>
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int out_buffers = -1;                 /* asked of h264_vchiq (zero-copy: devkit 0.2.1) */
static int asked, pending, refuse_open, refuse_send, fail_after = -1, refused, vc_frames, failed;
static int refuse_many, refused_n;     /* each packet refused this many times running, nothing given meanwhile */
static int asked_hb, output_8bit = -1, fail_err = AVERROR_EXTERNAL;   /* hevc_hwdec's stand-in */
static int prealloc_frames = -1;             /* ... and its prealloc_frames (devkit 0.2.28) */
static int spare_frames = -1;                /* hevc_hwdec's spare_frames, as asked (devkit 0.2.15) */
/* the failure given back by send_packet rather than receive_frame: FFmpeg 5.1
   runs a receive_frame decoder (h264_vchiq, hevc_hwdec) inside send_packet,
   so that's where a real one's error comes back first */
static int fail_in_send;
/* h264_reelhw's stand-in: 0 absent, 1 present, 2 present but refusing at open */
static int reelhw_mode, asked_rhw, pending_refuse;
static int zero_copy = -1;                   /* h264_reelhw's zero_copy, as asked (-1 not) */
static int poll_after_picture;               /* reelcore_poll_decoder after each new picture, as Reel does */
static int poll_gained;                      /* ... pictures it queued */
/* the VPU's way (hwvideo's coda): a picture finished is handed out only by
   a later call (the call that finds it done); this one starts the next */
static int vpu_async;
static AVFrame *vpu_held;
/* ... with a time for each run (fake seconds; 0: none), a queue of
   VPU_QUEUE packets, and AVERROR(EAGAIN) until a run is done, at the end of
   the stream too: patch 0037's wait 0 (1: the time passes in the call) */
#define VPU_QUEUE 8
static double vpu_run, vpu_ready;
static int vpu_in, vpu_wait_opt = -1;
/* ... going on by itself (HWVideoIPU 0.03's interrupt): each picture is done
   vpu_run after the one before, or after its packet came, whether the
   program looked or not; so one look can find several done */
static int vpu_irq, vpu_sent, vpu_handed;
static double vpu_done[1024];
static int vpu_low;                          /* the fewest it held with reelcore's queue full, from 1 s on */
#ifdef REELCORE_HWVIDEO
/* hwvideo's probe, for the backend h264_reelhw would use: this one */
#include <hwvideo.h>
static const char *fake_backend;             /* "vcdec", "coda", or NULL: none */
static int fake_rgb;                         /* ... with HWVIDEO_FEAT_RGB (the ARMX6's IPU2) */
void hwvideo_config_init(hwvideo_config *c) { memset(c, 0, sizeof *c); }
int hwvideo_probe(const hwvideo_config *c, hwvideo_caps *caps)
{
    (void)c;
    memset(caps, 0, sizeof *caps);
    caps->name = fake_backend;
    caps->features = fake_rgb ? HWVIDEO_FEAT_RGB : 0;
    return fake_backend ? HWVIDEO_OK : HWVIDEO_UNSUPPORTED;
}
void hwvideo_close_all(void) { }
static const char *fake_open_error = "";
const char *hwvideo_open_error(void) { return fake_open_error; }
/* hwvideo 0.13's hwvideo_frame_show (the ARMX6): a stand-in "screen"
   (fake_screen, fake_screen_pitch bytes a row) whose rectangle it's given
   is written with 0x77 bytes once on the screen, after rgb_polls_left
   looks; refused when rgb_fail; shown by fake_way */
static int rgb_started, rgb_w, rgb_h, rgb_waits, rgb_polls_left, rgb_fail, rgb_finds, rgb_scaled_w, rgb_scaled_h;
static unsigned rgb_how;
static uint8_t *fake_screen, *rgb_dest, *rgb_dest_seen;   /* (the last show's top left, for the checks) */
static int fake_screen_pitch, fake_way = HWVIDEO_SHOW_GPU;
static int rgb_frame_token;
hwvideo_frame *hwvideo_frame_find(const void *plane0)
{
    rgb_finds++;
    return plane0 ? (hwvideo_frame *)&rgb_frame_token : NULL;
}
int hwvideo_frame_show(hwvideo_frame *f, const hwvideo_rect *rects, int n, int scaled_w, int scaled_h, unsigned flags)
{
    if (f != (hwvideo_frame *)&rgb_frame_token || n != 1 || !fake_screen)
        return HWVIDEO_EINVAL;
    if (rgb_fail)
        return HWVIDEO_UNSUPPORTED;
    rgb_started++;
    rgb_dest = rgb_dest_seen = fake_screen + (size_t)rects[0].y * fake_screen_pitch + (size_t)rects[0].x * 4;
    rgb_w = rects[0].w; rgb_h = rects[0].h; rgb_how = flags;
    rgb_scaled_w = scaled_w; rgb_scaled_h = scaled_h;
    rgb_polls_left = 2;
    return HWVIDEO_OK;
}
int hwvideo_show_done(hwvideo_frame *f)
{
    if (f != (hwvideo_frame *)&rgb_frame_token || !rgb_dest)
        return 1;
    if (rgb_polls_left-- > 0)
        return 0;
    for (int y = 0; y < rgb_h; y++)
        memset(rgb_dest + (size_t)y * fake_screen_pitch, 0x77, (size_t)rgb_w * 4);
    rgb_dest = NULL;
    return 1;
}
int hwvideo_show_wait(hwvideo_frame *f, int cs)
{
    (void)cs;
    rgb_waits++;
    rgb_polls_left = 0;
    return hwvideo_show_done(f);
}
int hwvideo_show_way(void) { return fake_way; }
const char *hwvideo_show_way_name(int way) { return way == HWVIDEO_SHOW_GPU ? "gpu" : way == HWVIDEO_SHOW_IPU2 ? "ipu2" : "cpu"; }
const char *hwvideo_show_why(void) { return rgb_fail ? "stand-in refusing" : ""; }
void hwvideo_rgb_stop(void) { rgb_dest = NULL; }        /* (at reelcore_hw_close_all: IPU2 stopped) */
/* (0.8) HWVideoIPU's word: here, set when the stand-in's conversion is done */
static uint32_t rgb_word;
static int rgb_module = 1;
volatile const uint32_t *hwvideo_rgb_pollword(void) { return rgb_module ? &rgb_word : NULL; }
/* (0.9) a frame's whole block: here "the block" is all of memory from 0
   (so the offsets are the planes' addresses), with the id the test sets */
static unsigned fake_buf_id = 7;
static int fake_buf_fail, fake_buf_layout = HWVIDEO_LAYOUT_I420;
int hwvideo_frame_buffer(const hwvideo_frame *f, hwvideo_buffer *b)
{
    if (fake_buf_fail || f != (const hwvideo_frame *)&rgb_frame_token)
        return HWVIDEO_UNSUPPORTED;
    memset(b, 0, sizeof(*b));
    b->base = NULL;
    b->size = 0xFFFFF000u;
    b->id = fake_buf_id;
    b->layout = fake_buf_layout;
    return HWVIDEO_OK;
}
#endif
static int output_hw = -1, vc_is_hevc, hw_live, to_i420_calls, to_half_calls, half_refused;
static long conv_px, drawn_px;          /* output pixels the block converted; pixels drawn */
static long cached_px;                  /* ... of them converted elsewhere than the caller's planes (cached memory) */
static const uint8_t *draw_lo, *draw_hi;   /* the caller's planes */
static int conv_x_off;                  /* conversions not starting on one of the block's 128-pixel columns */

#ifdef REELCORE_HEVCDEC
/* hevc_hwdec's output_hw (devkit 0.2.8): its frames are AV_PIX_FMT_HEVCDEC
   with data[3] a hevcdec_frame, converted by the caller when shown. Here
   that frame holds FFmpeg's own decoded picture, and the conversions copy
   from it (1:1) or take its 2x2 rounded means (halved). */
struct hevcdec_frame { AVFrame *soft; double ready_at; int prepared, converting; };
/* the block's latency (devkit 0.2.10): a picture handed out is decoded this
   long after (fake time); converting it sooner waits until then */
static double hb_latency;
/* and the time each picture takes the block, one after another (its
   throughput: about 16 ms at 4K 10-bit), 0 for none */
static double hb_serial, hb_last_ready;
static int conv_waited;
static void conv_wait(const hevcdec_frame *f)
{
    if (fake_time < f->ready_at) {
        conv_waited++;
        fake_time = f->ready_at;
    }
}
static int frame_waits;                       /* hevcdec_frame_wait */
int hevcdec_frame_done(hevcdec *d, const hevcdec_frame *f)
{
    (void)d;
    return fake_time >= f->ready_at;
}
int hevcdec_frame_wait(hevcdec *d, hevcdec_frame *f)
{
    (void)d;
    frame_waits++;
    conv_wait(f);
    return HEVCDEC_OK;
}
void hevcdec_get_stats(const hevcdec *d, hevcdec_stats *s)
{
    (void)d;
    memset(s, 0, sizeof(*s));
    s->convert_waits = conv_waited;
}

static int freed_converting;               /* a frame given back while a worker converted it */
static void hf_free(void *opaque, uint8_t *data)
{
    struct hevcdec_frame *h = opaque;
    (void)data;
    if (h->converting)
        freed_converting++;
    av_frame_free(&h->soft);
    av_free(h);
    hw_live--;
}

static void to_hw(AVFrame *f)
{
    struct hevcdec_frame *h = av_mallocz(sizeof *h);
    h->soft = av_frame_alloc();
    av_frame_move_ref(h->soft, f);
    av_frame_copy_props(f, h->soft);
    f->format = AV_PIX_FMT_HEVCDEC;
    f->width = h->soft->width;
    f->height = h->soft->height;
    f->buf[0] = av_buffer_create((uint8_t *)h, sizeof *h, hf_free, h, 0);
    f->data[3] = (uint8_t *)h;
    h->ready_at = fake_time + hb_latency;
    if (hb_serial > 0) {
        if (hb_last_ready < fake_time) hb_last_ready = fake_time;
        h->ready_at = hb_last_ready += hb_serial;
    }
    hw_live++;
}

/* hevcdec_close_all (devkit 0.2.16): counted, for reelcore_hw_close_all */
static int hb_closed_all;
void hevcdec_close_all(void)
{
    hb_closed_all++;
}

hevcdec *hevcdec_frame_decoder(const hevcdec_frame *f)
{
    return f ? (hevcdec *)1 : NULL;
}

int hevcdec_frame_to_i420(hevcdec *d, const hevcdec_frame *f, uint8_t *const planes[3], const int strides[3], int x,
                          int y, int w, int h)
{
    const AVFrame *s = f->soft;
    (void)d;
    conv_wait(f);
    fake_time += 1e-6;                       /* (a conversion takes a moment: the log's timings) */
    to_i420_calls++;
    conv_px += (long)w * h;
    if (planes[0] < draw_lo || planes[0] >= draw_hi) cached_px += (long)w * h;
    conv_x_off += x % 128 != 0;              /* (not on the block's 128-pixel columns) */
    for (int p = 0; p < 3; p++) {
        int pw = p ? (w + 1) / 2 : w, ph = p ? (h + 1) / 2 : h, px = p ? x / 2 : x, py = p ? y / 2 : y;
        for (int r = 0; r < ph; r++)
            memcpy(planes[p] + (size_t)r * strides[p], s->data[p] + (size_t)(py + r) * s->linesize[p] + px, pw);
    }
    return HEVCDEC_OK;
}

int hevcdec_frame_to_i420_half(hevcdec *d, const hevcdec_frame *f, uint8_t *const planes[3], const int strides[3], int x,
                               int y, int w, int h)
{
    const AVFrame *s = f->soft;
    (void)d;
    conv_wait(f);
    fake_time += 1e-6;
    to_half_calls++;
    conv_px += (long)w * h;
    if (planes[0] < draw_lo || planes[0] >= draw_hi) cached_px += (long)w * h;
    conv_x_off += x % 128 != 0;
    if ((x & 3) || (y & 1) || x + 2 * w > s->width || y + 2 * h > s->height)
        return half_refused++, HEVCDEC_UNSUPPORTED;
    for (int p = 0; p < 3; p++) {
        int pw = p ? (w + 1) / 2 : w, ph = p ? (h + 1) / 2 : h, px = p ? x / 2 : x, py = p ? y / 2 : y;
        for (int r = 0; r < ph; r++) {
            const uint8_t *a = s->data[p] + (size_t)(py + 2 * r) * s->linesize[p] + px, *b = a + s->linesize[p];
            for (int c = 0; c < pw; c++)
                planes[p][(size_t)r * strides[p] + c] = (a[2 * c] + a[2 * c + 1] + b[2 * c] + b[2 * c + 1] + 2) >> 2;
        }
    }
    return HEVCDEC_OK;
}
/* devkit 0.2.26: prepared on the decoder's thread, then converted on any
   thread (the _only calls). Counted: which thread converted (not this
   main one: a worker), conversions of frames not prepared, and frames
   given back while converted. */
#include <pthread.h>
#include <unistd.h>
static pthread_t main_thread;
static int prepare_calls, only_calls, only_half_calls, only_on_main, only_unprepared;
static int only_delay_us;                     /* each conversion takes this long (real time), to overlap */
static int only_now, only_most;               /* conversions at once now, and the most seen */
int hevcdec_frame_prepare(hevcdec *d, const hevcdec_frame *f)
{
    (void)d;
    prepare_calls++;
    if (fake_time < f->ready_at)
        return 0;                            /* the block still at it */
    ((struct hevcdec_frame *)f)->prepared = 1;
    return 1;
}
static int only_conv(const hevcdec_frame *cf, uint8_t *const planes[3], const int strides[3], int x, int y, int w,
                     int h, int half)
{
    struct hevcdec_frame *f = (struct hevcdec_frame *)cf;
    const AVFrame *s = f->soft;
    if (!f->prepared)
        return only_unprepared++, HEVCDEC_ERROR;
    if (pthread_equal(pthread_self(), main_thread))
        only_on_main++;
    {
        int now = __atomic_add_fetch(&only_now, 1, __ATOMIC_SEQ_CST), most;
        while ((most = __atomic_load_n(&only_most, __ATOMIC_SEQ_CST)) < now &&
               !__atomic_compare_exchange_n(&only_most, &most, now, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            ;
    }
    if (only_delay_us)
        usleep(only_delay_us);
    f->converting = 1;
    for (int p = 0; p < 3; p++) {
        int pw = p ? (w + 1) / 2 : w, ph = p ? (h + 1) / 2 : h, px = p ? x / 2 : x, py = p ? y / 2 : y;
        for (int r = 0; r < ph; r++) {
            if (!half) {
                memcpy(planes[p] + (size_t)r * strides[p], s->data[p] + (size_t)(py + r) * s->linesize[p] + px, pw);
                continue;
            }
            const uint8_t *a = s->data[p] + (size_t)(py + 2 * r) * s->linesize[p] + px, *b = a + s->linesize[p];
            for (int c = 0; c < pw; c++)
                planes[p][(size_t)r * strides[p] + c] = (a[2 * c] + a[2 * c + 1] + b[2 * c] + b[2 * c + 1] + 2) >> 2;
        }
    }
    f->converting = 0;
    __atomic_sub_fetch(&only_now, 1, __ATOMIC_SEQ_CST);
    return HEVCDEC_OK;
}
int hevcdec_frame_to_i420_only(const hevcdec_frame *f, uint8_t *const planes[3], const int strides[3], int x, int y,
                               int w, int h)
{
    __atomic_add_fetch(&only_calls, 1, __ATOMIC_SEQ_CST);
    return only_conv(f, planes, strides, x, y, w, h, 0);
}
int hevcdec_frame_to_i420_half_only(const hevcdec_frame *f, uint8_t *const planes[3], const int strides[3], int x,
                                    int y, int w, int h)
{
    __atomic_add_fetch(&only_half_calls, 1, __ATOMIC_SEQ_CST);
    if ((x & 3) || (y & 1) || x + 2 * w > f->soft->width || y + 2 * h > f->soft->height)
        return HEVCDEC_UNSUPPORTED;
    return only_conv(f, planes, strides, x, y, w, h, 1);
}
#endif
static AVCodecContext *vc_ctx;
#define BURST 16
static int burst, releasing, stash_n, stash_max;
static AVFrame *stash[64];
static int64_t drop_before = INT64_MIN;
static int vc_dropped, drop_sets;
/* the picture (counted from 1) given out two pictures late: the log's "out of order" */
static int bump_at = -1;
/* the block only just keeping up: a picture out every hb_period (fake time)
   at most, dropped ones too (it decodes every picture), the caller waiting
   for it meanwhile; 0: as fast as asked */
static double hb_period, hb_next;

int __real_av_opt_set_int(void *obj, const char *name, int64_t val, int flags);
int __wrap_av_opt_set_int(void *obj, const char *name, int64_t val, int flags)
{
    if (obj && obj == vc_ctx && !strcmp(name, "drop_before")) {
        drop_before = val;                   /* (h264_vchiq's option; the stand-in has none) */
        drop_sets++;
        return 0;
    }
    if (obj && obj == vc_ctx && !strcmp(name, "wait")) {
        vpu_wait_opt = val;
        return 0;
    }
    return __real_av_opt_set_int(obj, name, val, flags);
}

/* h264_vchiq's drop_before: an earlier picture given back uncopied */
static int dropping(const AVFrame *f)
{
    if (drop_before != INT64_MIN && f->pts != AV_NOPTS_VALUE && f->pts < drop_before) {
        vc_dropped++;
        return 1;
    }
    return 0;
}

static void stash_clear(void)
{
    while (stash_n)
        av_frame_free(&stash[--stash_n]);
    releasing = 0;
    vpu_in = vpu_sent = vpu_handed = 0;
    vpu_ready = 0;
}

const AVCodec *__real_avcodec_find_decoder_by_name(const char *name);
const AVCodec *__wrap_avcodec_find_decoder_by_name(const char *name)
{
    if (!strcmp(name, "h264_reelhw") && reelhw_mode) {
        asked_rhw++;
        pending = 1;                         /* plays h264_vchiq's part */
        pending_refuse = reelhw_mode == 2;
        return avcodec_find_decoder(AV_CODEC_ID_H264);
    }
    if (!strcmp(name, "h264_vchiq")) {
        asked++;
        pending = 1;                         /* the next avcodec_open2 is "h264_vchiq" */
        return avcodec_find_decoder(AV_CODEC_ID_H264);
    }
    if (!strcmp(name, "hevc_hwdec")) {       /* the Pi 4's HEVC block: FFmpeg's hevc plays its part too */
        asked_hb++;
        pending = 2;
        return avcodec_find_decoder(AV_CODEC_ID_HEVC);
    }
    return __real_avcodec_find_decoder_by_name(name);
}

int __real_avcodec_open2(AVCodecContext *c, const AVCodec *codec, AVDictionary **o);
/* REELCORE_ASYNC with a file: the hardware decoder's open (its frames
   made: 2-3 s at 4K on the Pi) slowed by OPEN_DELAY_US of real time, and
   the thread it ran on */
#include <pthread.h>
#include <time.h>
static pthread_t test_main, open_on;
static int open_delay_us, opens_seen;

static double real_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int __wrap_avcodec_open2(AVCodecContext *c, const AVCodec *codec, AVDictionary **o)
{
    if (pending) {
        open_on = pthread_self();
        opens_seen++;
        if (open_delay_us)
            usleep(open_delay_us);
        AVDictionaryEntry *e = o && *o ? av_dict_get(*o, "out_buffers", NULL, 0) : NULL;
        AVDictionaryEntry *e8 = o && *o ? av_dict_get(*o, "output_8bit", NULL, 0) : NULL;
        AVDictionaryEntry *eh = o && *o ? av_dict_get(*o, "output_hw", NULL, 0) : NULL;
        out_buffers = e ? atoi(e->value) : -1;
        {
            AVDictionaryEntry *ez = o && *o ? av_dict_get(*o, "zero_copy", NULL, 0) : NULL;
            zero_copy = ez ? atoi(ez->value) : -1;
            ez = o && *o ? av_dict_get(*o, "wait", NULL, 0) : NULL;
            vpu_wait_opt = ez ? atoi(ez->value) : -1;
        }
        output_8bit = e8 ? atoi(e8->value) : -1;
        output_hw = eh ? atoi(eh->value) : -1;
        {
            AVDictionaryEntry *es = o && *o ? av_dict_get(*o, "spare_frames", NULL, 0) : NULL;
            spare_frames = es ? atoi(es->value) : -1;
            es = o && *o ? av_dict_get(*o, "prealloc_frames", NULL, 0) : NULL;
            prealloc_frames = es ? atoi(es->value) : -1;
        }
        vc_is_hevc = pending == 2;
        pending = 0;
        if (pending_refuse) {
            pending_refuse = 0;
            return AVERROR(ENOSYS);
        }
        if (refuse_open)
            return AVERROR(ENOSYS);
        vc_ctx = c;
    }
    return __real_avcodec_open2(c, codec, o);
}

int __real_avcodec_send_packet(AVCodecContext *c, const AVPacket *p);
/* the ARM decoder told it's skipping non-reference pictures when the
   stats say so (after a fall back from the block: reelcore had hb_skip's
   "skipping" left over, and the ARM decoder never skipped) */
static ReelCore *play_v;
static int skip_checks, skip_wrong;
int __wrap_avcodec_send_packet(AVCodecContext *c, const AVPacket *p)
{
    if (play_v && c != vc_ctx && p && c->codec_type == AVMEDIA_TYPE_VIDEO) {
        ReelCoreStats st;
        reelcore_stats(play_v, &st);
        skip_checks++;
        if (st.skip_level >= 1 && c->skip_frame < AVDISCARD_NONREF)
            skip_wrong++;
    }
    if (c == vc_ctx && failed && fail_in_send)
        return fail_err;
    if (c == vc_ctx && burst && releasing)
        return AVERROR(EAGAIN);              /* its input full while it hands pictures over */
    if (c == vc_ctx && p && vpu_run > 0) {
        int sent;
        if (vpu_in >= VPU_QUEUE)
            return AVERROR(EAGAIN);
        sent = __real_avcodec_send_packet(c, p);
        vpu_in += sent >= 0;
        if (sent >= 0 && vpu_sent < 1024) {
            double from = vpu_sent ? vpu_done[vpu_sent - 1] : 0;
            vpu_done[vpu_sent++] = (from > fake_time ? from : fake_time) + vpu_run;
        }
        return sent;
    }
    if (c == vc_ctx && p && refuse_many) {
        if (++refused_n <= refuse_many)
            return AVERROR(EAGAIN);          /* (more than reelcore's 16 tries in one go) */
        refused_n = 0;
    }
    if (c == vc_ctx && p && refuse_send) {
        if (!refused) { refused = 1; return AVERROR(EAGAIN); }   /* full: the same packet again later */
        refused = 0;
    }
    return __real_avcodec_send_packet(c, p);
}

int __real_avcodec_receive_frame(AVCodecContext *c, AVFrame *f);
int __wrap_avcodec_receive_frame(AVCodecContext *c, AVFrame *f)
{
    int r;
    if (c == vc_ctx && failed)
        return fail_in_send ? AVERROR(EAGAIN) : fail_err;
    if (c == vc_ctx && vpu_async) {
        if (vpu_held) {
            av_frame_move_ref(f, vpu_held);
            av_frame_free(&vpu_held);
            return 0;
        }
        vpu_held = av_frame_alloc();
        r = __real_avcodec_receive_frame(c, vpu_held);
        if (r < 0)
            av_frame_free(&vpu_held);
        return r < 0 ? r : AVERROR(EAGAIN);  /* (started: done by the next call) */
    }
    if (c == vc_ctx && vpu_run > 0) {
        for (;;) {
            AVFrame *t = av_frame_alloc();
            r = __real_avcodec_receive_frame(c, t);
            if (r < 0) {
                av_frame_free(&t);
                break;
            }
            stash[stash_n++] = t;
        }
        if (!stash_n) {
            vpu_in = 0;                      /* (all run, some skipped: room again) */
            return r;
        }
        if (vpu_wait_opt && fake_time < vpu_ready)
            fake_time = vpu_ready;
        if (vpu_irq ? vpu_handed >= vpu_sent || fake_time < vpu_done[vpu_handed] : fake_time < vpu_ready)
            return AVERROR(EAGAIN);
        vpu_handed++;
        av_frame_move_ref(f, stash[0]);
        av_frame_free(&stash[0]);
        memmove(stash, stash + 1, --stash_n * sizeof stash[0]);
        vpu_in--;
        vpu_ready = fake_time + vpu_run;     /* (the next run) */
        return 0;
    }
    if (c == vc_ctx && burst) {
        for (;;) {
            if (releasing && stash_n) {
                av_frame_move_ref(f, stash[0]);
                av_frame_free(&stash[0]);
                memmove(stash, stash + 1, --stash_n * sizeof stash[0]);
                if (dropping(f)) {
                    av_frame_unref(f);
                    continue;
                }
                return 0;
            }
            releasing = 0;
            AVFrame *t = av_frame_alloc();
            r = __real_avcodec_receive_frame(c, t);
            if (r >= 0) {
                stash[stash_n++] = t;
                if (stash_n > stash_max) stash_max = stash_n;
                if (stash_n >= BURST) releasing = 1;
                continue;
            }
            av_frame_free(&t);
            if (r == AVERROR_EOF && stash_n) { releasing = 1; continue; }
            return r;                        /* EAGAIN: holding them */
        }
    }
    for (;;) {
        r = __real_avcodec_receive_frame(c, f);
        if (c == vc_ctx && hb_period > 0 && r >= 0) {
            if (fake_time < hb_next)
                fake_time = hb_next;         /* waited for it (as hevc_hwdec waits for the block's room) */
            hb_next = fake_time + hb_period;
        }
        if (!(c == vc_ctx && r >= 0 && dropping(f)))
            break;
        av_frame_unref(f);
    }
    if (c == vc_ctx && r >= 0 && vc_frames + 1 == bump_at) {
        int64_t d = av_rescale_q(1, (AVRational){ 2, 25 }, c->pkt_timebase);
        f->pts += d;
        f->best_effort_timestamp += d;     /* (what reelcore goes by) */
    }
    if (c == vc_ctx && r >= 0 && ++vc_frames == fail_after) {
        av_frame_unref(f);
        failed = 1;
        return fail_in_send ? AVERROR(EAGAIN) : fail_err;   /* the VideoCore stopped answering (or hevc_hwdec refused) */
    }
#ifdef REELCORE_HEVCDEC
    if (c == vc_ctx && r >= 0 && vc_is_hevc && output_hw == 1)
        to_hw(f);
#endif
    return r;
}

void __real_avcodec_flush_buffers(AVCodecContext *c);
void __wrap_avcodec_flush_buffers(AVCodecContext *c)
{
    if (c == vc_ctx)
        stash_clear();
    __real_avcodec_flush_buffers(c);
}

void __real_avcodec_free_context(AVCodecContext **c);
void __wrap_avcodec_free_context(AVCodecContext **c)
{
    if (c && *c == vc_ctx) {
        vc_ctx = NULL;
        stash_clear();
    }
    __real_avcodec_free_context(c);
}

static char last_log[256];
static int fell_back, pushed_out;
static void log_line(int level, const char *line)
{
    (void)level;
    if (strstr(line, "pushed out")) {
        pushed_out++;
        printf("    %s%s", line, strchr(line, '\n') ? "" : "\n");
    }
    if (strstr(line, "on the ARM") || strstr(line, "VideoCore")) {
        printf("    %s%s", line, strchr(line, '\n') ? "" : "\n");
        if (strstr(line, "on the ARM from") && !strstr(line, "from here")) fell_back++;   /* "<codec> on the ARM from N s" */
        snprintf(last_log, sizeof last_log, "%s", line);
    }
}

typedef struct { int end, decoder, decoder_early, jumps, back; unsigned decoded, shown, late, skip_spells, crc, drawn, slips, conv_busy, conv_idle, on_worker; int max_skip, max_q, max_hbq, max_conv; unsigned polls, bufs, left, fed; double pos, last, lag_late, rect_time; char info[4096]; char dbg[600]; } run_t;

/* each picture shown, drawn (1: 1:1 YUV, as into an overlay; 2: halved, as
   4K into an HD overlay; 3: 32bpp, as into a sprite), its bytes summed */
static int draw_mode;
static void draw(ReelCore *v, run_t *out)
{
    int fw, fh;
    if (!draw_mode || reelcore_frame_size(v, &fw, &fh) < 0)
        return;
    if (draw_mode == 3) {
        uint32_t *px = calloc((size_t)fw * fh, 4);
        if (reelcore_draw_pixels(v, px, fw * 4, fw, fh, 0, REELCORE_STRETCH) >= 0) {
            for (int i = 0; i < fw * fh; i++) out->crc = out->crc * 31 + (px[i] & 0xFFFFFF);
            out->drawn++;
        }
        free(px);
    } else {
        int w = draw_mode == 2 ? fw / 2 : fw, h = draw_mode == 2 ? fh / 2 : fh;
        int pitch[3] = { w, (w + 1) / 2, (w + 1) / 2 };
        uint8_t *buf = calloc((size_t)w * h * 2, 1), *planes[3] = { buf, buf + (size_t)w * h, buf + (size_t)w * h * 3 / 2 };
        draw_lo = buf; draw_hi = buf + (size_t)w * h * 2;
        if (reelcore_draw_yuv420(v, planes, pitch, w, h, NULL) >= 0) {
            for (size_t i = 0; i < (size_t)w * h * 3 / 2 + (size_t)((w + 1) / 2) * ((h + 1) / 2); i++)
                out->crc = out->crc * 31 + buf[i];
            out->drawn++;
            drawn_px += (long)w * h;
        }
        free(buf);
    }
}

/* the stats panel on (yuv_scale panel_on), as Reel's: drawn into the picture */
static double panel_on;
static void set_panel(ReelCore *v)
{
    static float g[60];
    ReelCorePanel p;
    memset(&p, 0, sizeof p);
    for (int i = 0; i < 60; i++) g[i] = (float)(i % 7) / 7;
    p.rows = 3;
    p.label[0] = "Decoder"; p.value[0] = "HEVC block (hardware)";
    p.label[1] = "Convert"; p.value[1] = "7.7 ms"; p.graph[1] = g; p.graph_rgb[1] = 0x40C040;
    p.label[2] = "Dropped"; p.value[2] = "0";
    p.graph_n = 60;
    p.yuv_scale = panel_on;
    CHECK(reelcore_set_panel(v, &p) == 0, "set_panel");
}

static double seek_at = -1, seek_to, slow;   /* slow: the time each picture shown takes */

static double hiccup_at = -1;               /* the desktop busy 0.3 s this far in: the queue empties */
static double hiccup_len = 0.3;
static int sleeps;                           /* asleep as Reel sleeps: whole centiseconds of reelcore_idle_time ... */
static int looks;                            /* ... the updates it took */
static int idle_long;                        /* a picture left for the block, and reelcore_idle_time 10 ms or more */
static void play(const char *clip, int flags, run_t *out)
{
    int hiccuped = 0;
    ReelCore *v;
    ReelCoreStats st;
    unsigned left_before = 0;               /* (hb_left_for_converters: a due picture left for the workers) */
    int r = 0;
    double t0 = fake_time;
    memset(out, 0, sizeof *out);
    vc_ctx = NULL; vc_frames = 0; failed = 0; refused = 0; fell_back = 0; pushed_out = 0; stash_max = 0;
    drop_before = INT64_MIN; vc_dropped = 0; drop_sets = 0; hb_next = 0;
    v = reelcore_open(clip, flags | REELCORE_NO_AUDIO);
    play_v = v;
    CHECK(v != NULL, "open %s", clip);
    if (!v) return;
    reelcore_media_info(v, out->info, sizeof out->info);
    if (panel_on > 0)
        set_panel(v);
    for (int i = 0; i < 40000 && r != REELCORE_END && fake_time - t0 < 30; i++) {
        if (hiccup_at >= 0 && !hiccuped && fake_time - t0 > hiccup_at) {
            fake_time += hiccup_len;
            hiccuped = 1;
        }
        r = reelcore_update(v);
        reelcore_stats(v, &st);
        if (vpu_run > 0 && fake_time - t0 > 1 && st.pictures_waiting >= 4 && fake_time - t0 < 4 && vpu_sent - vpu_handed < vpu_low)
            vpu_low = vpu_sent - vpu_handed;
        if (st.hb_left_for_converters != left_before) {
            /* a due picture left for the workers (real threads, real time):
               this update's 2 ms of fake time take as long really, as they
               would on the machine, or the clock would race past them */
            usleep(2000);
            left_before = st.hb_left_for_converters;
        }
        if ((int)st.pictures_waiting > out->max_q)
            out->max_q = st.pictures_waiting;   /* (the most decoded ahead at once) */
        if (st.hb_frames_waiting > out->max_hbq)
            out->max_hbq = st.hb_frames_waiting;  /* (... of them the block's frames, unconverted) */
        if (st.pictures_waiting - st.hb_frames_waiting > out->max_conv)
            out->max_conv = st.pictures_waiting - st.hb_frames_waiting;   /* (... and converted) */
        if (hb_latency > 0) {                /* (Reel sleeps whole centiseconds: nothing given to the block meanwhile) */
            static unsigned nd;
            reelcore_stats(v, &st);
            if (st.hb_not_done != nd && reelcore_idle_time(v) >= 0.01)
                idle_long++;
            nd = st.hb_not_done;
        }
        if (seek_at >= 0 && reelcore_position(v) >= seek_at) {
            reelcore_seek(v, seek_to);
            seek_at = -1;
            out->last = -1;
            continue;
        }
        if (r == REELCORE_NEW_FRAME && poll_after_picture) {
            ReelCoreStats p0, p1;
            reelcore_stats(v, &p0);
            reelcore_poll_decoder(v);
            reelcore_stats(v, &p1);
            poll_gained += p1.pictures_waiting - p0.pictures_waiting;
        }
        if (r == REELCORE_NEW_FRAME) {
            double at = reelcore_position(v);   /* a picture skipped: a jump of over 1.5 frames */
            if (out->last > 0 && at - out->last > 1.5 / 25)
                out->jumps++;
            if (out->last > 0 && at < out->last)
                out->back++;
            out->last = at;
            reelcore_stats(v, &st);
            if (st.skip_level > out->max_skip) out->max_skip = st.skip_level;
            if (fake_time - t0 > 3) {         /* how late pictures are shown, from 3 s on */
                reelcore_stats(v, &st);
                if (st.clock - at > out->lag_late) out->lag_late = st.clock - at;
            }
            fake_time += slow;
            draw(v, out);
        }
        if (r == REELCORE_NEW_FRAME && ++out->shown == 10) {
            reelcore_stats(v, &st);
            out->decoder_early = st.decoder;  /* (what the stats say while it plays) */
        }
        {
            int cs = sleeps ? (int)(reelcore_idle_time(v) * 100) : 0;
            fake_time += cs ? cs / 100.0 : 0.002;
            looks++;
        }
    }
    reelcore_stats(v, &st);
    out->end = r == REELCORE_END;
    out->decoded = st.decoded;
    out->late = st.late;
    out->skip_spells = st.skip_spells;
    out->slips = st.clock_slips;
    out->conv_busy = st.hb_conv_busy;
    out->on_worker = st.hb_worker_converted;
    out->polls = st.hb_polls;
    out->bufs = st.hb_buffers_made;
    out->left = st.hb_left_for_converters;
    out->fed = st.hb_fed_while_left;
    out->conv_idle = st.hb_conv_idle;
    out->rect_time = st.rect_time;
    out->decoder = st.decoder;
    out->pos = reelcore_position(v);
    if (fell_back)                            /* (media info after the switch) */
        reelcore_media_info(v, out->info, sizeof out->info);
    reelcore_debug(v, out->dbg, sizeof out->dbg);
    play_v = NULL;
    reelcore_close(v);
}

static const char *decoder_line(const char *info)
{
    static char line[200];
    const char *d = strstr(info, "Decoder\t");
    line[0] = 0;
    if (d) { snprintf(line, sizeof line, "%s", d + 8); *strchrnul(line, '\n') = 0; }
    return line;
}

/* UnixLib rc9's MWC calls and the processor count (cores_test has the
   same): reelcore_use_cores with 4 cores puts the converter on a worker */
#include <unistd.h>
int pthread_mwc_default_np(int on) { (void)on; return 0; }
int pthread_attr_setmwc_np(pthread_attr_t *attr, int on) { (void)attr; (void)on; return 0; }
static long cpus = 1;
long __real_sysconf(int name);
long __wrap_sysconf(int name)
{
    return name == _SC_NPROCESSORS_ONLN ? cpus : __real_sysconf(name);
}

#ifdef REELCORE_HWVIDEO
/* A seek with sound, 3 s of decoding from the key frame: the sound waits for
   the picture, so none after it is late (it had played on, and they were) */
static void far_seek_check(const char *clip)
{
    ReelCore *v = reelcore_open(clip, 0);
    ReelCoreStats st0, st;
    double first = -1, at = -1, t0;
    int shown = 0;
    CHECK(v != NULL, "open %s", clip);
    if (!v)
        return;
    for (int i = 0; i < 200; i++, fake_time += 0.002)
        reelcore_update(v);
    reelcore_stats(v, &st0);
    reelcore_seek(v, 4);
    t0 = fake_time;
    for (; fake_time - t0 < 6 && (at < 0 || fake_time - at < 1); fake_time += 0.002)
        if (reelcore_update(v) == REELCORE_NEW_FRAME) {
            if (!shown++) {
                first = reelcore_position(v);
                at = fake_time;
            }
        }
    reelcore_stats(v, &st);
    printf("  ... a seek 100 pictures past the key frame, with sound: the first at %.2f after %.1f s, %d in the next second, %u late, "
           "sound %d\n", first, at - t0, shown, st.late - st0.late, st.clock_source);
    CHECK(first >= 3.95 && first < 4.05 && shown >= 23 && st.late == st0.late && st.clock_source == 1,
          "a far seek with sound: first %.2f, %d in the next second, %u late, clock %d", first, shown, st.late - st0.late,
          st.clock_source);
    reelcore_close(v);
}

/* Steps while paused, more than are in hand: a picture each */
static void step_check(const char *clip)
{
    ReelCore *v = reelcore_open(clip, REELCORE_NO_AUDIO);
    int got = 0;
    CHECK(v != NULL, "open %s", clip);
    if (!v)
        return;
    for (int i = 0; i < 1000 && reelcore_update(v) != REELCORE_NEW_FRAME; i++)
        fake_time += 0.002;
    reelcore_pause(v, 1);
    for (int i = 0; i < 12; i++)
        got += reelcore_step(v) == REELCORE_NEW_FRAME;
    printf("  ... stepped while paused: %d of 12 pictures\n", got);
    CHECK(got == 12, "steps with wait 0: %d of 12 gave a picture", got);
    reelcore_close(v);
}
#endif

int main(int argc, char **argv)
{
    run_t ref, a;
#ifdef REELCORE_HEVCDEC
    main_thread = pthread_self();
#endif
    test_main = pthread_self();
    reelcore_set_log(log_line, 1);
    if (argc < 2) return 1;

    /* the ARM only: how many pictures there are */
    play(argv[1], REELCORE_NO_VIDEOCORE, &ref);
    printf("  ARM only: %u decoded, %u shown, decoder %s\n", ref.decoded, ref.shown, decoder_line(ref.info));
    CHECK(asked == 0, "REELCORE_NO_VIDEOCORE: h264_vchiq asked for %d times", asked);
    CHECK(ref.decoder == REELCORE_DECODER_ARM && ref.decoder_early == REELCORE_DECODER_ARM, "ARM only: stats decoder %d, %d",
          ref.decoder_early, ref.decoder);
    CHECK(ref.end && ref.decoded > 50 && strstr(decoder_line(ref.info), "h264, 1 thread"), "ARM only: end %d, %u decoded, '%s'",
          ref.end, ref.decoded, decoder_line(ref.info));

    /* Loop turned on while playing (reelcore_set_loop): round again at
       the end of this file, not only the next one (André Timmermans on
       the ROOL forum: it took effect only after another file) */
    {
        ReelCore *v = reelcore_open(argv[1], REELCORE_NO_VIDEOCORE | REELCORE_NO_AUDIO);
        double t0 = fake_time, d = v ? reelcore_duration(v) : 0, last = 0;
        int r = 0, ends = 0, rounds = 0;
        CHECK(v != NULL, "open for loop");
        for (int i = 0; v && i < 40000 && fake_time - t0 < d * 1.6; i++) {
            r = reelcore_update(v);
            if (r == REELCORE_NEW_FRAME) {
                double at = reelcore_position(v);
                if (at < last - 1)
                    rounds++;
                last = at;
                if (at > 1.0)
                    reelcore_set_loop(v, 1);
            }
            if (r == REELCORE_END) { ends++; break; }
            fake_time += 0.002;
        }
        printf("  loop turned on while playing: %d times round, ended %d\n", rounds, ends);
        CHECK(!ends && rounds == 1, "loop on while playing: %d rounds (want 1), ended %d", rounds, ends);
        if (v) {
            reelcore_set_loop(v, 0);        /* and off again: it ends */
            for (int i = 0; i < 40000 && r != REELCORE_END && fake_time - t0 < d * 3; i++) {
                r = reelcore_update(v);
                fake_time += 0.002;
            }
            CHECK(r == REELCORE_END, "loop turned off: didn't end");
            reelcore_close(v);
        }
    }

    /* REELCORE_ASYNC with a file: the call returns while the decoder (slow
       to open: the HEVC block's frames at 4K) is set up on a thread of
       reelcore's, so a Wimp task keeps polling; then READY on the caller's
       thread, and it plays. Closed while still opening: waits for it. */
    {
        ReelCoreSource src = { argv[1], NULL, NULL, NULL, NULL };
        double t0, took, waited = 0;
        int r = REELCORE_OPENING, openings = 0, frames = 0, w_early;
        ReelCore *v;
        open_delay_us = 300000;
        opens_seen = 0;
        t0 = real_now();
        v = reelcore_open_source(&src, REELCORE_ASYNC | REELCORE_NO_AUDIO);
        took = real_now() - t0;
        w_early = v ? reelcore_width(v) : -1;
        CHECK(v != NULL, "async open");
        while (v && r == REELCORE_OPENING && real_now() - t0 < 10) {
            r = reelcore_update(v);
            if (r == REELCORE_OPENING) {
                openings++;
                usleep(2000);
            }
        }
        waited = real_now() - t0;
        printf("  REELCORE_ASYNC file: returned in %.3f s, %d updates OPENING over %.2f s, then %d; "
               "the decoder opened %s the caller's thread\n", took, openings, waited, r,
               opens_seen && !pthread_equal(open_on, test_main) ? "off" : "on");
        CHECK(took < 0.15, "async open: the call took %.2f s (the decoder's 0.3 s open not on a thread?)", took);
        CHECK(w_early == 0, "async open: width %d before READY (want 0)", w_early);
        CHECK(openings > 10 && waited >= 0.28, "async open: %d updates OPENING over %.2f s", openings, waited);
        CHECK(r == REELCORE_READY, "async open: %d, want READY", r);
        CHECK(opens_seen == 1 && !pthread_equal(open_on, test_main), "async open: decoder opened %d times, on the caller's thread %d",
              opens_seen, opens_seen ? pthread_equal(open_on, test_main) : -1);
        CHECK(v && reelcore_width(v) > 0, "async open: no width once READY");
        open_delay_us = 0;
        for (int i = 0; v && r == REELCORE_READY && i < 20000 && frames < 10; i++) {
            if (reelcore_update(v) == REELCORE_NEW_FRAME)
                frames++;
            fake_time += 0.002;
        }
        CHECK(frames == 10, "async open: %d pictures after READY", frames);
        reelcore_close(v);

        open_delay_us = 300000;             /* closed while the decoder is still opening */
        v = reelcore_open_source(&src, REELCORE_ASYNC | REELCORE_NO_AUDIO);
        r = v ? reelcore_update(v) : -1;
        t0 = real_now();
        reelcore_close(v);
        took = real_now() - t0;
        printf("  closed while opening (%d): close waited %.2f s for the set-up\n", r, took);
        CHECK(r == REELCORE_OPENING && took > 0.1, "closed while opening: update %d, close took %.2f s", r, took);
        open_delay_us = 0;
        asked = 0;                          /* (the tests below count from here) */
    }

    /* the VideoCore, its input full before every packet */
    refuse_send = 1;
    play(argv[1], 0, &a);
    printf("  VideoCore, every packet refused once: %u decoded, %u shown, decoder %s\n", a.decoded, a.shown, decoder_line(a.info));
    CHECK(asked == 1 && a.end, "VideoCore: asked %d, end %d", asked, a.end);
    CHECK(a.decoded == ref.decoded, "VideoCore: %u pictures decoded, %u on the ARM (packets lost while its input was full?)",
          a.decoded, ref.decoded);
    CHECK(!strcmp(decoder_line(a.info), "VideoCore (h264_vchiq)"), "VideoCore: decoder line '%s'", decoder_line(a.info));
    CHECK(!vc_dropped, "VideoCore, keeping up: %d dropped by the decoder", vc_dropped);
    /* 25 fps: 4 decoded ahead, + the one shown + one coming in, + the decoder's 3 */
    printf("  out_buffers asked for: %d\n", out_buffers);
    CHECK(out_buffers == 9, "VideoCore: out_buffers %d, want 9 (3 + 4 ahead + 2)", out_buffers);
    CHECK(a.decoder_early == REELCORE_DECODER_VIDEOCORE && a.decoder == REELCORE_DECODER_VIDEOCORE,
          "VideoCore: stats decoder %d, %d", a.decoder_early, a.decoder);
    {   /* Reel's log: the packets the decoder took, and pictures out of order */
        unsigned given = 0, back = 99;
        const char *d = strstr(a.dbg, "; video: ");
        if (d)
            sscanf(d, "; video: %u packets given, %u out of order", &given, &back);
        printf("  log:%s\n", d ? d + 1 : " (no video part)");
        CHECK(given >= a.decoded && given < a.decoded + 8 && back == 0, "log: %u packets given for %u pictures, %u out of order",
              given, a.decoded, back);
        bump_at = 30;                        /* one picture out two pictures late */
        play(argv[1], 0, &a);
        d = strstr(a.dbg, "; video: ");
        back = 0;
        if (d)
            sscanf(d, "; video: %*u packets given, %u out of order", &back);
        printf("  a picture out of order: log says %u\n", back);
        CHECK(back >= 1 && back <= 2, "a picture two late: %u out of order in the log (want 1 or 2)", back);
        bump_at = -1;
    }
    refuse_send = 0;

    /* its input full for longer: each packet refused 20 times running with
       no picture given meanwhile (more than the 16 tries reelcore makes in
       one go): the packet kept for later, not lost */
    refuse_many = 20;
    play(argv[1], 0, &a);
    refuse_many = 0;
    printf("  VideoCore, every packet refused 20 times running: %u decoded of %u, end %d\n", a.decoded, ref.decoded, a.end);
    CHECK(a.end && a.decoded == ref.decoded, "refused 20 times: %u decoded of %u, end %d (packets lost?)", a.decoded,
          ref.decoded, a.end);

    /* bursts of 16 pictures, packets refused while it hands them over */
    burst = 1;
    play(argv[1], 0, &a);
    printf("  bursts of %d: %u decoded, %u shown, %d jumps, %d pushed out, up to %d held in the stand-in\n", BURST, a.decoded,
           a.shown, a.jumps, pushed_out, stash_max);
    CHECK(stash_max == BURST, "bursts: the stand-in held %d (not bursting?)", stash_max);
    CHECK(!vc_dropped, "bursts, keeping up: %d pictures dropped by the decoder", vc_dropped);
    CHECK(a.end && a.decoded == ref.decoded && a.shown == ref.shown && !a.jumps && !pushed_out,
          "bursts: end %d, %u decoded, %u shown of %u, %d jumps, %d pictures pushed out of the queue", a.end, a.decoded,
          a.shown, ref.shown, a.jumps, pushed_out);
    /* ... and a seek while it holds some */
    seek_at = 2.0; seek_to = 0.5;
    play(argv[1], 0, &a);
    printf("  bursts, a seek from 2 s to 0.5 s: %u shown, %d jumps, ended %d at %.2f\n", a.shown, a.jumps, a.end, a.pos);
    CHECK(a.end && !a.jumps && !pushed_out && a.shown > ref.shown, "bursts, a seek: end %d, %u shown, %d jumps, %d pushed out",
          a.end, a.shown, a.jumps, pushed_out);
    printf("    %d pictures before the seek's dropped by the decoder\n", vc_dropped);
    CHECK(vc_dropped > 0, "bursts, a seek back: nothing dropped on the way to the seek's picture");

    /* a slow machine: each picture shown takes 60 ms, a 25 fps video has 40 */
    slow = 0.06;
    play(argv[1], 0, &a);
    printf("  slow, bursts: %u shown, %u late (copied, then skipped), %d dropped uncopied by the decoder, %d set, end %d\n",
           a.shown, a.late, vc_dropped, drop_sets, a.end);
    /* (a burst's pictures wait in reelcore's queue, so some go late there) */
    CHECK(a.end && !a.back && vc_dropped > 0 && a.shown + a.late + vc_dropped == ref.decoded,
          "slow, bursts: end %d, back %d, %u shown + %u late + %d dropped of %u", a.end, a.back, a.shown, a.late, vc_dropped,
          ref.decoded);
    burst = 0;
    play(argv[1], 0, &a);
    /* (no sound: the clock moved back now and then, a machine too slow
       for the video slowed by no more than that, not every half second) */
    printf("  slow: %u shown, %u late, %d dropped uncopied, %u clock slips, end %d\n", a.shown, a.late, vc_dropped, a.slips,
           a.end);
    CHECK(a.end && !a.back && vc_dropped > 0 && a.shown + a.late + vc_dropped == ref.decoded && a.late < (unsigned)vc_dropped &&
          a.slips <= 2,
          "slow: end %d, back %d, %u shown + %u late + %d dropped of %u, %u clock slips (at most 2: one every 5 s)", a.end,
          a.back, a.shown, a.late, vc_dropped, ref.decoded, a.slips);
    slow = 0;

    /* refused at open */
    refuse_open = 1;
    int asked0 = asked;
    play(argv[1], 0, &a);
    printf("  refused at open: %u decoded, decoder %s\n", a.decoded, decoder_line(a.info));
    CHECK(asked == asked0 + 1 && a.end && a.decoded == ref.decoded && strstr(decoder_line(a.info), "h264, 1 thread") &&
          strstr(last_log, "no hardware decoder can take this H.264"), "refused: asked %d, end %d, %u decoded, '%s'", asked - asked0, a.end, a.decoded,
          decoder_line(a.info));
    CHECK(a.decoder == REELCORE_DECODER_ARM, "refused: stats decoder %d", a.decoder);
    refuse_open = 0;

    /* failing part way, at the 40th picture */
    fail_after = 40;
    play(argv[1], 0, &a);
    printf("  failed at picture 40: %u decoded, %u shown, at %.2f s, decoder %s\n", a.decoded, a.shown, a.pos, decoder_line(a.info));
    CHECK(fell_back == 1 && a.end && a.shown > ref.shown * 9 / 10 && strstr(decoder_line(a.info), "the hardware decoder failed part way"),
          "failed part way: fell back %d, end %d, %u shown of %u, '%s'", fell_back, a.end, a.shown, ref.shown, decoder_line(a.info));
    CHECK(a.decoder_early == REELCORE_DECODER_VIDEOCORE && a.decoder == REELCORE_DECODER_ARM_AFTER,
          "failed part way: stats decoder %d, then %d", a.decoder_early, a.decoder);
    fail_after = -1;

    /* h264_reelhw there: asked for first, and taken */
    reelhw_mode = 1;
    asked0 = asked;
    play(argv[1], 0, &a);
    printf("  h264_reelhw: %u decoded, decoder %s, asked %d (h264_vchiq %d)\n", a.decoded, decoder_line(a.info), asked_rhw,
           asked - asked0);
    CHECK(asked_rhw == 1 && asked == asked0 && a.end && a.decoded == ref.decoded &&
          !strcmp(decoder_line(a.info), "hardware decoder (h264_reelhw)") && a.decoder == REELCORE_DECODER_VIDEOCORE,
          "h264_reelhw: asked %d (h264_vchiq %d), end %d, %u decoded of %u, '%s', stats %d", asked_rhw, asked - asked0, a.end,
          a.decoded, ref.decoded, decoder_line(a.info), a.decoder);
    /* ... refusing: then h264_vchiq */
    reelhw_mode = 2;
    play(argv[1], 0, &a);
    printf("  h264_reelhw refused: decoder %s, asked %d (h264_vchiq %d)\n", decoder_line(a.info), asked_rhw, asked - asked0);
    CHECK(asked_rhw == 2 && asked == asked0 + 1 && a.end && a.decoded == ref.decoded &&
          !strcmp(decoder_line(a.info), "VideoCore (h264_vchiq)"),
          "h264_reelhw refused: asked %d (h264_vchiq %d), end %d, %u decoded, '%s'", asked_rhw, asked - asked0, a.end,
          a.decoded, decoder_line(a.info));
#ifdef REELCORE_HWVIDEO
    /* ... on the ARMX6 (hwvideo's coda): its frames copied out (uncached),
       so no out_buffers; on a Pi (vcdec): zero copy, as h264_vchiq */
    reelhw_mode = 1;
    fake_backend = "coda";
    poll_after_picture = vpu_async = 1;
    poll_gained = 0;
    play(argv[1], 0, &a);
    poll_after_picture = vpu_async = 0;
    av_frame_free(&vpu_held);
    printf("  h264_reelhw on coda: decoder %s, zero_copy %d, out_buffers %d, stats %d; polled between pictures: %d queued\n",
           decoder_line(a.info), zero_copy, out_buffers, a.decoder, poll_gained);
    CHECK(!strcmp(decoder_line(a.info), "i.MX6 VPU (h264_reelhw)") && zero_copy == 0 && out_buffers == -1 &&
          a.decoder == REELCORE_DECODER_IMX6_VPU && a.end && a.decoded == ref.decoded && poll_gained > 0,
          "h264_reelhw on coda: '%s', zero_copy %d, out_buffers %d, stats %d, end %d, %u decoded, %d queued by polls",
          decoder_line(a.info), zero_copy, out_buffers, a.decoder, a.end, a.decoded, poll_gained);
    /* ... and behind (a slow machine): non-reference pictures not decoded
       (skip_frame NONREF, devkit 0.2.39's coda) while it catches up */
    vpu_run = 0.06;
    play(argv[1], 0, &a);
    vpu_run = 0;
    printf("  h264_reelhw on coda, slow: %u shown, skip spells %u, most skipped %d, end %d\n", a.shown, a.skip_spells,
           a.max_skip, a.end);
    CHECK(a.end && a.skip_spells > 0 && a.max_skip == 1 && a.shown > 0,
          "h264_reelhw on coda, slow: end %d, %u skip spells, skip level %d (want 1), %u shown", a.end, a.skip_spells,
          a.max_skip, a.shown);
    /* ... not waited for: 30 ms a picture, 40 between them */
    vpu_run = 0.03;
    sleeps = 1;
    looks = 0;
    play(argv[1], 0, &a);
    printf("  h264_reelhw on coda, wait %d, 30 ms a picture: %u shown, %u late, end %d, %d looks\n", vpu_wait_opt, a.shown, a.late,
           a.end, looks);
    CHECK(vpu_wait_opt == 0 && a.end && a.decoded == ref.decoded && a.shown + a.late == ref.shown + ref.late && a.late < 3 &&
          !fell_back, "wait 0: asked %d, end %d, %u decoded (%u), %u shown, %u late", vpu_wait_opt, a.end, a.decoded, ref.decoded,
          a.shown, a.late);
    CHECK(looks < (int)a.decoded * 6, "wait 0: %d looks for %u pictures: no sleep with enough in hand", looks, a.decoded);
    /* ... a quick one going on by itself (HWVideoIPU 0.03): it has packets
       ahead with the queue of pictures full too, as its interrupt starts the
       next only from what it holds */
    vpu_run = 0.001;
    vpu_irq = 1;
    vpu_low = 99;
    play(argv[1], 0, &a);
    printf("  h264_reelhw on coda, 1 ms a picture: at least %d packets with it, %u shown, %u late, end %d\n", vpu_low, a.shown,
           a.late, a.end);
    CHECK(vpu_low >= 4 && vpu_low < 99 && a.end && a.decoded == ref.decoded && !a.late,
          "a quick VPU: left with %d packets (want 4 or more), %u of %u decoded, %u late", vpu_low, a.decoded, ref.decoded, a.late);
    vpu_irq = 0;
    sleeps = 0;
    step_check(argv[1]);
    far_seek_check(argv[1]);
    vpu_run = 0;
    CHECK(vpu_wait_opt == 0, "wait left at %d after the steps", vpu_wait_opt);
    fake_backend = "vcdec";
    play(argv[1], 0, &a);
    CHECK(vpu_wait_opt == -1, "h264_reelhw on vcdec: wait %d asked", vpu_wait_opt);
    printf("  h264_reelhw on vcdec: decoder %s, zero_copy %d, out_buffers %d\n", decoder_line(a.info), zero_copy, out_buffers);
    CHECK(!strcmp(decoder_line(a.info), "VideoCore (h264_reelhw)") && zero_copy == -1 && out_buffers == 9 &&
          a.decoder == REELCORE_DECODER_VIDEOCORE, "h264_reelhw on vcdec: '%s', zero_copy %d, out_buffers %d, stats %d",
          decoder_line(a.info), zero_copy, out_buffers, a.decoder);
    /* ... on the ARMX6 shown by hwvideo_frame_show (hwvideo 0.13,
       REELCORE_HW_RGB): zero copy (the hardware reads the VPU's own
       buffers), one buffer more; the picture placed as reelcore_draw_pixels
       would, at its screen position, narrowed to a multiple of 8 and an even
       height (IPU2's sizes), the strips beside it black; the frame held
       until it's on the screen; IPU2's word only while IPU2 shows it;
       refused where it can't (TRGB, a cropped picture, hwvideo refusing);
       finished first at the close */
    fake_backend = "coda";
    fake_rgb = 1;
    {
        ReelCore *v;
        int r = 0, got = 0;
        double t0 = fake_time;
        enum { W = 334, H = 193, PITCH = 1344, SX = 6, SY = 3, SCREEN_H = H + 8 };   /* (a sprite-shaped area at
                                                                                       SX, SY of a "screen") */
        static uint8_t buf[PITCH * SCREEN_H + 8];
        uint8_t *screen = (uint8_t *)(((uintptr_t)buf + 7) & ~(uintptr_t)7);
        uint8_t *dst = screen + (size_t)SY * PITCH + SX * 4;
        fake_screen = screen;
        fake_screen_pitch = PITCH;
        out_buffers = zero_copy = -1;
        vc_ctx = NULL; failed = 0;
        v = reelcore_open(argv[1], REELCORE_NO_AUDIO | REELCORE_HW_RGB);
        CHECK(v != NULL, "show: open");
        for (int i = 0; v && i < 2000 && !got && fake_time - t0 < 10; i++) {
            r = reelcore_update(v);
            fake_time += 0.01;
            got = r == REELCORE_NEW_FRAME;
        }
        if (v && got) {
            int x, y, rw, rh, s1, s2, s3, s4, busy1, p1, p2, p3, black = 1, inside = 1;
            ReelCoreStats st;
            memset(screen, 0x55, (size_t)PITCH * SCREEN_H);
            reelcore_place(v, W, H, 0, &x, &y, &rw, &rh);
            fake_way = HWVIDEO_SHOW_IPU2;
            s1 = reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 0, REELCORE_NO_BORDERS);
            busy1 = reelcore_draw_hw_busy(v);
            {   /* HWVideoIPU's word while IPU2 shows it; none without the module, or for the GPU's way */
                volatile const uint32_t *w1 = reelcore_draw_hw_pollword(v), *w2, *w3;
                rgb_module = 0;
                w2 = reelcore_draw_hw_pollword(v);
                rgb_module = 1;
                fake_way = HWVIDEO_SHOW_GPU;
                reelcore_draw_hw_stop(v);
                s2 = reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 0, REELCORE_NO_BORDERS);
                w3 = reelcore_draw_hw_pollword(v);
                CHECK(w1 == &rgb_word && !w2 && !w3 && s2 == 0,
                      "show: IPU2's word %p (want %p), without the module %p, the GPU's way %p (start %d)",
                      (void *)w1, (void *)&rgb_word, (void *)w2, (void *)w3, s2);
            }
            s2 = reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 0, REELCORE_NO_BORDERS);
            p1 = reelcore_draw_hw_poll(v);
            p2 = reelcore_draw_hw_poll(v);
            p3 = reelcore_draw_hw_poll(v);
            /* the picture's rectangle: hwvideo's part 0x77, the rest of it black, outside it untouched */
            for (int j = 0; j < H; j++)
                for (int i = 0; i < W; i++) {
                    uint8_t c = dst[(size_t)j * PITCH + i * 4];
                    int in_pic = i >= x && i < x + rw && j >= y && j < y + rh;
                    int in_hw = dst + (size_t)j * PITCH + i * 4 >= rgb_dest_seen &&
                                i >= (int)((rgb_dest_seen - dst) % PITCH) / 4 &&
                                i < (int)((rgb_dest_seen - dst) % PITCH) / 4 + rgb_w &&
                                j >= (int)((rgb_dest_seen - dst) / PITCH) && j < (int)((rgb_dest_seen - dst) / PITCH) + rgb_h;
                    if (in_hw && c != 0x77) inside = 0;
                    if (in_pic && !in_hw && c != 0) black = 0;
                    if (!in_pic && c != 0x55) black = 0;
                }
            s3 = (int)rgb_how;                  /* (this small picture: every way allowed) */
            s4 = reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 0, REELCORE_NO_BORDERS | REELCORE_FILL);   /* cropped */
            reelcore_stats(v, &st);
            printf("  h264_reelhw on coda shown by hwvideo: zero_copy %d, out_buffers %d; picture %dx%d at %d,%d of %dx%d, "
                   "shown %dx%d scaled to %dx%d by %d (%s); start %d, again %d, polls %d %d %d; flags %d, cropped %d\n",
                   zero_copy, out_buffers, rw, rh, x, y, W, H, rgb_w, rgb_h, rgb_scaled_w, rgb_scaled_h, st.hw_way,
                   inside && black ? "strips black, rest untouched" : "WRONG", s1, s2, p1, p2, p3, s3, s4);
            CHECK(zero_copy == -1 && out_buffers > 6, "show: zero_copy %d (want it not asked: zero copy), out_buffers %d",
                  zero_copy, out_buffers);
            CHECK(!reelcore_draw_hw_pollword(v), "show: a word given with none under way");
            CHECK(s1 == 0 && busy1 == REELCORE_HW_WAY_IPU2 && s2 == AVERROR(EBUSY) && p1 == 0 && p2 == 0 && p3 == 1 && !reelcore_draw_hw_busy(v),
                  "show: start %d busy %d, again %d, polls %d %d %d", s1, busy1, s2, p1, p2, p3);
            CHECK(rgb_w % 8 == 0 && rgb_h % 2 == 0 && rgb_w > rw - 9 && rgb_w <= rw && rgb_h >= rh - 1 &&
                  rgb_scaled_w == rgb_w && rgb_scaled_h == rgb_h && inside && black,
                  "show: %dx%d (scaled to %dx%d) for a %dx%d picture; hwvideo's part written %d, strips black and the "
                  "rest untouched %d", rgb_w, rgb_h, rgb_scaled_w, rgb_scaled_h, rw, rh, inside, black);
            CHECK(!(s3 & (HWVIDEO_SHOW_NO_GPU | HWVIDEO_SHOW_NO_IPU)) && s4 == AVERROR(ENOSYS),
                  "show: flags %d (want no way left out), cropped %d (want ENOSYS)", s3, s4);
            CHECK(st.hw_way == REELCORE_HW_WAY_GPU, "show: the way %d (want the GPU's, %d)", st.hw_way, REELCORE_HW_WAY_GPU);
            /* hwvideo refusing: said, nothing held, and the next one goes */
            rgb_fail = 1;
            s1 = reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 0, REELCORE_NO_BORDERS);
            busy1 = reelcore_draw_hw_busy(v);
            rgb_fail = 0;
            s2 = reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 0, REELCORE_NO_BORDERS);
            while ((p1 = reelcore_draw_hw_poll(v)) == 0)
                ;
            reelcore_stats(v, &st);
            CHECK(s1 == AVERROR(ENOSYS) && !busy1 && s2 == 0 && p1 == 1 && st.hw_rgb == 2 && st.hw_rgb_refused == 2,
                  "show refused: start %d (busy %d), then %d, poll %d; stats %u shown, %u refused", s1, busy1, s2, p1,
                  st.hw_rgb, st.hw_rgb_refused);
            /* a TRGB screen: the GPU only (IPU2 writes TBGR); the ARM's way
               taken instead, swscale for 2 s, then the GPU tried again */
            {
                int t1, t2, t3, t4;
                unsigned how1;
                t1 = reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 1, REELCORE_NO_BORDERS);
                how1 = rgb_how;
                while (reelcore_draw_hw_poll(v) == 0)
                    ;
                fake_way = HWVIDEO_SHOW_CPU;
                t2 = reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 1, REELCORE_NO_BORDERS);
                while (reelcore_draw_hw_poll(v) == 0)
                    ;
                fake_way = HWVIDEO_SHOW_GPU;
                fake_time += 1.9;
                t3 = reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 1, REELCORE_NO_BORDERS);
                fake_time += 0.2;
                t4 = reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 1, REELCORE_NO_BORDERS);
                while (reelcore_draw_hw_poll(v) == 0)
                    ;
                printf("  ... on a TRGB screen: start %d (flags %u), by the ARM %d, 1.9 s later %d, 2.1 s later %d\n", t1, how1,
                       t2, t3, t4);
                CHECK(t1 == 0 && (how1 & HWVIDEO_SHOW_NO_IPU) && !(how1 & HWVIDEO_SHOW_NO_GPU) && t2 == 0 &&
                      t3 == AVERROR(ENOSYS) && t4 == 0,
                      "show, TRGB: start %d (flags %u: want IPU2 left out), by the ARM %d, then %d (want refused for "
                      "2 s), then %d", t1, how1, t2, t3, t4);
            }
            /* an ordinary screen with IPU2 refusing too: the ARM's way
               (slower than swscale) once, then not for 2 s, 4 s ... 32 s;
               from the start again once a better way has been taken */
            {
                int wait[6];
                for (int k = 0; k < 3; k++) {
                    double t;
                    fake_way = k == 2 ? HWVIDEO_SHOW_IPU2 : HWVIDEO_SHOW_CPU;
                    reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 0, REELCORE_NO_BORDERS);
                    while (reelcore_draw_hw_poll(v) == 0)
                        ;
                    t = fake_time;
                    fake_way = HWVIDEO_SHOW_IPU2;
                    while (reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 0, REELCORE_NO_BORDERS) == AVERROR(ENOSYS) &&
                           fake_time - t < 60)
                        fake_time += 0.5;
                    wait[k] = (int)(fake_time - t + 0.5);
                    while (reelcore_draw_hw_poll(v) == 0)
                        ;
                }
                printf("  ... only the ARM's way: swscale for %d s, a better way then: %d s\n", wait[0], wait[2]);
                CHECK(wait[0] == 2 && wait[1] == 2 && !wait[2], "show by the ARM: swscale for %d s, then (IPU2 taken "
                      "since) %d s (want 2, 2), after IPU2 %d s (want 0)", wait[0], wait[1], wait[2]);
                fake_way = HWVIDEO_SHOW_CPU;        /* in a row: 2, 4, 8, 16, 32, 32 */
                for (int k = 0; k < 6; k++) {
                    double t = fake_time;
                    while (reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 0, REELCORE_NO_BORDERS) == AVERROR(ENOSYS) &&
                           fake_time - t < 60)
                        fake_time += 0.5;
                    wait[k] = (int)(fake_time - t + 0.5);
                    while (reelcore_draw_hw_poll(v) == 0)
                        ;
                }
                CHECK(wait[0] == 0 && wait[1] == 2 && wait[2] == 4 && wait[3] == 8 && wait[4] == 16 && wait[5] == 32,
                      "show by the ARM in a row: waited %d %d %d %d %d %d s (want 0 2 4 8 16 32)", wait[0], wait[1],
                      wait[2], wait[3], wait[4], wait[5]);
                fake_way = HWVIDEO_SHOW_GPU;
                fake_time += 40;
            }
            /* one under way at the close: finished first */
            rgb_waits = 0;
            s1 = reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 0, REELCORE_NO_BORDERS);
            reelcore_close(v);
            v = NULL;
            CHECK(s1 == 0 && rgb_waits == 1 && !rgb_dest, "show at the close: start %d, waited %d, still showing %d", s1,
                  rgb_waits, rgb_dest != NULL);
        } else
            CHECK(0, "show: no picture");
        if (v)
            reelcore_close(v);
        /* pictures over REELCORE_GPU_MAX: not by the GPU (IPU2's), and
           on a TRGB screen not at all */
        setenv("REELCORE_GPU_MAX", "1000", 1);
        v = reelcore_open(argv[1], REELCORE_NO_AUDIO | REELCORE_HW_RGB);
        unsetenv("REELCORE_GPU_MAX");
        got = 0;
        for (int i = 0; v && i < 2000 && !got; i++) {
            got = reelcore_update(v) == REELCORE_NEW_FRAME;
            fake_time += 0.01;
        }
        if (v && got) {
            int s1 = reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 0, REELCORE_NO_BORDERS), s2, s3, fw, fh;
            unsigned how1 = rgb_how, how3;
            while (reelcore_draw_hw_poll(v) == 0)
                ;
            s2 = reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 1, REELCORE_NO_BORDERS);
            printf("  ... over REELCORE_GPU_MAX: start %d (flags %u), on a TRGB screen %d\n", s1, how1, s2);
            CHECK(s1 == 0 && (how1 & HWVIDEO_SHOW_NO_GPU) && !(how1 & HWVIDEO_SHOW_NO_IPU) && s2 == AVERROR(ENOSYS),
                  "show over REELCORE_GPU_MAX: start %d, flags %u (want the GPU left out), TRGB %d (want ENOSYS)", s1,
                  how1, s2);
            /* ... but at its own height the GPU's, TRGB too */
            reelcore_frame_size(v, &fw, &fh);
            s3 = reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, fh, 1, REELCORE_NO_BORDERS);
            how3 = rgb_how;
            while (reelcore_draw_hw_poll(v) == 0)
                ;
            CHECK(s3 == 0 && !(how3 & HWVIDEO_SHOW_NO_GPU) && rgb_h == fh, "show over REELCORE_GPU_MAX at its own "
                  "height (%d, shown %d): start %d, flags %u (want the GPU allowed)", fh, rgb_h, s3, how3);
        } else
            CHECK(0, "show over REELCORE_GPU_MAX: no picture");
        if (v)
            reelcore_close(v);
        /* not asked for: copied as before, and never the IPU */
        out_buffers = zero_copy = -1;
        v = reelcore_open(argv[1], REELCORE_NO_AUDIO);
        got = 0;
        for (int i = 0; v && i < 2000 && !got; i++) {
            got = reelcore_update(v) == REELCORE_NEW_FRAME;
            fake_time += 0.01;
        }
        if (v) {
            int s = reelcore_draw_hw_start(v, dst, PITCH, SX, SY, W, H, 0, REELCORE_NO_BORDERS);
            CHECK(zero_copy == 0 && s == AVERROR(ENOSYS), "hwvideo not asked for: zero_copy %d, start %d", zero_copy, s);
            {   /* nor a GPU's reading in place */
                ReelCoreHwYuv y;
                CHECK(reelcore_hw_yuv(v, &y) == AVERROR(ENOSYS), "REELCORE_HW_YUV not asked for: described anyway");
            }
            reelcore_close(v);
        }
        /* ... for a GPU to read in place (REELCORE_HW_YUV, riscos-mesa's
           EGL_RISCOS_image_memory_yuv), without the IPU: zero copy, two
           buffers more (the one drawn, one in flight); the picture
           described where the decoder wrote it (the planes at their
           offsets in the block, its id); held until let go; not with the
           stats panel over it, nor a block hwvideo can't describe */
        fake_rgb = 0;
        {
            out_buffers = zero_copy = -1;
            v = reelcore_open(argv[1], REELCORE_NO_AUDIO | REELCORE_HW_YUV);
            got = 0;
            for (int i = 0; v && i < 2000 && !got; i++) {
                got = reelcore_update(v) == REELCORE_NEW_FRAME;
                fake_time += 0.01;
            }
            CHECK(v && got, "GPU in place: no picture");
            if (v && got) {
                ReelCoreHwYuv y;
                AVFrame *held;
                int r1 = reelcore_hw_yuv(v, &y), refs, same = 1, rp, rf;
                static const char *rows_l[1] = { "x" }, *rows_v[1] = { "y" };
                ReelCorePanel pan = { 0 };
                held = reelcore_hold(v);
                for (int i = 0; held && i < 3; i++)
                    if ((uint8_t *)y.base + y.offset[i] != held->data[i] || y.pitch[i] != held->linesize[i])
                        same = 0;
                refs = held ? av_buffer_get_ref_count(held->buf[0]) : 0;
                printf("  h264_reelhw on coda for a GPU: zero_copy %d, out_buffers %d; %dx%d, id %u, "
                       "the planes %s; held (%d references)\n", zero_copy, out_buffers, y.w, y.h, y.id,
                       same ? "where the decoder wrote them" : "WRONG", refs);
                CHECK(zero_copy == -1 && out_buffers == 11, "GPU in place: zero_copy %d (want not asked), out_buffers %d "
                      "(want 11: the VideoCore's 9, + 2 for the GPU)", zero_copy, out_buffers);
                CHECK(r1 == 0 && held && same && y.id == fake_buf_id && y.w == held->width && y.h == held->height &&
                      y.colour == 0, "GPU in place: described %d, held %p, the planes %s, id %u, %dx%d",
                      r1, (void *)held, same ? "right" : "wrong", y.id, y.w, y.h);
                CHECK(refs >= 2, "GPU in place: the held picture has %d references (want the decoder's block kept)", refs);
                reelcore_let_go(held);
                pan.rows = 1; pan.label[0] = rows_l[0]; pan.value[0] = rows_v[0];
                reelcore_set_panel(v, &pan);
                rp = reelcore_hw_yuv(v, &y);
                reelcore_set_panel(v, NULL);
                fake_buf_fail = 1;
                rf = reelcore_hw_yuv(v, &y);
                fake_buf_fail = 0;
                fake_buf_layout = HWVIDEO_LAYOUT_NV12;        /* (not described yet: refused) */
                if (reelcore_hw_yuv(v, &y) != AVERROR(ENOSYS))
                    rf = 0;
                fake_buf_layout = HWVIDEO_LAYOUT_I420;
                CHECK(rp == AVERROR(ENOSYS) && rf == AVERROR(ENOSYS) && reelcore_hw_yuv(v, &y) == 0,
                      "GPU in place: with the panel %d, a block not described or NV12 %d (want ENOSYS), then %d",
                      rp, rf, reelcore_hw_yuv(v, &y));
            }
            if (v)
                reelcore_close(v);
        }
    }
    fake_rgb = 0;
    fake_backend = NULL;
#endif
    reelhw_mode = 0;

    /* HEVC: the Pi 4's HEVC block (hevc_hwdec), the same way */
    if (argc > 2) {
        run_t href;
        int asked0 = asked;
        play(argv[2], REELCORE_NO_HEVC_BLOCK, &href);
        printf("  HEVC on the ARM: %u decoded, %u shown, decoder %s\n", href.decoded, href.shown, decoder_line(href.info));
        CHECK(asked_hb == 0 && href.end && href.decoded > 20 && href.decoder == REELCORE_DECODER_ARM &&
              strstr(decoder_line(href.info), "hevc, 1 thread"), "HEVC, NO_HEVC_BLOCK: asked %d, end %d, %u decoded, '%s'",
              asked_hb, href.end, href.decoded, decoder_line(href.info));
        play(argv[2], 0, &a);
        printf("  HEVC block: %u decoded, %u shown, output_8bit %d, decoder %s\n", a.decoded, a.shown, output_8bit,
               decoder_line(a.info));
        CHECK(asked_hb == 1 && asked == asked0 && a.end && a.decoded == href.decoded && output_8bit == 1 &&
              !strcmp(decoder_line(a.info), "HEVC block (hevc_hwdec)") && a.decoder_early == REELCORE_DECODER_HEVC_BLOCK &&
              a.decoder == REELCORE_DECODER_HEVC_BLOCK,
              "HEVC block: asked %d (h264_vchiq %d), end %d, %u of %u decoded, output_8bit %d, '%s', stats %d %d", asked_hb,
              asked - asked0, a.end, a.decoded, href.decoded, output_8bit, decoder_line(a.info), a.decoder_early, a.decoder);
        CHECK(!vc_dropped && !a.slips, "HEVC block, keeping up: %d dropped, %u clock slips", vc_dropped, a.slips);
        /* the block's frames kept for reuse, not given back to RISC OS
           each picture: as many as reelcore keeps (25 fps: 4 ahead, + 2) */
        printf("  HEVC block: spare_frames %d, prealloc_frames %d\n", spare_frames, prealloc_frames);
        CHECK(spare_frames == 6, "HEVC block: spare_frames %d (want 6: 4 ahead at 25 fps, + 2; hevc_hwdec's own 2 gave "
              "each picture's frame back to RISC OS)", spare_frames);
        CHECK(prealloc_frames == spare_frames, "HEVC block: prealloc_frames %d (want spare_frames' %d: all made at open)",
              prealloc_frames, spare_frames);
        /* a slow machine (60 ms a picture shown, at 25 fps): while behind
           the non-reference pictures not decoded at all (skip_frame nonref,
           devkit 0.2.11), never keyframes only (skip_frame nonkey left 4K
           on the Pi keyframes only); late ones passed over in reelcore's
           queue (unconverted: output_hw), given back by the decoder
           (drop_before) only when half a second late */
        slow = 0.06;
        play(argv[2], 0, &a);
        slow = 0;
        printf("  HEVC block, slow: %u shown, %u late, %d dropped unconverted, %u not decoded, %u skip spells "
               "(at most level %d), end %d\n", a.shown, a.late, vc_dropped, href.decoded - a.decoded - vc_dropped,
               a.skip_spells, a.max_skip, a.end);
        CHECK(a.end && !a.back && a.max_skip == 1 && !a.slips && a.shown + a.late == a.decoded &&
              a.decoded + vc_dropped < href.decoded,
              "HEVC block, slow: end %d, back %d, %u shown + %u late of %u decoded + %d dropped of %u, skip level %d, "
              "%u slips", a.end, a.back, a.shown, a.late, a.decoded, vc_dropped, href.decoded, a.max_skip, a.slips);
#ifdef REELCORE_HEVCDEC
        /* output_hw: each picture shown converted straight into the caller's
           planes, 1:1 or halved, or copied for 32bpp; the same pictures as
           FFmpeg's hevc on the ARM gives; every frame given back */
        {
            static const char *how[4] = { "", "1:1 (overlay)", "halved (4K into an HD overlay)", "32bpp (sprite)" };
            for (draw_mode = 1; draw_mode <= 3; draw_mode++) {
                run_t r1, r2;
                int c0 = to_i420_calls, h0 = to_half_calls;
                play(argv[2], REELCORE_NO_HEVC_BLOCK, &r1);
                play(argv[2], 0, &r2);
                printf("  HEVC block, output_hw %d, drawn %s: %u and %u drawn, sums %08x %08x, %d 1:1 and %d halved "
                       "conversions, %d frames held at the end\n", output_hw, how[draw_mode], r1.drawn, r2.drawn, r1.crc,
                       r2.crc, to_i420_calls - c0, to_half_calls - h0, hw_live);
                CHECK(output_hw == 1 && r2.drawn == r1.drawn && r2.drawn > 20 && r2.crc == r1.crc && !hw_live &&
                      (draw_mode == 2 ? to_half_calls - h0 == (int)r2.drawn : to_i420_calls - c0 >= (int)r2.drawn),
                      "output_hw, %s: %u/%u drawn, sums %08x/%08x, %d+%d conversions, %d held", how[draw_mode], r2.drawn,
                      r1.drawn, r2.crc, r1.crc, to_i420_calls - c0, to_half_calls - h0, hw_live);
            }
            /* with other cores (MWC): the block's pictures prepared on this
               thread and converted ahead on the converter thread (a worker),
               the same pictures each way they're drawn; none converted on
               this thread through the _only calls, none unprepared, none
               given back while converted, all given back at the end; a
               seek part way (the jobs stopped before the flush), and a slow
               machine (pictures passed over while being converted) */
            cpus = 4;
            reelcore_use_cores();
            for (draw_mode = 1; draw_mode <= 3; draw_mode++)
                for (int k = 0; k < 3; k++) {
                    run_t r1, r2;
                    int c0 = to_i420_calls, h0 = to_half_calls, o0 = only_calls, oh0 = only_half_calls;
                    cpus = 1;
                    reelcore_use_cores();
                    const char *clip = k == 1 && argc > 3 ? argv[3] : argv[2];   /* (the seek: 6 s long) */
                    if (k == 1) { seek_at = 1.0; seek_to = 3.0; }
                    play(clip, REELCORE_NO_HEVC_BLOCK, &r1);
                    cpus = 4;
                    reelcore_use_cores();
                    if (k == 1) { seek_at = 1.0; seek_to = 3.0; }
                    if (k == 2) slow = 0.06;
                    play(clip, 0, &r2);
                    slow = 0;
                    printf("  HEVC block on a worker, drawn %s%s: %u and %u drawn, sums %08x %08x, %u converted on the "
                           "worker (%d 1:1, %d halved), %d by this thread; %d on this thread through _only, %d unprepared, "
                           "%d given back while converted, %d held at the end\n", how[draw_mode],
                           k == 1 ? ", with a seek" : k == 2 ? ", slow" : "", r1.drawn, r2.drawn, r1.crc, r2.crc, r2.on_worker,
                           only_calls - o0, only_half_calls - oh0, to_i420_calls - c0 + to_half_calls - h0, only_on_main,
                           only_unprepared, freed_converting, hw_live);
                    CHECK(only_on_main == 0 && only_unprepared == 0 && freed_converting == 0 && !hw_live,
                          "on a worker, %s: %d _only on this thread, %d unprepared, %d given back while converted, %d held",
                          how[draw_mode], only_on_main, only_unprepared, freed_converting, hw_live);
                    CHECK(r2.on_worker > 10 && only_calls - o0 + only_half_calls - oh0 >= (int)r2.on_worker,
                          "on a worker, %s: %u converted there (%d _only calls)", how[draw_mode], r2.on_worker,
                          only_calls - o0 + only_half_calls - oh0);
                    if (k != 2)                   /* (slow: which are passed over depends on the timing) */
                        CHECK(r2.drawn == r1.drawn && r2.drawn > 10 && r2.crc == r1.crc,
                              "on a worker, %s%s: %u/%u drawn, sums %08x/%08x", how[draw_mode], k ? ", with a seek" : "",
                              r2.drawn, r1.drawn, r2.crc, r1.crc);
                    /* none converted on this thread, slow too: a picture due
                       that isn't converted yet is given to a converter and
                       waited for (pre_due), not converted here with the
                       block busy (Multicore's mwc6: the converters starved) */
                    CHECK(to_i420_calls - c0 + to_half_calls - h0 == 0,
                          "on a worker, %s%s: %d of the block's pictures converted by this thread", how[draw_mode],
                          k == 1 ? ", with a seek" : k == 2 ? ", slow" : "", to_i420_calls - c0 + to_half_calls - h0);
                    if (draw_mode == 2 && k == 0)
                        CHECK(only_half_calls - oh0 > 0, "on a worker, halved: no halved conversions on the worker");
                    /* (and frames for the converters' jobs: 4 ahead at 25
                       fps + 4 in their hands + 2, made at open) */
                    if (draw_mode == 1 && k == 0)
                        CHECK(spare_frames == 10 && prealloc_frames == 10, "with converters: spare_frames %d, "
                              "prealloc_frames %d (want 10: 4 ahead, 4 in the converters' hands, 2)", spare_frames,
                              prealloc_frames);
                }
            /* several converters (one a worker, three with 4 cores): with
               each conversion slow (20 ms), they overlap; the same pictures */
            {
                run_t r1, r2;
                cpus = 1;
                reelcore_use_cores();
                draw_mode = 1;
                play(argv[3], REELCORE_NO_HEVC_BLOCK, &r1);
                cpus = 4;
                reelcore_use_cores();
                int p0;
                only_delay_us = 20000;
                only_most = 0;
                play(argv[3], 0, &r2);
                only_delay_us = 0;
                p0 = (int)r2.polls;
                printf("  HEVC block, slow conversions on the workers: %u and %u drawn, sums %08x %08x, at most %d at once, "
                       "%d held at the end; the block polled %d times waiting for the workers\n", r1.drawn, r2.drawn, r1.crc,
                       r2.crc, only_most, hw_live, p0);
                CHECK(only_most >= 2 && only_most <= 3 && r2.drawn == r1.drawn && r2.crc == r1.crc && !hw_live &&
                      !freed_converting && !only_on_main,
                      "slow conversions: at most %d at once (want 2-3), %u/%u drawn, sums %08x/%08x, %d held", only_most,
                      r2.drawn, r1.drawn, r2.crc, r1.crc, hw_live);
                /* waiting for a converter, the block kept going: it starts its
                   next phase only when this thread calls into hevcdec, and a
                   plain wait left it idle (Reel mwc7, 4K 10-bit 60p: nothing
                   ever got ahead) */
                CHECK(p0 > 10, "slow conversions: the block polled %d times while waiting for the workers (want more "
                      "than 10)", p0);
                /* fewer converters asked for (Reel$Converters): 1 at once
                   at most; none: all converted on this thread when shown */
                {
                    run_t r4, r5;
                    int c0;
                    reelcore_set_hevc_converters(1);
                    only_delay_us = 20000;
                    only_most = 0;
                    play(argv[3], 0, &r4);
                    only_delay_us = 0;
                    reelcore_set_hevc_converters(0);
                    c0 = to_i420_calls + to_half_calls;
                    play(argv[3], 0, &r5);
                    c0 = to_i420_calls + to_half_calls - c0;
                    reelcore_set_hevc_converters(-1);
                    printf("  HEVC block, 1 converter asked for: at most %d at once, %u/%u drawn; none: %u on the workers, "
                           "%d converted by this thread\n", only_most, r4.drawn, r1.drawn, r5.on_worker, c0);
                    CHECK(only_most == 1 && r4.drawn == r1.drawn && r4.crc == r1.crc && r5.on_worker == 0 &&
                          c0 >= (int)r5.drawn && r5.drawn == r1.drawn && r5.crc == r1.crc && !hw_live,
                          "converters asked for: 1 gave %d at once (%u/%u drawn); 0 gave %u on the workers, %d here, "
                          "%u/%u drawn", only_most, r4.drawn, r1.drawn, r5.on_worker, c0, r5.drawn, r1.drawn);
                }
            }
            /* the block's latency (0.06 s) and a stall: pictures fall due
               before the block is done with them. Each is waited for from
               the block and then converted on a worker, not converted on
               this thread with the block busy (mwc7) */
            {
                run_t r3;
                int c0 = to_i420_calls + to_half_calls, w0 = frame_waits;
                draw_mode = 1;
                hb_latency = 0.06;
                hiccup_at = 0.5;
                play(argv[2], 0, &r3);
                hb_latency = 0;
                hiccup_at = -1;
                c0 = to_i420_calls + to_half_calls - c0;
                w0 = frame_waits - w0;
                printf("  HEVC block on the workers, 0.06 s latency, a stall: %u drawn, %u on the workers, %d converted by "
                       "this thread, %d waited for from the block, end %d\n", r3.drawn, r3.on_worker, c0, w0, r3.end);
                CHECK(r3.drawn > 10 && r3.end && c0 == 0 && w0 > 0 && !hw_live,
                      "on the workers, with latency: %u drawn, %d converted by this thread (want 0), %d waited for from "
                      "the block (want some), end %d, %d held", r3.drawn, c0, w0, r3.end, hw_live);
            }
            cpus = 1;
            reelcore_use_cores();
            asked_hb -= 13;                      /* (thirteen more uses of the block above) */
            /* the stats panel on: the same pictures again, each pixel
               converted once, every part from one of the block's columns:
               the panel's rectangle into cached memory, blended there and
               written over (the overlay never read back: 4K stuttered when
               it was blended in place), the rest straight in (all of it
               through cached memory took 4K 10-bit from 9.5 to 18 ms) */
            for (int k = 1; k <= 2; k++)
                for (draw_mode = 1; draw_mode <= 2; draw_mode++) {
                    run_t r0, r1, r2;
                    int c0, h0;
                    panel_on = 0;
                    play(argv[2], REELCORE_NO_HEVC_BLOCK, &r0);
                    panel_on = k;
                    play(argv[2], REELCORE_NO_HEVC_BLOCK, &r1);
                    c0 = to_i420_calls; h0 = to_half_calls; half_refused = 0;
                    conv_px = drawn_px = cached_px = 0; conv_x_off = 0;
                    play(argv[2], 0, &r2);
                    panel_on = 0;
                    printf("  HEVC block, panel on (scale %d), drawn %s: %u and %u drawn, sums %08x %08x (no panel %08x), "
                           "%d 1:1 and %d halved conversions, %.2f of each picture converted, %.2f of it through cached memory\n",
                           k, how[draw_mode], r1.drawn, r2.drawn, r1.crc, r2.crc, r0.crc, to_i420_calls - c0,
                           to_half_calls - h0, drawn_px ? (double)conv_px / drawn_px : 0.0,
                           drawn_px ? (double)cached_px / drawn_px : 0.0);
                    CHECK(r2.rect_time > 0 && r1.rect_time == 0, "the panel's rectangle timed: %.6f s (on the ARM: %.6f)",
                          r2.rect_time, r1.rect_time);
                    CHECK(r2.drawn == r1.drawn && r2.drawn > 20 && r2.crc == r1.crc && r1.crc != r0.crc && !hw_live && !half_refused &&
                          conv_px == drawn_px && !conv_x_off && cached_px > 0 && cached_px * 10 < drawn_px * 9 &&
                          (draw_mode == 2 ? to_i420_calls == c0 && to_half_calls - h0 <= 5 * (int)r2.drawn
                                          : to_half_calls == h0 && to_i420_calls - c0 <= 5 * (int)r2.drawn),
                          "panel on, scale %d, %s: %u/%u drawn, sums %08x/%08x (no panel %08x), %d+%d conversions, %d refused, "
                          "%ld of %ld pixels converted, %d not from a column", k, how[draw_mode], r2.drawn, r1.drawn, r2.crc, r1.crc,
                          r0.crc, to_i420_calls - c0, to_half_calls - h0, half_refused, conv_px, drawn_px, conv_x_off);
                }
            /* the block's latency 0.06 s (fine while pictures are queued
               0.16 s ahead), and the desktop busy for 0.3 s 0.5 s in: the
               queue empties, and the picture due is the one just handed
               out. Converting it then would wait for it (its latency, with
               nothing given to the block meanwhile: on the Pi, 4K 10-bit
               with the panel went to 14 a second and stayed there); a due
               picture not yet done is left a moment instead, and the block
               fed. So no conversion waits (but the first picture's) */
            {
                run_t r3;
                int w0;
                ReelCoreStats st0;
                (void)st0;
                draw_mode = 2;
                hb_latency = 0.06;
                hiccup_at = 0.5;
                conv_waited = 0;
                idle_long = 0;
                play(argv[2], 0, &r3);
                w0 = conv_waited;
                hb_latency = 0;
                hiccup_at = -1;
                printf("  HEVC block, 0.06 s latency, a 0.3 s stall: %u drawn, %d conversions waited, end %d\n",
                       r3.drawn, w0, r3.end);
                /* (and the log's figures: each conversion counted once, busy
                   or idle, some with the block on the next one) */
                printf("  ... converted %u with the block busy, %u idle\n", r3.conv_busy, r3.conv_idle);
                CHECK(r3.conv_busy + r3.conv_idle == r3.drawn && r3.conv_busy > 0 && r3.conv_idle > 0,
                      "conversions counted: %u busy + %u idle of %u drawn", r3.conv_busy, r3.conv_idle, r3.drawn);
                CHECK(r3.drawn > 10 && w0 <= 1 && r3.end && !hw_live && !idle_long,
                      "HEVC block not done when due: %u drawn, %d conversions waited (want at most the first's), end %d, "
                      "%d held, %d sleeps of 10 ms or more while a picture was left", r3.drawn, w0, r3.end, hw_live, idle_long);
            }
            /* the block only just keeping up (a picture out each picture's
               time, as 4K 10-bit at 60 fps on the Pi) with its 0.06 s
               latency, no sound, and the desktop busy 0.3 s: behind for
               good, pictures out late, most given back unconverted (on the
               Pi, 9 a second from then on; here 55 of 150 shown).
               - argv[3], half its pictures non-reference (B): those aren't
                 given to the block while behind (skip_frame nonref, devkit
                 0.2.11), so it gets ahead again (a clock slip at most);
               - argv[4], P pictures only (nothing to skip): the clock is
                 moved back instead, once, to a little before the next
                 picture (moved to it, it was soon behind again: 7 times);
               - argv[5], the same at 60 fps with a keyframe every 12
                 pictures, as the owner's 4K test clip (VideoToolbox): on
                 the Pi it stayed 0.08-0.14 s behind, every picture given
                 back, 14 a second shown, never the 0.1 s behind for long
                 enough to slip; now two pictures behind is enough;
               - and with a shorter stall and a longer latency (0.1 s):
                 behind is judged by the picture shown, not the newest out
                 (on the Pi the newest was hardly late, those shown 0.07-0.1
                 s late: 15-20 a second for good). (This fake doesn't
                 reproduce that: judged by the newest, it slips here too.)
               Either way, from 3 s on every picture is shown on time, and
               none given back unconverted by the decoder (a little late,
               passed over in reelcore's queue instead, at no cost: given
               back two pictures late, the Pi showed 16-18 a second where
               it could convert 30).
               (6 s clips.) */
            for (int k = 3; k <= 6; k++) {
                static const char *kind[7] = { "", "", "", "B pictures", "P only", "P only, 60 fps, a keyframe every 12",
                                               "the same, newest picture hardly late" };
                static const double stall[7] = { 0, 0, 0, 0.3, 0.3, 0.2, 0.15 };
                int c = k == 6 ? 5 : k;
                run_t r4, r5;
                double fps = c == 5 ? 60 : 25;
                if (c >= argc) break;
                play(argv[c], REELCORE_NO_HEVC_BLOCK, &r5);
                hb_period = 1 / fps;
                hiccup_at = 1.0;
                hiccup_len = stall[k];               /* (60 fps: left a little behind, under 0.1 s) */
                hb_latency = k == 6 ? 0.1 : 0.06; conv_waited = 0; draw_mode = 2;
                play(argv[c], 0, &r4);
                hb_latency = 0;
                hb_period = 0;
                hiccup_at = -1;
                hiccup_len = 0.3;
                printf("  HEVC block only just keeping up (%s), a %.2f s stall: %u shown, %u late, %d dropped unconverted, "
                       "%u not decoded, of %u; %u skip spells, %u clock slips, from 3 s on shown up to %.3f s late, end %d\n",
                       kind[k], stall[k], r4.shown, r4.late, vc_dropped, r5.decoded - r4.decoded - vc_dropped,
                       r5.decoded, r4.skip_spells, r4.slips, r4.lag_late, r4.end);
                CHECK(r4.end && !r4.back && r5.decoded > 100 && r4.lag_late < 1.5 / fps &&
                      (c == 3 ? r4.slips <= 1 && r4.skip_spells >= 1 && r4.decoded + vc_dropped < r5.decoded &&
                                r4.shown + r4.late + vc_dropped + 30 >= r4.decoded + vc_dropped
                              : r4.slips == 1 && !vc_dropped && r4.decoded == r5.decoded && r4.shown + fps * 0.9 >= r5.decoded),
                      "only just keeping up (%s): %u shown, %u decoded of %u, %u skip spells, %u clock slips, %.3f s late "
                      "(want under 1.5 pictures), end %d, back %d", kind[k], r4.shown, r4.decoded,
                      r5.decoded, r4.skip_spells, r4.slips, r4.lag_late, r4.end, r4.back);
                asked_hb--;
            }
            draw_mode = 0;
            asked_hb -= 8;                       /* (eight more uses of the block above) */
            /* Over 1080p, the block's pictures kept ahead are at most 6
               (each a 12.6-16.6 MB frame: memory and address space; the
               ReelHWAccel handoff for devkit 0.2.15), + 1 taken in; at
               1080p and under, as many as the frame rate wants (60 fps: 8,
               + 1). Every picture still shown. (argv[6]: 2048x1088 at 60
               fps; argv[5]: 320x180 at 60 fps.) */
            if (argc > 6) {
                run_t big, small;
                int spare_big, spare_small;
                play(argv[6], 0, &big);
                spare_big = spare_frames;
                CHECK(prealloc_frames == spare_big, "over 1080p: prealloc_frames %d, spare_frames %d (want the same)",
                      prealloc_frames, spare_big);
                play(argv[5], 0, &small);
                spare_small = spare_frames;
                asked_hb -= 2;
                printf("  HEVC block over 1080p: up to %d pictures waiting, %u shown of %u; at 320x180, up to %d; "
                       "spare_frames %d (60 fps, 320x180: %d)\n", big.max_q, big.shown, big.decoded, small.max_q, spare_big,
                       spare_small);
                CHECK(spare_small == 10 && spare_big == 8, "spare_frames at 60 fps: %d at 320x180 (want 8 ahead + 2), "
                      "%d over 1080p (want 6 ahead + 2)", spare_small, spare_big);
                CHECK(big.max_q >= 6 && big.max_q <= 7 && big.end && big.shown + 2 >= big.decoded && small.max_q >= 8,
                      "HEVC block over 1080p: up to %d waiting (want 6-7), %u shown of %u, end %d; 320x180 60 fps: up to %d "
                      "(want 8 or more)", big.max_q, big.shown, big.decoded, big.end, small.max_q);
                /* with the converters on (4 cores): more kept ahead (up to
                   HB_PRE_AHEAD, 10), the block's frames among them still at
                   most 6 (+ 1 taken in); every picture shown, the same ones */
                /* (and the queue converted well ahead: all of it is given to
                   the converters, not only its first few. Then with the
                   conversions slower than the pictures (80 ms, three at
                   once): the block's frames waiting reach the 6 and stop,
                   and none is converted on this thread) */
                {
                    run_t conv, slowc, dflt;
                    cpus = 4;
                    reelcore_use_cores();
                    draw_mode = 1;
                    /* (by default none over 1080p above 30 fps: Multicore's
                       mwc9, 4K 10-bit 60p fell behind with any number) */
                    play(argv[6], 0, &dflt);
                    reelcore_set_hevc_converters(3);
                    play(argv[6], 0, &conv);
                    /* slow conversions (80 ms, real time, on real threads):
                       whether due pictures are left for the workers, and
                       packets fed meanwhile, depends on how the host
                       schedules them against the fake clock; up to 3 runs
                       for one that shows both */
                    int c0 = 0, slow_runs = 0;
                    only_delay_us = 80000;
                    do {
                        int before = to_i420_calls + to_half_calls;
                        play(argv[6], 0, &slowc);
                        c0 = to_i420_calls + to_half_calls - before;
                        slow_runs++;
                    } while (slow_runs < 3 && !(slowc.left > 0 && (slowc.fed > 0 || slowc.left < 5)));
                    only_delay_us = 0;
                    /* the block only just keeping up (15 ms a picture at 60
                       fps) after a stall (Multicore's mwc11: 4K 10-bit 60p with converters
                       stopped after 12 pictures: every picture decoded,
                       found already due and not done by the block, left,
                       more decoded meanwhile, and dropped as late, so none
                       was ever shown). Most pictures shown. */
                    run_t lat;
                    hb_serial = 0.015;
                    hb_last_ready = 0;
                    hiccup_at = 0.3;
                    play(argv[6], 0, &lat);
                    hiccup_at = -1;
                    hb_serial = 0;
                    reelcore_set_hevc_converters(-1);
                    printf("  HEVC block over 1080p, converters on, the block 15 ms a picture at 60 fps, a stall: %u shown of %u, %u late, "
                           "end %d\n", lat.shown, lat.decoded, lat.late, lat.end);
                    CHECK(lat.end && lat.shown * 10 >= lat.decoded * 8 && lat.shown > 20,
                          "converters on, the block 15 ms a picture, a stall: %u shown of %u (%u late), end %d (want 80%% or more)",
                          lat.shown, lat.decoded, lat.late, lat.end);
                    cpus = 1;
                    reelcore_use_cores();
                    draw_mode = 0;
                    asked_hb -= 3 + slow_runs;          /* (the block's uses above) */
                    printf("  HEVC block over 1080p, converters on: up to %d pictures waiting, of them up to %d the "
                           "block's frames and %d converted; %u shown of %u, %u converted on the workers; slow "
                           "conversions: up to %d of the block's waiting, %u shown; %d converted by this thread\n", conv.max_q,
                           conv.max_hbq, conv.max_conv, conv.shown, conv.decoded, conv.on_worker, slowc.max_hbq, slowc.shown,
                           c0);
                    CHECK(conv.max_q >= 9 && conv.max_q <= 11 && conv.max_hbq >= 1 && conv.max_hbq <= 7 &&
                          conv.max_conv >= 7 && conv.end && conv.shown + 2 >= conv.decoded && conv.on_worker > 30,
                          "HEVC block over 1080p, converters on: up to %d waiting (want 9-11), %d of them the block's "
                          "(want at most 7), %d converted (want 7 or more), %u shown of %u, %u on the workers, end %d",
                          conv.max_q, conv.max_hbq, conv.max_conv, conv.shown, conv.decoded, conv.on_worker, conv.end);
                    printf("  HEVC block over 1080p at 60 fps by default: %u on the workers, up to %d waiting, %u shown; "
                           "with converters, %u buffers made for %u pictures\n", dflt.on_worker, dflt.max_q, dflt.shown,
                           conv.bufs, conv.on_worker);
                    CHECK(dflt.on_worker == 0 && dflt.max_q <= 7 && dflt.end && dflt.shown + 2 >= dflt.decoded,
                          "over 1080p at 60 fps by default: %u on the workers (want 0), up to %d waiting (want 6-7), "
                          "%u shown of %u", dflt.on_worker, dflt.max_q, dflt.shown, dflt.decoded);
                    /* the converted pictures' memory used again (a pool):
                       at most what's held at once, not one a picture */
                    CHECK(conv.bufs >= 1 && conv.bufs <= 16, "converted pictures: %u buffers made for %u (want 16 "
                          "at most: used again)", conv.bufs, conv.on_worker);
                    /* the slow conversions left due a moment, with packets
                       still given to the block meanwhile, not waited for */
                    printf("  ... slow: %u due left for the workers, %u packets given meanwhile (run %d)\n", slowc.left,
                           slowc.fed, slow_runs);
                    /* (how many depends on the real threads' timing: on a busy
                       machine only a few are left, and then none may qualify
                       for a packet) */
                    CHECK(slowc.left > 0 && (slowc.fed > 0 || slowc.left < 5), "slow conversions: %u due left for the "
                          "workers, %u packets given meanwhile (want some of each)", slowc.left, slowc.fed);
                    CHECK(slowc.max_hbq >= 6 && slowc.max_hbq <= 7 && slowc.end && slowc.shown > 10 && c0 == 0,
                          "HEVC block over 1080p, slow conversions: up to %d of the block's frames waiting (want 6-7), "
                          "%u shown, end %d; %d converted by this thread (want 0)", slowc.max_hbq, slowc.shown, slowc.end,
                          c0);
                }
            }
        }
#endif
        refuse_open = 1;
        play(argv[2], 0, &a);
        printf("  HEVC block refused at open: %u decoded, decoder %s\n", a.decoded, decoder_line(a.info));
        CHECK(asked_hb == 3 && a.end && a.decoded == href.decoded && strstr(decoder_line(a.info), "hevc, 1 thread") &&
              strstr(last_log, "HEVC block can't take") && a.decoder == REELCORE_DECODER_ARM,
              "HEVC refused: asked %d, end %d, %u decoded, '%s', '%s'", asked_hb, a.end, a.decoded, decoder_line(a.info), last_log);
        refuse_open = 0;
        /* refused at the first picture (a raw stream, ENOSYS), and failing part way */
        fail_err = AVERROR(ENOSYS);
        fail_after = 1;
        play(argv[2], 0, &a);
        printf("  HEVC block refused at its first picture: %u shown, end %d, decoder %s\n", a.shown, a.end, decoder_line(a.info));
        CHECK(fell_back == 1 && a.end && a.shown + 2 >= href.shown && strstr(decoder_line(a.info), "the HEVC block failed part way") &&
              a.decoder == REELCORE_DECODER_ARM_AFTER, "HEVC refused at the first picture: fell back %d, end %d, %u shown of %u, '%s'",
              fell_back, a.end, a.shown, href.shown, decoder_line(a.info));
        fail_err = AVERROR_EXTERNAL;
        fail_after = href.decoded - 5;       /* (after the stats' early look, at the 10th shown) */
        play(argv[2], 0, &a);
        printf("  HEVC block failed at picture %d: %u shown, end %d, decoder %s\n", fail_after, a.shown, a.end, decoder_line(a.info));
        CHECK(fell_back == 1 && a.end && a.shown > href.shown * 8 / 10 && a.decoder_early == REELCORE_DECODER_HEVC_BLOCK &&
              a.decoder == REELCORE_DECODER_ARM_AFTER, "HEVC failed part way: fell back %d, end %d, %u shown of %u, stats %d %d",
              fell_back, a.end, a.shown, href.shown, a.decoder_early, a.decoder);
        fail_after = -1;
        /* the same two, the error coming back from send_packet (as from the
           real decoders): before, reelcore didn't see it, and the picture
           stopped with no fall back to the ARM */
        fail_in_send = 1;
        fail_err = AVERROR(ENOSYS);
        fail_after = 1;
        play(argv[2], 0, &a);
        printf("  HEVC block refused at its first picture (from send_packet): %u shown, end %d, decoder %s\n", a.shown,
               a.end, decoder_line(a.info));
        CHECK(fell_back == 1 && a.end && a.shown + 2 >= href.shown && a.decoder == REELCORE_DECODER_ARM_AFTER,
              "HEVC refused at the first picture, from send_packet: fell back %d, end %d, %u shown of %u, '%s'",
              fell_back, a.end, a.shown, href.shown, decoder_line(a.info));
        fail_err = AVERROR_EXTERNAL;
        fail_after = href.decoded - 5;
        play(argv[2], 0, &a);
        printf("  HEVC block failed at picture %d (from send_packet): %u shown, end %d, decoder %s\n", fail_after, a.shown,
               a.end, decoder_line(a.info));
        CHECK(fell_back == 1 && a.end && a.shown > href.shown * 8 / 10 && a.decoder == REELCORE_DECODER_ARM_AFTER,
              "HEVC failed part way, from send_packet: fell back %d, end %d, %u shown of %u, stats %d", fell_back, a.end,
              a.shown, href.shown, a.decoder);
        fail_after = -1;
        fail_in_send = 0;
        failed = 0;
        /* behind (a slow machine), skipping in the block (hb_skip), then
           the block failing: the ARM decoder takes over skipping nothing
           but what reelcore says it skips */
        if (argc > 3) {
            slow = 0.06;
            fail_after = 30;
            skip_checks = skip_wrong = 0;
            play(argv[3], 0, &a);
            printf("  HEVC block failed while behind and skipping: fell back %d, %d packets on the ARM checked, %d sent "
                   "while said to be skipping but not, end %d\n", fell_back, skip_checks, skip_wrong, a.end);
            CHECK(fell_back == 1 && a.end && skip_checks > 20 && !skip_wrong,
                  "fell back while skipping: fell back %d, %d of %d packets not skipped as said", fell_back, skip_wrong,
                  skip_checks);
            slow = 0;
            fail_after = -1;
            failed = 0;
            asked_hb--;
        }
    }

    /* the VideoCore failing part way, its error from send_packet */
    fail_in_send = 1;
    fail_err = AVERROR_EXTERNAL;
    fail_after = 40;
    play(argv[1], 0, &a);
    printf("  VideoCore failed at picture 40 (from send_packet): %u shown, decoder %s\n", a.shown, decoder_line(a.info));
    CHECK(fell_back == 1 && a.end && a.shown > ref.shown * 9 / 10 && a.decoder == REELCORE_DECODER_ARM_AFTER,
          "VideoCore failed part way, from send_packet: fell back %d, end %d, %u shown of %u, stats %d", fell_back, a.end,
          a.shown, ref.shown, a.decoder);
    fail_after = -1;
    fail_in_send = 0;

    /* the VPU refused because another program has it: Media info says so, and
       not when it's refused for another reason */
    for (int busy = 0; busy < 2; busy++) {
        reelhw_mode = 2;
        refuse_open = 1;               /* (h264_vchiq too) */
        fake_backend = "coda";
        fake_open_error = busy ? "coda: firmware is already running in the VPU (another program's)" : "coda: too big";
        play(argv[1], 0, &a);
        CHECK(a.decoder == REELCORE_DECODER_ARM && !strstr(a.info, "another program has the i.MX6 VPU") == !busy,
              "the VPU refused, %s: decoder %d, Media info \"%s\"", busy ? "in use" : "not in use", a.decoder, decoder_line(a.info));
    }
    reelhw_mode = refuse_open = 0;
    fake_backend = NULL;
    fake_open_error = "";

#ifdef REELCORE_HEVCDEC
    /* a crash handler's reelcore_hw_close_all: the HEVC block's decoders
       closed (RISC OS doesn't free them) */
    reelcore_hw_close_all();
    CHECK(hb_closed_all == 1, "reelcore_hw_close_all: hevcdec_close_all called %d times (want 1)", hb_closed_all);
#endif
    printf(fails ? "vc_test: %d failures\n" : "vc_test: all passed\n", fails);
    return fails != 0;
}
