/*
 * reelcore_use_cores: the Raspberry Pi 4's worker cores through Multicore's
 * MWC module (UnixLib 5.0.3.13-rc9's pthread_mwc_default_np and
 * pthread_attr_setmwc_np, which reelcore reaches through weak references;
 * here this program's own, with sysconf wrapped for the processor count).
 *
 *   cores_test VP9.webm AV1.mkv H264.mp4 SAMPLES
 *
 * - Without reelcore_use_cores, and when it finds one core or the program
 *   can't be opted in, every decoder has one thread, as before.
 * - With 4 cores: the VP9 decoder 4 threads, dav1d 3 (its best), and the
 *   pictures exactly as with one thread, before and after a seek; Media
 *   info says so.
 * - A stream read through callbacks: its reader thread is kept on the
 *   program's own core (pthread_attr_setmwc_np (attr, 0)), and plays.
 * - reelcore_use_cores_decoding (a program that places its own threads):
 *   the program default is on only while reelcore makes its decoding
 *   threads (decoders', swscale's, yadif's), off for the reader, and off
 *   afterwards.
 * - The conversions with 4 cores (swscale's slice threads, yadif's) give
 *   the same pictures as with one: RGB scaled and 1:1 (8 and 10-bit),
 *   4:2:2 to the overlay's 4:2:0 scaled and 1:1, and deinterlaced.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <libavutil/md5.h>
#include "reelcore.h"
#include "fake_sdl_gl.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* ---- UnixLib's MWC calls, as rc9 has them; and the processor count ---- */
static int default_calls, default_on = -1, default_result, home_threads;
int pthread_mwc_default_np(int on)
{
    default_calls++;
    default_on = on;
    return default_result;
}
int pthread_attr_setmwc_np(pthread_attr_t *attr, int on)
{
    (void)attr;
    if (on == 0)
        home_threads++;
    return 0;
}
/* ---- which way swscale was asked (sws_scale: one thread; sws_scale_frame: its slice threads) ---- */
#include <libswscale/swscale.h>
static int scale_calls, scale_frame_calls;
int __real_sws_scale(struct SwsContext *c, const uint8_t *const src[], const int ss[], int y, int h,
                     uint8_t *const dst[], const int ds[]);
int __wrap_sws_scale(struct SwsContext *c, const uint8_t *const src[], const int ss[], int y, int h,
                     uint8_t *const dst[], const int ds[])
{
    scale_calls++;
    return __real_sws_scale(c, src, ss, y, h, dst, ds);
}
int __real_sws_scale_frame(struct SwsContext *c, AVFrame *dst, const AVFrame *src);
int __wrap_sws_scale_frame(struct SwsContext *c, AVFrame *dst, const AVFrame *src)
{
    scale_frame_calls++;
    return __real_sws_scale_frame(c, dst, src);
}

/* ---- each thread made: with UnixLib's program default on (asked onto the workers) or off ---- */
static int made_on, made_off, first_on = -1;   /* first_on: the first made since reset (-1 none) */
int __real_pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg);
int __wrap_pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg)
{
    if (first_on < 0)
        first_on = default_on == 1;
    if (default_on == 1)
        made_on++;
    else
        made_off++;
    return __real_pthread_create(t, a, fn, arg);
}

static long cpus = 1;                 /* what sysconf says (workers + 1 with MWC) */
long __real_sysconf(int name);
long __wrap_sysconf(int name)
{
    return name == _SC_NPROCESSORS_ONLN ? cpus : __real_sysconf(name);
}

#define PICS 24
/* An MD5 of the picture reelcore would draw now, into OUT */
static void picture_md5(ReelCore *v, uint8_t *pic, char out[33])
{
    uint8_t sum[16];
    memset(pic, 0, 160 * 90 * 4);
    reelcore_draw_pixels(v, pic, 160 * 4, 160, 90, 0, REELCORE_STRETCH);
    av_md5_sum(sum, pic, 160 * 90 * 4);
    for (int j = 0; j < 16; j++)
        sprintf(out + 2 * j, "%02x", sum[j]);
}

/* The next picture into OUT; 0 at the end */
static int next_picture(ReelCore *v, uint8_t *pic, char out[33])
{
    for (int i = 0; i < 4000; i++) {
        int r = reelcore_update(v);
        fake_time += 0.02;
        if (r == REELCORE_NEW_FRAME) {
            picture_md5(v, pic, out);
            return 1;
        }
        if (r == REELCORE_END)
            return 0;
    }
    return 0;
}

/* Plays PATH: an MD5 of each of the first PICS pictures and of the first
   after a seek half way; Media info into INFO. Returns the video
   decoder's threads. */
static int play(const char *path, char md5[PICS + 1][33], char *info, int infosize)
{
    ReelCore *v = reelcore_open(path, REELCORE_NO_AUDIO);
    uint8_t *pic = malloc(160 * 90 * 4);
    ReelCoreStats st;
    CHECK(v != NULL, "can't open %s", path);
    for (int i = 0; i <= PICS; i++)
        md5[i][0] = 0;
    if (!v || !pic) {
        free(pic);
        return -1;
    }
    for (int i = 0; i < PICS && next_picture(v, pic, md5[i]); i++)
        ;
    reelcore_seek(v, reelcore_duration(v) / 2);
    next_picture(v, pic, md5[PICS]);
    reelcore_stats(v, &st);
    if (info)
        reelcore_media_info(v, info, infosize);
    reelcore_close(v);
    free(pic);
    return st.threads;
}

/* ---- conversions: the same pictures with one thread and with several ---- */
#define CONV_PICS 6
typedef struct {
    const char *file;                     /* in SAMPLES */
    int w, h;                             /* drawn this size */
    int yuv;                              /* reelcore_draw_yuv420 (the overlay), else RGB */
    int deint;                            /* REELCORE_DEINT_ON */
} Conversion;
static const Conversion conversions[] = {
    { "vp9_640_360.webm",       640, 360, 0, 0 },   /* RGB 1:1 */
    { "h264_10bit_640_360.mkv", 640, 360, 0, 0 },   /* 10-bit, narrowed, RGB 1:1 */
    { "h264_10bit_640_360.mkv", 400, 226, 0, 0 },   /* and scaled */
    { "h264_422_640_360.mkv",   640, 360, 1, 0 },   /* 4:2:2 to 4:2:0, 1:1 */
    { "h264_422_640_360.mkv",   320, 180, 1, 0 },   /* and halved */
    { "mv_mpeg2_il.mpg",        352, 288, 0, 1 },   /* interlaced: yadif */
};
#define N_CONV ((int)(sizeof(conversions) / sizeof(conversions[0])))

/* MD5s of the first CONV_PICS pictures of each conversion; the threads
   the last conversion and deinterlacing had, the most of each seen */
/* REELCORE_ONE_CORE (Reel converting straight into screen memory): the
   same pixels, on the calling core (sws_scale, not in bands) */
static int one_core_draws, one_core_diff;

static void convert_all(const char *dir, char md5[N_CONV][CONV_PICS][33], int *conv_threads, int *deint_threads)
{
    *conv_threads = *deint_threads = 0;
    for (int c = 0; c < N_CONV; c++) {
        const Conversion *k = &conversions[c];
        char path[512];
        size_t size = (size_t)k->w * k->h * 4;
        uint8_t *pic = malloc(size);
        ReelCore *v;
        int n = 0;
        snprintf(path, sizeof(path), "%s/%s", dir, k->file);
        for (int i = 0; i < CONV_PICS; i++)
            md5[c][i][0] = 0;
        v = reelcore_open(path, REELCORE_NO_AUDIO);
        CHECK(v && pic, "can't open %s", path);
        if (!v || !pic) {
            free(pic);
            continue;
        }
        if (k->deint)
            reelcore_set_deinterlace(v, REELCORE_DEINT_ON);
        for (int i = 0; i < 4000 && n < CONV_PICS; i++) {
            int r = reelcore_update(v);
            fake_time += 0.02;
            if (r == REELCORE_END)
                break;
            if (r != REELCORE_NEW_FRAME)
                continue;
            memset(pic, 0, size);
            if (k->yuv) {
                uint8_t *planes[3] = { pic, pic + k->w * k->h, pic + k->w * k->h * 5 / 4 };
                int pitch[3] = { k->w, k->w / 2, k->w / 2 };
                reelcore_draw_yuv420(v, planes, pitch, k->w, k->h, NULL);
            } else {
                uint8_t *one = malloc(size);
                reelcore_draw_pixels(v, pic, k->w * 4, k->w, k->h, 0, REELCORE_STRETCH);
                if (one) {
                    memset(one, 0, size);
                    reelcore_draw_pixels(v, one, k->w * 4, k->w, k->h, 0, REELCORE_STRETCH | REELCORE_ONE_CORE);
                    one_core_draws++;
                    one_core_diff += memcmp(one, pic, size) != 0;
                    free(one);
                }
            }
            {
                uint8_t sum[16];
                av_md5_sum(sum, pic, (int)size);
                for (int j = 0; j < 16; j++)
                    sprintf(md5[c][n] + 2 * j, "%02x", sum[j]);
            }
            n++;
        }
        {
            ReelCoreStats st;
            reelcore_stats(v, &st);
            if (st.convert_threads > *conv_threads)
                *conv_threads = st.convert_threads;
            if (st.deinterlace_threads > *deint_threads)
                *deint_threads = st.deinterlace_threads;
        }
        reelcore_close(v);
        free(pic);
    }
}

static int same(char a[PICS + 1][33], char b[PICS + 1][33])
{
    for (int i = 0; i <= PICS; i++)
        if (!a[i][0] || strcmp(a[i], b[i]))
            return 0;
    return 1;
}

/* ---- a file read through callbacks (reelcore_open_io) ---- */
static int io_read(void *opaque, uint8_t *buf, int size)
{
    size_t n = fread(buf, 1, size, (FILE *)opaque);
    return n ? (int)n : 0;            /* 0: the end */
}
static int64_t io_seek(void *opaque, int64_t off, int whence)
{
    FILE *f = opaque;
    if (whence == REELCORE_SEEK_SIZE) {
        long at = ftell(f), size;
        fseek(f, 0, SEEK_END);
        size = ftell(f);
        fseek(f, at, SEEK_SET);
        return size;
    }
    return fseek(f, (long)off, whence) == 0 ? ftell(f) : -1;
}

int main(int argc, char **argv)
{
    static char md5_1[PICS + 1][33], md5_4[PICS + 1][33], md5_av1_1[PICS + 1][33], md5_av1[PICS + 1][33];
    static char info[8192];
    int t;
    static char conv1[N_CONV][CONV_PICS][33], conv4[N_CONV][CONV_PICS][33];
    if (argc != 5) {
        fprintf(stderr, "usage: cores_test VP9.webm AV1.mkv H264.mp4 SAMPLES\n");
        return 2;
    }

    /* not asked: one thread, as before */
    t = play(argv[1], md5_1, NULL, 0);
    printf("  not asked: VP9 %d thread%s\n", t, t == 1 ? "" : "s");
    CHECK(t == 1, "without reelcore_use_cores the VP9 decoder has %d threads, not 1", t);
    t = play(argv[2], md5_av1_1, NULL, 0);
    CHECK(t == 1, "without reelcore_use_cores dav1d has %d threads, not 1", t);

    /* the program can't be opted in (no MWC calls that work): one core */
    cpus = 4;
    default_result = -1;
    t = reelcore_use_cores();
    printf("  opting in refused: %d core%s\n", t, t == 1 ? "" : "s");
    CHECK(t == 1, "with pthread_mwc_default_np failing, reelcore_use_cores gave %d, not 1", t);

    /* MWC not loaded: UnixLib says one processor */
    cpus = 1;
    default_result = 0;
    default_calls = 0;
    t = reelcore_use_cores();
    CHECK(t == 1 && default_calls == 1 && default_on == 1, "without MWC: %d cores (pthread_mwc_default_np called %d, with %d)",
          t, default_calls, default_on);
    t = play(argv[1], md5_4, NULL, 0);
    CHECK(t == 1, "without MWC the VP9 decoder has %d threads, not 1", t);

    /* MWC: 3 workers and the program's own core */
    cpus = 4;
    t = reelcore_use_cores();
    printf("  with MWC: %d cores\n", t);
    CHECK(t == 4, "with MWC (sysconf 4) reelcore_use_cores gave %d, not 4", t);
    t = play(argv[1], md5_4, info, sizeof(info));
    printf("  VP9: %d threads, the pictures %s as with one thread (before and after a seek)\n", t,
           same(md5_1, md5_4) ? "the same" : "NOT the same");
    CHECK(t == 4, "with 4 cores the VP9 decoder has %d threads, not 4", t);
    CHECK(same(md5_1, md5_4), "VP9 with 4 threads: not the same pictures as with one");
    {
        const char *d = strstr(info, "Decoder\t");
        char line[128] = "";
        if (d)
            sscanf(d, "Decoder\t%127[^\n]", line);
        printf("  Media info: Decoder %s\n", line);
        CHECK(strstr(line, "4 threads (MWC"), "Media info's Decoder line doesn't say 4 threads on MWC: \"%s\"", line);
    }
    t = play(argv[2], md5_av1, NULL, 0);
    printf("  AV1 (dav1d): %d threads, the pictures %s\n", t, same(md5_av1_1, md5_av1) ? "the same" : "NOT the same");
    CHECK(t == 3, "with 4 cores dav1d has %d threads, not 3", t);
    CHECK(same(md5_av1_1, md5_av1), "AV1 with 3 threads: not the same pictures as with one");

    /* a stream through callbacks: the reader on the program's own core */
    {
        FILE *f = fopen(argv[3], "rb");
        ReelCoreIO io = { f, io_read, io_seek, NULL, argv[3] };
        ReelCore *v;
        int pics = 0;
        home_threads = 0;
        CHECK(f != NULL, "can't open %s", argv[3]);
        if (f && (v = reelcore_open_io(&io, NULL, REELCORE_NO_AUDIO)) != NULL) {
            for (int i = 0; i < 4000 && pics < 5; i++) {
                if (reelcore_update(v) == REELCORE_NEW_FRAME)
                    pics++;
                fake_time += 0.02;
            }
            reelcore_close(v);
        } else
            CHECK(0, "reelcore_open_io failed");
        printf("  through callbacks: %d pictures; %d thread%s kept on the program's own core\n", pics, home_threads,
               home_threads == 1 ? "" : "s");
        CHECK(pics == 5, "through callbacks: %d pictures", pics);
        CHECK(home_threads >= 1, "the reader thread wasn't kept on the program's own core");
        if (f)
            fclose(f);
    }
    /* the conversions, with one core and with 4 */
    {
        int ct1, dt1, ct4, dt4, sc1, sf1, sc4, sf4;
        cpus = 1;
        reelcore_use_cores();
        scale_calls = scale_frame_calls = 0;
        convert_all(argv[4], conv1, &ct1, &dt1);
        sc1 = scale_calls;
        sf1 = scale_frame_calls;
        cpus = 4;
        reelcore_use_cores();
        scale_calls = scale_frame_calls = 0;
        one_core_draws = one_core_diff = 0;
        convert_all(argv[4], conv4, &ct4, &dt4);
        sc4 = scale_calls;
        sf4 = scale_frame_calls;
        printf("  conversions with one core: swscale %d thread%s (%d sws_scale, %d sws_scale_frame), yadif %d; "
               "with 4: %d (%d, %d), yadif %d\n", ct1, ct1 == 1 ? "" : "s", sc1, sf1, dt1, ct4, sc4, sf4, dt4);
        CHECK(ct1 == 1 && dt1 == 1 && sf1 == 0 && sc1 > 0, "with one core the conversions weren't as before");
        CHECK(ct4 == 4 && dt4 == 4, "with 4 cores swscale had %d threads and yadif %d, not 4", ct4, dt4);
        printf("  with 4 cores, REELCORE_ONE_CORE: %d drawings, %d different, %d sws_scale\n", one_core_draws, one_core_diff, sc4);
        CHECK(sc4 == one_core_draws && one_core_draws > 0 && sf4 > 0,
              "with 4 cores swscale was asked %d times one-threaded (sws_scale; want %d, the REELCORE_ONE_CORE drawings), %d threaded",
              sc4, one_core_draws, sf4);
        CHECK(!one_core_diff, "REELCORE_ONE_CORE: %d of %d drawings not the same", one_core_diff, one_core_draws);
    }
    for (int c = 0; c < N_CONV; c++) {
        const Conversion *k = &conversions[c];
        int ok = conv1[c][0][0] != 0, n = 0;
        for (int i = 0; i < CONV_PICS; i++) {
            if (conv1[c][i][0])
                n++;
            if (strcmp(conv1[c][i], conv4[c][i]))
                ok = 0;
        }
        printf("  %s to %s %dx%d%s: %d pictures, %s with 4 cores\n", k->file, k->yuv ? "4:2:0" : "RGB", k->w, k->h,
               k->deint ? ", deinterlaced" : "", n, ok ? "the same" : "NOT the same");
        CHECK(ok && n == CONV_PICS, "%s to %dx%d%s: not the same pictures with 4 cores (or too few)", k->file, k->w, k->h,
              k->deint ? " deinterlaced" : "");
    }
    /* only reelcore's own threads: the default on just while it makes them.
       Each kind counted alone: the decoder's at the open, swscale's at the
       first drawing, yadif's at the first interlaced picture's update. */
    {
        int n, dec_on, dec_off, sws_on, sws_off, yad_on, yad_off, reader_on;
        char path[512];
        uint8_t *pic = malloc(640 * 360 * 4);
        ReelCore *v;
        cpus = 4;
        n = reelcore_use_cores_decoding();
        printf("  decoding only: %d cores, the program default %s afterwards\n", n, default_on == 0 ? "off" : "ON");
        CHECK(n == 4 && default_on == 0, "reelcore_use_cores_decoding: %d cores, the default left %d", n, default_on);

        made_on = made_off = 0;
        v = reelcore_open(argv[1], REELCORE_NO_AUDIO);                   /* VP9: the decoder's threads */
        dec_on = made_on, dec_off = made_off;
        for (int i = 0; v && i < 400 && reelcore_update(v) != REELCORE_NEW_FRAME; i++)
            fake_time += 0.02;
        made_on = made_off = 0;
        if (v && pic)
            reelcore_draw_pixels(v, pic, 400 * 4, 400, 226, 0, REELCORE_STRETCH);   /* swscale's */
        sws_on = made_on, sws_off = made_off;
        if (v)
            reelcore_close(v);

        snprintf(path, sizeof(path), "%s/mv_mpeg2_il.mpg", argv[4]);
        v = reelcore_open(path, REELCORE_NO_AUDIO);
        made_on = made_off = 0;
        if (v) {
            reelcore_set_deinterlace(v, REELCORE_DEINT_ON);
            for (int i = 0; i < 400 && reelcore_update(v) != REELCORE_NEW_FRAME; i++)   /* yadif's */
                fake_time += 0.02;
        }
        yad_on = made_on, yad_off = made_off;
        if (v)
            reelcore_close(v);

        made_on = made_off = 0;
        first_on = -1;
        {
            FILE *f = fopen(argv[3], "rb");
            ReelCoreIO io = { f, io_read, io_seek, NULL, argv[3] };
            v = f ? reelcore_open_io(&io, NULL, REELCORE_NO_AUDIO) : NULL;
            reader_on = first_on;         /* the reader, made first (then, on it, the decoder's) */
            if (v)
                reelcore_close(v);
            if (f)
                fclose(f);
        }
        free(pic);
        printf("  decoding only, threads made with the default on/off: the decoder's %d/%d, swscale's %d/%d, "
               "yadif's %d/%d; the reader %s; the default %s afterwards\n", dec_on, dec_off, sws_on, sws_off, yad_on,
               yad_off, reader_on == 1 ? "on" : reader_on == 0 ? "off" : "?", default_on == 0 ? "off" : "ON");
        CHECK(dec_on >= 3 && dec_off == 0, "decoding only: the decoder's threads made %d on, %d off", dec_on, dec_off);
        CHECK(sws_on >= 3 && sws_off == 0, "decoding only: swscale's threads made %d on, %d off", sws_on, sws_off);
        CHECK(yad_on >= 3 && yad_off == 0, "decoding only: yadif's threads made %d on, %d off", yad_on, yad_off);
        CHECK(reader_on == 0, "decoding only: the reader wasn't made with the default off (%d)", reader_on);
        CHECK(default_on == 0, "decoding only: the default left on");
    }
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return !!fails;
}
