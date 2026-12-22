/* Host fakes of the RISC OS SWIs and riscos-mesa EGL calls that
 * libavdevice/riscos_egl.c uses, so its logic runs on Linux.
 * The screen is FAKE_SW x FAKE_SH pixels (eig 1), the desktop is running
 * when fake_desktop is set, and every EGL window surface is plain memory
 * whose last shown frame is kept for the test to look at. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "swis.h"
#define EGL_EGLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_riscos.h>
#include "fake_riscos.h"

int fake_desktop, fake_taskwindow, fake_visual, fake_close_after = -1, fake_escape_after = -1;
int fake_swaps, fake_locked, fake_tasks_open, fake_windows_open, fake_force_redraws;
int fake_swap_interval = -1, fake_render_buffer;
int fake_win_w, fake_win_h;               /* visible area of the last window, pixels */
unsigned char *fake_shown;                /* copy of the surface at the last swap */
int fake_surf_w, fake_surf_h, fake_surf_pitch;

static unsigned char *mem;
int fake_scr_w = FAKE_SW, fake_scr_h = FAKE_SH;       /* the screen, pixels */
int fake_wa[4] = { -1, -1, -1, -1 };                  /* work area surface: x, y, w, h */
int fake_plots, fake_surfaces;

#ifndef FAKE_EGL_ONLY     /* (reel_test has its own scripted Wimp) */
_kernel_oserror *_kernel_swi(int swi, _kernel_swi_regs *in, _kernel_swi_regs *out)
{
    static _kernel_oserror err = { 1, "fake error" };
    switch (swi) {
    case OS_ReadVduVariables: {
        int *vars = (int *)(long)in->r[0], *vals = (int *)(long)in->r[1];
        for (; *vars != -1; vars++, vals++)
            *vals = *vars == 4 || *vars == 5 ? 1 : *vars == 11 ? FAKE_SW - 1 :
                    *vars == 12 ? FAKE_SH - 1 : 0;
        return NULL;
    }
    case Wimp_ReadSysInfo:
        out->r[0] = fake_desktop ? 3 : 0;
        return NULL;
    case Wimp_Initialise:       /* in a TaskWindow: "Window Manager is currently in use" */
        if (!fake_desktop || fake_taskwindow) return &err;
        fake_tasks_open++;
        out->r[1] = 0x1234;
        return NULL;
    case Wimp_CreateWindow: {
        int *wb = (int *)(long)in->r[1];
        fake_win_w = (wb[2] - wb[0]) >> 1;
        fake_win_h = (wb[3] - wb[1]) >> 1;
        fake_windows_open++;
        out->r[0] = 0x5000;
        return NULL;
    }
    case Wimp_Poll: {
        int *block = (int *)(long)in->r[1];
        /* a close request after fake_close_after frames, else null events */
        if (fake_close_after >= 0 && fake_swaps >= fake_close_after) {
            fake_close_after = -2;                /* once */
            block[0] = 0x5000;
            out->r[0] = 3;
        } else
            out->r[0] = 0;
        return NULL;
    }
    case OS_Byte:
        if (in->r[0] == 121)
            out->r[1] = (fake_escape_after >= 0 && fake_swaps >= fake_escape_after) ? 0xFF : 0;
        return NULL;
    case 0x43380:               /* TaskWindow_TaskInfo 0 */
        out->r[0] = fake_taskwindow;
        return NULL;
    case Wimp_DeleteWindow: fake_windows_open--; return NULL;
    case Wimp_CloseDown:    fake_tasks_open--;   return NULL;
    case Wimp_ForceRedraw:  fake_force_redraws++; return NULL;
    default:
        return NULL;
    }
}

#endif

EGLDisplay eglGetDisplay(EGLNativeDisplayType d) { return (EGLDisplay)1; }
EGLBoolean eglInitialize(EGLDisplay d, EGLint *ma, EGLint *mi) { if (ma) *ma = 1; if (mi) *mi = 4; return EGL_TRUE; }
/* A GPU through RISC3D (fake_gpu: ReelEGL's GPU presentation): EGL_RISCOS_renderer
   and "RISC3D" in EGL_VERSION, an OpenGL ES 2 window config (config 3),
   contexts, and window surfaces on it (surface 3, one at a time) that the
   GPU presents itself while fake_present is set */
int fake_gpu, fake_present = 1;
int fake_present_wa;                                 /* (riscos-mesa 20.3.5-27: work area surfaces presented too) */
int fake_gpu_wa, fake_gpu_wa_w, fake_gpu_wa_h;       /* the GPU surface is a work area one, this size */
int fake_gpu_win, fake_gpu_w, fake_gpu_h, fake_gpu_swaps, fake_gpu_scale, fake_egl_redraws;
int fake_gpu_surfaces, fake_ctx_current, fake_contexts;
void (*fake_gpu_size)(int win, int *w, int *h);    /* the test's: a window's visible area in pixels */
#ifdef FAKE_EGL_ONLY     /* (otherwise fake_sdl_gl.c has it) */
const char *eglQueryString(EGLDisplay d, EGLint name)
{
    if (name == EGL_VENDOR) return "fake";
    if (name == EGL_EXTENSIONS) return fake_gpu ? "EGL_KHR_lock_surface EGL_RISCOS_renderer" : "EGL_KHR_lock_surface";
    return fake_gpu ? "1.4 riscos-mesa (OSMesa; RISC3D for OpenGL and OpenGL ES) (fake)" : "1.4 (fake)";
}
EGLBoolean eglBindAPI(EGLenum api) { return EGL_TRUE; }
EGLContext eglCreateContext(EGLDisplay d, EGLConfig c, EGLContext share, const EGLint *a)
{
    int es2 = 0;
    for (; a && *a != EGL_NONE; a += 2)
        if (a[0] == EGL_CONTEXT_CLIENT_VERSION && a[1] == 2) es2 = 1;
    if (c != (EGLConfig)3 || !es2) return EGL_NO_CONTEXT;
    fake_contexts++;
    return (EGLContext)7;
}
EGLBoolean eglDestroyContext(EGLDisplay d, EGLContext c) { fake_contexts--; if (fake_ctx_current) fake_ctx_current = 0; return EGL_TRUE; }
EGLBoolean eglMakeCurrent(EGLDisplay d, EGLSurface dr, EGLSurface rd, EGLContext c)
{
    if (c == EGL_NO_CONTEXT) { fake_ctx_current = 0; return EGL_TRUE; }
    if (c != (EGLContext)7 || dr != (EGLSurface)3 || rd != dr || !fake_gpu_surfaces) return EGL_FALSE;
    fake_ctx_current = 1;
    return EGL_TRUE;
}
#endif
EGLBoolean eglTerminate(EGLDisplay d) { return EGL_TRUE; }
/* the last error (eglGetError), cleared as it's read */
static EGLint fake_egl_error = EGL_SUCCESS;
EGLint eglGetError(void) { EGLint e = fake_egl_error; fake_egl_error = EGL_SUCCESS; return e; }
EGLBoolean eglChooseConfig(EGLDisplay d, const EGLint *a, EGLConfig *c, EGLint n, EGLint *num)
{
    for (const EGLint *q = a; *q != EGL_NONE; q += 2)
        if (q[0] == EGL_RENDERABLE_TYPE && (q[1] & EGL_OPENGL_ES2_BIT)) {
            *num = fake_gpu ? 1 : 0;
            *c = (EGLConfig)3;
            return EGL_TRUE;
        }
    for (; *a != EGL_NONE; a += 2)
        if (a[0] == EGL_SURFACE_TYPE && !(a[1] & EGL_LOCK_SURFACE_BIT_KHR)) { *num = 0; return EGL_TRUE; }
    *c = (EGLConfig)1; *num = 1; return EGL_TRUE;
}
EGLBoolean eglGetConfigAttrib(EGLDisplay d, EGLConfig c, EGLint attr, EGLint *v)
{
    *v = attr == EGL_NATIVE_VISUAL_ID ? fake_visual : 0;
    return EGL_TRUE;
}
/* riscos-mesa 20.3.5-16: the window scale EGL would choose (2 on a 180
   dpi desktop), and the one the last surface was made with */
int fake_window_scale = 1, fake_surf_scale = 1;
/* riscos-mesa 20.3.5-29: a render size on a work area surface (refused with
   EGL_BAD_ATTRIBUTE before), the last surface's (0: none), and whether the
   GPU's present shows a lock_surface picture (EGL_PRESENT_RISCOS) */
int fake_render_size_ok, fake_render_w, fake_render_h, fake_lock_present;
EGLint eglWindowScaleRISCOS(EGLDisplay d, EGLint w, EGLint h) { return fake_window_scale; }
EGLSurface eglCreateWindowSurface(EGLDisplay d, EGLConfig c, EGLNativeWindowType w, const EGLint *a)
{
    if (c == (EGLConfig)3) {                          /* the GPU's: a visible-area surface on window w */
        if (fake_gpu_surfaces || (long)w <= 0) return EGL_NO_SURFACE;
        fake_gpu_scale = 1;
        fake_gpu_wa = 0;
        fake_gpu_late = 0;
        for (; a && *a != EGL_NONE; a += 2) {
            if (a[0] == EGL_WINDOW_SCALE_RISCOS) fake_gpu_scale = a[1];
            else if (a[0] == EGL_WORK_AREA_WIDTH_RISCOS) { fake_gpu_wa = 1; fake_gpu_wa_w = a[1]; }
            else if (a[0] == EGL_WORK_AREA_HEIGHT_RISCOS) fake_gpu_wa_h = a[1];
        }
        fake_gpu_surfaces++;
        fake_gpu_win = (int)(long)w;
        return (EGLSurface)3;
    }
    int rw = 0, rh = 0;
    fake_render_buffer = 0;
    fake_surf_scale = 1;
    fake_wa[0] = fake_wa[1] = fake_wa[2] = fake_wa[3] = -1;
    for (; a && *a != EGL_NONE; a += 2) {
        if (a[0] == EGL_RENDER_BUFFER) fake_render_buffer = a[1];
        if (a[0] >= EGL_WORK_AREA_X_RISCOS && a[0] <= EGL_WORK_AREA_HEIGHT_RISCOS)
            fake_wa[a[0] - EGL_WORK_AREA_X_RISCOS] = a[1];
        if (a[0] == EGL_WINDOW_SCALE_RISCOS) fake_surf_scale = a[1];
        if (a[0] == EGL_RENDER_WIDTH_RISCOS) rw = a[1];
        if (a[0] == EGL_RENDER_HEIGHT_RISCOS) rh = a[1];
    }
    if ((rw || rh) && (!fake_render_size_ok || fake_wa[2] <= 0 || rw < 1 || rh < 1 || fake_surf_scale != 1)) {
        fake_egl_error = EGL_BAD_ATTRIBUTE;
        return EGL_NO_SURFACE;
    }
    if (mem) return EGL_NO_SURFACE;                   /* the fake keeps one surface */
    fake_render_w = rw;
    fake_render_h = rh;
    fake_surfaces++;
    if ((long)w == -1)          { fake_surf_w = fake_scr_w; fake_surf_h = fake_scr_h; }
    else if (rw)                { fake_surf_w = rw; fake_surf_h = rh; }   /* (shown fake_wa[2] x fake_wa[3]) */
    else if (fake_wa[2] > 0)    { fake_surf_w = fake_wa[2]; fake_surf_h = fake_wa[3]; }
    else                        { fake_surf_w = fake_win_w; fake_surf_h = fake_win_h; }
    fake_surf_pitch = fake_surf_w * 4;
    mem = calloc(fake_surf_pitch, fake_surf_h);
    memset(mem, 0x55, fake_surf_pitch * fake_surf_h);   /* not black: borders must be drawn */
    return (EGLSurface)2;
}
EGLBoolean eglDestroySurface(EGLDisplay d, EGLSurface s)
{
    if (s == (EGLSurface)3) { fake_gpu_surfaces--; fake_gpu_win = 0; return EGL_TRUE; }
    free(mem); mem = NULL; fake_surfaces--; return EGL_TRUE;
}
EGLBoolean eglSwapInterval(EGLDisplay d, EGLint i) { fake_swap_interval = i; return EGL_TRUE; }
/* riscos-mesa 20.3.5-33's late presents (EGL_PRESENT_LATE_RISCOS) on the GPU's surface */
int fake_gpu_late;
EGLBoolean eglSurfaceAttrib(EGLDisplay d, EGLSurface s, EGLint attr, EGLint v)
{
    if (s != (EGLSurface)3 || attr != 0x3FEF)
        return EGL_FALSE;
    fake_gpu_late = v;
    return EGL_TRUE;
}
EGLBoolean eglLockSurfaceKHR(EGLDisplay d, EGLSurface s, const EGLint *a)
{
    if (fake_locked) return EGL_FALSE;
    fake_locked = 1; return EGL_TRUE;
}
EGLBoolean eglUnlockSurfaceKHR(EGLDisplay d, EGLSurface s) { fake_locked = 0; return EGL_TRUE; }
EGLBoolean eglQuerySurface(EGLDisplay d, EGLSurface s, EGLint attr, EGLint *v)
{
    if (s == (EGLSurface)3) {
        if (fake_gpu_wa) {                            /* (a work area surface: its own size) */
            fake_gpu_w = fake_gpu_wa_w * fake_gpu_scale;
            fake_gpu_h = fake_gpu_wa_h * fake_gpu_scale;
        } else if (fake_gpu_size)                     /* (the window's size now: a visible-area surface follows it) */
            fake_gpu_size(fake_gpu_win, &fake_gpu_w, &fake_gpu_h);
        *v = attr == EGL_WIDTH ? fake_gpu_w / fake_gpu_scale : attr == EGL_HEIGHT ? fake_gpu_h / fake_gpu_scale :
             attr == 0x3FFD ? (fake_present && (!fake_gpu_wa || fake_present_wa) ? EGL_TRUE : EGL_FALSE) : 0;   /* (EGL_PRESENT_RISCOS) */
        return EGL_TRUE;
    }
    switch (attr) {
    case EGL_BITMAP_POINTER_KHR: *v = fake_locked ? (EGLint)(long)mem : 0; break;
    case EGL_BITMAP_PITCH_KHR:   *v = fake_surf_pitch; break;
    case EGL_WIDTH:              *v = fake_surf_w; break;
    case EGL_HEIGHT:             *v = fake_surf_h; break;
    case 0x3FFD:                 *v = fake_lock_present ? EGL_TRUE : EGL_FALSE; break;   /* (EGL_PRESENT_RISCOS) */
    case EGL_BITMAP_PIXEL_BLUE_OFFSET_KHR: *v = fake_visual == 0x4000 ? 0 : 16; break;
    default:                     *v = 0;
    }
    return EGL_TRUE;
}
EGLBoolean eglQuerySurface64KHR(EGLDisplay d, EGLSurface s, EGLint attr, EGLAttribKHR *v)
{
    *v = attr == EGL_BITMAP_POINTER_KHR && fake_locked ? (EGLAttribKHR)mem : 0;
    return EGL_TRUE;
}
EGLBoolean eglSwapBuffers(EGLDisplay d, EGLSurface s)
{
    if (s == (EGLSurface)3) { fake_gpu_swaps++; return EGL_TRUE; }
    if (fake_locked) return EGL_FALSE;
    fake_swaps++;
    free(fake_shown);
    fake_shown = malloc(fake_surf_pitch * fake_surf_h);
    memcpy(fake_shown, mem, fake_surf_pitch * fake_surf_h);
    return EGL_TRUE;
}
EGLBoolean eglRedrawWindowRISCOS(EGLDisplay d, int *block) { fake_egl_redraws++; return EGL_TRUE; }
/* riscos-mesa 20.3.5-13: whether a swap now would wait for the vsync */
int fake_swap_would_wait, fake_would_wait_asks;
EGLBoolean eglSwapWouldWaitRISCOS(EGLDisplay d, EGLSurface s) { fake_would_wait_asks++; return fake_swap_would_wait ? EGL_TRUE : EGL_FALSE; }
int fake_gpu_plots;
EGLBoolean eglPlotSurfaceRISCOS(EGLDisplay d, EGLSurface s, const int *block)
{
    if (s == (EGLSurface)3) { fake_gpu_plots++; return EGL_TRUE; }
    if (!mem) return EGL_FALSE;
    fake_plots++;
    return EGL_TRUE;
}

/* UnixLib's socket number -> RISC OS socket (libavformat's AcornSSL backend,
   patch 0018, refers to it; the AcornSSL SWIs themselves aren't faked here:
   tests/host/fake_acornssl.c does that for the https test) */
__attribute__((weak)) int __get_ro_socket(int fd) { return fd; }

#ifdef FAKE_EGL_ONLY
/* ffegl_video (OpenGL ES 2, tested with the real riscos-mesa in mesa/):
   counted, with the size drawn, and whether the GPU's context was current */
#include "ffegl.h"
int fake_video_draws, fake_video_bad, fake_video_w, fake_video_h, fake_video_fail, fake_videos;
struct FFEGLVideo { int dummy; };
FFEGLVideo *ffegl_video_new(void)
{
    static FFEGLVideo one;
    if (fake_video_fail || !fake_ctx_current) return NULL;
    fake_videos++;
    return &one;
}
int ffegl_video_draw(FFEGLVideo *g, ReelCore *v, int sw, int sh, int flags)
{
    int fw, fh;
    if (!g || !fake_ctx_current) { fake_video_bad++; return -22; }
    if (reelcore_frame_size(v, &fw, &fh) < 0) return -11;   /* (AVERROR(EAGAIN)) */
    fake_video_draws++;
    fake_video_w = sw;
    fake_video_h = sh;
    return 0;
}
void ffegl_video_free(FFEGLVideo *g) { if (!fake_ctx_current) fake_video_bad++; fake_videos--; }
/* the decoder's pictures in place: not here (tested in ffegl_yuv_test);
   let_go counted, with the context current */
int fake_video_let_gos;
int ffegl_video_use_images(FFEGLVideo *g, void *dpy) { (void)g; (void)dpy; return 0; }
void ffegl_video_let_go(FFEGLVideo *g) { if (!g || !fake_ctx_current) fake_video_bad++; fake_video_let_gos++; }
void ffegl_video_counts(const FFEGLVideo *g, FFEGLVideoCounts *c) { (void)g; memset(c, 0, sizeof(*c)); }
#endif
