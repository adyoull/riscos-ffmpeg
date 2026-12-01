/*
 * reelcore_use_cores: the Raspberry Pi 4's worker cores through Multicore's
 * MWC module (UnixLib 5.0.3.13-rc9's pthread_mwc_default_np and
 * pthread_attr_setmwc_np, which reelcore reaches through weak references;
 * here this program's own, with sysconf wrapped for the processor count).
 *
 *   cores_test VP9.webm AV1.mkv H264.mp4
 *
 * - Without reelcore_use_cores, and when it finds one core or the program
 *   can't be opted in, every decoder has one thread, as before.
 * - With 4 cores: the VP9 decoder 4 threads, dav1d 3 (its best), and the
 *   pictures exactly as with one thread, before and after a seek; Media
 *   info says so.
 * - A stream read through callbacks: its reader thread is kept on the
 *   program's own core (pthread_attr_setmwc_np (attr, 0)), and plays.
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
    if (argc != 4) {
        fprintf(stderr, "usage: cores_test VP9.webm AV1.mkv H264.mp4\n");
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
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return !!fails;
}
