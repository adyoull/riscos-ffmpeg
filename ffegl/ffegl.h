/*
 * ffegl.h - puts reelcore's pictures into riscos-mesa's EGL.
 *
 * reelcore (reelcore.h) plays the video and sound and says when a picture
 * is due; ffegl is the EGL side, for programs that draw with EGL or OpenGL:
 *
 *   - ffegl_draw_surface(): into an EGL window surface (a Wimp window, a
 *     work area or the whole screen) through EGL_KHR_lock_surface, scaled
 *     to fit. No GL drawing, no context needed; eglSwapBuffers shows it.
 *   - ffegl_texture(): into an OpenGL texture, to draw the video on
 *     anything: a quad, a cube, a 3D scene. With riscos-mesa 7pre12 or
 *     later the texture shares the pixels through an EGLImage (no copy).
 *
 *   ReelCore *v = reelcore_open("SDFS::Pi.$.clip/mp4", 0);
 *   ...
 *   int r = reelcore_update(v);          // in the event loop
 *   if (r == REELCORE_NEW_FRAME) {
 *       ffegl_draw_surface(v, dpy, surf, 0, 0, 0, 0, 0);
 *       eglSwapBuffers(dpy, surf);
 *   }
 *
 * Link libffegl, libreelcore, FFmpeg's libraries, then -lEGL -lOSMesa (and
 * -lGL... for textures). Built with FFEGL_NO_TEXTURE, only
 * ffegl_draw_surface is there, and no OpenGL is needed.
 *
 * Part of riscos-ffmpeg. LGPL 2.1 or later (as FFmpeg's libraries).
 */
#ifndef FFEGL_H
#define FFEGL_H

#include <EGL/egl.h>
#include "reelcore.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Draws the current frame into an EGL surface through EGL_KHR_lock_surface:
   the surface must not be current to a context. x, y, w, h: the rectangle
   in pixels from the top left; w = 0 or h = 0 means the whole surface.
   flags: as reelcore_draw_pixels (REELCORE_STRETCH, REELCORE_NO_BORDERS).
   Then call eglSwapBuffers (or eglSwapBuffersWithDamageKHR).
   0, or an AVERROR code (AVERROR(EAGAIN) before the first frame). */
int ffegl_draw_surface(ReelCore *v, EGLDisplay dpy, EGLSurface surf,
                       int x, int y, int w, int h, int flags);

/* Puts the current frame into an OpenGL texture (GL_TEXTURE_2D, the
   video's size). Needs a current GL context. tex = 0 creates a texture and
   returns its name in *tex_out; after that pass the same name back.
   Sets linear filtering and clamping. Returns 0 or an AVERROR code. The
   picture's top row is the texture's first row (t = 0), so draw with t = 1
   at the bottom.

   Where the context has GL_OES_EGL_image (riscos-mesa 7pre12 or later),
   the texture's pixels are a sprite that ffegl owns, bound through an
   EGLImage, and each frame is converted straight into it: no copy. The
   texture is then opaque (GL_RGB) and has level 0 only, so don't give it
   mipmap filters. Otherwise (or with FFEGL_NO_EGLIMAGE=1 in the
   environment) each frame is copied in with glTexSubImage2D (GL_RGBA).
   Either way, don't glTexImage2D the texture yourself while ffegl uses it.
   Passing a different texture, or reelcore_close() with the context
   current, gives the old one a single black texel; delete it or call
   reelcore_close() before destroying the context, or after (both are
   fine). (Not in a build with FFEGL_NO_TEXTURE.) */
int ffegl_texture(ReelCore *v, unsigned int tex, unsigned int *tex_out);

/* (ffegl_video.c: OpenGL ES 2, linked separately) Draws the current frame
   with OpenGL ES 2 into the current context's surface, sw x sh pixels,
   placed as reelcore_draw_pixels places it (flags: REELCORE_STRETCH,
   REELCORE_NO_BORDERS; else the bars black). The frame's Y, Cb and Cr
   planes are uploaded as three GL_LUMINANCE textures, and a fragment
   shader turns them into RGB (BT.601 or 709, video or full range, as the
   frame says) and scales them: on a GPU the processor only copies the
   planes (halved first when the frame is over HD and shown at half its
   size or less). Subtitles and the stats panel are in the planes, as for
   an overlay. For a window the GPU shows itself (riscos-mesa's GPU
   present), nothing else is done to a frame on its way to the screen.

   ffegl_video_new compiles the shaders: call it with an OpenGL ES 2
   context current (NULL if they don't compile or link, or no memory).
   Then ffegl_video_draw for each frame (0, AVERROR(EAGAIN) before the
   first frame, or another AVERROR code), and eglSwapBuffers. It leaves
   its program, textures and array buffer bound, and the viewport the
   whole surface. ffegl_video_free with the same context current. */
typedef struct FFEGLVideo FFEGLVideo;
FFEGLVideo *ffegl_video_new(void);
int ffegl_video_draw(FFEGLVideo *g, ReelCore *v, int sw, int sh, int flags);
void ffegl_video_free(FFEGLVideo *g);
/* The hardware decoder's pictures drawn from where it wrote them, with no
   copy by the processor: where the EGL display dpy (an EGLDisplay) lists
   riscos-mesa's EGL_RISCOS_image_memory_yuv (the ARMX6's GPU, with
   EtnaRender's 2D core on) and the player was opened with
   REELCORE_HW_YUV, each picture reelcore_hw_yuv describes is an EGLImage
   over the decoder's block (one a block, made once), bound again for each
   new picture, and held (reelcore_hold) until the GPU's fence after the
   draw has passed. Anything else is uploaded as above. 1 if it will be
   tried, 0 if this EGL or GL can't (uploads only). Call it once, after
   ffegl_video_new, with the context current. */
/* Where the picture fills the surface (no bars, nothing drawn over it)
   and EGL has eglPresentImageRISCOS (riscos-mesa 20.3.5-32test13 and
   later; the ARMX6's GC320 writes it straight into the screen), the
   image is presented instead of drawn: ffegl_video_draw then returns
   FFEGL_VIDEO_PRESENTED, and the program must NOT call eglSwapBuffers for
   it (that would show the surface's last GL frame). The Wimp's redraws
   show it again (eglRedrawWindowRISCOS). */
#define FFEGL_VIDEO_PRESENTED 1
int ffegl_video_use_images(FFEGLVideo *g, void *dpy);
/* Every picture still held let go (waiting for the GPU) and the images
   destroyed: call it before reelcore_close of the player drawn (the
   context current). ffegl_video_free does it too. */
void ffegl_video_let_go(FFEGLVideo *g);
/* How the pictures were drawn, for a log or a stats panel */
typedef struct FFEGLVideoCounts {
    unsigned images;            /* from the decoder's memory (EGL images) */
    unsigned uploads;           /* uploaded as textures */
    unsigned image_refusals;    /* images EGL refused (then uploads, until another player or size) */
    unsigned presents;          /* of the images, presented by EGL (eglPresentImageRISCOS), no GL draw */
    unsigned present_refusals;  /* presents refused (then drawn with GL there, asked again after 2 s) */
} FFEGLVideoCounts;
void ffegl_video_counts(const FFEGLVideo *g, FFEGLVideoCounts *c);
/* The shader's colour conversion, rgb = mat * (yuv - off), yuv in 0..1,
   mat column major, for colour REELCORE_YUV_709 and/or REELCORE_YUV_FULL
   (as reelcore_draw_yuv420 gives it). */
void ffegl_video_coeffs(int colour, float off[3], float mat[9]);

#ifdef __cplusplus
}
#endif

#endif
