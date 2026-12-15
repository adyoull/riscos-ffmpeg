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
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#ifndef HWVIDEO_H
#define HWVIDEO_H

#include <stddef.h>
#include <stdint.h>

#define HWVIDEO_VERSION "0.5.1"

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
} hwvideo_config;

typedef struct {
    int backend;                /* HWVIDEO_BACKEND_... */
    const char *name;           /* "vcdec", "coda", "hevcdec" */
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

/* stream decoders */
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
   HWVIDEO_OK for an I420 frame of the decoder's (vcdec's), else
   HWVIDEO_UNSUPPORTED (convert it instead) */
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

const char *hwvideo_error(const hwvideo *d);
void hwvideo_get_stats(const hwvideo *d, hwvideo_stats *s);
void hwvideo_close(hwvideo *d);
/* every decoder still open closed, and (0.4) what the coda backend keeps
   between decoders given back (the i.MX6's VPU stopped): for a program
   done with video for a while; done at exit anyway */
void hwvideo_close_all(void);

#endif
