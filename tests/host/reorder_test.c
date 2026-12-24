/*
 * H.264 whose header says it reorders fewer pictures than it does (FFmpeg
 * patch 0038): FFmpeg's decoder dropped those that came out of order, up to
 * half the pictures, with nothing counted as late or skipped (looked for
 * after Strada's report of 25 pictures a second from a 50 a second stream
 * on the ARMX6, 23 Dec 2026).
 *
 *   reorder_test GOOD LIAR FRAMES [RIGHT...]
 *   GOOD: a clip with B-frames, FRAMES pictures; LIAR: the same clip, its
 *   SPS saying one picture fewer reordered (h264_reorder_lie.py); RIGHT:
 *   more clips whose headers are right.
 *
 *   - LIAR gives as many pictures as GOOD but the few before the first
 *     one is found out, in order, and the decoder says so once.
 *   - GOOD and each RIGHT: every picture, and nothing said.
 *   - reelcore_stats' given, given_skipping and reorder add up.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "reelcore.h"
#include "fake_sdl_gl.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int said;
static void log_line(int level, const char *line)
{
    (void)level;
    said += strstr(line, "The stream says it reorders") != NULL;
}

/* Every picture of PATH played: ST at the end; pictures out of order */
static int play(const char *path, ReelCoreStats *st)
{
    ReelCore *v = reelcore_open(path, REELCORE_NO_AUDIO);
    double last = -1;
    int r = 0, backwards = 0;
    memset(st, 0, sizeof(*st));
    said = 0;
    if (!v) {
        CHECK(0, "can't open %s", path);
        return 0;
    }
    while (r != REELCORE_END && r >= 0) {
        r = reelcore_update(v);
        if (r == REELCORE_NEW_FRAME) {
            backwards += reelcore_position(v) <= last;
            last = reelcore_position(v);
        }
        fake_time += 0.004;
    }
    reelcore_stats(v, st);
    reelcore_close(v);
    printf("  %s: %u given (%u while skipping), %u decoded, %u shown, %d out of order, reorder %d, said %d\n",
           strrchr(path, '/') ? strrchr(path, '/') + 1 : path, st->given, st->given_skipping, st->decoded, st->shown,
           backwards, st->reorder, said);
    CHECK(!backwards, "%s: %d pictures out of order", path, backwards);
    CHECK(!st->given_skipping, "%s: %u packets given while skipping", path, st->given_skipping);
    return 1;
}

int main(int argc, char **argv)
{
    ReelCoreStats st;
    unsigned frames = argc > 3 ? atoi(argv[3]) : 0;
    if (argc < 4)
        return 1;
    reelcore_set_log(log_line, 1);
    play(argv[1], &st);
    CHECK(st.decoded == frames && st.given == frames && st.reorder == 2 && !said,
          "a right header: %u of %u decoded, reorder %d, said %d", st.decoded, frames, st.reorder, said);
    play(argv[2], &st);
    CHECK(st.decoded + 2 >= frames && st.given == frames && st.reorder == 2,
          "a wrong header: %u of %u decoded, reorder %d", st.decoded, frames, st.reorder);
    CHECK(said >= 1 && said <= 2, "a wrong header: said %d times", said);     /* (once more by the probe) */
    for (int i = 4; i < argc; i++) {
        play(argv[i], &st);
        CHECK(st.decoded == st.given && !said, "%s, a right header: %u given, %u decoded, said %d", argv[i], st.given,
              st.decoded, said);
    }
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return !!fails;
}
