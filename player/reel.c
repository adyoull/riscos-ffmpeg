/*
 * Reel - a video player for the RISC OS desktop, on FFmpeg (via reelcore).
 *
 * A normal Wimp application: an icon on the icon bar, and one window with
 * the picture above a row of controls (play/pause, back and forward 10 s,
 * a position bar you can click, the time, the volume, full screen). Drop a
 * video file on the icon or the window, or double-click one in the Filer
 * while Reel is loaded; several dropped at once make a playlist. Full
 * screen is a window with no furniture that covers the screen. The mini
 * player is another, small one above the icon bar (Play/Pause, the position
 * bar, Normal), optionally kept on top while playing.
 *
 * Playback options (window menu): window size, picture size, speed
 * (atempo in reelcore), sound track, A-B repeat, loop, fast decoding,
 * vsync full screen. Both windows have a resize grip in the bottom right
 * corner (the Wimp's own size drag, Wimp_DragBox type 2; the windows have
 * no scroll bars, so no size icon); the mini player keeps the video's
 * shape. The mini player decodes with REELCORE_FAST_LIGHT (no deblocking
 * of pictures nothing is predicted from). The volume, keep on top, the
 * mini player's place and size and where each file was stopped are kept
 * in Choices:Reel (ReelEGL).
 *
 * reelcore (reelcore/) is the player core: it reads, decodes, plays the
 * sound (SharedSoundBuffer, the clock) and says when a picture is due.
 * Drawing, Reel: each new frame is converted and scaled by swscale (NEON)
 * with reelcore_draw_pixels() into a 32bpp sprite of the picture area's
 * size, letterboxed, in the screen's own colour order, and plotted 1:1 with
 * OS_SpriteOp (clipped to the picture area). ReelEGL (-DREEL_EGL): into an
 * EGL surface instead, with ffegl (ffegl/, the EGL layer on reelcore).
 * No threads of our own: decoding happens on null events.
 *
 * Keys (window or full screen): Space pause, Left/Right 10 s, Up/Down 1 min,
 * F full screen on/off, Escape leaves full screen, M the mini player, A A-B
 * repeat, N/P next/previous in the playlist, Q closes the video.
 *
 * Media info (window menu, or I): a window with what's in the file (codecs,
 * sizes, rates) and, every second while playing, "stats for nerds": pictures
 * shown and decoded a second, decoding time and speed, conversion and
 * drawing time, late and skipped frames, the sound queue, reading speed.
 *
 * Log: <Wimp$ScrapDir>.ReelLog (ReelEGLLog), written as it goes and
 * started afresh each time Reel starts: the modules and screen found, each
 * file opened, what was done, errors, FFmpeg's messages, and once a second
 * while playing, the state of the picture and the sound (reelcore_debug).
 * Reel$Log (ReelEGL$Log) names another file, or "off". "Log" on the icon
 * bar menu opens it.
 *
 * Info on the icon bar menu: the standard About this program window (name,
 * purpose, author, version from common/version.h), as a submenu.
 *
 * Part of riscos-ffmpeg. GPL v2 or later.
 */
#include <stdarg.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dirent.h>
#include <strings.h>
#include <kernel.h>
#include "reelcore.h"
#include "sources.h"                   /* files, and web addresses given in text */
#include "../common/version.h"
#include "../common/proginfo.h"   /* Info: the standard About this program window */
#include "libavutil/time.h"             /* (av_gettime_relative: the log's times, the drawing's) */

/* Big heap in a dynamic area (the default would share the WimpSlot). Its
   maximum is logical address space reserved whole when the area is made,
   however little is in it; where DALimit allows (1GB on some Pi 4s) 512MB
   was given in full and other programs ran out ("Unable to allocate
   logical address space"). 128MB, and UnixLib adds "Reel Heap 2" and on
   when more is needed. */
#ifdef REEL_EGL
#define EGL_EGLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_riscos.h>
#include "ffegl.h"                      /* ffegl_draw_surface: reelcore's pictures into EGL */
#include "libavutil/error.h"            /* (AVERROR: ffegl_video_draw) */
const char *const __dynamic_da_name = "ReelEGL Heap";
#else
const char *const __dynamic_da_name = "Reel Heap";
#endif
int __dynamic_da_max_size = 128 << 20;

#define OS_WriteN              0x46
#define OS_ReadModeVariable    0x35
#define OS_SpriteOp            0x2E
#define OS_ReadMonotonicTime   0x42
#define OS_ScreenMode          0x65
#define OS_GetEnv              0x10
#define Wimp_Initialise        0x400C0
#define Wimp_CreateWindow      0x400C1
#define Wimp_CreateIcon        0x400C2
#define Wimp_DeleteWindow      0x400C3
#define Wimp_OpenWindow        0x400C5
#define Wimp_CloseWindow       0x400C6
#define Wimp_Poll              0x400C7
#define Hourglass_On           0x406C0
#define Hourglass_Off          0x406C1
#define Wimp_PollIdle          0x400E1
#define Wimp_RedrawWindow      0x400C8
#define Wimp_UpdateWindow      0x400C9
#define Wimp_GetRectangle      0x400CA
#define Wimp_GetWindowState    0x400CB
#define OS_SWINumberFromString 0x39
#define Wimp_SetIconState      0x400CD
#define Wimp_GetPointerInfo    0x400CF
#define Wimp_DragBox           0x400D0
#define Wimp_ForceRedraw       0x400D1
#define Wimp_SetCaretPosition  0x400D2
#define Wimp_GetCaretPosition  0x400D3
#define Wimp_CreateMenu        0x400D4
#define Wimp_ProcessKey        0x400DC
#define Wimp_CloseDown         0x400DD
#define Wimp_ReportError       0x400DF
#define Wimp_SendMessage       0x400E7
#define Wimp_ResizeIcon        0x400FC
#define Wimp_SetColour         0x400E6
#define Wimp_TextOp            0x400F9
#define OS_Plot                0x45
#define MimeMap_Translate      0x50B00
#define TaskManager_EnumerateTasks 0x42681

#define MSG_QUIT        0
#define MSG_DATASAVE    1
#define MSG_DATASAVEACK 2
#define MSG_DATALOAD    3
#define MSG_DATALOADACK 4
#define MSG_DATAOPEN    5
#define MSG_DATAREQUEST 0x10
#define MSG_PREQUIT     8
#define MSG_MODECHANGE  0x400C1

#ifdef REEL_EGL
#define APP     "ReelEGL"
#define ICON    "!reelegl"
#define PURPOSE "Video player, EGL"
#define IPU_WANTED 0        /* (the IPU writes the screen: Reel's straight-to-screen drawing only) */
/* the decoder's pictures kept where it wrote them, for the GPU to read
   (ffegl_video_use_images): with GPU presentation on when it opens */
#define YUV_WANTED (gp_wanted() && !getenv(APP "$NoImages"))
#else
#define YUV_WANTED 0
#define APP     "Reel"
#define ICON    "!reel"
#define PURPOSE "Video player"
#endif
#define CH      64          /* height of the controls row, OS units */
#define GAP     4
#define MIN_W   1132        /* narrowest window: the position bar still has room */
#define W_PLAY  104         /* control widths, OS units */
#define W_SKIP  96
#define W_TIME  264         /* room for "12:34 / 1:45:00" or "1:23 / 3:45 1.5x AB" */
#define W_FULL  88
#define W_VOL   128         /* the volume bar */
#define W_GRIP  32          /* the resize grip, bottom right (both windows) */
#define RIGHT(vw) ((vw) - GAP - W_GRIP - GAP)   /* where the controls end: the grip is after them */
/* the mini player: a small window with no furniture above the icon bar */
#define MINI_W  640         /* its width at first, OS units (320 pixels on most screens) */
#define MINI_MIN_W 480      /* narrowest when resized (the grip) */
#define W_NORM  120         /* its "Normal" button: back to the full window */
#define MINI_EDGE 32        /* its default gap from the screen's right edge */
#define MINI_LIFT 16        /* ... and above the icon bar */

static int mini;            /* the mini player is showing (the controls lay out for it) */

static void apply_fast(void);

/* The position bar's track, in work area x, for the window's width */
static void track_x(int vw, int *x0, int *x1)
{
    if (mini) {                         /* Play, the bar, Normal */
        *x0 = GAP + W_PLAY + GAP * 2;
        *x1 = RIGHT(vw) - W_NORM - GAP * 2;
    } else {
        *x0 = GAP + W_PLAY + GAP + W_SKIP + GAP + W_SKIP + GAP * 2;
        *x1 = RIGHT(vw) - W_FULL - GAP - W_VOL - GAP - W_TIME - GAP;
    }
    if (*x1 < *x0 + 16)
        *x1 = *x0 + 16;
}

enum { I_PLAY, I_BACK, I_FWD, I_TRACK, I_FILL, I_TIME, I_FULL, I_VOL, I_VOLFILL, I_GRIP, N_ICONS };
#define I_NORMAL N_ICONS            /* the mini player's own extra icon */

/* the volume bar, in work area x, for the window's width */
static void vol_x(int vw, int *x0, int *x1)
{
    *x1 = RIGHT(vw) - W_FULL - GAP;
    *x0 = *x1 - W_VOL;
}

/* Picture sizes (window menu, Picture) */
enum { PIC_FIT, PIC_FILL, PIC_ORIGINAL, PIC_STRETCH, N_PIC };
static const char *const pic_names[N_PIC] = { "Fit", "Fill (crop)", "Original size", "Stretch" };
static const int pic_flags_of[N_PIC] = { 0, REELCORE_FILL, REELCORE_ORIGINAL, REELCORE_STRETCH };

/* Window sizes (window menu, Window size): the video's size times these, or as big as fits */
enum { SIZE_HALF, SIZE_ACTUAL, SIZE_DOUBLE, SIZE_SCREEN, N_SIZE };
static const char *const size_names[N_SIZE] = { "Half (50%)", "Actual size (100%)", "Double (200%)", "Fit the screen" };

/* Deinterlacing (window menu, Deinterlace): in the menu's order */
static const char *const deint_names[3] = { "Auto", "On", "Off" };
static const int deint_modes[3] = { REELCORE_DEINT_AUTO, REELCORE_DEINT_ON, REELCORE_DEINT_OFF };

/* Speeds (window menu, Speed) */
#define N_SPEED 6
static const double speeds[N_SPEED] = { 0.5, 0.75, 1.0, 1.25, 1.5, 2.0 };
static const char *const speed_names[N_SPEED] = { "0.5x", "0.75x", "Normal", "1.25x", "1.5x", "2x" };

#define LIST_MAX 64                     /* files in the playlist */
/* The Open address field. 0.1.22 and earlier held 1023 characters and
   cut longer addresses off without a word (Raik on the ROOL forum): a
   googlevideo address from yt-dlp often passes 1500, and -g gives two. */
#define URL_TEXT_MAX 8192

typedef struct { int x0, y0, x1, y1; } box_t;

static struct {
    int task, bar_icon;
    int win, full;                      /* the window showing the video (the normal one or the
                                           mini player); the full screen window (0 = none) */
    int main_win, mini_win;             /* the normal window; the mini player (0 = not made yet) */
    int main_st[9];                     /* where the normal window was, while the mini player shows */
    int ontop;                          /* the mini player keeps itself on top while playing */
    int ontop_cs;                       /* when it last looked */
    int mini_w;                         /* the mini player's width, OS units (the grip changes it) */
    int mini_right, mini_bottom;        /* its place: gap from the screen's right edge; bottom
                                           (-1 = just above the icon bar) */
    int fullscreen;                     /* showing full screen */
    int loop;
    int full_start;                     /* a video opens full screen (Choices) */
    int sub_cs;                         /* subtitle files' character set, REELCORE_CS_* (Choices) */
    int vol_osd_cs;                     /* the volume shown on the picture since (keys; 0: not) */
    ReelCore *v;
    ReelCore *opening;                  /* an address being opened (the old video plays on) */
    source_t opening_src;
    int opening_cs;                     /* when it started */
    int opening_win;                    /* the window was opened just to say "Opening" */
    int opening_said;                   /* "Opening" shown (a file's after OPENING_WIN_CS) */
    int opening_net;                    /* what's opening is an address */
    source_t cur;                       /* what's playing */
    char file[256], title[160], time_text[40], play_text[8];
    char name[128];                     /* what's playing, to show: the title, leaf or host */
    int ended;
    /* screen */
    int xeig, yeig, log2bpp, trgb, scr_w, scr_h;   /* scr_* in OS units */
    /* the picture sprite */
    int *area;                          /* sprite area; NULL = none */
    int spr_w, spr_h, spr_rows;         /* pixels; rows allocated (padded) */
    int have_frame;
    box_t pic;                          /* picture area in work area coordinates */
    int vis_w, vis_h;                   /* the window's visible size */
    int last_time_cs;
    int log_cs, log_nulls, log_frames;  /* for the once-a-second log line */
    int64_t log_update_us;              /* ... time in reelcore_update */
    unsigned log_slept;
    int info, info_open;                /* the media info window */
    int proginfo;                       /* Info on the icon bar menu: About this program */
    char info_title[80];
    unsigned st_nulls, draw_n;          /* for its stats: null events, pictures drawn ... */
    double draw_ms;                     /* ... and the time drawing them took (Reel: putting them on the
                                           screen, the conversion and the VPU not counted: those are
                                           convert and decode; ReelEGL: all of it) */
    unsigned direct_n;                  /* pictures converted straight into screen memory */
    unsigned ipu_redrawn;               /* ... by the IPU, then redrawn (covered or moved meanwhile) */
    unsigned ipu_sleeps, ipu_woken;     /* Wimp polls with HWVideoIPU's word; woken by it (reason 13) */
    int ov_cover_cs;                    /* when the overlay was last looked at for windows over it (no new pictures) */
    int ov_pending;                     /* a picture waiting for the overlay's next switch */
    unsigned ov_waited, ov_replaced;    /* for the stats: pictures that waited; replaced before shown */
    unsigned late_base, shown_base;     /* reelcore's counts when played again from the start */
    int sub_last;                       /* the subtitle track V turns back on */
    int nosleep;                        /* Reel$NoSleep: poll flat out, as before 0.1.9 */
    int idle_cs;                        /* after a null: centiseconds we may sleep */
    unsigned slept_cs;                  /* for the stats: sleep asked for */
#ifdef REEL_EGL
    EGLDisplay dpy;
    EGLConfig cfg;
    EGLSurface surf;                    /* work area surface, or the whole screen */
    int surf_w, surf_h, surf_full, surf_scale;
    int surf_shown_w, surf_shown_h;     /* a render-size surface (surf_w x surf_h) shown this size, else 0 */
    int surf_swaps, surf_presented;     /* its swaps so far, and whether the GPU presents it */
    int no_render_size;                 /* render-size work area surfaces: 1 EGL refuses them, 2 not
                                           presented here (the CPU would stretch), 3 APP$NoRenderSize */
#endif
    int wscale;                         /* ReelEGL on a 180 dpi (EX0 EY0) desktop: each video pixel 2x2
                                           (EGL's window scale), so the picture is the size the desktop's
                                           text and icons are; 1 otherwise (and in Reel) */
    int fill_x1;                        /* current right edge of the position fill */
    /* playback options */
    double vol;                         /* the volume bar, 0..1 (the sound is vol squared) */
    int vol_fill_x1;
    int vsync;                          /* full screen: wait for the screen's refresh */
    int pic_mode;                       /* PIC_* */
    int speed_i;                        /* speeds[] */
    int fast;                           /* fast decoding */
    int deint_i;                        /* deint_modes[] */
    int hw_accel;                       /* Hardware acceleration: the overlay when there is one */
    int ab;                             /* A-B repeat: 0 off, 1 A set, 2 repeating */
    double ab_a, ab_b;
    /* the playlist */
    source_t list[LIST_MAX];
    int list_n, list_i;
    /* addresses: the Open address window, and text coming from other programs */
    int url_win;                        /* 0 = not made yet */
    char url_text[URL_TEXT_MAX];         /* (yt-dlp's googlevideo addresses can pass 2000 characters) */
    char hls_pending[256];              /* a saved HLS playlist waiting for its web address */
    int paste_ref;                      /* our Message_DataRequest (Ctrl-V), 0 = none */
    int save_ref;                       /* the DataSaveAck we sent: the DataLoad that follows */
    int scrap_paste;                    /* ... is for the Open address field, not to play */
    int text_types[4];                  /* JSON and M3U filetypes, from MimeMap */
    int last_drop_cs;                   /* when the last file arrived (a batch = one drag) */
} S;

/* ---- small helpers ---------------------------------------------------- */

static _kernel_oserror *swi(int n, _kernel_swi_regs *r) { return _kernel_swi(n, r, r); }

/* ---- Multicore (MWC) and the ARMX6's clock --------------------------------- */

#define Portable_Speed2    0x62FCE

/* MWC's SWIs are found by name (its developer guide: don't hard-code the
   chunk; ROOL allocated &5B140 from build 101, earlier builds used &5E700).
   0 if MWC isn't loaded. */
static int mwc_swi(const char *name)
{
    _kernel_swi_regs r;
    r.r[1] = (intptr_t)name;
    return swi(OS_SWINumberFromString, &r) ? 0 : r.r[0];
}
static int mwc_set_forward_word;        /* MWC_SetForwardWord's number, 0 = none */

/* MWC runs a SWI a decoder thread makes on core 0, in Reel's own Wimp turn:
   while Reel waits in Wimp_Poll, the thread waits with it (one waited 4 s
   on the ARMX6: Multicore's MWCTest24). MWC sets this word (in the RMA)
   when one of Reel's threads wants core 0 (MWC_SetForwardWord, MWC level
   7), and it's Wimp_Poll's poll word: Reel's turn comes at once. NULL
   without MWC. */
static volatile int *fwd_word;

static void lg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void fwd_word_init(void)
{
    _kernel_swi_regs r;
    r.r[0] = 6;                         /* OS_Module 6: claim RMA */
    r.r[3] = sizeof(int);
    if (swi(0x1E, &r))
        return;
    fwd_word = (volatile int *)r.r[2];
    *fwd_word = 0;
    r.r[0] = (intptr_t)fwd_word;
    mwc_set_forward_word = mwc_swi("MWC_SetForwardWord");
    if (!mwc_set_forward_word || swi(mwc_set_forward_word, &r)) {  /* no MWC (or an older one): no poll word */
        r.r[0] = 7;
        r.r[2] = (intptr_t)fwd_word;
        swi(0x1E, &r);
        fwd_word = NULL;
    }
    lg("MWC: %s", fwd_word ? "forward word given (a thread wanting core 0 ends Wimp_Poll)"
                           : "not loaded, or older than level 7 (no forward word)");
}

static void fwd_word_end(void)
{
    _kernel_swi_regs r;
    if (!fwd_word)
        return;
    r.r[0] = 0;
    swi(mwc_set_forward_word, &r);      /* (none from here) */
    r.r[0] = 7;
    r.r[2] = (intptr_t)fwd_word;
    swi(0x1E, &r);
    fwd_word = NULL;
}

/* The ARMX6 drops the whole chip from 1 GHz to its 'slow' speed (324 MHz)
   once the desktop has idled about 2 s, and a player polling for nulls
   with nobody touching the mouse counts as idle (Multicore measured it).
   While a video plays, 'slow' is held at 'fast' (Portable_Speed2 8, as MWC
   does for its workers), and the user's 'slow' put back when it stops.
   Machines without Portable_Speed2, or where they're the same, untouched.
   Shared with other holders (MWC build 83 keeps the same rule): hold only
   if 'slow' differs from 'fast', and put it back only if it still equals
   'fast', so whoever stops first leaves the other's hold and the last one
   out restores the real setting. While another holds it Reel asks again
   at each poll (cpu.held stays 0), so it takes over if they let go. */
static struct { int held, slow, absent, other; } cpu;   /* absent: no Portable_Speed2 (a Pi): never asked again;
                                                             other: 'slow' found at 'fast' already (logged once) */

static void cpu_hold_fast(int on);

/* The user's 'slow' speed and MWC's forward word given back: at the end,
   however Reel ends (atexit, and a crash) */
static void machine_restore(void)
{
    cpu_hold_fast(0);
    fwd_word_end();
}

static void cpu_hold_fast(int on)
{
    _kernel_swi_regs r;
    if (on == cpu.held || cpu.absent)
        return;
    r.r[0] = 9;                         /* the speed indices now: r1 slow, r2 fast */
    if (swi(Portable_Speed2, &r)) {
        cpu.absent = 1;
        lg("clock: no Portable_Speed2 (left alone)");
        return;
    }
    if (on) {
        if (r.r[1] == r.r[2]) {         /* (already: the user's, or MWC holding it) */
            if (!cpu.other)
                lg("clock: 'slow' already 'fast' (%d): the user's, or MWC holding it", (int)r.r[2]);
            cpu.other = 1;
            return;
        }
        cpu.slow = r.r[1];
        r.r[1] = r.r[2];
    } else {
        if (r.r[1] != r.r[2]) {         /* changed since (the user, or another holder): theirs now */
            cpu.held = 0;
            lg("clock: 'slow' changed to %d while held: left as it is", (int)r.r[1]);
            return;
        }
        r.r[1] = cpu.slow;
    }
    r.r[0] = 8;
    if (!swi(Portable_Speed2, &r)) {
        cpu.held = on;
        cpu.other = 0;
        if (on)
            lg("clock: 'slow' (%d) held at 'fast' (%d)", cpu.slow, (int)r.r[1]);
        else
            lg("clock: 'slow' put back to %d", (int)r.r[1]);
    }
}

/* ---- the log ------------------------------------------------------------ */

static FILE *logf;
static char log_path[256];
static int log_t0;
static char log_last[300];
static int log_repeats;

static int now_cs(void)
{
    _kernel_swi_regs r;
    swi(OS_ReadMonotonicTime, &r);
    return r.r[0];
}

static int log_dirty, log_flush_t;    /* written but not flushed; when last flushed */

static void lgv(int urgent, const char *fmt, va_list ap)
{
    int t;
    if (!logf)
        return;
    t = now_cs() - log_t0;
    fprintf(logf, "%4d.%02d ", t / 100, t % 100);
    vfprintf(logf, fmt, ap);
    fputc('\n', logf);
    if (urgent || t - log_flush_t >= 100) {
        fflush(logf);                   /* all there even if we crash */
        log_flush_t = t;
        log_dirty = 0;
    } else
        log_dirty = 1;                  /* (tick() flushes it within a second) */
}

static void lg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void lg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    lgv(1, fmt, ap);
    va_end(ap);
}

static void lg_soon(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void lg_soon(const char *fmt, ...)    /* flushed within a second */
{
    va_list ap;
    va_start(ap, fmt);
    lgv(0, fmt, ap);
    va_end(ap);
}

/* A crash (a damaged stream that trips a decoder up, say): the hardware
   decoders closed (RISC OS doesn't free them: one left open holds the
   VideoCore's memory until a restart, and every later hardware decode
   fails), and the warnings before it written at last; then as before */
static void on_crash(int sig)
{
    lg("crashed: signal %d (%s)", sig, sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS" : sig == SIGILL ? "SIGILL" :
       sig == SIGFPE ? "SIGFPE" : sig == SIGABRT ? "SIGABRT" : "?");   /* (said first: the log can be all that's left) */
    reelcore_hw_close_all();
    machine_restore();
    if (logf)
        fflush(logf);
    signal(sig, SIG_DFL);
    raise(sig);
}

static void catch_crashes(void)
{
    static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
        signal(sigs[i], on_crash);
}

/* FFmpeg's warnings and the like, which a damaged stream can give several
   of a picture: written out once a second, not line by line (0.5-3 ms a
   line on an SD card); errors and Reel's own lines at once */
static void lg_flush_due(void)
{
    if (logf && log_dirty && now_cs() - log_t0 - log_flush_t >= 100) {
        fflush(logf);
        log_flush_t = now_cs() - log_t0;
        log_dirty = 0;
    }
}

/* FFmpeg's and reelcore's messages (AV_LOG_ERROR 16, WARNING 24, INFO 32, VERBOSE 40) */
static void ff_log(int level, const char *line)
{
    if (!strcmp(line, log_last)) {      /* e.g. the same decoder warning every frame */
        log_repeats++;
        return;
    }
    if (log_repeats)
        lg_soon("  (repeated %d more times)", log_repeats);
    log_repeats = 0;
    snprintf(log_last, sizeof(log_last), "%s", line);
    if (level <= 16)
        lg("ERROR %s", line);
    else
        lg_soon("%s%s", level <= 24 ? "warning " : "", line);
}

static void log_module(const char *name)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof(r));
    r.r[0] = 18;                        /* OS_Module 18: look up by name */
    r.r[1] = (intptr_t)name;
    if (_kernel_swi(0x1E, &r, &r) || !r.r[3]) {
        lg("module %s: not loaded", name);
        return;
    }
    {
        const char *base = (const char *)(intptr_t)r.r[3];
        int off = *(const int *)(base + 0x14);
        char help[80];
        int i;
        for (i = 0; off && i < (int)sizeof(help) - 1; i++) {
            char c = base[off + i];
            if (c == 9)
                c = ' ';                /* help strings line up with tabs */
            else if (c < ' ')
                break;
            help[i] = c;
        }
        help[i] = 0;
        lg("module %s: %s", name, off ? help : "(no help string)");
    }
}

static void log_env(const char *name)
{
    const char *v = getenv(name);
    lg("%s = %s", name, v ? v : "(not set)");
}

static void log_open(void)
{
    const char *p = getenv(APP "$Log");
    if (p && !strcmp(p, "off"))
        return;
    if (p && *p)
        snprintf(log_path, sizeof(log_path), "%s", p);
    else {
        const char *scrap = getenv("Wimp$ScrapDir");
        if (!scrap || !*scrap)
            return;
        snprintf(log_path, sizeof(log_path), "%s.%sLog", scrap, APP);
    }
    if (!(logf = fopen(log_path, "w"))) {
        log_path[0] = 0;
        return;
    }
    {
        _kernel_swi_regs r;             /* OS_File 18: make it a Text file */
        r.r[0] = 18;
        r.r[1] = (intptr_t)log_path;
        r.r[2] = 0xFFF;
        _kernel_swi(0x08, &r, &r);
    }
    log_t0 = now_cs();
    lg("%s log (built " __DATE__ " " __TIME__ "), times in seconds", APP);
    log_module("SharedSound");
    log_module("StreamManager");
    log_module("SharedSoundBuffer");
    log_module("SharedUnixLibrary");
    log_module("PThreadTicker");
    log_module("VFPSupport");
    log_env("REELCORE_AUDIO");
    log_env("SDL_AUDIODRIVER");
#ifdef REEL_EGL
    log_env("ReelEGL$NoVsync");
#endif
    reelcore_set_log(ff_log, 1);
}

/* Opens the log in the editor (Filer_Run) */
static void log_show(void);

static int ov_hide(void);

/* ---- the pointer, hidden full screen when the mouse is left alone ---------- */

#define PTR_HIDE_CS 200                 /* no mouse movement this long, full screen: hidden */

static struct {
    int x, y, seen;                     /* where it was last seen */
    int since;                          /* when it last moved (cs) */
    int hidden;                         /* hidden by us (OS_Byte 106, 0) */
    int was;                            /* the pointer shape before (to put back) */
} ptr;

/* Back on the screen, if we hid it */
static void ptr_show(void)
{
    _kernel_swi_regs r;
    if (!ptr.hidden)
        return;
    r.r[0] = 106;                       /* OS_Byte 106: select the pointer */
    r.r[1] = ptr.was & 0x7F ? ptr.was : 1;
    swi(0x06, &r);
    ptr.hidden = 0;
    lg("pointer shown");
}

/* Each null (and a few times a second while it's hidden): full screen, the
   pointer is hidden after PTR_HIDE_CS with no movement or buttons, and
   back as soon as the mouse moves. Reel$NoHidePointer keeps it. */
static void ptr_watch(void)
{
    int b[5], now = now_cs();
    _kernel_swi_regs r;
    if (!S.fullscreen || getenv(APP "$NoHidePointer")) {
        ptr_show();
        ptr.seen = 0;
        return;
    }
    r.r[1] = (intptr_t)b;
    if (swi(Wimp_GetPointerInfo, &r))
        return;
    if (!ptr.seen || b[0] != ptr.x || b[1] != ptr.y || b[2]) {
        ptr.x = b[0];
        ptr.y = b[1];
        ptr.seen = 1;
        ptr.since = now;
        ptr_show();
        return;
    }
    if (!ptr.hidden && now - ptr.since >= PTR_HIDE_CS) {
        r.r[0] = 106;
        r.r[1] = 0;                     /* pointer off */
        if (!swi(0x06, &r)) {
            ptr.was = r.r[1] & 0xFF;
            ptr.hidden = 1;
            lg("pointer hidden (full screen, the mouse left alone)");
        }
    }
}

static void report(const char *text)
{
    _kernel_oserror e;
    _kernel_swi_regs r;
    ptr_show();
    ov_hide();                          /* the overlay would cover the error box */
    e.errnum = 0;
    snprintf(e.errmess, sizeof(e.errmess), "%s", text);
    lg("report: %s", text);
    r.r[0] = (intptr_t)&e;
    r.r[1] = 1 | 16;
    r.r[2] = (intptr_t)APP;
    swi(Wimp_ReportError, &r);
}

static void log_show(void)
{
    char cmd[300];
    _kernel_swi_regs r;
    if (!logf) {
        report("There's no log: " APP "$Log is \"off\", or <Wimp$ScrapDir> isn't set.");
        return;
    }
    fflush(logf);
    snprintf(cmd, sizeof(cmd), "Filer_Run %s", log_path);
    r.r[0] = (intptr_t)cmd;
    if (swi(0x400DE /* Wimp_StartTask */, &r))
        report(log_path);
}

static int mode_var(int var)
{
    _kernel_swi_regs r;
    r.r[0] = -1;
    r.r[1] = var;
    if (swi(OS_ReadModeVariable, &r))
        return 0;
    return r.r[2];
}

static void read_screen(void)
{
    static int logged_w, logged_h, logged_bpp;
    S.xeig = mode_var(4);
    S.yeig = mode_var(5);
    S.log2bpp = mode_var(9);
    S.trgb = S.log2bpp == 5 && (mode_var(0) & 0x4000);
    S.scr_w = (mode_var(11) + 1) << S.xeig;
    S.scr_h = (mode_var(12) + 1) << S.yeig;
    if (S.scr_w != logged_w || S.scr_h != logged_h || S.log2bpp != logged_bpp) {
        logged_w = S.scr_w; logged_h = S.scr_h; logged_bpp = S.log2bpp;
        lg("screen %dx%d pixels (%dx%d OS units), %d bpp, %s", S.scr_w >> S.xeig, S.scr_h >> S.yeig,
           S.scr_w, S.scr_h, 1 << S.log2bpp, S.trgb ? "TRGB" : "TBGR");
    }
}

#ifdef REEL_EGL
static int egl_init(void);
#endif
/* ReelEGL: the window scale for a video of w x h pixels (EGL decides: 2
   on a 180 dpi, EX0 EY0, desktop if twice the size fits; EGL$WindowScale
   1-4 chooses): the window is opened that many times the video's size,
   as at 90 dpi, the controls and text being the desktop's size. 1 in
   Reel, and when EGL can't say. */
static int wscale_for(int w, int h)
{
#ifdef REEL_EGL
    int sc;
    if (w < 1 || h < 1 || egl_init() < 0)
        return 1;
    sc = eglWindowScaleRISCOS(S.dpy, w, h);
    return sc >= 1 && sc <= 4 ? sc : 1;
#else
    (void)w; (void)h;
    return 1;
#endif
}

/* Subtitles, the stats and the volume drawn into a picture shown through
   the overlay: this much bigger (2 at 180 dpi in ReelEGL, window or full
   screen, so the text is the desktop's size; without the overlay the
   window scale enlarges them with the picture) */
static double text_scale(void)
{
#ifdef REEL_EGL
    if (S.xeig == 0 && S.yeig == 0)
        return S.wscale > 1 ? S.wscale : 2;
#endif
    return 1;
}

static __attribute__((unused)) void vdu_clip(int x0, int y0, int x1, int y1)    /* inclusive, OS units */
{
    unsigned char b[9] = { 24, x0 & 255, (x0 >> 8) & 255, y0 & 255, (y0 >> 8) & 255,
                           x1 & 255, (x1 >> 8) & 255, y1 & 255, (y1 >> 8) & 255 };
    _kernel_swi_regs r;
    r.r[0] = (intptr_t)b;
    r.r[1] = 9;
    swi(OS_WriteN, &r);
}

static void format_time(char *buf, size_t n, double s)
{
    int t = s > 0 ? (int)s : 0;
    if (t >= 3600)
        snprintf(buf, n, "%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60);
    else
        snprintf(buf, n, "%d:%02d", t / 60, t % 60);
}

/* ---- the picture sprite ------------------------------------------------ */

/* Full screen with Vsync: the picture converted (into the sprite, or the
   EGL surface), waiting for the screen's next refresh to be plotted
   (show_frame_now) */
static struct { int ready, vsync, cs, now, ipu; } spw;   /* ipu: (Reel) the IPU to draw it at the refresh */

#ifndef REEL_EGL   /* the Reel build: a sprite plotted with OS_SpriteOp */
/* On the Pi small sprites weren't always replotted with their new contents
   (riscos-mesa found this); sprites of 1 MB or more always were, so pad
   with extra rows, which the clipping hides. */
#define MIN_SPRITE_BYTES (1024 * 1024)

/* The bars beside or above and below the picture (its shape kept): drawn
   into the sprite, and plotted, once for each sprite, picture mode and
   video shape, not with every picture (full screen, a wide film: 0.5-3 ms
   a picture). key: what they were drawn for; shown: plotted since. */
static struct { int key[5], drawn, shown; } bars;

/* Straight into screen memory: when nothing is over the picture (Wimp_
   UpdateWindow's first rectangle is all of it), the bars are on screen
   already and nothing is blended over it (reading screen memory back is
   slow), the picture is converted into the screen itself, not into the
   sprite and then plotted (a 720p plot took most of the ARMX6's 30-45 ms
   "draw"). The sprite isn't touched then (stale): a redraw converts the
   picture into it first. Converted on this core alone: from MWC's worker
   cores, writing screen memory took 39 ms a 720p picture on the ARMX6,
   not 11. Reel$DirectDraw 0 switches it off. */
static struct {
    int off;                            /* Reel$DirectDraw 0 */
    int stale;                          /* the sprite doesn't hold the picture on screen */
    int said;                           /* logged the first time */
    int ipu_off;                        /* Reel$IPU 0 */
    int ipu_said;
    int ipu_win, ipu_ox, ipu_oy;        /* the window, and its work area's screen position, at the IPU's start */
    box_t ipu_box;                      /* the screen box the IPU is writing (OS units) */
#ifdef REEL_TEST
    uint8_t *at;                        /* where the last one went (the sprite's top left), if all on the screen */
    int pitch;
#endif
} direct;


static void sprite_free(void)
{
    free(S.area);
    S.area = NULL;
    S.spr_w = S.spr_h = 0;
    S.have_frame = 0;
    bars.drawn = bars.shown = 0;
    spw.ready = 0;
}

static int *sprite_header(void) { return S.area + 4; }
static uint8_t *sprite_pixels(void) { return (uint8_t *)(S.area + 4 + 11); }

static int sprite_make(int w, int h)
{
    size_t rows = h, bytes;
    int *spr, mode;

    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (S.area && S.spr_w == w && S.spr_h == h)
        return 0;
    sprite_free();
    if ((size_t)w * 4 * rows < MIN_SPRITE_BYTES)
        rows = (MIN_SPRITE_BYTES + (size_t)w * 4 - 1) / ((size_t)w * 4);
    bytes = 16 + 44 + (size_t)w * 4 * rows;
    if (!(S.area = calloc(1, bytes)))
        return -1;
    S.area[0] = (int)bytes;             /* area: size, sprites, first, free */
    S.area[1] = 1;
    S.area[2] = 16;
    S.area[3] = (int)bytes;
    spr = sprite_header();
    spr[0] = (int)bytes - 16;
    memcpy(&spr[1], "reel\0\0\0\0\0\0\0\0", 12);
    spr[4] = w - 1;
    spr[5] = (int)rows - 1;
    spr[6] = 0;
    spr[7] = 31;
    spr[8] = 44;
    spr[9] = 44;
    mode = 1 | ((180 >> S.xeig) << 1) | ((180 >> S.yeig) << 14) | (6 << 27);   /* 32bpp TBGR */
    if (S.trgb) {
        _kernel_swi_regs r;
        r.r[0] = 1;                                     /* current mode specifier */
        if (!swi(OS_ScreenMode, &r))
            mode = r.r[1];
    }
    spr[10] = mode;
    S.spr_w = w;
    S.spr_h = h;
    S.spr_rows = (int)rows;
    return 0;
}

/* Converts the current frame into the sprite (black bars around it). */
static void sprite_draw_frame(void)
{
    int flags = pic_flags_of[S.pic_mode], key[5];
    if (!S.v || !S.area)
        return;
    key[0] = S.spr_w; key[1] = S.spr_h; key[2] = S.pic_mode;
    key[3] = reelcore_width(S.v); key[4] = reelcore_height(S.v);
    if (bars.drawn && !memcmp(key, bars.key, sizeof(key)))
        flags |= REELCORE_NO_BORDERS;               /* the bars are there already */
    else
        bars.drawn = bars.shown = 0;
    if (reelcore_draw_pixels(S.v, sprite_pixels(), S.spr_w * 4, S.spr_w, S.spr_h, S.trgb, flags) == 0) {
        S.have_frame = 1;
        direct.stale = 0;
        memcpy(bars.key, key, sizeof(key));
        bars.drawn = 1;
    }
}

/* Plots the sprite with its top left at screen (x, y1), clipped to clip. */
static void sprite_plot(int x, int y1, const box_t *clip)
{
    _kernel_swi_regs r;
    if (!S.area || !S.have_frame)
        return;
    vdu_clip(clip->x0, clip->y0, clip->x1 - 1, clip->y1 - 1);
    r.r[0] = 52 + 512;                  /* PutSpriteScaled, pointer to sprite */
    r.r[1] = (intptr_t)S.area;
    r.r[2] = (intptr_t)sprite_header();
    r.r[3] = x;
    r.r[4] = y1 - (S.spr_rows << S.yeig);
    r.r[5] = 0;                         /* overwrite */
    r.r[6] = 0;                         /* no scaling (the dpi matches the screen) */
    r.r[7] = 0;                         /* no translation: 16/32bpp screens */
    swi(OS_SpriteOp, &r);
}

/* The ARMX6's VPU pictures shown by hardware straight onto the screen,
   while Reel goes back to the Wimp (reelcore_draw_hw_start: riscos-
   reelhwaccel's hwvideo_frame_show, 0.2.52): the conversion off the CPU.
   hwvideo takes the GPU (RISC3D's YUV present on the GC320, with "Use the
   2D core for video" ticked: 6 ms for 720p 1:1, 15-29 ms for 1080p) or else
   IPU2 (18 ms for 720p 1:1, 29-44 ms for 1080p to a 720p-1080p window, in
   tiles each started when the last is done; swscale took 10 ms at 720p 1:1
   on core 0, about 22 at 1080p). ipu_poll, at every Wimp poll, sees it end:
   nulls come every centisecond at least while one is under way, or on the
   IPU's own word. The next picture waits for it (as for a refresh:
   show_frame_now). When it's done the window is looked at again: if
   anything was opened over the picture meanwhile, or it moved, what the
   hardware wrote there is redrawn. Reel$IPU 0 switches it off. */
#define IPU_WANTED (!direct.off && !direct.ipu_off)

/* Can this picture go straight into screen memory? (Its rectangle not
   known yet: direct_draw decides that.) */
static int direct_possible(void)
{
    int key[5];
    if (direct.off || S.log2bpp != 5 || !S.v || !S.area || !bars.drawn || !bars.shown ||
        reelcore_layers_shown(S.v))
        return 0;
    key[0] = S.spr_w; key[1] = S.spr_h; key[2] = S.pic_mode;
    key[3] = reelcore_width(S.v); key[4] = reelcore_height(S.v);
    return !memcmp(key, bars.key, sizeof(key));   /* (the bars on screen are this picture's) */
}

/* In Wimp_UpdateWindow's first rectangle b (window, visible box, scroll,
   clip): if it holds all of want (the picture, work area OS units; area:
   the sprite's box, bars and all), the picture converted into the screen
   there and 1; else 0, nothing done. */
static int direct_draw(int w, const int *b, box_t want, box_t area)
{
    int ox = b[1] - b[5], oy = b[4] - b[6];          /* screen position of work area (0,0) */
    int vars[3] = { 148, 6, -1 }, out[2];           /* ScreenStart, LineLength */
    _kernel_swi_regs r;
    intptr_t col, row;
    if (b[7] > ox + want.x0 || b[8] > oy + want.y0 || b[9] < ox + want.x1 || b[10] < oy + want.y1)
        return 0;                                   /* something over part of it */
    r.r[0] = (intptr_t)vars;
    r.r[1] = (intptr_t)out;
    if (swi(0x31 /* OS_ReadVduVariables */, &r) || !out[0] || out[1] < (S.scr_w >> S.xeig) * 4)
        return 0;
    /* the sprite's top left (perhaps off the screen: only the picture,
       which isn't, is written) */
    col = (ox + area.x0) >> S.xeig;
    row = (S.scr_h - (oy + area.y1)) >> S.yeig;
    if (!direct.ipu_off && !reelcore_draw_hw_busy(S.v) &&
        reelcore_draw_hw_start(S.v, (uint8_t *)(intptr_t)out[0] + row * out[1] + col * 4, out[1], (int)col, (int)row,
                               S.spr_w, S.spr_h, S.trgb, pic_flags_of[S.pic_mode] | REELCORE_NO_BORDERS) == 0) {
        if (!direct.ipu_said)
            lg("drawing with hwvideo_frame_show straight onto the screen");
        direct.ipu_said = 1;
        direct.ipu_win = w;
        direct.ipu_ox = ox;
        direct.ipu_oy = oy;
        direct.ipu_box = (box_t){ ox + want.x0, oy + want.y0, ox + want.x1, oy + want.y1 };
        direct.stale = 1;
        S.direct_n++;
        return 1;
    }
    if (reelcore_draw_pixels(S.v, (uint8_t *)(intptr_t)out[0] + row * out[1] + col * 4, out[1], S.spr_w, S.spr_h,
                             S.trgb, pic_flags_of[S.pic_mode] | REELCORE_NO_BORDERS | REELCORE_ONE_CORE) != 0)
        return 0;
#ifdef REEL_TEST
    direct.at = col >= 0 && row >= 0 && col + S.spr_w <= S.scr_w >> S.xeig && row + S.spr_h <= S.scr_h >> S.yeig
              ? (uint8_t *)(intptr_t)out[0] + row * out[1] + col * 4 : NULL;
    direct.pitch = out[1];
#endif
    if (!direct.said)
        lg("drawing straight into screen memory (%d bytes a line)", out[1]);
    direct.said = 1;
    direct.stale = 1;
    S.direct_n++;
    return 1;
}


/* The picture hwvideo is showing taken on (IPU2: each tile starts the
   next): 0 still going, 1 on the screen (or none). Then the picture is
   checked to have stayed where it was, uncovered; if not, the screen there
   is redrawn (another task's window opened over it meanwhile had the
   picture written over it). */
static int ipu_poll(void)
{
    int r, b[11], all = 0;
    _kernel_swi_regs rr;
    if (!S.v || !reelcore_draw_hw_busy(S.v))
        return 1;
    if ((r = reelcore_draw_hw_poll(S.v)) == 0)
        return 0;
    b[0] = direct.ipu_win;
    b[1] = direct.ipu_box.x0 - direct.ipu_ox;    /* (work area: as it was) */
    b[2] = direct.ipu_box.y0 - direct.ipu_oy;
    b[3] = direct.ipu_box.x1 - direct.ipu_ox;
    b[4] = direct.ipu_box.y1 - direct.ipu_oy;
    rr.r[1] = (intptr_t)b;
    if (r == 1 && !swi(Wimp_UpdateWindow, &rr)) {
        int more = rr.r[0];
        all = more && b[1] - b[5] == direct.ipu_ox && b[4] - b[6] == direct.ipu_oy &&
              b[7] <= direct.ipu_box.x0 && b[8] <= direct.ipu_box.y0 && b[9] >= direct.ipu_box.x1 &&
              b[10] >= direct.ipu_box.y1;
        while (more) {                  /* (nothing drawn: the update just finished) */
            rr.r[1] = (intptr_t)b;
            more = swi(Wimp_GetRectangle, &rr) ? 0 : rr.r[0];
        }
    }
    if (!all) {
        rr.r[0] = -1;                   /* the screen there: every window's part redrawn */
        rr.r[1] = direct.ipu_box.x0;
        rr.r[2] = direct.ipu_box.y0;
        rr.r[3] = direct.ipu_box.x1;
        rr.r[4] = direct.ipu_box.y1;
        swi(Wimp_ForceRedraw, &rr);
        S.ipu_redrawn++;
    }
    return 1;
}

#endif

#ifdef REEL_EGL
/* ---- the picture through riscos-mesa's EGL (the ReelEGL build) ----------

   In the window the picture is a work area EGL surface
   (EGL_WORK_AREA_*_RISCOS: fixed size, top left at work area 0,0), so the
   controls stay ordinary icons. ffegl_draw_surface converts each frame into
   it through EGL_KHR_lock_surface and eglSwapBuffers shows it; redraws
   plot it with eglPlotSurfaceRISCOS in our own Wimp_RedrawWindow loop.
   Full screen uses the whole screen surface (EGL_RISCOS_SCREEN_WINDOW):
   with Vsync (the default) a sprite plotted after the vsync wait
   (eglSwapInterval 1); without, EGL_SINGLE_BUFFER: frames go straight
   into screen memory (no plot; can tear). Only one surface exists at a
   time: switching to or from the mini player makes it again. */

#ifndef EGL_PRESENT_RISCOS
#define EGL_PRESENT_RISCOS 0x3FFD
#endif
#define GP_CHECK_SWAPS 3                /* swaps before asking whether the GPU itself shows them */
/* riscos-mesa 20.3.5-33's late presents: a window surface's presents (its
   eglSwapBuffers and eglPresentImageRISCOS) return once queued, each
   waited for at the next, so the GPU shows one picture while the next is
   decoded (720p30 on the ARMX6: asleep 30% of the time, not 5%). The cost:
   a menu opened over the video in those few ms can have that one picture
   over it until its redraw. ffegl_video holds each picture until the next
   present has returned, as they need. Older !MesaLibs refuse the attribute
   (nothing changes). ReelEGL$PresentLate 0 leaves them off. */
#ifndef EGL_PRESENT_LATE_RISCOS
#define EGL_PRESENT_LATE_RISCOS 0x3FEF
#endif

static int egl_init(void)
{
    static const EGLint attr[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_LOCK_SURFACE_BIT_KHR,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
    EGLint n = 0;
    if (S.dpy)
        return 0;
    S.dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (S.dpy != EGL_NO_DISPLAY) {
        EGLint major = 0, minor = 0;
        if (eglInitialize(S.dpy, &major, &minor))
            lg("EGL %d.%d: %s, %s", (int)major, (int)minor, eglQueryString(S.dpy, EGL_VENDOR),
               eglQueryString(S.dpy, EGL_VERSION));
    }
    if (S.dpy == EGL_NO_DISPLAY || !eglInitialize(S.dpy, NULL, NULL) ||
        !eglChooseConfig(S.dpy, attr, &S.cfg, 1, &n) || n < 1) {
        lg("EGL: display %p, error 0x%x, %d configs", (void *)S.dpy, eglGetError(), (int)n);
        S.dpy = EGL_NO_DISPLAY;
        report("EGL didn't start (riscos-mesa's EGL with EGL_KHR_lock_surface is needed).");
        return -1;
    }
    return 0;
}

static void surf_free(void)
{
    if (S.surf != EGL_NO_SURFACE)
        eglDestroySurface(S.dpy, S.surf);
    S.surf = EGL_NO_SURFACE;
    spw.ready = 0;
    S.surf_w = S.surf_h = S.surf_shown_w = S.surf_shown_h = 0;
    S.surf_swaps = S.surf_presented = 0;
    S.have_frame = 0;
}

/* A work area surface smaller than it's shown (riscos-mesa 20.3.5-29:
   EGL_RENDER_WIDTH/HEIGHT_RISCOS on a work area surface), where the
   picture would be enlarged: the frame converted at the video's own size
   and the GPU's present stretching it to the W x H picture area, rather
   than the processor scaling it (30 ms against 2 for 640x360 shown 2x on
   an i.MX6, riscos-mesa's question). The surface keeps the area's shape, so
   the picture is placed in it (bars, Fill's crop) as in the area. 0 where
   the picture isn't enlarged, or render sizes aren't wanted. */
static int render_size_for(int w, int h, int *rw, int *rh)
{
    int x, y, pw, ph, vw, vh;
    double fx, fy;
    if (S.no_render_size || !S.v || (vw = reelcore_width(S.v)) <= 0 || (vh = reelcore_height(S.v)) <= 0 ||
        reelcore_place(S.v, w, h, pic_flags_of[S.pic_mode], &x, &y, &pw, &ph) < 0 || pw <= 0 || ph <= 0)
        return 0;
    fx = pw > vw ? (double)vw / pw : 1;
    fy = ph > vh ? (double)vh / ph : 1;
    if (fx >= 1 && fy >= 1)
        return 0;
    *rw = (int)(w * fx + 0.5);
    *rh = (int)(h * fy + 0.5);
    if (*rw < 1) *rw = 1;
    if (*rh < 1) *rh = 1;
    return 1;
}

static void surf_make(int w, int h, int full)
{
    EGLint attr[16], *a = attr;
    int sc = full ? 1 : S.wscale > 1 ? S.wscale : 1, rw = 0, rh = 0;
    int render = !full && render_size_for(w, h, &rw, &rh);
    /* (the window scale: a surface 1/scale the picture area's size, shown
       scale x scale by EGL's plot or the overlay: converting costs no
       more than at 90 dpi. Not full screen: EGL doesn't scale that. A
       render size does it instead: the 2x2 is an enlargement) */
    if (render)
        sc = 1;
    w /= sc;
    h /= sc;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (!render)
        rw = w, rh = h;
    if (S.surf != EGL_NO_SURFACE && S.surf_w == rw && S.surf_h == rh && S.surf_full == full && S.surf_scale == sc &&
        S.surf_shown_w == (render ? w : 0) && S.surf_shown_h == (render ? h : 0))
        return;
    surf_free();
    if (egl_init() < 0)
        return;
    if (full) {
        if (!S.vsync) {                 /* Direct: straight into screen memory */
            *a++ = EGL_RENDER_BUFFER; *a++ = EGL_SINGLE_BUFFER;
        }
    } else {
        *a++ = EGL_WORK_AREA_X_RISCOS; *a++ = 0;
        *a++ = EGL_WORK_AREA_Y_RISCOS; *a++ = 0;
        *a++ = EGL_WORK_AREA_WIDTH_RISCOS; *a++ = w;
        *a++ = EGL_WORK_AREA_HEIGHT_RISCOS; *a++ = h;
        if (render) {
            *a++ = EGL_RENDER_WIDTH_RISCOS; *a++ = rw;
            *a++ = EGL_RENDER_HEIGHT_RISCOS; *a++ = rh;
        } else if (sc > 1) {
            *a++ = EGL_WINDOW_SCALE_RISCOS; *a++ = sc;
        }
    }
    *a = EGL_NONE;
    S.surf = eglCreateWindowSurface(S.dpy, S.cfg,
                                    full ? EGL_RISCOS_SCREEN_WINDOW : (EGLNativeWindowType)(intptr_t)S.win, attr);
    if (S.surf == EGL_NO_SURFACE) {
        EGLint e = eglGetError();
        char msg[80];
        if (render) {                   /* (riscos-mesa before 20.3.5-29: EGL_BAD_ATTRIBUTE) */
            lg("EGL: no render size on a work area surface (0x%x): the picture converted at the window's size", e);
            S.no_render_size = 1;
            surf_make(w * sc, h * sc, full);
            return;
        }
        snprintf(msg, sizeof(msg), "eglCreateWindowSurface failed (0x%x).", e);
        report(msg);
        return;
    }
    if (full)
        eglSwapInterval(S.dpy, S.vsync ? 1 : 0);
    if (render)
        lg("EGL surface %dx%d, work area, shown %dx%d (the GPU's present scales it, where it presents)", rw, rh, w, h);
    else
        lg("EGL surface %dx%d, %s%s", w, h, !full ? "work area" : !S.vsync ? "screen, direct (single buffer)" : "screen, vsync",
           sc > 1 ? ", each pixel shown 2x2 (180 dpi desktop)" : "");
    S.surf_w = rw;
    S.surf_h = rh;
    S.surf_shown_w = render ? w : 0;
    S.surf_shown_h = render ? h : 0;
    S.surf_full = full;
    S.surf_scale = sc;
}

static void pic_remake(void);
static void pic_refresh(void);

/* After a swap of the picture's surface: a render-size one is checked once,
   after a few, for whether the GPU presents it (EGL_PRESENT_RISCOS); if
   not, the processor's plot would stretch it, which costs as much as
   converting at the window's size or more, so the surface is made the old
   way */
static void surf_swapped(void)
{
    EGLint presented = EGL_FALSE;
    if (!S.surf_shown_w || S.surf_presented || ++S.surf_swaps < GP_CHECK_SWAPS)
        return;
    eglQuerySurface(S.dpy, S.surf, EGL_PRESENT_RISCOS, &presented);
    if (presented == EGL_TRUE) {
        S.surf_presented = 1;
        lg("EGL: the GPU presents the picture (%dx%d shown %dx%d)", S.surf_w, S.surf_h, S.surf_shown_w, S.surf_shown_h);
        return;
    }
    lg("EGL: the picture isn't presented by the GPU here: converted at the window's size");
    S.no_render_size = 2;
    pic_remake();
    pic_refresh();
}

/* ---- GPU presentation (ReelEGL) -------------------------------------------

   "GPU presentation" on the window menu (off by default, in Choices): where
   riscos-mesa reaches a GPU through RISC3D (a Pi 4 with !RISC3D, natively),
   each picture is drawn with OpenGL ES 2 (ffegl_video_draw: its Y, Cb and
   Cr planes uploaded as textures, turned into RGB and scaled by the GPU)
   into a window surface the GPU shows itself (riscos-mesa's GPU present,
   V3DRender's PRESENT) at eglSwapBuffers. Nothing of the picture is
   converted or scaled by the processor, and unlike the overlay it stays
   under menus and other windows.

   The surface is a work area surface at the top of the player's window,
   as the usual way's: riscos-mesa 20.3.5-27 presents one alone in its
   window. Where it isn't presented after a few frames (!MesaLibs 20.3.5-26
   presents visible-area surfaces only), the picture gets its own window
   instead: a child of the player's window (nested, RISC OS 5's Wimp) over
   the picture area, without furniture, which moves with it; clicks on it
   count as clicks on the picture. Full screen, the surface is on the full
   screen window itself. While it's on, the overlay isn't used.

   Drawing falls back to the usual way (the work area surface, the
   overlay), with no error box, when there's no GPU through RISC3D, a
   context or surface can't be had, the shaders don't compile, a frame
   can't be drawn, or the GPU doesn't show the window itself after a few
   frames (frames read back and plotted would be slower than before); the
   log says why. Switching it on again tries again. */


static struct {
    int want;                           /* the choice (menu, Choices) */
    int avail;                          /* -1 not looked yet, 0 no GPU through RISC3D, 1 yes */
    int failed;                         /* given up on (gp_fail) until switched on again */
    EGLConfig cfg;                      /* an OpenGL ES 2 window config */
    EGLContext ctx;
    EGLSurface surf;
    int surf_win;                       /* the window it's on: the player's, the child, or the full screen window */
    int wa, wa_w, wa_h;                 /* it's a work area surface in the player's window, this size */
    int use_child;                      /* work area surfaces aren't shown by the GPU here: the child instead */
    int child, child_btype;             /* the picture's own window, and its button type */
    int child_open;
    int placed[5];                      /* parent, x0, y0, x1, y1 it was last opened at */
    FFEGLVideo *vid;
    unsigned swaps, drawn;
    int presented;                      /* the GPU itself shows the frames (EGL_PRESENT_RISCOS) */
    int images, images_said;            /* the decoder's pictures read in place (ffegl_video_use_images); -1 unsaid */
    int late_said;                      /* late presents logged */
} gp = { .avail = -1, .ctx = EGL_NO_CONTEXT, .surf = EGL_NO_SURFACE, .images_said = -1 };

static void window_state(int w, int *block);
static void force_redraw(int w, int x0, int y0, int x1, int y1);

/* Is there a GPU through RISC3D (riscos-mesa 20.3.5-19's EGL_RISCOS_renderer,
   "RISC3D" in EGL_VERSION) and an OpenGL ES 2 window config? Once. */
static int gp_available(void)
{
    static const EGLint attr[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
    const char *ext, *ver;
    EGLint n = 0;
    if (gp.avail >= 0)
        return gp.avail;
    gp.avail = 0;
    if (egl_init() < 0)
        return 0;
    ext = eglQueryString(S.dpy, EGL_EXTENSIONS);
    ver = eglQueryString(S.dpy, EGL_VERSION);
    if (!ext || !strstr(ext, "EGL_RISCOS_renderer") || !ver || !strstr(ver, "RISC3D"))
        lg("GPU presentation: no GPU through RISC3D (EGL %s)", ver ? ver : "?");
    else if (!eglChooseConfig(S.dpy, attr, &gp.cfg, 1, &n) || n < 1)
        lg("GPU presentation: no OpenGL ES 2 window config (0x%x)", eglGetError());
    else
        gp.avail = 1;
    return gp.avail;
}

/* Wanted, and not given up on: the picture goes to the GPU */
static int gp_wanted(void)
{
    return gp.want && !gp.failed && gp_available();
}

static void gp_child_close(void)
{
    _kernel_swi_regs r;
    if (gp.child && gp.child_open) {
        r.r[1] = (intptr_t)&gp.child;
        swi(Wimp_CloseWindow, &r);
    }
    gp.child_open = 0;
    memset(gp.placed, 0, sizeof(gp.placed));
}

/* The picture's own window: no furniture, black, clicks as the parent
   takes them on its picture (button type btype) */
static int gp_child_make(int btype)
{
    struct {
        box_t vis;
        int sx, sy, behind, flags;
        unsigned char tfg, tbg, wfg, wbg, sofg, sibg, tfocus, xflags;
        box_t ext;
        int tflags, wbutton, sprites;
        short minw, minh;
        int title[3];
        int nicons;
    } w;
    _kernel_swi_regs r;
    if (gp.child && gp.child_btype == btype)
        return 0;
    if (gp.child) {
        gp_child_close();
        r.r[1] = (intptr_t)&gp.child;
        swi(Wimp_DeleteWindow, &r);
        gp.child = 0;
    }
    memset(&w, 0, sizeof(w));
    w.vis.x1 = 64; w.vis.y1 = 64;
    w.behind = -1;
    w.flags = (int)0x80000000u;         /* new format; no furniture */
    w.tfg = 0xFF;                       /* no title */
    w.wfg = 7; w.wbg = 7;               /* black until the first frame */
    w.sofg = 3; w.sibg = 1; w.tfocus = 12;
    w.ext.x0 = 0; w.ext.y0 = -8192; w.ext.x1 = 8192; w.ext.y1 = 0;
    w.wbutton = btype << 12;
    w.sprites = 1;
    r.r[1] = (intptr_t)&w;
    if (swi(Wimp_CreateWindow, &r))
        return -1;
    gp.child = r.r[0];
    gp.child_btype = btype;
    return 0;
}

/* Opens the child over the picture area of S.win (nested: it moves with
   its parent), or closes it when it isn't wanted there. After the parent
   is opened or moved by us. */
static void gp_place_child(void)
{
    int st[9], b[9], want[5];
    _kernel_swi_regs r;
    if (gp.surf == EGL_NO_SURFACE || gp.surf_win != gp.child || S.fullscreen || !S.win) {
        gp_child_close();
        return;
    }
    window_state(S.win, st);
    want[0] = S.win;
    want[1] = st[1]; want[3] = st[3]; want[4] = st[4];
    want[2] = st[4] - (S.vis_h - CH);   /* (the controls row below it stays the parent's) */
    if (want[2] >= want[4] || !(st[8] & (1 << 16))) {   /* (no picture area, or the parent isn't open) */
        gp_child_close();
        return;
    }
    if (gp.child_open && !memcmp(want, gp.placed, sizeof(want)))
        return;
    b[0] = gp.child;
    b[1] = want[1]; b[2] = want[2]; b[3] = want[3]; b[4] = want[4];
    b[5] = 0; b[6] = 0; b[7] = -1;
    r.r[1] = (intptr_t)b;
    r.r[2] = 0x4B534154;                /* "TASK": nested, in r3 */
    r.r[3] = S.win;
    r.r[4] = 0;                         /* every edge linked to the parent's work area */
    if (swi(Wimp_OpenWindow, &r)) {
        lg("GPU presentation: the picture's window can't be opened in the player's");
        return;
    }
    gp.child_open = 1;
    memcpy(gp.placed, want, sizeof(want));
}

static void gp_surf_free(void)
{
    if (gp.surf != EGL_NO_SURFACE) {
        if (gp.vid && eglMakeCurrent(S.dpy, gp.surf, gp.surf, gp.ctx))
            ffegl_video_free(gp.vid);    /* (its textures and program, with the context current) */
        gp.vid = NULL;
        eglMakeCurrent(S.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroySurface(S.dpy, gp.surf);
        gp.surf = EGL_NO_SURFACE;
    }
    if (gp.ctx != EGL_NO_CONTEXT) {
        eglDestroyContext(S.dpy, gp.ctx);
        gp.ctx = EGL_NO_CONTEXT;
    }
    gp.surf_win = 0;
    gp.wa = 0;
    gp.swaps = 0;
    gp.presented = 0;
    gp_child_close();
}

/* Given up on: drawn the usual way from now until switched on again */
static void gp_fail(const char *why)
{
    lg("GPU presentation: %s; drawing the usual way", why);
    gp.failed = 1;
    gp_surf_free();
}

/* The surface for the picture, w x h pixels: a work area surface at the
   top of the player's window, as the usual way's (riscos-mesa 20.3.5-27's
   GPU present shows those); or on the child window, where that isn't
   presented (gp_swap: !MesaLibs 20.3.5-26 presents visible-area surfaces
   only); or full screen on the full screen window. The context and
   shaders the first time. 0, or -1 (gp_fail: the caller makes the usual
   surface). */
static int gp_surf_make(int w, int h, int full)
{
    static const EGLint cattr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLint attr[11], *a = attr;
    int win, sc = full ? 1 : S.wscale > 1 ? S.wscale : 1, wa = !full && !gp.use_child;
    if (!full && !wa && gp_child_make(mini ? 10 : 3) < 0) {
        gp_fail("the picture's window can't be made");
        return -1;
    }
    win = full ? S.full : wa ? S.win : gp.child;
    if (wa) {                           /* (a window scale shows each pixel sc x sc) */
        w = w / sc > 0 ? w / sc : 1;
        h = h / sc > 0 ? h / sc : 1;
    }
    if (gp.surf != EGL_NO_SURFACE && gp.surf_win == win && gp.wa == wa && (!wa || (gp.wa_w == w && gp.wa_h == h))) {
        if (!full && !wa)
            gp_place_child();
        return 0;
    }
    if (gp.surf != EGL_NO_SURFACE) {    /* another window or size: a surface for it */
        if (gp.vid && eglMakeCurrent(S.dpy, gp.surf, gp.surf, gp.ctx))
            ffegl_video_free(gp.vid);
        gp.vid = NULL;
        eglMakeCurrent(S.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroySurface(S.dpy, gp.surf);
        gp.surf = EGL_NO_SURFACE;
        gp_child_close();
    }
    if (wa) {
        *a++ = EGL_WORK_AREA_X_RISCOS; *a++ = 0;
        *a++ = EGL_WORK_AREA_Y_RISCOS; *a++ = 0;
        *a++ = EGL_WORK_AREA_WIDTH_RISCOS; *a++ = w;
        *a++ = EGL_WORK_AREA_HEIGHT_RISCOS; *a++ = h;
    }
    if (sc > 1) {                       /* (180 dpi desktop: each pixel 2x2, as the work area surface) */
        *a++ = EGL_WINDOW_SCALE_RISCOS;
        *a++ = sc;
    }
    *a = EGL_NONE;
    gp.surf_win = win;
    gp.wa = wa;
    gp.wa_w = w;
    gp.wa_h = h;
    gp.surf = eglCreateWindowSurface(S.dpy, gp.cfg, (EGLNativeWindowType)(intptr_t)win, attr);
    if (gp.surf == EGL_NO_SURFACE) {
        char why[64];
        snprintf(why, sizeof(why), "no window surface (0x%x)", eglGetError());
        gp_fail(why);
        return -1;
    }
    if (!full && !wa)
        gp_place_child();
    if (gp.ctx == EGL_NO_CONTEXT) {
        eglBindAPI(EGL_OPENGL_ES_API);
        gp.ctx = eglCreateContext(S.dpy, gp.cfg, EGL_NO_CONTEXT, cattr);
    }
    if (gp.ctx == EGL_NO_CONTEXT || !eglMakeCurrent(S.dpy, gp.surf, gp.surf, gp.ctx)) {
        char why[64];
        snprintf(why, sizeof(why), "no OpenGL ES 2 context (0x%x)", eglGetError());
        gp_fail(why);
        return -1;
    }
    if (!(gp.vid = ffegl_video_new())) {
        gp_fail("the picture's shaders didn't compile");
        return -1;
    }
    gp.images = !getenv(APP "$NoImages") && ffegl_video_use_images(gp.vid, S.dpy);
    if (gp.images != gp.images_said) {          /* (said once, and again if it changes) */
        lg("GPU presentation: %s", gp.images ? "the decoder's pictures read where it wrote them, when it can "
           "(EGL_RISCOS_image_memory_yuv)" : "pictures uploaded (no EGL_RISCOS_image_memory_yuv)");
        gp.images_said = gp.images;
    }
    eglSwapInterval(S.dpy, full && !S.vsync ? 0 : 1);
    if (!full) {
        const char *e = getenv(APP "$PresentLate");
        if (!(e && !strcmp(e, "0")) && eglSurfaceAttrib(S.dpy, gp.surf, EGL_PRESENT_LATE_RISCOS, EGL_TRUE) &&
            !gp.late_said) {
            lg("GPU presentation: late presents (each waited for at the next)");
            gp.late_said = 1;
        }
        eglGetError();                      /* (EGL_BAD_ATTRIBUTE from older !MesaLibs: none) */
    }
    gp.swaps = 0;
    gp.presented = 0;
    lg("GPU presentation: surface on %s &%x%s", full ? "the full screen window" :
       wa ? "the player's window (work area)" : "the picture's own window", win,
       sc > 1 ? ", each pixel shown 2x2 (180 dpi desktop)" : "");
    return 0;
}

/* The current picture drawn into the GPU's surface (not yet shown). 0;
   FFEGL_VIDEO_PRESENTED (shown already: EGL presented the decoder's
   picture itself); or -1 (no picture yet, or gp_fail). */
static int gp_draw(void)
{
    EGLint w = 0, h = 0;
    int e;
    if (gp.surf == EGL_NO_SURFACE || !S.v || !eglMakeCurrent(S.dpy, gp.surf, gp.surf, gp.ctx))
        return -1;
    eglQuerySurface(S.dpy, gp.surf, EGL_WIDTH, &w);
    eglQuerySurface(S.dpy, gp.surf, EGL_HEIGHT, &h);
    e = ffegl_video_draw(gp.vid, S.v, w, h, pic_flags_of[S.pic_mode]);
    if (e == AVERROR(EAGAIN))
        return -1;
    if (e < 0) {
        gp_fail("a picture couldn't be drawn");
        return -1;
    }
    return e;                           /* (FFEGL_VIDEO_PRESENTED: shown already, no swap) */
}

static void gp_swap(void);

/* gp_draw's picture shown: swapped, or presented by EGL itself */
static void gp_shown(int r)
{
    if (r == 0)
        gp_swap();
    else if (r == FFEGL_VIDEO_PRESENTED) {
        S.have_frame = 1;
        gp.drawn++;
        if (!gp.presented)
            lg("GPU presentation: the GPU shows the decoder's own picture");
        gp.presented = 1;
    }
}

/* Shows what gp_draw drew; after the first few, checks the GPU itself
   shows the window (else frames are read back and plotted: slower than
   drawing them the usual way) */
static void gp_swap(void)
{
    EGLint pres = EGL_FALSE, w = 0, h = 0;
    eglSwapBuffers(S.dpy, gp.surf);
    S.have_frame = 1;
    gp.drawn++;
    if (++gp.swaps == GP_CHECK_SWAPS) {
        eglQuerySurface(S.dpy, gp.surf, EGL_PRESENT_RISCOS, &pres);
        if (pres != EGL_TRUE && gp.wa) {  /* (!MesaLibs before 20.3.5-27: the picture's own window) */
            lg("GPU presentation: work area surfaces aren't shown by the GPU here (!MesaLibs before 20.3.5-27); "
               "the picture's own window instead");
            gp.use_child = 1;
            gp_surf_free();             /* (the caller makes it again: pic_remake) */
        } else if (pres != EGL_TRUE)
            gp_fail("the GPU doesn't show this window itself (frames would be read back and plotted)");
        else {
            gp.presented = 1;
            eglQuerySurface(S.dpy, gp.surf, EGL_WIDTH, &w);
            eglQuerySurface(S.dpy, gp.surf, EGL_HEIGHT, &h);
            lg("GPU presentation: the GPU shows the picture (%dx%d surface)", (int)w, (int)h);
        }
    }
}

/* A new picture: 1 if it's left waiting for the refresh (Vsync: not swapped
   while the swap would wait, so the decoding goes on meanwhile; swapped
   anyway after 50 ms), else 0 */
static int gp_show(void)
{
    if (S.vsync && !reelcore_paused(S.v)) {
        if (!spw.ready) {
            spw.ready = 1;
            spw.cs = now_cs();
        }
        if (!spw.now && now_cs() - spw.cs < 5 && eglSwapWouldWaitRISCOS(S.dpy, gp.surf))
            return 1;
    }
    spw.ready = 0;
    gp_shown(gp_draw());
    return 0;
}

/* A redraw of the picture's window (or full screen): EGL shows the last
   frame again; black where there's none */
static void gp_redraw(int *block)
{
    _kernel_swi_regs r;
    int more;
    if (S.have_frame && eglRedrawWindowRISCOS(S.dpy, block))
        return;
    r.r[1] = (intptr_t)block;
    if (swi(Wimp_RedrawWindow, &r))
        return;
    for (more = r.r[0]; more; more = swi(Wimp_GetRectangle, &r) ? 0 : r.r[0]) {
        r.r[0] = 7 | 128;               /* background black, and clear the rectangle */
        swi(Wimp_SetColour, &r);
        swi(0x100 + 16, &r);            /* OS_WriteI + 16: CLG */
        r.r[1] = (intptr_t)block;
    }
}
#endif

/* ---- the picture: whichever way it's drawn ---------------------------- */

/* Before the player drawn is closed: the pictures the GPU still holds let
   go (ffegl_video's images over the decoder's memory) */
static void pic_let_go(void)
{
#ifdef REEL_EGL
    if (gp.vid && gp.surf != EGL_NO_SURFACE && eglMakeCurrent(S.dpy, gp.surf, gp.surf, gp.ctx))
        ffegl_video_let_go(gp.vid);
#endif
}

static void pic_free(void)
{
#ifdef REEL_EGL
    gp_surf_free();
    surf_free();
#else
    sprite_free();
#endif
}

/* The picture's size in pixels; full = the whole screen. */
static void pic_make(int w, int h, int full)
{
#ifdef REEL_EGL
    if (gp_wanted()) {
        surf_free();                    /* (one or the other) */
        if (gp_surf_make(w, h, full) == 0)
            return;
    } else
        gp_surf_free();
    surf_make(w, h, full);
#else
    (void)full;
    sprite_make(w, h);
#endif
}

#ifdef REEL_EGL
/* The picture's surface made again for what's wanted now (GPU
   presentation switched, or given up on), its window redrawn */
static void pic_remake(void)
{
    if (S.fullscreen)
        pic_make(S.scr_w >> S.xeig, S.scr_h >> S.yeig, 1);
    else if (S.win)
        pic_make(S.vis_w >> S.xeig, (S.vis_h - CH) >> S.yeig, 0);
    if (S.fullscreen ? S.full : S.win)
        force_redraw(S.fullscreen ? S.full : S.win, 0, -8192, 8192, 0);
}
#endif

/* Converts the current frame again (after a resize or a mode change); the
   EGL build also shows it (eglSwapBuffers). */
static void pic_refresh(void)
{
#ifdef REEL_EGL
    if (gp.surf != EGL_NO_SURFACE) {
        spw.ready = 0;
        if (S.v) {
            int r = gp_draw();
            gp_shown(r);
            if (r >= 0)
                S.ov_pending = 0;
        }
        if (gp.surf != EGL_NO_SURFACE)
            return;
        pic_remake();                   /* (given up on: the usual way from here) */
    }
    if (!S.v || S.surf == EGL_NO_SURFACE)
        return;
    spw.ready = 0;
    if (ffegl_draw_surface(S.v, S.dpy, S.surf, 0, 0, 0, 0, pic_flags_of[S.pic_mode]) == 0) {
        eglSwapBuffers(S.dpy, S.surf);
        S.have_frame = 1;
        S.ov_pending = 0;               /* (a picture left for the refresh: shown now, not swapped again) */
        surf_swapped();
    }
#else
    sprite_draw_frame();
#endif
}

/* ---- windows ------------------------------------------------------------ */

/* Indirected text icon data */
typedef struct { char *text; const char *valid; int len; } ind_t;

typedef struct {
    int x0, y0, x1, y1, flags;
    union { char name[12]; ind_t ind; } d;
} icon_t;

static void icon_def(icon_t *ic, int flags, char *text, const char *valid, int len)
{
    memset(ic, 0, sizeof(*ic));
    ic->flags = flags;
    ic->d.ind.text = text;
    ic->d.ind.valid = valid;
    ic->d.ind.len = len;
}

/* icon flags */
#define IF_TEXT   0x1
#define IF_BORDER 0x4
#define IF_HCENT  0x8
#define IF_VCENT  0x10
#define IF_FILLED 0x20
#define IF_INDIR  0x100
#define IF_CLICK  (3 << 12)
#define IF_SPRITE 0x2
#define IF_DRAG   (6 << 12)             /* click/drag: a drag reports buttons x16 */
#define IF_COL(fg, bg) (((fg) << 24) | ((bg) << 28))

static char back_text[] = "\x8b 10s", fwd_text[] = "10s \x8a", full_text[] = "Full", normal_text[] = "Normal";
static char empty_text[] = "";

/* The controls: the same icons (and texts) in the normal window and the
   mini player, so the icon numbers mean the same in both; layout() moves
   the ones the mini player doesn't show out of sight. */
static void icons_def(icon_t *icon)
{
    icon_def(&icon[I_PLAY], IF_TEXT | IF_BORDER | IF_HCENT | IF_VCENT | IF_FILLED | IF_INDIR | IF_CLICK | IF_COL(7, 1),
             S.play_text, "R5,3", sizeof(S.play_text));
    icon_def(&icon[I_BACK], IF_TEXT | IF_BORDER | IF_HCENT | IF_VCENT | IF_FILLED | IF_INDIR | IF_CLICK | IF_COL(7, 1),
             back_text, "R5,3", sizeof(back_text));
    icon_def(&icon[I_FWD], IF_TEXT | IF_BORDER | IF_HCENT | IF_VCENT | IF_FILLED | IF_INDIR | IF_CLICK | IF_COL(7, 1),
             fwd_text, "R5,3", sizeof(fwd_text));
    icon_def(&icon[I_TRACK], IF_BORDER | IF_FILLED | IF_INDIR | IF_TEXT | IF_CLICK | IF_COL(7, 0),
             empty_text, "R2", 1);
    icon_def(&icon[I_FILL], IF_FILLED | IF_INDIR | IF_TEXT | IF_CLICK | IF_COL(7, 8),
             empty_text, (const char *)-1, 1);
    icon_def(&icon[I_TIME], IF_TEXT | IF_HCENT | IF_VCENT | IF_FILLED | IF_INDIR | IF_COL(7, 1),
             S.time_text, (const char *)-1, sizeof(S.time_text));
    icon_def(&icon[I_VOL], IF_BORDER | IF_FILLED | IF_INDIR | IF_TEXT | IF_CLICK | IF_COL(7, 0),
             empty_text, "R2", 1);
    icon_def(&icon[I_VOLFILL], IF_FILLED | IF_INDIR | IF_TEXT | IF_CLICK | IF_COL(7, 10),
             empty_text, (const char *)-1, 1);
    icon_def(&icon[I_FULL], IF_TEXT | IF_BORDER | IF_HCENT | IF_VCENT | IF_FILLED | IF_INDIR | IF_CLICK | IF_COL(7, 1),
             full_text, "R5,3", sizeof(full_text));
    /* the resize grip: the sprite reelgrip (in !Sprites), click or drag to resize */
    memset(&icon[I_GRIP], 0, sizeof(icon[I_GRIP]));
    icon[I_GRIP].flags = IF_SPRITE | IF_HCENT | IF_VCENT | IF_DRAG | IF_COL(7, 1);
    memcpy(icon[I_GRIP].d.name, "reelgrip", 8);
}

static int create_window(void)
{
    struct {
        box_t vis;
        int sx, sy, behind, flags;
        unsigned char tfg, tbg, wfg, wbg, sofg, sibg, tfocus, xflags;
        box_t ext;
        int tflags, wbutton, sprites;
        short minw, minh;
        ind_t title;
        int nicons;
        icon_t icon[N_ICONS];
    } w;
    _kernel_swi_regs r;

    memset(&w, 0, sizeof(w));
    w.vis.x1 = 800; w.vis.y1 = 600;
    w.behind = -1;
    w.flags = (int)0xAF000002u;         /* new format, back, close, title, toggle, adjust size, moveable */
    w.tfg = 7; w.tbg = 2; w.wfg = 7; w.wbg = 1; w.sofg = 3; w.sibg = 1; w.tfocus = 12;
    w.ext.x0 = 0; w.ext.y0 = -8192; w.ext.x1 = 8192; w.ext.y1 = 0;
    w.tflags = IF_TEXT | IF_BORDER | IF_HCENT | IF_VCENT | IF_FILLED | IF_INDIR | IF_COL(7, 2);
    w.wbutton = 3 << 12;                /* clicks on the picture: for the caret */
    w.sprites = 1;
    w.minw = MIN_W; w.minh = CH + 96;
    w.title.text = S.title;
    w.title.valid = (const char *)-1;
    w.title.len = sizeof(S.title);
    w.nicons = N_ICONS;
    icons_def(w.icon);
    r.r[1] = (intptr_t)&w;
    if (swi(Wimp_CreateWindow, &r))
        return -1;
    S.win = S.main_win = r.r[0];
    return 0;
}

/* The mini player: no title bar or other furniture (drag the picture to
   move it; double-click it for the normal window), the controls cut down
   to Play/Pause, the position bar and Normal. */
static int create_mini_window(void)
{
    struct {
        box_t vis;
        int sx, sy, behind, flags;
        unsigned char tfg, tbg, wfg, wbg, sofg, sibg, tfocus, xflags;
        box_t ext;
        int tflags, wbutton, sprites;
        short minw, minh;
        int title[3];
        int nicons;
        icon_t icon[N_ICONS + 1];
    } w;
    _kernel_swi_regs r;

    memset(&w, 0, sizeof(w));
    w.vis.x1 = MINI_W; w.vis.y1 = 400;
    w.behind = -1;
    w.flags = (int)0x80000002u;         /* new format, moveable; no furniture */
    w.tfg = 0xFF;                       /* no title */
    w.wfg = 7; w.wbg = 1; w.sofg = 3; w.sibg = 1; w.tfocus = 12;
    w.ext.x0 = 0; w.ext.y0 = -8192; w.ext.x1 = 8192; w.ext.y1 = 0;
    w.wbutton = 10 << 12;               /* click/drag/double: drag moves it, double-click: normal window */
    w.sprites = 1;
    w.minw = MINI_MIN_W; w.minh = CH + 80;
    w.nicons = N_ICONS + 1;
    icons_def(w.icon);
    icon_def(&w.icon[I_NORMAL], IF_TEXT | IF_BORDER | IF_HCENT | IF_VCENT | IF_FILLED | IF_INDIR | IF_CLICK | IF_COL(7, 1),
             normal_text, "R5,3", sizeof(normal_text));
    r.r[1] = (intptr_t)&w;
    if (swi(Wimp_CreateWindow, &r))
        return -1;
    S.mini_win = r.r[0];
    return 0;
}

static int create_full_window(void)
{
    struct {
        box_t vis;
        int sx, sy, behind, flags;
        unsigned char tfg, tbg, wfg, wbg, sofg, sibg, tfocus, xflags;
        box_t ext;
        int tflags, wbutton, sprites;
        short minw, minh;
        int title[3];
        int nicons;
    } w;
    _kernel_swi_regs r;

    memset(&w, 0, sizeof(w));
    w.vis.x1 = S.scr_w; w.vis.y1 = S.scr_h;
    w.behind = -1;
    w.flags = (int)0x80000040u;         /* new format, no furniture, may cover the icon bar */
    w.tfg = 0xFF;                       /* no title */
    w.wfg = 7; w.wbg = 7;               /* black */
    w.sofg = 3; w.sibg = 1; w.tfocus = 12;
    w.ext.x0 = 0; w.ext.y0 = -S.scr_h; w.ext.x1 = S.scr_w; w.ext.y1 = 0;
    w.wbutton = 3 << 12;
    w.sprites = 1;
    w.minw = 0; w.minh = 0;
    r.r[1] = (intptr_t)&w;
    if (swi(Wimp_CreateWindow, &r))
        return -1;
    S.full = r.r[0];
    return 0;
}

static void resize_icon(int i, int x0, int y0, int x1, int y1)
{
    _kernel_swi_regs r;
    r.r[0] = S.win;
    r.r[1] = i;
    r.r[2] = x0; r.r[3] = y0; r.r[4] = x1; r.r[5] = y1;
    swi(Wimp_ResizeIcon, &r);
}

/* Lays out the controls for a visible size and makes the sprite fit. */
static void layout(int vw, int vh)
{
    int y0 = -vh + GAP, y1 = -vh + CH - GAP;
    int x = GAP, track_x0, track_x1;

    S.vis_w = vw;
    S.vis_h = vh;
    S.pic.x0 = 0;
    S.pic.x1 = vw;
    S.pic.y1 = 0;
    S.pic.y0 = -vh + CH;
    if (mini) {                         /* Play, the position bar, Normal; the rest out of sight */
        static const int hidden[] = { I_BACK, I_FWD, I_TIME, I_VOL, I_VOLFILL, I_FULL };
        for (int i = 0; i < (int)(sizeof(hidden) / sizeof(hidden[0])); i++)
            resize_icon(hidden[i], -256, y0, -128, y1);
        resize_icon(I_PLAY, x, y0, x + W_PLAY, y1);
        track_x(vw, &track_x0, &track_x1);
        resize_icon(I_TRACK, track_x0, y0 + 12, track_x1, y1 - 12);
        S.fill_x1 = track_x0 + 4;
        resize_icon(I_FILL, track_x0 + 4, y0 + 16, S.fill_x1, y1 - 16);
        resize_icon(I_NORMAL, RIGHT(vw) - W_NORM, y0, RIGHT(vw), y1);
        resize_icon(I_GRIP, vw - W_GRIP, -vh, vw, -vh + W_GRIP);   /* the very corner */
        if (!S.fullscreen)
            pic_make(vw >> S.xeig, (vh - CH) >> S.yeig, 0);
        return;
    }
    resize_icon(I_PLAY, x, y0, x + W_PLAY, y1);  x += W_PLAY + GAP;
    resize_icon(I_BACK, x, y0, x + W_SKIP, y1);  x += W_SKIP + GAP;
    resize_icon(I_FWD,  x, y0, x + W_SKIP, y1);
    track_x(vw, &track_x0, &track_x1);
    resize_icon(I_TRACK, track_x0, y0 + 12, track_x1, y1 - 12);
    S.fill_x1 = track_x0 + 4;
    resize_icon(I_FILL, track_x0 + 4, y0 + 16, S.fill_x1, y1 - 16);
    {
        int vx0, vx1;
        vol_x(vw, &vx0, &vx1);
        resize_icon(I_TIME, vx0 - GAP - W_TIME, y0, vx0 - GAP, y1);
        resize_icon(I_VOL, vx0, y0 + 12, vx1, y1 - 12);
        S.vol_fill_x1 = vx0 + 4 + (int)((W_VOL - 8) * S.vol);
        resize_icon(I_VOLFILL, vx0 + 4, y0 + 16, S.vol_fill_x1, y1 - 16);
    }
    resize_icon(I_FULL, RIGHT(vw) - W_FULL, y0, RIGHT(vw), y1);
    resize_icon(I_GRIP, vw - W_GRIP, -vh, vw, -vh + W_GRIP);   /* the very corner */
    if (!S.fullscreen)
        pic_make(vw >> S.xeig, (vh - CH) >> S.yeig, 0);
}

static void window_state(int w, int *block)
{
    _kernel_swi_regs r;
    block[0] = w;
    r.r[1] = (intptr_t)block;
    swi(Wimp_GetWindowState, &r);
}

static void force_redraw(int w, int x0, int y0, int x1, int y1)
{
    _kernel_swi_regs r;
    r.r[0] = w; r.r[1] = x0; r.r[2] = y0; r.r[3] = x1; r.r[4] = y1;
    swi(Wimp_ForceRedraw, &r);
}

static void set_caret(int w)
{
    _kernel_swi_regs r;
    r.r[0] = w; r.r[1] = -1; r.r[2] = 0; r.r[3] = 0;
    r.r[4] = 1 << 25;                   /* invisible */
    r.r[5] = -1;
    swi(Wimp_SetCaretPosition, &r);
}

static void open_window_at(int x0, int y1, int vw, int vh)
{
    int b[9];
    _kernel_swi_regs r;
    b[0] = S.win;
    b[1] = x0; b[2] = y1 - vh; b[3] = x0 + vw; b[4] = y1;
    b[5] = 0; b[6] = 0; b[7] = -1;
    layout(vw, vh);
    r.r[1] = (intptr_t)b;
    swi(Wimp_OpenWindow, &r);
#ifdef REEL_EGL
    gp_place_child();                   /* (the picture's own window, over its new place) */
#endif
}

/* ---- controls ------------------------------------------------------------ */

static void icon_refresh(int i)
{
    _kernel_swi_regs r;
    int b[4] = { S.win, i, 0, 0 };
    r.r[1] = (intptr_t)b;
    swi(Wimp_SetIconState, &r);         /* no change: just redraws it */
}

static void update_controls(int force)
{
    char pos[16], dur[16], text[40];
    double p, d;
    int x0 = 0, x1, fill;

    if (!S.v || !S.win)
        return;
    snprintf(S.play_text, sizeof(S.play_text), "%s", (reelcore_paused(S.v) || S.ended) ? "Play" : "Pause");
    p = reelcore_position(S.v);
    d = reelcore_duration(S.v);
    format_time(pos, sizeof(pos), p);
    format_time(dur, sizeof(dur), d);
    if (d > 0)
        snprintf(text, sizeof(text), "%s / %s", pos, dur);
    else
        snprintf(text, sizeof(text), "%s", pos);
    {
        ReelCoreNet ns;
        if (reelcore_net(S.v, &ns) && ns.buffering && !ns.ended && !reelcore_paused(S.v) && !S.ended)
            snprintf(text, sizeof(text), "Buffering");
    }
    if (S.speed_i != 2 || S.ab) {           /* short marks: the icon is narrow */
        size_t n = strlen(text);
        snprintf(text + n, sizeof(text) - n, "%s%s%s", S.speed_i != 2 ? " " : "",
                 S.speed_i != 2 ? speed_names[S.speed_i] : "", S.ab == 2 ? " AB" : S.ab == 1 ? " A" : "");
    }
    if (force || strcmp(text, S.time_text)) {
        snprintf(S.time_text, sizeof(S.time_text), "%s", text);
        icon_refresh(I_TIME);
    }
    icon_refresh(I_PLAY);
    /* the position bar */
    {
        int y0 = -S.vis_h + GAP, y1 = -S.vis_h + CH - GAP;
        int track_x0, track_x1;
        track_x(S.vis_w, &track_x0, &track_x1);
        x0 = track_x0 + 4;
        x1 = track_x1 - 4;
        fill = d > 0 ? x0 + (int)((x1 - x0) * (p / d > 1 ? 1 : p / d)) : x0;
        if (force || fill != S.fill_x1) {
            int old = S.fill_x1;
            S.fill_x1 = fill;
            resize_icon(I_FILL, x0, y0 + 16, fill, y1 - 16);
            force_redraw(S.win, (old < fill ? old : fill) - 4, y0, (old > fill ? old : fill) + 4, y1);
        }
    }
}

/* ---- hardware overlay (VideoOverlay) -----------------------------------

   "Hardware acceleration" on the window menu (on by default, in Choices):
   when the VideoOverlay module can give us one, each new picture is copied
   as YV12 (Y, Cb, Cr planes: the decoder's own yuv420p) into an overlay
   buffer and the display scales it and turns it into RGB on its way to the
   monitor, instead of swscale converting and scaling it and the sprite (or
   EGL surface) being plotted. What the Pi 4 taught us (riscos-mesa's
   ovltest, 2026-09-28, VideoOverlay 0.02, BCMVideo):
     - Vet fails for every format: probe with Create;
     - overlay memory is uncached (write 2-3 GB/s, read 152 MB/s): only
       ever write it (row copies), never read it back;
     - a buffer switch takes effect at the next vsync: 3 buffers, and never
       write into one until a vsync has passed since the last switch
       (else it tears); 2 when the GPU has no room for 3;
     - the overlay is "Basic": it covers everything, menus and windows
       included, so while anything overlaps the picture (found by walking
       the window stack up from ours), while paused, at the end and around
       error boxes it is hidden and the picture is drawn as before;
     - a mode change doesn't free the old overlay: destroy it ourselves.
   Everything falls back to drawing as before, with no error: the option
   off, Reel$NoOverlay or EGL$Overlay "off" set, the module missing, Create
   refusing, a buffer that can't be mapped, a size outside the overlay's
   scaling limits, or any error while showing a picture (then not again
   until the video's size or the screen mode changes). */

enum { OV_CREATE, OV_DESTROY, OV_DISPLAY, OV_MAP, OV_UNMAP, OV_SCALE, OV_WINDOW, OV_POSITION, OV_REDRAW, OV_N };
static const char *const ov_names[OV_N] = {
    "VideoOverlay_Create", "VideoOverlay_Destroy", "VideoOverlay_DisplayBuffer", "VideoOverlay_MapBuffer",
    "VideoOverlay_UnmapBuffer", "VideoOverlay_SetScale", "VideoOverlay_SetWindow", "VideoOverlay_SetPosition",
    "VideoOverlay_RedrawWindow"
};
#define YV12_FOURCC 0x32315659
#define OV_MAX_PIXELS (1920L * 1088 * 11 / 10)   /* the most an overlay is made with */

static struct {
    int found;                          /* the SWIs were found */
    int swi[OV_N];
    int id, type, banks, next, last, shown, vsync;
    int minw, minh, maxw, maxh;         /* its scaling limits (pixels) */
    int win;                            /* the window it's attached to */
    int fw, fh, colour, mode;           /* what it was made for (or failed for) */
    int failed;                         /* not again until those change */
    int placed[9];
} ov;

/* Why overlays aren't used, said in Media info and the log (NULL: they
   may be). EGL$Overlay is one switch for every program's overlays: RDPServer
   sets it "off" while a client is connected (the client can't see an
   overlay), and puts it back afterwards. */
static const char *ov_off_reason(void)
{
    const char *e = getenv("EGL$Overlay");
    if (!S.hw_accel)
        return "hardware acceleration off";
#ifdef REEL_EGL
    if (gp.surf != EGL_NO_SURFACE)
        return "GPU presentation in use";
#endif
    if (getenv(APP "$NoOverlay"))
        return APP "$NoOverlay set";
    if (e && (!strcasecmp(e, "off") || !strcasecmp(e, "no") || !strcmp(e, "0")))
        return "EGL$Overlay off (RDPServer sets it while connected)";
    return NULL;
}

static int ov_allowed(void)
{
    static const char *said;            /* (the reason last logged: each change once) */
    const char *why = ov_off_reason();
    if (why != said && (why || said))
        lg("overlay: %s", why ? why : "allowed again");
    said = why;
    return !why;
}

/* Is VideoOverlay loaded? (Looked for again each time until it is: it may be loaded later.) */
static int ov_available(void)
{
    _kernel_swi_regs r;
    if (ov.found)
        return 1;
    for (int i = 0; i < OV_N; i++) {
        r.r[0] = 0;
        r.r[1] = (intptr_t)ov_names[i];
        if (swi(OS_SWINumberFromString, &r))
            return 0;
        ov.swi[i] = r.r[0] & ~0x20000;
    }
    ov.found = 1;
    return 1;
}

static _kernel_oserror *ov_call(int which, int a, int b)
{
    _kernel_swi_regs r;
    r.r[0] = a;
    r.r[1] = b;
    return swi(ov.swi[which], &r);
}

static int ov_vsyncs(void)
{
    _kernel_swi_regs r;
    r.r[0] = 176;                       /* OS_Byte 176: the vsync counter */
    r.r[1] = 0;
    r.r[2] = 255;
    return swi(0x06, &r) ? 0 : r.r[1] & 0xFF;
}

static int ov_mode_sig(void) { return S.scr_w ^ (S.scr_h << 12) ^ (S.log2bpp << 24) ^ (S.trgb << 28); }

static void ov_destroy(void)
{
    if (ov.id) {
        if (ov.shown)
            ov_call(OV_DISPLAY, ov.id, -1);
        ov_call(OV_DESTROY, ov.id, 0);
        lg("overlay: destroyed");
    }
    ov.id = ov.shown = ov.win = 0;
    S.ov_pending = 0;
#ifndef REEL_EGL
    bars.shown = 0;                     /* (the picture drawn as before: all of it, bars too, the first time) */
#endif
}

static void ov_fail(const char *why)
{
    ov_destroy();
    ov.failed = 1;
    lg("overlay: %s: drawing as before", why);
}

/* Hides the overlay (the caller draws the picture as before); 1 if it was showing */
static int ov_hide(void)
{
    if (!ov.shown)
        return 0;
    ov_call(OV_DISPLAY, ov.id, -1);
    ov.shown = 0;
    S.ov_pending = 0;
#ifndef REEL_EGL
    bars.shown = 0;
#endif
    return 1;
}

/* A YV12 overlay of the frame's size and colours: 3 buffers, else 2, each
   mapped once now so a GPU without room shows up here. */
static int ov_create(int fw, int fh, int colour)
{
    int sel[12], b, banks;
    _kernel_swi_regs r;
    for (banks = 3; banks >= 2; banks--) {
        sel[0] = 1; sel[1] = fw; sel[2] = fh; sel[3] = 7; sel[4] = -1;     /* Log2BPP 7: planar */
        sel[5] = 0;                                     /* ModeFlags: YCbCr, bit 14 video range, bit 15 BT.709 */
        sel[6] = 0x2000 | (colour & REELCORE_YUV_FULL ? 0 : 0x4000) | (colour & REELCORE_YUV_709 ? 0x8000 : 0);
        sel[7] = 3; sel[8] = YV12_FOURCC;               /* NColour */
        sel[9] = 13; sel[10] = banks;                   /* MinScreenBanks */
        sel[11] = -1;
        r.r[0] = (intptr_t)sel;
        r.r[1] = (fw << 16) | fh;
        r.r[2] = 1;                                     /* must scale */
        r.r[3] = S.task;
        if (swi(ov.swi[OV_CREATE], &r)) {
            lg("overlay: Create refused YV12 %dx%d", fw, fh);
            return 0;
        }
        ov.id = r.r[0];
        ov.type = r.r[1] & 0xFF;
        ov.minw = r.r[2]; ov.minh = r.r[3]; ov.maxw = r.r[4]; ov.maxh = r.r[5];
        for (b = 0; b < banks; b++) {
            if (ov_call(OV_MAP, ov.id, b))
                break;
            ov_call(OV_UNMAP, ov.id, b);
        }
        if (b == banks)
            break;
        lg("overlay: only %d of %d buffers (GPU memory)", b, banks);
        ov_call(OV_DESTROY, ov.id, 0);
        ov.id = 0;
    }
    if (!ov.id)
        return 0;
    ov.banks = banks;
    ov.next = 0;
    ov.last = -1;
    ov.win = 0;
    ov.vsync = ov_vsyncs() - 1;                         /* "a vsync has passed since" */
    memset(ov.placed, 0, sizeof(ov.placed));
    lg("overlay: YV12 %dx%d, BT.%s %s range, %d buffers, %s, scales %dx%d to %dx%d", fw, fh,
       colour & REELCORE_YUV_709 ? "709" : "601", colour & REELCORE_YUV_FULL ? "full" : "video", banks,
       ov.type == 0 ? "Z-Order" : ov.type == 1 ? "Basic" : "type ?", ov.minw, ov.minh, ov.maxw, ov.maxh);
    return 1;
}

/* The picture area of window w (work area coordinates) */
static box_t ov_pic_box(int w)
{
    return S.fullscreen && w == S.full ? (box_t){ 0, -S.vis_h, S.vis_w, 0 } : S.pic;
}

/* Is anything over the picture: the window not open, or a window or menu
   in front of it overlapping the picture? Each window's "behind" word is
   the window just in front of it (-1 at the front). */
static int ov_covered(int w)
{
    int st[9], o[9], n, h;
    box_t pic = ov_pic_box(w), sc;
    window_state(w, st);
    if (!(st[8] & (1 << 16)))
        return 1;
    sc.x0 = st[1] - st[5] + pic.x0; sc.x1 = st[1] - st[5] + pic.x1;
    sc.y0 = st[4] - st[6] + pic.y0; sc.y1 = st[4] - st[6] + pic.y1;
    for (h = st[7], n = 0; h != -1 && n < 256; n++) {
        _kernel_swi_regs r;
        o[0] = h;
        r.r[1] = (intptr_t)o;
        if (swi(Wimp_GetWindowState, &r))
            return 1;                                   /* can't tell: be safe */
        if ((o[8] & (1 << 16)) && o[1] < sc.x1 && o[3] > sc.x0 && o[2] < sc.y1 && o[4] > sc.y0)
            return 1;
        h = o[7];
    }
    return 0;
}

/* Sizes and places the overlay over the picture area as the picture mode
   says (Fit, Fill, Original, Stretch), clipped to it. 1 placed, 0 outside
   its scaling limits (drawn as before at this size), -1 an error. */
static int ov_place(int w)
{
    box_t pic = ov_pic_box(w);
    int bw = (pic.x1 - pic.x0) >> S.xeig, bh = (pic.y1 - pic.y0) >> S.yeig;
    int dw = reelcore_width(S.v), dh = reelcore_height(S.v), rw = bw, rh = bh, x, y;
    int want[9];
    _kernel_swi_regs r;
    if (bw < 1 || bh < 1 || dw < 1 || dh < 1)
        return 0;
    if (S.pic_mode != PIC_STRETCH) {
        double sx = (double)bw / dw, sy = (double)bh / dh;
        double sc = S.pic_mode == PIC_FIT ? (sx < sy ? sx : sy) : S.pic_mode == PIC_FILL ? (sx > sy ? sx : sy) : 1.0;
        rw = (int)(dw * sc + 0.5);
        rh = (int)(dh * sc + 0.5);
        if (S.pic_mode == PIC_FIT) {
            if (rw > bw) rw = bw;
            if (rh > bh) rh = bh;
        }
    }
    if (rw < 1) rw = 1;
    if (rh < 1) rh = 1;
    if ((ov.minw && rw < ov.minw) || (ov.minh && rh < ov.minh) || (ov.maxw && rw > ov.maxw) || (ov.maxh && rh > ov.maxh))
        return 0;
    x = pic.x0 + (((bw - rw) / 2) << S.xeig);           /* top left: can be outside (Fill, Original) */
    y = pic.y1 - (((bh - rh) / 2) << S.yeig);
    if (ov.fw > 0)                     /* subtitles and the stats: drawn into the frame this much bigger */
        reelcore_set_yuv_scale(S.v, (double)ov.fw / rw * text_scale());   /* (the overlay's size: halved for 4K) */
    want[0] = w; want[1] = rw; want[2] = rh; want[3] = x; want[4] = y;
    want[5] = pic.x0; want[6] = pic.y0; want[7] = pic.x1; want[8] = pic.y1;
    if (!memcmp(want, ov.placed, sizeof(want)))
        return 1;
    if (ov.win != w) {
        if (ov_call(OV_WINDOW, ov.id, w))
            return -1;
        ov.win = w;
    }
    r.r[0] = ov.id; r.r[1] = rw; r.r[2] = rh; r.r[3] = (rw << 16) | rh;
    if (swi(ov.swi[OV_SCALE], &r))
        return -1;
    r.r[0] = ov.id; r.r[1] = x; r.r[2] = y;
    r.r[3] = pic.x0; r.r[4] = pic.y0; r.r[5] = pic.x1; r.r[6] = pic.y1;
    if (swi(ov.swi[OV_POSITION], &r))
        return -1;
    memcpy(ov.placed, want, sizeof(want));
    lg("overlay: %dx%d pixels at %d,%d in window &%x", rw, rh, x, y, w);
    return 1;
}

/* A new picture: shown through the overlay if we can (1), else the caller
   draws it as before (0). 2: not yet; the overlay's last switch hasn't
   happened (no vsync since), so every buffer may still be in use. Rather
   than wait for the vsync here (up to a whole refresh, 16.7 ms at 60 Hz,
   with nothing decoded meanwhile), the caller tries again on its next pass. */
static int ov_show_frame(void)
{
    int w = S.fullscreen ? S.full : S.win, fw, fh, colour, mode, placed, b;
    _kernel_swi_regs r;
    if (!S.v || !w || reelcore_paused(S.v) || S.ended || !ov_allowed() || !ov_available() ||
        reelcore_frame_size(S.v, &fw, &fh) < 0) {
        if (ov.id && !ov_allowed())
            ov_destroy();                               /* switched off: give the memory back */
        ov_hide();
        return 0;
    }
    fw &= ~1;
    fh &= ~1;
    /* bigger than HD (4K): halved into the overlay (NEON), once or more,
       to at most about 1920x1088's pixels. The screen shows no more than
       that, and a full-size 4K overlay (3 buffers of 12 MB) ran the Pi's
       GPU short: the screen kept going black (a 3996x1730 trailer). */
    while ((long)fw * fh > OV_MAX_PIXELS || fw > 2048 || fh > 2048) {
        fw = fw / 2 & ~1;
        fh = fh / 2 & ~1;
    }
    reelcore_draw_yuv420(S.v, NULL, NULL, 0, 0, &colour);
    mode = ov_mode_sig();
    if ((ov.id || ov.failed) && (ov.fw != fw || ov.fh != fh || ov.colour != colour || ov.mode != mode)) {
        ov_destroy();                                   /* a new size, colours or mode: start again */
        ov.failed = 0;
    }
    ov.fw = fw; ov.fh = fh; ov.colour = colour; ov.mode = mode;
    if (ov.failed || fw < 2 || fh < 2)
        return 0;
    if (ov_covered(w)) {                                /* something over the picture */
        ov_hide();
        return 0;
    }
    if (!ov.id && !ov_create(fw, fh, colour)) {
        ov.failed = 1;
        return 0;
    }
    if ((placed = ov_place(w)) < 0) {
        ov_fail("placing it failed");
        return 0;
    }
    if (!placed) {                                      /* outside its limits at this size */
        ov_hide();
        return 0;
    }
    /* a switch happens at the next vsync: don't write into a buffer until one has passed */
    if (ov_vsyncs() == ov.vsync)
        return 2;
    b = ov.next;
    r.r[0] = ov.id;
    r.r[1] = b;
    if (swi(ov.swi[OV_MAP], &r)) {
        ov_fail("MapBuffer failed");
        return 0;
    }
    {
        const int *a = (const int *)(intptr_t)r.r[0];
        uint8_t *planes[3] = { (uint8_t *)(intptr_t)a[0], (uint8_t *)(intptr_t)a[2], (uint8_t *)(intptr_t)a[4] };
        int pitch[3] = { a[1], a[3], a[5] };
        int e = reelcore_draw_yuv420(S.v, planes, pitch, fw, fh, NULL);
        ov_call(OV_UNMAP, ov.id, b);
        if (e < 0) {
            ov_fail("copying the picture failed");
            return 0;
        }
    }
    if (ov_call(OV_DISPLAY, ov.id, b)) {
        ov_fail("DisplayBuffer failed");
        return 0;
    }
    ov.vsync = ov_vsyncs();
    ov.last = b;
    ov.next = (b + 1) % ov.banks;
    if (!ov.shown) {
        box_t pic = ov_pic_box(w);
        ov.shown = 1;
#ifndef REEL_EGL
        bars.shown = 0;
#endif
        lg("overlay: showing");
        force_redraw(w, pic.x0, pic.y0, pic.x1, pic.y1);   /* VideoOverlay_RedrawWindow prepares the area */
    }
    return 1;
}

/* Paused, ended, an error box: hide it and draw the picture as before */
static void ov_hide_and_draw(void)
{
    int w = S.fullscreen ? S.full : S.win;
    if (ov_hide() && w) {
        box_t pic = ov_pic_box(w);
        pic_refresh();
        force_redraw(w, pic.x0, pic.y0, pic.x1, pic.y1);
    }
}

/* ---- the picture: redraw and update ---------------------------------------- */

static void draw_rects(int w, int *b, int more, int update)
{
    _kernel_swi_regs r;
    while (more) {
        /* b: window, visible box, scroll, clip box */
        int ox = b[1] - b[5], oy = b[4] - b[6];      /* screen position of work area (0,0) */
        box_t pic = S.fullscreen && w == S.full ? (box_t){ 0, -S.vis_h, S.vis_w, 0 } : S.pic;
        box_t c;
        c.x0 = ox + pic.x0; c.x1 = ox + pic.x1; c.y0 = oy + pic.y0; c.y1 = oy + pic.y1;
        if (c.x0 < b[7]) c.x0 = b[7];
        if (c.y0 < b[8]) c.y0 = b[8];
        if (c.x1 > b[9]) c.x1 = b[9];
        if (c.y1 > b[10]) c.y1 = b[10];
        if (c.x0 < c.x1 && c.y0 < c.y1) {
#ifdef REEL_EGL
            /* the window's work area surface plots its own part of this
               rectangle; the full screen surface is redrawn after the loop */
            if (!(S.fullscreen && w == S.full) && S.surf != EGL_NO_SURFACE && S.have_frame)
                eglPlotSurfaceRISCOS(S.dpy, S.surf, b);
            else if (gp.wa && gp.surf != EGL_NO_SURFACE && w == gp.surf_win && S.have_frame)
                eglPlotSurfaceRISCOS(S.dpy, gp.surf, b);   /* (GPU presentation: its work area surface) */
#else
            if (direct.stale)
                sprite_draw_frame();    /* (the picture went straight to the screen: not in the sprite; only
                                           when a redraw reaches it, not for the controls beside it) */
            sprite_plot(ox + pic.x0, oy + pic.y1, &c);
#endif
        }
        if (!update && ov.shown && w == ov.win) {          /* the overlay's part of the redraw */
            r.r[0] = ov.id;
            r.r[1] = (intptr_t)b;
            swi(ov.swi[OV_REDRAW], &r);
        }
        r.r[1] = (intptr_t)b;
        more = swi(Wimp_GetRectangle, &r) ? 0 : r.r[0];
    }
    (void)update;
}

static void redraw(int *block)
{
    _kernel_swi_regs r;
#ifdef REEL_EGL
    if (gp.surf != EGL_NO_SURFACE && block[0] == gp.surf_win && !gp.wa) {
        gp_redraw(block);               /* the picture's window, or full screen, on the GPU */
        return;
    }
    if (gp.child && block[0] == gp.child) {
        gp_redraw(block);               /* (no surface on it now: black) */
        return;
    }
#endif
    r.r[1] = (intptr_t)block;
    if (swi(Wimp_RedrawWindow, &r))
        return;
    draw_rects(block[0], block, r.r[0], 0);
#ifdef REEL_EGL
    if (S.fullscreen && block[0] == S.full && !ov.shown)
        pic_refresh();                  /* the Wimp painted it black: draw the frame again */
#endif
}

static int show_frame_now(void);

/* The picture waiting (S.ov_pending): through the overlay, or drawn as
   before; or left waiting for the overlay's next switch (or, full screen
   with Vsync, the refresh: show_frame_now). */
static void show_pending(void)
{
    int s = ov_show_frame(), wait;
#ifdef REEL_EGL
    int64_t t0 = av_gettime_relative();
#endif
    if (s == 2)
        return;
    wait = !s && show_frame_now();
#ifdef REEL_EGL
    S.draw_ms += (av_gettime_relative() - t0) / 1000.0;
#endif
    if (wait) {
        S.ov_pending = 1;               /* (ov_show_frame can have cleared it: the overlay gone) */
        return;
    }
    S.ov_pending = 0;
    S.draw_n++;
}

static void show_frame(void)
{
    if (S.ov_pending)
        S.ov_replaced++;                /* two pictures before one refresh: the newer one wins */
    spw.ready = 0;                      /* (and is converted afresh) */
    S.ov_pending = 1;
    show_pending();
    if (S.ov_pending)
        S.ov_waited++;
}

/* Draws the current picture; 1 if it's left waiting for the refresh */
static int show_frame_now(void)
{
#ifdef REEL_EGL
    if (gp.surf != EGL_NO_SURFACE) {
        int wait = gp_show();
        if (gp.surf != EGL_NO_SURFACE)
            return wait;
        pic_remake();                   /* (given up on: the usual way from here) */
    }
    if (S.fullscreen && S.vsync && !reelcore_paused(S.v) && S.surf != EGL_NO_SURFACE) {
        /* Full screen, Vsync: the swap plots the picture just after the
           vsync, waiting for it (up to a whole refresh, on the only core).
           riscos-mesa 20.3.5-13 says whether it would wait
           (eglSwapWouldWaitRISCOS: yes unless the vsync is under 3 ms
           away): converted now, swapped once it wouldn't, tick() looking
           often meanwhile, as the sprite's (20.3.5-12 says no: swapped at
           once, as before). Swapped anyway after 50 ms. */
        if (!spw.ready) {
            if (ffegl_draw_surface(S.v, S.dpy, S.surf, 0, 0, 0, 0, pic_flags_of[S.pic_mode]) != 0)
                return 0;
            spw.ready = 1;
            spw.cs = now_cs();
        }
        if (!spw.now && now_cs() - spw.cs < 5 && eglSwapWouldWaitRISCOS(S.dpy, S.surf))
            return 1;
        spw.ready = 0;
        eglSwapBuffers(S.dpy, S.surf);
        S.have_frame = 1;
        return 0;
    }
    pic_refresh();                      /* ffegl_draw_surface + eglSwapBuffers */
    reelcore_poll_decoder(S.v);         /* (the ARMX6's VPU: its next picture started) */
    return 0;
#else
    int b[11], x, y, rw, rh, direct_now = 0, more;
    int64_t t0, conv = 0;
    _kernel_swi_regs r;
    int w = S.fullscreen ? S.full : S.win;
    box_t pic = S.fullscreen ? (box_t){ 0, -S.vis_h, S.vis_w, 0 } : S.pic, area = pic;
    if (!ipu_poll())
        return 1;                       /* the IPU still on the last one: this one waits (as for a refresh) */
    if (S.fullscreen && S.vsync && !reelcore_paused(S.v)) {
        /* No tearing: plotted as a refresh starts. Not by waiting for it
           (OS_Byte 19 busy-waits, up to a whole refresh, 8 ms on average
           at 60 Hz, on the only core): converted now, then plotted once
           the vsync counter has moved on, tick() looking often meanwhile
           and leaving the decoding until after while there are pictures
           in hand (if not, it waits as before: tick). Plotted anyway
           after 50 ms: a machine whose counter doesn't move. */
        if (!spw.ready) {
            /* the IPU (the ARMX6) started as the refresh begins, straight
               into the screen, rather than the sprite converted now and
               plotted then (8 MB at 1080p, from the VPU's uncached
               buffers): see direct_draw */
            spw.ipu = !direct.ipu_off && direct_possible() && reelcore_draw_hw_ready(S.v);
            if (!spw.ipu)
                sprite_draw_frame();
            reelcore_poll_decoder(S.v);  /* (the ARMX6's VPU: its next picture started) */
            spw.ready = 1;
            spw.vsync = ov_vsyncs();
            spw.cs = now_cs();
        }
        if (ov_vsyncs() == spw.vsync && now_cs() - spw.cs < 5 && !spw.now)
            return 1;
        spw.ready = 0;
        if (spw.ipu && !(direct_now = direct_possible() && reelcore_draw_hw_ready(S.v)))
            sprite_draw_frame();        /* (no longer: the sprite after all) */
    } else {
        spw.ready = 0;
        if (!(direct_now = direct_possible()))
            sprite_draw_frame();
        reelcore_poll_decoder(S.v);     /* (the ARMX6's VPU: its next picture started) */
    }
    if (bars.drawn && bars.shown &&
        reelcore_place(S.v, S.spr_w, S.spr_h, pic_flags_of[S.pic_mode], &x, &y, &rw, &rh) == 0) {
        box_t p = { pic.x0 + (x << S.xeig), pic.y1 - ((y + rh) << S.yeig),
                    pic.x0 + ((x + rw) << S.xeig), pic.y1 - (y << S.yeig) };
        pic = p;                        /* the bars are on screen: just the picture */
    } else
        bars.shown = bars.drawn;
    b[0] = w;
    b[1] = pic.x0; b[2] = pic.y0; b[3] = pic.x1; b[4] = pic.y1;
    r.r[1] = (intptr_t)b;
    t0 = av_gettime_relative();
    if (swi(Wimp_UpdateWindow, &r))
        return 0;
    more = r.r[0];
    if (direct_now && !more)
        direct.stale = 1;               /* (not drawn anywhere: converted when it's next redrawn) */
    if (direct_now && more) {
        int64_t t1 = av_gettime_relative();
        if (direct_draw(w, b, pic, area)) {
            r.r[1] = (intptr_t)b;       /* (all of it in that one: the update finished) */
            more = swi(Wimp_GetRectangle, &r) ? 0 : r.r[0];
        } else
            sprite_draw_frame();        /* something over it: plotted as usual */
        conv = av_gettime_relative() - t1;   /* (counted as converting, by reelcore) */
    }
    draw_rects(w, b, more, 1);
    S.draw_ms += (av_gettime_relative() - t0 - conv) / 1000.0;
    reelcore_poll_decoder(S.v);
    return 0;
#endif
}

/* ---- full screen ------------------------------------------------------------ */

static void set_fullscreen(int on)
{
    int b[9];
    _kernel_swi_regs r;
    if (on == S.fullscreen || !S.v)
        return;
    lg("full screen %s", on ? "on" : "off");
    if (on) {
        read_screen();
        if (!S.full && create_full_window() < 0)
            return;
        b[0] = 0; b[1] = -S.scr_h; b[2] = S.scr_w; b[3] = 0;   /* the screen's size now (made in an earlier mode) */
        r.r[0] = S.full;
        r.r[1] = (intptr_t)b;
        swi(0x400D7, &r);                   /* Wimp_SetExtent */
        S.fullscreen = 1;
        ptr.seen = 0;                   /* the pointer: hidden once left alone */
        S.vis_w = S.scr_w;
        S.vis_h = S.scr_h;
        b[0] = S.full; b[1] = 0; b[2] = 0; b[3] = S.scr_w; b[4] = S.scr_h;
        b[5] = 0; b[6] = 0; b[7] = -1;
        r.r[1] = (intptr_t)b;
        swi(Wimp_OpenWindow, &r);
        pic_make(S.scr_w >> S.xeig, S.scr_h >> S.yeig, 1);
        pic_refresh();
        set_caret(S.full);
    } else {
        int st[9];
        r.r[1] = (intptr_t)&S.full;
        swi(Wimp_CloseWindow, &r);
        S.fullscreen = 0;
        ptr_show();
        window_state(S.win, st);
        layout(st[3] - st[1], st[4] - st[2]);
        pic_refresh();
        force_redraw(S.win, 0, -8192, 8192, 0);
        set_caret(S.win);
    }
}

/* ---- opening and closing a file ------------------------------------------------ */

static void info_new_file(void);
static void info_close(void);

static void resume_note(void);
static void list_clear(void);
static void choices_save(void);
static void mini_show(void);
static void opening_cancel(void);
static void opening_say(void);

static void panel_forget_video(void);

static void close_video(void)
{
    _kernel_swi_regs r;
    opening_cancel();
    if (S.v) {
        char d[600];
        reelcore_debug(S.v, d, sizeof(d));
        lg("close: %s", d);
        resume_note();
    }
    list_clear();
    if (S.fullscreen)
        set_fullscreen(0);
    if (S.win) {
        r.r[1] = (intptr_t)&S.win;
        swi(Wimp_CloseWindow, &r);
    }
    if (mini) {                         /* the next video opens in the normal window */
        mini = 0;
        S.win = S.main_win;
        apply_fast();
        choices_save();
    }
    info_close();
    ov_destroy();
    panel_forget_video();
    pic_let_go();
    reelcore_close(S.v);
    S.v = NULL;
    source_free(&S.cur);
    S.have_frame = 0;
    pic_free();
    reelcore_hw_close_all();            /* (the ARMX6's VPU for other programs: it's kept after a close) */
}

static const char *leaf(const char *path)
{
    /* RISC OS names: after the last '.'; Unix names (UnixLib): after the last '/' */
    const char *p = strrchr(path, path[0] == '/' ? '/' : '.');
    return p ? p + 1 : path;
}

/* ---- Choices: the volume, and where each file was stopped ------------------

   Read from Choices:Reel (ReelEGL), written to <Choices$Write>.Reel.
   Reel$ChoicesDir (a directory) overrides both, for the host test. */

#define RESUME_MAX 100

static struct { double pos; char path[256]; } resume[RESUME_MAX];
static int resume_n;

static void choices_path(char *buf, size_t n, const char *leafname, int write)
{
    const char *dir = getenv(APP "$ChoicesDir");
    if (dir && *dir)
        snprintf(buf, n, "%s/%s", dir, leafname);
    else if (write)
        snprintf(buf, n, "<Choices$Write>." APP ".%s", leafname);
    else
        snprintf(buf, n, "Choices:" APP ".%s", leafname);
}

/* the File types choice (see ftypes_find): here for Choices */
static const char *const ftype_exts[] = {
    "avi", "mp4", "m4v", "mkv", "webm", "mov", "mpg", "mpeg", "ts", "vob", "wmv", "flv", "ogv", "3gp"
};
static const int ftype_ext_n = sizeof(ftype_exts) / sizeof(ftype_exts[0]);
#define FTYPES_MAX 14
static struct { int type; char name[12], ext[8]; } ftype[FTYPES_MAX];
static int ftype_n = -1;                /* -1: not looked for yet */
enum { OPEN_NEVER, OPEN_RUNNING, OPEN_ALWAYS };
static const char *const open_names[] = { "never", "running", "always" };
static int open_mode = OPEN_RUNNING, open_data = 1;
static unsigned char ftype_on[FTYPES_MAX];
/* as read from Choices (before the types are known): -1 = not there */
static int saved_mode = -1, saved_data = -1, saved_ntypes = -1, saved_types[FTYPES_MAX];

static FILE *choices_open(const char *leafname, int write)
{
    char path[300];
    if (write && !getenv(APP "$ChoicesDir")) {
        _kernel_swi_regs r;             /* OS_File 8: make the directory */
        r.r[0] = 8;
        r.r[1] = (intptr_t)"<Choices$Write>." APP;
        r.r[4] = 0;
        _kernel_swi(0x08, &r, &r);
    }
    choices_path(path, sizeof(path), leafname, write);
    return fopen(path, write ? "w" : "r");
}

/* subtitle character sets in Choices (REELCORE_CS_*) */
static const char *const cs_keys[REELCORE_CS_N] = {
    "auto", "utf-8", "windows-1252", "windows-1250", "windows-1251", "windows-1253", "windows-1254"
};

static void choices_save(void)
{
    FILE *f = choices_open("Choices", 1);
    if (!f)
        return;
    fprintf(f, "# %s choices\nvolume %.3f\nkeep_on_top %d\nmini_width %d\nmini_right %d\nmini_bottom %d\ndeinterlace %s\n"
            "hardware_acceleration %d\nfull_screen_at_start %d\nsubtitle_charset %s\n",
            APP, S.vol, S.ontop, S.mini_w, S.mini_right, S.mini_bottom, deint_names[S.deint_i], S.hw_accel, S.full_start,
            cs_keys[S.sub_cs]);
#ifdef REEL_EGL
    fprintf(f, "gpu_presentation %d\n", gp.want);
#endif
    if (ftype_n >= 0) {                 /* double-clicks: when, and which types */
        fprintf(f, "open_mode %s\nopen_data %d\nopen_types", open_names[open_mode], open_data);
        for (int i = 0; i < ftype_n; i++)
            if (ftype_on[i])
                fprintf(f, " %03X", ftype[i].type);
        fprintf(f, "\n");
    }
    fclose(f);
}

static void resume_save(void)
{
    FILE *f = choices_open("Resume", 1);
    if (!f)
        return;
    for (int i = 0; i < resume_n; i++)
        fprintf(f, "%.2f\t%s\n", resume[i].pos, resume[i].path);
    fclose(f);
}

static void choices_load(void)
{
    char line[300];
    FILE *f = choices_open("Choices", 0);
    if (f) {
        double vol;
        int n;
        while (fgets(line, sizeof(line), f)) {
            if (sscanf(line, "volume %lf", &vol) == 1 && vol >= 0 && vol <= 1)
                S.vol = vol;
            else if (sscanf(line, "hardware_acceleration %d", &n) == 1)
                S.hw_accel = n != 0;
#ifdef REEL_EGL
            else if (sscanf(line, "gpu_presentation %d", &n) == 1)
                gp.want = n != 0;
#endif
            else if (sscanf(line, "full_screen_at_start %d", &n) == 1)
                S.full_start = n != 0;
            else if (!strncmp(line, "subtitle_charset ", 17)) {
                for (int i = 0; i < REELCORE_CS_N; i++)
                    if (!strncmp(line + 17, cs_keys[i], strlen(cs_keys[i])) && (line[17 + strlen(cs_keys[i])] == '\n' ||
                                                                              !line[17 + strlen(cs_keys[i])]))
                        S.sub_cs = i;
            }
            else if (sscanf(line, "keep_on_top %d", &n) == 1)
                S.ontop = n != 0;
            else if (sscanf(line, "mini_width %d", &n) == 1 && n >= MINI_MIN_W && n <= 4096)
                S.mini_w = n;
            else if (sscanf(line, "mini_right %d", &n) == 1 && n >= 0)
                S.mini_right = n;
            else if (sscanf(line, "mini_bottom %d", &n) == 1 && n >= -1)
                S.mini_bottom = n;
            else if (!strncmp(line, "open_mode ", 10)) {
                for (int i = 0; i < 3; i++)
                    if (!strncmp(line + 10, open_names[i], strlen(open_names[i])))
                        saved_mode = i;
            } else if (sscanf(line, "open_data %d", &n) == 1)
                saved_data = n != 0;
            else if (!strncmp(line, "open_types", 10)) {
                char *p = line + 10, *e;
                saved_ntypes = 0;
                while (saved_ntypes < FTYPES_MAX && (n = (int)strtol(p, &e, 16), e != p)) {
                    saved_types[saved_ntypes++] = n;
                    p = e;
                }
            } else if (!strncmp(line, "deinterlace ", 12))
                for (int i = 0; i < 3; i++)
                    if (!strncmp(line + 12, deint_names[i], strlen(deint_names[i])))
                        S.deint_i = i;
        }
        fclose(f);
    }
    if ((f = choices_open("Resume", 0)) != NULL) {
        while (resume_n < RESUME_MAX && fgets(line, sizeof(line), f)) {
            char *tab = strchr(line, '\t'), *nl = strchr(line, '\n');
            if (!tab)
                continue;
            if (nl)
                *nl = 0;
            resume[resume_n].pos = atof(line);
            snprintf(resume[resume_n].path, sizeof(resume[0].path), "%s", tab + 1);
            resume_n++;
        }
        fclose(f);
    }
}

static int resume_find(const char *path)
{
    for (int i = 0; i < resume_n; i++)
        if (!strcmp(resume[i].path, path))
            return i;
    return -1;
}

/* Remembers where the current file was stopped (the newest first), or
   forgets it if it was played to the end or hardly started. */
static void resume_note(void)
{
    double pos, dur, margin;
    int i;
    if (!S.v)
        return;
    pos = reelcore_position(S.v);
    dur = reelcore_duration(S.v);
    margin = dur > 100 ? 10 : dur / 10;
    if ((i = resume_find(S.file)) >= 0) {
        memmove(&resume[i], &resume[i + 1], (resume_n - i - 1) * sizeof(resume[0]));
        resume_n--;
    }
    if (dur > 0 && !S.ended && pos >= margin && pos <= dur - margin) {
        if (resume_n == RESUME_MAX)
            resume_n--;
        memmove(&resume[1], &resume[0], resume_n * sizeof(resume[0]));
        resume[0].pos = pos;
        snprintf(resume[0].path, sizeof(resume[0].path), "%s", S.file);
        resume_n++;
        lg("remembered %.1f s for %s", pos, S.file);
    }
    resume_save();
}

/* "Carry on from 1:23?": Wimp_ReportError with two buttons of our own */
static int resume_ask(double pos)
{
    _kernel_oserror e;
    _kernel_swi_regs r;
    char t[16];
    format_time(t, sizeof(t), pos);
    ov_hide();                          /* the overlay would cover the question */
    e.errnum = 0;
    snprintf(e.errmess, sizeof(e.errmess), "%s was stopped at %s. Carry on from there?", S.title, t);
    r.r[0] = (intptr_t)&e;
    r.r[1] = (1 << 8) | (4 << 9);       /* new style, a question, only our buttons */
    r.r[2] = (intptr_t)APP;
    r.r[3] = (intptr_t)ICON;
    r.r[4] = 1;                         /* the sprite is in the Wimp's pool */
    r.r[5] = (intptr_t)"Carry on,From the start";
    if (swi(Wimp_ReportError, &r))
        return 0;
    return r.r[1] == 3;
}

/* The options set in the menus, for a newly opened file */
static void options_apply(void)
{
    reelcore_set_volume(S.v, S.vol * S.vol);
    apply_fast();
    reelcore_set_deinterlace(S.v, deint_modes[S.deint_i]);
    if (S.speed_i != 2)
        reelcore_set_speed(S.v, speeds[S.speed_i]);
}

static void set_title(void)
{
    if (S.list_n > 1)
        snprintf(S.title, sizeof(S.title), "%s (%d/%d)", S.name, S.list_i + 1, S.list_n);
    else
        snprintf(S.title, sizeof(S.title), "%s", S.name);
}

/* ---- the playlist ------------------------------------------------------------ */

static void play_source(const source_t *src);
static void list_arrived_list(const char *file);
static int hls_needs_address(const char *file);
static char *read_text(const char *path);

static void list_clear(void)
{
    for (int i = 0; i < S.list_n; i++)
        source_free(&S.list[i]);
    S.list_n = S.list_i = 0;
}

static void list_play(int i)
{
    if (i < 0 || i >= S.list_n)
        return;
    S.list_i = i;
    lg("playlist: %d of %d", i + 1, S.list_n);
    play_source(&S.list[i]);
}

/* Sources that arrived together (one drag of several files, or several
   addresses in one file) make a playlist; with Shift held, or within half
   a second of the last, they're added to it; otherwise they replace it. */
static void list_add(const source_t *src, int n)
{
    _kernel_swi_regs r;
    int t = now_cs(), shift, start;
    r.r[0] = 129;                       /* INKEY(-1): Shift */
    r.r[1] = 0xFF;
    r.r[2] = 0xFF;
    shift = !swi(0x06, &r) && r.r[1] == 0xFF;
    if ((S.v || S.opening) && S.list_n > 0 && S.list_n < LIST_MAX && (t - S.last_drop_cs < 50 || shift)) {
        for (int i = 0; i < n && S.list_n < LIST_MAX; i++)
            if (source_copy(&S.list[S.list_n], &src[i]) == 0)
                S.list_n++;
        S.last_drop_cs = t;
        lg("playlist: added %d (%d in all)", n, S.list_n);
        set_title();
        if (S.win) {
            r.r[0] = S.win;             /* the title shows the count */
            r.r[1] = 0x4B534154;
            r.r[2] = 3;
            swi(Wimp_ForceRedraw, &r);
        }
        return;
    }
    list_clear();
    for (int i = 0; i < n && S.list_n < LIST_MAX; i++)
        if (source_copy(&S.list[S.list_n], &src[i]) == 0)
            S.list_n++;
    S.last_drop_cs = t;
    start = S.list_n ? 0 : -1;
    if (start >= 0)
        list_play(start);
}

/* ---- subtitles: files beside the video, or dropped on the window ---------- */

static const char *const sub_exts[] = { "srt", "ass", "ssa", "vtt" };

/* Is this the name of a subtitle file (by its extension)? */
static int is_subtitle_name(const char *path)
{
    const char *l = leaf(path), *e = strrchr(l, path[0] == '/' ? '.' : '/');
    if (!e)
        return 0;
    for (unsigned i = 0; i < sizeof(sub_exts) / sizeof(sub_exts[0]); i++)
        if (!strcasecmp(e + 1, sub_exts[i]))
            return 1;
    return 0;
}

static void subs_changed(void);
static void chapter_seek(int c);
static void toggle_pause(void);

/* A directory's leafnames, each given to fn: RISC OS names read with
   OS_GBPB 9, Unix ones (the host test) with readdir. "": the current one. */
static void dir_names(const char *dir, int riscos, void (*fn)(const char *, const char *, void *), void *o)
{
    if (!riscos) {
        DIR *d = opendir(*dir ? dir : ".");
        struct dirent *e;
        if (!d)
            return;
        while ((e = readdir(d)))
            if (e->d_name[0] != '.')
                fn(dir, e->d_name, o);
        closedir(d);
        return;
    }
    {
        static char buf[2048];
        _kernel_swi_regs r;
        int off = 0;
        for (int guard = 0; off != -1 && guard < 4096; guard++) {
            r.r[0] = 9;                         /* OS_GBPB 9: names */
            r.r[1] = (int)(intptr_t)(*dir ? dir : "@");
            r.r[2] = (int)(intptr_t)buf;
            r.r[3] = 64;
            r.r[4] = off;
            r.r[5] = sizeof(buf);
            r.r[6] = 0;
            if (_kernel_swi(0x0C, &r, &r))
                return;                         /* (no such directory) */
            for (int i = 0, at = 0; i < r.r[3] && at < (int)sizeof(buf); i++) {
                fn(dir, buf + at, o);
                at += (int)strlen(buf + at) + 1;
            }
            off = r.r[4];
        }
    }
}

#define SUBS_FOUND 16

typedef struct {
    const char *base;                   /* the video's name without its extension */
    char xsep, dsep;                    /* extension and directory separators */
    int rank;                           /* -1: only names for the video; else this for all */
    int n;
    struct { char path[512]; int rank; } f[SUBS_FOUND];
} SubScan;

/* Is name a subtitle file for the video (base): base, or base and more
   (film/el/srt, film_English.srt ...)? 0: base exactly, 1: base and more */
static int sub_name_rank(const char *name, const char *base, char xsep)
{
    const char *e = strrchr(name, xsep);
    size_t stem, bl = strlen(base);
    if (!e)
        return -1;
    stem = (size_t)(e - name);
    if (stem < bl || strncasecmp(name, base, bl))
        return -1;
    if (stem == bl)
        return 0;
    return strchr("./_- ([\xA0", name[bl]) ? 1 : -1;
}

static void sub_scan_one(const char *dir, const char *name, void *o)
{
    SubScan *s = o;
    char full[512];
    const char *e = strrchr(name, s->xsep);
    int rank, i;
    if (!e || s->n == SUBS_FOUND)
        return;
    for (i = 0; i < (int)(sizeof(sub_exts) / sizeof(sub_exts[0])); i++)
        if (!strcasecmp(e + 1, sub_exts[i]))
            break;
    if (i == (int)(sizeof(sub_exts) / sizeof(sub_exts[0])))
        return;
    rank = sub_name_rank(name, s->base, s->xsep);
    if (s->rank >= 0)
        rank = rank >= 0 ? rank : s->rank;
    if (rank < 0)
        return;
    if (snprintf(full, sizeof(full), "%s%s%s", dir, *dir ? (s->dsep == '.' ? "." : "/") : "", name) >= (int)sizeof(full))
        return;
    for (i = s->n; i > 0 && (s->f[i - 1].rank > rank ||          /* in order: rank, then name */
                             (s->f[i - 1].rank == rank && strcasecmp(s->f[i - 1].path, full) > 0)); i--)
        s->f[i] = s->f[i - 1];
    snprintf(s->f[i].path, sizeof(s->f[i].path), "%s", full);
    s->f[i].rank = rank;
    s->n++;
}

/* A file playing: its subtitle files, as VLC and mpv find them: beside it
   named for it (film/mp4: film/srt, film/el/srt ...; Unix names film.srt,
   film.el.srt), and in a Subs or Subtitles directory beside it, or one in
   that named for the film. One named for it is shown (the exact name
   first); others in Subs are only listed in the Subtitles menu. */
static void subs_beside(const char *path)
{
    static const char *const folders[] = { "Subs", "Subtitles", "subs", "subtitles" };
    static SubScan s;
    int riscos = path[0] != '/', before = reelcore_subtitle_track(S.v), first = -1;
    const char *l = leaf(path), *e;
    char dir[512], base[256], sub[600];
    memset(&s, 0, sizeof(s));
    s.xsep = riscos ? '/' : '.';
    s.dsep = riscos ? '.' : '/';
    e = strrchr(l, s.xsep);
    snprintf(dir, sizeof(dir), "%.*s", l > path ? (int)(l - path - 1) : 0, path);
    snprintf(base, sizeof(base), "%.*s", e ? (int)(e - l) : (int)strlen(l), l);
    s.base = base;
    s.rank = -1;
    dir_names(dir, riscos, sub_scan_one, &s);
    for (int i = 0; i < (riscos ? 2 : 4); i++) {   /* (RISC OS's names: any case) */
        snprintf(sub, sizeof(sub), "%s%s%s", dir, *dir ? (riscos ? "." : "/") : "", folders[i]);
        s.rank = 2;                                /* Subs: all, but named for it first */
        dir_names(sub, riscos, sub_scan_one, &s);
        if (strlen(sub) + strlen(base) + 2 < sizeof(sub)) {
            strcat(sub, riscos ? "." : "/");
            strcat(sub, base);
            s.rank = 1;                            /* Subs.film: all are for it */
            dir_names(sub, riscos, sub_scan_one, &s);
        }
    }
    if (!s.n) {
        lg("subtitles: none beside %s (named %s%c..., or in Subs)", l, base, s.xsep);
        return;
    }
    for (int i = 0; i < s.n; i++) {
        int k = reelcore_add_subtitle_file(S.v, s.f[i].path);
        if (k < 0) {
            lg("subtitles: can't read %s", s.f[i].path);
            continue;
        }
        lg("subtitles: %s%s", s.f[i].path, s.f[i].rank < 2 ? "" : " (listed, not shown)");
        if (first < 0 && s.f[i].rank < 2)
            first = k;
    }
    if (first >= 0) {
        reelcore_set_subtitle_track(S.v, first);
        reelcore_show_subtitles(S.v, 1);
        {
            int cs = reelcore_subtitle_charset_used(S.v);
            if (cs >= 0)
                lg("subtitles shown: track %d, read as %s", first + 1, reelcore_charset_name(cs));
        }
    } else
        reelcore_set_subtitle_track(S.v, before);  /* (none named for it: as before) */
}

/* A subtitle file dropped on Reel: shown with what's playing */
static int subs_dropped(const char *path)
{
    char msg[300];
    if (!is_subtitle_name(path))
        return 0;
    if (!S.v) {
        snprintf(msg, sizeof(msg), "%s: play a video first, then drop its subtitles on it.", leaf(path));
        report(msg);
        return 1;
    }
    if (reelcore_add_subtitle_file(S.v, path) < 0) {
        snprintf(msg, sizeof(msg), "%s: can't read subtitles from it.", leaf(path));
        report(msg);
        return 1;
    }
    lg("subtitles dropped: %s", path);
    reelcore_show_subtitles(S.v, 1);
    S.sub_last = reelcore_subtitle_track(S.v);
    subs_changed();
    return 1;
}

static int text_arrived(const char *text);

/* A file dropped, double-clicked or given on the command line: a video,
   or text with web addresses in it (sources.c) */
static void list_arrived(const char *file)
{
    if (reelcore_is_network(file)) {     /* a web address given as the file (*Reel https://...) */
        char msg[300];
        if (text_arrived(file) <= 0) {
            snprintf(msg, sizeof(msg), "%.250s: not a web address Reel can play.", file);
            report(msg);
        }
        return;
    }
    if (subs_dropped(file))
        return;
    list_arrived_list(file);
}

static void list_arrived_list(const char *file)
{
    static source_t found[LIST_MAX];
    int n = sources_from_file(file, found, LIST_MAX);
    char msg[300];
    if (n == 0) {                       /* a video (or an HLS playlist): the file itself */
        source_t one;
        if (hls_needs_address(file))    /* (saved from the web, with relative names) */
            return;
        if (source_simple(&one, file) == 0) {
            list_add(&one, 1);
            source_free(&one);
        }
        return;
    }
    if (n < 0) {
        snprintf(msg, sizeof(msg), n == -2 ? "%s: there's no video, and no web address, in it." :
                 "%s: can't read it.", leaf(file));
        report(msg);
        return;
    }
    lg("%s: %d address%s", file, n, n == 1 ? "" : "es");
    list_add(found, n);
    for (int i = 0; i < n; i++)
        source_free(&found[i]);
}

/* Text given directly (the Open address window): the addresses in it */
static int text_arrived(const char *text)
{
    static source_t found[LIST_MAX];
    int hls, n = sources_parse(text, strlen(text), found, LIST_MAX, &hls);
    if (n <= 0)
        return 0;
    list_add(found, n);
    for (int i = 0; i < n; i++)
        source_free(&found[i]);
    return n;
}

static void title_redraw(void)
{
    _kernel_swi_regs r;
    if (!S.win)
        return;
    r.r[0] = S.win;
    r.r[1] = 0x4B534154;
    r.r[2] = 3;                         /* the title bar */
    swi(Wimp_ForceRedraw, &r);
}

/* ---- opening, in the background ------------------------------------------

   Opened with REELCORE_ASYNC: an address by reelcore's reader thread, and
   a file's decoders set up by a thread of reelcore's (a 4K HEVC file's
   frames take 2-3 s to make), so the desktop keeps going. What was playing
   carries on until it's ready (tick() asks). With nothing playing, the
   window opens to say so: at once for an address, after OPENING_WIN_CS
   for a file (most are ready sooner). */

#define OPENING_WIN_CS 30

static void opened(ReelCore *v, const source_t *src);

static void opening_cancel(void)
{
    if (S.opening) {
        lg("stopped opening %s", S.opening_src.url);
        reelcore_close(S.opening);
        S.opening = NULL;
    }
    source_free(&S.opening_src);
    S.opening_win = S.opening_said = 0;
}

static void opening_window(const char *name)
{
    int vw, vh;
    read_screen();
    if (!S.win && create_window() < 0)
        return;
    snprintf(S.title, sizeof(S.title), "Opening %s...", name);
    snprintf(S.time_text, sizeof(S.time_text), "Opening");
    S.opening_win = 1;
    if (S.fullscreen || mini)
        return;
    vw = S.scr_w / 2;
    if (vw < MIN_W)
        vw = MIN_W;
    vh = vw * 9 / 16 + CH;
    open_window_at((S.scr_w - vw) / 2, (S.scr_h + vh) / 2, vw, vh);
    force_redraw(S.win, 0, -8192, 8192, 0);
    title_redraw();
}

static void play_source(const source_t *src)
{
    ReelCoreSource cs;
    ReelCore *v;
    char name[128];
    int net = reelcore_is_network(src->url) || (src->audio_url && reelcore_is_network(src->audio_url));

    source_name(src, name, sizeof(name));
    lg("open %s%s%s", src->url, src->audio_url ? " with the sound from " : "", src->audio_url ? src->audio_url : "");
    opening_cancel();
    memset(&cs, 0, sizeof(cs));
    cs.url = src->url;
    cs.audio_url = src->audio_url;
    cs.headers = src->headers;
    cs.user_agent = src->user_agent;
    if ((!cs.user_agent || !*cs.user_agent) && getenv(APP "$UserAgent") && *getenv(APP "$UserAgent"))
        cs.user_agent = getenv(APP "$UserAgent");   /* (some sites refuse FFmpeg's own, Lavf/...) */
    cs.title = src->title;
    v = reelcore_open_source(&cs, (S.loop && S.list_n <= 1 ? REELCORE_LOOP : 0) | REELCORE_ASYNC |
                             (getenv(APP "$NoAutoFast") ? REELCORE_NO_AUTOFAST : 0) |
                             (getenv(APP "$NoVideoCore") ? REELCORE_NO_VIDEOCORE : 0) |
                             (getenv(APP "$NoHEVCBlock") ? REELCORE_NO_HEVC_BLOCK : 0) |
                             (IPU_WANTED ? REELCORE_HW_RGB : 0) | (YUV_WANTED ? REELCORE_HW_YUV : 0));
    if (!v) {
        char msg[300];
        snprintf(msg, sizeof(msg), "%s: %s", name, reelcore_last_error());
        report(msg);
        return;
    }
    S.opening = v;
    S.opening_cs = now_cs();
    S.opening_net = net;
    if (source_copy(&S.opening_src, src) != 0) {
        opening_cancel();
        return;
    }
    if (net)
        opening_say();
}

/* "Opening" in the title of what's playing (which carries on), or in a
   window opened to say so */
static void opening_say(void)
{
    char name[128];
    source_name(&S.opening_src, name, sizeof(name));
    S.opening_said = 1;
    if (S.v) {
        snprintf(S.title, sizeof(S.title), "Opening %s...", name);
        title_redraw();
    } else
        opening_window(name);
}

/* Called while something is opening (each null) */
static void opening_tick(void)
{
    ReelCore *v = S.opening;
    int r = reelcore_update(v);
    if (r == REELCORE_OPENING) {
        if (!S.opening_said && now_cs() - S.opening_cs >= OPENING_WIN_CS)
            opening_say();
        if (!S.v) {
            char t[40];
            int s = (now_cs() - S.opening_cs) / 100;
            snprintf(t, sizeof(t), s ? "Opening %d s" : "Opening", s);
            if (S.win && strcmp(t, S.time_text)) {
                snprintf(S.time_text, sizeof(S.time_text), "%s", t);
                icon_refresh(I_TIME);
            }
            S.idle_cs = 1;              /* the reader thread runs while we're paged in */
        }
        return;
    }
    S.opening = NULL;
    if (r == REELCORE_READY) {
        lg("opened in %.1f s", (now_cs() - S.opening_cs) / 100.0);
        opened(v, &S.opening_src);
    } else {
        char name[128], msg[300];
        source_name(&S.opening_src, name, sizeof(name));
        snprintf(msg, sizeof(msg), "%s: %s", name, reelcore_last_error());
        if (S.opening_net && strstr(msg, "nvalid data"))   /* a web page, not a video */
            snprintf(msg, sizeof(msg), "%s: that's a web page, not a video. yt-dlp gives the video's own "
                     "address: see " APP "'s Help.", name);
        lg("couldn't open: %s", msg);
        reelcore_close(v);
        if (S.v) {
            set_title();
            title_redraw();
        }
        report(msg);
        if (!S.v && S.opening_win) {
            source_free(&S.opening_src);
            close_video();
            return;
        }
    }
    source_free(&S.opening_src);
    S.opening_win = S.opening_said = 0;
}

/* v is open (and src is what it is): it replaces what was playing */
static void opened(ReelCore *v, const source_t *src)
{
    int vw, vh, w, h, maxw, maxh, st[9];
    int playing = S.v != NULL, was_open = playing || S.opening_win;   /* (the window: a video's, or "Opening") */

    resume_note();                      /* where the one playing now was */
    if (S.v) {                          /* replace what was playing, keep the window */
        panel_forget_video();
        pic_let_go();
        reelcore_close(S.v);
        S.v = NULL;
    }
    S.v = v;
    S.ended = 0;
    S.ab = 0;
    S.late_base = S.shown_base = 0;
    if (&S.cur != src) {
        source_free(&S.cur);
        source_copy(&S.cur, src);
    }
    source_name(src, S.name, sizeof(S.name));
    source_key(src, S.file, sizeof(S.file));
    options_apply();
    reelcore_set_subtitle_charset(v, S.sub_cs);
    if (src->url && !src->audio_url && !reelcore_is_network(src->url))
        subs_beside(src->url);
    S.sub_last = reelcore_subtitle_track(v) >= 0 ? reelcore_subtitle_track(v) : 0;
    {
        char info[256];
        reelcore_info(v, info, sizeof(info));
        lg("playing: %s; %.1f s", info, reelcore_duration(v));
        S.log_cs = now_cs();
        S.log_nulls = S.log_frames = 0;
    }
    set_title();                        /* (before Media info, which shows it) */
    info_new_file();
    {
        int i = resume_find(S.file);
        if (i >= 0 && resume[i].pos < reelcore_duration(v) && resume_ask(resume[i].pos)) {
            lg("carry on from %.1f s", resume[i].pos);
            reelcore_seek(v, resume[i].pos);
        }
    }
    read_screen();
    if (!S.win && create_window() < 0) {
        report("Can't create the window.");
        return;
    }
    /* size: the video's own (pixels -> OS units; ReelEGL at 180 dpi, twice
       that: the window scale), at most 3/4 of the screen */
    S.wscale = wscale_for(reelcore_width(v), reelcore_height(v));
    w = (reelcore_width(v) * S.wscale) << S.xeig;
    h = (reelcore_height(v) * S.wscale) << S.yeig;
    maxw = S.scr_w * 3 / 4;
    maxh = S.scr_h * 3 / 4 - CH;
    if (w > maxw) { h = (int)((long long)h * maxw / w); w = maxw; }
    if (h > maxh) { w = (int)((long long)w * maxh / h); h = maxh; }
    if (w < MIN_W) w = MIN_W;          /* room for the controls; the picture is letterboxed */
    vw = w;
    vh = h + CH;
    lg("window %dx%d OS units%s", vw, vh, S.fullscreen ? " (staying full screen)" : "");
    if (S.fullscreen) {                 /* stay full screen; the window follows later */
        if (mini) {                     /* (that's the mini player: the normal window's size for later) */
            S.main_st[3] = S.main_st[1] + vw;
            S.main_st[2] = S.main_st[4] - vh;
        }
        pic_make(S.scr_w >> S.xeig, S.scr_h >> S.yeig, 1);
        force_redraw(S.full, 0, -8192, 8192, 0);
        return;
    }
    if (mini) {                         /* stay in the mini player, sized for this video */
        S.main_st[3] = S.main_st[1] + vw;   /* the normal window's size, for later */
        S.main_st[2] = S.main_st[4] - vh;
        mini_show();
        return;
    }
    if (was_open) {
        window_state(S.win, st);        /* keep its position */
        open_window_at(st[1], st[4], vw, vh);
        title_redraw();                 /* the title changed */
    } else
        open_window_at((S.scr_w - vw) / 2, (S.scr_h + vh) / 2, vw, vh);
    force_redraw(S.win, 0, -8192, 8192, 0);
    update_controls(1);
    set_caret(S.win);
    if (S.full_start && !playing)       /* Full screen at start (the icon bar menu) */
        set_fullscreen(1);
}

/* Loop: from now on for a single file (reelcore goes round again itself);
   a playlist goes round at its end (tick) */
static void loop_apply(void)
{
    lg("loop %s", S.loop ? "on" : "off");
    if (S.v)
        reelcore_set_loop(S.v, S.loop && S.list_n <= 1);
}

/* ---- Open address: a window to type or paste an address in ----------------

   A web address, or what yt-dlp printed (several lines: pasted, they're
   played at once). Ctrl-V (or Paste) asks whoever has the clipboard for its
   text: Message_DataRequest; the answer comes as text saved to
   <Wimp$Scrap> (Message_DataSave, DataSaveAck, DataLoad; see message()). */

enum { U_LABEL, U_FIELD, U_PASTE, U_CANCEL, U_PLAY, U_N };
#define URL_W 1200
#define URL_H 216

static char url_title[] = "Open address";
#define URL_LABEL "Web address, or yt-dlp's output (Ctrl-V pastes):"
#define URL_LABEL_HLS "The address this playlist came from (Ctrl-V pastes):"
static char url_label[64] = URL_LABEL;
static char url_paste[] = "Paste", url_cancel[] = "Cancel", url_play_text[] = "Play";

static int url_create(void)
{
    struct {
        box_t vis;
        int sx, sy, behind, flags;
        unsigned char tfg, tbg, wfg, wbg, sofg, sibg, tfocus, xflags;
        box_t ext;
        int tflags, wbutton, sprites;
        short minw, minh;
        ind_t title;
        int nicons;
        icon_t icon[U_N];
    } w;
    _kernel_swi_regs r;
    const int button = IF_TEXT | IF_BORDER | IF_HCENT | IF_VCENT | IF_FILLED | IF_INDIR | IF_CLICK | IF_COL(7, 1);

    memset(&w, 0, sizeof(w));
    w.vis.x1 = URL_W; w.vis.y1 = URL_H;
    w.behind = -1;
    w.flags = (int)0x87000012u;         /* new format, back, close, title, moveable, auto-redraw (the
                                           Wimp draws it: not redraw(), which paints the video) */
    w.tfg = 7; w.tbg = 2; w.wfg = 7; w.wbg = 1; w.sofg = 3; w.sibg = 1; w.tfocus = 12;
    w.ext.x0 = 0; w.ext.y0 = -URL_H; w.ext.x1 = URL_W; w.ext.y1 = 0;
    w.tflags = IF_TEXT | IF_BORDER | IF_HCENT | IF_VCENT | IF_FILLED | IF_INDIR | IF_COL(7, 2);
    w.sprites = 1;
    w.title.text = url_title;
    w.title.valid = (const char *)-1;
    w.title.len = sizeof(url_title);
    w.nicons = U_N;
    icon_def(&w.icon[U_LABEL], IF_TEXT | IF_VCENT | IF_INDIR | IF_COL(7, 1), url_label, (const char *)-1,
             sizeof(url_label));
    w.icon[U_LABEL].x0 = 16; w.icon[U_LABEL].x1 = URL_W - 16;
    w.icon[U_LABEL].y0 = -64; w.icon[U_LABEL].y1 = -16;
    icon_def(&w.icon[U_FIELD], IF_TEXT | IF_BORDER | IF_VCENT | IF_FILLED | IF_INDIR | (15 << 12) | IF_COL(7, 0),
             S.url_text, "Pptr_write", sizeof(S.url_text));
    w.icon[U_FIELD].x0 = 16; w.icon[U_FIELD].x1 = URL_W - 16;
    w.icon[U_FIELD].y0 = -124; w.icon[U_FIELD].y1 = -72;
    icon_def(&w.icon[U_PASTE], button, url_paste, "R5,3", sizeof(url_paste));
    w.icon[U_PASTE].x0 = 16; w.icon[U_PASTE].x1 = 200;
    icon_def(&w.icon[U_CANCEL], button, url_cancel, "R5,3", sizeof(url_cancel));
    w.icon[U_CANCEL].x0 = URL_W - 16 - 200 - 16 - 184; w.icon[U_CANCEL].x1 = URL_W - 16 - 200 - 16;
    icon_def(&w.icon[U_PLAY], button, url_play_text, "R6,3", sizeof(url_play_text));   /* the default */
    w.icon[U_PLAY].x0 = URL_W - 16 - 200; w.icon[U_PLAY].x1 = URL_W - 16;
    for (int i = U_PASTE; i <= U_PLAY; i++) {
        w.icon[i].y0 = -URL_H + 16;
        w.icon[i].y1 = -URL_H + 16 + 64;
    }
    r.r[1] = (intptr_t)&w;
    if (swi(Wimp_CreateWindow, &r))
        return -1;
    S.url_win = r.r[0];
    return 0;
}

static void url_caret(void)
{
    _kernel_swi_regs r;
    r.r[0] = S.url_win;
    r.r[1] = U_FIELD;
    r.r[2] = r.r[3] = 0;
    r.r[4] = -1;                        /* from the index */
    r.r[5] = (int)strlen(S.url_text);
    swi(Wimp_SetCaretPosition, &r);
}

static void url_open(void)
{
    int b[9];
    _kernel_swi_regs r;
    if (!S.url_win && url_create() < 0) {
        report("Can't create the Open address window.");
        return;
    }
    read_screen();
    window_state(S.url_win, b);
    b[3] = (S.scr_w + URL_W) / 2; b[1] = b[3] - URL_W;
    b[4] = (S.scr_h + URL_H) / 2; b[2] = b[4] - URL_H;
    b[5] = b[6] = 0;
    b[7] = -1;                          /* on top */
    r.r[1] = (intptr_t)b;
    swi(Wimp_OpenWindow, &r);
    url_caret();
}

static void url_label_set(const char *text)
{
    _kernel_swi_regs r;
    int b[4] = { S.url_win, U_LABEL, 0, 0 };
    snprintf(url_label, sizeof(url_label), "%s", text);
    if (!S.url_win)
        return;
    r.r[1] = (intptr_t)b;
    swi(Wimp_SetIconState, &r);
}

static void url_close(void)
{
    _kernel_swi_regs r;
    if (S.hls_pending[0]) {             /* (asked for, but not given) */
        S.hls_pending[0] = 0;
        url_label_set(URL_LABEL);
    }
    if (!S.url_win)
        return;
    r.r[1] = (intptr_t)&S.url_win;
    swi(Wimp_CloseWindow, &r);
}

static void url_field_refresh(void)
{
    _kernel_swi_regs r;
    int b[4] = { S.url_win, U_FIELD, 0, 0 };
    r.r[1] = (intptr_t)b;
    swi(Wimp_SetIconState, &r);
}

/* A saved HLS playlist that names its streams relative to where it came
   from: played from a copy with those names made whole against the address
   given (the playlist's own, or its directory), in <Wimp$ScrapDir>.ReelHLS */
static void hls_with_address(void)
{
    char *text = read_text(S.hls_pending), *fixed, addr[URL_TEXT_MAX], name[300];
    const char *scrap = getenv("Wimp$ScrapDir");
    size_t n;
    FILE *f;
    snprintf(addr, sizeof(addr), "%s", S.url_text);
    for (n = strlen(addr); n && (addr[n - 1] == ' ' || addr[n - 1] == '\r' || addr[n - 1] == '\n'); )
        addr[--n] = 0;
    if (!text) {
        report("Can't read the playlist any more.");
        url_close();
        return;
    }
    fixed = sources_hls_rebase(text, addr);
    free(text);
    if (!fixed) {
        report("That isn't a web address: give the one the playlist came from, beginning http:// or https://.");
        return;
    }
    if (!scrap || !*scrap) {
        free(fixed);
        report("<Wimp$ScrapDir> isn't set, so the playlist can't be made whole.");
        url_close();
        return;
    }
    snprintf(name, sizeof(name), "%s.%sHLS", scrap, APP);
    if (!(f = fopen(name, "w")) || fputs(fixed, f) < 0) {
        if (f)
            fclose(f);
        free(fixed);
        report("Can't write the playlist to <Wimp$ScrapDir>.");
        url_close();
        return;
    }
    fclose(f);
    free(fixed);
    lg("HLS playlist %s with names relative to %s: playing %s", S.hls_pending, addr, name);
    {
        source_t one;
        if (source_simple(&one, name) == 0) {
            one.title = strdup(leaf(S.hls_pending));
            one.key = strdup(S.hls_pending);        /* (remembered by the playlist's own name) */
            list_add(&one, 1);
            source_free(&one);
        }
    }
    url_close();
}

/* A file that's an HLS playlist: does it need the address it came from? */
static int hls_needs_address(const char *file)
{
    char *text = read_text(file);
    int rel = text && sources_hls_relative(text);
    free(text);
    if (!rel)
        return 0;
    snprintf(S.hls_pending, sizeof(S.hls_pending), "%s", file);
    lg("%s: an HLS playlist naming its streams relative to where it came from: asking for the address", file);
    url_label_set(URL_LABEL_HLS);
    url_open();
    return 1;
}

/* Play (or Return): what's typed */
static void url_play(void)
{
    if (S.hls_pending[0]) {
        hls_with_address();
        return;
    }
    if (text_arrived(S.url_text) > 0)
        url_close();
    else
        report("That isn't a web address: it should begin http:// or https:// (or give yt-dlp's output).");
}

/* Ctrl-V, or Paste: asks for the clipboard's text */
static void paste_request(void)
{
    int b[12];
    _kernel_swi_regs r;
    b[0] = sizeof(b);
    b[3] = 0;
    b[4] = MSG_DATAREQUEST;
    b[5] = S.url_win;
    b[6] = U_FIELD;
    b[7] = b[8] = 0;
    b[9] = 4;                           /* from the clipboard */
    b[10] = 0xFFF;                      /* text */
    b[11] = -1;
    r.r[0] = 18;                        /* recorded: it comes back if nobody has the clipboard */
    r.r[1] = (intptr_t)b;
    r.r[2] = 0;
    if (!swi(Wimp_SendMessage, &r))
        S.paste_ref = b[2];
}

/* The clipboard's text arrived: one line goes in the field (at the caret);
   several (yt-dlp -g's two addresses, or a playlist) are played at once */
static void paste_text(char *text)
{
    size_t n = strlen(text), len, at;
    int b[6];
    _kernel_swi_regs r;
    while (n && (text[n - 1] == '\n' || text[n - 1] == '\r' || text[n - 1] == ' '))
        text[--n] = 0;
    if (strchr(text, '\n')) {
        if (text_arrived(text) > 0)
            url_close();
        else
            report("There's no web address in what was pasted.");
        return;
    }
    for (char *p = text; *p; p++)       /* control characters can't go in an icon */
        if ((unsigned char)*p < 32)
            *p = ' ';
    len = strlen(S.url_text);
    at = len;
    r.r[1] = (intptr_t)b;
    if (!swi(Wimp_GetCaretPosition, &r) && b[0] == S.url_win && b[1] == U_FIELD && b[5] >= 0 && (size_t)b[5] <= len)
        at = (size_t)b[5];
    if (len + n >= sizeof(S.url_text))
        n = sizeof(S.url_text) - 1 - len;
    memmove(S.url_text + at + n, S.url_text + at, len - at + 1);
    memcpy(S.url_text + at, text, n);
    url_field_refresh();
    r.r[0] = S.url_win;
    r.r[1] = U_FIELD;
    r.r[2] = r.r[3] = 0;
    r.r[4] = -1;
    r.r[5] = (int)(at + n);
    swi(Wimp_SetCaretPosition, &r);
}

/* ---- the media info window ------------------------------------------------ */

#define INFO_ROW      40               /* OS units a line */
#define INFO_TOP      16
#define INFO_LABEL_X  32
#define INFO_VALUE_X  400
#define INFO_W        1800
#define INFO_MAX      64

typedef struct { char heading; char label[64]; char value[168]; } info_row_t;
static info_row_t info_rows[INFO_MAX];
static int info_n, info_stats_at;       /* rows, and the first of the stats */
static ReelCoreStats info_prev;
static int info_prev_cs;
static unsigned info_prev_nulls, info_prev_draw_n, info_prev_slept;
static double info_prev_draw_ms;
static unsigned info_prev_waited, info_prev_replaced;

static info_row_t *info_add(int heading, const char *label, const char *value)
{
    info_row_t *r;
    if (info_n >= INFO_MAX)
        return &info_rows[INFO_MAX - 1];
    r = &info_rows[info_n++];
    r->heading = (char)heading;
    snprintf(r->label, sizeof(r->label), "%s", label);
    snprintf(r->value, sizeof(r->value), "%s", value ? value : "");
    return r;
}

/* hwvideo_frame_show's way (ReelCoreStats.hw_way), for the log */
static const char *hw_way_name(int way)
{
    static const char *const names[] = { "none", "gpu", "ipu2", "cpu" };
    return way >= 0 && way < (int)(sizeof(names) / sizeof(names[0])) ? names[way] : "?";
}

/* Who decodes the video (ReelCoreStats.decoder), and on the ARM with how
   many threads (on the worker cores with MWC: reelcore_use_cores); longer:
   for the stats on the picture. Into a static buffer. */
static const char *decoder_name(const ReelCoreStats *st, int longer)
{
    static char name[96];
    const char *who;
    if (st->decoder == REELCORE_DECODER_VIDEOCORE)
        return longer ? "VideoCore (hardware)" : "VideoCore";
    if (st->decoder == REELCORE_DECODER_IMX6_VPU)
        return longer ? "i.MX6 VPU (hardware)" : "VPU";
    if (st->decoder == REELCORE_DECODER_HEVC_BLOCK)
        return longer ? "HEVC block (hardware)" : "HEVC block";
    if (st->decoder == REELCORE_DECODER_ARM_AFTER)
        who = longer ? "ARM (software: the hardware failed part way)" : "ARM: the hardware failed";
    else
        who = longer ? "ARM (software)" : "ARM";
    if (st->threads <= 1)
        return who;
    snprintf(name, sizeof(name), "%s, %d threads%s", who, st->threads,
             st->cores > 1 ? (longer ? " (MWC: on the worker cores)" : " (MWC)") : "");
    return name;
}

/* The pictures since P put on the screen without the ARM converting them,
   and by what (the ARMX6's IPU2 or GPU, ReelEGL's GPU from the decoder's
   memory); NULL: converted, or sent to the GPU */
static const char *shown_without_arm(const ReelCoreStats *st, const ReelCoreStats *p)
{
#ifdef REEL_EGL
    (void)st; (void)p;
    if (gp.surf != EGL_NO_SURFACE && gp.vid && gp.images) {
        static FFEGLVideoCounts was;
        FFEGLVideoCounts c;
        int more;
        ffegl_video_counts(gp.vid, &c);
        more = c.images + c.presents != was.images + was.presents;
        was = c;
        if (more)
            return "the GPU";
    }
    return NULL;
#else
    if (st->hw_rgb <= p->hw_rgb)
        return NULL;
    return st->hw_way == REELCORE_HW_WAY_GPU ? "the GPU" : st->hw_way == REELCORE_HW_WAY_IPU2 ? "IPU2" : NULL;
#endif
}

static const char *const stat_labels[] = {
    "Position", "Clock", "Pictures shown", "Decoded", "Decoding load", "Frame skipping",
    "Converting", "Deinterlacing", "Drawing", "Waiting", "Sound", "Reading", "Desktop", "Playback"
};
#define N_STATS ((int)(sizeof(stat_labels) / sizeof(stat_labels[0])))

/* The rows: the stats (live, at the top), then the file's details from
   reelcore_media_info. */
static void info_build(void)
{
    static char text[4096];
    char *line, *next;
    info_n = 0;
    info_add(1, "Stats for nerds (each second, while playing)", NULL);
    info_stats_at = info_n;
    for (int i = 0; i < N_STATS; i++)
        info_add(0, stat_labels[i], "...");
    reelcore_media_info(S.v, text, sizeof(text));
    for (line = text; *line; line = next) {
        char *tab, *nl = strchr(line, '\n');
        next = nl ? nl + 1 : line + strlen(line);
        if (nl)
            *nl = 0;
        if (line[0] == '#')
            info_add(1, line + 1, NULL);
        else if ((tab = strchr(line, '\t')) != NULL) {
            *tab = 0;
            info_add(0, line, tab + 1);
        }
    }
}

/* The stats rows from what changed since the last time (about a second). */
static void info_stats(void)
{
    ReelCoreStats st;
    info_row_t *r = &info_rows[info_stats_at];
    char pos[16], dur[16];
    int t = now_cs();
    double dt = (t - info_prev_cs) / 100.0;
    unsigned dec, shown, late, draws;
    double dtime;
    const char *by;

    if (!S.v || info_stats_at + N_STATS > info_n)
        return;
    reelcore_stats(S.v, &st);
    if (dt <= 0)
        dt = 0.01;
    dec = st.decoded - info_prev.decoded;
    shown = st.shown - info_prev.shown;
    late = st.late - info_prev.late;
    dtime = st.decode_time - info_prev.decode_time;
    draws = S.draw_n - info_prev_draw_n;
    by = ov.shown ? NULL : shown_without_arm(&st, &info_prev);

    format_time(pos, sizeof(pos), st.position);
    format_time(dur, sizeof(dur), reelcore_duration(S.v));
    snprintf(r[0].value, sizeof(r[0].value), "%s of %s (%.2f s)%s", pos, dur, st.position,
             st.clock_source == 2 ? ", paused" : S.ended ? ", ended" : "");
    {
        unsigned sn = st.sync_err_n - info_prev.sync_err_n;
        char sync[48] = "";
        if (st.clock_source == 1 && sn)
            snprintf(sync, sizeof(sync), "; steered to within %.1f ms of it",
                     (st.sync_err_sum - info_prev.sync_err_sum) * 1000 / sn);
        snprintf(r[1].value, sizeof(r[1].value), "%.2f s, from the %s; picture %+d ms%s", st.clock,
                 st.clock_source == 1 ? "sound" : st.clock_source == 2 ? "pause position" : "timer",
                 (int)((st.position - st.clock) * 1000), sync);
    }
    {
        unsigned pn = st.pace_n - info_prev.pace_n;
        char pace[48] = "";
        if (pn)
            snprintf(pace, sizeof(pace), "; evenly to %.1f ms", (st.pace_sum - info_prev.pace_sum) * 1000 / pn);
        snprintf(r[2].value, sizeof(r[2].value), "%.1f a second (the video: %.3g); %u late skipped (%u in all)%s",
                 shown / dt, st.fps, late, st.late - S.late_base, pace);
    }
    if (dec && dtime > 0)
        snprintf(r[3].value, sizeof(r[3].value), "%.1f a second, %.1f ms each: %.2fx real time (%s)",
                 dec / dt, dtime * 1000 / dec, st.fps > 0 ? (dec / st.fps) / dtime : 0, decoder_name(&st, 0));
    else
        snprintf(r[3].value, sizeof(r[3].value), "%.1f a second (%s)", dec / dt, decoder_name(&st, 0));
    snprintf(r[4].value, sizeof(r[4].value), "%.0f%% of the time for pictures, %.0f%% for sound",
             dtime * 100 / dt, (st.audio_time - info_prev.audio_time) * 100 / dt);
    snprintf(r[5].value, sizeof(r[5].value), "%s; %u time%s so far%s",
             st.skip_level == 2 ? "keyframes only" : st.skip_level ? "non-reference frames skipped" : "off",
             st.skip_spells, st.skip_spells == 1 ? "" : "s",
             st.auto_fast ? "; deblocking off (decoding too slow)" :
             st.auto_fast_spells ? "; deblocking was off for a while" : "");
    if (dec || shown) {
        unsigned conv = shown ? shown : dec;
        unsigned on_worker = st.hb_worker_converted - info_prev.hb_worker_converted;
        if (ov.shown)
            snprintf(r[6].value, sizeof(r[6].value), "%.1f ms a picture: copied as YV12 %dx%d; the display "
                     "scales it and makes it RGB", (st.convert_time - info_prev.convert_time) * 1000 / conv,
                     st.convert_w, st.convert_h);
        else if (by)
            snprintf(r[6].value, sizeof(r[6].value), "%.1f ms a picture, by %s from the decoder's memory (nothing on the ARM)",
                     (st.convert_time - info_prev.convert_time) * 1000 / conv, by);
#ifdef REEL_EGL
        else if (gp.surf != EGL_NO_SURFACE)
            snprintf(r[6].value, sizeof(r[6].value), "%.1f ms a picture: sent to the GPU, which scales it and makes it RGB",
                     (st.convert_time - info_prev.convert_time) * 1000 / conv);
#endif
        else
            snprintf(r[6].value, sizeof(r[6].value), "%.1f ms a picture, to %dx%d (%sswscale%s)",
                     (st.convert_time - info_prev.convert_time) * 1000 / conv, st.convert_w, st.convert_h,
                     st.halvings == 1 ? "halved, then " : st.halvings == 2 ? "halved twice, then " :
                     st.halvings > 2 ? "halved 3 times, then " : "",
                     st.convert_threads > 1 ? ", threads on the worker cores" : "");
        unsigned here = st.hb_conv_busy + st.hb_conv_idle - info_prev.hb_conv_busy - info_prev.hb_conv_idle;
        if (on_worker || (st.cores > 1 && here))   /* (the HEVC block's: on the worker cores, or on this one) */
            snprintf(r[6].value + strlen(r[6].value), sizeof(r[6].value) - strlen(r[6].value),
                     "; HEVC block: %u on workers, %u here (%u it busy)",
                     on_worker, here, st.hb_conv_busy - info_prev.hb_conv_busy);
    }
    {
        unsigned dn = st.deinterlaced - info_prev.deinterlaced;
        double dtm = st.deinterlace_time - info_prev.deinterlace_time;
        if (st.deinterlace == REELCORE_DEINT_OFF)
            snprintf(r[7].value, sizeof(r[7].value), "off; %u of %u pictures interlaced", st.interlaced, st.decoded);
        else if (st.deinterlace == REELCORE_DEINT_AUTO && !st.interlaced)
            snprintf(r[7].value, sizeof(r[7].value), "Auto: not needed (no interlaced pictures)");
        else
            snprintf(r[7].value, sizeof(r[7].value), "%s: yadif%s, %.1f ms a picture; %u of %u pictures interlaced",
                     st.deinterlace == REELCORE_DEINT_ON ? "On" : "Auto",
                     st.deinterlace_threads > 1 ? " (threads on the worker cores)" : "", dn ? dtm * 1000 / dn : 0.0,
                     st.interlaced, st.decoded);
    }
    if (draws && ov.shown)
        snprintf(r[8].value, sizeof(r[8].value), "%.1f ms a picture (hardware overlay, %s, %d buffers); %u waited, %u replaced",
                 (S.draw_ms - info_prev_draw_ms) / draws, ov.type == 1 ? "Basic" : "Z-Order", ov.banks,
                 S.ov_waited - info_prev_waited, S.ov_replaced - info_prev_replaced);
    else if (draws) {
        const char *why = ov_off_reason();      /* why not through an overlay */
        if (!why)
            why = !ov_available() ? "no VideoOverlay module" : ov.failed ? "the overlay wasn't possible" :
                  ov.id ? "overlay hidden: something is over the picture" : NULL;
        snprintf(r[8].value, sizeof(r[8].value), "%.1f ms a picture (%s%s%s)",
                 (S.draw_ms - info_prev_draw_ms) / draws,
#ifdef REEL_EGL
                 gp.surf != EGL_NO_SURFACE ? (gp.presented ? "OpenGL ES 2, shown by the GPU" : "OpenGL ES 2") :
                 S.fullscreen ? (!S.vsync ? "EGL screen surface, direct" : "EGL screen surface, vsync")
                              : "EGL work area surface, with converting"
#else
                 by ? "straight to the screen, with converting" : "OS_SpriteOp, with converting"
#endif
                 , why ? "; " : "", why ? why : "");
    }
    snprintf(r[9].value, sizeof(r[9].value), "%d pictures, %d packets (%u KB)",
             st.pictures_waiting, st.packets_waiting, st.packet_bytes >> 10);
    if (st.sound == 0)
        snprintf(r[10].value, sizeof(r[10].value), "none");
    else if (st.sound_stalled)
        snprintf(r[10].value, sizeof(r[10].value), "stalled: the device isn't playing");
    else if (st.sound == 1)
        snprintf(r[10].value, sizeof(r[10].value), "SharedSoundBuffer: %.2f s queued, %.1f MB played",
                 st.sound_queued, st.sound_played / 1048576.0);
    else
        snprintf(r[10].value, sizeof(r[10].value), "SDL: %.2f s queued", st.sound_queued);
    {
        ReelCoreNet ns;
        int n = snprintf(r[11].value, sizeof(r[11].value), "%.2f Mbit/s (%.1f MB so far)",
                         (st.bytes_read - info_prev.bytes_read) * 8 / dt / 1e6, st.bytes_read / 1048576.0);
        if (reelcore_net(S.v, &ns) && n > 0 && n < (int)sizeof(r[11].value))
            snprintf(r[11].value + n, sizeof(r[11].value) - n, "; from the network, %.1f s (%u KB) read ahead%s%s%s",
                     ns.ahead, ns.bytes_ahead >> 10, ns.buffering ? ", waiting for more" : "",
                     ns.ended ? ", all read" : "", ns.error[0] ? ", stopped: " : "");
        if (ns.error[0] && n > 0) {
            size_t m = strlen(r[11].value);
            snprintf(r[11].value + m, sizeof(r[11].value) - m, "%s", ns.error);
        }
    }
    snprintf(r[12].value, sizeof(r[12].value), "%.0f null events a second, %s %.0f%% of the time; screen %dx%d, %d bpp, %s%s",
             (S.st_nulls - info_prev_nulls) / dt, S.nosleep ? "no sleeping (Reel$NoSleep):" : "asleep",
             (S.slept_cs - info_prev_slept) / dt, S.scr_w >> S.xeig, S.scr_h >> S.yeig, 1 << S.log2bpp,
             S.trgb ? "TRGB" : "TBGR", S.fullscreen ? "; full screen" : "");

    {
        char ab[48] = "", pa[16], pb[16];
        if (S.ab) {
            format_time(pa, sizeof(pa), S.ab_a);
            format_time(pb, sizeof(pb), S.ab_b);
            snprintf(ab, sizeof(ab), S.ab == 2 ? "; A-B %s to %s" : "; A at %s", pa, pb);
        }
        snprintf(r[13].value, sizeof(r[13].value), "%s speed, picture %s%s; volume %.0f%%; sound track %d of %d; "
                 "playlist %d of %d%s%s",
                 speed_names[S.speed_i], pic_names[S.pic_mode], st.fast == REELCORE_FAST_ON ? ", fast decode" :
                 st.fast == REELCORE_FAST_LIGHT ? ", light fast decode (mini player)" : "", S.vol * 100,
                 st.audio_track + 1, st.audio_tracks, S.list_n ? S.list_i + 1 : 0, S.list_n, ab,
                 S.vsync ? "; vsync" : "");
    }
    info_prev = st;
    info_prev_cs = t;
    info_prev_nulls = S.st_nulls;
    info_prev_draw_n = S.draw_n;
    info_prev_draw_ms = S.draw_ms;
    info_prev_slept = S.slept_cs;
    info_prev_waited = S.ov_waited;
    info_prev_replaced = S.ov_replaced;
}

static void text_colour(unsigned fg)
{
    _kernel_swi_regs r;
    r.r[0] = 0;
    r.r[1] = (int)fg;                   /* &BBGGRR00 */
    r.r[2] = (int)0xDDDDDD00u;          /* the window's grey (Wimp colour 1) */
    swi(Wimp_TextOp, &r);
}

static void text_plot(const char *t, int x, int y)
{
    _kernel_swi_regs r;
    r.r[0] = 2;
    r.r[1] = (intptr_t)t;
    r.r[2] = -1;
    r.r[3] = -1;
    r.r[4] = x;
    r.r[5] = y;
    swi(Wimp_TextOp, &r);
}

/* Draws the rows in each rectangle; CLEAR fills the background first (for
   Wimp_UpdateWindow, which doesn't). */
static void info_draw(int *b, int more, int clear)
{
    _kernel_swi_regs r;
    while (more) {
        int ox = b[1] - b[5], oy = b[4] - b[6];      /* screen position of the work area origin */
        if (clear) {
            r.r[0] = 1;
            swi(Wimp_SetColour, &r);
            r.r[0] = 4; r.r[1] = b[7]; r.r[2] = b[8];
            swi(OS_Plot, &r);
            r.r[0] = 96 + 5; r.r[1] = b[9] - 1; r.r[2] = b[10] - 1;
            swi(OS_Plot, &r);
        }
        for (int i = 0; i < info_n; i++) {
            int top = oy - INFO_TOP - i * INFO_ROW, bottom = top - INFO_ROW;
            const info_row_t *row = &info_rows[i];
            if (bottom > b[10] || top < b[8])
                continue;
            if (row->heading) {
                text_colour(0xA0300000u);               /* dark blue */
                text_plot(row->label, ox + 16, bottom + 12);
            } else {
                text_colour(0x55555500u);               /* dark grey */
                text_plot(row->label, ox + INFO_LABEL_X, bottom + 12);
                text_colour(0);
                text_plot(row->value, ox + INFO_VALUE_X, bottom + 12);
            }
        }
        r.r[1] = (intptr_t)b;
        if (swi(Wimp_GetRectangle, &r))
            break;
        more = r.r[0];
    }
}

static int info_height(void) { return INFO_TOP * 2 + info_n * INFO_ROW; }

static void info_redraw(int *block)
{
    _kernel_swi_regs r;
    r.r[1] = (intptr_t)block;
    if (swi(Wimp_RedrawWindow, &r))
        return;
    info_draw(block, r.r[0], 0);
}

/* Redraws just the stats (every second). */
static void info_update(void)
{
    int b[11];
    _kernel_swi_regs r;
    if (!S.info_open)
        return;
    b[0] = S.info;
    b[1] = 0;
    b[2] = -(INFO_TOP + (info_stats_at + N_STATS) * INFO_ROW);
    b[3] = INFO_W * 2;
    b[4] = -(INFO_TOP + info_stats_at * INFO_ROW);
    r.r[1] = (intptr_t)b;
    if (swi(Wimp_UpdateWindow, &r))
        return;
    info_draw(b, r.r[0], 1);
}

static int info_create(void)
{
    struct {
        box_t vis;
        int sx, sy, behind, flags;
        unsigned char tfg, tbg, wfg, wbg, sofg, sibg, tfocus, xflags;
        box_t ext;
        int tflags, wbutton, sprites;
        short minw, minh;
        ind_t title;
        int nicons;
    } w;
    _kernel_swi_regs r;

    memset(&w, 0, sizeof(w));
    w.vis.x1 = INFO_W; w.vis.y1 = 600;
    w.behind = -1;
    w.flags = (int)0xBF000002u;         /* new format, back, close, title, toggle, v scroll, adjust size, moveable */
    w.tfg = 7; w.tbg = 2; w.wfg = 7; w.wbg = 1; w.sofg = 3; w.sibg = 1; w.tfocus = 12;
    w.ext.x0 = 0; w.ext.y0 = -info_height(); w.ext.x1 = INFO_W * 2; w.ext.y1 = 0;
    w.tflags = IF_TEXT | IF_BORDER | IF_HCENT | IF_VCENT | IF_FILLED | IF_INDIR | IF_COL(7, 2);
    w.wbutton = 0;                      /* clicks ignored */
    w.sprites = 1;
    w.minw = 400; w.minh = 200;
    w.title.text = S.info_title;
    w.title.valid = (const char *)-1;
    w.title.len = sizeof(S.info_title);
    r.r[1] = (intptr_t)&w;
    if (swi(Wimp_CreateWindow, &r))
        return -1;
    S.info = r.r[0];
    return 0;
}

/* Where Media info goes when it opens: beside the player (right, then
   left), else below or above it, so it doesn't cover the picture (a
   hardware overlay is hidden while anything does, and the picture drawn
   the slow way). Fills the visible area b[1..4]; 0 if there's no room
   anywhere (then it goes where it always did). Gaps allow for the
   windows' title bars (44), scroll bars (44) and borders. */
#define INFO_MIN_W 1000
#define INFO_MIN_H 240
static int info_beside(int *b, int h)
{
    int p[9], top, x0, x1, y0, y1;
    if (S.fullscreen || !S.win)
        return 0;
    window_state(S.win, p);
    if (!(p[8] & (1 << 16)))
        return 0;
    top = S.scr_h - 160;                                    /* as high as before: all of it shows */
    y0 = top - h < 92 ? 92 : top - h;                       /* above its own scroll bar */
    if (top - y0 >= INFO_MIN_H) {
        x0 = p[3] + 64;                                     /* on the right */
        x1 = x0 + INFO_W < S.scr_w - 44 ? x0 + INFO_W : S.scr_w - 44;
        if (x1 - x0 < INFO_MIN_W) {
            x1 = p[1] - 64 - 44;                            /* on the left */
            x0 = x1 - INFO_W > 0 ? x1 - INFO_W : 0;
        }
        if (x1 - x0 >= INFO_MIN_W) {
            b[1] = x0; b[2] = y0; b[3] = x1; b[4] = top;
            return 1;
        }
    }
    x0 = p[1];
    x1 = x0 + INFO_W < S.scr_w - 44 ? x0 + INFO_W : S.scr_w - 44;
    if (x1 - x0 < INFO_MIN_W)
        return 0;
    y1 = p[2] - 64 - 44;                                    /* below */
    y0 = y1 - h > 92 ? y1 - h : 92;
    if (y1 - y0 < INFO_MIN_H) {
        y0 = p[4] + 44 + 64 + 44;                           /* above */
        y1 = y0 + h < S.scr_h - 44 ? y0 + h : S.scr_h - 44;
    }
    if (y1 - y0 < INFO_MIN_H)
        return 0;
    b[1] = x0; b[2] = y0; b[3] = x1; b[4] = y1;
    return 1;
}

static void info_open(void)
{
    int b[9], h;               /* 9: GetWindowState fills the flags word too */
    _kernel_swi_regs r;
    if (!S.v)
        return;
    if (!S.info) {
        snprintf(S.info_title, sizeof(S.info_title), "Media info: %s", S.title);
        info_build();
        if (info_create() < 0)
            return;
    }
    info_stats();
    h = info_height();
    if (h > S.scr_h * 3 / 4)
        h = S.scr_h * 3 / 4;
    b[0] = S.info;
    if (S.info_open) {                  /* already open: bring it to the front */
        window_state(S.info, b);
        b[7] = -1;
    } else if (info_beside(b, h)) {
        b[5] = 0; b[6] = 0; b[7] = -1;
    } else {
        b[1] = S.scr_w - INFO_W - 96;
        if (b[1] < 0) b[1] = 0;
        b[3] = b[1] + INFO_W;
        b[4] = S.scr_h - 160;
        b[2] = b[4] - h;
        b[5] = 0; b[6] = 0; b[7] = -1;
    }
    r.r[1] = (intptr_t)b;
    swi(Wimp_OpenWindow, &r);
    S.info_open = 1;
    lg("media info window open");
}

static void info_close(void)
{
    _kernel_swi_regs r;
    if (!S.info)
        return;
    r.r[1] = (intptr_t)&S.info;
    swi(Wimp_CloseWindow, &r);
    swi(Wimp_DeleteWindow, &r);         /* made again for the next file */
    S.info = 0;
    S.info_open = 0;
}

/* A new file: fresh rows (and the window again, if it was open). */
static void info_new_file(void)
{
    int was_open = S.info_open;
    reelcore_stats(S.v, &info_prev);
    info_prev_cs = now_cs();
    info_prev_nulls = S.st_nulls;
    info_prev_draw_n = S.draw_n;
    info_prev_draw_ms = S.draw_ms;
    info_prev_slept = S.slept_cs;
    info_prev_waited = S.ov_waited;
    info_prev_replaced = S.ov_replaced;
    info_close();
    if (was_open)
        info_open();
}

static void info_toggle(void)
{
    if (S.info_open)
        info_close();
    else if (S.v)
        info_open();
}

/* ---- Stats for nerds on the picture (as YouTube's) -------------------------------
   Drawn into the picture by reelcore (reelcore_set_panel), not in a window
   over it: the Pi's hardware overlay sits on top of everything on the
   screen, so only what's in the picture itself can be seen over it. Made
   again once a second (the graphs get a sample a second, the last 60). */

#define PANEL_N 60
static struct {
    int on;
    float speed[PANEL_N], act[PANEL_N], buf[PANEL_N];
    int n;                              /* samples so far (up to PANEL_N) */
    double max_speed, max_act, max_buf;
    ReelCoreStats prev;
    int prev_cs;
    unsigned prev_draw_n;
    double prev_draw_ms;
    const ReelCore *media_of;
    char media[4096];                   /* reelcore_media_info of that video */
} P;
#ifdef REEL_TEST
static ReelCorePanel *panel_last;       /* what was last made */
#endif

/* The video closed: the next one's details and graphs are read afresh
   (a new ReelCore can come at the same address, and was taken for this one) */
static void panel_forget_video(void)
{
    P.media_of = NULL;
}

/* A value from reelcore_media_info: label in section ("Video", "Audio", "File") */
static const char *panel_media(const char *section, const char *label, char *out, int size)
{
    const char *l = P.media;
    int in = 0, n = (int)strlen(label);
    out[0] = 0;
    while (*l) {
        const char *e = strchr(l, '\n');
        int len = e ? (int)(e - l) : (int)strlen(l);
        if (l[0] == '#')
            in = len - 1 == (int)strlen(section) && !strncmp(l + 1, section, len - 1);
        else if (in && len > n && !strncmp(l, label, n) && l[n] == '\t') {
            snprintf(out, size, "%.*s", len - n - 1, l + n + 1);
            break;
        }
        l = e ? e + 1 : l + len;
    }
    return out;
}

/* Media info's long names made short: a codec's short name is in its last
   brackets ("H.264 / AVC / ... (h264)" -> "h264"); a container's long name
   comes before them ("QuickTime / MOV (mov,mp4,...)" -> "QuickTime / MOV"). */
static char *panel_short(char *t, int codec)
{
    char *o = strrchr(t, '(');
    size_t n = strlen(t);
    if (!o || n < 2 || t[n - 1] != ')')
        return t;
    if (codec) {
        t[n - 1] = 0;
        return o + 1;
    }
    while (o > t && o[-1] == ' ')
        o--;
    *o = 0;
    return t;
}

static void panel_push(float *a, double v)
{
    if (P.n == PANEL_N)
        memmove(a, a + 1, (PANEL_N - 1) * sizeof(*a));
    a[P.n < PANEL_N ? P.n : PANEL_N - 1] = (float)v;
}

/* Scaled to the graph's own largest sample (a little headroom) */
static void panel_scale(float *out, const float *a, int n, double *max)
{
    double m = 0;
    for (int i = 0; i < n; i++)
        if (a[i] > m) m = a[i];
    *max = m > 0 ? m * 1.1 : 1;
    for (int i = 0; i < PANEL_N; i++)       /* oldest first, empty (0) before the first */
        out[i] = i < PANEL_N - n ? 0 : (float)(a[i - (PANEL_N - n)] / *max);
}

static void panel_update(int sample)
{
    static char val[REELCORE_PANEL_ROWS][160];
    static float g_speed[PANEL_N], g_act[PANEL_N], g_buf[PANEL_N];
    static ReelCorePanel pp;            /* (static: reel_test reads the rows) */
    ReelCoreStats st;
    ReelCoreNet ns;
    char a[96], b[96], c[96], d[96];
    int t = now_cs(), fw = 0, fh = 0, i = 0, net;
    double dt = (t - P.prev_cs) / 100.0, rate, got, ahead;
    unsigned dec, draws;
    box_t pic;
    time_t now;
    if (!P.on || !S.v)
        return;
    if (P.media_of != S.v) {                    /* a new video: its details, and the graphs again */
        reelcore_media_info(S.v, P.media, sizeof(P.media));
        P.media_of = S.v;
        P.n = 0;
        reelcore_stats(S.v, &P.prev);
        P.prev_cs = t;
        dt = 0;
    }
    reelcore_stats(S.v, &st);
    net = reelcore_net(S.v, &ns);
    if (st.bytes_read < P.prev.bytes_read || st.decoded < P.prev.decoded)
        P.prev = st;                            /* seeked in a new file: start the differences again */
    got = (double)(st.bytes_read - P.prev.bytes_read);
    rate = dt > 0 ? got * 8 / dt / 1000 : 0;    /* kbit/s */
    ahead = net ? ns.ahead : st.sound_queued;
    if (sample && dt > 0.5) {
        panel_push(P.speed, rate);
        panel_push(P.act, got / 1024);
        panel_push(P.buf, ahead);
        if (P.n < PANEL_N) P.n++;
    }
    panel_scale(g_speed, P.speed, P.n, &P.max_speed);
    panel_scale(g_act, P.act, P.n, &P.max_act);
    panel_scale(g_buf, P.buf, P.n, &P.max_buf);
    memset(&pp, 0, sizeof(pp));
    reelcore_frame_size(S.v, &fw, &fh);
    pic = ov_pic_box(S.fullscreen ? S.full : S.win);

    panel_media("File", "Container", a, sizeof(a));
    snprintf(val[i], sizeof(val[i]), "%.50s / %.30s", S.title, a[0] ? panel_short(a, 0) : "?");
    pp.label[i] = "Video / Source"; pp.value[i] = val[i]; i++;

    snprintf(val[i], sizeof(val[i]), "%dx%d / %u dropped of %u", (pic.x1 - pic.x0) >> S.xeig, (pic.y1 - pic.y0) >> S.yeig,
             st.late - S.late_base, (st.shown - S.shown_base) + (st.late - S.late_base));
    pp.label[i] = "Viewport / Frames"; pp.value[i] = val[i]; i++;

    snprintf(val[i], sizeof(val[i]), "%dx%d@%.3g / %s", fw, fh, st.fps,
             ov.shown ? "hardware overlay" :
#ifdef REEL_EGL
             gp.surf != EGL_NO_SURFACE ? "GPU (OpenGL ES 2)" : "EGL surface"
#else
             "sprite"
#endif
             );
    pp.label[i] = "Current Res / Drawn"; pp.value[i] = val[i]; i++;

    snprintf(val[i], sizeof(val[i]), "%d%%%s", (int)(S.vol * 100 + 0.5), st.speed != 1 ? "" : "");
    if (st.speed != 1)
        snprintf(val[i] + strlen(val[i]), sizeof(val[i]) - strlen(val[i]), " / speed %.2fx", st.speed);
    pp.label[i] = "Volume"; pp.value[i] = val[i]; i++;

    panel_media("Video", "Codec", a, sizeof(a));
    panel_media("Video", "Profile", b, sizeof(b));
    panel_media("Audio", "Codec", c, sizeof(c));
    panel_media("Audio", "Profile", d, sizeof(d));
    snprintf(val[i], sizeof(val[i]), "%.30s%s%.20s%s / %.30s%s%.20s%s", a[0] ? panel_short(a, 1) : "none",
             b[0] ? " (" : "", b, b[0] ? ")" : "", c[0] ? panel_short(c, 1) : "none", d[0] ? " (" : "", d, d[0] ? ")" : "");
    pp.label[i] = "Codecs"; pp.value[i] = val[i]; i++;

    snprintf(val[i], sizeof(val[i]), "%s", decoder_name(&st, 1));
    pp.label[i] = "Decoder"; pp.value[i] = val[i]; i++;

    panel_media("Video", "Colours", a, sizeof(a));
    snprintf(val[i], sizeof(val[i]), "%.100s", a[0] ? a : "?");
    pp.label[i] = "Color"; pp.value[i] = val[i]; i++;

    if (net) {                                  /* a web address: the network rows, as YouTube's */
        snprintf(val[i], sizeof(val[i]), "%.0f Kbps", rate);
        pp.label[i] = "Connection Speed"; pp.value[i] = val[i];
        pp.graph[i] = g_speed; pp.graph_rgb[i] = 0x1E88E5; i++;

        snprintf(val[i], sizeof(val[i]), "%.0f KB", got / 1024);
        pp.label[i] = "Network Activity"; pp.value[i] = val[i];
        pp.graph[i] = g_act; pp.graph_rgb[i] = 0x26A69A; i++;

        snprintf(val[i], sizeof(val[i]), "%.2f s", ahead);
        pp.label[i] = "Buffer Health"; pp.value[i] = val[i];
        pp.graph[i] = g_buf; pp.graph_rgb[i] = 0xFFB300; i++;
    } else {                                    /* a file: what's being read, and what's ready */
        snprintf(val[i], sizeof(val[i]), "%.2f Mbit/s from the file", rate / 1000);
        pp.label[i] = "Reading"; pp.value[i] = val[i]; i++;

        snprintf(val[i], sizeof(val[i]), "%d pictures decoded ahead, %.2f s of sound",
                 st.pictures_waiting, st.sound_queued);
        pp.label[i] = "Ready"; pp.value[i] = val[i]; i++;
    }

    dec = st.decoded - P.prev.decoded;
    draws = S.draw_n - P.prev_draw_n;
    snprintf(val[i], sizeof(val[i]), "decode %.1f ms, draw %.1f ms, %.0f%% busy, sync %+d ms",
             dec ? (st.decode_time - P.prev.decode_time) * 1000 / dec : 0.0,
             draws ? (S.draw_ms - P.prev_draw_ms) / draws : 0.0,
             dt > 0 ? (st.decode_time - P.prev.decode_time) * 100 / dt : 0.0, (int)((st.position - st.clock) * 1000));
    pp.label[i] = "Timing"; pp.value[i] = val[i]; i++;

    if (st.auto_fast || st.skip_level) {       /* what's being left out to keep up */
        snprintf(val[i], sizeof(val[i]), "%s%s%s", st.auto_fast ? "no deblocking" : "",
                 st.auto_fast && st.skip_level ? ", " : "",
                 st.skip_level == 2 ? "keyframes only" : st.skip_level ? "non-reference frames skipped" : "");
        pp.label[i] = "Keeping Up"; pp.value[i] = val[i]; i++;
    }

    now = time(NULL);
    strftime(val[i], sizeof(val[i]), "%a %b %d %Y %H:%M:%S", localtime(&now));
    pp.label[i] = "Date"; pp.value[i] = val[i]; i++;

    pp.rows = i;
    pp.graph_n = PANEL_N;
    pp.yuv_scale = (ov.shown && ov.placed[1] > 0 && fw > 0 ? (double)fw / ov.placed[1] : 1) * text_scale();
    reelcore_set_panel(S.v, &pp);
#ifdef REEL_TEST
    panel_last = &pp;
#endif
    if (sample && dt > 0.5) {
        P.prev = st;
        P.prev_cs = t;
        P.prev_draw_n = S.draw_n;
        P.prev_draw_ms = S.draw_ms;
    }
}

#ifdef REEL_TEST
static int panel_rows_made(void) { return panel_last ? panel_last->rows : 0; }
static const char *panel_row_label(int i) { return panel_last->label[i]; }
static const char *panel_row_value(int i) { return panel_last->value[i]; }
#endif

/* Shown or hidden: the picture drawn again if nothing new is coming */
static void panel_toggle(void)
{
    int w = S.fullscreen ? S.full : S.win;
    if (!S.v)
        return;
    P.on = !P.on;
    lg("stats panel %s", P.on ? "on" : "off");
    if (P.on) {
        P.media_of = NULL;
        panel_update(0);
    } else
        reelcore_set_panel(S.v, NULL);
    if ((reelcore_paused(S.v) || S.ended || !ov.shown) && w) {
        box_t pic = ov_pic_box(w);
        pic_refresh();
        force_redraw(w, pic.x0, pic.y0, pic.x1, pic.y1);
    }
}

/* ---- subtitles, chapters and frame steps ------------------------------------- */

/* Paused (no null events): after a seek or step, the picture there, now */
static void paused_redraw(void);

#define PAUSED_WAIT_CS     2000         /* back to a key frame and on: at most 20 s */
#define PAUSED_WAIT_NET_CS 300          /* ... from the network: 3 s (then it's shown on Play, as it comes) */
static void paused_show(void)
{
    int t0 = now_cs(), glass = 0, most = S.cur.url && reelcore_is_network(S.cur.url) ? PAUSED_WAIT_NET_CS : PAUSED_WAIT_CS;
    _kernel_swi_regs r;
    if (!S.v || !reelcore_paused(S.v))
        return;
    while (now_cs() - t0 < most) {
        int ret = reelcore_update(S.v);
        if (ret == REELCORE_NEW_FRAME || ret == REELCORE_END || ret < 0)
            break;
        if (!glass && now_cs() - t0 > 30) {
            swi(Hourglass_On, &r);      /* a long way from a key frame */
            glass = 1;
        }
    }
    if (glass)
        swi(Hourglass_Off, &r);
    paused_redraw();
}

/* Paused: the picture reelcore has now, drawn */
static void paused_redraw(void)
{
    int w = S.fullscreen ? S.full : S.win;
    if (w) {
        box_t pic = ov_pic_box(w);
        ov_hide();
        pic_refresh();
        force_redraw(w, pic.x0, pic.y0, pic.x1, pic.y1);
    }
    update_controls(1);
    if (S.info_open) {
        info_stats();
        info_update();
    }
}

/* Subtitles on or off, or another track: paused, the picture is drawn
   again (playing, the next picture has them) */
static void subs_changed(void)
{
    int w = S.fullscreen ? S.full : S.win;
    if (!S.v)
        return;
    if ((reelcore_paused(S.v) || S.ended) && w) {
        box_t pic = ov_pic_box(w);
        pic_refresh();
        force_redraw(w, pic.x0, pic.y0, pic.x1, pic.y1);
    }
}

static void subs_set(int track)
{
    int was_paused;
    if (!S.v || track >= reelcore_subtitle_tracks(S.v))
        return;
    was_paused = reelcore_paused(S.v);
    if (reelcore_set_subtitle_track(S.v, track) < 0) {
        report("Can't show those subtitles.");
        return;
    }
    if (track >= 0) {
        S.sub_last = track;
        reelcore_show_subtitles(S.v, 1);
    }
    lg("subtitles: %s", track < 0 ? "off" : "on");
    if (was_paused)
        paused_show();                  /* (a track in the file is read again from here) */
    subs_changed();
}

/* The Subtitles menu's Character set: for files that aren't UTF-8; the
   one shown is read again in it */
static void subs_charset(int cs)
{
    S.sub_cs = cs;
    choices_save();
    lg("subtitle character set: %s", reelcore_charset_name(cs));
    if (!S.v)
        return;
    if (reelcore_set_subtitle_charset(S.v, cs) < 0) {
        report("Can't read the subtitles again.");
        return;
    }
    if (reelcore_subtitle_charset_used(S.v) >= 0)
        lg("subtitles read as %s", reelcore_charset_name(reelcore_subtitle_charset_used(S.v)));
    subs_changed();
}

/* V: subtitles hidden, or shown again (the track stays chosen, as mpv's V) */
static void subs_toggle(void)
{
    if (!S.v || !reelcore_subtitle_tracks(S.v))
        return;
    if (reelcore_subtitle_track(S.v) < 0) {
        reelcore_show_subtitles(S.v, 1);
        subs_set(S.sub_last);
        return;
    }
    reelcore_show_subtitles(S.v, !reelcore_subtitles_shown(S.v));
    lg("subtitles %s", reelcore_subtitles_shown(S.v) ? "shown" : "hidden");
    subs_changed();
}

/* J: the next subtitle track (then none) */
static void subs_next(void)
{
    int n = S.v ? reelcore_subtitle_tracks(S.v) : 0, t;
    if (!n)
        return;
    t = reelcore_subtitle_track(S.v) + 1;
    subs_set(t >= n ? -1 : t);
}

/* Page Up / Page Down: the next chapter, or the start of this one (the one
   before, when within 2 s of its start), as mpv */
static void chapter_go(int dir)
{
    int n = S.v ? reelcore_chapters(S.v) : 0, c;
    double pos;
    if (!n)
        return;
    pos = reelcore_position(S.v);
    c = reelcore_chapter_at(S.v, pos);
    if (dir > 0)
        c++;
    else if (c >= 0 && pos - reelcore_chapter_start(S.v, c) < 2)
        c--;
    if (c >= n)
        return;
    if (c < 0)
        c = 0;
    chapter_seek(c);
}

static void chapter_seek(int c)
{
    double p = reelcore_chapter_start(S.v, c);
    if (p < 0)
        return;
    S.ended = 0;
    lg("chapter %d at %.2f", c + 1, p);
    reelcore_seek(S.v, p);
    if (reelcore_paused(S.v))
        paused_show();
    update_controls(1);
}

/* . and ,: a picture forward or back, paused (a step pauses first) */
static void frame_step(int dir)
{
    if (!S.v)
        return;
    if (!reelcore_paused(S.v)) {
        toggle_pause();                 /* (pausing shows where it stopped) */
        if (dir > 0)
            return;
    }
    if (dir > 0) {
        if (reelcore_step(S.v) == REELCORE_NEW_FRAME)
            paused_redraw();
    } else {
        int r = reelcore_step_back(S.v);
        if (r == REELCORE_NEW_FRAME)
            paused_redraw();            /* kept from the last step back: at once */
        else if (r == 0)
            paused_show();              /* decoded from the key frame before */
    }
}

/* ---- menus -------------------------------------------------------------------- */

/* Menu items have indirected text, so they can be long (file names) */
#define MENU_MAX 100
typedef struct { int flags, sub, iflags; char *text; const char *valid; int len; } item_t;
typedef struct {
    char title[12];
    unsigned char tfg, tbg, wfg, wbg;
    int width, height, gap;
    item_t item[MENU_MAX];
} menu_t;
static menu_t menu, m_pic, m_speed, m_track, m_list, m_deint, m_size, m_subs, m_chap, m_types, m_cs;
static char menu_text[10][MENU_MAX][72];
static int chap_first, list_first;      /* the first chapter, and file, in their menus (menu_first) */
static int subs_cs_item = -1;           /* the Subtitles menu's Character set */
static int menu_is_bar;                 /* the open menu: 1 icon bar, 0 window */
static int menu_x, menu_y;

/* The window menu */
enum { WM_INFO, WM_STATS, WM_FULL, WM_MINI, WM_ONTOP, WM_SIZE, WM_PIC, WM_DEINT, WM_SPEED, WM_TRACK, WM_SUBS, WM_CHAP, WM_LIST, WM_AB, WM_LOOP, WM_FAST, WM_VSYNC, WM_HWACCEL,
#ifdef REEL_EGL
       WM_GPU,
#endif
       WM_CLOSE, WM_N };

static void menu_start(menu_t *m, const char *title)
{
    memset(m, 0, sizeof(*m));
    snprintf(m->title, sizeof(m->title), "%s", title);
    m->tfg = 7; m->tbg = 2; m->wfg = 7; m->wbg = 0;
    m->width = 12 * 16 + 32;
    m->height = 44;
}

/* Adds an item; sub: a submenu (NULL = none); shaded: can't be chosen */
static void menu_add(menu_t *m, int which, int *n, const char *text, int tick, const menu_t *sub, int shaded)
{
    item_t *it = &m->item[*n];
    char *t = menu_text[which][*n];
    int w;
    snprintf(t, sizeof(menu_text[0][0]), "%s", text);
    it->flags = tick ? 1 : 0;
    it->sub = sub ? (int)(intptr_t)sub : -1;
    it->iflags = 0x07000021 | IF_INDIR | (shaded ? 1 << 22 : 0);
    it->text = t;
    it->valid = (const char *)-1;
    it->len = (int)strlen(t) + 1;
    w = (int)strlen(t) * 16 + 48;
    if (w > m->width)
        m->width = w;
    (*n)++;
}

/* n things for a menu with room for ROOM: the first shown, the current one
   among them */
static int menu_first(int n, int cur, int room)
{
    int first = cur - room / 2;
    if (first > n - room)
        first = n - room;
    return first < 0 ? 0 : first;
}

static void menu_end(menu_t *m, int n)
{
    if (n > 0)
        m->item[n - 1].flags |= 0x80;
}

/* ---- file types a double-click opens with Reel ----------------------------- */

/* The video files a double-click in the Filer can open with Reel: the
   filetypes MimeMap gives these extensions (types it doesn't know are left
   out), and Data files named like a video. File types on the icon bar menu
   says which (the ticks) and when, as Iris does for PDFs (Chris on the
   ROOL forum):
     Never           Reel claims no double-click;
     While running   it claims a ticked type's double-click while it's
                     running (Message_DataOpen), and sets no Run aliases;
     Always          also when it isn't: a ticked type's
                     Alias$@RunType_XXX is Reel, set now and at every
                     start-up by Choices:Reel.Types, an Obey file !Boot
                     runs.
   0.1.22 claimed every video type while running, ticked or not. The
   choice and the ticks are kept in Choices:Reel.Choices. */

static void ftypes_find(void)
{
    ftype_n = 0;
    for (unsigned i = 0; i < sizeof(ftype_exts) / sizeof(ftype_exts[0]) && ftype_n < FTYPES_MAX; i++) {
        _kernel_swi_regs r;
        int t, k;
        r.r[0] = 3;                     /* from an extension */
        r.r[1] = (intptr_t)ftype_exts[i];
        r.r[2] = 0;                     /* to a filetype */
        if (swi(MimeMap_Translate, &r))
            continue;
        t = r.r[3];
        if (t < 0 || t >= 0xFFD)        /* (not known: data, text) */
            continue;
        for (k = 0; k < ftype_n && ftype[k].type != t; k++)
            ;
        if (k < ftype_n)
            continue;                   /* (m4v as mp4, say) */
        ftype[ftype_n].type = t;
        snprintf(ftype[ftype_n].ext, sizeof(ftype[0].ext), "%s", ftype_exts[i]);
        r.r[0] = 18;                    /* OS_FSControl 18: the type's name */
        r.r[2] = t;
        if (!swi(0x29, &r) && (r.r[2] || r.r[3])) {
            char nm[9];
            int n = 8;
            memcpy(nm, &r.r[2], 4);
            memcpy(nm + 4, &r.r[3], 4);
            while (n > 0 && (nm[n - 1] == ' ' || nm[n - 1] == 0))
                n--;
            nm[n] = 0;
            snprintf(ftype[ftype_n].name, sizeof(ftype[0].name), "%s", nm);
        } else
            snprintf(ftype[ftype_n].name, sizeof(ftype[0].name), "&%03X", t);
        ftype_n++;
    }
}

static void ftype_var(char *buf, size_t n, int type)
{
    snprintf(buf, n, "Alias$@RunType_%03X", type);
}

/* Does the alias's value name our directory, and not one that starts the
   same ("...!Reel" and "...!ReelEGL" side by side): the name must end there */
static int ftype_names_dir(const char *val, const char *dir)
{
    size_t n = strlen(dir);
    for (const char *p = strstr(val, dir); p; p = strstr(p + 1, dir))
        if (!p[n] || p[n] == '.' || p[n] == ' ' || p[n] == '/')
            return 1;
    return 0;
}

/* Does a double-click of this type start Reel? (its RunType is ours) */
static int ftype_ours(int type)
{
    char name[40], val[300];
    const char *dir = getenv(APP "$Dir");
    _kernel_swi_regs r;
    ftype_var(name, sizeof(name), type);
    r.r[0] = (intptr_t)name;
    r.r[1] = (intptr_t)val;
    r.r[2] = sizeof(val) - 1;
    r.r[3] = 0;
    r.r[4] = 0;
    if (swi(0x23, &r) || !dir || !*dir)  /* OS_ReadVarVal */
        return 0;
    val[r.r[2] >= 0 && r.r[2] < (int)sizeof(val) ? r.r[2] : 0] = 0;
    return ftype_names_dir(val, dir);
}

/* The ticked types, for the next start-up (an Obey file !Boot runs) */
static void ftypes_save(void)
{
    FILE *f = choices_open("Types", 1);
    if (!f)
        return;
    fprintf(f, "| %s: the file types a double-click opens with %s (the icon bar menu's\n"
               "| File types). Run by !Boot.\n", APP, APP);
    for (int i = 0; i < ftype_n; i++)
        if (ftype_ours(ftype[i].type))
            fprintf(f, "Set Alias$@RunType_%03X /<%s$Dir> %%%%*0\n", ftype[i].type, APP);
    if (ftype_ours(0xFFD))              /* Data, by the name's extension (RunData) */
        fprintf(f, "If \"<Alias$@RunType_FFD>\"<>\"\" Then Set Alias$%sOldRunData <Alias$@RunType_FFD>\n"
                   "Set Alias$@RunType_FFD Obey <%s$Dir>.RunData %%%%*0\n", APP, APP);
    fclose(f);
}

static int var_read(const char *name, char *val, int n)
{
    _kernel_swi_regs r;
    r.r[0] = (intptr_t)name; r.r[1] = (intptr_t)val; r.r[2] = n - 1; r.r[3] = 0; r.r[4] = 0;
    if (swi(0x23, &r) || r.r[2] < 0 || r.r[2] >= n)
        return -1;
    val[r.r[2]] = 0;
    return 0;
}

static void var_set(const char *name, const char *val)   /* NULL: delete it */
{
    _kernel_swi_regs r;
    r.r[0] = (intptr_t)name; r.r[1] = (intptr_t)(val ? val : ""); r.r[2] = val ? (int)strlen(val) : -1;
    r.r[3] = 0; r.r[4] = 4;             /* a literal string */
    swi(0x24, &r);
}

/* Data files by their names' extensions: Alias$@RunType_FFD is RunData (an
   Obey file in the app), which runs Reel for film/mp4 and the like and
   passes anything else to what ran Data files before (kept in
   Alias$<APP>OldRunData). */
static void data_set(int on)
{
    char val[300], old[300];
    const char *dir = getenv(APP "$Dir");
    if (!dir || !*dir || on == ftype_ours(0xFFD))
        return;
    if (!on) {
        if (var_read("Alias$" APP "OldRunData", old, sizeof(old)) == 0 && old[0]) {
            var_set("Alias$@RunType_FFD", old);
            var_set("Alias$" APP "OldRunData", NULL);
        } else
            var_set("Alias$@RunType_FFD", NULL);
        lg("Data files by extension: no longer run %s", APP);
    } else {
        if (var_read("Alias$@RunType_FFD", old, sizeof(old)) == 0 && old[0])
            var_set("Alias$" APP "OldRunData", old);        /* what ran them before */
        snprintf(val, sizeof(val), "Obey %s.RunData %%*0", dir);
        var_set("Alias$@RunType_FFD", val);
        lg("Data files by extension: run %s (film/mp4 and the like)", APP);
    }
}

/* The Run aliases as the choice says: Reel's for the ticked types when
   Always, none of Reel's otherwise (another program's are left alone);
   then the Types file for !Boot */
static void ftypes_apply(void)
{
    const char *dir = getenv(APP "$Dir");
    if (!dir || !*dir)
        return;
    for (int i = 0; i < ftype_n; i++) {
        char name[40], val[300];
        int want = open_mode == OPEN_ALWAYS && ftype_on[i];
        if (want == ftype_ours(ftype[i].type))
            continue;
        ftype_var(name, sizeof(name), ftype[i].type);
        if (want) {
            snprintf(val, sizeof(val), "/%s %%*0", dir);
            var_set(name, val);
        } else
            var_set(name, NULL);
        lg("file type %s (&%03X): %s %s", ftype[i].name, ftype[i].type, want ? "runs" : "no longer runs", APP);
    }
    data_set(open_mode == OPEN_ALWAYS && open_data);
    ftypes_save();
}

static int ftype_index(int type)
{
    for (int i = 0; i < ftype_n; i++)
        if (ftype[i].type == type)
            return i;
    return -1;
}

/* At start-up: the types, and the choice. With none saved yet (before
   0.1.23), types whose Run alias is already Reel's mean Always with those
   ticked (what 0.1.22's ticks did); otherwise While running, all ticked. */
static void ftypes_setup(void)
{
    ftypes_find();
    if (saved_mode < 0) {
        int any = ftype_ours(0xFFD);
        for (int i = 0; i < ftype_n; i++)
            any |= ftype_ours(ftype[i].type);
        open_mode = any ? OPEN_ALWAYS : OPEN_RUNNING;
        for (int i = 0; i < ftype_n; i++)
            ftype_on[i] = any ? ftype_ours(ftype[i].type) : 1;
        open_data = any ? ftype_ours(0xFFD) : 1;
    } else {
        open_mode = saved_mode;
        for (int i = 0; i < ftype_n; i++)
            ftype_on[i] = saved_ntypes < 0;
        for (int k = 0; k < saved_ntypes; k++) {
            int i = ftype_index(saved_types[k]);
            if (i >= 0)
                ftype_on[i] = 1;
        }
        open_data = saved_data < 0 ? 1 : saved_data;
    }
    ftypes_apply();
}

/* File types > item i: the three choices, then the types, then Data */
static void ftype_select(int i)
{
    if (i >= 0 && i < 3) {
        open_mode = i;
        lg("double-clicks: %s", open_names[i]);
    } else if (i - 3 >= 0 && i - 3 < ftype_n)
        ftype_on[i - 3] = !ftype_on[i - 3];
    else if (i - 3 == ftype_n)
        open_data = !open_data;
    else
        return;
    ftypes_apply();
    choices_save();
}

static int name_is_video(const char *path);

/* Does Reel take this double-click? (Message_DataOpen) */
static int open_claims(int type, const char *path)
{
    int i;
    if (open_mode == OPEN_NEVER)
        return 0;
    if (type == 0xFFD)
        return open_data && name_is_video(path);
    return (i = ftype_index(type)) >= 0 && ftype_on[i];
}

static void menu_open(int bar, int x, int y)
{
    _kernel_swi_regs r;
    int n = 0;
    char t[80];
    menu_start(&menu, APP);
    if (bar) {
        menu_add(&menu, 0, &n, "Info", 0, NULL, 0);
        menu.item[0].sub = S.proginfo;  /* the About this program window (-1: none) */
        menu_add(&menu, 0, &n, "Open address...", 0, NULL, 0);
        {
            int k = 0;
            if (ftype_n < 0)
                ftypes_setup();
            menu_start(&m_types, "File types");
            menu_add(&m_types, 1, &k, "Never", open_mode == OPEN_NEVER, NULL, 0);
            menu_add(&m_types, 1, &k, "While " APP " is running", open_mode == OPEN_RUNNING, NULL, 0);
            menu_add(&m_types, 1, &k, "Always, even when not running", open_mode == OPEN_ALWAYS, NULL, 0);
            m_types.item[k - 1].flags |= 2;             /* a dotted line, then the types */
            for (int i = 0; i < ftype_n; i++) {
                char t[40];
                snprintf(t, sizeof(t), "%s (%s)", ftype[i].name, ftype[i].ext);
                menu_add(&m_types, 1, &k, t, ftype_on[i], NULL, open_mode == OPEN_NEVER);
            }
            menu_add(&m_types, 1, &k, "Data, by name (film/mp4...)", open_data, NULL, open_mode == OPEN_NEVER);
            menu_end(&m_types, k);
            menu_add(&menu, 0, &n, "File types", 0, &m_types, 0);
        }
        menu_add(&menu, 0, &n, "Loop", S.loop, NULL, 0);
        menu_add(&menu, 0, &n, "Full screen at start", S.full_start, NULL, 0);
        menu_add(&menu, 0, &n, "Log", 0, NULL, 0);
        menu_add(&menu, 0, &n, "Quit", 0, NULL, 0);
        y = 96 + n * 44;
        x -= 64;
    } else {
        int k = 0, tracks = S.v ? reelcore_audio_tracks(S.v) : 0;
        menu_start(&m_size, "Window size");
        k = 0;
        for (int i = 0; i < N_SIZE; i++)
            menu_add(&m_size, 6, &k, size_names[i], 0, NULL, 0);
        menu_end(&m_size, k);
        menu_start(&m_pic, "Picture");
        k = 0;
        for (int i = 0; i < N_PIC; i++)
            menu_add(&m_pic, 1, &k, pic_names[i], S.pic_mode == i, NULL, 0);
        menu_end(&m_pic, k);
        menu_start(&m_deint, "Deinterlace");
        k = 0;
        for (int i = 0; i < 3; i++)
            menu_add(&m_deint, 5, &k, deint_names[i], S.deint_i == i, NULL, 0);
        menu_end(&m_deint, k);
        menu_start(&m_speed, "Speed");
        k = 0;
        for (int i = 0; i < N_SPEED; i++)
            menu_add(&m_speed, 2, &k, speed_names[i], S.speed_i == i, NULL, 0);
        menu_end(&m_speed, k);
        menu_start(&m_track, "Sound track");
        k = 0;
        for (int i = 0; i < tracks && i < MENU_MAX; i++) {
            char name[64];
            reelcore_audio_track_name(S.v, i, name, sizeof(name));
            snprintf(t, sizeof(t), "%d: %s", i + 1, name);
            menu_add(&m_track, 3, &k, t, reelcore_audio_track(S.v) == i, NULL, 0);
        }
        menu_end(&m_track, k);
        menu_start(&m_cs, "Character set");
        k = 0;
        for (int i = 0; i < REELCORE_CS_N; i++) {
            int used = S.v ? reelcore_subtitle_charset_used(S.v) : -1;
            if (i == REELCORE_CS_AUTO && S.sub_cs == REELCORE_CS_AUTO && used >= 0)
                snprintf(t, sizeof(t), "Automatic: %s", reelcore_charset_name(used));
            else
                snprintf(t, sizeof(t), "%s", reelcore_charset_name(i));
            menu_add(&m_cs, 9, &k, t, S.sub_cs == i, NULL, 0);
        }
        m_cs.item[0].flags |= 2;                    /* a dotted line after Automatic */
        menu_end(&m_cs, k);
        menu_start(&m_subs, "Subtitles");
        k = 0;
        {
            int st = S.v ? reelcore_subtitle_tracks(S.v) : 0;
            menu_add(&m_subs, 7, &k, "None", !S.v || !reelcore_subtitles_shown(S.v), NULL, 0);
            for (int i = 0; i < st && k < MENU_MAX - 1; i++) {
                char name[64];
                reelcore_subtitle_track_name(S.v, i, name, sizeof(name));
                snprintf(t, sizeof(t), "%d: %s", i + 1, name);
                menu_add(&m_subs, 7, &k, t, reelcore_subtitles_shown(S.v) && reelcore_subtitle_track(S.v) == i, NULL, 0);
            }
        }
        m_subs.item[k - 1].flags |= 2;              /* a dotted line, then the character set */
        subs_cs_item = k;
        menu_add(&m_subs, 7, &k, "Character set", 0, &m_cs, 0);
        menu_end(&m_subs, k);
        menu_start(&m_chap, "Chapters");
        k = 0;
        {
            int nc = S.v ? reelcore_chapters(S.v) : 0, cur = nc ? reelcore_chapter_at(S.v, reelcore_position(S.v)) : -1;
            chap_first = menu_first(nc, cur, MENU_MAX);
            for (int i = chap_first; i < nc && k < MENU_MAX; i++) {
                char name[48], tm[16];
                reelcore_chapter_title(S.v, i, name, sizeof(name));
                format_time(tm, sizeof(tm), reelcore_chapter_start(S.v, i));
                snprintf(t, sizeof(t), "%s  %s", tm, name);
                menu_add(&m_chap, 8, &k, t, cur == i, NULL, 0);
            }
        }
        menu_end(&m_chap, k);
        menu_start(&m_list, "Playlist");
        k = 0;
        list_first = menu_first(S.list_n, S.list_i, MENU_MAX - 1);
        for (int i = list_first; i < S.list_n && k < MENU_MAX - 1; i++)
        {
            char name[128];
            source_name(&S.list[i], name, sizeof(name));
            menu_add(&m_list, 4, &k, name, S.list_i == i, NULL, 0);
        }
        if (k)
            m_list.item[k - 1].flags |= 2;          /* a dotted line before Clear */
        menu_add(&m_list, 4, &k, "Clear the rest", 0, NULL, S.list_n <= 1);
        menu_end(&m_list, k);

        menu_add(&menu, 0, &n, "Media info", S.info_open, NULL, 0);
        menu_add(&menu, 0, &n, "Stats on the picture", P.on, NULL, !S.v);
        menu_add(&menu, 0, &n, "Full screen", S.fullscreen, NULL, 0);
        menu_add(&menu, 0, &n, "Mini player", mini, NULL, !S.v);
        menu_add(&menu, 0, &n, "Keep on top", S.ontop, NULL, 0);
        menu_add(&menu, 0, &n, "Window size", 0, mini ? NULL : &m_size, mini);   /* the mini player: its grip */
        menu_add(&menu, 0, &n, "Picture", 0, &m_pic, 0);
        snprintf(t, sizeof(t), "Deinterlace (%s)", deint_names[S.deint_i]);
        menu_add(&menu, 0, &n, t, 0, &m_deint, 0);
        snprintf(t, sizeof(t), "Speed (%s)", speed_names[S.speed_i]);
        menu_add(&menu, 0, &n, t, 0, &m_speed, 0);
        menu_add(&menu, 0, &n, "Sound track", 0, tracks > 1 ? &m_track : NULL, tracks < 2);
        {
            int st = S.v ? reelcore_subtitle_tracks(S.v) : 0, nc = S.v ? reelcore_chapters(S.v) : 0;
            snprintf(t, sizeof(t), "Subtitles (%d)", st);
            menu_add(&menu, 0, &n, st ? t : "Subtitles", 0, S.v ? &m_subs : NULL, !S.v);
            snprintf(t, sizeof(t), "Chapters (%d)", nc);
            menu_add(&menu, 0, &n, nc ? t : "Chapters", 0, nc ? &m_chap : NULL, !nc);
        }
        snprintf(t, sizeof(t), "Playlist (%d)", S.list_n);
        menu_add(&menu, 0, &n, t, 0, &m_list, 0);
        menu_add(&menu, 0, &n, S.ab == 0 ? "A-B repeat: set A" : S.ab == 1 ? "A-B repeat: set B" : "A-B repeat: off",
                 S.ab == 2, NULL, !S.v);
        menu_add(&menu, 0, &n, "Loop", S.loop, NULL, 0);
        menu_add(&menu, 0, &n, "Fast decode", S.fast, NULL, 0);
        menu_add(&menu, 0, &n, "Vsync (full screen)", S.vsync, NULL, 0);
        /* shaded when there's no VideoOverlay module to use */
        menu_add(&menu, 0, &n, ov.shown ? "Hardware acceleration (in use)" : "Hardware acceleration",
                 S.hw_accel, NULL, !ov_available());
#ifdef REEL_EGL
        /* shaded when riscos-mesa has no GPU through RISC3D */
        menu_add(&menu, 0, &n, gp.presented ? "GPU presentation (in use)" : "GPU presentation", gp.want, NULL,
                 !gp_available());
#endif
        menu_add(&menu, 0, &n, "Close", 0, NULL, 0);
        menu.item[WM_ONTOP].flags |= 2;             /* dotted lines between the groups */
        menu.item[WM_LIST].flags |= 2;
#ifdef REEL_EGL
        menu.item[WM_GPU].flags |= 2;
#else
        menu.item[WM_HWACCEL].flags |= 2;
#endif
        x -= 64;
    }
    menu_end(&menu, n);
    menu_is_bar = bar;
    menu_x = x; menu_y = y;
    r.r[1] = (intptr_t)&menu;
    r.r[2] = x;
    r.r[3] = y;
    swi(Wimp_CreateMenu, &r);
}

/* ---- the options ------------------------------------------------------------- */

static void set_volume(double vol)
{
    S.vol = vol < 0 ? 0 : vol > 1 ? 1 : vol;
    if (S.v)
        reelcore_set_volume(S.v, S.vol * S.vol);    /* the bar is roughly how loud it sounds */
    lg("volume %.0f%%", S.vol * 100);
    choices_save();
    if (S.win && !S.fullscreen)
        layout(S.vis_w, S.vis_h), force_redraw(S.win, 0, -S.vis_h, S.vis_w, -S.vis_h + CH);
}

/* + and -: the volume a step up or down, shown on the picture for a
   moment (full screen hides the volume bar; André Timmermans asked) */
static void volume_key(double step)
{
    static char val[16];
    int w = S.fullscreen ? S.full : S.win;
    set_volume(S.vol + step);
    if (!S.v)
        return;
    if (P.on)
        panel_update(0);                /* (the stats show the volume) */
    else {
        static ReelCorePanel pp;        /* (static: reel_test reads it) */
        memset(&pp, 0, sizeof(pp));
        snprintf(val, sizeof(val), "%.0f%%", S.vol * 100);
        pp.rows = 1;
        pp.label[0] = "Volume";
        pp.value[0] = val;
        {
            int fw = 0, fh = 0;             /* (as panel_update: the overlay's scaling undone) */
            reelcore_frame_size(S.v, &fw, &fh);
            pp.yuv_scale = (ov.shown && ov.placed[1] > 0 && fw > 0 ? (double)fw / ov.placed[1] : 1) * text_scale();
        }
        reelcore_set_panel(S.v, &pp);
        S.vol_osd_cs = now_cs() | 1;
#ifdef REEL_TEST
        panel_last = &pp;
#endif
    }
    if ((reelcore_paused(S.v) || S.ended || !ov.shown) && w) {
        box_t pic = ov_pic_box(w);
        pic_refresh();
        force_redraw(w, pic.x0, pic.y0, pic.x1, pic.y1);
    }
}

/* the volume shown by volume_key: gone after 1.5 s */
static void volume_osd_tick(void)
{
    int w = S.fullscreen ? S.full : S.win;
    if (!S.vol_osd_cs || now_cs() - S.vol_osd_cs < 150)
        return;
    S.vol_osd_cs = 0;
    if (P.on || !S.v)
        return;
    reelcore_set_panel(S.v, NULL);
    if ((reelcore_paused(S.v) || S.ended || !ov.shown) && w) {
        box_t pic = ov_pic_box(w);
        pic_refresh();
        force_redraw(w, pic.x0, pic.y0, pic.x1, pic.y1);
    }
}

static void set_pic_mode(int mode)
{
    S.pic_mode = mode;
    lg("picture: %s", pic_names[mode]);
#ifdef REEL_EGL
    if (!S.fullscreen && S.surf != EGL_NO_SURFACE)
        pic_remake();                   /* (a render-size surface: its size depends on how the picture is placed) */
#endif
    pic_refresh();
    force_redraw(S.fullscreen ? S.full : S.win, 0, -8192, 8192, 0);
}

static void set_speed_i(int i)
{
    S.speed_i = i;
    if (S.v)
        reelcore_set_speed(S.v, speeds[i]);
    lg("speed %s", speed_names[i]);
    update_controls(1);
}

/* Deinterlace: Auto, On, Off (remembered) */
static void set_deint_i(int i)
{
    S.deint_i = i;
    if (S.v)
        reelcore_set_deinterlace(S.v, deint_modes[i]);
    lg("deinterlace %s", deint_names[i]);
    choices_save();
}

/* Fast decode (the window menu) skips the deblocking filter on every
   picture. The mini player, with it off, skips it only on the pictures no
   other is predicted from (REELCORE_FAST_LIGHT): about 15% less decoding
   for typical H.264, invisible at that size, and nothing carries over
   when the window goes back to normal. */
static void apply_fast(void)
{
    int mode = S.fast ? REELCORE_FAST_ON : mini ? REELCORE_FAST_LIGHT : REELCORE_FAST_OFF;
    if (S.v && reelcore_fast(S.v) != mode) {
        reelcore_set_fast(S.v, mode);
        lg("decoding: %s", mode == REELCORE_FAST_ON ? "fast (no deblocking)" :
                           mode == REELCORE_FAST_LIGHT ? "light fast (the mini player)" : "normal");
    }
}

static void set_fast(int on)
{
    S.fast = on;
    apply_fast();
}

/* A-B repeat: the first press marks A, the second B (and repeats), the
   third turns it off */
static void ab_press(void)
{
    if (!S.v)
        return;
    if (S.ab == 0) {
        S.ab_a = reelcore_position(S.v);
        S.ab = 1;
        lg("A-B repeat: A at %.2f", S.ab_a);
    } else if (S.ab == 1) {
        S.ab_b = reelcore_position(S.v);
        if (S.ab_b <= S.ab_a + 0.2) {       /* B before A: start again from here */
            S.ab_a = S.ab_b;
            return;
        }
        S.ab = 2;
        lg("A-B repeat: B at %.2f, repeating", S.ab_b);
    } else {
        S.ab = 0;
        lg("A-B repeat off");
    }
    update_controls(1);
}

static void set_vsync(int on)
{
    S.vsync = on;
    lg("vsync %s", on ? "on" : "off");
#ifdef REEL_EGL
    if (S.fullscreen) {                     /* make the screen surface again */
        surf_free();
        pic_make(S.scr_w >> S.xeig, S.scr_h >> S.yeig, 1);
        pic_refresh();
    }
#endif
}

/* ---- the mini player ------------------------------------------------------------ */

/* The top of the icon bar, OS units (the icon bar is window -2) */
static int iconbar_top(void)
{
    int b[9];
    _kernel_swi_regs r;
    b[0] = -2;
    r.r[1] = (intptr_t)b;
    if (!swi(Wimp_GetWindowState, &r) && b[4] > 0 && b[4] < 512)
        return b[4];
    return 134;                         /* the usual height */
}

/* Window size (the window menu): the picture at half, the same or double
   the video's size in screen pixels, or as big as fits above the icon bar;
   never narrower than the controls need (the picture is then letterboxed).
   The window keeps its top left corner, moved in if it would go off the
   screen. The grip (bottom right) resizes it freely. */
static void set_size(int k)
{
    int st[9], vw, vh, pw, ph, x0, y1, top, ibar;
    double f;
    if (!S.v || mini || S.fullscreen)
        return;
    read_screen();
    ibar = iconbar_top();
    top = S.scr_h - 44;                 /* below the title bar */
    S.wscale = wscale_for(reelcore_width(S.v), reelcore_height(S.v));   /* (Actual size: as the desktop's dpi) */
    pw = (reelcore_width(S.v) * S.wscale) << S.xeig;
    ph = (reelcore_height(S.v) * S.wscale) << S.yeig;
    if (pw <= 0 || ph <= 0)
        return;
    f = k == SIZE_HALF ? 0.5 : k == SIZE_DOUBLE ? 2 : 1;
    if (k == SIZE_SCREEN || pw * f > S.scr_w - 16 || ph * f + CH > top - ibar - 16) {
        double fw = (S.scr_w - 16) / (double)pw, fh = (top - ibar - 16 - CH) / (double)ph;
        double fit = fw < fh ? fw : fh;
        if (k == SIZE_SCREEN || fit < f)
            f = fit;                    /* as big as fits (Double on a big video: this too) */
    }
    vw = (int)(pw * f);
    vh = (int)(ph * f);
    vw -= vw % (1 << S.xeig);
    vh -= vh % (1 << S.yeig);
    if (vw < MIN_W) vw = MIN_W;
    vh += CH;
    window_state(S.win, st);
    x0 = st[1];
    y1 = st[4];
    if (x0 + vw > S.scr_w) x0 = S.scr_w - vw;
    if (x0 < 0) x0 = 0;
    if (y1 > top) y1 = top;
    if (y1 - vh < ibar) y1 = ibar + vh;
    lg("window size: %s, %dx%d OS units", size_names[k], vw, vh);
    open_window_at(x0, y1, vw, vh);
    pic_refresh();
    force_redraw(S.win, 0, -8192, 8192, 0);
    update_controls(1);
}

/* The mini player's picture height for a width: the video's shape */
static int mini_pic_h(int vw)
{
    int ph = S.v && reelcore_width(S.v) > 0 ? (int)((long long)vw * reelcore_height(S.v) / reelcore_width(S.v))
                                            : vw * 9 / 16;
    int most = S.scr_h - CH - 160;
    if (ph < vw / 4) ph = vw / 4;       /* very wide, or tall: the picture is letterboxed */
    if (ph > vw * 3 / 4) ph = vw * 3 / 4;
    if (ph > most) ph = most;
    return ph - ph % (1 << S.yeig);
}

/* Opens (or moves and resizes) the mini player for the current video: the width it
   was last given (at first 320 pixels on most screens), as tall as the video's shape needs, in the
   bottom right just above the icon bar, or where it was dragged to. */
static void mini_show(void)
{
    int vw = S.mini_w, ph, vh, x1, y0;
    read_screen();
    if (vw > S.scr_w) vw = S.scr_w;
    ph = mini_pic_h(vw);
    vh = ph + CH;
    x1 = S.scr_w - S.mini_right;
    y0 = S.mini_bottom >= 0 ? S.mini_bottom : iconbar_top() + MINI_LIFT;
    if (x1 > S.scr_w) x1 = S.scr_w;     /* on the screen, even after a mode change */
    if (x1 < vw) x1 = vw;
    if (y0 + vh > S.scr_h) y0 = S.scr_h - vh;
    if (y0 < 0) y0 = 0;
    lg("mini player %dx%d OS units at %d,%d", vw, vh, x1 - vw, y0);
    open_window_at(x1 - vw, y0 + vh, vw, vh);
    pic_refresh();
    force_redraw(S.win, 0, -8192, 8192, 0);
    update_controls(1);
}

/* Switches between the normal window and the mini player */
static void set_mini(int on)
{
    _kernel_swi_regs r;
    if (on == mini || !S.v || !S.win)
        return;
    if (S.fullscreen)
        set_fullscreen(0);
    lg("mini player %s", on ? "on" : "off");
    pic_free();                         /* the EGL surface belongs to the window it was made for */
    if (on) {
        if (!S.mini_win && create_mini_window() < 0) {
            report("Can't create the mini player.");
            return;
        }
        window_state(S.main_win, S.main_st);    /* to come back to */
        r.r[1] = (intptr_t)&S.main_win;
        swi(Wimp_CloseWindow, &r);
        mini = 1;
        S.win = S.mini_win;
        apply_fast();
        S.ontop_cs = now_cs();
        mini_show();
    } else {
        r.r[1] = (intptr_t)&S.mini_win;
        swi(Wimp_CloseWindow, &r);
        mini = 0;
        S.win = S.main_win;
        apply_fast();
        open_window_at(S.main_st[1], S.main_st[4], S.main_st[3] - S.main_st[1], S.main_st[4] - S.main_st[2]);
        pic_refresh();
        force_redraw(S.win, 0, -8192, 8192, 0);
        update_controls(1);
    }
    choices_save();                     /* (where the mini player was) */
    set_caret(S.win);
}

/* Keep on top: while playing, about once a second, the mini player comes
   back to the front if another window has been opened over it. It never
   takes the caret. */
static void mini_keep_on_top(int t)
{
    int st[9];
    _kernel_swi_regs r;
    if (!mini || !S.ontop || S.fullscreen || t - S.ontop_cs < 100)
        return;
    S.ontop_cs = t;
    window_state(S.win, st);
    if (st[7] == -1)                    /* already at the front */
        return;
    st[7] = -1;
    r.r[1] = (intptr_t)st;
    swi(Wimp_OpenWindow, &r);
}

static void quit(void)
{
    _kernel_swi_regs r;
    ptr_show();
    close_video();
    lg("quit");
    machine_restore();
    r.r[0] = S.task;
    swi(Wimp_CloseDown, &r);
    exit(0);
}

static void menu_select(const int *sel)
{
    int b[5];
    _kernel_swi_regs r;
    if (menu_is_bar) {
        switch (sel[0]) {
        case 0: break;                  /* Info: its window is the submenu */
        case 1: url_open(); break;
        case 2: ftype_select(sel[1]); break;
        case 3: S.loop = !S.loop; loop_apply(); break;
        case 4: S.full_start = !S.full_start; lg("full screen at start %s", S.full_start ? "on" : "off");
                choices_save(); break;
        case 5: log_show(); break;
        case 6: quit();
        }
    } else {
        switch (sel[0]) {
        case WM_INFO: info_toggle(); break;
        case WM_STATS: panel_toggle(); break;
        case WM_FULL: set_fullscreen(!S.fullscreen); break;
        case WM_MINI: set_mini(!mini); break;
        case WM_ONTOP:
            S.ontop = !S.ontop;
            lg("keep on top %s", S.ontop ? "on" : "off");
            choices_save();
            break;
        case WM_SIZE: if (sel[1] >= 0 && sel[1] < N_SIZE) set_size(sel[1]); break;
        case WM_PIC: if (sel[1] >= 0 && sel[1] < N_PIC) set_pic_mode(sel[1]); break;
        case WM_DEINT: if (sel[1] >= 0 && sel[1] < 3) set_deint_i(sel[1]); break;
        case WM_SPEED: if (sel[1] >= 0 && sel[1] < N_SPEED) set_speed_i(sel[1]); break;
        case WM_TRACK:
            if (sel[1] >= 0 && S.v && reelcore_set_audio_track(S.v, sel[1]) == 0)
                lg("sound track %d", sel[1] + 1);
            break;
        case WM_SUBS:
            if (sel[1] == subs_cs_item) {
                if (sel[2] >= 0 && sel[2] < REELCORE_CS_N)
                    subs_charset(sel[2]);
            } else if (sel[1] >= 0 && S.v)
                subs_set(sel[1] - 1);       /* (0: None) */
            break;
        case WM_CHAP:
            if (sel[1] >= 0 && S.v)
                chapter_seek(chap_first + sel[1]);
            break;
        case WM_LIST:
            if (sel[1] >= 0 && list_first + sel[1] < S.list_n && sel[1] < MENU_MAX - 1)
                list_play(list_first + sel[1]);
            else if (sel[1] >= 0 && S.list_n > 1) {     /* Clear the rest: keep the one playing */
                source_t keep = S.list[S.list_i];
                memset(&S.list[S.list_i], 0, sizeof(keep));
                list_clear();
                S.list[0] = keep;
                S.list_n = 1;
                set_title();
            }
            break;
        case WM_AB: ab_press(); break;
        case WM_LOOP: S.loop = !S.loop; loop_apply(); break;
        case WM_FAST: set_fast(!S.fast); break;
        case WM_VSYNC: set_vsync(!S.vsync); break;
        case WM_HWACCEL:
            S.hw_accel = !S.hw_accel;
            lg("hardware acceleration %s", S.hw_accel ? "on" : "off");
            if (!S.hw_accel) {                  /* at once: back to drawing it ourselves */
                ov_hide_and_draw();
                ov_destroy();
            }
            ov.failed = 0;                      /* (on again: try again) */
            choices_save();
            break;
#ifdef REEL_EGL
        case WM_GPU:
            gp.want = !gp.want;
            gp.failed = 0;                      /* (on again: try again) */
            lg("GPU presentation %s", gp.want ? "on" : "off");
            if (S.v) {
                if (gp.want) {
                    ov_hide();
                    ov_destroy();
                }
                pic_remake();
                pic_refresh();
            }
            choices_save();
            break;
#endif
        case WM_CLOSE: close_video(); return;
        }
    }
    r.r[1] = (intptr_t)b;
    if (!swi(Wimp_GetPointerInfo, &r) && (b[2] & 1))
        menu_open(menu_is_bar, menu_x + 64, menu_y);
}

/* ---- playback control ---------------------------------------------------------- */

/* Played again from the start: Media info's "in all" starts again too */
static void stats_restart(void)
{
    ReelCoreStats st;
    reelcore_stats(S.v, &st);
    S.late_base = st.late;
    S.shown_base = st.shown;
}

static void toggle_pause(void)
{
    if (!S.v)
        return;
    if (S.ended) {
        S.ended = 0;
        reelcore_seek(S.v, 0);
        reelcore_pause(S.v, 0);
        stats_restart();
    } else
        reelcore_pause(S.v, !reelcore_paused(S.v));
    lg("%s at %.2f", reelcore_paused(S.v) ? "pause" : "play", reelcore_position(S.v));
    if (reelcore_paused(S.v) && spw.ready && S.ov_pending)
        show_pending();                 /* the picture waiting for the refresh: now (no nulls while paused) */
    if (reelcore_paused(S.v))
        ov_hide_and_draw();             /* paused: an ordinary window, which menus can cover */
    if (S.info_open) {                  /* no null events while paused: show where it stopped */
        info_stats();
        info_update();
    }
    update_controls(1);
}

/* To p seconds, from a key or the position bar: paused, the picture there
   is shown at once (and the next key press goes on from it) */
static void seek_to(double p)
{
    S.ended = 0;
    reelcore_seek(S.v, p);
    if (p <= 0)
        stats_restart();
    if (reelcore_paused(S.v))
        paused_show();
    update_controls(1);
}

static void seek_by(double d)
{
    double p, dur;
    if (!S.v)
        return;
    p = reelcore_position(S.v) + d;
    dur = reelcore_duration(S.v);
    if (p < 0) p = 0;
    if (dur > 0 && p > dur - 1) p = dur - 1;
    lg("seek %+.0f s to %.2f", d, p);
    seek_to(p);
}

static void click_track(int mouse_x)
{
    int b[11], x0, x1, wx;
    double d;
    if (!S.v || (d = reelcore_duration(S.v)) <= 0)
        return;
    window_state(S.win, b);
    wx = mouse_x - (b[1] - b[5]);
    track_x(S.vis_w, &x0, &x1);
    x0 += 4;
    x1 -= 4;
    if (x1 <= x0)
        return;
    if (wx < x0) wx = x0;
    if (wx > x1) wx = x1;
    d = d * (wx - x0) / (x1 - x0);
    lg("seek (position bar) to %.2f", d);
    seek_to(d);
}

/* # : the next sound track, round to the first (files with more than one) */
static void sound_next(void)
{
    int n = S.v ? reelcore_audio_tracks(S.v) : 0, i;
    char name[80];
    if (n < 2)
        return;
    i = (reelcore_audio_track(S.v) + 1) % n;
    if (reelcore_set_audio_track(S.v, i) == 0) {
        reelcore_audio_track_name(S.v, i, name, sizeof(name));
        lg("sound track %d of %d: %s", i + 1, n, name);
    }
}

static void key(int *b)
{
    _kernel_swi_regs r;
    if (S.url_win && b[0] == S.url_win) {       /* the Open address window */
        switch (b[6]) {
        case 13: url_play(); return;
        case 27: url_close(); return;
        case 22: paste_request(); return;       /* Ctrl-V */
        }
        r.r[0] = b[6];
        swi(Wimp_ProcessKey, &r);
        return;
    }
    switch (b[6]) {
    case ' ': toggle_pause(); return;
    case 0x18C: seek_by(-10); return;               /* Left */
    case 0x18D: seek_by(10); return;                /* Right */
    case 0x18E: seek_by(-60); return;               /* Down */
    case 0x18F: seek_by(60); return;                /* Up */
    case 'f': case 'F': set_fullscreen(!S.fullscreen); return;
    case 27:
        if (S.fullscreen) { set_fullscreen(0); return; }
        break;
    case 'q': case 'Q': close_video(); return;
    case 'i': case 'I': info_toggle(); return;
    case 's': case 'S': panel_toggle(); return;
    case 'v': case 'V': subs_toggle(); return;
    case 'j': case 'J': subs_next(); return;
    case '#': sound_next(); return;
    case '.': frame_step(1); return;
    case ',': frame_step(-1); return;
    case 0x19F: chapter_go(-1); return;             /* Page Up */
    case 0x19E: chapter_go(1); return;              /* Page Down */
    case 'm': case 'M': set_mini(!mini); return;
    case 'd': case 'D': set_deint_i((S.deint_i + 1) % 3); return;
    case 'a': case 'A': ab_press(); return;
    case '+': case '=': volume_key(0.05); return;   /* (= is + unshifted) */
    case '-': case '_': volume_key(-0.05); return;
    case 'n': case 'N': if (S.list_i + 1 < S.list_n) list_play(S.list_i + 1); return;
    case 'p': case 'P': if (S.list_i > 0) list_play(S.list_i - 1); return;
    }
    r.r[0] = b[6];
    swi(Wimp_ProcessKey, &r);
}

static void tick(void)
{
    int r2, t;
    _kernel_swi_regs r;
    ptr_watch();
    if (S.opening)
        opening_tick();
    if (!S.v || S.ended)
        return;
    if (spw.ready && S.ov_pending) {
        /* a picture waiting for the refresh (full screen, Vsync): plotted
           as soon as it comes, so while there are pictures in hand the
           decoding waits until after it (a refresh at most) */
        show_pending();
        if (S.ov_pending && reelcore_queued_time(S.v) > 0.05) {
            S.idle_cs = 0;
            return;
        }
        if (S.ov_pending) {
            /* few pictures in hand: decoding first (10-20 ms at 1080p)
               would plot it well into the refresh, tearing: wait for the
               refresh here, as before, then decode */
#ifndef REEL_EGL
            r.r[0] = 19;                /* OS_Byte 19 */
            swi(0x06, &r);
#endif                                  /* (EGL: the swap waits) */
            spw.now = 1;
            show_pending();
            spw.now = 0;
        }
    }
    volume_osd_tick();
    {
        int64_t t0 = av_gettime_relative();
        r2 = reelcore_update(S.v);
        S.log_update_us += av_gettime_relative() - t0;
    }
    S.log_nulls++;
    S.st_nulls++;
    {
        int idle = S.nosleep ? 0 : (int)(reelcore_idle_time(S.v) * 100);
        if (S.opening && idle > 1)
            idle = 1;                   /* an address opening: its thread needs the time */
        S.idle_cs = idle;
    }  /* whole centiseconds: wake no later than due */
    if (r2 == REELCORE_NEW_FRAME) {
        show_frame();
        S.log_frames++;
    } else if (S.ov_pending && r2 == REELCORE_SAME_FRAME)
        show_pending();                 /* waiting for the overlay's switch */
    else if (ov.shown && now_cs() - S.ov_cover_cs >= 20) {
        /* no new picture (a stream buffering): was only looked at when one
           came, so a menu or window opened over the picture stayed under
           the overlay, which covers everything */
        S.ov_cover_cs = now_cs();
        if (ov_covered(S.fullscreen ? S.full : S.win))
            ov_hide_and_draw();
    }
    if (S.ov_pending)
        S.idle_cs = 0;                  /* ... so no sleeping: it's due within a refresh */
    if (r2 == REELCORE_END) {
        lg("end of the file");
        S.ended = 1;
        ov_hide_and_draw();
        if (S.list_i + 1 < S.list_n) {          /* the playlist: the next file */
            list_play(S.list_i + 1);
            return;
        }
        if (S.loop && S.list_n > 1) {           /* ... and round again */
            list_play(0);
            return;
        }
        update_controls(1);
        return;
    }
    /* (only at a picture: between a seek and its first the position is still
       the old one, past B, and each look started the seek again) */
    if (S.ab == 2 && r2 == REELCORE_NEW_FRAME && reelcore_position(S.v) >= S.ab_b) {
        reelcore_seek(S.v, S.ab_a);             /* A-B repeat: back to A */
        update_controls(1);
    }
    swi(OS_ReadMonotonicTime, &r);
    t = r.r[0];
    if (logf && t - S.log_cs >= 100) {    /* once a second */
        char d[600];
        /* what each picture cost (full screen too, where Media info can't be seen) */
        static ReelCoreStats p;
        static unsigned p_draw_n, p_waited, p_replaced, p_direct, p_ipu_redrawn, p_ipu_sleeps, p_ipu_woken;
        static double p_draw_ms;
        ReelCoreStats st;
        unsigned dec, shown, draws, conv;
        reelcore_stats(S.v, &st);
        static const ReelCore *pv;
        if (st.decoded < p.decoded || pv != S.v)   /* a new file */
            memset(&p, 0, sizeof(p));
        pv = S.v;
        dec = st.decoded - p.decoded;
        conv = st.hb_conv_busy + st.hb_conv_idle - p.hb_conv_busy - p.hb_conv_idle;   /* (conversions counted: the block's) */
        if (!conv)
            conv = S.draw_n - p_draw_n;
        shown = st.shown - p.shown;
        draws = S.draw_n - p_draw_n;
        reelcore_debug(S.v, d, sizeof(d));
        lg("%s; %d nulls, %d pictures in %.2f s, asleep %u%%; ms a picture: decode %.1f (%s), convert %.1f (to %dx%d), "
           "draw %.1f (%u of %u straight to the screen; hwvideo %u by %s, %.1f ms each, %u redrawn, %u polls on its word, "
           "%u woken by it), deinterlace %.1f; %.0f ms "
           "updating; overlay: %u waited for a refresh, %u replaced", d, S.log_nulls,
           S.log_frames, (t - S.log_cs) / 100.0,
           (unsigned)((S.slept_cs - S.log_slept) * 100 / (t - S.log_cs)),
           dec ? (st.decode_time - p.decode_time) * 1000 / dec : 0.0, decoder_name(&st, 0),
           conv ? (st.convert_time - p.convert_time) * 1000 / conv : 0.0, st.convert_w, st.convert_h,   /* (a picture drawn:
                                   one replaced before its refresh isn't converted; by those shown it read 9.5 ms at
                                   4K 10-bit, half the 18 each conversion took) */
           draws ? (S.draw_ms - p_draw_ms) / draws : 0.0, S.direct_n - p_direct, draws, st.hw_rgb - p.hw_rgb,
           hw_way_name(st.hw_way),
           st.hw_rgb > p.hw_rgb ? (st.hw_rgb_time - p.hw_rgb_time) * 1000 / (st.hw_rgb - p.hw_rgb) : 0.0,
           S.ipu_redrawn - p_ipu_redrawn, S.ipu_sleeps - p_ipu_sleeps, S.ipu_woken - p_ipu_woken,
           st.deinterlaced > p.deinterlaced ? (st.deinterlace_time - p.deinterlace_time) * 1000 / (st.deinterlaced - p.deinterlaced) : 0.0,
           S.log_update_us / 1000.0, S.ov_waited - p_waited, S.ov_replaced - p_replaced);
#ifdef REEL_EGL
        if (gp.vid && gp.images) {        /* GPU presentation: from the decoder's memory, or uploaded */
            static FFEGLVideoCounts pc;
            FFEGLVideoCounts c;
            ffegl_video_counts(gp.vid, &c);
            if (c.images < pc.images || c.uploads < pc.uploads || c.presents < pc.presents ||
                c.present_refusals < pc.present_refusals || c.image_refusals < pc.image_refusals)   /* (a new surface) */
                memset(&pc, 0, sizeof(pc));
            lg("  GPU: %u pictures from the decoder's memory (%u of them presented by EGL, %u presents refused), "
               "%u uploaded, %u images refused", c.images + c.presents - pc.images - pc.presents,
               c.presents - pc.presents, c.present_refusals - pc.present_refusals,
               c.uploads - pc.uploads, c.image_refusals - pc.image_refusals);
            pc = c;
        }
#endif
        if (st.hb_cache_cleans < p.hb_cache_cleans || st.hb_convert_waits < p.hb_convert_waits || st.hb_skipped < p.hb_skipped)
            p.hb_cache_cleans = p.hb_cs_cache = p.hb_convert_waits = p.hb_cs_convert_wait = p.hb_skipped = 0;   /* (a new decoder) */
        if (st.hb_stats)                  /* the HEVC block's: pictures not done when due, conversions that waited */
            lg("  HEVC block: %u pictures left a moment (not done when due), %u conversions waited (%u cs), "
               "%u frames cleaned (%u cs), %u non-reference pictures skipped (behind)", st.hb_not_done - p.hb_not_done,
               st.hb_convert_waits - p.hb_convert_waits, st.hb_cs_convert_wait - p.hb_cs_convert_wait,
               st.hb_cache_cleans - p.hb_cache_cleans, st.hb_cs_cache - p.hb_cs_cache, st.hb_skipped - p.hb_skipped);
        if (st.hb_stats) {                /* where the time goes: converting with the block busy or idle, the panel, sending */
            unsigned nb = st.hb_conv_busy - p.hb_conv_busy, ni = st.hb_conv_idle - p.hb_conv_idle;
            lg("  HEVC block: converted %u with it busy (%.1f ms each), %u with it idle (%.1f ms); the panel's rectangle "
               "%.1f ms a picture; %.0f ms giving it packets", nb, nb ? (st.hb_conv_busy_time - p.hb_conv_busy_time) * 1000 / nb : 0.0,
               ni, ni ? (st.hb_conv_idle_time - p.hb_conv_idle_time) * 1000 / ni : 0.0,
               nb + ni ? (st.rect_time - p.rect_time) * 1000 / (nb + ni) : 0.0, (st.send_time - p.send_time) * 1000);
        }
        p_waited = S.ov_waited;
        p_replaced = S.ov_replaced;
        p = st;
        p_draw_n = S.draw_n;
        p_draw_ms = S.draw_ms;
        p_direct = S.direct_n;
        p_ipu_redrawn = S.ipu_redrawn;
        p_ipu_sleeps = S.ipu_sleeps;
        p_ipu_woken = S.ipu_woken;
        S.log_slept = S.slept_cs;
        S.log_cs = t;
        S.log_nulls = S.log_frames = 0;
        S.log_update_us = 0;
    }
    mini_keep_on_top(t);
    if (P.on && t - P.prev_cs >= 100)     /* the stats panel: once a second */
        panel_update(1);
    if (t - info_prev_cs >= 100) {        /* the stats: once a second */
        info_stats();
        info_update();
    }
    if (t - S.last_time_cs >= 20) {
        S.last_time_cs = t;
        if (!S.fullscreen)
            update_controls(0);
    }
}

/* ---- messages ------------------------------------------------------------------ */

/* A Data file named like a video (film/mp4, as files from other computers
   often are: MP4 has no settled RISC OS filetype) */
static int name_is_video(const char *path)
{
    const char *leafname = strrchr(path, '.'), *e;
    leafname = leafname ? leafname + 1 : path;
    if (!(e = strrchr(leafname, '/')) || !e[1])
        return 0;
    for (int i = 0; i < ftype_ext_n; i++)
        if (!strcasecmp(e + 1, ftype_exts[i]))
            return 1;
    return 0;
}

static void ack(int *b)
{
    _kernel_swi_regs r;
    int to = b[1];
    b[3] = b[2];
    b[4] = MSG_DATALOADACK;
    r.r[0] = 17;
    r.r[1] = (intptr_t)b;
    r.r[2] = to;
    swi(Wimp_SendMessage, &r);
}

/* Text types another program can give us from memory (Message_DataSave):
   text, URI and URL files, JSON (yt-dlp -j) and M3U playlists */
static void text_types_init(void)
{
    static const char *const mimes[] = { "application/json", "audio/x-mpegurl" };
    for (int i = 0; i < 2; i++) {
        _kernel_swi_regs r;
        r.r[0] = 2;                     /* from a MIME type */
        r.r[1] = (intptr_t)mimes[i];
        r.r[2] = 0;                     /* to a filetype */
        S.text_types[i] = swi(MimeMap_Translate, &r) || r.r[3] < 0 || r.r[3] >= 0xFFF ? -1 : r.r[3];
    }
    S.text_types[2] = S.text_types[3] = -1;
}

static int is_text_type(int type)
{
    if (type == 0xFFF || type == 0xF91 || type == 0xB28)
        return 1;
    for (int i = 0; i < 4; i++)
        if (S.text_types[i] >= 0 && type == S.text_types[i])
            return 1;
    return 0;
}

/* Reads a (small) file into memory, NUL terminated; NULL if it can't */
static char *read_text(const char *path)
{
    FILE *f = fopen(path, "rb");
    char *t = NULL;
    size_t n = 0, cap = 0;
    if (!f)
        return NULL;
    for (;;) {
        if (n + 4096 + 1 > cap) {
            char *nt;
            if (cap >= (1 << 20))        /* 1 MB: enough for any playlist */
                break;
            nt = realloc(t, cap = cap ? cap * 2 : 8192);
            if (!nt)
                break;
            t = nt;
        }
        {
            size_t got = fread(t + n, 1, 4096, f);
            n += got;
            if (got < 4096)
                break;
        }
    }
    fclose(f);
    if (t)
        t[n] = 0;
    return t;
}

static int to_us(int w, int icon)
{
    return (w == -2 && (icon == S.bar_icon || icon == -1)) || (S.win && w == S.win) || (S.full && w == S.full) ||
           (S.url_win && w == S.url_win);
}

static void message(int *b)
{
    char file[256];
    switch (b[4]) {
    case MSG_QUIT:
        quit();
        break;
    case MSG_DATASAVE:                  /* text from another program (a drag, or our paste) */
        if (to_us(b[5], b[6]) && is_text_type(b[10])) {
            _kernel_swi_regs r;
            int to = b[1];
            S.scrap_paste = S.url_win && b[5] == S.url_win;
            if (b[3] && b[3] == S.paste_ref)
                S.paste_ref = 0;
            b[3] = b[2];
            b[4] = MSG_DATASAVEACK;
            b[9] = -1;                  /* not safe: it's a scrap file */
            strcpy((char *)&b[11], "<Wimp$Scrap>");
            b[0] = (44 + (int)strlen("<Wimp$Scrap>") + 1 + 3) & ~3;
            r.r[0] = 17;
            r.r[1] = (intptr_t)b;
            r.r[2] = to;
            if (!swi(Wimp_SendMessage, &r))
                S.save_ref = b[2];
        }
        break;
    case MSG_DATALOAD:
        if (S.save_ref && b[3] == S.save_ref) {     /* the scrap file we asked for */
            char *text;
            S.save_ref = 0;
            snprintf(file, sizeof(file), "%s", (const char *)&b[11]);
            text = read_text(file);
            remove(file);
            ack(b);
            if (!text)
                break;
            if (S.scrap_paste)
                paste_text(text);
            else if (text_arrived(text) <= 0)
                report("There's no web address in that text.");
            free(text);
            break;
        }
        if (to_us(b[5], b[6])) {
            if (b[10] == 0x1000 || b[10] == 0x2000) {
                report("That's a directory: drop a video file.");
                break;
            }
            snprintf(file, sizeof(file), "%s", (const char *)&b[11]);
            ack(b);
            if (S.url_win && b[5] == S.url_win)
                url_close();
            list_arrived(file);
        }
        break;
    case MSG_DATAOPEN:
        if (open_claims(b[10], (const char *)&b[11])) {
            snprintf(file, sizeof(file), "%s", (const char *)&b[11]);
            ack(b);                     /* claims it */
            list_arrived(file);
        }
        break;
    case MSG_MODECHANGE:
        lg("mode change");
        ov_destroy();                   /* the old one outlives a mode change: a new one next frame */
        ov.failed = 0;
        read_screen();
        if (S.fullscreen) {
            set_fullscreen(0);
        } else if (S.v && mini) {
            mini_show();                /* back on the screen, above the icon bar */
        } else if (S.v && S.win) {
            int st[9];
            window_state(S.win, st);
            layout(st[3] - st[1], st[4] - st[2]);
            pic_refresh();
            force_redraw(S.win, 0, -8192, 8192, 0);
        }
        break;
    }
}

/* ---- set up and the poll loop ---------------------------------------------------- */

/* Another copy of this program running: its task handle, or 0 */
static int already_running(void)
{
    int buf[16 * 4];
    _kernel_swi_regs r;
    r.r[0] = 0;
    do {
        r.r[1] = (intptr_t)buf;
        r.r[2] = sizeof(buf);
        if (swi(TaskManager_EnumerateTasks, &r))
            return 0;
        for (int *p = buf; (char *)p < (char *)(intptr_t)r.r[1]; p += 4)
            if (p[0] != S.task) {
                const char *name = (const char *)(intptr_t)p[1];
                size_t n = strlen(APP);
                if (!strncmp(name, APP, n) && (unsigned char)name[n] < 32)
                    return p[0];
            }
    } while (r.r[0] >= 0);
    return 0;
}

static void iconbar_icon(void)
{
    struct { int w, x0, y0, x1, y1, flags; char name[12]; } b;
    _kernel_swi_regs r;
    memset(&b, 0, sizeof(b));
    b.w = -1;
    b.x1 = 68; b.y1 = 68;
    b.flags = 0x301A;
    strcpy(b.name, ICON);
    r.r[0] = 0;
    r.r[1] = (intptr_t)&b;
    swi(Wimp_CreateIcon, &r);
    S.bar_icon = r.r[0];
}

int reel_main(int argc, char **argv)
{
    static const int messages[] = { MSG_DATASAVE, MSG_DATALOAD, MSG_DATAOPEN, MSG_PREQUIT, MSG_MODECHANGE, 0 };
    int block[64];
    _kernel_swi_regs r;

    /* the worker cores (Multicore's MWC), for software decoders' threads:
       before anything makes a thread; APP$NoMWC to compare without */
    if (!getenv(APP "$NoMWC"))
#ifdef REEL_EGL
        reelcore_use_cores_decoding();  /* (only the decoding's threads: riscos-mesa's GPU library has its own) */
#else
        reelcore_use_cores();
#endif
    if (getenv(APP "$Converters"))      /* (the HEVC block's converters: 0-3) */
        reelcore_set_hevc_converters(atoi(getenv(APP "$Converters")));
    memset(&S, 0, sizeof(S));
    snprintf(S.play_text, sizeof(S.play_text), "Pause");
    S.speed_i = 2;                      /* normal */
    S.mini_right = MINI_EDGE;           /* the mini player: bottom right, above the icon bar */
    S.mini_w = MINI_W;
    S.mini_bottom = -1;
    S.nosleep = getenv(APP "$NoSleep") != NULL;
    S.vsync = getenv(APP "$NoVsync") == NULL;
#ifdef REEL_EGL
    if (getenv(APP "$NoRenderSize"))     /* (to compare: converted at the window's size, as before) */
        S.no_render_size = 3;
#endif
    S.vol = 1;
    S.hw_accel = 1;
    r.r[0] = 380;
    r.r[1] = 0x4B534154;
    r.r[2] = (intptr_t)APP;
    r.r[3] = (intptr_t)messages;
    if (swi(Wimp_Initialise, &r))
        return 1;
    S.task = r.r[1];
    {
        int other = already_running();
        if (other) {
            /* Started with a file while a copy runs (a double-click its Run
               alias sent here, when the running one didn't claim it): the
               file goes to that copy, as if dropped on its icon, rather
               than nowhere (0.1.22 dropped it: Chris on the ROOL forum) */
            if (argc > 1) {
                int m[64];
                const char *give = argv[1];
                char scrap[256];
                /* a web address too long for the message (a googlevideo
                   one, say): written to a file of addresses, which the
                   copy running reads as it would one dropped on it */
                if (strlen(give) >= sizeof(m) - 44 && reelcore_is_network(give)) {
                    const char *dir = getenv("Wimp$ScrapDir");
                    FILE *f;
                    snprintf(scrap, sizeof(scrap), "%s.%sAddress", dir ? dir : "", APP);
                    if (dir && *dir && (f = fopen(scrap, "w")) != NULL) {
                        fprintf(f, "%s\n", give);
                        fclose(f);
                        give = scrap;
                    }
                }
                memset(m, 0, sizeof(m));
                m[4] = MSG_DATALOAD;
                m[5] = -2;              /* the icon bar */
                m[6] = -1;              /* (from another copy: see to_us) */
                m[10] = 0xFFF;
                snprintf((char *)&m[11], sizeof(m) - 44, "%s", give);
                m[0] = (44 + (int)strlen((char *)&m[11]) + 1 + 3) & ~3;
                r.r[0] = 17;
                r.r[1] = (intptr_t)m;
                r.r[2] = other;
                swi(Wimp_SendMessage, &r);
            }
            r.r[0] = S.task;
            swi(Wimp_CloseDown, &r);
            return 0;
        }
    }
    catch_crashes();                    /* (with the log or without) */
    log_open();
    fwd_word_init();
    atexit(machine_restore);
    {
        const char *e = getenv(APP "$ClockHold");
        if (e && !strcmp(e, "0")) {
            cpu.absent = 1;             /* (as without Portable_Speed2: never asked) */
            lg(APP "$ClockHold 0: the CPU's 'slow' speed left alone");
        }
    }
#ifndef REEL_EGL
    {
        const char *e = getenv(APP "$DirectDraw");
        direct.off = e && !strcmp(e, "0");
        if (direct.off)
            lg(APP "$DirectDraw 0: the picture always through the sprite");
        e = getenv(APP "$IPU");
        direct.ipu_off = e && !strcmp(e, "0");
        if (direct.ipu_off)
            lg(APP "$IPU 0: the picture converted by swscale");
    }
#endif
    choices_load();
    ftypes_setup();
    read_screen();
    iconbar_icon();
    S.proginfo = proginfo_create(APP, PURPOSE " (FFmpeg 5.1.10)", APP_AUTHOR,
                                 REEL_VERSION " (" REEL_DATE ")");
    text_types_init();
    if (argc > 1)
        list_arrived(argv[1]);

    for (;;) {
        int playing = (S.v && !S.ended && !reelcore_paused(S.v)) || S.opening;
#ifndef REEL_EGL
        int ipu = (ipu_poll(), S.v && reelcore_draw_hw_busy(S.v));   /* (one under way: its way) */
        /* with HWVideoIPU, the IPU's own word: Reel sleeps (reason 13 when
           it's done), the next picture or more decoding waking it as usual
           (a picture waiting for this one: 1 cs at most, decoding goes on);
           without it, nulls at once, each moving the conversion on. The GPU
           has no word but needs no moving on: a centisecond at a time,
           unless a picture is waiting for it */
        volatile const uint32_t *ipw = ipu ? reelcore_draw_hw_pollword(S.v) : NULL;
#else
        int ipu = 0;
        volatile const uint32_t *ipw = NULL;
#endif
        volatile const void *word = ipw ? (volatile const void *)ipw : (volatile const void *)fwd_word;
        /* (the pointer hidden, paused: nulls a few times a second, to see it move) */
        int watching = !playing && ptr.hidden;
        int sleep_cs = ipw ? (S.ov_pending || !playing ? 1 : S.idle_cs)
                     : ipu == REELCORE_HW_WAY_GPU ? (S.ov_pending ? 0 : !playing || S.idle_cs > 1 ? 1 : S.idle_cs)
                     : ipu ? 0 : playing ? S.idle_cs : watching ? 10 : 0;
        r.r[0] = (playing || watching || ipu ? 0 : 1) | (1 << 4) | (1 << 5) | (word ? 1 << 22 : 0);
        r.r[1] = (intptr_t)block;
        r.r[3] = (intptr_t)word;        /* (bit 22: the IPU's word while it converts, else MWC's forward word:
                                           a thread wanting core 0) */
        if (ipw)
            S.ipu_sleeps++;
        cpu_hold_fast(playing);
        S.idle_cs = 0;                  /* until the next null says otherwise */
        if (sleep_cs > 0) {
            /* nothing to do until the next picture is due: let other tasks
               have the time (a null comes back at that time, or later if
               the desktop is busy; events still come at once) */
            int t0 = now_cs(), t;
            r.r[2] = t0 + sleep_cs;
            if (swi(Wimp_PollIdle, &r))
                continue;
            /* (asleep until whatever came: the time asked for at most, as
               a poll word or an event can end it early) */
            t = now_cs() - t0;
            S.slept_cs += t < 0 ? 0 : t > sleep_cs ? sleep_cs : t;
        } else if (swi(Wimp_Poll, &r))
            continue;
        lg_flush_due();                 /* (paused or ended too) */
        switch (r.r[0]) {
        case 0:                                            /* null */
            if (playing)
                tick();
            else
                ptr_watch();
            break;
        case 1:
            if (S.info && block[0] == S.info)
                info_redraw(block);
            else
                redraw(block);
            break;
        case 2: {                                          /* Open_Window_Request */
            int resized = block[0] == S.win &&
                          (block[3] - block[1] != S.vis_w || block[4] - block[2] != S.vis_h);
            if (resized && mini) {                     /* the grip: keep the video's shape, top left put */
                int vw = block[3] - block[1];
                if (vw < MINI_MIN_W)
                    block[3] = block[1] + (vw = MINI_MIN_W);
                block[2] = block[4] - (mini_pic_h(vw) + CH);
                S.mini_w = vw;
                resized = block[3] - block[1] != S.vis_w || block[4] - block[2] != S.vis_h;
            }
            if (mini && block[0] == S.win) {           /* the mini player dragged: remember where */
                S.mini_right = S.scr_w - block[3];
                S.mini_bottom = block[2];
                if (S.mini_right < 0) S.mini_right = 0;
                if (S.mini_bottom < 0) S.mini_bottom = 0;
            }
            if (resized)
                layout(block[3] - block[1], block[4] - block[2]);
            r.r[1] = (intptr_t)block;
            swi(Wimp_OpenWindow, &r);
#ifdef REEL_EGL
            if (block[0] == S.win)
                gp_place_child();                          /* (it moves with its parent; resized, it's opened anew) */
#endif
            if (resized) {
                pic_refresh();                             /* the picture at its new size */
                force_redraw(S.win, 0, -8192, 8192, 0);
            }
            break;
        }
        case 3:                                            /* Close_Window_Request */
            if (block[0] == S.win)
                close_video();
            else if (block[0] == S.full)
                set_fullscreen(0);
            else if (S.info && block[0] == S.info)
                info_close();
            else if (S.url_win && block[0] == S.url_win)
                url_close();
            break;
        case 6:                                            /* Mouse_Click */
#ifdef REEL_EGL
            if (gp.child && block[3] == gp.child) {    /* the picture's own window: a click on the picture */
                block[3] = S.win;
                block[4] = -1;
            }
#endif
            if (block[3] == -2) {
                if (block[2] & 2)
                    menu_open(1, block[0], 0);
                else if (S.v && S.win && !S.fullscreen) {
                    int st[9];
                    window_state(S.win, st);
                    st[7] = -1;
                    r.r[1] = (intptr_t)st;
                    swi(Wimp_OpenWindow, &r);
                } else if (!S.v && !S.opening)
                    report("Drop a video file, or a file of web addresses, on the " APP " icon to play it. "
                           "Or choose Open address... from its menu.");
                break;
            }
            if (block[2] & 2) {
                menu_open(0, block[0], block[1]);
                break;
            }
            if (S.url_win && block[3] == S.url_win) {
                switch (block[4]) {
                case U_PASTE: paste_request(); url_caret(); break;
                case U_CANCEL: url_close(); break;
                case U_PLAY: url_play(); break;
                }
                break;
            }
            if (block[3] == S.full) {
                set_caret(S.full);
                toggle_pause();
                break;
            }
            if (block[3] != S.win)
                break;
            set_caret(S.win);
            if (mini && block[4] == -1) {              /* the mini player's picture */
                if (block[2] & (64 | 16)) {             /* drag: move the window */
                    int d[10];
                    d[0] = S.win;
                    d[1] = 1;                           /* drag type 1: the window's position */
                    memset(d + 2, 0, 8 * sizeof(int));
                    r.r[1] = (intptr_t)d;
                    swi(Wimp_DragBox, &r);
                } else if (block[2] & (4 | 1))          /* double-click: the normal window */
                    set_mini(0);
                break;
            }
            switch (block[4]) {
            case I_PLAY: toggle_pause(); break;
            case I_BACK: seek_by(-10); break;
            case I_FWD:  seek_by(10); break;
            case I_TRACK: case I_FILL: click_track(block[0]); break;
            case I_VOL: case I_VOLFILL: {
                int st[9], vx0, vx1;
                window_state(S.win, st);
                vol_x(S.vis_w, &vx0, &vx1);
                set_volume((block[0] - (st[1] - st[5]) - vx0 - 4) / (double)(W_VOL - 8));
                break;
            }
            case I_FULL: set_fullscreen(1); break;
            case I_NORMAL: if (mini) set_mini(0); break;
            case I_GRIP: {                              /* the Wimp resizes it: Open_Window_Requests follow */
                int d[10] = { S.win, 2 };               /* drag type 2: the window's size */
                r.r[1] = (intptr_t)d;
                swi(Wimp_DragBox, &r);
                break;
            }
            case -1:
                if (S.v) {                     /* a click on the picture pauses */
                    int st[9];
                    window_state(S.win, st);
                    if (block[1] > st[2] + CH)
                        toggle_pause();
                }
                break;
            }
            break;
        case 8:  key(block); break;
        case 9:  menu_select(block); break;
        case 17: case 18: message(block); break;
        case 13:
#ifndef REEL_EGL
            if (ipw) {                                     /* the IPU's conversion ended: taken now */
                ipu_poll();
                S.ipu_woken++;
                S.idle_cs = 0;
            } else
#endif
            if (fwd_word)
                *fwd_word = 0;                             /* MWC: one of our threads wants core 0 (served now) */
            break;
        case 19:                                           /* a message came back: nobody answered */
            if (block[4] == MSG_DATAREQUEST && S.paste_ref && block[2] == S.paste_ref) {
                S.paste_ref = 0;
                report("There's nothing on the clipboard to paste.");
            }
            break;
        }
    }
}

#ifdef REEL_TEST
ReelCore *reel_test_video(void) { return S.v; }
int reel_test_opening_file(void) { return S.opening && !S.opening_net; }
#ifdef REEL_EGL
int reel_test_surface(int *w, int *h, int *full)
{
    *w = S.surf_w; *h = S.surf_h; *full = S.surf_full;
    return S.surf != EGL_NO_SURFACE;
}
/* a render-size surface: the size it's shown at (0 if it isn't one), whether
   the GPU presents it; S.no_render_size; reset: render sizes tried again */
int reel_test_render(int *shown_w, int *shown_h, int *presented, int reset)
{
    if (reset)
        S.no_render_size = 0;
    *shown_w = S.surf_shown_w; *shown_h = S.surf_shown_h; *presented = S.surf_presented;
    return S.no_render_size;
}
#else
const uint8_t *reel_test_sprite(int *w, int *h, int *rows)
{
    *w = S.spr_w; *h = S.spr_h; *rows = S.spr_rows;
    if (direct.stale)
        sprite_draw_frame();            /* (the picture went to the screen: reel_test_picture) */
    return S.area ? sprite_pixels() : NULL;
}

/* The picture as it's on screen: the sprite, or where it went straight
   into the screen (pitch: bytes a row) */
const uint8_t *reel_test_picture(int *w, int *h, int *pitch)
{
    int rows;
    *pitch = S.spr_w * 4;
    if (direct.stale && direct.at) {
        *w = S.spr_w; *h = S.spr_h; *pitch = direct.pitch;
        return direct.at;
    }
    return reel_test_sprite(w, h, &rows);
}
#endif
int reel_test_fullscreen(void) { return S.fullscreen; }
int reel_test_waiting(void) { return spw.ready && S.ov_pending; }   /* a picture waiting for the refresh */
int reel_test_pic_flags(void) { return pic_flags_of[S.pic_mode]; }
int reel_test_ab(double *a, double *b) { *a = S.ab_a; *b = S.ab_b; return S.ab; }
int reel_test_list(int *n) { *n = S.list_n; return S.list_i; }
int reel_test_mini(int *ontop) { *ontop = S.ontop; return mini; }
int reel_test_deint(void) { return deint_modes[S.deint_i]; }
/* The stats panel's rows as last made, "Label=value|..." (empty when off) */
const char *reel_test_panel(void)
{
    static char t[2048];
    size_t n = 0;
    t[0] = 0;
    for (int i = 0; (P.on || S.vol_osd_cs) && i < panel_rows_made(); i++)
        n += snprintf(t + n, n < sizeof(t) ? sizeof(t) - n : 0, "%s=%s|", panel_row_label(i), panel_row_value(i));
    return t;
}
#endif

#ifndef REEL_NO_MAIN
int main(int argc, char **argv) { return reel_main(argc, argv); }
#endif
