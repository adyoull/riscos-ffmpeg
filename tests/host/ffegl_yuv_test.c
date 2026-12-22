/*
 * ffegl_yuv_test: ffegl_video's pictures read where the hardware decoder
 * wrote them (ffegl_video_use_images, riscos-mesa's
 * EGL_RISCOS_image_memory_yuv), with fake EGL and GL and a stand-in
 * reelcore that hands out pictures from 10 decoder blocks in turn, as the
 * ARMX6's VPU does:
 *   1. used only where EGL lists the extension and GL samples external images;
 *   2. one image a block, made once (16 kept), with the block's planes,
 *      pitches and colours as attributes; bound again for every picture
 *      (each bind converts: the block has a new picture);
 *   3. each picture held until its fence has passed, never longer than 4
 *      pictures (then the oldest waited for); without fences, glFinish
 *      and let go at once;
 *   4. a picture reelcore can't describe (another decoder, the panel over
 *      it) uploaded as before; an image EGL refuses: uploads until another
 *      player, which tries again;
 *   5. a block given back and claimed again (a new id) is a new image;
 *   6. ffegl_video_let_go and _free let every picture go (after its fence)
 *      and destroy the images.
 * Part of riscos-ffmpeg. LGPL 2.1 or later.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_riscos.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include "ffegl.h"

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); bad = 1; } } while (0)

/* ------------------------------------------------------------ the stand-in reelcore */

#define BLOCKS 10
#define BLOCK_SIZE (1280 * 720 * 3 / 2 + 8192)
static uint8_t *blocks[BLOCKS];
static unsigned block_id[BLOCKS];
static int cur_block, hw_ok = 1, colour;    /* hw_ok 0: reelcore_hw_yuv says ENOSYS */
static int holds[BLOCKS], max_holds_seen, uploads_drawn, lets_early;
static ReelCore *the_v;                      /* (a pointer only: never looked into) */

int reelcore_frame_size(const ReelCore *v, int *w, int *h) { (void)v; *w = 1280; *h = 720; return 0; }
static int place_bars;                       /* the picture placed with bars (not filling the surface) */
int reelcore_place(const ReelCore *v, int sw, int sh, int flags, int *x, int *y, int *w, int *h)
{
    (void)v; (void)flags;
    *x = 0; *y = place_bars; *w = sw; *h = sh - 2 * place_bars;
    return 0;
}
static int small;                            /* the stream's size changed: 640x360 pictures in the blocks */
static int64_t now_us = 1000000;             /* (run.sh wraps av_gettime_relative) */
int64_t __wrap_av_gettime_relative(void);
int64_t __wrap_av_gettime_relative(void) { return now_us; }
int reelcore_hw_yuv(ReelCore *v, ReelCoreHwYuv *y)
{
    (void)v;
    if (!hw_ok)
        return -38;                          /* AVERROR(ENOSYS) */
    y->base = blocks[cur_block];
    y->size = BLOCK_SIZE;
    y->id = block_id[cur_block];
    y->offset[0] = 0;
    y->offset[1] = 1280 * 720;
    y->offset[2] = 1280 * 720 + 640 * 360;
    y->pitch[0] = 1280;
    y->pitch[1] = y->pitch[2] = 640;
    y->w = small ? 640 : 1280;
    y->h = small ? 360 : 720;
    y->colour = colour;
    y->cached = 0;
    return 0;
}
/* a held picture: which block (+1, so never NULL) */
void *reelcore_hold(ReelCore *v)
{
    int n = 0;
    (void)v;
    holds[cur_block]++;
    for (int i = 0; i < BLOCKS; i++)
        n += holds[i];
    if (n > max_holds_seen)
        max_holds_seen = n;
    return (void *)(intptr_t)(cur_block + 1);
}
static int fence_passed(int block);
void reelcore_let_go(void *held)
{
    int b = (int)(intptr_t)held - 1;
    if (!fence_passed(b))
        lets_early++;                        /* let go while the GPU may still read it */
    holds[b]--;
}
int reelcore_draw_yuv420(ReelCore *v, uint8_t *const planes[3], const int pitch[3], int w, int h, int *c)
{
    (void)v; (void)planes; (void)pitch; (void)w; (void)h;
    if (c)
        *c = 0;
    uploads_drawn++;
    return 0;
}

/* ------------------------------------------------------------ fake EGL */

static const char *egl_ext = "EGL_KHR_image_base EGL_RISCOS_image_memory EGL_RISCOS_image_memory_yuv EGL_KHR_fence_sync";
static const char *gl_ext = "GL_OES_EGL_image GL_OES_EGL_image_external";
static int images_live, images_made, image_refuse, binds, finishes;
static int held_destroyed;                   /* holds[watch_block] when an image was last destroyed */
static int watch_block;
static int last_attr[64];
static EGLClientBuffer last_buf;
static void *bound_image;
/* an image: which block it's over */
typedef struct { int block; unsigned id; int live; } FakeImage;
static FakeImage fimg[64];
/* fences: one a draw, with the block drawn; passed when the test says so */
typedef struct { int block, passed, live; } FakeSync;
static FakeSync fsync[256];
static int nsync, waits_forever;

const char *eglQueryString(EGLDisplay d, EGLint n) { (void)d; return n == EGL_EXTENSIONS ? egl_ext : "1.4"; }
EGLint eglGetError(void) { return EGL_BAD_MATCH; }
static EGLImageKHR create_image(EGLDisplay d, EGLContext c, EGLenum target, EGLClientBuffer buf, const EGLint *at)
{
    int n = 0, b = -1;
    (void)d;
    if (c != EGL_NO_CONTEXT || target != EGL_MEMORY_RISCOS || image_refuse)
        return EGL_NO_IMAGE_KHR;
    while (at[n] != EGL_NONE && n < 62) {
        last_attr[n] = at[n];
        last_attr[n + 1] = at[n + 1];
        n += 2;
    }
    last_attr[n] = EGL_NONE;
    last_buf = buf;
    for (int i = 0; i < BLOCKS; i++)
        if (buf == blocks[i])
            b = i;
    for (int i = 0; i < 64; i++)
        if (!fimg[i].live) {
            fimg[i] = (FakeImage){ b, block_id[b], 1 };
            images_live++;
            images_made++;
            return (EGLImageKHR)&fimg[i];
        }
    return EGL_NO_IMAGE_KHR;
}
static EGLBoolean destroy_image(EGLDisplay d, EGLImageKHR img)
{
    (void)d;
    ((FakeImage *)img)->live = 0;
    held_destroyed = holds[watch_block];
    images_live--;
    return EGL_TRUE;
}
static void target(GLenum t, GLeglImageOES img)
{
    FakeImage *m = img;
    if (t == GL_TEXTURE_EXTERNAL_OES && m && m->live && m->block == cur_block && m->id == block_id[cur_block])
        binds++;
    bound_image = img;
}
static EGLSyncKHR create_sync(EGLDisplay d, EGLenum type, const EGLint *at)
{
    (void)d; (void)at;
    if (type != EGL_SYNC_FENCE_KHR || nsync == 256)
        return EGL_NO_SYNC_KHR;
    fsync[nsync] = (FakeSync){ cur_block, 0, 1 };
    return (EGLSyncKHR)&fsync[nsync++];
}
static EGLBoolean destroy_sync(EGLDisplay d, EGLSyncKHR s) { (void)d; ((FakeSync *)s)->live = 0; return EGL_TRUE; }
static EGLint wait_sync(EGLDisplay d, EGLSyncKHR s, EGLint flags, EGLTimeKHR timeout)
{
    FakeSync *f = s;
    (void)d; (void)flags;
    if (!f->passed && timeout == EGL_FOREVER_KHR) {
        f->passed = 1;                       /* (the GPU finishes it) */
        waits_forever++;
    }
    return f->passed ? EGL_CONDITION_SATISFIED_KHR : EGL_TIMEOUT_EXPIRED_KHR;
}
/* the fence of the newest picture drawn from block b has passed (no fence
   at all: glFinish said so) */
static int fence_passed(int block)
{
    for (int i = nsync - 1; i >= 0; i--)    /* (its newest: at most 4 are held, from 10 blocks) */
        if (fsync[i].block == block)
            return fsync[i].passed;
    return 1;
}
static void pass_fences(int upto)            /* the GPU done with all but the newest 'upto' */
{
    for (int i = 0; i < nsync - upto; i++)
        fsync[i].passed = 1;
}
static int with_fences = 1;
/* eglPresentImageRISCOS: refused on refuse_surf; the picture it showed */
static int presents, present_calls, with_present;
static EGLSurface cur_surf = (EGLSurface)0x50, refuse_surf;
static int presented_block = -1;
EGLSurface eglGetCurrentSurface(EGLint which) { (void)which; return cur_surf; }
static EGLBoolean present_image(EGLDisplay d, EGLSurface s, EGLImageKHR img)
{
    FakeImage *m = img;
    (void)d;
    present_calls++;
    if (s == refuse_surf || !m || !m->live)
        return EGL_FALSE;
    presents++;
    presented_block = m->block;
    return EGL_TRUE;
}
__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *n)
{
#define P(name, fn) if (!strcmp(n, name)) return (__eglMustCastToProperFunctionPointerType)fn
    P("eglCreateImageKHR", create_image);
    P("eglDestroyImageKHR", destroy_image);
    P("glEGLImageTargetTexture2DOES", target);
    if (with_present)
        P("eglPresentImageRISCOS", present_image);
    if (with_fences) {
        P("eglCreateSyncKHR", create_sync);
        P("eglDestroySyncKHR", destroy_sync);
        P("eglClientWaitSyncKHR", wait_sync);
    }
#undef P
    return NULL;
}

/* ------------------------------------------------------------ fake GL (only what ffegl_video calls) */

static GLuint prog_used, ext_prog_seen;
static int draws_ext, draws_planes;
static GLuint last_prog;
GLuint glCreateShader(GLenum t) { (void)t; return 1; }
void glShaderSource(GLuint s, GLsizei n, const GLchar *const *src, const GLint *len)
{
    (void)s; (void)n; (void)len;
    if (strstr(src[0], "samplerExternalOES"))
        ext_prog_seen = 1;
}
void glCompileShader(GLuint s) { (void)s; }
void glGetShaderiv(GLuint s, GLenum p, GLint *v) { (void)s; (void)p; *v = 1; }
void glGetShaderInfoLog(GLuint s, GLsizei n, GLsizei *l, GLchar *log) { (void)s; (void)n; (void)l; log[0] = 0; }
void glDeleteShader(GLuint s) { (void)s; }
GLuint glCreateProgram(void) { static GLuint n = 10; return ++n; }
void glAttachShader(GLuint p, GLuint s) { (void)p; (void)s; }
void glLinkProgram(GLuint p) { last_prog = p; }
void glGetProgramiv(GLuint p, GLenum e, GLint *v) { (void)p; (void)e; *v = 1; }
void glDeleteProgram(GLuint p) { (void)p; }
GLint glGetAttribLocation(GLuint p, const GLchar *n) { (void)p; return n[0] == 'p' ? 0 : 1; }
GLint glGetUniformLocation(GLuint p, const GLchar *n) { (void)p; (void)n; return 2; }
void glUseProgram(GLuint p) { prog_used = p; }
void glUniform1i(GLint l, GLint v) { (void)l; (void)v; }
void glGenTextures(GLsizei n, GLuint *t) { for (int i = 0; i < n; i++) t[i] = 100 + i; }
void glGenBuffers(GLsizei n, GLuint *b) { for (int i = 0; i < n; i++) b[i] = 200 + i; }
void glDeleteTextures(GLsizei n, const GLuint *t) { (void)n; (void)t; }
void glDeleteBuffers(GLsizei n, const GLuint *b) { (void)n; (void)b; }
const GLubyte *glGetString(GLenum n) { return (const GLubyte *)(n == GL_EXTENSIONS ? gl_ext : "fake"); }
void glBindTexture(GLenum t, GLuint x) { (void)t; (void)x; }
void glTexParameteri(GLenum t, GLenum p, GLint v) { (void)t; (void)p; (void)v; }
void glPixelStorei(GLenum p, GLint v) { (void)p; (void)v; }
void glTexImage2D(GLenum t, GLint l, GLint f, GLsizei w, GLsizei h, GLint b, GLenum fm, GLenum ty, const void *px)
{ (void)t; (void)l; (void)f; (void)w; (void)h; (void)b; (void)fm; (void)ty; (void)px; }
void glTexSubImage2D(GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, const void *px)
{ (void)t; (void)l; (void)x; (void)y; (void)w; (void)h; (void)f; (void)ty; (void)px; }
void glActiveTexture(GLenum t) { (void)t; }
void glUniform3fv(GLint l, GLsizei n, const GLfloat *v) { (void)l; (void)n; (void)v; }
void glUniformMatrix3fv(GLint l, GLsizei n, GLboolean t, const GLfloat *v) { (void)l; (void)n; (void)t; (void)v; }
void glDisable(GLenum c) { (void)c; }
void glViewport(GLint x, GLint y, GLsizei w, GLsizei h) { (void)x; (void)y; (void)w; (void)h; }
void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { (void)r; (void)g; (void)b; (void)a; }
void glClear(GLbitfield m) { (void)m; }
void glBindBuffer(GLenum t, GLuint b) { (void)t; (void)b; }
void glBufferData(GLenum t, GLsizeiptr n, const void *d, GLenum u) { (void)t; (void)n; (void)d; (void)u; }
void glVertexAttribPointer(GLuint i, GLint n, GLenum t, GLboolean nm, GLsizei s, const void *p)
{ (void)i; (void)n; (void)t; (void)nm; (void)s; (void)p; }
void glEnableVertexAttribArray(GLuint i) { (void)i; }
void glDisableVertexAttribArray(GLuint i) { (void)i; }
static GLuint ext_prog_id;
void glDrawArrays(GLenum m, GLint f, GLsizei n)
{
    (void)m; (void)f; (void)n;
    if (prog_used == ext_prog_id) draws_ext++; else draws_planes++;
}
GLenum glGetError(void) { return GL_NO_ERROR; }
void glFinish(void) { finishes++; pass_fences(0); }

/* ------------------------------------------------------------ the checks */

static int attr(int name)
{
    for (int i = 0; last_attr[i] != EGL_NONE; i += 2)
        if (last_attr[i] == name)
            return last_attr[i + 1];
    return -1;
}

/* pictures from the blocks in turn, the GPU behind by 'lag' pictures */
static void play(FFEGLVideo *g, int pictures, int lag)
{
    for (int i = 0; i < pictures; i++) {
        cur_block = (cur_block + 1) % BLOCKS;
        ffegl_video_draw(g, the_v, 1280, 720, 0);
        pass_fences(lag);
    }
}

int main(void)
{
    FFEGLVideo *g;
    FFEGLVideoCounts c;
    the_v = (ReelCore *)&bad;
    for (int i = 0; i < BLOCKS; i++) {
        blocks[i] = aligned_alloc(4096, BLOCK_SIZE + 4096);
        block_id[i] = 100 + i;
    }

    /* 1. only where EGL and GL can */
    egl_ext = "EGL_KHR_image_base EGL_RISCOS_image_memory";            /* (no _yuv: a word, not a prefix) */
    g = ffegl_video_new();
    CHECK(g && !ffegl_video_use_images(g, (void *)1), "1. used without EGL_RISCOS_image_memory_yuv");
    ffegl_video_free(g);
    egl_ext = "EGL_KHR_image_base EGL_RISCOS_image_memory_yuvX";
    g = ffegl_video_new();
    CHECK(g && !ffegl_video_use_images(g, (void *)1), "1. used with only a longer name in the list");
    ffegl_video_free(g);
    egl_ext = "EGL_KHR_image_base EGL_RISCOS_image_memory EGL_RISCOS_image_memory_yuv EGL_KHR_fence_sync";
    gl_ext = "GL_OES_EGL_image";
    g = ffegl_video_new();
    CHECK(g && !ffegl_video_use_images(g, (void *)1), "1. used without GL_OES_EGL_image_external");
    ffegl_video_free(g);
    gl_ext = "GL_OES_EGL_image GL_OES_EGL_image_external";
    ext_prog_seen = 0;
    g = ffegl_video_new();
    {
        GLuint before = last_prog;
        int on = ffegl_video_use_images(g, (void *)1);
        ext_prog_id = last_prog;
        CHECK(on && ext_prog_seen && ext_prog_id != before, "1. not used with both (on %d, external sampler %d)",
              on, ext_prog_seen);
    }
    printf("  1. used only where EGL lists EGL_RISCOS_image_memory_yuv and GL samples external images\n");

    /* 2, 3: 30 pictures from 10 blocks, the GPU two pictures behind */
    play(g, 30, 2);
    ffegl_video_counts(g, &c);
    printf("  2. 30 pictures from 10 blocks: %d images made, %d bound to their own block's image, %d drawn from "
           "images, %d uploaded\n", images_made, binds, draws_ext, uploads_drawn);
    CHECK(images_made == BLOCKS && images_live == BLOCKS, "2. %d images made, %d live (want one a block, %d)",
          images_made, images_live, BLOCKS);
    CHECK(binds == 30 && draws_ext == 30 && c.images == 30 && !uploads_drawn && !c.uploads,
          "2. %d bound, %d drawn from images, %u counted, %d uploaded (want each picture bound again and drawn)",
          binds, draws_ext, c.images, uploads_drawn);
    {   /* the same block twice running (a new picture in it each time): bound again */
        int b0 = binds;
        ffegl_video_draw(g, the_v, 1280, 720, 0);
        ffegl_video_draw(g, the_v, 1280, 720, 0);
        pass_fences(0);
        CHECK(binds == b0 + 2, "2. the same block drawn twice: bound %d times (want 2: each bind converts the new "
              "picture)", binds - b0);
    }
    cur_block = 3;
    block_id[3] = 500;                                   /* (a new image, to look at its attributes) */
    colour = REELCORE_YUV_709;
    ffegl_video_draw(g, the_v, 1280, 720, 0);
    CHECK(last_buf == blocks[3] && attr(EGL_WIDTH) == 1280 && attr(EGL_HEIGHT) == 720 &&
          attr(EGL_LINUX_DRM_FOURCC_EXT) == 0x32315559 && attr(EGL_DMA_BUF_PLANE0_OFFSET_EXT) == 0 &&
          attr(EGL_DMA_BUF_PLANE0_PITCH_EXT) == 1280 && attr(EGL_DMA_BUF_PLANE1_OFFSET_EXT) == 1280 * 720 &&
          attr(EGL_DMA_BUF_PLANE1_PITCH_EXT) == 640 && attr(EGL_DMA_BUF_PLANE2_OFFSET_EXT) == 1280 * 720 + 640 * 360 &&
          attr(EGL_DMA_BUF_PLANE2_PITCH_EXT) == 640 && attr(EGL_YUV_COLOR_SPACE_HINT_EXT) == EGL_ITU_REC709_EXT &&
          attr(EGL_SAMPLE_RANGE_HINT_EXT) == EGL_YUV_NARROW_RANGE_EXT,
          "2. the image's attributes (BT.709, video range; the planes and pitches) aren't the block's");
    printf("  2. the attributes: I420 (YU12), the planes' offsets and pitches, BT.709, video range\n");
    /* 5. a new id for block 3: a new image (made just above), not the old one */
    CHECK(images_made == BLOCKS + 1, "5. block 3 claimed again (new id): %d images made (want %d)", images_made,
          BLOCKS + 1);
    colour = 0;
    printf("  5. a block given back and claimed again (another id) is a new image\n");
    CHECK(!lets_early, "3. %d pictures let go before their fence had passed", lets_early);
    CHECK(max_holds_seen <= 4 && max_holds_seen >= 2, "3. %d pictures held at once (want 2-4 with the GPU 2 behind)",
          max_holds_seen);
    /* the GPU stuck: no more than 4 held, the oldest waited for */
    max_holds_seen = 0;
    waits_forever = 0;
    play(g, 8, 1000);
    CHECK(max_holds_seen <= 4 && waits_forever >= 4 && !lets_early,
          "3. with the GPU stuck: %d held at once, %d waited for, %d let go early", max_holds_seen, waits_forever,
          lets_early);
    printf("  3. each picture held until its fence passed, never more than 4 (then the oldest waited for)\n");

    /* 6. let go: every picture (after its fence), every image */
    ffegl_video_let_go(g);
    {
        int held = 0;
        for (int i = 0; i < BLOCKS; i++)
            held += holds[i];
        CHECK(!held && !images_live && !lets_early, "6. let go: %d still held, %d images live, %d let go early", held,
              images_live, lets_early);
    }
    printf("  6. ffegl_video_let_go: every picture let go after its fence, every image destroyed\n");

    /* 4. one reelcore can't describe: uploaded; an image refused: uploads until another player */
    hw_ok = 0;
    uploads_drawn = 0;
    play(g, 3, 0);
    CHECK(uploads_drawn == 3, "4. not described: %d uploaded (want 3)", uploads_drawn);
    hw_ok = 1;
    image_refuse = 1;
    uploads_drawn = 0;
    images_made = 0;
    play(g, 5, 0);
    ffegl_video_counts(g, &c);
    CHECK(uploads_drawn == 5 && c.image_refusals == 1, "4. refused: %d uploaded, %u refusals (want 5, 1: asked once)",
          uploads_drawn, c.image_refusals);
    image_refuse = 0;
    play(g, 3, 0);
    CHECK(uploads_drawn == 8 && !images_made, "4. refused once: %d uploaded, %d images (want uploads for this player)",
          uploads_drawn, images_made);
    the_v = (ReelCore *)&hw_ok;                          /* another player: tried again */
    play(g, 3, 0);
    CHECK(uploads_drawn == 8 && images_made == 3, "4. another player: %d uploaded, %d images (want images again)",
          uploads_drawn, images_made);
    printf("  4. not described: uploaded; an image refused: uploads until another player, which tries again\n");
    ffegl_video_free(g);
    CHECK(!images_live, "6. free: %d images live", images_live);

    /* 3. without fences: glFinish, and let go at once */
    with_fences = 0;
    egl_ext = "EGL_RISCOS_image_memory_yuv";
    g = ffegl_video_new();
    ffegl_video_use_images(g, (void *)1);
    ext_prog_id = last_prog;
    finishes = 0;
    play(g, 5, 1000);
    {
        int held = 0;
        for (int i = 0; i < BLOCKS; i++)
            held += holds[i];
        CHECK(finishes == 5 && !held, "3. no fences: %d glFinish, %d held (want 5, 0)", finishes, held);
    }
    ffegl_video_free(g);
    printf("  3. without EGL_KHR_fence_sync: glFinish after each draw, then let go\n");
    /* 7. eglPresentImageRISCOS: the picture filling the surface presented
       (no GL draw, FFEGL_VIDEO_PRESENTED), held until the next one is shown;
       with bars, a GL draw; refused on a surface: GL there for 2 s, then
       asked again; on another surface at once; the picture held until the
       images are destroyed (which waits for a late present); a change of
       the pictures' size: every image made again */
    with_fences = 1;
    with_present = 1;
    egl_ext = "EGL_RISCOS_image_memory_yuv EGL_KHR_fence_sync";
    g = ffegl_video_new();
    ffegl_video_use_images(g, (void *)1);
    ext_prog_id = last_prog;
    the_v = (ReelCore *)&colour;
    {
        int r1, r2, d0 = draws_ext, held1, held2, r3, r4, r5, calls;
        cur_block = 1;
        r1 = ffegl_video_draw(g, the_v, 1280, 720, 0);
        held1 = holds[1];
        cur_block = 2;
        r2 = ffegl_video_draw(g, the_v, 1280, 720, 0);
        held2 = holds[1] * 10 + holds[2];
        CHECK(r1 == FFEGL_VIDEO_PRESENTED && r2 == FFEGL_VIDEO_PRESENTED && presents == 2 && draws_ext == d0 &&
              presented_block == 2, "7. presented: %d %d (want %d), %d presents, %d GL draws (want none), block %d",
              r1, r2, FFEGL_VIDEO_PRESENTED, presents, draws_ext - d0, presented_block);
        CHECK(held1 == 1 && held2 == 1, "7. held: %d while shown, then %d (want block 1 let go, 2 held: 01)",
              held1, held2);
        place_bars = 40;                                 /* (bars: not filling the surface) */
        cur_block = 3;
        r3 = ffegl_video_draw(g, the_v, 1280, 720, 0);
        place_bars = 0;
        CHECK(r3 == 0 && draws_ext == d0 + 1 && presents == 2 && holds[2] == 1,
              "7. with bars: %d, %d GL draws, %d presents, block 2 held %d (want a GL draw, the presented one still "
              "held: read until the swap returns with late presents)", r3, draws_ext - d0, presents, holds[2]);
        refuse_surf = cur_surf;                          /* (refused on this surface: GL for a while) */
        cur_block = 4;
        calls = present_calls;
        r4 = ffegl_video_draw(g, the_v, 1280, 720, 0);
        CHECK(!holds[2], "7. the presented picture still held %d after the next draw (want let go)", holds[2]);
        cur_block = 5;
        r5 = ffegl_video_draw(g, the_v, 1280, 720, 0);
        CHECK(r4 == 0 && r5 == 0 && present_calls == calls + 1 && draws_ext == d0 + 3,
              "7. refused: %d %d, asked %d times (want once), %d GL draws (want 3)", r4, r5, present_calls - calls,
              draws_ext - d0);
        now_us += 1900000;
        ffegl_video_draw(g, the_v, 1280, 720, 0);
        CHECK(present_calls == calls + 1, "7. refused: asked again after 1.9 s");
        now_us += 200000;
        refuse_surf = NULL;
        CHECK(ffegl_video_draw(g, the_v, 1280, 720, 0) == FFEGL_VIDEO_PRESENTED && present_calls == calls + 2,
              "7. refused 2.1 s ago, and wouldn't be now: not presented (asked %d times)", present_calls - calls);
        presents--;                                      /* (counted below as before) */
        refuse_surf = cur_surf;
        ffegl_video_draw(g, the_v, 1280, 720, 0);        /* (refused there again) */
        cur_surf = (EGLSurface)0x60;                     /* (another surface: tried at once) */
        cur_block = 6;
        CHECK(ffegl_video_draw(g, the_v, 1280, 720, 0) == FFEGL_VIDEO_PRESENTED && presents == 3,
              "7. another surface: not presented");
        place_bars = 40;                                 /* (a GL frame last: the presented one held, then */
        cur_block = 7;                                   /*  let go when the player is freed) */
        ffegl_video_draw(g, the_v, 1280, 720, 0);
        place_bars = 0;
        ffegl_video_counts(g, &c);
        CHECK(c.presents == 4 && c.present_refusals == 2, "7. counted %u presents, %u refused (want 4, 2)",
              c.presents, c.present_refusals);
        cur_block = watch_block = 8;                     /* a size change: the old images gone, a refusal too */
        ffegl_video_draw(g, the_v, 1280, 720, 0);
        CHECK(images_live > 1, "7. before the size change: %d images", images_live);
        small = 1;
        image_refuse = 1;
        cur_block = 9;
        ffegl_video_draw(g, the_v, 1280, 720, 0);
        CHECK(!images_live && held_destroyed == 1 && !holds[8], "7. a new size: %d images live (want none), the "
              "picture shown held %d as they went (want 1), then %d (want 0)", images_live, held_destroyed, holds[8]);
        image_refuse = 0;
        small = 0;
        CHECK(ffegl_video_draw(g, the_v, 1280, 720, 0) == FFEGL_VIDEO_PRESENTED && images_live == 1,
              "7. another new size after a refused image: not tried again (%d images)", images_live);
    }
    ffegl_video_free(g);
    {
        int held = 0;
        for (int i = 0; i < BLOCKS; i++)
            held += holds[i];
        CHECK(!held, "7. free: %d still held", held);
    }
    printf("  7. eglPresentImageRISCOS: presented when the picture fills the surface (held until the next), GL with "
           "bars or where refused\n");
    printf(bad ? "ffegl_yuv: FAILED\n" : "ffegl_yuv: all passed\n");
    return bad;
}
