/*
 * vcdec - H.264 decoded by the Raspberry Pi's VideoCore, from RISC OS,
 * through the VCHIQ module (in the ROM) and the firmware's MMAL service.
 *
 * For a player polled from Wimp null events: nothing here waits for the
 * decoder except open, flush and close (a few centiseconds each on a Pi 4)
 * and the rare format change. Pictures come back in display order, each
 * with the pts it was sent with.
 *
 *   vcdec_config c;
 *   vcdec_config_init(&c);
 *   c.width = 1920; c.height = 1080;
 *   if (vcdec_open(&d, &c) == VCDEC_UNSUPPORTED) ...decode in software...
 *   on each null event:
 *     while there's a packet and vcdec_send(d, data, len, pts, dts, key) == VCDEC_OK: next packet
 *     while vcdec_receive(d, &pic, planes, strides) == VCDEC_OK: show pic
 *   at the end of the file: vcdec_send_eos(d), until vcdec_receive gives VCDEC_EOF
 *   to seek: vcdec_flush(d), then send from a keyframe
 *   vcdec_close(d);
 *
 * The stream must be H.264 Annex B (start codes, SPS and PPS in band before
 * each IDR, as FFmpeg's h264_mp4toannexb makes from an MP4), one access unit
 * a call. Limits: Main, High or Baseline profile (8-bit 4:2:0), up to
 * 1920x1088; 1080p needs gpu_mem=128 or more in CONFIG/TXT (at 64 the
 * decoder stalls without a word), which vcdec_open checks.
 *
 * Core 0 only (0.4.16). With MWC (RISC OS's multicore support), call vcdec
 * from a thread on core 0, never from a worker core: it reads the VCHIQ
 * callback's counts, the decoder's pictures and the cache in SVC mode
 * (OS_EnterOS), which a worker can't enter, so it would fault there. Where
 * MWC can say which core a call is on (MWC_CurrentCore), a call on a
 * worker is refused instead: VCDEC_EINVAL, vcdec_error (or
 * vcdec_open_error) saying "... must be called on core 0". vcdec_release,
 * vcdec_close and vcdec_close_all are accepted on a worker and done at
 * vcdec's next call on core 0 (or its close_all, at exit). The planes of a
 * picture received into memory of the program's own, or held
 * (vcdec_receive_hold), are plain memory and can be read on any core.
 *
 * Part of riscos-reelhwaccel. GPL version 2 (see COPYING).
 */
#ifndef VCDEC_H
#define VCDEC_H

#include <stddef.h>
#include <stdint.h>

#define VCDEC_VERSION "0.4.21"

/* results */
#define VCDEC_OK           0
#define VCDEC_AGAIN        1   /* not now: poll again later (send: input full; receive: no picture yet) */
#define VCDEC_EOF          2   /* receive: every picture before the EOS has been taken */
#define VCDEC_ERROR       -1   /* the decoder failed; vcdec_error says why. Only vcdec_close from here */
#define VCDEC_UNSUPPORTED -2   /* this stream or size isn't for the VideoCore: decode it in software */
#define VCDEC_EINVAL      -3   /* a bad call (vcdec_error says which); the decoder carries on */

#define VCDEC_NOPTS INT64_MIN  /* no time (MMAL's TIME_UNKNOWN has the same bits) */

/* vcdec_config.flags */
#define VCDEC_NO_GPU_MEM_CHECK 1u   /* open even if gpu_mem looks too small for the size */
#define VCDEC_SYNC_RECEIVE     2u   /* wait for each picture's bulk transfer as it arrives
                                       (as MMALDecode did) instead of letting it run on */
#define VCDEC_LOG_MESSAGES     4u   /* every MMAL message to the log */
/* how pictures are copied out (default: LDM/STM eight words a loop) */
#define VCDEC_COPY_LDM8        8u   /* LDM/STM eight words a loop (the default since 0.4) */
#define VCDEC_COPY_NEON       16u   /* NEON, 64 bytes a loop (only from a user readable pool;
                                       otherwise LDM 8: NEON isn't used in SVC mode) */
#define VCDEC_COPY_LDM4      256u   /* LDM/STM four words a loop (the default before 0.4) */
/* where pictures arrive. Default (since 0.4): a cacheable Physical Memory
   Pool of contiguous pages below 1 GB, user readable (the cache cleaned and
   invalidated over each picture before it's read); if a pool can't be had
   (RISC OS before 5.23, no contiguous pages), PCI_RAMAlloc memory instead,
   said in the log and in vcdec_stats */
#define VCDEC_OUT_PMP         32u   /* a pool or nothing: no falling back to PCI memory */
#define VCDEC_OUT_UNCACHED    64u   /* the pool not cacheable (bufferable) */
#define VCDEC_OUT_PCI        128u   /* PCI_RAMAlloc memory (uncachable, privileged: copied in
                                       SVC mode), the default before 0.4 */
#define VCDEC_OUT_EARLY     1024u   /* (0.4.8's trial; since 0.4.9 the default, so this does nothing) */
#define VCDEC_OUT_AFTER_EFCH 2048u  /* (0.4.9) the old start: the output buffers to the decoder only after
                                       its first format change, or 200 cs (Reel Edit's 2 s wait) */
#define VCDEC_NO_DIRECT_IN  4096u   /* (0.4.12) the stream by bulk transfer, not read by the decoder from
                                       vcdec's buffers itself (zero copy on the input, as Linux) */
#define VCDEC_STOP_ON_PAR   8192u   /* (0.4.15) the decoder told to stop at a change of aspect or colour, as
                                       Linux's driver does (0.4.12-0.4.14 always). Then the output port must
                                       be taken down and set up again after such a format change, which
                                       vcdec doesn't do: on the Pi 4, a stream whose SPS gives its colours
                                       (BT.709) stopped there with no pictures (Reel). For tests only */
#define VCDEC_OUT_NV12     16384u   /* (0.4.17) pictures as NV12: Y, then U and V interleaved (UV) at half height,
                                       a row of UV as wide as a row of Y. vcdec_receive_hold then gives the UV
                                       plane as planes[1] and NULL as planes[2] (VCDEC_PIC_NV12 says so);
                                       vcdec_receive still gives I420. For GPUs that read NV12 (the Pi 4's TFU) */
#define VCDEC_NO_DIRECT      512u   /* (0.4.5) no direct output: every picture by bulk transfer,
                                       as before 0.4.5 */

/* vcdec_send's flags */
#define VCDEC_KEYFRAME      1u
#define VCDEC_DISCONTINUITY 2u      /* (the decoder echoes it on the picture) */

/* vcdec_picture.flags */
#define VCDEC_PIC_KEYFRAME      1u
#define VCDEC_PIC_DISCONTINUITY 2u
#define VCDEC_PIC_NV12          4u   /* (0.4.17) a held picture is NV12 (VCDEC_OUT_NV12) */

typedef struct vcdec vcdec;
typedef struct vcdec_hold vcdec_hold;

typedef struct {
    int width, height;          /* the stream's size (from the container): needed */
    unsigned flags;             /* VCDEC_NO_GPU_MEM_CHECK, ... */
    int out_buffers;            /* output buffers: 0 for 3, up to 16 (with vcdec_receive_hold: 3 + the
                                   most pictures the caller holds at once) */
    void (*log)(void *handle, const char *text);   /* optional: what the decoder does */
    void *log_handle;
} vcdec_config;

typedef struct {
    int width, height;          /* the visible picture */
    int64_t pts;                /* as sent (microseconds or any unit), or VCDEC_NOPTS */
    unsigned flags;             /* VCDEC_PIC_... */
} vcdec_picture;

typedef struct {
    unsigned sent, pictures, discarded, format_changes, flushes, recreated;
    /* where the output buffers are now (0.4): in pools, and in PCI memory */
    unsigned pool_buffers, pci_buffers;
    /* where vcdec_receive's time goes (0.4), in centiseconds in all (each
       part timed by OS_ReadMonotonicTime, so a total over many pictures):
       taking in the decoder's messages (queueing the pictures' transfers
       among them), the transfers' queueing alone, handing buffers back,
       the cache cleaned and invalidated, and the copy */
    unsigned cs_messages, cs_queue, cs_give, cs_cache, cs_copy;
    /* (0.4.1) pictures taken by vcdec_receive_hold, and held now */
    unsigned holds, held_now;
    /* (0.4.2) times claiming a pool's pages moved the program's page at
       &8000 to another physical page: should be 0 (ARMEABISupport finds
       the program by that page) */
    unsigned app_page_moves;
    /* (0.4.3) times the decoder was destroyed at the end of the stream (its
       VideoCore memory given back; a flush creates it again) */
    unsigned freed_at_end;
    /* (0.4.5) direct output: the decoder writes its pictures straight into
       vcdec's buffers (through the VideoCore's shared memory service), so
       no bulk transfer and no copy in gpu_mem. direct_on: it's set up;
       direct: the pictures that came that way */
    unsigned direct_on, direct;
    /* (0.4.7) pictures that came after the (empty) EOS buffer, taken before it */
    unsigned after_eos;
    /* (0.4.8) the start, in cs from the first access unit sent (-1: not
       yet): the first format change (and access units sent by then), the
       first picture; times the 200 cs wait ran out with no format change */
    int efch_cs, first_cs;
    unsigned efch_aus, efch_waits;
    /* (0.4.12) direct input: the decoder reads the stream straight from
       vcdec's buffers (zero copy on the input, as Linux) */
    unsigned direct_in;
    /* (0.4.13) on the program's SMEM service (shared by every decoder and encoder in it):
       messages the VideoCore sent on its own, and replies nobody was waiting for */
    unsigned smem_unasked, smem_stale;
} vcdec_stats;

void vcdec_config_init(vcdec_config *c);

/* VCDEC_OK and *out, or VCDEC_UNSUPPORTED / VCDEC_ERROR (*out NULL; the
   reason in vcdec_open_error()). */
int vcdec_open(vcdec **out, const vcdec_config *c);
const char *vcdec_open_error(void);

/* One access unit (Annex B), copied: the caller's buffer is free on return.
   VCDEC_AGAIN: the decoder's input is full; try again after a poll.
   VCDEC_UNSUPPORTED: its SPS names a profile the VideoCore can't decode. */
int vcdec_send(vcdec *d, const void *data, size_t len, int64_t pts, int64_t dts, unsigned flags);

/* The end of the stream: only when the player really is at the end (a flush
   after it costs the decoder a restart). VCDEC_AGAIN if the input is full. */
int vcdec_send_eos(vcdec *d);

/* Takes in what the decoder has sent. send, peek and receive do this too. */
int vcdec_poll(vcdec *d);

/* The next picture's size and pts, without taking it: VCDEC_OK, VCDEC_AGAIN
   or VCDEC_EOF. */
int vcdec_peek(vcdec *d, vcdec_picture *pic);

/* The next picture, copied into the caller's three planes (Y, U, V: I420,
   strides in bytes; U and V are (width+1)/2 x (height+1)/2). planes NULL:
   the picture is dropped. VCDEC_OK, VCDEC_AGAIN or VCDEC_EOF. */
int vcdec_receive(vcdec *d, vcdec_picture *pic, uint8_t *const planes[3], const int strides[3]);

/* (0.4.1) The next picture without copying it: planes and strides point
   into vcdec's own buffer (I420, user readable, the cache already made
   right), read only, valid until vcdec_release. VCDEC_OK and *hold,
   VCDEC_AGAIN or VCDEC_EOF as vcdec_receive; or VCDEC_UNSUPPORTED when
   this picture can't be held (its buffer is PCI memory, or the caller
   already holds all but 2 of the output buffers): take it with
   vcdec_receive instead. A held buffer isn't the decoder's again until
   it's released (at the next call after), so give it enough
   (vcdec_config.out_buffers). */
int vcdec_receive_hold(vcdec *d, vcdec_picture *pic, uint8_t *planes[3], int strides[3], vcdec_hold **hold);

/* A held picture given back: exactly once for each hold (a hold is
   reused for its buffer's next picture). Also after vcdec_close: a closed
   decoder's last memory goes with its last hold. NULL is ignored. It
   sends nothing to the decoder, but isn't safe against the other calls
   from another thread. */
void vcdec_release(vcdec_hold *hold);

/* (0.4.17) Where a held picture's buffer is, for a program that hands it to
   other hardware (a GPU's import): the whole buffer, base page aligned and
   size whole pages, physically contiguous from phys and page-locked (a
   Physical Memory Pool), user readable; cacheable unless VCDEC_OUT_UNCACHED
   (the ARM never writes it: the VideoCore does, and vcdec has invalidated it
   for the ARM's reads). The buffer is reused for later pictures and may be
   given back and remade: id differs for every one made, so key anything made
   over it by (base, id). The planes are where vcdec_receive_hold said, inside
   it. VCDEC_OK, VCDEC_EINVAL (not held), or VCDEC_UNSUPPORTED (its buffer is
   PCI memory, not a pool). */
typedef struct {
    void *base;
    uint32_t size, phys, id;
    int cached;
} vcdec_buffer;
int vcdec_hold_buffer(const vcdec_hold *hold, vcdec_buffer *b);
/* (0.4.19) fn(base) called just before one of the output pools vcdec_hold_buffer describes is freed (hwvideo: a GPU's
   import of it let go first); NULL for none. One for the program */
void vcdec_set_pool_freeing(void (*fn)(void *base));

/* Everything sent so far forgotten, and every picture not yet taken
   dropped (a seek): then send from a keyframe. After an EOS, the decoder is
   created again (a flush alone would lose pictures at the next EOS). */
int vcdec_flush(vcdec *d);

/* Pictures still held stay valid until released. */
void vcdec_close(vcdec *d);
/* (0.4.21) nothing more logged: for a log handle about to go before the decoder does. Any core */
void vcdec_no_log(vcdec *d);

/* (0.4.3) Every decoder still open closed, and pictures still held freed
   with it. Registered with atexit by the first vcdec_open, so a program
   that exits without closing doesn't leave decoders holding the
   VideoCore's memory until a restart (RISC OS doesn't free them). UnixLib
   doesn't run atexit's when a signal ends a program (Escape, a crash): a
   program can call this from its own handler. */
void vcdec_close_all(void);

/* Why the last call failed ("" if none). */
const char *vcdec_error(const vcdec *d);

void vcdec_get_stats(const vcdec *d, vcdec_stats *s);

/* The VideoCore's memory (gpu_mem) in MB, or 0 if the firmware doesn't say. */
unsigned vcdec_gpu_mem(void);

/* Times copying one picture's worth of the first output buffer into the
   caller's planes, reps times, as vcdec_receive would (`way`:
   VCDEC_COPY_LDM4, VCDEC_COPY_LDM8 or VCDEC_COPY_NEON (0: LDM 8); a cached pool is invalidated before
   each copy, as after a transfer). Needs a picture to have been received.
   VCDEC_OK and the time in centiseconds, or VCDEC_EINVAL. */
int vcdec_copy_benchmark(vcdec *d, unsigned way, int reps, uint8_t *const planes[3], const int strides[3],
                         unsigned *cs);

/* VCDEC_OK if an access unit's SPS (if it has one) is a profile the
   VideoCore decodes, VCDEC_UNSUPPORTED if not. */
int vcdec_check_stream(const void *data, size_t len);

#endif
