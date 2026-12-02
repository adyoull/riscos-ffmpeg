/*
 * ffegl_video_draw() (OpenGL ES 2: the frame's planes as textures, turned
 * into RGB by a shader) against riscos-mesa's own libEGL and libOSMesa
 * (the devkit's RISC OS libraries, run on arm-linux through
 * riscos_shim.c), drawn into a pbuffer and read back, against
 * reelcore_draw_pixels (swscale) at the same size.
 *
 *   mesa_gles2_test CLIP
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#define EGL_EGLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include "ffegl.h"
#include "fake_sdl_gl.h"     /* fake_time: the clock reelcore sees */

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static int next_frame(ReelCore *v)
{
    for (int i = 0; i < 1000; i++) {
        int r = reelcore_update(v);
        fake_time += 0.01;
        if (r == REELCORE_NEW_FRAME) return 1;
        if (r != REELCORE_SAME_FRAME) return 0;
    }
    return 0;
}

/* The colour conversion itself: white, black and the primaries (as
   swscale makes them, to the nearest level) */
static void check_coeffs(void)
{
    static const struct { int colour; int y, u, v; int r, g, b; const char *what; } c[] = {
        { 0, 235, 128, 128, 255, 255, 255, "BT.601 video white" },
        { 0, 16, 128, 128, 0, 0, 0, "BT.601 video black" },
        { 0, 81, 90, 240, 255, 0, 0, "BT.601 video red" },
        { 0, 145, 54, 34, 0, 255, 0, "BT.601 video green" },
        { REELCORE_YUV_709, 63, 102, 240, 255, 0, 0, "BT.709 video red" },
        { REELCORE_YUV_709, 173, 42, 26, 0, 255, 0, "BT.709 video green" },
        { REELCORE_YUV_FULL, 255, 128, 128, 255, 255, 255, "BT.601 full white" },
        { REELCORE_YUV_FULL, 76, 85, 255, 255, 0, 0, "BT.601 full red" },
    };
    for (unsigned i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        float off[3], m[9], yuv[3], rgb[3];
        int want[3] = { c[i].r, c[i].g, c[i].b }, bad = 0;
        ffegl_video_coeffs(c[i].colour, off, m);
        yuv[0] = c[i].y / 255.0f - off[0];
        yuv[1] = c[i].u / 255.0f - off[1];
        yuv[2] = c[i].v / 255.0f - off[2];
        for (int r = 0; r < 3; r++) {
            rgb[r] = m[r] * yuv[0] + m[3 + r] * yuv[1] + m[6 + r] * yuv[2];
            if (rgb[r] < 0) rgb[r] = 0;
            if (rgb[r] > 1) rgb[r] = 1;
            int d = (int)(rgb[r] * 255 + 0.5f) - want[r];
            if (d > 3 || d < -3) bad = 1;
        }
        CHECK(!bad, "%s: %.0f %.0f %.0f, want %d %d %d", c[i].what, rgb[0] * 255, rgb[1] * 255, rgb[2] * 255,
              want[0], want[1], want[2]);
    }
}

/* What the shader should give at a point: the planes sampled as GL does
   with GL_LINEAR and GL_CLAMP_TO_EDGE (s, t in 0..1 over the texture,
   texel centres at (i + 0.5) / size), then the colour conversion */
static float sample(const uint8_t *p, int w, int h, float s, float t)
{
    float u = s * w - 0.5f, v = t * h - 0.5f;
    int x0 = (int)(u < 0 ? u - 1 : u), y0 = (int)(v < 0 ? v - 1 : v);
    float fx = u - x0, fy = v - y0;
    int x1 = x0 + 1, y1 = y0 + 1;
    x0 = x0 < 0 ? 0 : x0 >= w ? w - 1 : x0;
    x1 = x1 < 0 ? 0 : x1 >= w ? w - 1 : x1;
    y0 = y0 < 0 ? 0 : y0 >= h ? h - 1 : y0;
    y1 = y1 < 0 ? 0 : y1 >= h ? h - 1 : y1;
    return ((p[y0 * w + x0] * (1 - fx) + p[y0 * w + x1] * fx) * (1 - fy) +
            (p[y1 * w + x0] * (1 - fx) + p[y1 * w + x1] * fx) * fy) / 255.0f;
}

/* Draws the frame into the sw x sh pbuffer (its bottom left) and compares
   it with the model above, from the same planes (reelcore_draw_yuv420 at
   the frame's size): every pixel within 3 a channel, the bars black. And,
   as a sanity check, with reelcore_draw_pixels (swscale) at the same size:
   a mean difference under 4 a channel (swscale doesn't interpolate the
   chroma at 1:1, and scales with its own filters). */
static void draw_and_compare(ReelCore *v, FFEGLVideo *g, int sw, int sh, int flags, const char *what,
                             double *mean_out)
{
    unsigned char *got = malloc((size_t)sw * sh * 4), *want = malloc((size_t)sw * sh * 4);
    int x, y, rw, rh, off_model = 0, bars_bad = 0, fw, fh, colour = 0, worst_all = 0;
    double sum = 0;
    long n = 0;
    uint8_t *pl[3];
    float off[3], m[9];
    reelcore_frame_size(v, &fw, &fh);
    fw &= ~1;
    fh &= ~1;
    pl[0] = malloc((size_t)fw * fh);
    pl[1] = malloc((size_t)(fw / 2) * (fh / 2));
    pl[2] = malloc((size_t)(fw / 2) * (fh / 2));
    {
        int pitch[3] = { fw, fw / 2, fw / 2 };
        CHECK(reelcore_draw_yuv420(v, pl, pitch, fw, fh, &colour) == 0, "%s: reelcore_draw_yuv420", what);
    }
    ffegl_video_coeffs(colour, off, m);
    glClearColor(1, 0, 1, 1);                 /* magenta: anything not drawn shows */
    glClear(GL_COLOR_BUFFER_BIT);
    CHECK(ffegl_video_draw(g, v, sw, sh, flags) == 0, "%s: ffegl_video_draw (GL error 0x%x)", what, glGetError());
    glReadPixels(0, 0, sw, sh, GL_RGBA, GL_UNSIGNED_BYTE, got);   /* bottom row first */
    reelcore_draw_pixels(v, want, sw * 4, sw, sh, 0, flags);
    reelcore_place(v, sw, sh, flags, &x, &y, &rw, &rh);
    for (int j = 0; j < sh; j++)
        for (int i = 0; i < sw; i++) {
            const unsigned char *gp = got + ((sh - 1 - j) * sw + i) * 4, *wp = want + (j * sw + i) * 4;
            float s, t, yuv[3];
            int worst = 0;
            if (!(i >= x && i < x + rw && j >= y && j < y + rh)) {   /* a bar */
                if (gp[0] > 2 || gp[1] > 2 || gp[2] > 2) bars_bad++;
                continue;
            }
            s = (i - x + 0.5f) / rw;
            t = (j - y + 0.5f) / rh;
            yuv[0] = sample(pl[0], fw, fh, s, t) - off[0];
            yuv[1] = sample(pl[1], fw / 2, fh / 2, s, t) - off[1];
            yuv[2] = sample(pl[2], fw / 2, fh / 2, s, t) - off[2];
            for (int c = 0; c < 3; c++) {
                float e = m[c] * yuv[0] + m[3 + c] * yuv[1] + m[6 + c] * yuv[2];
                int d = gp[c] - (int)((e < 0 ? 0 : e > 1 ? 1 : e) * 255 + 0.5f), ds = gp[c] - wp[c];
                if (d < 0) d = -d;
                if (d > worst) worst = d;
                sum += ds < 0 ? -ds : ds;
            }
            n += 3;
            if (worst > 3) off_model++;
            if (worst > worst_all) worst_all = worst;
        }
    *mean_out = n ? sum / n : 0;
    CHECK(!bars_bad, "%s: %d bar pixels not black", what, bars_bad);
    CHECK(!off_model, "%s: %d pixels more than 3 off the shader's model (at worst %d)", what, off_model, worst_all);
    CHECK(*mean_out < 4, "%s: mean difference from swscale %.2f a channel", what, *mean_out);
    for (int i = 0; i < 3; i++)
        free(pl[i]);
    free(got);
    free(want);
}

int main(int argc, char **argv)
{
    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLConfig cfg;
    EGLint n = 0, attr[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                             EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
    EGLint cattr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx;
    ReelCore *v;
    FFEGLVideo *g;
    int w, h, fw, fh;
    double m1, m2, m3, m4, m5;
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 2) return 1;
    printf("== mesa_gles2_test %s\n", argv[1]);
    check_coeffs();
    CHECK(eglInitialize(dpy, NULL, NULL), "eglInitialize");
    eglBindAPI(EGL_OPENGL_ES_API);
    CHECK(eglChooseConfig(dpy, attr, &cfg, 1, &n) && n == 1, "no OpenGL ES 2 pbuffer config");
    v = reelcore_open(argv[1], REELCORE_NO_AUDIO);
    CHECK(v && next_frame(v), "no frame");
    if (!v || n < 1) {
        printf("%d FAILED\n", fails);
        return 1;
    }
    w = reelcore_width(v);
    h = reelcore_height(v);
    reelcore_frame_size(v, &fw, &fh);
    {
        EGLint pb[] = { EGL_WIDTH, w * 2, EGL_HEIGHT, h * 2, EGL_NONE };
        EGLSurface s = eglCreatePbufferSurface(dpy, cfg, pb);
        ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, cattr);
        CHECK(s != EGL_NO_SURFACE && ctx != EGL_NO_CONTEXT && eglMakeCurrent(dpy, s, s, ctx),
              "pbuffer/context (0x%x)", eglGetError());
    }
    g = ffegl_video_new();
    CHECK(g != NULL, "ffegl_video_new");
    if (!g) {
        printf("%d FAILED\n", fails);
        return 1;
    }
    /* (the pbuffer is 2w x 2h: each draw uses its bottom left sw x sh, as a
       surface of that size would) */
    draw_and_compare(v, g, w, h, REELCORE_STRETCH, "same size", &m1);
    draw_and_compare(v, g, w * 2, h, 0, "twice as wide (bars left and right)", &m2);
    draw_and_compare(v, g, w * 2, h * 2, REELCORE_STRETCH, "twice the size", &m3);
    draw_and_compare(v, g, w, h * 2, 0, "twice as tall (bars above and below)", &m5);
    for (int i = 0; i < 5; i++)
        CHECK(next_frame(v), "no next frame");
    draw_and_compare(v, g, w, h, REELCORE_STRETCH, "6th frame", &m4);
    CHECK(glGetError() == GL_NO_ERROR, "GL error");
    printf("  %dx%d (frame %dx%d): mean differences from swscale %.2f, %.2f and %.2f (bars), %.2f (2x), %.2f (6th frame)\n",
           w, h, fw, fh, m1, m2, m5, m3, m4);
    ffegl_video_free(g);
    reelcore_close(v);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(dpy, ctx);
    eglTerminate(dpy);
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return !!fails;
}
