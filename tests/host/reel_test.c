/*
 * Host test of Reel (player/reel.c) with a scripted fake Wimp and the real
 * decoding (ffegl + FFmpeg), fake SDL audio and a fake clock. Built for
 * arm-linux and run under the trapping qemu by tests/host/run.sh.
 *
 *   reel_test CLIP_WITH_SOUND OTHER_CLIP
 *
 * The script: a file dropped on the icon bar icon opens the window at the
 * video's size and plays it (frames reach the sprite and are plotted,
 * clipped to the picture); the controls pause, seek (buttons, keys, the
 * position bar); full screen and back; a resize remakes the sprite; a second
 * file dropped on the window replaces the first; a directory is refused; a
 * double-clicked video (DataOpen) is claimed, other types aren't; closing
 * the window closes the video; Message_Quit quits. The playback options:
 * the volume bar (and the Choices file), speed, picture size, fast
 * decoding, A-B repeat, vsync; a playlist of two files and "carry on from
 * where it was stopped"; the mini player (above the icon bar, keep on top,
 * dragged somewhere else and remembered, double-click for the window).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../common/version.h"
#include <unistd.h>
#include <sys/stat.h>
#include <math.h>
#include "libavutil/log.h"
#include "kernel.h"
#include "reelcore.h"
#include "fake_sdl_gl.h"

int reel_main(int argc, char **argv);
ReelCore *reel_test_video(void);
int reel_test_opening_file(void);
#ifdef REEL_EGL
/* ReelEGL: the picture is a (fake) EGL surface; what was last shown is
   fake_shown, from eglSwapBuffers */
#include "fake_riscos.h"
#include <EGL/egl.h>
int reel_test_surface(int *w, int *h, int *full);
int reel_test_render(int *shown_w, int *shown_h, int *presented, int reset);
static const uint8_t *reel_test_sprite(int *w, int *h, int *rows)
{
    int full;
    if (!reel_test_surface(w, h, &full)) return NULL;
    *rows = *h;
    return fake_shown;
}
static const uint8_t *reel_test_picture(int *w, int *h, int *pitch)
{
    int rows;
    const uint8_t *p = reel_test_sprite(w, h, &rows);
    *pitch = *w * 4;
    return p;
}
#define PLOTS (plots + fake_swaps + fake_plots)
#define FRAMES_DRAWN fake_swaps
#else
const uint8_t *reel_test_sprite(int *w, int *h, int *rows);
const uint8_t *reel_test_picture(int *w, int *h, int *pitch);
#define PLOTS plots
#define FRAMES_DRAWN updates
#endif
int reel_test_fullscreen(void);
int reel_test_waiting(void);
int reel_test_pic_flags(void);
int reel_test_ab(double *a, double *b);
const char *reel_test_panel(void);
int reel_test_list(int *n);
int reel_test_mini(int *ontop);
int reel_test_deint(void);

static const char *clip1, *clip2, *clip3;         /* clip3: two sound tracks (optional) */
/* the pointer (OS_Byte 106, Wimp_GetPointerInfo) and system variables */
static int ptr_fake, ptr_fx, ptr_fy, ptr_fb, ptr_shape = 1, ptr_offs;
static char fvar_name[8][48], fvar_val[8][300];
static int fvar_n;
static int fvar_find(const char *n) { for (int i = 0; i < fvar_n; i++) if (!strcmp(fvar_name[i], n)) return i; return -1; }
static int fails, step;
static double vol_before_keys;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* Multicore (MWC_SetForwardWord) and the ARMX6's Portable_Speed2, faked:
   Reel's poll word is MWC's forward word (event 13 clears it), and the
   'slow' speed is held at 'fast' while a video plays, the user's put back
   at the end */
static volatile int *mwc_word;              /* given to MWC_SetForwardWord (0 at the end) */
static int mwc_given;                       /* ... a word given at all */
static int pw_polls, pw_sent, pw_cleared;   /* polls with it as the poll word; event 13 given; then cleared */
static int cpu_slow = 2, cpu_fast = 0;      /* Portable_Speed2's indices */
static int held_polls, put_back;            /* polls with 'slow' held at 'fast' (a video playing); the user's put back */
/* Other holders of 'slow' (as MWC build 83 does: hold only if slow != fast, put back only if still equal):
   after Reel's first put-back an 'MWC' holds it for 40 polls, then lets go; during Reel's third hold
   the user changes 'slow' to 1. Reel must never put a 'slow' back over someone else's change. */
static int mwc_holding, mwc_held_polls, mwc_done, mwc_saved;
static int user_changed, trampled, reheld;
static int no_mwc;      /* REEL_TEST_NO_MWC: neither MWC nor Portable_Speed2 (a Pi, or MWC not loaded): Reel the same */
static int speed_calls; /* Portable_Speed2 calls made anyway */

#define WIN 0x100
#define FULL 0x200
#define INFO 0x300                    /* the media info window */
#define MINI 0x400                    /* the mini player */
#define PROGINFO 0x500                /* About this program (Info on the icon bar menu) */
#define URLW 0x600                    /* the Open address window */
#define COVERW 0x700                  /* another task's window, put over the picture */
#define CHILD 0x800                   /* ReelEGL's GPU presentation: the picture's own window, nested */
#define SCR_W 1920                    /* pixels; eig 1 -> 3840 x 2160 OS units */
#define SCR_H 1080

static int created, opened_w, opened_h, win_x0, win_y1, full_open, win_open, nicons;
static int state[6][9];               /* window states: [0] WIN, [1] FULL, [2] INFO, [3] MINI, [4] URLW, [5] CHILD */
static int child_created, child_btype, child_open, child_parent, child_unnested;
static int info_created, info_open, info_updates, info_texts;
static char info_seen[8192];          /* what Wimp_TextOp drew in the info window */
static int drawing_info;
static int plots, plots_full, clip_ok = 1, updates, acks, reports, keys_passed, last_mask;
static int caret_win;

/* The screen (32bpp, SCR_W x SCR_H): OS_ReadVduVariables gives Reel its
   address, plots copy the sprite into it (clipped), and Reel may convert
   a picture straight into it. direct_changes: the screen changed with no
   plot since (a picture written straight in). A redraw after one plots
   the sprite (converted afresh) over it: the screen must not change then,
   or the picture went to the wrong place. */
static uint32_t *fake_fb;
static int clip_box[4];                         /* VDU 24's, OS units, inclusive */
static unsigned fb_hash, fb_plots_seen;
static int direct_changes, direct_since_plot, redraw_checks, redraw_moved;
static uint32_t *redraw_before;

static uint32_t *fb(void)
{
    if (!fake_fb)
        fake_fb = calloc((size_t)SCR_W * SCR_H, 4);
    return fake_fb;
}

static void fb_plot(const int *spr, int x, int y)
{
    int w = spr[4] + 1, rows = spr[5] + 1;
    const uint32_t *px = (const uint32_t *)(spr + spr[8] / 4);
    /* pixel (i, j) (j from the top) covers OS x + 2i, y + 2(rows - 1 - j) */
    for (int j = 0; j < rows; j++) {
        int yo = y + 2 * (rows - 1 - j), row = SCR_H - 1 - yo / 2;
        if (yo < clip_box[1] || yo > clip_box[3] || row < 0 || row >= SCR_H)
            continue;
        for (int i = 0; i < w; i++) {
            int xo = x + 2 * i;
            if (xo < clip_box[0] || xo > clip_box[2] || xo / 2 >= SCR_W || xo < 0)
                continue;
            fb()[(size_t)row * SCR_W + xo / 2] = px[(size_t)j * w + i];
        }
    }
}

static void fb_look(void)                       /* at each poll */
{
    unsigned h = 0;
    for (size_t k = 0; k < (size_t)SCR_W * SCR_H; k += 61)
        h = h * 31 + fb()[k];
    if (h != fb_hash && fb_plots_seen == (unsigned)plots) {
        direct_changes++;
        direct_since_plot = 1;
    }
    fb_hash = h;
    fb_plots_seen = plots;
}
static int icon_box[12][4], mini_box[12][4];
static int drag_win, drag_type;         /* the last Wimp_DragBox */
static int mini_created, mini_open, mini_nicons, mini_tops, main_w, main_h;
static int vsyncs, asks;
static double ab_lo, ab_hi;
static char choices_dir[64];
#ifdef REEL_EGL
#define APP_NAME "ReelEGL"
#else
#define APP_NAME "Reel"
#endif

/* the window menu (reel.c's WM_*) */
enum { M_INFO, M_STATS, M_FULL, M_MINI, M_ONTOP, M_SIZE, M_PIC, M_DEINT, M_SPEED, M_TRACK, M_SUBS, M_CHAP, M_LIST, M_AB, M_LOOP, M_FAST, M_VSYNC, M_HWACCEL,
#ifdef REEL_EGL
       M_GPU,
#endif
       M_CLOSE };
static char title[64];
static int *title_ptr;
static int proginfo_made, proginfo_icons, bar_info_sub = -99;
static char proginfo_seen[512];     /* "Name:=Reel|Purpose:=..|" from the window's icons */
static int proginfo_fields;         /* values in display fields (grey, "R2" slabbed in), as other programs' */
static char pic_menu_seen[256];     /* the Picture submenu's items, "Fit|Fill (crop)|..." */

static int *st(int w) { return state[w == FULL ? 1 : w == INFO ? 2 : w == MINI ? 3 : w == URLW ? 4 : w == CHILD ? 5 : 0]; }
#ifdef REEL_EGL
/* (fake EGL: the size of a GPU surface's window, in pixels: eig 1) */
static void gpu_size(int w, int *pw, int *ph) { *pw = (st(w)[3] - st(w)[1]) / 2; *ph = (st(w)[4] - st(w)[2]) / 2; }
#endif

/* web addresses (REEL_TEST_URL: tests/host/httpserve.py serving the clip and
   its video-only and sound-only copies) */
static const char *base_url;
static int url_created, url_open, url_nicons, msg_refs = 1000, url_autoredraw;
static int full_ext[4];             /* the full screen window's extent, as last set (Wimp_SetExtent) */
static char *url_field;                 /* the address field's text (the icon's buffer) */
static char *url_label_text;            /* the label above it (icon 0's buffer) */
static ReelCore *hls_before;

/* A query as long as a googlevideo address's (about 3000 characters, the
   last of them "sig=...END"): the whole of it must reach the server
   (run.sh looks for it in the server's log) */
static const char *long_query(void)
{
    static char q[3200];
    if (!q[0]) {
        int n = snprintf(q, sizeof(q), "expire=1790000000&ei=AbCdEf&ip=192.0.2.1&id=o-AbC&itag=136&source=youtube&sig=");
        while (n < 2990) q[n++] = (char)('A' + n % 26);
        strcpy(q + n, "END");
    }
    return q;
}            /* what played before the saved HLS playlist */
static int sent_action, sent_code, sent_to, sent_my_ref, sent_your_ref, sent_flags, sent_win, sent_icon;
static char sent_name[256];
static int other_copy;                    /* another copy running: its task handle (the start-up check) */
static char scrap[64];
static char last_report[256];

/* a fake VideoOverlay module (off until the overlay phases) */
static int ovl_present, ovl_create_fail, ovl_map_fail_from = 99, ovl_creates, ovl_destroys, ovl_id, ovl_banks;
static int ovl_sel[16], ovl_displays, ovl_shown = -1, ovl_redraws, ovl_window, ovl_scale[2], ovl_pos[6];
static int ovl_fw, ovl_fh, ovl_unmapped = 1;
static uint8_t *ovl_buf[3];
static int ovl_arr[3][6];
static int cover_on;                  /* COVERW is open over the picture */
static int fake_vsync;
static int last_poll_idle;               /* the poll now was Wimp_PollIdle */
static int full_updates, full_upd[4];     /* Wimp_UpdateWindow on the full screen window: how many, the last box */
static int log_flushes;                   /* fflush (Reel's log: tests/host/run.sh sets Reel$Log) */
int __real_fflush(FILE *f);
int __wrap_fflush(FILE *f)
{
    if (f && f != stdout && f != stderr)
        log_flushes++;
    return __real_fflush(f);
}
static int vsync_held = -1;             /* >= 0: the vsync counter stands still at this */
static int ovl_last_vsync = -1, ovl_same_vsync;   /* two switches before one vsync: it would tear */
static int vsync_now(void) { return vsync_held >= 0 ? vsync_held : (fake_vsync + (int)(fake_time * 60)) & 0xFF; }

/* Choices: what Reel saved */
static int choices_has(const char *want)
{
    char path[128], buf[2048];
    size_t n;
    FILE *f;
    snprintf(path, sizeof(path), "%s/Choices", choices_dir);
    if (!(f = fopen(path, "r")))
        return 0;
    n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = 0;
    fclose(f);
    return strstr(buf, want) != NULL;
}

static void message(int *b, int action, int window, int icon, int type, const char *name)
{
    memset(b, 0, 256);
    b[0] = 256; b[1] = 0x777; b[2] = 99; b[4] = action;
    b[5] = window; b[6] = icon; b[10] = type;
    strcpy((char *)&b[11], name);
}

static void click(int *b, int x, int y, int buttons, int window, int icon)
{
    b[0] = x; b[1] = y; b[2] = buttons; b[3] = window; b[4] = icon;
}

/* screen x of work area x in the window */
static int sx(int w, int wx) { return st(w)[1] - st(w)[5] + wx; }

static int nulls;                     /* null events left to deliver in this phase */
static int idle_polls;
static int phase;
static int next_is_null(void);

static int script(int *b)
{
    /* each case returns the event code, having filled b */
    switch (step++) {
    case 0:  click(b, 1000, 40, 2, -2, 1); return 6;                   /* Menu on the icon bar icon */
    case 1:  b[0] = 0; b[1] = -1; return 9;                           /* Info (its window is the submenu) */
    case 2:  message(b, 3, -2, 1, 0xBF8, clip1); return 18;           /* drop on the icon bar */
    case 3:  nulls = 60; /* fallthrough */
    default: break;
    }
    return -1;
}

/* the phases after the first drop */
enum { P_PLAY1, P_VOLUME, P_SPEED, P_SPEEDPLAY, P_SPEEDBACK, P_PICFILL, P_PICFIT, P_DEINT, P_FAST, P_AB, P_ABPLAY, P_ABOFF, P_ABLATE,
       P_INFO, P_INFOPLAY, P_INFOCLOSE, P_PANEL, P_PANELOFF, P_PAUSE, P_PAUSED, P_PAUSEDSEEK, P_RESUME, P_PLAY2, P_SEEKBAR, P_PLAY3, P_FULL, P_PLAYFULL, P_PTRHIDE,
       P_FULLWAIT, P_LOGFLUSH, P_VSYNCOFF, P_UNFULL, P_RESIZE, P_RENDER, P_GRIP, P_SIZEHALF, P_SIZEFIT, P_SIZEACTUAL, P_SIZE180, P_PLAY4, P_DROP2, P_PLAY5, P_LIST,
       P_MINI, P_MINIPLAY, P_ONTOP, P_MINIMOVE, P_MINIGRIP, P_MINIBACK, P_DIR, P_OPEN_OTHER, P_OPEN_VIDEO, P_PLAY6, P_SUBDROP, P_SUBHIDE, P_SUBSHOW, P_SUBNEXT, P_STEP, P_STEPPLAY, P_OVLREFUSE, P_OVLMODE, P_OVLPLAY, P_OVLWAIT, P_OVLREDRAW, P_OVLCOVER, P_OVLUNCOVER,
       P_OVLPAUSE, P_OVLRESUME, P_OVLFEWER, P_OVLEGLOFF, P_OVLOFF,
       P_GPUON, P_GPUWAPLAY, P_GPUOLDMESA, P_GPUPLAY, P_GPUCLICK, P_GPUREDRAW, P_GPUFULL, P_GPUFULLREDRAW, P_GPUUNFULL, P_GPUNOPRES, P_GPUOFF, P_URL, P_URLOPENING, P_URLPLAY, P_CLOSE, P_URLFILE,
       P_URLFILEOPENING, P_URLFILEFULL, P_URLFILEPLAY, P_URLBAD, P_HLSREL, P_HLSRELOPENING, P_ARGURL, P_CLOSE2, P_SOUNDKEY, P_TYPES, P_VOLKEYS, P_FULLSTART,
       P_SUBSBESIDE, P_SUBCS, P_SUBCSAUTO, P_QUIT };
static int phase = -1, phase_step;
/* the phases that play (deliver nulls) */
static int next_is_null(void)
{
    return phase == P_PLAY1 || phase == P_PLAY2 || phase == P_PLAY3 || phase == P_PLAYFULL || phase == P_PLAY4 ||
           phase == P_PLAY5 || phase == P_PLAY6 || phase == P_SUBDROP || phase == P_SUBHIDE || phase == P_SUBSHOW || phase == P_SUBNEXT || phase == P_STEPPLAY || phase == P_INFOPLAY || phase == P_PANEL || phase == P_PANELOFF || phase == P_SPEEDPLAY || phase == P_AB ||
           phase == P_ABPLAY || phase == P_MINIPLAY || phase == P_ONTOP || phase == P_URLPLAY || phase == P_URLFILEPLAY ||
           phase == P_URLOPENING || phase == P_URLFILEOPENING || phase == P_HLSRELOPENING || phase == P_OVLREFUSE || phase == P_OVLPLAY || phase == P_OVLWAIT ||
           phase == P_OVLCOVER || phase == P_OVLUNCOVER || phase == P_OVLRESUME || phase == P_OVLFEWER ||
           phase == P_OVLOFF || phase == P_OVLMODE || phase == P_OVLEGLOFF || phase == P_GPUON || phase == P_GPUPLAY ||
           phase == P_GPUWAPLAY || phase == P_GPUOLDMESA ||
           phase == P_GPUFULL || phase == P_GPUUNFULL || phase == P_GPUNOPRES || phase == P_GPUOFF;
}

/* The picture (sprite or surface) holds the current frame as reelcore
   draws it with the picture size chosen */
static void check_picture(const char *what)
{
    int w, h, pitch, bad = 0;
    const uint8_t *px = reel_test_picture(&w, &h, &pitch);
    uint8_t *want = malloc((size_t)w * h * 4);
    reelcore_draw_pixels(reel_test_video(), want, w * 4, w, h, 0, reel_test_pic_flags());
    for (int i = 0; px && i < w * h; i++)
        bad += memcmp(px + (size_t)(i / w) * pitch + (i % w) * 4, want + i * 4, 3) != 0;
    CHECK(px && !bad, "%s: picture %dx%d, %d pixels differ", what, w, h, bad);
    free(want);
}

static void key_event(int *b, int w, int k) { memset(b, 0, 28); b[0] = w; b[6] = k; }

/* Opens the window menu on window w (steps 0, 1 of a phase), then chooses
   item a (submenu item s, or -1) */
#define MENU_PICK(w, a, s) do { \
        if (phase_step == 0) { phase_step++; click(b, sx(w, 100), st(w)[2] + 100, 2, w, -1); return 6; } \
        if (phase_step == 1) { phase_step++; b[0] = (a); b[1] = (s); b[2] = -1; return 9; } \
    } while (0)

static void pump(ReelCore *v, int n) { for (int i = 0; i < n; i++) { reelcore_update(v); fake_time += 0.01; } }
static double pos_before;

static int next_event(int *b)
{
    int ev;
    /* a file opens in the background (its decoder set up by a thread of
       reelcore's, in real time): nulls, the script's clock held, until
       it's open */
    if (reel_test_opening_file()) {
        usleep(1000);
        return 0;
    }
    if (phase < 0) {
        ev = script(b);
        if (ev >= 0)
            return ev;
        phase = P_PLAY1;
        phase_step = 0;
    }
    for (;;) {
        ReelCore *v = reel_test_video();
        switch (phase) {
        case P_PLAY1: case P_PLAY2: case P_PLAY3: case P_PLAYFULL: case P_PLAY4: case P_PLAY5: case P_PLAY6:
        case P_MINIPLAY: case P_URLPLAY: case P_URLFILEPLAY:
            if (!base_url && (phase == P_URLPLAY || phase == P_URLFILEPLAY))
                break;
            if (phase == P_URLPLAY && phase_step == 0) { phase_step++; key_event(b, WIN, 's'); return 8; }   /* stats on */
            if (phase == P_URLPLAY && phase_step == 41) {                 /* a web address: the network rows */
                CHECK(strstr(reel_test_panel(), "Connection Speed=") && strstr(reel_test_panel(), "Network Activity=") &&
                      strstr(reel_test_panel(), "Buffer Health=") && !strstr(reel_test_panel(), "Reading="),
                      "S, a web address: the network rows: %s", reel_test_panel());
                printf("  stats panel, web address: %s\n", reel_test_panel());
                phase_step++; key_event(b, WIN, 's'); return 8;           /* and off */
            }
            if (phase_step++ < 40 || (phase == P_URLPLAY && phase_step < 42)) {
                fake_time += 0.02;
                return 0;                                             /* null */
            }
            {   /* the picture holds the current frame, letterboxed, as reelcore draws it */
                char what[32];
                snprintf(what, sizeof(what), "phase %d", phase);
                check_picture(what);
            }
            break;
        case P_VOLUME:                                                /* a quarter of the way along the bar */
            if (phase_step++ == 0) {
                int x = icon_box[7][0] + 4 + (icon_box[7][2] - icon_box[7][0] - 8) / 4;
                click(b, sx(WIN, x), st(WIN)[2] + 30, 4, WIN, 7);
                return 6;
            }
            CHECK(fabs(reelcore_volume(v) - 0.0625) < 0.01, "volume %.3f (want a quarter, squared)", reelcore_volume(v));
            CHECK(icon_box[8][2] - icon_box[7][0] == 4 + (icon_box[7][2] - icon_box[7][0] - 8) / 4,
                  "volume fill to %d (bar %d-%d)", icon_box[8][2], icon_box[7][0], icon_box[7][2]);
            CHECK(choices_has("volume 0.250"), "the volume wasn't saved in Choices");
            break;
        case P_VOLKEYS:                                               /* + + -: the volume in steps, shown a moment */
            if (!v)
                break;                                                /* (a run with no video open by now) */
            if (phase_step == 0) vol_before_keys = sqrt(reelcore_volume(v));
            if (phase_step == 0 || phase_step == 1) { phase_step++; key_event(b, WIN, '+'); return 8; }
            if (phase_step == 2) {
                phase_step++;
                CHECK(fabs(reelcore_volume(v) - (vol_before_keys + 0.1) * (vol_before_keys + 0.1)) < 0.01,
                      "+ twice: volume %.3f (want %.2f squared)", reelcore_volume(v), vol_before_keys + 0.1);
                {
                    char want[32];
                    snprintf(want, sizeof(want), "Volume=%.0f%%", (vol_before_keys + 0.1) * 100);
                    CHECK(strstr(reel_test_panel(), want) != NULL, "+: the volume not shown ('%s', want %s)", reel_test_panel(), want);
                }
                key_event(b, WIN, '-');
                return 8;
            }
            if (phase_step == 3) {
                phase_step++;
                CHECK(fabs(reelcore_volume(v) - (vol_before_keys + 0.05) * (vol_before_keys + 0.05)) < 0.01,
                      "-: volume %.3f (want %.2f squared)", reelcore_volume(v), vol_before_keys + 0.05);
                {
                    char want[32];
                    snprintf(want, sizeof(want), "volume %.3f", vol_before_keys + 0.05);
                    CHECK(choices_has(want), "the volume from the keys wasn't saved (%s)", want);
                }
            }
            if (phase_step < 90) { phase_step++; fake_time += 0.02; return 0; }   /* 1.7 s */
            CHECK(reel_test_panel()[0] == 0, "the volume still shown after 1.7 s ('%s')", reel_test_panel());
            printf("  + and -: the volume in 5%% steps, shown on the picture for a moment\n");
            break;
        case P_FULLSTART:                                             /* the icon bar menu's Full screen at start */
            if (phase_step == 0) { phase_step++; click(b, 1000, 40, 2, -2, 1); return 6; }
            if (phase_step == 1) { phase_step++; b[0] = 4; b[1] = -1; return 9; }
            if (phase_step == 2) {
                phase_step++;
                CHECK(choices_has("full_screen_at_start 1"), "Full screen at start: not saved in Choices");
                CHECK(!reel_test_fullscreen(), "Full screen at start: the playing video went full screen");
                click(b, 1000, 40, 2, -2, 1);
                return 6;
            }
            if (phase_step == 3) { phase_step++; b[0] = 4; b[1] = -1; return 9; }
            CHECK(choices_has("full_screen_at_start 0"), "Full screen at start: not turned off again");
            break;
        case P_SPEED:
            MENU_PICK(WIN, M_SPEED, 5);                               /* 2x */
            CHECK(reelcore_speed(v) == 2.0, "speed %.2f (want 2)", reelcore_speed(v));
            break;
        case P_SPEEDPLAY:                                             /* 0.8 s at 2x: 1.6 s of the file */
            if (phase_step == 0) pos_before = reelcore_position(v);
            if (phase_step++ < 40) { fake_time += 0.02; return 0; }
            {
                double moved = reelcore_position(v) - pos_before;
                CHECK(moved > 1.2 && moved < 2.0, "2x: %.2f s of the file in 0.8 s", moved);
            }
            break;
        case P_SPEEDBACK:
            MENU_PICK(WIN, M_SPEED, 2);                               /* Normal */
            CHECK(reelcore_speed(v) == 1.0, "speed %.2f (want 1)", reelcore_speed(v));
            break;
        case P_PICFILL:
            MENU_PICK(WIN, M_PIC, 1);                                 /* Fill (crop) */
            CHECK(!strcmp(pic_menu_seen, "Fit|Fill (crop)|Original size|Stretch|"),
                  "the Picture submenu's items: %s (want Fit, Fill (crop), Original size, Stretch)", pic_menu_seen);
            CHECK(reel_test_pic_flags() == REELCORE_FILL, "picture flags %d (want fill)", reel_test_pic_flags());
            check_picture("fill");
            break;
        case P_PICFIT:
            MENU_PICK(WIN, M_PIC, 0);                                 /* Fit */
            CHECK(reel_test_pic_flags() == 0, "picture flags %d (want fit)", reel_test_pic_flags());
            check_picture("fit");
            break;
        case P_DEINT:                                                 /* Deinterlace: Off from the menu, then D: Auto */
            MENU_PICK(WIN, M_DEINT, 2);
            if (phase_step == 2) {
                CHECK(reel_test_deint() == REELCORE_DEINT_OFF && reelcore_deinterlace(v) == REELCORE_DEINT_OFF &&
                      choices_has("deinterlace Off"), "deinterlace off: %d, core %d", reel_test_deint(), reelcore_deinterlace(v));
                phase_step++;
                key_event(b, WIN, 'd');
                return 8;
            }
            CHECK(reel_test_deint() == REELCORE_DEINT_AUTO && reelcore_deinterlace(v) == REELCORE_DEINT_AUTO &&
                  choices_has("deinterlace Auto"), "D: deinterlace %d (want Auto)", reel_test_deint());
            break;
        case P_FAST:                                                  /* on, then off again */
            MENU_PICK(WIN, M_FAST, -1);
            if (phase_step == 2) {
                CHECK(reelcore_fast(v) == 1, "fast decode not on");
                phase_step++;
                click(b, sx(WIN, 100), st(WIN)[2] + 100, 2, WIN, -1);
                return 6;
            }
            if (phase_step == 3) { phase_step++; b[0] = M_FAST; b[1] = -1; return 9; }
            CHECK(reelcore_fast(v) == 0, "fast decode not off");
            break;
        case P_AB:                                                    /* A, 0.4 s, B */
            if (phase_step == 0) { phase_step++; key_event(b, WIN, 'a'); return 8; }
            if (phase_step <= 20) { phase_step++; fake_time += 0.02; return 0; }
            if (phase_step == 21) { phase_step++; key_event(b, WIN, 'a'); return 8; }
            {
                double a, bb;
                int ab = reel_test_ab(&a, &bb);
                CHECK(ab == 2 && bb - a > 0.3 && bb - a < 0.5, "A-B: state %d, %.2f to %.2f", ab, a, bb);
            }
            break;
        case P_ABPLAY: {                                              /* 1.2 s: round the 0.4 s more than once */
            double a, bb, p = reelcore_position(v);
            reel_test_ab(&a, &bb);
            if (phase_step == 0) { ab_lo = 1e9; ab_hi = -1; }
            if (phase_step > 0) {
                if (p < ab_lo) ab_lo = p;
                if (p > ab_hi) ab_hi = p;
            }
            if (phase_step++ < 60) { fake_time += 0.02; return 0; }
            CHECK(ab_lo > a - 0.15 && ab_hi < bb + 0.15 && ab_hi > a + 0.2,
                  "A-B repeat: played %.2f to %.2f (A %.2f, B %.2f)", ab_lo, ab_hi, a, bb);
            break;
        }
        case P_ABOFF:
            if (phase_step++ == 0) { key_event(b, WIN, 'a'); return 8; }
            {
                double a, bb;
                CHECK(reel_test_ab(&a, &bb) == 0, "A-B repeat not off");
            }
            break;
        case P_ABLATE: {                                              /* A further from a key frame than reelcore reads in one look */
            static double was;
            static int moved;
            if (phase_step == 0) {
                phase_step++;
                click(b, sx(WIN, icon_box[3][0] + (icon_box[3][2] - icon_box[3][0]) * 7 / 10), st(WIN)[2] + 30, 4, WIN, 3);
                return 6;
            }
            if (phase_step == 11 || phase_step == 32) { phase_step++; key_event(b, WIN, 'a'); return 8; }
            if (phase_step == 33) moved = 0;
            if (reelcore_position(v) != was) { was = reelcore_position(v); moved++; }
            if (phase_step < 120) { phase_step++; fake_time += 0.02; return 0; }
            if (phase_step++ == 120) {
                double a, bb;
                int ab = reel_test_ab(&a, &bb);
                printf("  A-B repeat, %.2f to %.2f s, the key frame at 0: %d pictures in 1.7 s\n", a, bb, moved);
                CHECK(ab == 2 && a > 3 && moved > 25, "A-B repeat far from a key frame: state %d, A %.2f, %d pictures in 1.7 s", ab, a,
                      moved);
                key_event(b, WIN, 'a');
                return 8;
            }
            if (phase_step == 122) {                                  /* (as it was for the next phases) */
                phase_step++;
                click(b, sx(WIN, icon_box[3][0] + 60), st(WIN)[2] + 30, 4, WIN, 3);
                return 6;
            }
            if (phase_step++ < 140) { fake_time += 0.02; return 0; }   /* (playing again) */
            break;
        }
        case P_INFO:                                                  /* I: the media info window */
            if (phase_step == 0) { phase_step++; memset(b, 0, 28); b[0] = WIN; b[6] = 'i'; return 8; }
            if (phase_step++ == 1) { info_seen[0] = 0; memset(b, 0, 44); b[0] = INFO; return 1; }   /* its redraw */
            CHECK(info_created == 1 && info_open, "I: info window %d made, open %d", info_created, info_open);
            {                                                         /* beside the player, not over it */
                int *w = st(WIN), *i = st(INFO);
                CHECK(i[1] >= w[3] + 44 || i[3] <= w[1] - 44 || i[4] <= w[2] - 44 || i[2] >= w[4] + 44,
                      "I: media info (%d,%d)-(%d,%d) over the player (%d,%d)-(%d,%d)",
                      i[1], i[2], i[3], i[4], w[1], w[2], w[3], w[4]);
                CHECK(i[1] >= 0 && i[3] <= SCR_W * 2 && i[2] >= 0 && i[4] <= SCR_H * 2 && i[3] - i[1] >= 1000,
                      "I: media info (%d,%d)-(%d,%d) off the screen or too narrow", i[1], i[2], i[3], i[4]);
            }
            CHECK(strstr(info_seen, "h264") && strstr(info_seen, "Sample rate") && strstr(info_seen, "Stats for nerds"),
                  "info window text: %.300s", info_seen);
            break;
        case P_INFOPLAY:                                              /* its stats, each second */
            if (phase_step == 0) info_updates = 0;
            if (phase_step++ < 70) { fake_time += 0.02; if (phase_step == 1) info_seen[0] = 0; return 0; }
            CHECK(info_updates >= 1, "stats not updated (%d)", info_updates);
            /* (decoding takes no fake time, so there's no "ms each" here) */
            {
                const char *ps = strstr(info_seen, "Pictures shown|");
                double fps = ps ? atof(ps + 15) : 0;
                CHECK(fps >= 23.5 && fps <= 25.5, "pictures shown %.1f a second (want about 25)", fps);
            }
            CHECK(strstr(info_seen, "Deinterlacing|Auto: not needed") != NULL, "no deinterlacing row: %.300s", info_seen);
            CHECK((strstr(info_seen, "SharedSoundBuffer: ") || strstr(info_seen, "SDL: ")) &&
                  strstr(info_seen, "pictures,") && strstr(info_seen, "Mbit/s"),
                  "stats text: %.400s", info_seen);
            printf("  info: %s\n", strstr(info_seen, "Stats") ? strstr(info_seen, "Stats") : info_seen);
            break;
        case P_INFOCLOSE:
            if (phase_step++ == 0) { memset(b, 0, 4); b[0] = INFO; return 3; }
            CHECK(!info_open, "info window didn't close");
            break;
        case P_PANEL: {                                               /* S: stats drawn into the picture */
            int pw, ph, w, h, rows, white = 0;
            const uint8_t *px;
            if (phase_step == 0) { phase_step++; key_event(b, WIN, 's'); return 8; }
            if (phase_step++ < 80) { fake_time += 0.02; return 0; }
            reelcore_panel_size(v, &pw, &ph);
            px = reel_test_sprite(&w, &h, &rows);
            CHECK(pw > 300 && ph > 150, "S: stats panel %dx%d", pw, ph);
            for (int y = 10; px && y < 10 + ph && y < h; y++)
                for (int x = 10; x < 10 + pw && x < w; x++)
                    white += px[(y * w + x) * 4] > 220 && px[(y * w + x) * 4 + 1] > 220 && px[(y * w + x) * 4 + 2] > 220;
            CHECK(white > 500, "S: the panel's text isn't in the picture (%d white pixels)", white);
            check_picture("stats panel");
            CHECK(strstr(reel_test_panel(), "Reading=") && strstr(reel_test_panel(), "Ready=") &&
                  !strstr(reel_test_panel(), "Connection Speed") && !strstr(reel_test_panel(), "Buffer Health"),
                  "S, a file: no network rows: %s", reel_test_panel());
            CHECK(strstr(reel_test_panel(), "Codecs=h264 (High) / aac (LC)|") && strstr(reel_test_panel(), "/ QuickTime / MOV|"),
                  "S: short codec and container names: %s", reel_test_panel());
            CHECK(strstr(reel_test_panel(), "|Decoder=ARM (software)|"), "S: which decoder: %s", reel_test_panel());
            printf("  stats panel: %dx%d, %d white pixels of text in the picture\n    %s\n", pw, ph, white, reel_test_panel());
            break;
        }
        case P_PANELOFF: {
            int pw, ph;
            if (phase_step == 0) { phase_step++; key_event(b, WIN, 's'); return 8; }
            if (phase_step++ < 10) { fake_time += 0.02; return 0; }
            reelcore_panel_size(v, &pw, &ph);
            CHECK(pw == 0 && ph == 0, "S again: the panel is still %dx%d", pw, ph);
            check_picture("stats panel off");
            break;
        }
        case P_PAUSE:
            if (phase_step++ == 0) {
                /* the Play/Pause button: first icon */
                click(b, sx(WIN, (icon_box[0][0] + icon_box[0][2]) / 2), st(WIN)[2] + 20, 4, WIN, 0);
                return 6;
            }
            break;
        case P_PAUSED:
            if (phase_step == 0) {
                CHECK(v && reelcore_paused(v), "pause button didn't pause");
                CHECK(last_mask & 1, "null events still enabled while paused");
                pos_before = v ? reelcore_position(v) : 0;
            }
            if (phase_step++ < 3) { fake_time += 0.5; memset(b, 0, 44); b[0] = WIN; return 1; }   /* redraws */
            CHECK(v && reelcore_position(v) == pos_before, "moved while paused");
            break;
        case P_PAUSEDSEEK: {                                          /* the position bar and a key, paused: the picture there, now */
            double p = reelcore_position(v);
            if (phase_step == 0) {
                phase_step++;
                click(b, sx(WIN, (icon_box[3][0] + icon_box[3][2]) / 2), st(WIN)[2] + 30, 4, WIN, 3);
                return 6;
            }
            if (phase_step == 1) {
                phase_step++;
                CHECK(p > 2.5 && p < 3.5 && reelcore_paused(v), "paused, the position bar's middle: at %.2f", p);
                check_picture("paused, after a seek");
                key_event(b, WIN, 0x18C);                             /* Left */
                return 8;
            }
            CHECK(p < 0.1 && reelcore_paused(v), "paused, Left: at %.2f", p);
            check_picture("paused, after Left");
            break;
        }
        case P_RESUME:
            if (phase_step++ == 0) { memset(b, 0, 28); b[0] = WIN; b[6] = ' '; return 8; }   /* Space */
            CHECK(v && !reelcore_paused(v), "Space didn't resume");
            break;
        case P_SEEKBAR:
            if (phase_step++ == 0) {
                /* the middle of the position bar (icon 3) */
                int x0 = icon_box[3][0], x1 = icon_box[3][2];
                CHECK(x1 - x0 > 250, "position bar only %d wide", x1 - x0);
                click(b, sx(WIN, (x0 + x1) / 2), st(WIN)[2] + 30, 4, WIN, 3);
                return 6;
            }
            {
                double d = reelcore_duration(v), p;
                for (int i = 0; i < 30; i++) { reelcore_update(v); fake_time += 0.01; }
                p = reelcore_position(v);
                CHECK(p > d * 0.35 && p < d * 0.7, "position bar: %.2f of %.2f", p, d);
            }
            break;
        case P_FULL:
            if (phase_step++ == 0) { memset(b, 0, 28); b[0] = WIN; b[6] = 'f'; return 8; }
            {
                int w, h, rows;
                reel_test_sprite(&w, &h, &rows);
                CHECK(reel_test_fullscreen() && full_open, "F didn't go full screen");
                CHECK(w == SCR_W && h == SCR_H, "full screen sprite %dx%d", w, h);
#ifdef REEL_EGL
                CHECK(fake_render_buffer != EGL_SINGLE_BUFFER && fake_surfaces == 1,
                      "full screen: render buffer 0x%x (want back: vsync), %d surfaces", fake_render_buffer, fake_surfaces);
#endif
                CHECK(state[1][3] - state[1][1] == SCR_W * 2 && state[1][4] - state[1][2] == SCR_H * 2,
                      "full screen window %dx%d", state[1][3] - state[1][1], state[1][4] - state[1][2]);
                CHECK(caret_win == FULL, "no caret in the full screen window");
                CHECK(full_ext[2] - full_ext[0] == SCR_W * 2 && full_ext[3] - full_ext[1] == SCR_H * 2,
                      "full screen window's extent %dx%d (set to the screen's size each time: after a mode change too)",
                      full_ext[2] - full_ext[0], full_ext[3] - full_ext[1]);
                plots_full = PLOTS;
            }
            break;
        case P_PTRHIDE:                                               /* full screen: the pointer hides, and comes back */
            if (phase_step == 0) {
                phase_step++;
                ptr_fake = 1; ptr_fx = 500; ptr_fy = 500; ptr_fb = 0; ptr_offs = 0;
                key_event(b, FULL, 0x18C);                            /* back to the start: 3 s of nulls to come */
                return 8;
            }
            if (phase_step < 60) {                                    /* 2.95 s, the mouse left alone */
                if (phase_step == 30)
                    CHECK(ptr_shape == 1 && ptr_offs == 0, "pointer hidden after 1.5 s (shape %d)", ptr_shape);
                phase_step++; fake_time += 0.05; return 0;
            }
            if (phase_step == 60) {
                CHECK(ptr_shape == 0 && ptr_offs == 1, "full screen, the mouse left alone 3 s: pointer shape %d, hidden %d times",
                      ptr_shape, ptr_offs);
                phase_step++; ptr_fx += 8; fake_time += 0.02; return 0;   /* the mouse moves */
            }
            if (phase_step == 61) {
                CHECK(ptr_shape == 1, "the mouse moved: pointer shape %d (want 1 again)", ptr_shape);
                phase_step++;
            }
            if (phase_step < 110) { phase_step++; fake_time += 0.05; return 0; }
            CHECK(ptr_shape == 0 && ptr_offs == 2, "left alone again: shape %d, hidden %d times", ptr_shape, ptr_offs);
            printf("  full screen: pointer hidden after 2 s left alone, back when the mouse moved\n");
            break;
        case P_FULLWAIT: {
#ifndef REEL_EGL
            /* full screen, Vsync: a picture waits for the refresh without
               blocking (no OS_Byte 19), not sleeping; plotted when it comes,
               just the picture (the bars are there already, and stay) */
            static int upd0, vs0, waited, filled, tries;
            if (phase_step == 0) { filled = waited = tries = 0; }
            if (filled < 30) { filled++; phase_step = 1; fake_time += 0.002; return 0; }   /* pictures decoded ahead first */
            if (filled == 30) {
                int w, h, rows;
                uint32_t *px = (uint32_t *)reel_test_sprite(&w, &h, &rows);
                filled++;
                vsync_held = vsync_now();
                if (px) px[(size_t)5 * w + 2] = 0x123456;            /* a mark in the bar: not drawn over again */
            }
            if (!waited) {                                            /* until a picture comes and waits */
                if (reel_test_waiting()) {
                    waited = phase_step = 1;
                    upd0 = full_updates; vs0 = vsyncs;
                } else {
                    CHECK(tries++ < 40, "full screen, Vsync, no refresh: no picture waiting for it");
                    if (tries > 40) { vsync_held = -1; break; }
                    fake_time += 0.002;
                    return 0;
                }
            }
            if (phase_step++ < 6) { fake_time += 0.005; return 0; }      /* 25 ms more, no refresh */
            if (phase_step == 7) {
                CHECK(reel_test_waiting(), "no refresh: the picture no longer waiting");
                CHECK(full_updates == upd0 && vsyncs == vs0, "no refresh: %d plotted, %d OS_Byte 19 waits (want none, none)",
                      full_updates - upd0, vsyncs - vs0);
                CHECK(!last_poll_idle, "a picture waiting for the refresh, yet Reel slept");
                vsync_held = -1;                                      /* the refresh comes */
                fake_time += 0.005;
                return 0;
            }
            if (phase_step == 8) { fake_time += 0.005; return 0; }
            {
                int w, h, rows, x0, bad = 0;
                const uint32_t *px = (const uint32_t *)reel_test_sprite(&w, &h, &rows);
                CHECK(full_updates > upd0, "the refresh came: nothing plotted");
                CHECK(px && px[(size_t)5 * w + 2] == 0x123456, "the bars drawn again with each picture");
                if (px) ((uint32_t *)px)[(size_t)5 * w + 2] = px[0];
                /* 322x184 (1.75) on 1920x1080: bars 15 pixels each side */
                x0 = (SCR_W - (int)(SCR_H * 322.0 / 184 + 0.5)) / 2;
                CHECK(full_upd[2] - full_upd[0] < SCR_W * 2 && full_upd[0] >= 2 * (x0 - 1),
                      "a picture full screen updated %d,%d to %d,%d (want just the picture, between the bars)",
                      full_upd[0], full_upd[1], full_upd[2], full_upd[3]);
                for (int y = 0; px && y < h; y += 7)
                    for (int x = 0; x < x0 - 1; x++)
                        bad += px[(size_t)y * w + x] != px[0] || px[(size_t)y * w + w - 1 - x] != px[0];
                CHECK(px && bad == 0 && (px[0] & 0xFFFFFF) == 0, "the bars aren't black: %d pixels", bad);
                printf("  full screen, Vsync: a picture waited for the refresh without blocking; then just the picture plotted"
                       " (%d wide of %d)\n", (full_upd[2] - full_upd[0]) / 2, SCR_W);
            }
#else
            /* ReelEGL, full screen, Vsync, riscos-mesa 20.3.5-13: the swap
               would wait for the vsync (eglSwapWouldWaitRISCOS), so the
               picture is converted and left, not swapped, and Reel doesn't
               sleep; swapped once it wouldn't wait. (20.3.5-12 always says
               it wouldn't: swapped at once, as in the other phases.) */
            static int sw0, a0, waited, filled, tries;
            if (phase_step == 0) { filled = waited = tries = 0; }
            if (filled < 30) { filled++; phase_step = 1; fake_time += 0.002; return 0; }   /* pictures decoded ahead first */
            if (filled == 30) { filled++; fake_swap_would_wait = 1; a0 = fake_would_wait_asks; }
            if (!waited) {                                            /* until a picture comes and waits */
                if (reel_test_waiting()) {
                    waited = phase_step = 1;
                    sw0 = fake_swaps;
                } else {
                    CHECK(tries++ < 40, "ReelEGL full screen, the swap would wait: no picture waiting for it");
                    if (tries > 40) { fake_swap_would_wait = 0; break; }
                    fake_time += 0.002;
                    return 0;
                }
            }
            if (phase_step++ < 4) { fake_time += 0.005; return 0; }      /* 15 ms more */
            if (phase_step == 5) {
                CHECK(reel_test_waiting(), "the swap would wait: the picture no longer waiting");
                CHECK(fake_swaps == sw0, "the swap would wait: swapped %d times (want none)", fake_swaps - sw0);
                CHECK(!last_poll_idle, "a picture waiting for the swap, yet ReelEGL slept");
                fake_swap_would_wait = 0;                             /* the vsync close */
                fake_time += 0.005;
                return 0;
            }
            CHECK(fake_swaps > sw0 && !reel_test_waiting(), "the swap wouldn't wait now: %d swaps, still waiting %d",
                  fake_swaps - sw0, reel_test_waiting());
            printf("  ReelEGL full screen, Vsync: a picture waited for the swap without blocking (asked %d times), then swapped\n",
                   fake_would_wait_asks - a0);
#endif
            break;
        }
        case P_LOGFLUSH: {
            /* warnings (a damaged stream: several a picture) written to the
               log a second at a time, not flushed line by line; errors at once */
            static int f0;
            static char want[64];
            if (!getenv(APP_NAME "$Log"))
                break;
            if (phase_step++ == 0) {
                f0 = log_flushes;
                for (int i = 0; i < 30; i++)
                    av_log(NULL, AV_LOG_WARNING, "reel_test warning %d\n", i);
                CHECK(log_flushes - f0 <= 1, "30 warnings: the log flushed %d times (want at most 1)", log_flushes - f0);
                f0 = log_flushes;
                av_log(NULL, AV_LOG_ERROR, "reel_test error\n");
                CHECK(log_flushes == f0 + 1, "an error: the log flushed %d times (want 1)", log_flushes - f0);
                av_log(NULL, AV_LOG_WARNING, "reel_test last warning\n");
                snprintf(want, sizeof(want), "reel_test last warning");
                fake_time += 0.6;
                return 0;
            }
            if (phase_step < 4) { fake_time += 0.6; return 0; }
            {
                char line[400];
                int found = 0;
                FILE *f = fopen(getenv(APP_NAME "$Log"), "r");
                while (f && fgets(line, sizeof(line), f))
                    found |= strstr(line, want) != NULL;
                if (f) fclose(f);
                CHECK(found, "a warning not in the log file within a second or two");
                printf("  the log: 30 warnings flushed together, an error at once, all written within a second\n");
            }
            break;
        }
        case P_VSYNCOFF:                                              /* Vsync off: Direct */
#ifndef REEL_EGL
            if (phase_step == 0)
            {   /* waited for with OS_Byte 19 only with no pictures in hand (catching up after the jumps above) */
                printf("  full screen, Vsync: %d pictures plotted, %d after an OS_Byte 19 wait\n", full_updates, vsyncs);
                CHECK(vsyncs * 4 < full_updates, "full screen busy-waited for the vsync: %d times for %d pictures",
                      vsyncs, full_updates);
            }
#endif
            MENU_PICK(FULL, M_VSYNC, -1);
#ifdef REEL_EGL
            CHECK(fake_render_buffer == EGL_SINGLE_BUFFER && fake_surfaces == 1,
                  "vsync off: render buffer 0x%x (want single: Direct), %d surfaces", fake_render_buffer, fake_surfaces);
#endif
            break;
        case P_UNFULL:
            if (phase_step++ == 0) {
                CHECK(PLOTS > plots_full, "nothing plotted full screen");
                memset(b, 0, 28); b[0] = FULL; b[6] = 27; return 8;       /* Escape */
            }
            CHECK(!reel_test_fullscreen() && !full_open, "Escape didn't leave full screen");
            CHECK(ptr_shape == 1, "out of full screen: pointer shape %d (want it back)", ptr_shape);
            ptr_fake = 0;
#ifdef REEL_EGL
            CHECK(fake_surfaces == 1 && fake_wa[0] == 0 && fake_wa[1] == 0 && fake_wa[2] > 0,
                  "back in the window: %d surfaces, work area %d,%d %dx%d", fake_surfaces, fake_wa[0], fake_wa[1], fake_wa[2], fake_wa[3]);
#endif
            break;
        case P_RESIZE:
            if (phase_step++ == 0) {
                memcpy(b, st(WIN), 36);
                b[3] = b[1] + 1000;                                   /* 1000 x 700 OS units */
                b[2] = b[4] - 700;
                return 2;                                             /* Open_Window_Request */
            }
            {
                int w, h, rows;
                reel_test_sprite(&w, &h, &rows);
                CHECK(w == 500 && h == (700 - 64) / 2, "sprite after resize %dx%d (want 500x%d)", w, h, (700 - 64) / 2);
#ifndef REEL_EGL
                CHECK(rows * w * 4 >= 1024 * 1024, "sprite not padded to 1 MB (%d rows)", rows);
#else
                CHECK(fake_wa[2] == 500 && fake_wa[3] == 318 && fake_surfaces == 1, "work area surface %dx%d", fake_wa[2], fake_wa[3]);
                {   /* (the picture enlarged: a render size asked for, refused by an EGL before 20.3.5-29) */
                    int sw, sh, pr, why = reel_test_render(&sw, &sh, &pr, 0);
                    CHECK(why == 1 && sw == 0 && fake_render_w == 0, "older EGL: render size refused %d, shown %d (want 1, 0)",
                          why, sw);
                }
#endif
            }
            break;
#ifdef REEL_EGL
        case P_RENDER: {
            /* riscos-mesa 20.3.5-29: the enlarged picture converted at the
               video's size into a render-size work area surface, shown at
               the picture area's size by the GPU's present; where it isn't
               presented, made again at the area's size */
            static const int area_w[2] = { 600, 650 };
            int k = phase_step < 14 ? 0 : 1;
            if (phase_step == 0 || phase_step == 14) {
                int sw, sh, pr;
                fake_render_size_ok = 1;
                fake_lock_present = !k;
                reel_test_render(&sw, &sh, &pr, 1);
                phase_step++;
                memcpy(b, st(WIN), 36);
                b[3] = b[1] + area_w[k] * 2;
                b[2] = b[4] - 700;                                    /* (picture area 318 high) */
                return 2;
            }
            if (phase_step == 15) {                                   /* (the file has ended by now: Left, 10 s back) */
                phase_step++;
                key_event(b, WIN, 0x18C);
                return 8;
            }
            if (phase_step != 13 && phase_step != 28) { phase_step++; fake_time += 0.02; return 0; }
            {
                int w, h, full, sw, sh, pr, why = reel_test_render(&sw, &sh, &pr, 0);
                ReelCore *vv = reel_test_video();
                reel_test_surface(&w, &h, &full);
                if (!k) {
                    printf("  render size: surface %dx%d shown %dx%d (video %dx%d), presented %d\n", w, h, sw, sh,
                           reelcore_width(vv), reelcore_height(vv), pr);
                    CHECK(sw == area_w[0] && sh == 318 && fake_wa[2] == area_w[0] && fake_wa[3] == 318 &&
                          h == reelcore_height(vv) && w >= reelcore_width(vv) && w < area_w[0] * 6 / 10 &&
                          fake_render_w == w && fake_render_h == h && pr == 1 && why == 0,
                          "render size: surface %dx%d (render %dx%d) shown %dx%d (work area %dx%d), presented %d, why %d "
                          "(want the video's height, the area's shape, shown %dx318, presented)", w, h, fake_render_w,
                          fake_render_h, sw, sh, fake_wa[2], fake_wa[3], pr, why, area_w[0]);
                    check_picture("render size");
                    phase_step++;
                    return 0;
                }
                printf("  not presented: surface %dx%d, render size %dx%d, why %d\n", w, h, fake_render_w, fake_render_h, why);
                CHECK(why == 2 && sw == 0 && fake_render_w == 0 && w == area_w[1] && h == 318,
                      "not presented: surface %dx%d, render %dx%d, why %d (want the area's %dx318, 2)", w, h, fake_render_w,
                      fake_render_h, why, area_w[1]);
                check_picture("render size not presented");
                fake_render_size_ok = 0;                              /* (as an older EGL again from here) */
            }
            break;
        }
#else
        case P_RENDER:
            break;                                                    /* (Reel: no EGL) */
#endif
        case P_GRIP:                                                  /* the grip: the Wimp's size drag */
            if (phase_step == 0) {
                int vh = st(WIN)[4] - st(WIN)[2], vw = st(WIN)[3] - st(WIN)[1];
                phase_step++;
                CHECK(icon_box[9][0] == vw - 32 && icon_box[9][1] == -vh && icon_box[9][2] == vw && icon_box[9][3] == -vh + 32,
                      "grip at %d,%d-%d,%d (want the bottom right corner of %dx%d)",
                      icon_box[9][0], icon_box[9][1], icon_box[9][2], icon_box[9][3], vw, vh);
                drag_win = drag_type = 0;
                click(b, sx(WIN, vw - 16), st(WIN)[2] + 16, 64, WIN, 9);   /* a Select drag on it */
                return 6;
            }
            if (phase_step++ == 1) {
                CHECK(drag_win == WIN && drag_type == 2, "grip: Wimp_DragBox window %x type %d (want the window, 2)",
                      drag_win, drag_type);
                memcpy(b, st(WIN), 36);                               /* what the Wimp sends as it's dragged */
                b[3] = b[1] + 1400;
                b[2] = b[4] - 800;
                return 2;
            }
            {
                int w, h, rows;
                reel_test_sprite(&w, &h, &rows);
                CHECK(w == 700 && h == (800 - 64) / 2 && icon_box[9][0] == 1400 - 32,
                      "after the grip: picture %dx%d, grip at %d", w, h, icon_box[9][0]);
            }
            break;
        case P_SIZEHALF:                                              /* Window size > Half: never narrower than the controls */
            MENU_PICK(WIN, M_SIZE, 0);
            CHECK(opened_w == 1132 && opened_h == 184 + 64, "half size: %dx%d (want 1132x248)", opened_w, opened_h);
            break;
        case P_SIZEFIT:                                               /* Fit the screen: as big as fits, the video's shape */
            MENU_PICK(WIN, M_SIZE, 3);
            {
                int *w = st(WIN), ph = opened_h - 64;
                CHECK(opened_w > 1400 && w[1] >= 0 && w[3] <= SCR_W * 2 && w[2] >= 134 && w[4] <= SCR_H * 2 - 44 &&
                      abs(ph * 322 - opened_w * 184) < opened_w * 184 / 50,
                      "fit the screen: %dx%d at %d,%d-%d,%d", opened_w, opened_h, w[1], w[2], w[3], w[4]);
            }
            break;
        case P_SIZEACTUAL:                                            /* Actual size: 322x184 pixels (the controls' width) */
            MENU_PICK(WIN, M_SIZE, 1);
            CHECK(opened_w == 1132 && opened_h == 368 + 64, "actual size: %dx%d (want 1132x432)", opened_w, opened_h);
            check_picture("actual size");
            break;
        case P_SIZE180:
#ifdef REEL_EGL
            /* ReelEGL on a 180 dpi (EX0 EY0) desktop: EGL's window scale 2,
               so Actual size is twice the video's pixels in OS units (the
               size it is at 90 dpi), the surface the video's own size, each
               pixel shown 2x2; then 90 dpi again */
            if (phase_step == 0) { fake_window_scale = 2; phase_step++; click(b, sx(WIN, 100), st(WIN)[2] + 100, 2, WIN, -1); return 6; }
            if (phase_step == 1) { phase_step++; b[0] = M_SIZE; b[1] = 1; b[2] = -1; return 9; }
            if (phase_step == 2) {
                int w, h, full;
                reel_test_surface(&w, &h, &full);
                CHECK(opened_w == (322 * 2) << 1 && opened_h == ((184 * 2) << 1) + 64,
                      "180 dpi, actual size: %dx%d (want %dx%d)", opened_w, opened_h, (322 * 2) << 1, ((184 * 2) << 1) + 64);
                CHECK(fake_surf_scale == 2 && w == 322 && h == 184 && !full,
                      "180 dpi: surface %dx%d, scale %d (want 322x184, 2)", w, h, fake_surf_scale);
                printf("  ReelEGL at 180 dpi: Actual size %dx%d OS units, surface %dx%d shown 2x2\n", opened_w, opened_h, w, h);
                fake_window_scale = 1;
                phase_step++; click(b, sx(WIN, 100), st(WIN)[2] + 100, 2, WIN, -1); return 6;
            }
            if (phase_step == 3) { phase_step++; b[0] = M_SIZE; b[1] = 1; b[2] = -1; return 9; }
            CHECK(fake_surf_scale == 1 && opened_w == 1132, "back at 90 dpi: scale %d, window %d wide", fake_surf_scale, opened_w);
#endif
            break;
        case P_SOUNDKEY:                                              /* # : the next sound track, round */
            if (!clip3)
                break;
            if (phase_step == 0) { phase_step++; message(b, 3, WIN, -1, 0xFFD, clip3); return 18; }
            if (phase_step < 12) { phase_step++; fake_time += 0.02; return 0; }
            if (phase_step == 12) {
                CHECK(v && reelcore_audio_tracks(v) == 2 && reelcore_audio_track(v) == 0, "two tracks: %d, on %d",
                      v ? reelcore_audio_tracks(v) : -1, v ? reelcore_audio_track(v) : -1);
                phase_step++; key_event(b, WIN, '#'); return 8;
            }
            if (phase_step == 13) {
                CHECK(v && reelcore_audio_track(v) == 1, "#: track %d (want the second)", v ? reelcore_audio_track(v) : -1);
                phase_step++; key_event(b, WIN, '#'); return 8;
            }
            CHECK(v && reelcore_audio_track(v) == 0, "# again: track %d (want the first again)", v ? reelcore_audio_track(v) : -1);
            printf("  #: the second sound track, then the first again\n");
            break;
        case P_DROP2:                                                 /* from the middle: remembered */
            if (phase_step == 0) {
                phase_step++;
                click(b, sx(WIN, (icon_box[3][0] + icon_box[3][2]) / 2), st(WIN)[2] + 30, 4, WIN, 3);
                return 6;
            }
            if (phase_step++ == 1) { pump(v, 30); message(b, 3, WIN, -1, 0xFFD, clip2); return 18; }
            {
                const char *leaf = strrchr(clip2, '/');
                CHECK(title_ptr && !strcmp((char *)title_ptr, leaf ? leaf + 1 : clip2), "title '%s'", title_ptr ? (char *)title_ptr : "");
                CHECK(v && reelcore_width(v) > 0, "second file not playing");
            }
            break;
        case P_LIST: {                                                /* two files in one drag, then N */
            static int asks_before;
            if (phase_step == 0) { phase_step++; message(b, 3, WIN, -1, 0xFFD, clip2); return 18; }
            if (phase_step == 1) { phase_step++; message(b, 3, WIN, -1, 0xFFD, clip1); return 18; }
            if (phase_step == 2) { phase_step++; asks_before = asks; key_event(b, WIN, 'n'); return 8; }
            {
                int n, i = reel_test_list(&n);
                double p;
                pump(v, 30);
                p = reelcore_position(v);
                CHECK(n == 2 && i == 1, "playlist: %d of %d (want 2 of 2)", i + 1, n);
                CHECK(title_ptr && strstr((char *)title_ptr, "(2/2)"), "title '%s'", title_ptr ? (char *)title_ptr : "");
                CHECK(asks == asks_before + 1 && p > 2.5, "carry on: %d questions, at %.2f", asks - asks_before, p);
            }
            break;
        }
        case P_MINI:                                                  /* M: the mini player */
            if (phase_step == 0) {
                phase_step++;
                main_w = st(WIN)[3] - st(WIN)[1];
                main_h = st(WIN)[4] - st(WIN)[2];
                key_event(b, WIN, 'm');
                return 8;
            }
            if (phase_step++ == 1) {
                int *m = st(MINI), vw = m[3] - m[1], vh = m[4] - m[2], w, h, rows, on;
                reel_test_sprite(&w, &h, &rows);
                CHECK(reel_test_mini(&on) && mini_created == 1 && mini_open && !win_open && mini_nicons == 11,
                      "mini player: made %d, open %d, window open %d, %d icons", mini_created, mini_open, win_open, mini_nicons);
                CHECK(vw == 640 && vh == 364 + 64, "mini player %dx%d (want 640x428)", vw, vh);
                CHECK(m[3] == SCR_W * 2 - 32 && m[2] == 134 + 16, "mini player at %d,%d-%d,%d (want the bottom right, above the icon bar)",
                      m[1], m[2], m[3], m[4]);
                CHECK(w == 320 && h == 182, "mini player picture %dx%d", w, h);
#ifdef REEL_EGL
                CHECK(fake_surfaces == 1 && fake_wa[2] == 320 && fake_wa[3] == 182, "mini player surface %dx%d, %d surfaces",
                      fake_wa[2], fake_wa[3], fake_surfaces);
#endif
                CHECK(mini_box[10][2] == 640 - 4 - 32 - 4 && mini_box[5][2] < 0 && mini_box[3][2] < mini_box[10][0],
                      "mini player controls: Normal to %d, time to %d, bar to %d", mini_box[10][2], mini_box[5][2], mini_box[3][2]);
                CHECK(mini_box[9][0] == 640 - 32 && mini_box[9][1] == -vh && mini_box[9][2] == 640 && mini_box[9][3] == -vh + 32,
                      "mini player grip at %d,%d-%d,%d (want the bottom right corner)",
                      mini_box[9][0], mini_box[9][1], mini_box[9][2], mini_box[9][3]);
                CHECK(reelcore_fast(v) == REELCORE_FAST_LIGHT, "mini player: fast decoding %d (want light)", reelcore_fast(v));
                key_event(b, MINI, 0x18C);                            /* Left: back to the start, time to play */
                return 8;
            }
            break;
        case P_ONTOP:                                                 /* Keep on top, then another window over it */
            MENU_PICK(MINI, M_ONTOP, -1);
            if (phase_step == 2) {
                int on;
                reel_test_mini(&on);
                CHECK(on && choices_has("keep_on_top 1"), "keep on top: %d, saved %d", on, choices_has("keep_on_top 1"));
                st(MINI)[7] = WIN;                                    /* covered */
                mini_tops = 0;
            }
            if (phase_step++ < 62) { fake_time += 0.02; return 0; }
            CHECK(st(MINI)[7] == -1 && mini_tops >= 1, "keep on top: behind %d, brought to the front %d times", st(MINI)[7], mini_tops);
            break;
        case P_MINIMOVE:                                              /* dragged; off and on again: it stays there */
            if (phase_step == 0) {
                int w = st(MINI)[3] - st(MINI)[1], h = st(MINI)[4] - st(MINI)[2];
                phase_step++;
                memcpy(b, st(MINI), 36);
                b[1] = 200; b[3] = 200 + w; b[2] = 600; b[4] = 600 + h;
                return 2;                                             /* Open_Window_Request, as the drag does */
            }
            if (phase_step == 1) { phase_step++; key_event(b, MINI, 'm'); return 8; }
            if (phase_step == 2) {
                CHECK(win_open && !mini_open, "M didn't go back to the window");
                phase_step++;
                key_event(b, WIN, 'm');
                return 8;
            }
            {
                char want[40];
                snprintf(want, sizeof(want), "mini_right %d", SCR_W * 2 - 840);
                CHECK(st(MINI)[1] == 200 && st(MINI)[2] == 600, "mini player back at %d,%d (want 200,600)", st(MINI)[1], st(MINI)[2]);
                CHECK(choices_has(want) && choices_has("mini_bottom 600"), "the mini player's place wasn't saved");
            }
            break;
        case P_MINIGRIP:                                              /* the mini player's grip: wider, the video's shape */
            if (phase_step++ == 0) {
                memcpy(b, st(MINI), 36);
                b[3] = b[1] + 960;
                b[2] = b[4] - 300;                                    /* any height: it follows the width */
                return 2;
            }
            {
                int *m = st(MINI), w, h, rows;
                reel_test_sprite(&w, &h, &rows);
                CHECK(m[3] - m[1] == 960 && m[4] - m[2] == 548 + 64 && m[4] == 600 + 428,
                      "mini player resized to %dx%d, top %d (want 960x612, top 1028)", m[3] - m[1], m[4] - m[2], m[4]);
                CHECK(w == 480 && h == 274, "mini player picture %dx%d (want 480x274)", w, h);
            }
            break;
        case P_MINIBACK:                                              /* double-click: the window as it was */
            if (phase_step++ == 0) { click(b, sx(MINI, 100), st(MINI)[2] + 200, 4, MINI, -1); return 6; }
            {
                int on;
                CHECK(!reel_test_mini(&on) && win_open && !mini_open, "double-click: mini %d, window %d", mini_open, win_open);
                CHECK(opened_w == main_w && opened_h == main_h, "window back at %dx%d (was %dx%d)", opened_w, opened_h, main_w, main_h);
#ifdef REEL_EGL
                CHECK(fake_surfaces == 1 && fake_wa[2] == main_w / 2, "window surface %dx%d", fake_wa[2], fake_wa[3]);
#endif
                check_picture("back from the mini player");
                CHECK(reelcore_fast(v) == REELCORE_FAST_OFF, "normal window: fast decoding %d (want off)", reelcore_fast(v));
                CHECK(choices_has("mini_width 960"), "the mini player's width wasn't saved");
            }
            break;
        case P_DIR:
            if (phase_step++ == 0) { message(b, 3, -2, 1, 0x1000, "/tmp"); return 18; }
            CHECK(reports == 1, "directory: %d reports", reports);
            break;
        case P_OPEN_OTHER:
            if (phase_step == 0) { phase_step++; message(b, 5, 0, 0, 0xFFF, "/tmp/text"); return 17; }   /* DataOpen, text */
            if (phase_step == 1) { phase_step++; message(b, 5, 0, 0, 0xFFD, "/tmp/notes/txt"); return 17; }  /* Data, not a video's name */
            CHECK(acks == 4, "text file or Data file claimed (%d acks)", acks);
            break;
        case P_OPEN_VIDEO:
            if (phase_step == 0) { phase_step++; message(b, 5, 0, 0, 0xBF8, clip1); return 17; }    /* DataOpen, MPEG */
            if (phase_step == 1) {
                CHECK(acks == 5, "video not claimed (%d acks)", acks);
                mkdir("/tmp/reel_test_film", 0777);                  /* a Data file named film/mp4 */
                unlink("/tmp/reel_test_film/mp4");
                CHECK(symlink(clip1, "/tmp/reel_test_film/mp4") == 0, "can't make /tmp/reel_test_film/mp4");
                phase_step++; message(b, 5, 0, 0, 0xFFD, "/tmp/reel_test_film/mp4"); return 17;
            }
            CHECK(acks == 6, "Data named film/mp4 not claimed (%d acks)", acks);
            break;
        /* ---- subtitles: a file dropped on the window, V and J ---- */
        case P_SUBDROP: {
            char txt[200];
            if (phase_step == 0) {
                FILE *f = fopen("/tmp/reel_test_subs.srt", "w");
                fputs("1\n00:00:00,000 --> 00:10:00,000\nA test subtitle\n\n", f);
                fclose(f);
                phase_step++;
                message(b, 3, WIN, 1, 0xFFF, "/tmp/reel_test_subs.srt");   /* DataLoad */
                return 18;
            }
            if (phase_step++ < 20) { fake_time += 0.02; return 0; }
            reelcore_subtitle_text(v, txt, sizeof(txt));
            CHECK(reelcore_subtitle_tracks(v) == 1 && reelcore_subtitle_track(v) == 0 && !strcmp(txt, "A test subtitle"),
                  "subtitle file dropped: %d tracks, track %d, text '%s'", reelcore_subtitle_tracks(v),
                  reelcore_subtitle_track(v), txt);
            {   /* white text near the bottom of the picture, as reelcore draws it */
                int w, h, rows, white = 0;
                const uint8_t *px = reel_test_sprite(&w, &h, &rows);
                for (int y = h * 2 / 3; px && y < h; y++)
                    for (int x = 0; x < w; x++)
                        white += px[(y * w + x) * 4] > 230 && px[(y * w + x) * 4 + 1] > 230 && px[(y * w + x) * 4 + 2] > 230;
                CHECK(white > 50, "subtitle file dropped: no white text in the picture (%d)", white);
                check_picture("subtitles");
                printf("  subtitles dropped on the window: '%s', %d white pixels\n", txt, white);
            }
            break;
        }
        case P_SUBHIDE:
            if (phase_step++ == 0) { key_event(b, WIN, 'v'); return 8; }
            if (phase_step < 10) { fake_time += 0.02; return 0; }
            CHECK(!reelcore_subtitles_shown(v) && reelcore_subtitle_track(v) == 0, "V: subtitles still shown");
            check_picture("subtitles hidden");
            break;
        case P_SUBSHOW:
            if (phase_step++ == 0) { key_event(b, WIN, 'v'); return 8; }
            if (phase_step < 10) { fake_time += 0.02; return 0; }
            CHECK(reelcore_subtitles_shown(v), "V again: subtitles not shown");
            break;
        case P_SUBNEXT:
            if (phase_step++ == 0) { key_event(b, WIN, 'j'); return 8; }
            if (phase_step < 10) { fake_time += 0.02; return 0; }
            CHECK(reelcore_subtitle_track(v) == -1, "J: track %d (want none after the only one)", reelcore_subtitle_track(v));
            reelcore_seek(v, 0.5);                                    /* (time for the phases after) */
            break;
        case P_STEP: {                                                /* . and ,: a picture forward and back */
            static double p0, p1;
            switch (phase_step++) {
            case 0: fake_time += 0.3; return 0;
            case 1: key_event(b, WIN, '.'); return 8;                 /* playing: pauses */
            case 2:
                CHECK(reelcore_paused(v), ". while playing: not paused");
                p0 = reelcore_position(v);
                key_event(b, WIN, '.'); return 8;                     /* the next picture */
            case 3:
                p1 = reelcore_position(v);
                CHECK(fabs(p1 - p0 - 0.04) < 0.005 && reelcore_paused(v), ".: %.3f -> %.3f (want +0.04)", p0, p1);
                check_picture("stepped forward");
                key_event(b, WIN, ','); return 8;                     /* and back */
            default:
                CHECK(fabs(reelcore_position(v) - p0) < 0.005 && reelcore_paused(v), ",: %.3f (want %.3f)",
                      reelcore_position(v), p0);
                check_picture("stepped back");
                printf("  frame steps: %.3f -> %.3f -> %.3f\n", p0, p1, reelcore_position(v));
                break;
            }
            break;
        }
        case P_STEPPLAY:                                              /* Space: plays on from there */
            if (phase_step++ == 0) { key_event(b, WIN, ' '); return 8; }
            if (phase_step < 20) { fake_time += 0.02; return 0; }
            CHECK(!reelcore_paused(v) && reelcore_position(v) > 0.3, "playing after steps: %.2f", reelcore_position(v));
            break;
        /* ---- the hardware overlay (a fake VideoOverlay) ---- */
        case P_OVLREFUSE: {                                           /* the module there, but Create refuses */
            static int draws0;
            if (phase_step == 0) {
                ovl_present = 1;
                ovl_create_fail = 1;
                draws0 = FRAMES_DRAWN;
            }
            if (phase_step++ < 30) { fake_time += 0.02; return 0; }
            CHECK(ovl_creates == 1 && !ovl_id, "Create refused: %d tries (want 1, not again), overlay %d",
                  ovl_creates, ovl_id);
            CHECK(FRAMES_DRAWN > draws0 + 10, "Create refused: pictures not drawn as before");
            check_picture("overlay refused: drawn as before");
            break;
        }
        case P_OVLMODE:                                               /* a mode change: tries again, and gets one */
            if (phase_step == 0) {
                phase_step++;
                ovl_create_fail = 0;
                memset(b, 0, 256); b[0] = 20; b[4] = 0x400C1;
                return 17;                                            /* Message_ModeChange */
            }
            if (phase_step++ < 10) { fake_time += 0.02; return 0; }
            {
                int fw, fh;
                reelcore_frame_size(v, &fw, &fh);
                CHECK(ovl_creates == 2 && ovl_id && ovl_banks == 3, "after the mode change: %d creates, id %d, %d buffers",
                      ovl_creates, ovl_id, ovl_banks);
                CHECK(ovl_sel[1] == (fw & ~1) && ovl_sel[2] == (fh & ~1) && ovl_sel[3] == 7 && ovl_sel[5] == 0 &&
                      (ovl_sel[6] & 0x3000) == 0x2000 && ovl_sel[7] == 3 && ovl_sel[8] == 0x32315659 &&
                      ovl_sel[9] == 13 && ovl_sel[10] == 3 && ovl_sel[11] == -1,
                      "the selector: %dx%d log2bpp %d, var %d=%x, var %d=%x, var %d=%d", ovl_sel[1], ovl_sel[2],
                      ovl_sel[3], ovl_sel[5], ovl_sel[6], ovl_sel[7], ovl_sel[8], ovl_sel[9], ovl_sel[10]);
                CHECK(ovl_sel[6] == 0x6000, "ModeFlags %x (want &6000: YCbCr, BT.601, video range)", ovl_sel[6]);
            }
            break;
        case P_OVLPLAY: {                                             /* pictures go through it, not the sprite */
            static int draws0, displays0;
            if (phase_step == 0) {
                draws0 = FRAMES_DRAWN;
                displays0 = ovl_displays;
            }
            if (phase_step++ < 40) { fake_time += 0.02; return 0; }
            CHECK(ovl_displays >= displays0 + 15 && ovl_shown >= 0 && ovl_unmapped, "overlay: %d pictures shown, buffer %d%s",
                  ovl_displays - displays0, ovl_shown, ovl_unmapped ? "" : ", left mapped");
            CHECK(FRAMES_DRAWN == draws0, "overlay: %d pictures drawn as well", FRAMES_DRAWN - draws0);
            CHECK(ovl_window == WIN, "overlay attached to %x", ovl_window);
            {   /* its Y plane is the frame's; Cb, Cr likewise */
                int fw = ovl_fw, fh = ovl_fh, bad = 0;
                uint8_t *p[3], *want = malloc((size_t)fw * fh * 3 / 2);
                int pitch[3] = { fw, fw / 2, fw / 2 };
                p[0] = want; p[1] = want + fw * fh; p[2] = p[1] + fw / 2 * (fh / 2);
                reelcore_draw_yuv420(v, p, pitch, fw, fh, NULL);
                bad = memcmp(ovl_buf[ovl_shown], want, (size_t)fw * fh * 3 / 2) != 0;
                CHECK(!bad, "the overlay's buffer isn't the frame's YV12");
                free(want);
            }
            {   /* Fit: the video's shape, as big as fits in the picture area, centred */
                int bw = (icon_box[9][2]) / 2, bh = (st(WIN)[4] - st(WIN)[2] - 64) / 2;
                int dw = reelcore_width(v), dh = reelcore_height(v);
                double sc = (double)bw / dw < (double)bh / dh ? (double)bw / dw : (double)bh / dh;
                int rw = (int)(dw * sc + 0.5), rh = (int)(dh * sc + 0.5);
                CHECK(abs(ovl_scale[0] - rw) <= 1 && abs(ovl_scale[1] - rh) <= 1 && ovl_pos[4] == bw * 2 && ovl_pos[5] == 0 &&
                      ovl_pos[2] == 0 && ovl_pos[3] == -(st(WIN)[4] - st(WIN)[2] - 64),
                      "placed %dx%d (want %dx%d in %dx%d), clip %d,%d-%d,%d", ovl_scale[0], ovl_scale[1], rw, rh, bw, bh,
                      ovl_pos[2], ovl_pos[3], ovl_pos[4], ovl_pos[5]);
            }
            printf("  overlay: %d pictures shown through it, %dx%d on screen\n", ovl_displays - displays0,
                   ovl_scale[0], ovl_scale[1]);
            break;
        }
        case P_OVLWAIT: {                                             /* no vsync yet: pictures wait, nothing blocks */
            static int displays0, vs0, draws0;
            if (phase_step == 0) {
                vsync_held = vsync_now();
                displays0 = ovl_displays; vs0 = vsyncs; draws0 = FRAMES_DRAWN;
            }
            if (phase_step++ < 15) { fake_time += 0.02; return 0; }
            if (phase_step == 16) {
                CHECK(ovl_displays <= displays0 + 1 && vsyncs == vs0 && FRAMES_DRAWN == draws0,
                      "no vsync: %d switches, %d vsync waits, %d drawn (want <= 1, none, none)",
                      ovl_displays - displays0, vsyncs - vs0, FRAMES_DRAWN - draws0);
                CHECK(!last_poll_idle, "a picture waiting for the overlay, yet Reel slept");
                vsync_held = -1;                                      /* the refresh comes: shown on the next pass */
                displays0 = ovl_displays;
                fake_time += 0.02;
                return 0;
            }
            CHECK(ovl_displays == displays0 + 1, "after the vsync: %d switches (want 1)", ovl_displays - displays0);
            CHECK(!ovl_same_vsync, "%d overlay switches before a vsync (tearing)", ovl_same_vsync);
            break;
        }
        case P_OVLREDRAW:                                             /* a redraw asks VideoOverlay to do its part */
            if (phase_step++ == 0) {
                ovl_redraws = 0;
                memset(b, 0, 64); b[0] = WIN;
                return 1;
            }
            CHECK(ovl_redraws >= 1, "redraw: VideoOverlay_RedrawWindow not called");
            break;
        case P_OVLCOVER: {                                            /* a window over the picture: hidden, drawn as before */
            static int draws0;
            if (phase_step == 0) {
                cover_on = 1;
                st(WIN)[7] = COVERW;
                draws0 = FRAMES_DRAWN;
            }
            if (phase_step++ < 10) { fake_time += 0.02; return 0; }
            CHECK(ovl_shown == -1 && FRAMES_DRAWN > draws0 + 3, "covered: overlay buffer %d, %d pictures drawn",
                  ovl_shown, FRAMES_DRAWN - draws0);
            check_picture("covered: drawn as before");
            break;
        }
        case P_OVLUNCOVER:
            if (phase_step == 0) {
                cover_on = 0;
                st(WIN)[7] = -1;
            }
            if (phase_step++ < 10) { fake_time += 0.02; return 0; }
            CHECK(ovl_shown >= 0, "uncovered: the overlay isn't back");
            break;
        case P_OVLPAUSE:                                              /* paused: hidden, the paused picture drawn */
            if (phase_step++ == 0) { key_event(b, WIN, ' '); return 8; }
            CHECK(ovl_shown == -1 && reelcore_paused(v), "paused: overlay buffer %d", ovl_shown);
            check_picture("paused: drawn as before");
            break;
        case P_OVLRESUME:
            if (phase_step == 0) { phase_step++; key_event(b, WIN, ' '); return 8; }
            if (phase_step++ < 10) { fake_time += 0.02; return 0; }
            CHECK(ovl_shown >= 0 && !reelcore_paused(v), "resumed: overlay buffer %d", ovl_shown);
            break;
        case P_OVLFEWER:                                              /* the GPU has room for 2 buffers only */
            if (phase_step == 0) {
                phase_step++;
                ovl_map_fail_from = 2;
                memset(b, 0, 256); b[0] = 20; b[4] = 0x400C1;
                return 17;
            }
            if (phase_step++ < 10) { fake_time += 0.02; return 0; }
            CHECK(ovl_id && ovl_banks == 2 && ovl_shown >= 0 && ovl_destroys >= 2,
                  "short of GPU memory: id %d, %d buffers, shown %d, %d destroyed", ovl_id, ovl_banks, ovl_shown, ovl_destroys);
            break;
        case P_OVLEGLOFF: {                                           /* EGL$Overlay off (as RDPServer sets it): drawn */
            static int draws0;                                        /* as before, and Media info says why */
            if (phase_step == 0) {
                phase_step++;
                setenv("EGL$Overlay", "off", 1);
                draws0 = FRAMES_DRAWN;
                key_event(b, WIN, 'i');
                return 8;
            }
            if (phase_step == 1) info_seen[0] = 0;
            if (phase_step++ < 70) { fake_time += 0.02; return 0; }
            if (phase_step == 71) {
                CHECK(!ovl_id && ovl_shown == -1 && FRAMES_DRAWN > draws0 + 20, "EGL$Overlay off: overlay %d, shown %d, %d drawn",
                      ovl_id, ovl_shown, FRAMES_DRAWN - draws0);
                CHECK(strstr(info_seen, "with converting; EGL$Overlay off (RDPServer") != NULL,
                      "EGL$Overlay off: Media info doesn't say so: %.400s", info_seen);
                check_picture("EGL$Overlay off");
                unsetenv("EGL$Overlay");
                memset(b, 0, 4); b[0] = INFO; return 3;               /* (closed again) */
            }
            if (phase_step < 85) { fake_time += 0.02; return 0; }
            CHECK(ovl_id && ovl_shown >= 0 && !info_open, "EGL$Overlay unset again: overlay %d, shown %d, info open %d",
                  ovl_id, ovl_shown, info_open);
            break;
        }
        case P_OVLOFF: {                                              /* Hardware acceleration off: drawn as before */
            static int draws0;
            MENU_PICK(WIN, M_HWACCEL, -1);
            if (phase_step == 2) {
                phase_step++;
                CHECK(!ovl_id && ovl_shown == -1 && choices_has("hardware_acceleration 0"),
                      "switched off: overlay %d, shown %d, saved %d", ovl_id, ovl_shown, choices_has("hardware_acceleration 0"));
                draws0 = FRAMES_DRAWN;
            }
            if (phase_step++ < 20) { fake_time += 0.02; return 0; }
            CHECK(!ovl_id && FRAMES_DRAWN > draws0 + 5, "switched off: overlay %d, %d drawn", ovl_id, FRAMES_DRAWN - draws0);
            check_picture("hardware acceleration off");
            break;
        }
#ifdef REEL_EGL
        /* GPU presentation (a GPU through RISC3D: fake_gpu): the picture's
           own window, nested in the player's over the picture area, a
           surface on it that the GPU shows, each picture drawn with
           ffegl_video_draw (OpenGL ES 2) in its context; clicks on it are
           clicks on the picture; full screen on the full screen window;
           drawn the usual way again when the GPU doesn't show it itself */
        case P_GPUON: {                                               /* riscos-mesa 20.3.5-27: the usual work area surface */
            static int classic0;
            if (phase_step == 0) fake_present_wa = 1;
            MENU_PICK(WIN, M_GPU, -1);
            if (phase_step == 2) classic0 = fake_swaps;
            if (phase_step++ < 12) { fake_time += 0.02; return 0; }
            CHECK(fake_gpu_surfaces == 1 && fake_gpu_win == WIN && fake_gpu_wa && !child_created && !child_open &&
                  fake_surfaces == 0 && fake_contexts == 1 && fake_videos == 1,
                  "GPU on: %d GPU surfaces (on &%x, work area %d), picture window made %d open %d, %d usual surfaces, "
                  "%d contexts, %d shader sets", fake_gpu_surfaces, fake_gpu_win, fake_gpu_wa, child_created, child_open,
                  fake_surfaces, fake_contexts, fake_videos);
            CHECK(fake_swaps == classic0 && ovl_shown == -1 && choices_has("gpu_presentation 1"),
                  "GPU on: %d usual swaps, overlay %d, saved %d", fake_swaps - classic0, ovl_shown,
                  choices_has("gpu_presentation 1"));
            CHECK(fake_gpu_late == 1, "GPU on: late presents %d (want on for the window's surface)", fake_gpu_late);
            break;
        }
        case P_GPUWAPLAY: {                                           /* drawn at the picture area's size; redraws plot it */
            static int draws0;
            int *w = st(WIN);
            if (phase_step == 0) draws0 = fake_video_draws;
            if (phase_step++ < 30) { fake_time += 0.02; return 0; }
            if (phase_step == 31) {
                CHECK(fake_video_draws > draws0 + 10 && fake_gpu_win == WIN && !fake_video_bad &&
                      fake_video_w == (w[3] - w[1]) / 2 && fake_video_h == (w[4] - w[2] - 64) / 2,
                      "GPU, work area: %d drawn at %dx%d (want the picture area's %dx%d), surface on &%x, %d without the context",
                      fake_video_draws - draws0, fake_video_w, fake_video_h, (w[3] - w[1]) / 2, (w[4] - w[2] - 64) / 2,
                      fake_gpu_win, fake_video_bad);
                printf("  GPU presentation: %d pictures drawn into the player's work area surface (%dx%d), shown by the GPU\n",
                       fake_video_draws - draws0, fake_video_w, fake_video_h);
                fake_gpu_plots = 0;
                memset(b, 0, 64); b[0] = WIN;
                return 1;
            }
            CHECK(fake_gpu_plots >= 1, "GPU, work area: a redraw of the player's window plotted it %d times", fake_gpu_plots);
            break;
        }
        case P_GPUOLDMESA: {                                          /* !MesaLibs 20.3.5-26: not presented in the work area */
            static int classic0;                                      /* -> the picture's own window, nested */
            if (phase_step == 0) fake_present_wa = 0;
            if (phase_step < 4) {                                     /* (off and on again) */
                if (phase_step == 0 || phase_step == 2) { phase_step++; click(b, sx(WIN, 100), st(WIN)[2] + 100, 2, WIN, -1); return 6; }
                phase_step++; b[0] = M_GPU; b[1] = -1; b[2] = -1;
                if (phase_step == 4) classic0 = fake_swaps;
                return 9;
            }
            if (phase_step++ < 20) { fake_time += 0.02; return 0; }
            {
                int *w = st(WIN), *c = st(CHILD);
                CHECK(child_created == 1 && child_btype == 3 && child_open && child_parent == WIN && !child_unnested,
                      "older !MesaLibs: picture window made %d (buttons %d), open %d in &%x, %d not nested", child_created,
                      child_btype, child_open, child_parent, child_unnested);
                CHECK(c[1] == w[1] && c[3] == w[3] && c[4] == w[4] && c[2] == w[2] + 64,
                      "older !MesaLibs: picture window at %d,%d-%d,%d (want the picture area of %d,%d-%d,%d)", c[1], c[2],
                      c[3], c[4], w[1], w[2], w[3], w[4]);
                CHECK(fake_gpu_surfaces == 1 && fake_gpu_win == CHILD && !fake_gpu_wa && fake_surfaces == 0 &&
                      fake_contexts == 1 && fake_videos == 1 && fake_swaps == classic0,
                      "older !MesaLibs: %d GPU surfaces (on &%x, work area %d), %d usual surfaces, %d contexts, %d shader "
                      "sets, %d usual swaps", fake_gpu_surfaces, fake_gpu_win, fake_gpu_wa, fake_surfaces, fake_contexts,
                      fake_videos, fake_swaps - classic0);
            }
            break;
        }
        case P_GPUPLAY: {
            static int draws0, swaps0, classic0;
            if (phase_step == 0) { draws0 = fake_video_draws; swaps0 = fake_gpu_swaps; classic0 = fake_swaps; }
            if (phase_step++ < 30) { fake_time += 0.02; return 0; }
            {
                int *c = st(CHILD);
                CHECK(fake_video_draws > draws0 + 10 && fake_gpu_swaps >= fake_video_draws - draws0 + swaps0 - 1 &&
                      fake_swaps == classic0 && !fake_video_bad,
                      "GPU play: %d drawn, %d swaps, %d usual swaps, %d drawn without its context", fake_video_draws - draws0,
                      fake_gpu_swaps - swaps0, fake_swaps - classic0, fake_video_bad);
                CHECK(fake_video_w == (c[3] - c[1]) / 2 && fake_video_h == (c[4] - c[2]) / 2,
                      "GPU play: drawn %dx%d (want the picture window's %dx%d pixels)", fake_video_w, fake_video_h,
                      (c[3] - c[1]) / 2, (c[4] - c[2]) / 2);
                CHECK(fake_gpu_win == CHILD, "GPU play: given up on (surface on &%x)", fake_gpu_win);
            }
            printf("  GPU presentation: %d pictures drawn with OpenGL ES 2 into the picture's own window (%dx%d)\n",
                   fake_video_draws - draws0, fake_video_w, fake_video_h);
            break;
        }
        case P_GPUCLICK:                                              /* a click on the picture's window pauses */
            if (phase_step == 0) { phase_step++; click(b, sx(WIN, 100), st(CHILD)[2] + 100, 4, CHILD, -1); return 6; }
            if (phase_step == 1) {
                phase_step++;
                CHECK(reelcore_paused(v) && caret_win == WIN, "a click on the picture's window: paused %d, caret in &%x",
                      reelcore_paused(v), caret_win);
                click(b, sx(WIN, 100), st(CHILD)[2] + 100, 4, CHILD, -1);
                return 6;
            }
            CHECK(!reelcore_paused(v), "a second click: still paused");
            break;
        case P_GPUREDRAW:                                             /* its redraws: EGL shows the last frame again */
            if (phase_step++ == 0) {
                fake_egl_redraws = 0;
                memset(b, 0, 64); b[0] = CHILD;
                return 1;
            }
            CHECK(fake_egl_redraws == 1, "a redraw of the picture's window: eglRedrawWindowRISCOS called %d times",
                  fake_egl_redraws);
            break;
        case P_GPUFULL: {                                             /* full screen: the surface on the full screen window */
            static int draws0;
            if (phase_step == 0) { phase_step++; key_event(b, WIN, 'f'); return 8; }
            if (phase_step == 1) draws0 = fake_video_draws;
            if (phase_step++ < 20) { fake_time += 0.02; return 0; }
            CHECK(reel_test_fullscreen() && fake_gpu_win == FULL && fake_gpu_surfaces == 1 && !child_open && fake_surfaces == 0 &&
                  fake_video_draws > draws0 + 5 && fake_video_w == SCR_W && fake_video_h == SCR_H && !fake_video_bad,
                  "GPU full screen: full %d, surface on &%x (%d), picture window open %d, %d usual surfaces, %d drawn at %dx%d",
                  reel_test_fullscreen(), fake_gpu_win, fake_gpu_surfaces, child_open, fake_surfaces,
                  fake_video_draws - draws0, fake_video_w, fake_video_h);
            CHECK(!fake_gpu_late, "GPU full screen: late presents asked for the screen's surface");
            break;
        }
        case P_GPUFULLREDRAW:                                         /* ... and its redraws are EGL's too */
            if (phase_step++ == 0) {
                fake_egl_redraws = 0;
                memset(b, 0, 64); b[0] = FULL;
                return 1;
            }
            CHECK(fake_egl_redraws == 1, "a redraw of the full screen window: eglRedrawWindowRISCOS called %d times",
                  fake_egl_redraws);
            break;
        case P_GPUUNFULL: {
            static int draws0;
            if (phase_step == 0) { phase_step++; key_event(b, FULL, 27); return 8; }   /* Escape */
            if (phase_step == 1) draws0 = fake_video_draws;
            if (phase_step++ < 20) { fake_time += 0.02; return 0; }
            CHECK(!reel_test_fullscreen() && fake_gpu_win == CHILD && child_open && child_parent == WIN &&
                  fake_video_draws > draws0 + 5 && fake_video_w == (st(CHILD)[3] - st(CHILD)[1]) / 2,
                  "GPU back from full screen: full %d, surface on &%x, picture window open %d in &%x, %d drawn at %d wide",
                  reel_test_fullscreen(), fake_gpu_win, child_open, child_parent, fake_video_draws - draws0, fake_video_w);
            break;
        }
        case P_GPUNOPRES: {                                           /* the GPU doesn't show it itself: the usual way */
            static int classic0;
            if (phase_step == 0) fake_present = 0;
            if (phase_step < 2) {                                     /* (off and on: tried again) */
                if (phase_step == 0) { phase_step++; click(b, sx(WIN, 100), st(WIN)[2] + 100, 2, WIN, -1); return 6; }
                phase_step++; b[0] = M_GPU; b[1] = -1; b[2] = -1; return 9;
            }
            if (phase_step < 4) {
                if (phase_step == 2) { phase_step++; click(b, sx(WIN, 100), st(WIN)[2] + 100, 2, WIN, -1); return 6; }
                phase_step++; b[0] = M_GPU; b[1] = -1; b[2] = -1; classic0 = fake_swaps; return 9;
            }
            if (phase_step++ < 30) { fake_time += 0.02; return 0; }
            CHECK(fake_gpu_surfaces == 0 && fake_contexts == 0 && fake_videos == 0 && !child_open && fake_surfaces == 1 &&
                  fake_swaps > classic0 + 5 && !fake_video_bad,
                  "not shown by the GPU: %d GPU surfaces, %d contexts, %d shader sets, picture window open %d, %d usual surfaces, "
                  "%d usual swaps", fake_gpu_surfaces, fake_contexts, fake_videos, child_open, fake_surfaces, fake_swaps - classic0);
            check_picture("not shown by the GPU: drawn the usual way");
            fake_present = 1;
            break;
        }
        case P_GPUOFF: {                                              /* switched off: saved, the usual way */
            static int classic0;
            MENU_PICK(WIN, M_GPU, -1);
            if (phase_step == 2) classic0 = fake_swaps;
            if (phase_step++ < 20) { fake_time += 0.02; return 0; }
            CHECK(choices_has("gpu_presentation 0") && fake_gpu_surfaces == 0 && fake_surfaces == 1 && fake_swaps > classic0 + 5,
                  "GPU off: saved %d, %d GPU surfaces, %d usual surfaces, %d usual swaps", choices_has("gpu_presentation 0"),
                  fake_gpu_surfaces, fake_surfaces, fake_swaps - classic0);
            check_picture("GPU presentation off");
            break;
        }
#else
        case P_GPUON: case P_GPUPLAY: case P_GPUCLICK: case P_GPUREDRAW: case P_GPUFULL: case P_GPUFULLREDRAW: case P_GPUUNFULL:
        case P_GPUNOPRES:
        case P_GPUOFF:
            break;                                                    /* (Reel: no EGL) */
#endif
        case P_URL:                                                   /* Open address..., Ctrl-V, Return */
            if (!base_url)
                break;
            if (phase_step == 0) { phase_step++; click(b, 1000, 40, 2, -2, 1); return 6; }     /* the icon bar menu */
            if (phase_step == 1) { phase_step++; b[0] = 1; b[1] = -1; return 9; }             /* Open address... */
            if (phase_step == 2) {
                phase_step++;
                CHECK(url_autoredraw, "Open address: not an auto-redraw window, so Reel's redraw painted the video into it");
                CHECK(url_created == 1 && url_open && url_nicons == 5 && caret_win == URLW && url_field,
                      "Open address: made %d, open %d, %d icons, caret in %x", url_created, url_open, url_nicons, caret_win);
                sent_action = 0;
                key_event(b, URLW, 22);                               /* Ctrl-V */
                return 8;
            }
            if (phase_step == 3) {                                    /* the clipboard's holder answers */
                phase_step++;
                CHECK(sent_action == 0x10 && sent_code == 18 && sent_to == 0 && sent_win == URLW && (sent_flags & 4),
                      "Ctrl-V: sent %x (code %d, to %x, window %x, flags %x): want a DataRequest for the clipboard",
                      sent_action, sent_code, sent_to, sent_win, sent_flags);
                message(b, 1, URLW, 1, 0xFFF, "Clipboard");           /* DataSave */
                b[3] = sent_my_ref;
                sent_action = 0;
                return 17;
            }
            if (phase_step == 4) {                                    /* it saves to the scrap file we named */
                FILE *f;
                phase_step++;
                CHECK(sent_action == 2 && sent_your_ref == 99 && !strcmp(scrap, "<Wimp$Scrap>"),
                      "DataSave: answered %x to %d, file '%s' (want DataSaveAck, <Wimp$Scrap>)", sent_action, sent_your_ref, scrap);
                strcpy(scrap, "/tmp/reel_scrapXXXXXX");
                close(mkstemp(scrap));
                f = fopen(scrap, "w");
                fprintf(f, "%s/long_h264_aac_322_184.mp4?%s\n", base_url, long_query());   /* as long as yt-dlp's */
                fclose(f);
                message(b, 3, URLW, 1, 0xFFF, scrap);                 /* DataLoad */
                b[3] = sent_my_ref;
                return 17;
            }
            if (phase_step == 5) {
                static char want[4096];
                phase_step++;
                snprintf(want, sizeof(want), "%s/long_h264_aac_322_184.mp4?%s", base_url, long_query());
                CHECK(access(scrap, F_OK) != 0, "the scrap file wasn't deleted");
                CHECK(url_field && !strcmp(url_field, want), "pasted (%zu of %zu characters): '%.80s...'",
                      url_field ? strlen(url_field) : 0, strlen(want), url_field ? url_field : "");
                key_event(b, URLW, 13);                               /* Return: play it */
                return 8;
            }
            CHECK(!url_open, "the Open address window stayed open");
            CHECK(title_ptr && strstr((char *)title_ptr, "Opening"), "while opening, the title is '%s'",
                  title_ptr ? (char *)title_ptr : "");
            break;
        case P_URLOPENING: case P_URLFILEOPENING: {                   /* nulls until it's open */
            static ReelCore *was;
            if (!base_url)
                break;
            if (phase_step == 0)
                was = v;
            if (phase_step++ < 5000 && (reel_test_video() == was || !reel_test_video())) {
                fake_time += 0.01;
                usleep(2000);                                         /* the reader thread's time */
                return 0;
            }
            v = reel_test_video();
            CHECK(v && v != was && reelcore_width(v) == 322, "the address didn't open (%d nulls)", phase_step);
            CHECK(title_ptr && strstr((char *)title_ptr, phase == P_URLOPENING ? "127.0.0.1:" : "net_video_only.mp4") &&
                  strstr((char *)title_ptr, phase == P_URLOPENING ? "long_h264_aac_322_184" : "127.0.0.1:") &&
                  !strstr((char *)title_ptr, "Opening"),
                  "opened: the title is '%s'", title_ptr ? (char *)title_ptr : "");
            if (phase == P_URLFILEOPENING)
                CHECK(v && reelcore_has_audio(v), "video and sound apart: no sound");
            printf("  %s opened after %d nulls\n", phase == P_URLOPENING ? "the address" : "yt-dlp -g's two addresses", phase_step);
            break;
        }
        case P_URLFILEFULL:                                           /* Full screen at start (set in P_URLFILE) */
            if (!base_url)
                break;
            if (phase_step == 0) {
                phase_step++;
                CHECK(reel_test_fullscreen(), "Full screen at start: not after a window that said Opening");
                key_event(b, reel_test_fullscreen() ? FULL : WIN, 'f');
                return 8;
            }
            if (phase_step == 1) { phase_step++; click(b, 1000, 40, 2, -2, 1); return 6; }
            if (phase_step == 2) { phase_step++; b[0] = 4; b[1] = -1; return 9; }
            CHECK(!reel_test_fullscreen(), "f: still full screen");
            break;
        case P_URLFILE:                                               /* yt-dlp -g's output dropped, nothing playing */
            if (!base_url)
                break;
            if (phase_step == 0) { phase_step++; click(b, 1000, 40, 2, -2, 1); return 6; }   /* Full screen at start on */
            if (phase_step == 1) { phase_step++; b[0] = 4; b[1] = -1; return 9; }
            if (phase_step++ == 2) {
                FILE *f;
                strcpy(scrap, "/tmp/reel_ytdlpXXXXXX");
                close(mkstemp(scrap));
                f = fopen(scrap, "w");
                fprintf(f, "%s/net_video_only.mp4?mime=video%%2Fmp4\n%s/net_sound_only.m4a?mime=audio%%2Fmp4\n",
                        base_url, base_url);
                fclose(f);
                message(b, 3, -2, 1, 0xFFF, scrap);
                return 18;
            }
            unlink(scrap);
            CHECK(win_open && title_ptr && strstr((char *)title_ptr, "Opening") && !reel_test_video(),
                  "nothing playing: the window should say it's opening (open %d, title '%s')", win_open,
                  title_ptr ? (char *)title_ptr : "");
            break;
        case P_URLBAD: {                                              /* a web page: the reason, and the one playing stays */
            static int reports_before;
            static ReelCore *was;
            if (!base_url)
                break;
            if (phase_step == 0) {
                phase_step++;
                reports_before = reports;
                was = v;
                snprintf(url_field, 1024, "%s/page.html", base_url);  /* a web page: HTML */
                key_event(b, URLW, 13);
                return 8;
            }
            if (phase_step++ < 5000 && reports == reports_before) {
                fake_time += 0.01;
                usleep(2000);
                return 0;
            }
            CHECK(reports == reports_before + 1 && reel_test_video() == was && strstr(last_report, "web page, not a video"),
                  "a web page: %d reports ('%s'), still playing %d", reports - reports_before, last_report,
                  reel_test_video() == was);
            printf("  a web page: %s\n", last_report);
            break;
        }
        case P_HLSREL: {                                              /* a saved HLS playlist with relative names */
            static char master[64];
            if (!base_url)
                break;
            if (phase_step == 0) {
                FILE *f;
                phase_step++;
                setenv("Wimp$ScrapDir", "/tmp/reel_test_scrap", 1);
                strcpy(master, "/tmp/reel_masterXXXXXX");
                close(mkstemp(master));
                f = fopen(master, "w");
                fprintf(f, "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=500000,RESOLUTION=322x184\nhlsv.m3u8\n");
                fclose(f);
                if (url_open) { key_event(b, URLW, 27); return 8; }   /* (start with the window shut) */
                return 0;
            }
            if (phase_step == 1) {
                phase_step++;
                message(b, 3, -2, 1, 0xFFF, master);                   /* dropped on the icon */
                return 18;
            }
            if (phase_step == 2) {
                phase_step++;
                CHECK(url_open && url_label_text && strstr(url_label_text, "came from"),
                      "a relative HLS playlist: the window should ask where it came from (open %d, label '%s')",
                      url_open, url_label_text ? url_label_text : "");
                snprintf(url_field, 1024, "not an address");
                key_event(b, URLW, 13);
                return 8;
            }
            if (phase_step == 3) {
                phase_step++;
                CHECK(url_open && strstr(last_report, "isn't a web address"), "text given: '%s', open %d", last_report, url_open);
                snprintf(url_field, 1024, "%s/live/master.m3u8?session=1", base_url);
                fake_time += 1.0;                                     /* (typing it takes a while: not a playlist add) */
                hls_before = reel_test_video();
                key_event(b, URLW, 13);
                return 8;
            }
            unlink(master);
            {
                char want[256], got[512] = "";
                FILE *f = fopen("/tmp/reel_test_scrap.ReelHLS", "r");
                if (f) { size_t n = fread(got, 1, sizeof(got) - 1, f); got[n] = 0; fclose(f); }
                snprintf(want, sizeof(want), "\n%s/live/hlsv.m3u8\n", base_url);
                CHECK(!url_open && strstr(got, want) && url_label_text && strstr(url_label_text, "yt-dlp"),
                      "made whole: open %d, label '%s', file:\n%s", url_open, url_label_text ? url_label_text : "", got);
            }
            break;
        }
        case P_ARGURL: {                                              /* *Reel <web address>: from a second copy */
            static ReelCore *was;
            static char url[512];
            if (!base_url)
                break;
            if (phase_step == 0) {
                phase_step++;
                was = reel_test_video();
                setenv(APP_NAME "$UserAgent", "ReelTest-UA/1.0", 1);    /* (run.sh looks for it in the server's log) */
                snprintf(url, sizeof(url), "%s/long_h264_aac_322_184.mp4?from=commandline", base_url);
                message(b, 3, -2, -1, 0xFFF, url);                     /* (as a second copy sends it) */
                return 17;
            }
            if (phase_step++ < 5000 && (reel_test_video() == was || !reel_test_video())) {
                fake_time += 0.01;
                usleep(2000);
                return 0;
            }
            v = reel_test_video();
            CHECK(v && v != was && reelcore_width(v) == 322, "*Reel <address>: it didn't open (%d nulls; last report '%s')",
                  phase_step, last_report);
            printf("  *Reel <web address> (from a second copy): opened after %d nulls\n", phase_step);
            unsetenv(APP_NAME "$UserAgent");
            break;
        }
        case P_HLSRELOPENING: {
            ReelCore *was = hls_before;                               /* (a local file: it may open at once) */
            if (!base_url)
                break;
            if (phase_step++ < 5000 && (reel_test_video() == was || !reel_test_video())) {
                fake_time += 0.01;
                usleep(2000);
                return 0;
            }
            v = reel_test_video();
            CHECK(v && v != was && reelcore_width(v) == 322, "the rebased HLS playlist didn't open (%d nulls; last report '%s')", phase_step, last_report);
            CHECK(title_ptr && strstr((char *)title_ptr, "reel_master"), "HLS title: '%s'", title_ptr ? (char *)title_ptr : "");
            printf("  a saved HLS playlist, given its address, opened after %d nulls\n", phase_step);
            unsetenv("Wimp$ScrapDir");
            break;
        }
        case P_CLOSE: case P_CLOSE2:
            if (phase_step++ == 0) { memset(b, 0, 4); b[0] = WIN; return 3; }
            CHECK(!reel_test_video() && !win_open, "close didn't close");
#ifdef REEL_EGL
            CHECK(fake_surfaces == 0, "close left %d EGL surfaces", fake_surfaces);
#endif
            break;
        case P_TYPES: {                                               /* File types: Never / While running / Always, and ticks */
            /* items: 0 Never, 1 While running, 2 Always; 3 AVI, 4 MPEG (the fake MimeMap's); 5 Data, by name */
            static int acks0;
            char want[400], types[600] = "", var[48];
            FILE *f;
            const char *dir = getenv(APP_NAME "$Dir");
            snprintf(var, sizeof(var), "Alias$@RunType_FB2");
            snprintf(want, sizeof(want), "/%s %%*0", dir ? dir : "?");
            snprintf(types, sizeof(types), "%s/Types", choices_dir);
            if ((f = fopen(types, "r")) != NULL) { size_t n = fread(types, 1, sizeof(types) - 1, f); types[n] = 0; fclose(f); }
            else types[0] = 0;
            if (phase_step == 0) {
                /* the default (While running, all ticked): no Run aliases of ours, and the other
                   program's (planted at the start) left alone */
                int o = fvar_find("Alias$@RunType_BF8");
                char ow[80];
                snprintf(ow, sizeof(ow), "/fake/!%sX %%*0", APP_NAME);
                CHECK(o >= 0 && !strcmp(fvar_val[o], ow), "another program's Run alias was taken for ours: BF8 '%s'",
                      o >= 0 ? fvar_val[o] : "(deleted)");
                if (o >= 0)
                    fvar_name[o][0] = 0;                                          /* (gone now, for what follows) */
                CHECK(fvar_find(var) < 0 && fvar_find("Alias$@RunType_BF8") < 0, "While running set a Run alias");
                snprintf(fvar_name[fvar_n], sizeof(fvar_name[0]), "Alias$@RunType_FFD");   /* another program ran Data files */
                snprintf(fvar_val[fvar_n++], sizeof(fvar_val[0]), "Run <Other$Dir> %%*0");
                phase_step++; click(b, 1000, 40, 2, -2, 1); return 6;                  /* the icon bar menu */
            }
            if (phase_step == 1) { phase_step++; b[0] = 2; b[1] = 2; b[2] = -1; return 9; }   /* File types > Always */
            if (phase_step == 2) {
                int i = fvar_find(var), d = fvar_find("Alias$@RunType_FFD"), o = fvar_find("Alias$" APP_NAME "OldRunData");
                char wd[300];
                snprintf(wd, sizeof(wd), "Obey %s.RunData %%*0", dir ? dir : "?");
                CHECK(i >= 0 && !strcmp(fvar_val[i], want), "Always: %s = '%s' (want '%s')", var, i >= 0 ? fvar_val[i] : "(unset)", want);
                CHECK(fvar_find("Alias$@RunType_BF8") >= 0, "Always: MPEG's Run alias not set");
                CHECK(d >= 0 && !strcmp(fvar_val[d], wd) && o >= 0 && !strcmp(fvar_val[o], "Run <Other$Dir> %*0"),
                      "Always, Data: RunType_FFD '%s' (want '%s'), old '%s'", d >= 0 ? fvar_val[d] : "(unset)", wd, o >= 0 ? fvar_val[o] : "(unset)");
                CHECK(strstr(types, "Set Alias$@RunType_FB2 /<" APP_NAME "$Dir> %%*0\n") &&
                      strstr(types, "Set Alias$@RunType_FFD Obey <" APP_NAME "$Dir>.RunData %%*0"), "Types file: '%s'", types);
                CHECK(choices_has("open_mode always") && choices_has("open_types FB2 BF8") && choices_has("open_data 1"),
                      "the choice wasn't saved in Choices");
                phase_step++; click(b, 1000, 40, 2, -2, 1); return 6;
            }
            if (phase_step == 3) { phase_step++; b[0] = 2; b[1] = 3; b[2] = -1; return 9; }   /* AVI: off */
            if (phase_step == 4) {
                CHECK(fvar_find(var) < 0 && !strstr(types, "RunType_FB2") && fvar_find("Alias$@RunType_BF8") >= 0,
                      "AVI unticked: %s still set, Types '%s'", var, types);
                CHECK(choices_has("open_types BF8\n"), "unticked AVI not saved");
                acks0 = acks;
                phase_step++; message(b, 5, 0, 0, 0xFB2, "/tmp/reel_test_other/avi"); return 17;  /* an AVI double-clicked */
            }
            if (phase_step == 5) {
                CHECK(acks == acks0, "an unticked type's double-click was claimed");
                phase_step++; click(b, 1000, 40, 2, -2, 1); return 6;
            }
            if (phase_step == 6) { phase_step++; b[0] = 2; b[1] = 1; b[2] = -1; return 9; }   /* While running */
            if (phase_step == 7) {
                int d = fvar_find("Alias$@RunType_FFD");
                CHECK(fvar_find("Alias$@RunType_BF8") < 0 && !strstr(types, "Set Alias"), "While running left Run aliases: '%s'", types);
                CHECK(d >= 0 && !strcmp(fvar_val[d], "Run <Other$Dir> %*0") && fvar_find("Alias$" APP_NAME "OldRunData") < 0,
                      "While running: RunType_FFD '%s' (want the other program's back)", d >= 0 ? fvar_val[d] : "(unset)");
                phase_step++; click(b, 1000, 40, 2, -2, 1); return 6;
            }
            if (phase_step == 8) { phase_step++; b[0] = 2; b[1] = 0; b[2] = -1; return 9; }   /* Never */
            if (phase_step == 9) {
                acks0 = acks;
                phase_step++; message(b, 5, 0, 0, 0xBF8, clip1); return 17;           /* an MPEG double-clicked */
            }
            if (phase_step == 10) {
                CHECK(acks == acks0 && choices_has("open_mode never"), "Never: a double-click was claimed (%d acks)", acks - acks0);
                phase_step++; message(b, 3, -2, -1, 0xFFF, "/tmp/reel_test_other/none"); return 17;   /* from a second copy */
            }
            CHECK(acks == acks0 + 1, "a file from a second copy wasn't taken");
            printf("  File types: Always (%s = %s, Types file), AVI unticked (not claimed), While running (aliases off,\n"
                   "  Data's given back), Never (not claimed); a second copy's file taken\n", var, want);
            break;
        }
        /* ---- subtitles found for a video: beside it named for it, and in Subs ---- */
        case P_SUBSBESIDE: {
            char txt[200], name[100];
            if (!v)
                break;
            if (phase_step == 0) {
                static const struct { const char *name, *text; } files[] = {
                    { "Film.el.srt", "\xca\xe1\xeb\xe7\xec\xdd\xf1\xe1" },   /* Greek, Windows-1253 */
                    { "Film2.srt", "Another film's" },                          /* not this one's */
                    { "Film.txt", "Not subtitles" },
                    { "Subs/Film.en.srt", "Good morning" },
                    { "Subs/Other.srt", "Listed, not shown" },
                };
                mkdir("/tmp/reel_test_sb", 0777);
                mkdir("/tmp/reel_test_sb/Subs", 0777);
                unlink("/tmp/reel_test_sb/Film.mp4");
                CHECK(symlink(clip1, "/tmp/reel_test_sb/Film.mp4") == 0, "can't make /tmp/reel_test_sb/Film.mp4");
                for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
                    char path[160];
                    FILE *f;
                    snprintf(path, sizeof(path), "/tmp/reel_test_sb/%s", files[i].name);
                    if ((f = fopen(path, "w"))) {
                        fprintf(f, "1\r\n00:00:00,000 --> 00:10:00,000\r\n%s\r\n\r\n", files[i].text);
                        fclose(f);
                    }
                }
                phase_step++;
                message(b, 3, WIN, 1, 0xBF8, "/tmp/reel_test_sb/Film.mp4");   /* DataLoad */
                return 18;
            }
            if (phase_step++ < 30) { fake_time += 0.02; return 0; }
            reelcore_subtitle_text(v, txt, sizeof(txt));
            reelcore_subtitle_track_name(v, reelcore_subtitle_track(v), name, sizeof(name));
            printf("  subtitles found: %d tracks, showing %s (read as %s): '%s'\n", reelcore_subtitle_tracks(v), name,
                   reelcore_charset_name(reelcore_subtitle_charset_used(v)), txt);
            CHECK(reelcore_subtitle_tracks(v) == 3, "subtitles found: %d tracks (want Film.el.srt, Subs' two)",
                  reelcore_subtitle_tracks(v));
            CHECK(!strcmp(name, "File: Film.el.srt") && !strcmp(txt, "Καλημέρα") &&
                  reelcore_subtitle_charset_used(v) == REELCORE_CS_1253 && reelcore_subtitles_shown(v),
                  "subtitles found: showing '%s' '%s' as %d (want Film.el.srt, Greek)", name, txt,
                  reelcore_subtitle_charset_used(v));
            reelcore_subtitle_track_name(v, 1, name, sizeof(name));
            CHECK(!strcmp(name, "File: Film.en.srt"), "subtitles found: the 2nd '%s' (want Subs' Film.en.srt)", name);
            reelcore_subtitle_track_name(v, 2, name, sizeof(name));
            CHECK(!strcmp(name, "File: Other.srt"), "subtitles found: the 3rd '%s' (want Subs' Other.srt)", name);
            break;
        }
        case P_SUBCS:                                                 /* Subtitles > Character set > Cyrillic */
        case P_SUBCSAUTO:                                             /* ... > Automatic */
            if (!v)
                break;
            if (phase_step == 0) { phase_step++; click(b, sx(WIN, 100), st(WIN)[2] + 100, 2, WIN, -1); return 6; }
            if (phase_step == 1) {
                phase_step++;
                b[0] = M_SUBS; b[1] = 1 + reelcore_subtitle_tracks(v);   /* (None, the tracks, Character set) */
                b[2] = phase == P_SUBCS ? REELCORE_CS_1251 : REELCORE_CS_AUTO; b[3] = -1;
                return 9;
            }
            {
                char txt[200];
                reelcore_subtitle_text(v, txt, sizeof(txt));
                if (phase == P_SUBCS) {
                    CHECK(reelcore_subtitle_charset_used(v) == REELCORE_CS_1251 && !strcmp(txt, "КблзмЭсб") &&
                          choices_has("subtitle_charset windows-1251"),
                          "Character set Cyrillic: read as %d, '%s'", reelcore_subtitle_charset_used(v), txt);
                    printf("  Subtitles > Character set > Cyrillic: read again, '%s'\n", txt);
                } else
                    CHECK(reelcore_subtitle_charset_used(v) == REELCORE_CS_1253 && !strcmp(txt, "Καλημέρα") &&
                          choices_has("subtitle_charset auto"),
                          "Character set Automatic: read as %d, '%s'", reelcore_subtitle_charset_used(v), txt);
            }
            break;
        case P_QUIT:
            memset(b, 0, 24); b[4] = 0;
            return 17;                                                /* Message_Quit: exits */
        }
        phase++;
        phase_step = 0;
    }
}

#ifdef FAKE_SSB
static int ssb_open, ssb_opens;
static unsigned ssb_played_total;
static int ssb_rate;
#endif
static void final_checks(void)
{
    int w, h, rows;
    (void)w; (void)h; (void)rows;
    CHECK(created == 1 && nicons == 10, "window: created %d, %d icons", created, nicons);
    {   /* Info on the icon bar menu: the standard About this program window, as its submenu */
#ifdef REEL_EGL
        const char *want = "Name:=ReelEGL|Purpose:=Video player, EGL (FFmpeg 5.1.10)|Author:=Andrew Youll|"
                           "Version:=" REEL_VERSION " (" REEL_DATE ")|";
#else
        const char *want = "Name:=Reel|Purpose:=Video player (FFmpeg 5.1.10)|Author:=Andrew Youll|"
                           "Version:=" REEL_VERSION " (" REEL_DATE ")|";
#endif
        CHECK(proginfo_made == 1 && proginfo_icons == 8, "Info window: made %d, %d icons", proginfo_made, proginfo_icons);
        CHECK(!strcmp(proginfo_seen, want), "Info window says %s", proginfo_seen);
        CHECK(proginfo_fields == 4, "Info window: %d of 4 values in grey slabbed-in display fields", proginfo_fields);
        CHECK(bar_info_sub == PROGINFO, "icon bar menu: Info's submenu is %x (want the Info window)", bar_info_sub);
        printf("  Info: %s\n", proginfo_seen);
    }
    CHECK(asks >= 1, "never asked to carry on");
    CHECK(idle_polls > 20, "Wimp_PollIdle used only %d times while playing", idle_polls);
    printf("  %d Wimp_PollIdle calls\n", idle_polls);
#ifdef FAKE_SSB
    CHECK(ssb_played_total > (unsigned)ssb_rate * 4, "SharedSoundBuffer played only %u bytes", ssb_played_total);
    CHECK(!ssb_open, "the sound stream was left open");
    printf("  SharedSoundBuffer: %d streams, %.1f s played\n", ssb_opens, ssb_rate ? ssb_played_total / (ssb_rate * 4.0) : 0);
#endif
#ifdef REEL_EGL
    CHECK(fake_swaps > 20 && fake_plots > 0, "frames: %d swaps, %d redraw plots", fake_swaps, fake_plots);
    printf("  %d swaps, %d redraw plots, window %dx%d, %d acks\n", fake_swaps, fake_plots, opened_w, opened_h, acks);
#else
    {
        const char *dd = getenv(APP_NAME "$DirectDraw");
        int off = dd && !strcmp(dd, "0");
        printf("  straight to the screen: %d pictures; %d redraws after one, %d moved the picture\n",
               direct_changes, redraw_checks, redraw_moved);
        CHECK(off ? !direct_changes && plots > 20 : direct_changes > 20 && redraw_moved == 0,
              "straight to the screen (%s): %d pictures, %d plots, %d of %d redraws after one moved the picture",
              off ? "off" : "on", direct_changes, plots, redraw_moved, redraw_checks);
    }
    CHECK(updates > 20 && plots > 0, "frames: %d updates, %d plots", updates, plots);
    CHECK(clip_ok, "a plot wasn't clipped to the picture");
    printf("  %d updates, %d plots, window %dx%d, %d acks\n", updates, plots, opened_w, opened_h, acks);
#endif
    if (no_mwc) {
        printf("  Without MWC or Portable_Speed2: forward word given %d, %d polls with one, 'slow' held over %d polls, "
               "Portable_Speed2 asked %d times (once: then known absent)\n", mwc_given, pw_polls, held_polls, speed_calls);
        const char *ch = getenv(APP_NAME "$ClockHold");
        int want_calls = ch && !strcmp(ch, "0") ? 0 : 1;   /* (Reel$ClockHold 0: not even asked) */
        CHECK(!mwc_given && !pw_polls && !held_polls && speed_calls == want_calls, "without MWC: forward word given %d, "
              "%d polls with one, 'slow' held over %d polls, Portable_Speed2 asked %d times",
              mwc_given, pw_polls, held_polls, speed_calls);
    } else {
        printf("  MWC's forward word: %d polls with it, event 13 %s; the ARMX6's 'slow' held at 'fast' over %d polls, "
               "put back %d times\n", pw_polls, pw_cleared ? "cleared it" : "not cleared", held_polls, put_back);
        CHECK(mwc_given && pw_polls > 20 && pw_cleared, "MWC's forward word: given %d, %d polls with it, event 13 cleared it %d",
              mwc_given, pw_polls, pw_cleared);
        CHECK(held_polls > 20 && put_back > 0, "'slow' held at 'fast' over %d polls (playing), put back %d times (not playing)",
              held_polls, put_back);
        printf("  Other holders: Reel took 'slow' %d times after 'MWC' let go; the user changed it %d, "
               "put back over someone else's %d times\n", reheld, user_changed, trampled);
        CHECK(reheld > 0 && user_changed && !trampled, "other holders: held %d times after 'MWC', user changed %d, "
              "put back over someone else's %d times", reheld, user_changed, trampled);
    }
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    fflush(stdout);
    _exit(fails ? 1 : 0);
}

static int vis_pic_y0(int w) { return w == FULL ? st(w)[2] : st(w)[2] + 64; }

static int pending_rect;


#ifdef FAKE_SSB
/* SharedSoundBuffer + StreamManager: plays what was added at the stream's
   rate while not paused, going by fake_time. */
static int ssb_playing;
static unsigned ssb_added, ssb_played, ssb_limit;
static double ssb_last;
static void ssb_advance(void)
{
    if (ssb_open && ssb_playing && fake_time > ssb_last) {
        unsigned n = (unsigned)((fake_time - ssb_last) * ssb_rate * 4) & ~3u;
        if (n > ssb_added - ssb_played) n = ssb_added - ssb_played;
        ssb_played += n;
        ssb_played_total += n;
    }
    ssb_last = fake_time;
}
static int fake_ssb(int swi, _kernel_swi_regs *in, _kernel_swi_regs *out, _kernel_oserror **e)
{
    static _kernel_oserror full = { 2, "full" }, unknown = { 3, "No such SWI" };
    ssb_advance();
    switch (swi) {
    case 0x39:                                                    /* OS_SWINumberFromString */
        if (!strncmp((char *)(intptr_t)in->r[1], "VideoOverlay_", 13) ||
            !strncmp((char *)(intptr_t)in->r[1], "MWC_", 4))
            return 0;                                             /* (the fake VideoOverlay's, MWC's) */
        *e = strncmp((char *)(intptr_t)in->r[1], "SharedSoundBuffer_", 18) &&
             strncmp((char *)(intptr_t)in->r[1], "StreamManager_", 14) ? &unknown : NULL;
        return 1;
    case 0x55FC0: ssb_open = 1; ssb_opens++; ssb_playing = 1; ssb_added = ssb_played = 0;
                  out->r[0] = 7; *e = NULL; return 1;             /* OpenStream (plays until paused) */
    case 0x55FCE: out->r[0] = 9; *e = NULL; return 1;             /* ReturnStreamHandle */
    case 0x57287: ssb_limit = in->r[1]; *e = NULL; return 1;      /* SetBuffer */
    case 0x55FC5: ssb_rate = in->r[1] / 1024; *e = NULL; return 1;/* SampleRate */
    case 0x55FC4: *e = NULL; return 1;                            /* Volume */
    case 0x55FC9: ssb_playing = in->r[1] & 1; *e = NULL; return 1;/* Pause */
    case 0x55FC1: ssb_open = 0; *e = NULL; return 1;              /* CloseStream */
    case 0x57282:                                                 /* AddBlock */
        if (ssb_added - ssb_played + in->r[2] > ssb_limit) { *e = &full; return 1; }
        ssb_added += in->r[2]; *e = NULL; return 1;
    case 0x57288: out->r[0] = ssb_added; out->r[1] = ssb_played; *e = NULL; return 1;   /* BufferStats */
    }
    return 0;
}
#endif

/* libavformat's AcornSSL backend (patch 0018) refers to UnixLib's
   __get_ro_socket; Reel never opens https */
__attribute__((weak)) int __get_ro_socket(int fd) { return fd; }


_kernel_oserror *_kernel_swi(int swi, _kernel_swi_regs *in, _kernel_swi_regs *out)
{
    static _kernel_oserror err = { 1, "fake" };
    int *b = (int *)(intptr_t)in->r[1];
#ifdef FAKE_SSB
    {
        _kernel_oserror *e;
        if (fake_ssb(swi, in, out, &e))
            return e;
    }
#endif
    switch (swi) {
    case 0x1E:                                                            /* OS_Module: the RMA */
        if (in->r[0] == 6) { out->r[2] = (intptr_t)calloc(1, in->r[3]); return NULL; }
        if (in->r[0] == 7) { free((void *)(intptr_t)in->r[2]); return NULL; }
        return &err;
    case 0x5B158:                                     /* MWC_SetForwardWord (ROOL's chunk &5B140 + &18) */
        if (no_mwc)
            return &err;
        mwc_word = (volatile int *)(intptr_t)in->r[0];
        mwc_given |= mwc_word != NULL;
        return NULL;
    case 0x62FCE:                                                         /* Portable_Speed2 */
        speed_calls++;
        if (no_mwc)
            return &err;
        if (in->r[0] == 9) { out->r[1] = cpu_slow; out->r[2] = cpu_fast; return NULL; }
        if (in->r[0] == 8) {
            if (cpu_slow == cpu_fast && in->r[1] == 2)
                put_back++;
            if (in->r[1] != cpu_fast && cpu_slow != cpu_fast)
                trampled++;                     /* a 'slow' put back over someone else's */
            if (in->r[1] == cpu_fast && mwc_done)
                reheld++;
            cpu_slow = in->r[1];
            return NULL;
        }
        return &err;
    case 0x39: {                                                          /* OS_SWINumberFromString */
        static const char *const names[] = { "Create", "Destroy", "DisplayBuffer", "MapBuffer", "UnmapBuffer",
                                             "DiscardBuffer", "Vet", "SetScale", "SetWindow", "SetPosition",
                                             "RedrawWindow" };
        const char *n = (const char *)(intptr_t)in->r[1];
        if (!no_mwc && !strcmp(n, "MWC_SetForwardWord")) { out->r[0] = 0x5B158; return NULL; }
        if (ovl_present && !strncmp(n, "VideoOverlay_", 13))
            for (int i = 0; i < 11; i++)
                if (!strcmp(n + 13, names[i])) { out->r[0] = 0x59CC0 + i; return NULL; }
        return &err;
    }
    case 0x59CC0:                                                         /* VideoOverlay_Create */
        ovl_creates++;
        if (ovl_create_fail || ovl_id) return &err;
        memcpy(ovl_sel, (const int *)(intptr_t)in->r[0], sizeof(ovl_sel));
        ovl_fw = ovl_sel[1]; ovl_fh = ovl_sel[2]; ovl_banks = ovl_sel[10];
        for (int i = 0; i < 3; i++) {
            free(ovl_buf[i]);
            ovl_buf[i] = calloc(1, (size_t)ovl_fw * ovl_fh * 3 / 2);
            ovl_arr[i][0] = (int)(intptr_t)ovl_buf[i]; ovl_arr[i][1] = ovl_fw;
            ovl_arr[i][2] = (int)(intptr_t)(ovl_buf[i] + ovl_fw * ovl_fh); ovl_arr[i][3] = ovl_fw / 2;
            ovl_arr[i][4] = (int)(intptr_t)(ovl_buf[i] + ovl_fw * ovl_fh + ovl_fw / 2 * (ovl_fh / 2)); ovl_arr[i][5] = ovl_fw / 2;
        }
        ovl_id = 0x42; ovl_shown = -1; ovl_window = 0;
        out->r[0] = ovl_id; out->r[1] = 1; out->r[2] = 16; out->r[3] = 16; out->r[4] = 4096; out->r[5] = 4096;
        return NULL;
    case 0x59CC1:                                                         /* Destroy */
        if (in->r[0] != ovl_id || !ovl_id) return &err;
        ovl_id = 0; ovl_shown = -1; ovl_destroys++;
        return NULL;
    case 0x59CC2:                                                         /* DisplayBuffer */
        if (in->r[0] != ovl_id || !ovl_id || in->r[1] >= ovl_banks) return &err;
        ovl_shown = in->r[1] < 0 ? -1 : in->r[1];
        if (in->r[1] >= 0) {
            ovl_displays++;
            if (vsync_now() == ovl_last_vsync) ovl_same_vsync++;
            ovl_last_vsync = vsync_now();
        }
        return NULL;
    case 0x59CC3:                                                         /* MapBuffer */
        if (in->r[0] != ovl_id || !ovl_id || in->r[1] < 0 || in->r[1] >= ovl_banks || in->r[1] >= ovl_map_fail_from)
            return &err;
        ovl_unmapped = 0;
        out->r[0] = (int)(intptr_t)ovl_arr[in->r[1]];
        return NULL;
    case 0x59CC4: ovl_unmapped = 1; return NULL;                          /* UnmapBuffer */
    case 0x59CC7: ovl_scale[0] = in->r[1]; ovl_scale[1] = in->r[2]; return NULL;       /* SetScale */
    case 0x59CC8: ovl_window = in->r[1]; return NULL;                     /* SetWindow */
    case 0x59CC9: for (int i = 0; i < 6; i++) ovl_pos[i] = in->r[1 + i]; return NULL;  /* SetPosition */
    case 0x59CCA: ovl_redraws++; return NULL;                             /* RedrawWindow */
    case 0x400C0: out->r[1] = 0x1234; return NULL;                        /* Wimp_Initialise */
    case 0x42681:                                                         /* EnumerateTasks */
        if (other_copy) {                                                 /* another copy of this program */
            static char other_name[16];
            int *t = (int *)(intptr_t)in->r[1];
            snprintf(other_name, sizeof(other_name), "%s\r", APP_NAME);
            t[0] = other_copy; t[1] = (int)(intptr_t)other_name; t[2] = 640 << 10; t[3] = 0;
            out->r[1] = (int)(intptr_t)(t + 4);
        }
        out->r[0] = -1;
        return NULL;
    case 0x35:                                                            /* OS_ReadModeVariable */
        out->r[2] = in->r[1] == 4 || in->r[1] == 5 ? 1 : in->r[1] == 9 ? 5 : in->r[1] == 11 ? SCR_W - 1 :
                    in->r[1] == 12 ? SCR_H - 1 : 0;
        return NULL;
    case 0x400C2: out->r[0] = 1; return NULL;                             /* CreateIcon */
    case 0x400D7:                                                         /* Wimp_SetExtent */
        if (in->r[0] == FULL)
            memcpy(full_ext, b, sizeof(full_ext));
        return NULL;
    case 0x400C1:                                                         /* CreateWindow */
        if (b[7] == (int)0x84000012) {                                    /* About this program */
            proginfo_made++; proginfo_icons = b[21];
            proginfo_seen[0] = 0;
            proginfo_fields = 0;
            for (int i = 0; i + 1 < b[21]; i += 2) {
                const int *label = b + 22 + 8 * i, *value = label + 8;
                proginfo_fields += value[4] == (int)0x1700013D && value[6] != -1 && !strcmp((const char *)(intptr_t)value[6], "R2") &&
                                   (unsigned)label[4] >> 28 == 1;
                char row[128];
                snprintf(row, sizeof(row), "%.12s=%s|", (const char *)(label + 5),
                         (value[4] & 0x100) ? (const char *)(intptr_t)value[5] : "?");
                strncat(proginfo_seen, row, sizeof(proginfo_seen) - strlen(proginfo_seen) - 1);
            }
            out->r[0] = PROGINFO; return NULL;
        }
        if (b[7] == (int)0x80000002) { mini_created++; mini_nicons = b[21]; out->r[0] = MINI; return NULL; }
        if (b[7] == (int)0x80000000) { child_created++; child_btype = (b[15] >> 12) & 15; out->r[0] = CHILD; return NULL; }
        if ((b[7] & ~0x10) == (int)0x87000002) {                          /* Open address */
            url_autoredraw = (b[7] & 0x10) != 0;                          /* (not drawn by Reel: the video went into it) */
            url_created++; url_nicons = b[21];
            url_field = (char *)(intptr_t)b[22 + 8 * 1 + 5];              /* icon 1's text */
            url_label_text = (char *)(intptr_t)b[22 + 8 * 0 + 5];         /* icon 0's text */
            out->r[0] = URLW; return NULL;
        }
        if ((b[7] & 0x80000040) == 0x80000040 && !(b[7] & 0x04000000)) { out->r[0] = FULL; return NULL; }
        if (b[7] & 0x10000000) { info_created++; out->r[0] = INFO; return NULL; }      /* v scroll: info */
        created++; nicons = b[21];
        title_ptr = (int *)(intptr_t)b[18];
        out->r[0] = WIN;
        return NULL;
    case 0x400FC:                                                         /* ResizeIcon */
        if (in->r[0] == WIN && in->r[1] >= 0 && in->r[1] < 12)
            for (int i = 0; i < 4; i++) icon_box[in->r[1]][i] = in->r[2 + i];
        if (in->r[0] == MINI && in->r[1] >= 0 && in->r[1] < 12)
            for (int i = 0; i < 4; i++) mini_box[in->r[1]][i] = in->r[2 + i];
        return NULL;
    case 0x400C5:                                                         /* OpenWindow */
        if (b[0] == CHILD) {                                              /* nested in its parent ("TASK", r3) */
            if (in->r[2] != 0x4B534154 || (in->r[3] != WIN && in->r[3] != MINI))
                child_unnested++;
            child_parent = in->r[3];
            child_open = 1;
            memcpy(st(CHILD), b, 32);
            return NULL;
        }
        memcpy(st(b[0]), b, 32);
        st(b[0])[5] = st(b[0])[6] = 0;
        if (b[0] == WIN) { win_open = 1; opened_w = b[3] - b[1]; opened_h = b[4] - b[2]; }
        else if (b[0] == INFO) info_open = 1;
        else if (b[0] == MINI) { mini_open = 1; if (phase == P_ONTOP && b[7] == -1) mini_tops++; }
        else if (b[0] == URLW) url_open = 1;
        else full_open = 1;
        return NULL;
    case 0x400CB:                                                         /* GetWindowState */
        if (b[0] == -2) {                                                 /* the icon bar */
            b[1] = 0; b[2] = 0; b[3] = SCR_W * 2; b[4] = 134; b[5] = b[6] = 0; b[7] = -1;
            return NULL;
        }
        if (b[0] == COVERW) {                                             /* over the picture */
            int *w = st(WIN);
            b[1] = w[1] + 50; b[2] = w[4] - 300; b[3] = w[1] + 400; b[4] = w[4] + 20;
            b[5] = b[6] = 0; b[7] = -1; b[8] = cover_on ? 1 << 16 : 0;
            return NULL;
        }
        memcpy(b + 1, st(b[0]) + 1, 28);
        b[8] = (b[0] == CHILD && child_open) || (b[0] == WIN && win_open) || (b[0] == MINI && mini_open) || (b[0] == FULL && full_open) ||
               (b[0] == INFO && info_open) || (b[0] == URLW && url_open) ? 1 << 16 : 0;
        return NULL;
    case 0x400C6:                                                         /* CloseWindow */
        if (b[0] == CHILD) { child_open = 0; return NULL; }
        if (b[0] == WIN) win_open = 0; else if (b[0] == INFO) info_open = 0; else if (b[0] == MINI) mini_open = 0;
        else if (b[0] == URLW) url_open = 0; else full_open = 0;
        return NULL;
    case 0x400F9:                                                         /* Wimp_TextOp */
        if (in->r[0] == 2 && drawing_info && strlen(info_seen) + strlen((char *)(intptr_t)in->r[1]) + 2 < sizeof(info_seen)) {
            strcat(info_seen, (char *)(intptr_t)in->r[1]);
            strcat(info_seen, "|");
            info_texts++;
        }
        return NULL;
    case 0x400D4:                                                         /* CreateMenu */
        if (b && b[7 + 3] && !strcmp((const char *)(intptr_t)b[7 + 3], "Info"))   /* the icon bar menu */
            bar_info_sub = b[7 + 1];
        for (int i = 0; b && i < 32; i++) {   /* the window menu's Picture submenu, as the Wimp sees it */
            const int *it = b + 7 + 6 * i;
            if (it[3] && (it[2] & 0x100) && !strcmp((const char *)(intptr_t)it[3], "Picture") && it[1] > 0) {
                const int *sub = (const int *)(intptr_t)it[1];
                pic_menu_seen[0] = 0;
                for (int k = 0; k < 8; k++) {
                    const int *si = sub + 7 + 6 * k;
                    snprintf(pic_menu_seen + strlen(pic_menu_seen), sizeof(pic_menu_seen) - strlen(pic_menu_seen), "%s|",
                             si[3] && (si[2] & 0x100) ? (const char *)(intptr_t)si[3] : "(none)");
                    if (si[0] & 0x80)
                        break;
                }
            }
            if (it[0] & 0x80)
                break;
        }
        return NULL;
    case 0x400D1: case 0x400CD: case 0x400DC: return NULL;
    case 0x400D2: caret_win = in->r[0]; return NULL;
    case 0x400D0: drag_win = b[0]; drag_type = b[1]; return NULL;       /* Wimp_DragBox */                      /* SetCaretPosition */
    case 0x400CF:                                                         /* GetPointerInfo */
        if (ptr_fake) { b[0] = ptr_fx; b[1] = ptr_fy; b[2] = ptr_fb; }
        else b[2] = 4;                                                    /* Select */
        return NULL;
    case 0x23: {                                                          /* OS_ReadVarVal */
        int i = fvar_find((const char *)(intptr_t)in->r[0]);
        if (i < 0) return &err;
        out->r[2] = snprintf((char *)(intptr_t)in->r[1], in->r[2], "%s", fvar_val[i]);
        return NULL;
    }
    case 0x24: {                                                          /* OS_SetVarVal */
        const char *n = (const char *)(intptr_t)in->r[0];
        int i = fvar_find(n);
        if (in->r[2] < 0) {
            if (i < 0) return &err;
            fvar_n--; memmove(fvar_name[i], fvar_name[i + 1], sizeof(fvar_name[0]) * (fvar_n - i));
            memmove(fvar_val[i], fvar_val[i + 1], sizeof(fvar_val[0]) * (fvar_n - i));
            return NULL;
        }
        if (i < 0) { i = fvar_n++; snprintf(fvar_name[i], sizeof(fvar_name[0]), "%s", n); }
        snprintf(fvar_val[i], sizeof(fvar_val[0]), "%.*s", in->r[2], (const char *)(intptr_t)in->r[1]);
        return NULL;
    }
    case 0x29:                                                            /* OS_FSControl */
        if (in->r[0] == 18) {                                             /* a filetype's name */
            const char *nm = in->r[2] == 0xFB2 ? "AVI     " : in->r[2] == 0xBF8 ? "MPEG    " : NULL;
            if (!nm) return &err;
            memcpy(&out->r[2], nm, 4); memcpy(&out->r[3], nm + 4, 4);
            return NULL;
        }
        return &err;
    case 0x400DF:                                                         /* ReportError */
        if (((in->r[1] >> 9) & 7) == 4) { asks++; out->r[1] = 3; }        /* our own buttons: "Carry on" */
        else {
            reports++;
            snprintf(last_report, sizeof(last_report), "%s", (const char *)(intptr_t)in->r[0] + 4);
        }
        return NULL;
    case 0x06:                                                            /* OS_Byte */
        if (in->r[0] == 106) {                                            /* select the pointer */
            int want = in->r[1];                                          /* (in may be out) */
            out->r[1] = ptr_shape; ptr_shape = want;
            if (want == 0) ptr_offs++;
            return NULL;
        }
        if (in->r[0] == 19) { vsyncs++; fake_vsync++; }                   /* wait for the vsync */
        else if (in->r[0] == 176)                                         /* vsync counter */
            out->r[1] = vsync_now();
        else if (in->r[0] == 129) out->r[1] = 0;                          /* INKEY: Shift isn't held */
        return NULL;
    case 0x400E7:                                                         /* SendMessage */
        b[2] = ++msg_refs;                                                /* the Wimp fills in my_ref */
        if (in->r[0] == 17 && b[4] == 4 && b[3] == 99) acks++;
        sent_action = b[4]; sent_code = in->r[0]; sent_to = in->r[2]; sent_my_ref = b[2]; sent_your_ref = b[3];
        if (b[4] == 0x10) { sent_win = b[5]; sent_flags = b[9]; }
        if (b[4] == 2) snprintf(scrap, sizeof(scrap), "%s", (const char *)&b[11]);
        if (b[4] == 3) { sent_win = b[5]; sent_icon = b[6]; snprintf(sent_name, sizeof(sent_name), "%s", (const char *)&b[11]); }
        return NULL;
    case 0x400D3:                                                         /* GetCaretPosition */
        b[0] = caret_win; b[1] = caret_win == URLW ? 1 : -1; b[5] = -1;
        return NULL;
    case 0x400DD: if (!other_copy) final_checks(); return NULL;           /* CloseDown */
    case 0x42: out->r[0] = (int)(fake_time * 100); return NULL;           /* OS_ReadMonotonicTime */
    case 0x65: return &err;                                               /* OS_ScreenMode: TBGR anyway */
    case 0x50B00:                                                         /* MimeMap_Translate */
        if (in->r[0] == 3) {                                              /* extension to filetype */
            const char *e = (const char *)(intptr_t)in->r[1];
            out->r[3] = !strcmp(e, "avi") ? 0xFB2 : !strcmp(e, "mp4") || !strcmp(e, "m4v") || !strcmp(e, "mpg") ? 0xBF8 : -1;
            return out->r[3] < 0 ? &err : NULL;
        }
        if (in->r[0] == 2) {                                              /* MIME type to filetype */
            out->r[3] = !strcmp((const char *)(intptr_t)in->r[1], "application/json") ? 0xF79 : 0xFFF;
            return NULL;
        }
        strcpy((char *)(intptr_t)in->r[3], in->r[1] == 0xBF8 ? "video/mpeg" : "text/plain");
        return NULL;
    case 0x400C9: case 0x400C8: {                                         /* Update/RedrawWindow */
        int w = b[0], *s = st(w);
        if (swi == 0x400C9) updates++;
        if (swi == 0x400C8 && (w == WIN || w == FULL) && direct_since_plot) {
            if (!redraw_before)                                           /* checked at GetRectangle */
                redraw_before = malloc((size_t)SCR_W * SCR_H * 4);
            memcpy(redraw_before, fb(), (size_t)SCR_W * SCR_H * 4);
            redraw_checks++;
            direct_since_plot = 2;
        }
        if (swi == 0x400C9 && w == FULL) { full_updates++; memcpy(full_upd, b + 1, sizeof(full_upd)); }
        drawing_info = w == INFO;
        if (w == INFO && swi == 0x400C9) { info_updates++; info_seen[0] = 0; }
        memcpy(b + 1, s + 1, 24);                                         /* visible box, scroll */
        b[7] = s[1]; b[8] = s[2]; b[9] = s[3]; b[10] = s[4];              /* one rectangle: all of it */
        pending_rect = 1;
        out->r[0] = (w == WIN && win_open) || (w == FULL && full_open) || (w == INFO && info_open) || (w == MINI && mini_open);
        return NULL;
    }
    case 0x400CA:                                                         /* GetRectangle: no more */
        if (direct_since_plot == 2) {
            if (memcmp(redraw_before, fb(), (size_t)SCR_W * SCR_H * 4))
                redraw_moved++;
            direct_since_plot = 0;
            fb_plots_seen = plots;
        }
        out->r[0] = 0;
        return NULL;
    case 0x46: {                                                          /* OS_WriteN: VDU 24 */
        const unsigned char *v = (const unsigned char *)(intptr_t)in->r[0];
        int y0 = (short)(v[3] | v[4] << 8), y1 = (short)(v[7] | v[8] << 8);
        int w = full_open ? FULL : mini_open ? MINI : WIN;
        if (v[0] != 24 || y0 < vis_pic_y0(w) || y1 >= st(w)[4]) clip_ok = 0;
        clip_box[0] = (short)(v[1] | v[2] << 8); clip_box[1] = y0;
        clip_box[2] = (short)(v[5] | v[6] << 8); clip_box[3] = y1;
        return NULL;
    }
    case 0x2E: {                                                          /* OS_SpriteOp 52 */
        const int *spr = (const int *)(intptr_t)in->r[2];
        if (in->r[0] != 52 + 512 || spr[7] != 31 || spr[8] != 44) return &err;
        plots++;
        fb_plot(spr, in->r[3], in->r[4]);
        return NULL;
    }
    case 0x31: {                                                          /* OS_ReadVduVariables */
        const int *vars = (const int *)(intptr_t)in->r[0];
        int *vals = (int *)(intptr_t)in->r[1];
        for (; *vars != -1; vars++, vals++)
            *vals = *vars == 148 ? (int)(intptr_t)fb() : *vars == 6 ? SCR_W * 4 : 0;
        return NULL;
    }
    case 0x400E1:                                                         /* Wimp_PollIdle */
        idle_polls++;
        if (in->r[2] > (int)(fake_time * 100) + 1 && next_is_null())
            fake_time = in->r[2] / 100.0 - 0.02;                          /* slept: time passes */
        /* fallthrough */
    case 0x400C7: {                                                       /* Wimp_Poll */
        fb_look();
        last_mask = in->r[0];
        last_poll_idle = swi == 0x400E1;
        if (mwc_word && (in->r[0] & 1 << 22) && in->r[3] == (intptr_t)mwc_word)
            pw_polls++;
        if (cpu_slow == cpu_fast)
            held_polls++;
        if (no_mwc)
            ;
        else if (put_back == 1 && !mwc_done && !mwc_holding && cpu_slow != cpu_fast) {
            mwc_saved = cpu_slow;               /* 'MWC' holds it */
            cpu_slow = cpu_fast;
            mwc_holding = 1;
        } else if (mwc_holding && ++mwc_held_polls > 40) {
            if (cpu_slow == cpu_fast)
                cpu_slow = mwc_saved;           /* and lets go */
            mwc_holding = 0;
            mwc_done = 1;
        }
        if (!no_mwc && put_back == 2 && cpu_slow == cpu_fast && !mwc_holding && !user_changed) {
            cpu_slow = 1;                       /* the user changes 'slow' while Reel holds it */
            user_changed = 1;
        }
        if (pw_sent && !*mwc_word)
            pw_cleared = 1;
        if (pw_polls == 50 && !pw_sent && mwc_word) {   /* a thread wants core 0: the poll word set */
            *mwc_word = 1;
            pw_sent = 1;
            out->r[0] = 13;
            return NULL;
        }
        out->r[0] = next_event(b);
        return NULL;
    }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    char *args[2] = { "reel", NULL };
    setvbuf(stdout, NULL, _IONBF, 0);
    clip1 = argv[1];
#ifdef REEL_EGL
    fake_scr_w = SCR_W; fake_scr_h = SCR_H;
    fake_gpu = 1;                       /* (GPU presentation: off until chosen) */
    fake_gpu_size = gpu_size;
#endif
    clip2 = argv[2];
    clip3 = argc > 3 ? argv[3] : NULL;
    setenv(APP_NAME "$Dir", "/fake/!" APP_NAME, 1);
    /* another program beside us whose name starts with ours (!Reel and
       !ReelEGL): its Run alias isn't ours, so it's left alone */
    snprintf(fvar_name[fvar_n], sizeof(fvar_name[0]), "Alias$@RunType_BF8");
    snprintf(fvar_val[fvar_n++], sizeof(fvar_val[0]), "/fake/!%sX %%*0", APP_NAME);
    base_url = getenv("REEL_TEST_URL");
    no_mwc = getenv("REEL_TEST_NO_MWC") != NULL;
    (void)title;
    strcpy(choices_dir, "/tmp/reelchoicesXXXXXX");                        /* a fresh Choices directory */
    if (!mkdtemp(choices_dir))
        return 1;
    setenv("Reel$ChoicesDir", choices_dir, 1);
    setenv("ReelEGL$ChoicesDir", choices_dir, 1);
    {   /* started with a file while another copy runs (its Run alias): the file goes to that copy */
        char *two[3] = { "reel", (char *)"/tmp/reel_test_other/avi", NULL };
        other_copy = 0x4E21;
        reel_main(2, two);
        CHECK(sent_code == 17 && sent_to == 0x4E21 && sent_action == 3 && sent_win == -2 && sent_icon == -1 &&
              !strcmp(sent_name, "/tmp/reel_test_other/avi"),
              "a second copy with a file: sent %x (code %d) to %x, window %d icon %d, '%s' (want a DataLoad to the running one)",
              sent_action, sent_code, sent_to, sent_win, sent_icon, sent_name);
        printf("  a second copy passed its file to the running one\n");
        sent_action = sent_code = sent_to = 0;
    }
    {   /* *Reel <web address> while a copy runs: a short one as it is; a long one
           (longer than a message holds) in a file of addresses, in <Wimp$ScrapDir> */
        static char longurl[1200];
        char *two[3] = { "reel", (char *)"https://example.com/live/playlist.m3u8", NULL }, want[300], got[1300] = "";
        FILE *f;
        reel_main(2, two);
        CHECK(sent_action == 3 && !strcmp(sent_name, "https://example.com/live/playlist.m3u8"),
              "a second copy with a short address: sent %x '%s'", sent_action, sent_name);
        snprintf(longurl, sizeof(longurl), "https://rr1.example.com/videoplayback?expire=1790000000&sig=");
        while (strlen(longurl) < 1000)
            strcat(longurl, "0123456789abcdef");
        two[1] = longurl;
        setenv("Wimp$ScrapDir", "/tmp/reeltestscrap", 1);
        sent_action = 0;
        reel_main(2, two);
        snprintf(want, sizeof(want), "/tmp/reeltestscrap.%sAddress", APP_NAME);
        if ((f = fopen(want, "r")) != NULL) {
            if (!fgets(got, sizeof(got), f)) got[0] = 0;
            fclose(f);
            remove(want);
        }
        got[strcspn(got, "\n")] = 0;
        CHECK(sent_action == 3 && !strcmp(sent_name, want) && !strcmp(got, longurl),
              "a second copy with a long address: sent %x '%s' (want '%s'), the file %s", sent_action, sent_name, want,
              strcmp(got, longurl) ? "doesn't hold it" : "holds it");
        printf("  a second copy passed a web address to the running one (a long one in a file)\n");
        unsetenv("Wimp$ScrapDir");
        other_copy = 0;
        sent_action = sent_code = sent_to = 0;
    }
    reel_main(1, args);
    return 1;
}
