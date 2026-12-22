/*
 * ffegl_video.c - reelcore's pictures drawn with OpenGL ES 2: the frame's
 * Y, Cb and Cr planes uploaded as three textures, turned into RGB and
 * scaled by the GPU (a fragment shader) into the current context's
 * surface. For a window the GPU itself shows (riscos-mesa's GPU present):
 * nothing of the picture is converted or scaled by the processor.
 *
 * Or, with ffegl_video_use_images, the hardware decoder's picture read
 * where the decoder wrote it: an EGLImage over its block of memory
 * (riscos-mesa's EGL_RISCOS_image_memory_yuv; reelcore_hw_yuv), bound for
 * each new picture (each bind converts it again: the decoder reuses its
 * blocks), the picture held until the GPU's fence after the draw has
 * passed. No copy by the processor at all. Anything that can't (another
 * decoder, the stats panel over the picture, an image refused) is
 * uploaded as before.
 *
 * See ffegl.h. Part of riscos-ffmpeg. LGPL 2.1 or later.
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_riscos.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "libavutil/error.h"
#include "libavutil/log.h"
#include "libavutil/mem.h"
#include "libavutil/time.h"
#include "ffegl.h"

/* Frames bigger than this are halved (once or more, as for the overlay)
   before they're uploaded, when the picture is shown no bigger than half
   their size: uploading a 4K frame is 12 MB a picture, and a window
   seldom shows more than HD. */
#define FFV_HALVE_PIXELS (1920L * 1088 * 11 / 10)

#define FFV_IMAGES 16                   /* images kept: one a decoder block (the VPU has about 10) */
#define FFV_HELD 4                      /* pictures drawn whose fences haven't passed yet */
#define FFV_PRESENT_RETRY 2000000        /* a refused present asked for again after this long (us) */
#define FFV_FOURCC_YU12 0x32315559      /* DRM_FORMAT_YUV420: 'Y' 'U' '1' '2' */

/* riscos-mesa's eglPresentImageRISCOS (20.3.5-32test13): a YUV image shown
   as the surface's picture, scaled to it, with no GL draw */
typedef EGLBoolean (EGLAPIENTRYP FFVPresentImage)(EGLDisplay dpy, EGLSurface surface, EGLImageKHR image);

/* an EGLImage over one of the decoder's blocks, as reelcore_hw_yuv described it */
typedef struct {
    EGLImageKHR img;
    ReelCoreHwYuv y;
    unsigned used;                      /* when last bound (the least recently used one goes) */
} FFVImage;

/* a picture drawn: held (reelcore_hold) until its fence has passed */
typedef struct {
    void *held;
    EGLSyncKHR sync;
} FFVHeld;

struct FFEGLVideo {
    GLuint prog, tex[3], buf;
    GLint loc_pos, loc_tc, loc_off, loc_mat;
    int tw, th;                         /* the textures' size (luma; chroma is half, rounded up) */
    uint8_t *planes[3];                 /* the frame's planes, packed (each row exactly its width) */
    int colour;                         /* REELCORE_YUV_* of the planes */
    /* the decoder's pictures read in place (ffegl_video_use_images) */
    EGLDisplay dpy;                     /* EGL_NO_DISPLAY: not used */
    PFNEGLCREATEIMAGEKHRPROC create_image;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC target;
    PFNEGLCREATESYNCKHRPROC create_sync;          /* (NULL: no EGL_KHR_fence_sync, glFinish instead) */
    PFNEGLDESTROYSYNCKHRPROC destroy_sync;
    PFNEGLCLIENTWAITSYNCKHRPROC wait_sync;
    FFVPresentImage present_image;   /* (NULL: none, the GL draw always) */
    EGLSurface present_refused;         /* the surface it was last refused for ... */
    int64_t present_retry;              /* ... tried again there from this time (us), on another at once */
    void *shown;                        /* the picture last presented: held while redraws may show it again */
    void *replaced;                     /* the one presented before a GL frame: held until the next draw, as
                                           with late presents (EGL_PRESENT_LATE_RISCOS) it can be read until
                                           the GL frame's swap returns */
    GLuint ext_prog, ext_tex;
    GLint ext_pos, ext_tc;
    FFVImage img[FFV_IMAGES];
    int nimg;
    unsigned clock;
    FFVHeld held[FFV_HELD];             /* oldest first */
    int nheld;
    ReelCore *v;                        /* the player the images and held pictures are from */
    int size[2];                        /* the decoder's pictures' size, as last described */
    int refused;                        /* an image refused for this player and size: uploads until another */
    FFEGLVideoCounts counts;
};

static const char vs_src[] =
    "attribute vec2 pos;\n"
    "attribute vec2 tc;\n"
    "varying vec2 v_tc;\n"
    "void main() { v_tc = tc; gl_Position = vec4(pos, 0.0, 1.0); }\n";

/* rgb = mat * (yuv - off): the matrix and offsets for BT.601 or 709, video
   range (16-235, 16-240) or full range (ffegl_video_coeffs) */
static const char fs_src[] =
    "precision mediump float;\n"
    "varying vec2 v_tc;\n"
    "uniform sampler2D ty, tu, tv;\n"
    "uniform vec3 off;\n"
    "uniform mat3 mat;\n"
    "void main() {\n"
    "  vec3 yuv = vec3(texture2D(ty, v_tc).r, texture2D(tu, v_tc).r, texture2D(tv, v_tc).r) - off;\n"
    "  gl_FragColor = vec4(clamp(mat * yuv, 0.0, 1.0), 1.0);\n"
    "}\n";

/* the picture from an EGLImage: riscos-mesa has turned it into RGB */
static const char fs_ext_src[] =
    "#extension GL_OES_EGL_image_external : require\n"
    "precision mediump float;\n"
    "varying vec2 v_tc;\n"
    "uniform samplerExternalOES t;\n"
    "void main() { gl_FragColor = vec4(texture2D(t, v_tc).rgb, 1.0); }\n";

void ffegl_video_coeffs(int colour, float off[3], float mat[9])
{
    /* Kr, Kb: BT.601 0.299, 0.114; BT.709 0.2126, 0.0722 */
    double kr = colour & REELCORE_YUV_709 ? 0.2126 : 0.299, kb = colour & REELCORE_YUV_709 ? 0.0722 : 0.114;
    double kg = 1 - kr - kb, ys, cs;
    if (colour & REELCORE_YUV_FULL) {
        ys = 1;
        cs = 1;
        off[0] = 0;
    } else {
        ys = 255.0 / 219;
        cs = 255.0 / 224;
        off[0] = 16 / 255.0f;
    }
    off[1] = off[2] = 128 / 255.0f;
    /* column-major (GL's mat3): columns Y, Cb, Cr; rows R, G, B */
    mat[0] = (float)ys;  mat[1] = (float)ys;  mat[2] = (float)ys;
    mat[3] = 0;
    mat[4] = (float)(-cs * 2 * (1 - kb) * kb / kg);
    mat[5] = (float)(cs * 2 * (1 - kb));
    mat[6] = (float)(cs * 2 * (1 - kr));
    mat[7] = (float)(-cs * 2 * (1 - kr) * kr / kg);
    mat[8] = 0;
}

static GLuint shader(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    GLint ok = 0;
    if (!s)
        return 0;
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = "";
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        av_log(NULL, AV_LOG_ERROR, "ffegl: a shader didn't compile: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

/* the vertex shader with fs_src: the program, or 0 */
static GLuint link(const char *fs_src_)
{
    GLuint vs = shader(GL_VERTEX_SHADER, vs_src), fs = vs ? shader(GL_FRAGMENT_SHADER, fs_src_) : 0, prog = 0;
    GLint ok = 0;
    if (fs && (prog = glCreateProgram()) != 0) {
        glAttachShader(prog, vs);
        glAttachShader(prog, fs);
        glLinkProgram(prog);
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    }
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    if (!ok && prog) {
        glDeleteProgram(prog);
        prog = 0;
    }
    return prog;
}

FFEGLVideo *ffegl_video_new(void)
{
    FFEGLVideo *g = av_mallocz(sizeof(*g));
    if (!g)
        return NULL;
    g->dpy = EGL_NO_DISPLAY;
    if (!(g->prog = link(fs_src))) {
        av_log(NULL, AV_LOG_ERROR, "ffegl: the YUV program didn't link\n");
        av_free(g);
        return NULL;
    }
    g->loc_pos = glGetAttribLocation(g->prog, "pos");
    g->loc_tc = glGetAttribLocation(g->prog, "tc");
    g->loc_off = glGetUniformLocation(g->prog, "off");
    g->loc_mat = glGetUniformLocation(g->prog, "mat");
    glUseProgram(g->prog);
    glUniform1i(glGetUniformLocation(g->prog, "ty"), 0);
    glUniform1i(glGetUniformLocation(g->prog, "tu"), 1);
    glUniform1i(glGetUniformLocation(g->prog, "tv"), 2);
    glGenTextures(3, g->tex);
    glGenBuffers(1, &g->buf);
    g->colour = -1;
    return g;
}

/* "name" a whole word of the space-separated list s */
static int has_word(const char *s, const char *name)
{
    size_t n = strlen(name);
    for (const char *p = s; p && (p = strstr(p, name)) != NULL; p += n)
        if ((p == s || p[-1] == ' ') && (p[n] == ' ' || !p[n]))
            return 1;
    return 0;
}

int ffegl_video_use_images(FFEGLVideo *g, void *dpy_)
{
    EGLDisplay dpy = (EGLDisplay)dpy_;
    const char *egl = dpy != EGL_NO_DISPLAY ? eglQueryString(dpy, EGL_EXTENSIONS) : NULL;
    const char *gl = (const char *)glGetString(GL_EXTENSIONS);
    if (!g || g->dpy != EGL_NO_DISPLAY)
        return g && g->dpy == dpy;
    if (!egl || !gl || !has_word(egl, "EGL_RISCOS_image_memory_yuv") || !has_word(gl, "GL_OES_EGL_image_external"))
        return 0;
    g->create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    g->destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    g->target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (has_word(egl, "EGL_KHR_fence_sync")) {
        g->create_sync = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
        g->destroy_sync = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
        g->wait_sync = (PFNEGLCLIENTWAITSYNCKHRPROC)eglGetProcAddress("eglClientWaitSyncKHR");
        if (!g->destroy_sync || !g->wait_sync)
            g->create_sync = NULL;
    }
    if (!g->create_image || !g->destroy_image || !g->target || !(g->ext_prog = link(fs_ext_src)))
        return 0;
    g->present_image = (FFVPresentImage)eglGetProcAddress("eglPresentImageRISCOS");
    g->present_refused = EGL_NO_SURFACE;
    g->ext_pos = glGetAttribLocation(g->ext_prog, "pos");
    g->ext_tc = glGetAttribLocation(g->ext_prog, "tc");
    glUseProgram(g->ext_prog);
    glUniform1i(glGetUniformLocation(g->ext_prog, "t"), 0);
    glGenTextures(1, &g->ext_tex);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, g->ext_tex);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    g->dpy = dpy;
    return 1;
}

/* the oldest picture drawn let go: once its fence has passed (wait: or
   waited for). 1 if one was, else 0 */
static int let_go_oldest(FFEGLVideo *g, int wait)
{
    FFVHeld *h = &g->held[0];
    if (!g->nheld)
        return 0;
    if (h->sync != EGL_NO_SYNC_KHR) {
        EGLint r = g->wait_sync(g->dpy, h->sync, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR, wait ? EGL_FOREVER_KHR : 0);
        if (r == EGL_TIMEOUT_EXPIRED_KHR)
            return 0;
        g->destroy_sync(g->dpy, h->sync);
    }
    reelcore_let_go(h->held);
    memmove(&g->held[0], &g->held[1], (size_t)--g->nheld * sizeof(g->held[0]));
    return 1;
}

static void let_go(void **held)
{
    if (*held) {
        reelcore_let_go(*held);
        *held = NULL;
    }
}

/* a GL frame drawn instead: the picture last presented let go at the next
   draw, after the program's swap (g->replaced is already let go there) */
static void replace_shown(FFEGLVideo *g)
{
    if (g->shown) {
        g->replaced = g->shown;
        g->shown = NULL;
    }
}

/* every image destroyed and every picture let go, in that order: a late
   present still reading one is waited for by eglDestroyImageKHR */
static void forget_images(FFEGLVideo *g)
{
    while (let_go_oldest(g, 1))
        ;
    for (int i = 0; i < g->nimg; i++)
        g->destroy_image(g->dpy, g->img[i].img);
    g->nimg = 0;
    let_go(&g->shown);
    let_go(&g->replaced);
    g->refused = 0;
}

void ffegl_video_let_go(FFEGLVideo *g)
{
    if (g && g->dpy != EGL_NO_DISPLAY) {
        forget_images(g);
        g->v = NULL;
    }
}

void ffegl_video_counts(const FFEGLVideo *g, FFEGLVideoCounts *c)
{
    if (g)
        *c = g->counts;
    else
        memset(c, 0, sizeof(*c));
}

void ffegl_video_free(FFEGLVideo *g)
{
    if (!g)
        return;
    if (g->dpy != EGL_NO_DISPLAY) {
        forget_images(g);
        glDeleteTextures(1, &g->ext_tex);
        glDeleteProgram(g->ext_prog);
    }
    glDeleteTextures(3, g->tex);
    glDeleteBuffers(1, &g->buf);
    glDeleteProgram(g->prog);
    for (int i = 0; i < 3; i++)
        av_free(g->planes[i]);
    av_free(g);
}

/* the size the frame is uploaded at: its own, or halved while it's over
   FFV_HALVE_PIXELS and the picture is shown at half that or less */
static void upload_size(int fw, int fh, int rw, int rh, int *uw, int *uh)
{
    fw &= ~1;
    fh &= ~1;
    while ((long)fw * fh > FFV_HALVE_PIXELS && fw / 2 >= rw && fh / 2 >= rh && fw >= 4 && fh >= 4) {
        fw = fw / 2 & ~1;
        fh = fh / 2 & ~1;
    }
    *uw = fw;
    *uh = fh;
}

static void tex_params(void)
{
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

/* the bars black (unless left alone), the viewport the picture's
   rectangle (GL's y counts from the bottom), the quad drawn with prog
   (pos and tc its attributes); the viewport the whole surface again */
static void draw_quad(FFEGLVideo *g, GLuint prog, GLint pos, GLint tc, int sw, int sh, int flags,
                      int x, int y, int rw, int rh)
{
    /* x, y, s, t: the picture's top row is t = 0 */
    static const GLfloat quad[16] = { -1, -1, 0, 1,   1, -1, 1, 1,   -1, 1, 0, 0,   1, 1, 1, 0 };
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glViewport(0, 0, sw, sh);
    if (!(flags & REELCORE_NO_BORDERS) && (rw < sw || rh < sh)) {
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glViewport(x, sh - y - rh, rw, rh);
    glUseProgram(prog);
    glBindBuffer(GL_ARRAY_BUFFER, g->buf);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glVertexAttribPointer(pos, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), (const void *)0);
    glVertexAttribPointer(tc, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), (const void *)(2 * sizeof(GLfloat)));
    glEnableVertexAttribArray(pos);
    glEnableVertexAttribArray(tc);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(pos);
    glDisableVertexAttribArray(tc);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glViewport(0, 0, sw, sh);
}

/* the image over the block y describes (made the first time, the least
   recently used one destroyed if all are in use), or EGL_NO_IMAGE_KHR if
   EGL refuses it */
static EGLImageKHR image_for(FFEGLVideo *g, const ReelCoreHwYuv *y)
{
    FFVImage *m = NULL;
    for (int i = 0; i < g->nimg; i++)
        if (!memcmp(&g->img[i].y, y, sizeof(*y))) {
            g->img[i].used = ++g->clock;
            return g->img[i].img;
        }
    if (g->nimg == FFV_IMAGES) {
        while (let_go_oldest(g, 1))             /* (the GPU finished with them all before one goes) */
            ;
        m = &g->img[0];
        for (int i = 1; i < g->nimg; i++)
            if (g->img[i].used < m->used)
                m = &g->img[i];
        g->destroy_image(g->dpy, m->img);
    } else
        m = &g->img[g->nimg++];
    {
        const EGLint at[] = {
            EGL_WIDTH, y->w, EGL_HEIGHT, y->h,
            EGL_LINUX_DRM_FOURCC_EXT, FFV_FOURCC_YU12,
            EGL_DMA_BUF_PLANE0_OFFSET_EXT, (EGLint)y->offset[0], EGL_DMA_BUF_PLANE0_PITCH_EXT, y->pitch[0],
            EGL_DMA_BUF_PLANE1_OFFSET_EXT, (EGLint)y->offset[1], EGL_DMA_BUF_PLANE1_PITCH_EXT, y->pitch[1],
            EGL_DMA_BUF_PLANE2_OFFSET_EXT, (EGLint)y->offset[2], EGL_DMA_BUF_PLANE2_PITCH_EXT, y->pitch[2],
            EGL_YUV_COLOR_SPACE_HINT_EXT, y->colour & REELCORE_YUV_709 ? EGL_ITU_REC709_EXT : EGL_ITU_REC601_EXT,
            EGL_SAMPLE_RANGE_HINT_EXT, y->colour & REELCORE_YUV_FULL ? EGL_YUV_FULL_RANGE_EXT : EGL_YUV_NARROW_RANGE_EXT,
            EGL_NONE };
        m->img = g->create_image(g->dpy, EGL_NO_CONTEXT, EGL_MEMORY_RISCOS, (EGLClientBuffer)y->base, at);
    }
    if (m->img == EGL_NO_IMAGE_KHR) {
        *m = g->img[--g->nimg];                 /* (the slot given back) */
        return EGL_NO_IMAGE_KHR;
    }
    m->y = *y;
    m->used = ++g->clock;
    return m->img;
}

/* The picture from the decoder's own memory: 0 drawn, AVERROR(ENOSYS)
   not here (draw it the usual way), or another AVERROR */
static int draw_image(FFEGLVideo *g, ReelCore *v, int sw, int sh, int flags)
{
    ReelCoreHwYuv y;
    EGLImageKHR img;
    int x, yy, rw, rh, r;
    if (v != g->v) {                            /* (another player: its pictures let go, its images gone) */
        forget_images(g);
        g->v = v;
    }
    while (let_go_oldest(g, 0))                 /* (those the GPU has finished with) */
        ;
    memset(&y, 0, sizeof(y));
    if ((r = reelcore_hw_yuv(v, &y)) < 0)
        return r;
    if (y.w != g->size[0] || y.h != g->size[1]) {   /* (the stream's size changed: the decoder may have made its
                                                        blocks again, so none of the images is any use) */
        forget_images(g);
        g->size[0] = y.w;
        g->size[1] = y.h;
    }
    if (g->refused)
        return AVERROR(ENOSYS);
    if (reelcore_place(v, sw, sh, flags, &x, &yy, &rw, &rh) < 0)
        return AVERROR(EAGAIN);
    if (!(img = image_for(g, &y))) {
        av_log(NULL, AV_LOG_WARNING, "ffegl: the decoder's picture (%dx%d at %p) refused as an EGL image "
               "(EGL error 0x%x): uploaded instead\n", y.w, y.h, y.base, eglGetError());
        g->counts.image_refusals++;
        g->refused = 1;
        return AVERROR(ENOSYS);
    }
    /* the picture fills the surface: EGL presents the image itself (the
       ARMX6's GC320 straight into the screen): no GL draw, no copies */
    if (g->present_image && !x && !yy && rw == sw && rh == sh) {
        EGLSurface surf = eglGetCurrentSurface(EGL_DRAW);
        if (surf != EGL_NO_SURFACE && (surf != g->present_refused || av_gettime_relative() >= g->present_retry)) {
            if (g->present_image(g->dpy, surf, img)) {
                void *held = reelcore_hold(v);   /* (in the screen when it returns; held for redraws) */
                let_go(&g->shown);              /* (with late presents, the last present has finished too) */
                g->shown = held;
                g->counts.presents++;
                return FFEGL_VIDEO_PRESENTED;
            }
            g->present_refused = surf;      /* (not now: the GL draw, and asked again in a while) */
            g->present_retry = av_gettime_relative() + FFV_PRESENT_RETRY;
            g->counts.present_refusals++;
        }
    }
    if (g->nheld == FFV_HELD)                   /* (the GPU behind: wait for the oldest) */
        let_go_oldest(g, 1);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, g->ext_tex);
    g->target(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)img);   /* (a new picture: converted again) */
    draw_quad(g, g->ext_prog, g->ext_pos, g->ext_tc, sw, sh, flags, x, yy, rw, rh);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    {
        FFVHeld *h = &g->held[g->nheld];
        if (!(h->held = reelcore_hold(v)))
            return AVERROR(ENOMEM);
        h->sync = g->create_sync ? g->create_sync(g->dpy, EGL_SYNC_FENCE_KHR, NULL) : EGL_NO_SYNC_KHR;
        if (h->sync == EGL_NO_SYNC_KHR) {       /* (no fences: done before it's let go) */
            glFinish();
            reelcore_let_go(h->held);
        } else
            g->nheld++;
    }
    replace_shown(g);                           /* (the swap shows this frame now, not the presented one) */
    g->counts.images++;
    return glGetError() == GL_NO_ERROR ? 0 : AVERROR_EXTERNAL;
}

int ffegl_video_draw(FFEGLVideo *g, ReelCore *v, int sw, int sh, int flags)
{
    int fw, fh, uw, uh, x, y, rw, rh, colour = 0, ret;
    int cw, ch;
    if (!g || sw < 1 || sh < 1)
        return AVERROR(EINVAL);
    let_go(&g->replaced);                       /* (the last GL frame's swap has returned) */
    if (g->dpy != EGL_NO_DISPLAY && (ret = draw_image(g, v, sw, sh, flags)) != AVERROR(ENOSYS))
        return ret;
    if (reelcore_frame_size(v, &fw, &fh) < 0 || reelcore_place(v, sw, sh, flags, &x, &y, &rw, &rh) < 0)
        return AVERROR(EAGAIN);
    upload_size(fw, fh, rw, rh, &uw, &uh);
    if (uw < 2 || uh < 2)
        return AVERROR(EAGAIN);
    cw = (uw + 1) / 2;
    ch = (uh + 1) / 2;
    if (uw != g->tw || uh != g->th) {   /* a new size: the planes and textures made again */
        for (int i = 0; i < 3; i++) {
            av_freep(&g->planes[i]);
            if (!(g->planes[i] = av_malloc(i ? (size_t)cw * ch : (size_t)uw * uh)))
                return AVERROR(ENOMEM);
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        for (int i = 0; i < 3; i++) {
            glBindTexture(GL_TEXTURE_2D, g->tex[i]);
            tex_params();
            glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, i ? cw : uw, i ? ch : uh, 0, GL_LUMINANCE,
                         GL_UNSIGNED_BYTE, NULL);
        }
        g->tw = uw;
        g->th = uh;
    }
    {
        const int pitch[3] = { uw, cw, cw };
        if ((ret = reelcore_draw_yuv420(v, g->planes, pitch, uw, uh, &colour)) < 0)
            return ret;
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    for (int i = 0; i < 3; i++) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, g->tex[i]);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, i ? cw : uw, i ? ch : uh, GL_LUMINANCE, GL_UNSIGNED_BYTE,
                        g->planes[i]);
    }
    glActiveTexture(GL_TEXTURE0);
    glUseProgram(g->prog);
    if (colour != g->colour) {
        float off[3], mat[9];
        ffegl_video_coeffs(colour, off, mat);
        glUniform3fv(g->loc_off, 1, off);
        glUniformMatrix3fv(g->loc_mat, 1, GL_FALSE, mat);
        g->colour = colour;
    }
    draw_quad(g, g->prog, g->loc_pos, g->loc_tc, sw, sh, flags, x, y, rw, rh);
    replace_shown(g);
    g->counts.uploads++;
    return glGetError() == GL_NO_ERROR ? 0 : AVERROR_EXTERNAL;
}
