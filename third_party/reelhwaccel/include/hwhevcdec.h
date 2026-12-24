/*
 * hevcdec - HEVC (H.265) decoded by the Raspberry Pi 4's own HEVC block,
 * from RISC OS. A stateless decoder: the caller parses the stream (as
 * FFmpeg's HEVC decoder does) and gives each picture's parameters as the
 * V4L2 stateless HEVC controls (hevc_ctrls.h), its slices, and a frame to
 * decode into; hevcdec builds the block's commands (Raspberry Pi's
 * rpivid_h265.c, unchanged) and runs its two phases.
 *
 *   hevcdec_config c; hevcdec_config_init(&c); c.width = 1920; c.height = 1080;
 *   hevcdec_open(&d, &c);
 *   f = hevcdec_frame_new(d);                      (as many as the DPB needs + 1)
 *   for each picture in decoding order:
 *     hevcdec_decode(d, &pic, f, number);         (number: how later pictures'
 *                                                  DPB entries name this one)
 *     hevcdec_frame_to_i420(d, f, planes, strides)
 *   hevcdec_close(d);
 *
 * 0.1.21: core 0 only. With MWC (RISC OS's multicore support), call
 * hevcdec from a thread on core 0, never from a worker core: it drives the
 * block and the cache in SVC mode (OS_EnterOS), which a worker can't
 * enter, so it would fault there. Where MWC can say which core a call is
 * on (MWC_CurrentCore), a call on a worker is refused instead:
 * HEVCDEC_ERROR (NULL from hevcdec_frame_new), hevcdec_error (or
 * hevcdec_open_error) saying "... must be called on core 0"; the decoder
 * carries on. hevcdec_frame_free, hevcdec_close and hevcdec_close_all are
 * accepted on a worker and done at hevcdec's next call on core 0 (or its
 * close_all, at exit). The _only conversions of a prepared frame are for
 * workers, as before (0.1.18).
 * 0.1.19: stats.phys_low/phys_high (where the block's buffers are).
 * 0.1.18: converting on another thread (MWC's worker cores, say):
 * hevcdec_frame_prepare on the decoder's thread, then the _only
 * conversions anywhere.
 * 0.1.17: on RISC OS on Linux, a picture's slices go to Linux's rpivid in
 * one request (one buffer, the slice parameters as an array), as Linux's
 * own programs give them: one job a picture. One slice a request only
 * when they don't fit (or config.slice_by_slice). stats.lx_whole and
 * lx_by_slice count each way.
 * 0.1.16: on RISC OS on Linux, cacheable frames when Linux's rpivid allows
 * cache hints (ROL's kernel 6.6.78-18 on): converting them is as quick as
 * on native RISC OS. stats.cached_frames says so.
 * 0.1.15: on RISC OS on Linux (ROL), with Linux's rpivid driver (the
 * kernel's own copy of the same block's driver, through V4L2's stateless
 * decoder interface) when there's no block to drive directly: chosen at
 * hevcdec_open, the same calls either way. hevcdec_frame_export gives a
 * frame there as a Linux dmabuf, to be shown without a copy (rol-fb's
 * overlay); stats.backend says which.
 * 0.1.12: the halved conversion row by row too (hevcdec_convert_benchmark
 * bits 0), to time against column by column into memory that isn't cached.
 * 0.1.11: a frame is cleaned and invalidated once after the block writes
 * it, not on every conversion; hevcdec_frame_done (without waiting);
 * stats of conversions that waited, and of cleans.
 * 0.1.10 (from a code audit): halving 10-bit no longer turns the brightest
 * pixels black; halving to the frame's last chroma row doesn't read below
 * it; a picture size change restarts rpivid (its motion-vector buffers
 * were reused at the old size); a refused picture no longer gives its
 * slice buffer to the next while phase 1 may still read it; pictures with
 * more than 16 references, or slices longer than their data, refused;
 * conversions check their window and return a result.
 * 0.1.9: hevcdec_frame_to_i420_half (straight into a half-size overlay)
 * and hevcdec_frame_decoder (frames handed out unconverted by hevc_hwdec).
 * 0.1.8: the block kept busy while frames are converted (phases seen
 * finishing between columns); 10-bit rows unpacked straight into the
 * planes; hevcdec_convert_benchmark.
 * 0.1.7: 10-bit too (config.bit_depth; frames NV12_10_COL128, converted to
 * 16-bit samples by hevcdec_frame_to_i420_16, or to 8-bit), and sizes up
 * to 4096x4096 (4K) tested.
 * 0.1.5: 8-bit 4:2:0 only; output frames cacheable (unless the config
 * says not), converted with NEON; pictures one at a time, or pipelined
 * (config.pipelined: hevcdec_decode returns at once, hevcdec_frame_wait). Streams without scaling
 * lists are given flat ones (the block needs its factors loaded).
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#ifndef HWHEVCDEC_H
#define HWHEVCDEC_H

#include <stddef.h>
#include <stdint.h>
#include "hevc_ctrls.h"

#define HEVCDEC_VERSION "0.1.24"

#define HEVCDEC_OK           0
#define HEVCDEC_ERROR       -1   /* hevcdec_error says why */
#define HEVCDEC_UNSUPPORTED -2   /* not for the block (size, depth, chroma format) */

typedef struct hevcdec hevcdec;
typedef struct hevcdec_frame hevcdec_frame;

typedef struct {
    int width, height;          /* the largest picture to come (frames are made this size) */
    int bit_depth;              /* 8 (default) or 10 (0.1.7): the stream's; frames are made for it */
    int cached_frames;          /* 1 (default): output frames cacheable, much quicker to read */
    int pipelined;              /* 0 (default): hevcdec_decode waits for its picture. 1: it returns
                                   once the picture is given to the block (hevcdec_frame_wait for it),
                                   so the block decodes while the program works (phase 1 of the next
                                   picture alongside phase 2 of the last) */
    void (*log)(void *handle, const char *text);
    void *log_handle;
    int slice_by_slice;         /* (0.1.17, Linux's rpivid only) 1: one slice a request, as before 0.1.17,
                                   not a picture's slices in one */
    int no_clear_frames;        /* (0.1.20, native RISC OS) 1: output frames aren't cleared when made. The
                                   block writes every sample of a picture it decodes, so only a picture
                                   that failed would show what the memory held before. Clearing a 4K
                                   frame takes a large part of the time to make it */
} hevcdec_config;

typedef struct {
    const struct v4l2_ctrl_hevc_slice_params *params;
    const uint8_t *data;        /* the slice's NAL unit, emulation prevention bytes kept */
    size_t size;
} hevcdec_slice;

typedef struct {
    const struct v4l2_ctrl_hevc_sps *sps;
    const struct v4l2_ctrl_hevc_pps *pps;
    const struct v4l2_ctrl_hevc_decode_params *dec;    /* dpb[].timestamp: the numbers given to hevcdec_decode */
    const struct v4l2_ctrl_hevc_scaling_matrix *scaling;  /* or NULL */
    unsigned int nslices;
    const hevcdec_slice *slices;
} hevcdec_picture;

typedef struct {
    unsigned pictures, phase1_retries;
    unsigned cs_phase1, cs_phase2;      /* waiting for each phase, centiseconds in all */
    unsigned cs_cache;                  /* cleaning and invalidating cached frames before reading */
    unsigned cs_wait;                   /* the program waiting for the block, in all */
    int cached_frames;                  /* the frames are cacheable */
    /* buffers the block wrote past the end of (each has a guard area after
       it, so no harm done), the most bytes past any, and which that was */
    unsigned overruns, overrun_max;
    const char *overrun_what;
    /* (0.1.6) times claiming the block's memory moved the program's page
       at &8000 to another physical page: should be 0 (ARMEABISupport finds
       the program by that page) */
    unsigned app_page_moves;
    /* (0.1.8) times the program had to wait for the block (cs_wait's count) */
    unsigned waits;
    /* (0.1.11) conversions that had to wait for their picture (counted in
       waits and cs_wait too), and the centiseconds those waits took; times
       a frame was cleaned and invalidated (once after the block writes it,
       however many conversions read it: cs_cache's count) */
    unsigned convert_waits, cs_convert_wait;
    unsigned cache_cleans;
    /* (0.1.13) frames now (including any freed but not yet gone), their
       bytes, and frames hevcdec_frame_free has given back */
    unsigned frames, frames_freed;
    unsigned long long frames_bytes;
    /* (0.1.15) HEVCDEC_BACKEND_BLOCK (the block, driven directly) or
       HEVCDEC_BACKEND_LINUX (Linux's rpivid, on RISC OS on Linux) */
    int backend;
    /* (0.1.17, Linux's rpivid) pictures given to it whole (all their slices in one request), and
       slice by slice (one request each, the frame held between: they didn't fit one) */
    unsigned lx_whole, lx_by_slice;
    /* (0.1.19, the block) the physical addresses of the buffers made: lowest, and highest + 1 */
    uint32_t phys_low, phys_high;
} hevcdec_stats;

#define HEVCDEC_BACKEND_BLOCK 0
#define HEVCDEC_BACKEND_LINUX 1

/* (0.1.15) A frame as a Linux dmabuf (Linux's rpivid only), for showing it
   without a copy: fd (hevcdec's, the same each time for the frame's
   buffer, valid until the decoder closes: don't close it), the DRM
   format ('NV12', or 'P030' for 10-bit), the modifier (DRM_FORMAT_MOD_BROADCOM_SAND128_COL_HEIGHT of col_height),
   the frame's buffer size in samples (width x height: the picture is the
   SPS's output window inside it), col_height (lines in each 128-byte
   column: luma rows, then chroma from row height), and its bytes. */
typedef struct {
    int fd;
    uint32_t drm_format;
    uint64_t modifier;
    unsigned width, height, col_height, size;
} hevcdec_export;

void hevcdec_config_init(hevcdec_config *c);
int hevcdec_open(hevcdec **out, const hevcdec_config *c);
const char *hevcdec_open_error(void);

/* An output frame (NV12, or 10-bit NV12 three samples a word, in 128-byte
   columns, as the block writes it); NULL
   if there's no memory. Frames go with hevcdec_close, or hevcdec_frame_free. */
hevcdec_frame *hevcdec_frame_new(hevcdec *d);

/* (0.1.13) A frame no longer wanted: not a reference of any picture still
   to be given, and not to be converted again. Its memory (and logical
   address space: a 4K 10-bit frame is 16.6 MB) goes back to RISC OS
   without waiting: at once if the block has finished every picture given
   so far, otherwise at a later call (hevcdec_decode, _frame_new,
   _frame_done, _finish), once it has, since it may be reading the frame as
   a reference. HEVCDEC_OK, or HEVCDEC_ERROR if f isn't one of d's frames
   (or was freed already). A dead decoder keeps its memory, as at close. */
int hevcdec_frame_free(hevcdec *d, hevcdec_frame *f);

/* Decodes one picture into f: waiting for the block, or (pipelined) only
   until it's given to it. f may be a frame still being decoded or one a
   later picture no longer refers to (it's waited for first). HEVCDEC_OK,
   or HEVCDEC_ERROR (hevcdec_error; the decoder can carry on with the next
   IRAP picture), or HEVCDEC_UNSUPPORTED. */
int hevcdec_decode(hevcdec *d, const hevcdec_picture *pic, hevcdec_frame *f, uint64_t number);

/* Waits for f's picture (pipelined): HEVCDEC_OK when it's decoded, or
   HEVCDEC_ERROR (the block failed it, or the decoder stopped). */
int hevcdec_frame_wait(hevcdec *d, hevcdec_frame *f);
/* Waits for every picture given (before a seek, say) */
int hevcdec_finish(hevcdec *d);
/* (0.1.11) Without waiting: 1 if f's picture is decoded (or failed, or was
   never given to the block, or the decoder stopped), so converting it
   won't wait; 0 while the block is still at it. Sees phases that have
   finished and starts the next, as the other calls do. For a player that
   has fallen behind: show a picture that's done, keep the one on screen
   rather than wait for one that isn't. */
int hevcdec_frame_done(hevcdec *d, const hevcdec_frame *f);

/* Part of the frame's picture as planar 8-bit 4:2:0: w x h from (x, y) in
   luma samples (the SPS's output window; x and y even), U and V
   (w+1)/2 x (h+1)/2. From a 10-bit decoder: each sample's top 8 bits
   (truncated, not rounded or dithered). (0.1.10) HEVCDEC_OK;
   HEVCDEC_UNSUPPORTED for a window outside the frame or x or y odd;
   HEVCDEC_ERROR if the picture can't be finished (the decoder stopped).
   (Before 0.1.10 it returned nothing and didn't check.) */
int hevcdec_frame_to_i420(hevcdec *d, const hevcdec_frame *f, uint8_t *const planes[3], const int strides[3], int x,
                          int y, int w, int h);
/* (0.1.7) The same as 10-bit samples in 16-bit words (FFmpeg's
   AV_PIX_FMT_YUV420P10 on a little-endian machine; strides in bytes, planes
   2-byte aligned): a 10-bit decoder only (else HEVCDEC_UNSUPPORTED) */
int hevcdec_frame_to_i420_16(hevcdec *d, const hevcdec_frame *f, uint16_t *const planes[3], const int strides[3], int x,
                             int y, int w, int h);
/* (0.1.8) While a frame is converted, hevcdec sees phases finish and
   starts the next (pipelined: the block decodes the next picture while
   the program copies this one).
   For measuring (HEVCTest -K): f converted n times the given way (0
   column by column, the default; 1 row by row; 2 column by column with
   preloading; 3 10-bit through a row buffer, as 0.1.7), to bits 8 or 16
   (16: a 10-bit decoder), each time as hevcdec_frame_to_i420(_16) does it
   (the cache cleaned and invalidated first); the centiseconds taken in
   *cs. (0.1.12) bits 0: halved (as hevcdec_frame_to_i420_half: w x h
   the output's size), way 0 column by column or 1 row by row.
   HEVCDEC_OK, or HEVCDEC_UNSUPPORTED. */
/* (0.1.9) The decoder a frame belongs to (for a caller handed frames by
   FFmpeg's hevc_hwdec with output_hw: data[3] is the hevcdec_frame) */
hevcdec *hevcdec_frame_decoder(const hevcdec_frame *f);
/* (0.1.9) The window w*2 x h*2 from (x, y) halved into w x h (U and V
   (w+1)/2 x (h+1)/2) of planar 8-bit 4:2:0: each sample the rounded mean
   of a 2x2 block (a 4K picture into an HD-sized overlay, in one pass);
   from a 10-bit decoder, the means rounded to 8 bits. x a multiple of 4, y
   even. HEVCDEC_OK, or HEVCDEC_UNSUPPORTED (outside the frame). */
int hevcdec_frame_to_i420_half(hevcdec *d, const hevcdec_frame *f, uint8_t *const planes[3], const int strides[3], int x,
                               int y, int w, int h);
/* (0.1.18) Converting on another thread. Every other call, the conversions above
   included, belongs to one thread at a time: they poll the block and start its
   next phase, and change the decoder's state. These don't:
   - hevcdec_frame_prepare(d, f), on the decoder's own thread, without waiting:
     1 if f's picture is decoded and f is now ready (its cache cleaned and
     invalidated, once, as the conversions above do it); 0 while the block is
     still at it (call again later); HEVCDEC_ERROR if the block failed the
     picture or the decoder stopped (hevcdec_error says why).
   - hevcdec_frame_to_i420_only, _16_only, _half_only: as hevcdec_frame_to_i420,
     _16 and _half, for a prepared frame, from any thread, at the same time as
     the decoder's thread goes on decoding (or converting other frames). They
     read only the frame's memory and what prepare kept in it: no SWIs, no cache
     maintenance, nothing of the decoder's, no error text (HEVCDEC_OK;
     HEVCDEC_UNSUPPORTED for a bad window, or 16-bit from an 8-bit decoder;
     HEVCDEC_ERROR if f isn't prepared). They don't poll the block, so it's the
     decoder's thread that keeps it going meanwhile.
   The frame stays prepared until it's given to hevcdec_decode or
   hevcdec_frame_free: don't do either while another thread is converting it,
   and don't close the decoder then. (The cache maintenance at prepare is done
   by address to the point of coherency, which on a multicore Pi reaches every
   core's caches, since RISC OS maps memory shareable there.) */
int hevcdec_frame_prepare(hevcdec *d, const hevcdec_frame *f);
int hevcdec_frame_to_i420_only(const hevcdec_frame *f, uint8_t *const planes[3], const int strides[3], int x, int y, int w,
                               int h);
int hevcdec_frame_to_i420_16_only(const hevcdec_frame *f, uint16_t *const planes[3], const int strides[3], int x, int y,
                                  int w, int h);
int hevcdec_frame_to_i420_half_only(const hevcdec_frame *f, uint8_t *const planes[3], const int strides[3], int x, int y,
                                    int w, int h);
#define HEVCDEC_CONVERT_WAYS 4
int hevcdec_convert_benchmark(hevcdec *d, const hevcdec_frame *f, void *const planes[3], const int strides[3], int bits,
                              int x, int y, int w, int h, int way, int n, unsigned *cs);

/* (0.1.15) Waits for f's picture, then fills *e: HEVCDEC_OK;
   HEVCDEC_UNSUPPORTED with the block (its frames aren't Linux's);
   HEVCDEC_ERROR (hevcdec_error). */
int hevcdec_frame_export(hevcdec *d, const hevcdec_frame *f, hevcdec_export *e);

/* (0.1.22) Where a frame's buffer is, for a program that hands it to other
   hardware (a GPU's import; native RISC OS only: under RISC OS on Linux,
   HEVCDEC_UNSUPPORTED, see hevcdec_frame_export). The whole buffer: base page
   aligned, size whole pages, physically contiguous from phys and page-locked
   (a Physical Memory Pool), user readable; cacheable unless the config said
   not (the block writes it; the ARM never does). The layout is SAND, as
   Linux's V4L2_PIX_FMT_NV12_COL128 (8-bit) or NV12_10_COL128 (10-bit, three
   samples a word): 128-byte wide columns col_stride bytes apart (the column
   height x 128); in each column the Y rows, then from c_off bytes into it the
   interleaved UV rows at half height. A frame's buffer is its own while the
   frame exists; id is different for every frame made. Any thread: it reads
   only the frame. HEVCDEC_OK, or HEVCDEC_UNSUPPORTED. */
typedef struct {
    void *base;
    uint32_t size, phys, id;
    int cached;
    uint32_t col_stride, c_off;
    int ten;                    /* 10-bit (SAND30) */
} hevcdec_buffer;
int hevcdec_frame_buffer(const hevcdec_frame *f, hevcdec_buffer *b);

const char *hevcdec_error(const hevcdec *d);
void hevcdec_get_stats(const hevcdec *d, hevcdec_stats *s);
void hevcdec_close(hevcdec *d);
/* (0.1.24) nothing more logged: for a log handle about to go before the decoder does. Any core */
void hevcdec_no_log(hevcdec *d);

/* (0.1.14) The decoder still open, if any, closed with its frames.
   Registered with atexit by the first hevcdec_open, so a program that
   exits without closing doesn't leave the block's memory and interrupt
   claimed. UnixLib doesn't run atexit's when a signal ends a program: a
   program can call this from its own handler. */
void hevcdec_close_all(void);

/* (0.1.24) A decoder's buffers kept when it's done with them, up to
   max_bytes in all, for the next decoder this program opens. Most of what
   opening a decoder and making its frames costs is claiming their memory a
   page at a time; a second film of the same size has it already. 0 (as at
   the start): nothing is kept, and what was kept is given back now.
   What's kept is taken from the machine until the program gives it back:
   with hevcdec_keep_buffers(0) (when it's been idle for a while, say), by
   opening a film of another size (the frames), by hevcdec_close_all, or by
   exiting (as hevcdec_close_all: atexit). If a buffer can't be made, what's
   kept is given back and it's tried again. A frame's buffer may then be
   memory an earlier frame had, whatever decoder it was: a program that gave
   a frame to other hardware must have finished with it before it frees the
   frame, as always. Under RISC OS on Linux the buffers are Linux's and none
   are kept. Core 0 only (HEVCDEC_ERROR on an MWC worker, nothing changed). */
int hevcdec_keep_buffers(size_t max_bytes);
/* bytes kept now, no decoder's (0 if none) */
size_t hevcdec_kept_bytes(void);

#endif
