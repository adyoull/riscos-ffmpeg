/*
 * hwvideo.h - one interface for RISC OS's hardware video decoders: the
 * right one is used on the machine it runs on (docs/HWVIDEO.md).
 *
 *   vcdec    the VideoCore (Pi), H.264: a stream decoder
 *   coda     the i.MX6's VPU (ARMX6), H.264: a stream decoder (to come)
 *   hevcdec  the Pi 4's HEVC block (rpivid under RISC OS on Linux): a
 *            picture decoder, driven by FFmpeg's HEVC parser
 *
 * Stream decoders take the stream (hwvideo_send) and give frames
 * (hwvideo_receive). A picture decoder is driven through its own API from
 * FFmpeg's hardware accelerator (hwvideo_hevcdec), and its frames are
 * handed out as hwvideo frames (hwvideo_frame_from_hevcdec). Frames of
 * either kind are read the same way.
 *
 * Core 0 only (0.10). With MWC (RISC OS's multicore support), call hwvideo
 * from a thread on core 0, never from a worker core: the backends reach the
 * hardware in SVC mode (OS_EnterOS), which a worker can't enter, so the
 * access would fault there. Where MWC can say which core a call is on
 * (MWC_CurrentCore), a call on a worker is refused instead: HWVIDEO_EINVAL
 * (hwvideo_open_error, hwvideo_error or hwvideo_rgb_error: "... must be
 * called on core 0"; NULL from hwvideo_rgb_alloc and hwvideo_rgb_pollword).
 * That's probe, open, send, send_eos, flush, drop_before, skip, receive,
 * the RGB calls, and an hevcdec frame's done, prepare and conversions
 * until it's prepared. What gives things back (hwvideo_frame_release,
 * hwvideo_close, hwvideo_close_all, hwvideo_rgb_stop, hwvideo_rgb_free) is
 * accepted on a worker and done at hwvideo's next call on core 0 (or its
 * close_all, at exit), so an FFmpeg frame freed on a worker is fine. A
 * frame's memory can go to workers: hwvideo_frame_planes, frame_find,
 * frame_buffer and the conversions of a vcdec, coda or v4l2 frame (or a
 * prepared hevcdec one) only read memory, and work on any core.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#ifndef HWVIDEO_H
#define HWVIDEO_H

#include <stddef.h>
#include <stdint.h>

#define HWVIDEO_VERSION "0.17"

/* results (the same numbers as vcdec's and hevcdec's) */
#define HWVIDEO_OK           0
#define HWVIDEO_AGAIN        1   /* not now: send when input is full, receive when no frame yet */
#define HWVIDEO_EOF          2   /* receive: every frame before the end of stream has been taken */
#define HWVIDEO_ERROR       -1   /* the decoder failed (hwvideo_error says why): only close from here */
#define HWVIDEO_UNSUPPORTED -2   /* not on this machine, or not this stream: decode it in software */
#define HWVIDEO_EINVAL      -3   /* a bad call; the decoder carries on */

#define HWVIDEO_NOPTS INT64_MIN

/* codecs */
#define HWVIDEO_H264 1
#define HWVIDEO_HEVC 2

/* backends */
#define HWVIDEO_BACKEND_VCDEC   1
#define HWVIDEO_BACKEND_CODA    2
#define HWVIDEO_BACKEND_HEVCDEC 3
#define HWVIDEO_BACKEND_V4L2    4   /* (0.6) RISC OS on Linux: Linux's own stateful decoder (V4L2) */

/* kinds */
#define HWVIDEO_KIND_STREAM  1   /* hwvideo_send / hwvideo_receive */
#define HWVIDEO_KIND_PICTURE 2   /* driven by a parser through the backend's own API */

/* features a backend may have (caps.features), and may be asked for
   (config.features): asking for one it hasn't is refused at open */
#define HWVIDEO_FEAT_DROP_BEFORE  (1u << 0)   /* late frames decoded but not output */
#define HWVIDEO_FEAT_SKIP_NONREF  (1u << 1)   /* non-reference pictures not decoded */
#define HWVIDEO_FEAT_PREALLOC     (1u << 2)   /* frames made at open */
#define HWVIDEO_FEAT_OTHER_CORES  (1u << 3)   /* frames convertible on other cores after prepare */
#define HWVIDEO_FEAT_HALF         (1u << 4)   /* hwvideo_frame_to_i420_half */
#define HWVIDEO_FEAT_10BIT        (1u << 5)   /* 10-bit streams */
#define HWVIDEO_FEAT_DIRECT       (1u << 6)   /* frames left where the decoder wrote them (no copy) */
#define HWVIDEO_FEAT_RGB          (1u << 7)   /* (0.7) hwvideo_frame_to_rgb_start: in hardware (the ARMX6's IPU2) */
#define HWVIDEO_FEAT_NV12         (1u << 8)   /* (0.11) NV12 frames on request (config.layout): vcdec */

/* frame layouts (hwvideo_frame_info.layout): for programs that read
   frames themselves; the conversions work for all of them */
#define HWVIDEO_LAYOUT_I420      1   /* planar 4:2:0, 8-bit */
#define HWVIDEO_LAYOUT_NV12      2
#define HWVIDEO_LAYOUT_SAND128   3   /* the Pi's HEVC block, 8-bit */
#define HWVIDEO_LAYOUT_SAND30    4   /* the Pi's HEVC block, 10-bit */

/* send flags */
#define HWVIDEO_KEYFRAME      1u
#define HWVIDEO_DISCONTINUITY 2u

/* frame flags */
#define HWVIDEO_FRAME_KEYFRAME 1u

typedef struct hwvideo hwvideo;
typedef struct hwvideo_frame hwvideo_frame;

typedef struct {
    int codec;                  /* HWVIDEO_H264, HWVIDEO_HEVC */
    int width, height;          /* the stream's size (from the container) */
    int bit_depth;              /* 8 or 10; 0 = 8 */
    unsigned features;          /* HWVIDEO_FEAT_... wanted */
    int backend;                /* 0: chosen here (or by ReelHWAccel$Backend); else that one only */
    int out_buffers;            /* stream decoders: frames a program may hold at once (0: the backend's default) */
    void (*log)(void *handle, const char *text);   /* optional */
    void *log_handle;
    int layout;                 /* (0.11) 0: the backend's own frames; HWVIDEO_LAYOUT_NV12: NV12 frames where the backend
                                   can (HWVIDEO_FEAT_NV12: vcdec, for GPUs that read NV12, e.g. the Pi 4's TFU), else its own.
                                   The frame's info.layout says which it got (rebuild against this header: the struct grew) */
} hwvideo_config;

typedef struct {
    int backend;                /* HWVIDEO_BACKEND_... */
    const char *name;           /* "vcdec", "coda", "hevcdec", "v4l2" */
    int kind;                   /* HWVIDEO_KIND_... */
    int max_width, max_height;
    unsigned features;          /* HWVIDEO_FEAT_... */
    const char *why_not;        /* (when none) why each backend can't, for the log */
} hwvideo_caps;

typedef struct {
    int width, height;          /* the visible picture */
    int64_t pts;
    unsigned flags;             /* HWVIDEO_FRAME_... */
    int layout;                 /* HWVIDEO_LAYOUT_... */
    int bit_depth;
} hwvideo_frame_info;

typedef struct {
    int backend;
    uint64_t frames_in, frames_out, dropped, skipped;
    unsigned waits, cs_wait;    /* the program waiting for the hardware */
} hwvideo_stats;

void hwvideo_config_init(hwvideo_config *c);

/* which backend hwvideo_open would use for this, and what it can do:
   HWVIDEO_OK, or HWVIDEO_UNSUPPORTED with caps->why_not */
int hwvideo_probe(const hwvideo_config *c, hwvideo_caps *caps);

int hwvideo_open(hwvideo **out, const hwvideo_config *c);
const char *hwvideo_open_error(void);
void hwvideo_get_caps(const hwvideo *d, hwvideo_caps *caps);

/* stream decoders. HWVIDEO_AGAIN from a send: not taken, receive and send it again. (0.17) That includes an access
   unit whose SPS changes the picture's size part way (a site changing quality): it's taken once every picture before
   it has been received, and the frames after it are the new size (each frame's info says its own). hwvideo_send_eos
   may say it too, then */
int hwvideo_send(hwvideo *d, const void *data, size_t len, int64_t pts, int64_t dts, unsigned flags);
int hwvideo_send_eos(hwvideo *d);
int hwvideo_receive(hwvideo *d, hwvideo_frame **f);   /* a frame held until hwvideo_frame_release */
int hwvideo_flush(hwvideo *d);
int hwvideo_drop_before(hwvideo *d, int64_t pts);      /* HWVIDEO_FEAT_DROP_BEFORE */
/* (0.5) pictures passed over undecoded, from the next one the decoder
   starts (HWVIDEO_FEAT_SKIP_NONREF: coda): none, non-reference pictures
   (nothing else refers to them, so the rest stay right), or every picture
   but I pictures (each shown is right, but once skipping stops, pictures
   before the next keyframe refer to ones never decoded: for scanning
   ahead, or with a flush after). Counted in hwvideo_stats.skipped.
   HWVIDEO_UNSUPPORTED from a backend without it (only NONE accepted) */
#define HWVIDEO_SKIP_NONE   0
#define HWVIDEO_SKIP_NONREF 1
#define HWVIDEO_SKIP_NONKEY 2
int hwvideo_skip(hwvideo *d, int mode);

/* picture decoders: the backend's own handle, for FFmpeg's accelerator */
struct hevcdec;
struct hevcdec_frame;
struct hevcdec *hwvideo_hevcdec(hwvideo *d);
/* a hevcdec frame as an hwvideo frame: its visible window (the SPS's
   output window, x and y even), pts and flags; NULL if out of memory.
   Releasing it frees only the wrapper: the hevcdec frame stays its
   owner's (FFmpeg's hevc_hwdec). */
hwvideo_frame *hwvideo_frame_from_hevcdec(struct hevcdec_frame *f, int x, int y, int w, int h, int bit_depth, int64_t pts,
                                          unsigned flags);

/* frames, from either kind */
void hwvideo_frame_info_get(const hwvideo_frame *f, hwvideo_frame_info *info);
/* the frame's own planes, to read in place (no copy), while it's held:
   HWVIDEO_OK for an I420 frame of a stream decoder's (vcdec, coda, v4l2),
   else HWVIDEO_UNSUPPORTED (convert it instead: (0.6) v4l2 may give NV12) */
int hwvideo_frame_planes(const hwvideo_frame *f, const uint8_t *planes[3], int strides[3]);
int hwvideo_frame_done(hwvideo_frame *f);          /* 1 ready, 0 not yet: never waits */
int hwvideo_frame_prepare(hwvideo_frame *f);       /* 1 ready (and readable on any core), 0 not yet */
int hwvideo_frame_to_i420(hwvideo_frame *f, uint8_t *const planes[3], const int strides[3]);
/* halved: (w/2) x (h/2), U and V ((w/2)+1)/2 x ((h/2)+1)/2, each sample the
   rounded mean of a 2x2 block; 10-bit means rounded to 8 bits */
int hwvideo_frame_to_i420_half(hwvideo_frame *f, uint8_t *const planes[3], const int strides[3]);
/* 10-bit samples in 16-bit words (FFmpeg's YUV420P10): a 10-bit frame only */
int hwvideo_frame_to_i420_16(hwvideo_frame *f, uint16_t *const planes[3], const int strides[3]);
void hwvideo_frame_release(hwvideo_frame *f);

/* (0.7) a frame converted to 32bpp RGB and scaled in hardware, while the ARM does something else: on the
   ARMX6 (coda's frames, HWVIDEO_FEAT_RGB), the i.MX6's IPU2. Bytes R, G, B, T in memory (the word &TTBBGGRR:
   the desktop's 32bpp "TBGR"), T written 0. The frame's visible picture is scaled to w x h (w a multiple of 8, h
   even; at most 4:1 smaller) and written at dest, dest_stride bytes a line: the screen, or any memory that is
   physically contiguous (dest and dest_stride multiples of 8). The YCbCr matrix: BT.601 unless
   HWVIDEO_RGB_BT709; video range unless HWVIDEO_RGB_FULL_RANGE. One conversion at a time per program; keep
   the frame (and the destination) until hwvideo_rgb_poll says it's done.
   HWVIDEO_OK started; HWVIDEO_UNSUPPORTED not here, or not this frame, size or memory (hwvideo_rgb_error says
   why): convert in software instead; HWVIDEO_AGAIN one already under way; HWVIDEO_EINVAL.
   Tiled as Linux's ipu-image-convert (at most 1024 a side, a tile started when the last has finished), each tile
   sampling a hair differently from one big picture; within 4 of floating point on the ARMX6. IPU2 writes about 50
   megapixels a second: 1080p to 1280x720 in 29 ms, to 1920x1080 in 44 ms, to 960x540 in 16 ms; 640x360 to
   1920x1080 in 36 ms. Each program resets IPU2 at its first conversion (and after one that hung), as Linux at
   its start: a hung IC otherwise stays hung for everyone. */
#define HWVIDEO_RGB_BT709      1u
#define HWVIDEO_RGB_FULL_RANGE 2u
int hwvideo_frame_to_rgb_start(hwvideo_frame *f, void *dest, int dest_stride, int w, int h, unsigned flags);
/* 1 done (or none under way), 0 not yet: never waits (it starts the next tile when one is done, so the time
   between calls adds to each tile's: 1080p is 2 x 2 tiles; call it often, e.g. at each Wimp poll with a short
   poll interval); HWVIDEO_ERROR the hardware stopped answering (the conversion abandoned, IPU2 reset).
   (0.7.1) hwvideo_send and hwvideo_receive (and the waits inside them) move it on too, so a program waiting in
   the decoder doesn't stall the tiles; a hang seen there is said at the next poll.
   On the ARMX6, IPU2 converting slows the VPU (they share the memory): 1080p decoding alone 23 pictures a
   second, with each picture converted alongside about 15.5, whatever the output size. */
int hwvideo_rgb_poll(void);
/* (0.8) with the HWVideoIPU module loaded (the ARMX6), IPU2's interrupt starts each tile, and this word (in the
   RMA) becomes non-zero when a conversion has ended: give it to Wimp_Poll (bit 22: reason 13 when it's set) and
   sleep, then call hwvideo_rgb_poll, which says how it ended and clears the word. NULL without the module (poll
   as before). A conversion that hangs is given up by the module within a second and the word set too. */
volatile const uint32_t *hwvideo_rgb_pollword(void);
void hwvideo_rgb_stop(void);                  /* one under way abandoned (the tile under way let finish: up to 0.1 s) */
const char *hwvideo_rgb_error(void);
/* the frame, given out and not released, whose first plane (its Y) is at plane0: NULL if none. (0.7) The ARMX6's
   frames, for hwvideo_frame_to_rgb_start; (0.11) the VideoCore's too, for hwvideo_frame_buffer. For a program that
   has only the planes: FFmpeg's h264_reelhw with zero_copy (its default) gives AVFrames whose data[0] is the frame's
   own Y, so hwvideo_frame_find(avframe->data[0]); keep the AVFrame while anything uses the frame (until
   hwvideo_rgb_poll says a conversion is done, or the GPU's fence has passed) */
hwvideo_frame *hwvideo_frame_find(const void *plane0);

/* (0.9) the whole picture buffer a frame is in, for a program that has the GPU (or anything else) read it in
   place, e.g. one EGLImage per buffer. (0.11) The ARMX6's frames (coda), the VideoCore's (vcdec: held frames in
   its pools) and the Pi 4 HEVC block's (hevcdec, native RISC OS); anything else HWVIDEO_UNSUPPORTED.
   - base is 4 KB aligned and size is whole pages; the pages are physically contiguous from phys and locked (never
     moved by the OS) for as long as the buffer exists;
   - layout (0.11) is the frame's (info.layout):
     - I420: the planes at base + offset[i], stride[i] bytes a line (Y, then U and V at half size);
     - NV12: Y at offset[0], the UV rows (U and V interleaved, half height) at offset[1], stride[1] a row;
       offset[2] and stride[2] 0;
     - SAND128 / SAND30 (hevcdec): 128-byte wide columns stride[0] bytes apart (the column height x 128); in each
       column the Y rows, then from offset[1] bytes into it the UV rows (Linux's NV12_COL128 / NV12_10_COL128);
       offset[0] 0, stride[1] = stride[0]; the visible picture starts at (x, y) in it;
     x and y are 0 except for SAND frames given a window;
   - the hardware writes the buffer and the ARM never does: cached says whether the ARM's view is cacheable
     (coda: ReelHWAccel$CODACached; vcdec: unless VCDEC_OUT_UNCACHED; hevcdec: by default), so an import needs
     no cache cleaning either way;
   - the buffer outlives the frame (it's reused for later pictures), and even the decoder (kept for the next one),
     but its memory can be given back and other memory put at the same address: id is different for every
     allocation, so key anything made over a buffer by (base, id), and remake it when id changes. Hold the frame
     while anything reads it (the GPU: until its fence has signalled). */
typedef struct {
    void *base;
    uint32_t size, phys, id;
    int cached;
    uint32_t offset[3];
    int stride[3];
    int layout, x, y;           /* (0.11; rebuild against this header: the struct grew) */
} hwvideo_buffer;
int hwvideo_frame_buffer(const hwvideo_frame *f, hwvideo_buffer *b);

/* (0.13) A frame shown on the screen the best way there is: the program says where, hwvideo chooses how.
   rects: n (1 to 256) rectangles of the screen, as a Wimp redraw gives them (converted to screen pixels from the
   top left: x, y, w, h), and for each, where its top left sits in the picture scaled to scaled_w x scaled_h (sx, sy;
   0, 0 for the picture's corner). scaled_w/scaled_h 0: the frame's own size. Rectangles are clipped to the screen
   and to the scaled picture. flags: HWVIDEO_SHOW_BT709 / _FULL_RANGE (as the stream says), and _NO_GPU / _NO_IPU
   to leave a way out (ReelHWAccel$Show "ipu" or "cpu" does the same for every program).
   The ways, best first, each falling through to the next when it can't (hwvideo_show_why says why):
   - HWVIDEO_SHOW_GPU: the GPU converts and scales the frame where it is, straight onto the screen, through RISC3D's
     YUV present (RISC3D 0.18+: on the ARMX6 EtnaRender 0.28+ with the GC320, "Use the 2D core for video" ticked in
     Configure's RISC3D page). Each picture buffer is imported once, for as long as it exists. (0.14) Frames whose
     buffer is I420 or NV12: the ARMX6's, and the VideoCore's (the Pi 4's V3DRender presents NV12 only: open with
     config.layout NV12); video range only unless the driver takes full range. When the GPU refuses (the setting off,
     Turbo Graphics holding the core) it is asked again every 2 seconds.
   - HWVIDEO_SHOW_IPU2: the ARMX6's IPU2 (as hwvideo_frame_to_rgb_start), on a 32bpp screen with scaled_w a multiple
     of 8 and scaled_h even. One rectangle covering the whole scaled picture is converted straight onto the screen;
     anything else is converted into hwvideo's own memory, which this call waits for (IPU2's 15-45 ms, once a
     picture: a redraw of the same picture only copies), and the rectangles copied from it.
   - HWVIDEO_SHOW_CPU: the ARM, nearest-pixel, on a 32bpp screen.
   Returns HWVIDEO_OK when one way has shown it or is showing it (never waiting for the GPU); HWVIDEO_UNSUPPORTED
   only if none could (hwvideo_show_why); HWVIDEO_EINVAL. Core 0 only.
   The GPU and IPU2 (straight to the screen) finish after the call returns: keep the frame until hwvideo_show_done
   says 1 (e.g. give frame N back once N+1 is shown). Releasing a frame sooner waits for it (up to 0.2 s). Draw
   anything over the video (subtitles) after hwvideo_show_done says 1, or after the call for the CPU's way. */
typedef struct { int x, y, w, h, sx, sy; } hwvideo_rect;
#define HWVIDEO_SHOW_BT709      1u     /* (as HWVIDEO_RGB_BT709) */
#define HWVIDEO_SHOW_FULL_RANGE 2u
#define HWVIDEO_SHOW_NO_GPU     4u
#define HWVIDEO_SHOW_NO_IPU     8u
/* the ways (hwvideo_show_way) */
#define HWVIDEO_SHOW_NONE 0
#define HWVIDEO_SHOW_GPU  1
#define HWVIDEO_SHOW_IPU2 2
#define HWVIDEO_SHOW_CPU  3
int hwvideo_frame_show(hwvideo_frame *f, const hwvideo_rect *rects, int n, int scaled_w, int scaled_h, unsigned flags);
int hwvideo_show_done(hwvideo_frame *f);      /* 1: what was shown of f is on the screen, f may go back; never waits */
int hwvideo_show_wait(hwvideo_frame *f, int cs);   /* as hwvideo_show_done, waiting up to cs centiseconds (-1: until done; the GPU's
                                                 wait sleeps until its interrupt): 1 done, 0 not yet */
int hwvideo_show_way(void);                   /* the way the last call used (HWVIDEO_SHOW_...) */
const char *hwvideo_show_way_name(int way);   /* "gpu", "ipu2", "cpu", "none" */
const char *hwvideo_show_why(void);           /* why the last call didn't use a better way ("" if it used the best) */
/* physically contiguous memory, not cacheable, for hwvideo_frame_to_rgb_start's destination when it isn't the
   screen (a sprite's pixels, say); reading it back is slow (uncached): NULL if none (hwvideo_rgb_error) */
void *hwvideo_rgb_alloc(size_t size);
void hwvideo_rgb_free(void *p);

const char *hwvideo_error(const hwvideo *d);
void hwvideo_get_stats(const hwvideo *d, hwvideo_stats *s);
void hwvideo_close(hwvideo *d);
/* every decoder still open closed, and (0.4) what the coda backend keeps
   between decoders given back (the i.MX6's VPU stopped): for a program
   done with video for a while; done at exit anyway */
void hwvideo_close_all(void);

#endif
