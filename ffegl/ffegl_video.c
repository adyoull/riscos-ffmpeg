/*
 * ffegl_video.c - reelcore's pictures drawn with OpenGL ES 2: the frame's
 * Y, Cb and Cr planes uploaded as three textures, turned into RGB and
 * scaled by the GPU (a fragment shader) into the current context's
 * surface. For a window the GPU itself shows (riscos-mesa's GPU present):
 * nothing of the picture is converted or scaled by the processor. See
 * ffegl.h. Part of riscos-ffmpeg. LGPL 2.1 or later.
 */
#include <GLES2/gl2.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "libavutil/error.h"
#include "libavutil/log.h"
#include "libavutil/mem.h"
#include "ffegl.h"

/* Frames bigger than this are halved (once or more, as for the overlay)
   before they're uploaded, when the picture is shown no bigger than half
   their size: uploading a 4K frame is 12 MB a picture, and a window
   seldom shows more than HD. */
#define FFV_HALVE_PIXELS (1920L * 1088 * 11 / 10)

struct FFEGLVideo {
    GLuint prog, tex[3], buf;
    GLint loc_pos, loc_tc, loc_off, loc_mat;
    int tw, th;                         /* the textures' size (luma; chroma is half, rounded up) */
    uint8_t *planes[3];                 /* the frame's planes, packed (each row exactly its width) */
    int colour;                         /* REELCORE_YUV_* of the planes */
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

FFEGLVideo *ffegl_video_new(void)
{
    FFEGLVideo *g = av_mallocz(sizeof(*g));
    GLuint vs, fs;
    GLint ok = 0;
    if (!g)
        return NULL;
    vs = shader(GL_VERTEX_SHADER, vs_src);
    fs = vs ? shader(GL_FRAGMENT_SHADER, fs_src) : 0;
    if (fs && (g->prog = glCreateProgram()) != 0) {
        glAttachShader(g->prog, vs);
        glAttachShader(g->prog, fs);
        glLinkProgram(g->prog);
        glGetProgramiv(g->prog, GL_LINK_STATUS, &ok);
    }
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    if (!ok) {
        av_log(NULL, AV_LOG_ERROR, "ffegl: the YUV program didn't link\n");
        if (g->prog)
            glDeleteProgram(g->prog);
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

void ffegl_video_free(FFEGLVideo *g)
{
    if (!g)
        return;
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

int ffegl_video_draw(FFEGLVideo *g, ReelCore *v, int sw, int sh, int flags)
{
    int fw, fh, uw, uh, x, y, rw, rh, colour = 0, ret;
    int cw, ch;
    if (!g || sw < 1 || sh < 1)
        return AVERROR(EINVAL);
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

    /* the bars black (unless left alone), then the picture into its place:
       GL's y counts from the bottom */
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glViewport(0, 0, sw, sh);
    if (!(flags & REELCORE_NO_BORDERS) && (rw < sw || rh < sh)) {
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glViewport(x, sh - y - rh, rw, rh);
    glUseProgram(g->prog);
    if (colour != g->colour) {
        float off[3], mat[9];
        ffegl_video_coeffs(colour, off, mat);
        glUniform3fv(g->loc_off, 1, off);
        glUniformMatrix3fv(g->loc_mat, 1, GL_FALSE, mat);
        g->colour = colour;
    }
    {
        /* x, y, s, t: the picture's top row is t = 0 */
        static const GLfloat quad[16] = { -1, -1, 0, 1,   1, -1, 1, 1,   -1, 1, 0, 0,   1, 1, 1, 0 };
        glBindBuffer(GL_ARRAY_BUFFER, g->buf);
        glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
        glVertexAttribPointer(g->loc_pos, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), (const void *)0);
        glVertexAttribPointer(g->loc_tc, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
                              (const void *)(2 * sizeof(GLfloat)));
        glEnableVertexAttribArray(g->loc_pos);
        glEnableVertexAttribArray(g->loc_tc);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisableVertexAttribArray(g->loc_pos);
        glDisableVertexAttribArray(g->loc_tc);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    }
    glViewport(0, 0, sw, sh);
    return glGetError() == GL_NO_ERROR ? 0 : AVERROR_EXTERNAL;
}
