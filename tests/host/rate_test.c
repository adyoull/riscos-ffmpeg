/*
 * The picture rate followed when a stream changes it part way (reelcore's
 * rate_note): a browser's stream goes from 25 pictures a second to 50 in one
 * Matroska stream (iPlayer in Strada, 24 Dec 2026), and reelcore kept to 25.
 *
 *   rate_test FILE FROM TO [FILE FROM TO...]
 *   Each played to the end: reelcore_stats' fps soon after the start and at
 *   the end (0: whatever it was at the start), and every picture shown.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "reelcore.h"
#include "fake_sdl_gl.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(int argc, char **argv)
{
    for (int i = 1; i + 2 < argc; i += 3) {
        ReelCore *v = reelcore_open(argv[i], REELCORE_NO_AUDIO);
        double from = atof(argv[i + 1]), to = atof(argv[i + 2]), first = 0;
        const char *name = strrchr(argv[i], '/') ? strrchr(argv[i], '/') + 1 : argv[i];
        ReelCoreStats st;
        int r = 0, changes = 0;
        double last;
        CHECK(v, "can't open %s", argv[i]);
        if (!v)
            continue;
        last = reelcore_frame_rate(v);
        while (r != REELCORE_END && r >= 0) {
            r = reelcore_update(v);
            fake_time += 0.004;
            changes += reelcore_frame_rate(v) != last;
            last = reelcore_frame_rate(v);
            if (!first && reelcore_position(v) > 0.5)
                first = last;
        }
        reelcore_stats(v, &st);
        reelcore_close(v);
        printf("  %s: %.3f a second, then %.3f, %d change%s; %u decoded, %u shown, %u late\n", name, first, st.fps, changes,
               changes == 1 ? "" : "s", st.decoded, st.shown, st.late);
        CHECK(!from || fabs(first - from) < 0.05, "%s: %.3f at the start, not %.3f", name, first, from);
        CHECK(fabs(st.fps - (to ? to : first)) < 0.05, "%s: %.3f at the end, not %.3f", name, st.fps, to ? to : first);
        CHECK(changes == (to && to != from), "%s: the rate changed %d times", name, changes);
        CHECK(st.shown == st.decoded, "%s: %u shown of %u", name, st.shown, st.decoded);
    }
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return !!fails;
}
