/*
 * vpufw_wimp.c: !VPUFirmware in the desktop. A window of its own (made
 * here, no Templates file): what it's for, a status line, and three
 * buttons: Show licence (NXP's licence in the text editor), Decline and
 * Accept and install. The download runs a little at each null event, so
 * the desktop keeps going; reading the archive and installing take a few
 * seconds under the hourglass. Errors (no network, the disc full, not the
 * firmware expected) come up in an error box, and nothing is installed.
 *
 * Accept and install is shaded until the download has been read and the
 * licence opened; nothing is installed until it's clicked.
 *
 * Part of riscos-ffmpeg. GPL version 2 or later.
 */
#ifdef __riscos__
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kernel.h>
#include <swis.h>
#include "vpufw.h"

/* the window's icons */
enum { I_HEAD, I_TEXT1, I_TEXT2, I_TEXT3, I_STATUS, I_STATUS2, I_SHOW, I_DECLINE, I_ACCEPT, I_N };

/* where it's got to */
enum { ST_START, ST_DOWNLOAD, ST_UNPACK, ST_ASK, ST_DONE };

#define ICON_TEXT     0x00000001
#define ICON_BORDER   0x00000004
#define ICON_HCENTRE  0x00000008
#define ICON_VCENTRE  0x00000010
#define ICON_FILLED   0x00000020
#define ICON_INDIRECT 0x00000100
#define ICON_CLICK    0x00003000             /* button type 3: click */
#define ICON_SHADED   (1u << 22)
#define FG(c)         ((unsigned)(c) << 24)
#define BG(c)         ((unsigned)(c) << 28)

#define W_WIDTH  1280
#define W_HEIGHT 512

static const Opts *opts;
static Paths paths;
static Member members[F_N];
static Download dl;
static int state = ST_START, task, win;
static char title[40], status[200], status2[200];
static char *texts[I_N];                     /* each icon's text (indirected) */
static int lens[I_N];                        /* ... and its buffer's size */

/* ------------------------------------------------------------ the window */

static void icon_redraw(int i)
{
    int b[4] = { win, i, 0, 0 };
    _swix(Wimp_SetIconState, _IN(1), b);
}

static void set_text(int i, const char *s)
{
    snprintf(texts[i], lens[i], "%s", s);
    icon_redraw(i);
}

static void shade(int i, int on)
{
    int b[4] = { win, i, on ? (int)ICON_SHADED : 0, (int)ICON_SHADED };
    _swix(Wimp_SetIconState, _IN(1), b);
}

static void hourglass(int on)
{
    _swix(on ? Hourglass_On : Hourglass_Off, 0);
}

static void make_window(void)
{
    static const struct { int x0, y0, x1, y1; unsigned flags; const char *text, *valid; } def[I_N] = {
        { 24, -76, 1256, -28, ICON_TEXT | ICON_VCENTRE | ICON_INDIRECT | FG(7),
          "NXP's i.MX6 VPU firmware, for Reel, ReelEGL and ReelHWAccel on the ARMX6", "" },
        { 24, -128, 1256, -88, ICON_TEXT | ICON_VCENTRE | ICON_INDIRECT | FG(7),
          "The firmware is NXP's, under NXP's own licence, so Reel can't include it.", "" },
        { 24, -172, 1256, -132, ICON_TEXT | ICON_VCENTRE | ICON_INDIRECT | FG(7),
          "This fetches it from NXP and installs it in Choices:ReelHWAccel, but only", "" },
        { 24, -216, 1256, -176, ICON_TEXT | ICON_VCENTRE | ICON_INDIRECT | FG(7),
          "once you have read NXP's licence and accepted it.", "" },
        { 24, -320, 1256, -252, ICON_TEXT | ICON_BORDER | ICON_VCENTRE | ICON_FILLED | ICON_INDIRECT | FG(7) | BG(0),
          NULL, "R2" },
        { 24, -368, 1256, -328, ICON_TEXT | ICON_VCENTRE | ICON_INDIRECT | FG(7), NULL, "" },
        { 24, -484, 320, -416, ICON_TEXT | ICON_BORDER | ICON_HCENTRE | ICON_VCENTRE | ICON_FILLED | ICON_INDIRECT |
          ICON_CLICK | FG(7) | BG(1), "Show licence", "R5,3" },
        { 704, -484, 952, -416, ICON_TEXT | ICON_BORDER | ICON_HCENTRE | ICON_VCENTRE | ICON_FILLED | ICON_INDIRECT |
          ICON_CLICK | FG(7) | BG(1), "Decline", "R5,3" },
        { 976, -488, 1260, -412, ICON_TEXT | ICON_BORDER | ICON_HCENTRE | ICON_VCENTRE | ICON_FILLED | ICON_INDIRECT |
          ICON_CLICK | FG(7) | BG(1), "Accept and install", "R6,3" },
    };
    static int b[22 + 8 * I_N];
    static char buttons[3][24];
    memset(b, 0, sizeof b);
    b[0] = 0; b[1] = 0; b[2] = W_WIDTH; b[3] = W_HEIGHT;       /* (placed by open_centred) */
    b[6] = -1;                                                  /* on top */
    b[7] = (int)((1u << 31) | (1 << 1) | (1 << 4) | (1 << 24) | (1 << 25) | (1 << 26));
    ((char *)b)[32] = 7; ((char *)b)[33] = 2; ((char *)b)[34] = 7; ((char *)b)[35] = 1;
    ((char *)b)[36] = 3; ((char *)b)[37] = 1; ((char *)b)[38] = 12; ((char *)b)[39] = 0;
    b[10] = 0; b[11] = -W_HEIGHT; b[12] = W_WIDTH; b[13] = 0; /* the work area */
    b[14] = ICON_TEXT | ICON_HCENTRE | ICON_VCENTRE | ICON_INDIRECT;   /* the title */
    b[15] = 0;                                                  /* work area clicks: none */
    b[16] = 1;                                                  /* the Wimp's sprites */
    b[17] = 0;
    snprintf(title, sizeof title, "VPU Firmware %s", VPUFW_VERSION);
    b[18] = (int)title; b[19] = -1; b[20] = sizeof title;
    b[21] = I_N;
    for (int i = 0; i < I_N; i++) {
        int *ic = b + 22 + 8 * i;
        char *t = i == I_STATUS ? status : i == I_STATUS2 ? status2 :
                  i >= I_SHOW ? buttons[i - I_SHOW] : (char *)def[i].text;
        if (i >= I_SHOW)
            snprintf(t, sizeof buttons[0], "%s", def[i].text);
        texts[i] = t;
        ic[0] = def[i].x0; ic[1] = def[i].y0; ic[2] = def[i].x1; ic[3] = def[i].y1;
        ic[4] = (int)def[i].flags;
        ic[5] = (int)t; ic[6] = (int)def[i].valid;
        ic[7] = lens[i] = i == I_STATUS ? (int)sizeof status : i == I_STATUS2 ? (int)sizeof status2 :
                          i >= I_SHOW ? (int)sizeof buttons[0] : (int)strlen(t) + 1;
    }
    if (_swix(Wimp_CreateWindow, _IN(1) | _OUT(0), b, &win))
        exit(1);
}

/* opened in the middle of the screen */
static void open_centred(void)
{
    int xw, yw, xe, ye, b[8];
    _swix(OS_ReadModeVariable, _INR(0, 1) | _OUT(2), -1, 11, &xw);
    _swix(OS_ReadModeVariable, _INR(0, 1) | _OUT(2), -1, 12, &yw);
    _swix(OS_ReadModeVariable, _INR(0, 1) | _OUT(2), -1, 4, &xe);
    _swix(OS_ReadModeVariable, _INR(0, 1) | _OUT(2), -1, 5, &ye);
    b[0] = win;
    b[1] = (((xw + 1) << xe) - W_WIDTH) / 2;
    b[2] = (((yw + 1) << ye) - W_HEIGHT) / 2;
    b[3] = b[1] + W_WIDTH;
    b[4] = b[2] + W_HEIGHT;
    b[5] = 0; b[6] = 0; b[7] = -1;
    _swix(Wimp_OpenWindow, _IN(1), b);
}

/* ------------------------------------------------------------ the steps' messages */

/* the steps' progress lines: the last one shown on the status line */
static void say_hook(const char *line)
{
    char s[200];
    const char *p = line;
    size_t n;
    if (state == ST_DOWNLOAD)
        return;                                  /* (the window says how far itself) */
    while (*p == '\n' || *p == '\r' || *p == ' ')
        p++;
    n = strcspn(p, "\n");
    if (!n)
        return;
    snprintf(s, sizeof s, "%.*s", (int)n, p);
    set_text(I_STATUS, s);
}

/* an error box; nothing installed; the end */
static void fail_hook(const char *message)
{
    struct { int num; char text[252]; } e;
    hourglass(0);
    if (state == ST_DOWNLOAD)
        dl_abandon(&dl);
    e.num = 0;
    snprintf(e.text, sizeof e.text, "%s Nothing was installed.", message);
    for (char *p = e.text; *p; p++)
        if (*p == '\n')
            *p = ' ';
    _swix(Wimp_ReportError, _INR(0, 2), &e, 1, title);
    _swix(Wimp_CloseDown, _INR(0, 1), task, 0x4B534154);
    exit(1);
}

/* ------------------------------------------------------------ going on */

static void ask(void)
{
    state = ST_ASK;
    set_text(I_STATUS, "Read NXP's licence (open in your text editor), then accept or decline it.");
    set_text(I_STATUS2, "Accepting it installs the firmware; declining installs nothing.");
    shade(I_SHOW, 0);
    shade(I_ACCEPT, 0);
}

/* at a null event: the next piece of the work */
static void step(void)
{
    char s[200];
    switch (state) {
    case ST_START:
        if (vpufw_downloaded(opts, &paths)) {
            state = ST_UNPACK;
            break;
        }
        set_text(I_STATUS, "Connecting to www.nxp.com...");
        hourglass(1);
        state = ST_DOWNLOAD;                     /* (fail_hook removes a part) */
        dl_open(&dl, opts->url, paths.bin);
        hourglass(0);
        break;
    case ST_DOWNLOAD:
        if (dl_step(&dl, 256 << 10)) {
            if (dl.size > 0)
                snprintf(s, sizeof s, "Downloading NXP's firmware package: %d of %d MB",
                         (int)(dl.got >> 20), (int)(dl.size >> 20));
            else
                snprintf(s, sizeof s, "Downloading NXP's firmware package: %d MB", (int)(dl.got >> 20));
            set_text(I_STATUS, s);
            break;
        }
        state = ST_UNPACK;
        set_text(I_STATUS, "Downloaded. Reading NXP's package...");
        break;
    case ST_UNPACK:
        hourglass(1);
        vpufw_unpack(opts, &paths, members);     /* (opens the licence in the editor) */
        hourglass(0);
        ask();
        break;
    }
}

static void accept(void)
{
    char fwpath[1100], s[200];
    hourglass(1);
    vpufw_install(opts, &paths, members, fwpath);
    hourglass(0);
    vpufw_free(members);
    state = ST_DONE;
    set_text(I_STATUS, "Installed in Choices:ReelHWAccel, with NXP's licence.");
    snprintf(s, sizeof s, "Reel and ReelEGL now decode H.264 on the ARMX6's VPU when they start.");
    set_text(I_STATUS2, s);
    shade(I_SHOW, 1);
    shade(I_ACCEPT, 1);
    set_text(I_DECLINE, "Close");
}

static void decline(void)
{
    if (state == ST_DOWNLOAD)
        dl_abandon(&dl);                         /* (not left connected, with a part of the file) */
    vpufw_free(members);
    state = ST_DONE;
    set_text(I_STATUS, "Not accepted: nothing was installed.");
    set_text(I_STATUS2, "");
    shade(I_SHOW, 1);
    shade(I_ACCEPT, 1);
    set_text(I_DECLINE, "Close");
}

static void quit(void)
{
    if (state == ST_DOWNLOAD)
        dl_abandon(&dl);                         /* (a part downloaded isn't kept) */
    _swix(Wimp_CloseDown, _INR(0, 1), task, 0x4B534154);
    exit(0);
}

static void click(const int *b)
{
    if (b[3] != win || !(b[2] & 5))
        return;
    switch (b[4]) {
    case I_SHOW:
        if (state == ST_ASK)
            vpufw_show_licence(&paths);
        break;
    case I_ACCEPT:
        if (state == ST_ASK)
            accept();
        break;
    case I_DECLINE:
        if (state == ST_DONE)
            quit();
        decline();
        break;
    }
}

int wimp_main(const Opts *o)
{
    static const int messages[] = { 0 };          /* Message_Quit only */
    static int b[64];
    opts = o;
    if (_swix(Wimp_Initialise, _INR(0, 3) | _OUT(1), 380, 0x4B534154, "VPU Firmware", messages, &task))
        return 1;
    vpufw_say_hook = say_hook;
    vpufw_fail_hook = fail_hook;
    make_window();
    snprintf(status, sizeof status, "Starting...");
    shade(I_SHOW, 1);
    shade(I_ACCEPT, 1);
    open_centred();
    vpufw_paths(o, &paths);
    for (;;) {
        int busy = state == ST_START || state == ST_DOWNLOAD || state == ST_UNPACK;
        int reason;
        if (_swix(Wimp_Poll, _INR(0, 1) | _OUT(0), busy ? 0 : 1, b, &reason))
            continue;
        switch (reason) {
        case 0:  step(); break;                                 /* null */
        case 2:  _swix(Wimp_OpenWindow, _IN(1), b); break;      /* Open_Window_Request */
        case 3:  quit(); break;                                 /* Close_Window_Request */
        case 6:  click(b); break;                               /* Mouse_Click */
        case 17: case 18:
            if (b[4] == 0)                                      /* Message_Quit */
                quit();
            break;
        }
    }
}
#endif
