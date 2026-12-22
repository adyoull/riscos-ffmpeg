/*
 * reelcore with some of the sound missing from the file (a recording that
 * lost packets, sound that starts late): the picture and the sound stay
 * together. The sound is the clock and is counted by its samples, so
 * before (Reel 0.1.32) the pictures were late by the length of the gap,
 * from the gap until a seek.
 *
 *   sound_lost_test LOST LATE JUMP
 * Each file: 12 s of 25 pictures a second, a tone from 6 s of the file on
 * and near silence before it.
 *   LOST: no sound packets from 2 to 4 s
 *   LATE: the sound starts at 3 s
 *   JUMP: two recordings joined: 6 s, then the times jump on by 1000 s
 *         (no tone looked for: the pictures after it are)
 */
#include <stdio.h>
#include <stdint.h>
#include <math.h>
#include <SDL.h>
#include "reelcore.h"
#include "fake_sdl_gl.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* where in the sound given to the device the tone starts (seconds) */
static double samples, tone_at;
int __real_SDL_QueueAudio(SDL_AudioDeviceID d, const void *p, Uint32 bytes);
int __wrap_SDL_QueueAudio(SDL_AudioDeviceID d, const void *p, Uint32 bytes)
{
    const int16_t *s = p;
    double rate = fake_audio_bps() / 4;
    for (unsigned i = 0; i < bytes / 4; i++)
        if (tone_at < 0 && abs(s[2 * i]) > 1500)
            tone_at = (samples + i) / rate;
    samples += bytes / 4;
    return __real_SDL_QueueAudio(d, p, bytes);
}

typedef struct { int shown, end; double first, last, longest; unsigned late; } run_t;

/* FILE played from SEEK (or its start: < 0) at SPEED for up to SECONDS */
static run_t play(const char *file, double seek, double speed, double seconds)
{
    run_t r = { .first = -1, .last = -1 };
    ReelCoreStats st;
    ReelCore *v = reelcore_open(file, 0);
    double t0 = fake_time, seen;
    CHECK(v != NULL, "open %s", file);
    if (!v)
        return r;
    if (speed != 1)
        reelcore_set_speed(v, speed);
    if (seek >= 0)
        reelcore_seek(v, seek);
    samples = 0;
    tone_at = -1;
    for (seen = fake_time; fake_time - t0 < seconds; fake_time += 0.005) {
        int u = reelcore_update(v);
        if (u == REELCORE_END) {
            r.end = 1;
            break;
        }
        if (u != REELCORE_NEW_FRAME)
            continue;
        r.last = reelcore_position(v);
        if (r.first < 0)
            r.first = r.last;
        else if (fake_time - seen > r.longest)
            r.longest = fake_time - seen;     /* (without a new picture) */
        seen = fake_time;
        r.shown++;
    }
    reelcore_stats(v, &st);
    r.late = st.late;
    reelcore_close(v);
    return r;
}

int main(int argc, char **argv)
{
    run_t r;
    if (argc < 4)
        return 2;
    r = play(argv[1], -1, 1, 20);
    printf("  sound lost from 2 to 4 s: the tone of 6 s at %.2f s of the sound played; %d pictures shown, %u late\n", tone_at,
           r.shown, r.late);
    CHECK(fabs(tone_at - 6) < 0.1 && r.late < 5 && r.shown > 290 && r.end, "sound lost: tone at %.2f, %d shown, %u late, end %d",
          tone_at, r.shown, r.late, r.end);
    r = play(argv[1], -1, 1.5, 20);
    printf("  ... at speed 1.5: at %.2f s; %d shown, %u late\n", tone_at, r.shown, r.late);
    CHECK(fabs(tone_at - 6 / 1.5) < 0.15 && r.late < 10 && r.end, "speed 1.5: tone at %.2f, %u late, end %d", tone_at, r.late, r.end);
    r = play(argv[1], 3, 1, 20);
    printf("  ... after a seek to 3 s, in the gap: at %.2f s; first picture %.2f, %d shown, %u late\n", tone_at, r.first, r.shown,
           r.late);
    CHECK(fabs(tone_at - 3) < 0.1 && r.late < 5 && r.end, "seek into the gap: tone at %.2f, %u late, end %d", tone_at, r.late, r.end);
    r = play(argv[2], -1, 1, 20);
    printf("  sound from 3 s: the tone of 6 s at %.2f s; %d shown, %u late\n", tone_at, r.shown, r.late);
    CHECK(fabs(tone_at - 6) < 0.1 && r.late < 5 && r.shown > 290 && r.end, "sound late: tone at %.2f, %d shown, %u late, end %d",
          tone_at, r.shown, r.late, r.end);
    r = play(argv[3], -1, 1, 20);
    printf("  the times jumping 1000 s: %d shown, the last at %.2f s, %.2f s at most without one\n", r.shown, r.last, r.longest);
    CHECK(r.end && r.last > 1000 && r.longest < 1.0, "times jumping: end %d, last at %.2f, %.2f s without a picture", r.end,
          r.last, r.longest);
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return !!fails;
}
