/*
 * reelcore.c - the player core of riscos-ffmpeg: plays a video file with its
 * sound and gives each picture at its time, with FFmpeg. No EGL. One
 * thread, except for network addresses, which are opened and read by a
 * thread of their own (see "Network sources"). See reelcore.h. Part of
 * riscos-ffmpeg. LGPL 2.1 or later.
 */
#include <SDL.h>
#include <pthread.h>
#include <sched.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>                       /* (sysconf) */

#include "libavformat/avformat.h"
#include "libavfilter/avfilter.h"
#include "libavfilter/buffersink.h"
#include "libavfilter/buffersrc.h"
#include "libavcodec/avcodec.h"
#include "libavutil/opt.h"
#ifdef REELCORE_HEVCDEC
#include <hwhevcdec.h>                     /* the HEVC block's frames, converted when shown */
#endif
#ifdef REELCORE_HWVIDEO
#include <hwvideo.h>                       /* (hwvideo_probe, hwvideo_close_all) */
#endif
#ifdef REELCORE_VCDEC
#include <vcdec.h>                         /* (vcdec_close_all) */
#endif
#include "reelcore.h"
static void cur_changed(ReelCore *v);
#include "libavutil/avstring.h"
#include "libavutil/channel_layout.h"
#include "libavutil/display.h"
#include "libavutil/imgutils.h"
#include "libavutil/pixdesc.h"
#include "libavutil/time.h"
#include "libswresample/swresample.h"
#include "libswscale/swscale.h"
#include "reelcore.h"
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>                 /* reelcore_halve: 2x2 averages, 8 at a time */
#define REELCORE_NEON 1
#endif
/* Subtitles and the stats panel blended into the picture: NEON, columns
   worked out once a placing, and the layer's colours only for new pixels.
   REELCORE_PLAIN_LAYERS: the plain C for all of it (blend_test draws with
   both and compares). */
#if defined(REELCORE_NEON) && !defined(REELCORE_PLAIN_LAYERS)
#define LAYER_NEON 1
#endif

/* On RISC OS the sound goes straight to SharedSoundBuffer/StreamManager
   from this (the caller's) thread: StreamManager plays it from interrupts,
   so nothing depends on a thread being scheduled. SDL's audio needs its own
   thread to take the queued sound, and in a Wimp task that only runs while
   the task is paged in, which on the Pi wasn't enough (Reel 0.1.4: the queue
   never drained). REELCORE_AUDIO=sdl uses SDL anyway. REELCORE_SSB builds the
   same code for the host test, with fake SWIs. */
#if defined(__riscos__) || defined(REELCORE_SSB)
#define USE_SSB 1
#include <kernel.h>
#endif

#define QMAX          12     /* room for decoded frames kept ahead of the clock */
#define QROOM         (QMAX - 2)  /* a decoder's frames taken while fewer than this wait (yadif
                                    can give 2 a frame): the rest stay in the decoder */
#define HIST_N        10     /* pictures kept for stepping back */
#define PICS_AHEAD    0.13   /* seconds of pictures decoded ahead: rides out a slow one */
#define PICS_MIN      3      /* (as before, for 24-30 fps) */
#define PICS_MAX      8      /* 60 fps; below QMAX, so a packet giving 2 never pushes one out */
#define HB_4K_AHEAD   6      /* the HEVC block's pictures over 1080p kept ahead at most (each a 12.6-16.6 MB frame
                                in a Physical Memory Pool: memory and logical address space; devkit 0.2.15 gives
                                them back once let go) */
#define PRE_IN_HAND   4      /* ... the converters' jobs in hand at most (a converter each, and one more waiting) */
#define HB_PRE_AHEAD  QROOM  /* ... and with the converters on (MWC), pictures kept ahead over 1080p, of which no
                                more than HB_4K_AHEAD the block's frames: the rest converted, 3-12 MB each (pics_wanted) */
#define AUDIO_AHEAD   0.25   /* seconds of sound kept queued (SDL) */
#define SOUND_HOLD_MAX 10.0  /* seconds the sound waits for the first picture at most (sound_held) */
#define SSB_AHEAD     0.5    /* and with SharedSoundBuffer: rides out a busy desktop */
/* (reelcore_set_audio_lead: from REELCORE_LEAD_MIN to REELCORE_LEAD_MAX instead) */
#define SSB_BLOCK     2048   /* sample frames per StreamManager block */
#define READ_BUDGET   64     /* packets read per reelcore_update at most */
#define DECODE_BUDGET 8      /* video packets decoded per reelcore_update at most */
#define VPU_CATCH_UP  0.05   /* seconds the ARMX6's VPU is fed back to back, behind (fill) */
#define VPU_AHEAD     6      /* pictures it has been given and not handed out yet, kept at (vpu_feed) */
#define VPU_BEHIND    0.2    /* seconds behind before it's told to skip pictures, when drawing is the limit (hb_skip) */
#define DRAW_SLOW_FOR 2.0    /* ... as it is for this long after a decoded picture was dropped as late */
#define VPU_SENT      32     /* ... its last packets' times remembered (more than it and FFmpeg hold) */
#define RATE_PKTS     24     /* packets the stream's picture rate is told from (rate_note) */
#define RATE_CHANGE   0.15   /* ... taken when it differs by this much */
#define VPK_MAX_BYTES (48 << 20)  /* video packets read ahead (for the sound) at most */
#define LATE_SKIP     0.3    /* this far behind: skip decoding non-reference frames, */
#define LATE_KEYS     1.5    /* this far: decode only keyframes, */
#define LATE_OK       0.05   /* until this close again */
#define HB_WAIT_MAX   0.25   /* the HEVC block's picture not done: left this long at most (reelcore_update) */
#define HB_DROP_LATE  0.5    /* the HEVC block's pictures this late given back unconverted (vc_drop) */
/* a hardware decoder, no sound: behind by more than two pictures (where
   drop_before gives them back) with nothing in hand, */
#define SLIP_AFTER    0.5    /* for this long: the timer moved back to the next picture (slip_check), */
#define SLIP_AHEAD    0.15   /* and this much more: time to decode some in hand again; */
#define SLIP_AGAIN    5.0    /* not again for this long (a machine too slow for the video: dropped, not slowed) */
/* Deblocking turned off by itself: when pictures take longer to decode
   than FAST_SLOW of the time between them (or they're LATE_FAST behind
   and take over FAST_BUSY: a hiccup on a video that decodes easily, going
   full screen say, isn't the decoding's fault). On again after FAST_HOLD
   seconds if they take under FAST_EASY (deblocking is about a quarter of
   H.264 decoding: about 0.8 back on, under FAST_SLOW, no see-saw); and
   since how much deblocking costs varies (Reel 0.1.20-autofast1: a 1080p
   trailer full screen kept it off for good), tried on again every
   FAST_PROBE seconds while decoding keeps up, the wait doubling (to
   FAST_PROBE_MAX) each time it had to go straight off again. */
#define FAST_SLOW     0.9
#define FAST_BUSY     0.75
#define FAST_EASY     0.6
#define LATE_FAST     0.1
#define FAST_HOLD     5.0
#define FAST_PROBE    10.0
#define FAST_PROBE_MAX 160.0
#define FAST_REGRET   8.0    /* off again this soon after a try: the try failed */
#define NET_AHEAD     30.0   /* network: seconds read ahead of the picture shown (a slow or bursty connection rides out more) */
#define NET_MAX_BYTES (48 << 20)  /* ... and at most this much */
#define NET_LOW       3.0    /* below this, reelcore_update gives the reader time */
#define NET_REOPENS   5      /* tries at opening the sound's own address again after it stopped early */
#define NET_LIVE_START 4.0   /* a live stream: seconds read before its first picture is shown ... */
#define NET_LIVE_WAIT  10.0  /* ... waiting at most this long for them */
#define NET_LIVE_INDEX "-6"  /* live HLS: started this many segments behind the newest (FFmpeg: -3) */

struct Net;

/* something drawn into the picture (the stats panel, a subtitle) */
typedef struct {
    uint8_t *rgba;                     /* premultiplied R,G,B,A, w x h */
    /* the same for blending into Y,Cb,Cr in yuv_c's colours (made when
       wanted): planes of Y*a, Cb*a, Cr*a (w x h each), and 255-a */
    uint16_t *pm;
    uint8_t *ia;
    int w, h, yuv_c;
    int dirty0, dirty1;                /* rows [dirty0, dirty1) to make again (the rest are yuv_c's) */
} Layer;
typedef struct { const Layer *L; int x0, y0; double sx, sy; } Place;

#define SUB_TRACKS  32
#define SUB_MAX     8192               /* subtitle events kept */
#define SUB_BITMAPS 8                  /* ... of them pictures (DVD, Blu-ray) */
#define SPARE_PACKETS 16               /* packets kept for use again (not a malloc and free each) */
typedef struct {
    double start, end;                 /* the picture's time (end: INFINITY = until the next) */
    char *text;                        /* Latin-1, lines apart by \n; or: */
    uint8_t *rgba;                     /* a picture, premultiplied, w x h ... */
    int x, y, w, h, cw, ch;            /* ... at x, y on a cw x ch canvas */
    unsigned id;
} SubEvent;
typedef struct { int stream; char *path; } SubTrack;   /* the file's stream, or a file */

/* The GPU's way (RISC3D's YUV present on the ARMX6's GC320) is quicker
   than IPU2 up to 720p, and for bigger pictures when the height isn't
   changed: another height takes the GC320 a second pass over the picture
   (EtnaRender's times at 1080p: 15.5 ms at its own size, 28.6 to 1440x810;
   IPU2's 44 and 28-33). In Reel, the VPU decoding meanwhile, 1080p30
   full screen took 38-48 ms a picture by the GPU and 45-60 by IPU2, and to
   1440x810 57-63 and 38-47 (EtnaRender 0.35, 22 Dec). Bigger pictures
   shown at another height go to IPU2. REELCORE_GPU_MAX (pixels) changes
   the limit. */
#define GPU_MAX_PIXELS (1280L * 720)
/* Neither the GPU nor IPU2 took a picture (on a TRGB screen IPU2 can't: it
   writes TBGR), so hwvideo's ARM way showed it: nearest pixel, and slower
   than swscale (94 ms against 22 at 1080p). swscale instead for this long,
   then hwvideo asked again; twice as long each time in a row, up to the
   second figure */
#define ARM_WAY_RETRY_US     2000000
#define ARM_WAY_RETRY_MAX_US 32000000

struct ReelCore {
    int flags;
    AVFormatContext *fmt;
    AVFormatContext *afmt;             /* the sound from another address (yt-dlp's
                                          bestvideo+bestaudio), or NULL: it's in fmt */
    struct Net *net;                   /* network: the reading thread, or NULL */
    char *title;                       /* ReelCoreSource.title, or NULL */
    int ready;                         /* opened and set up (async opening: not yet) */
    /* (REELCORE_ASYNC) the decoders set up by a thread of their own, so the
       caller keeps going meanwhile: a 4K HEVC block's frames take 2-3 s to
       make (their pages claimed), which held a Wimp task that long */
    pthread_t setup_th;
    pthread_mutex_t setup_lock;
    int setup_state;                   /* 0 not started, 1 running, 2 done, -1 failed */
    int setup_started;                 /* (the thread to be joined) */
    char *async_url, *async_audio_url; /* a file opened by that thread too (its probing reads and decodes) */
    double lpts[2];                    /* local file + separate sound: the last packet */
    int leof[2];                       /* read from each, and which have ended */
    int vs, as;                        /* stream indexes, -1 = none */
    AVCodecContext *vdec, *adec;
    AVPacket *pkt;
    AVFrame *frame;                    /* decoding scratch */
    int w, h;                          /* display size (aspect applied) */
    double fps, duration;

    /* decoded frames waiting for their time */
    AVFrame *q[QMAX];
    double qpts[QMAX];
    int qn;
    /* video packets read but not decoded yet: the file is read as far as
       the sound needs, however slowly the pictures decode (Reel 0.1.6 on the
       Pi: 7 pictures waiting blocked reading, the sound ran dry at 0.5 s
       and its clock stopped with it) */
    AVPacket **vpk;
    int vpk_head, vpk_n, vpk_cap;
    size_t vpk_bytes;
    /* sound packets read but not decoded yet: decoded as the sound queue
       needs them. Decoding each as it was read let a video skipping to
       key frames (far behind: a 4K film on a Pi) race through the file
       and push 15 s of sound at StreamManager, which refused it, and the
       sound was given up */
    AVPacket **apk;
    int apk_head, apk_n, apk_cap;
    size_t apk_bytes;
    int aflushed;                      /* the sound decoder has been sent the end */
    int vflushed;                      /* the video decoder has been sent the end */
    int skipping;                      /* behind: non-reference frames aren't decoded */
    unsigned skip_spells;

    /* for reelcore_stats */
    unsigned n_decoded, n_shown;
    unsigned n_sent;                   /* video packets the decoder took */
    double rate_pts[RATE_PKTS];        /* the times of the last video packets read (rate_note) */
    int rate_n;
    int from_io;                       /* read through the caller's callbacks (reelcore_open_io) */
    unsigned n_sent_skipping;          /* ... with skip_frame on */
    unsigned n_backwards;              /* pictures out with a time not after the last's (the same counts too) */
    double last_dec_pts;               /* the last picture out's time (-1e9: none since a seek) */
    int64_t t_decode, t_audio, t_convert;   /* microseconds */
    int conv_w, conv_h;
    AVFrame *cur;                      /* the current frame (NULL before the first) */
    double cur_pts;
    int need_first;                    /* show the next frame at once, and sync to it */
    double seek_target;                /* drop pictures before this; <0 = none */
    double aseek_target;               /* and sound */

    int eof_demux, eof_video, eof_audio;

    /* sound */
    SDL_AudioDeviceID dev;
    SwrContext *swr;
    int rate, bytes_per_sec;
    double audio_end;                  /* pts at the end of the queued sound; <0 = unknown */
    double audio_in;                   /* pts at the end of the sound decoded; <0 = unknown (gap_before) */
    int64_t hold_t0;                   /* when the sound began to wait for the first picture (sound_held); 0 not yet */
    double gap_left;                   /* seconds of silence still to queue for a gap in the sound (gap_feed) */
    int audio_clock;                   /* the sound is the clock */
    int stalled;                       /* the sound device stopped playing: no sound now */
    char audio_note[96];               /* why there's no sound, for reelcore_info */
    /* the clock: the system timer, steered by the sound (clock_smooth) */
    int sm_valid;
    double sm_raw, sm_last, sm_step;   /* the last sound reading, what we said, a step's size */
    double sm_base;                    /* the clock at sm_t */
    int64_t sm_t, sm_prev;             /* when sm_base was set; the last look at the sound */
    double sm_err_sum;                 /* |sound - clock| at each step, and how many */
    unsigned sm_err_n;
    /* how evenly the pictures come (reelcore_stats' pace_*) */
    int64_t pace_t;                    /* when the last picture was handed out ... */
    double pace_pts;                   /* ... and its time in the file */
    unsigned pace_seq;                 /* n_shown + dropped then: the next must follow it */
    double pace_sum;
    unsigned pace_n;
    double clock_seen;                 /* the clock when reelcore_update last looked (-1e9: not yet) */
    double stall_clock;                /* the sound clock when it last moved ... */
    int64_t stall_since;               /* ... and when that was */
    int64_t live_wait_t0;              /* a live stream: when its first picture began waiting for NET_LIVE_START */
    int live_hold;                     /* ... waiting now (shown as buffering) */
    double latency;                    /* the device's own buffer, seconds */
    uint8_t *abuf, *mixbuf;
    unsigned mixbuf_size;              /* (mixbuf: the sound at the volume set, SDL) */
    uint8_t *scratch;                  /* reelcore_draw_yuv420's rows (av_fast_malloc) */
    unsigned scratch_size;
    AVPacket *spare_pkt[SPARE_PACKETS];   /* packets given back, used again (vpk/apk) */
    int nspare_pkt;
    uint64_t aud_added;                /* bytes given to aud_queue, in all */
    double aq_q0;                      /* fill(): the sound queued when it last asked the device */
    uint64_t aq_added0;                /* ... and aud_added then */
    int aq_valid;
    int64_t swr_in_rate, swr_in_fmt;   /* what v->swr was made for (swr_follow) */
    AVChannelLayout swr_in_layout;
    AVFrame *tempo_feed_frame;         /* tempo_feed's frame, used again */
    unsigned sev_gen;                  /* changes when events are added or cleared (indices move) */
    unsigned sub_first_gen;            /* sub_render: events before sub_first ended by sub_first_t */
    int sub_first;
    double sub_first_t;
    int abuf_size;
    int volume;                        /* 0..SDL_MIX_MAXVOLUME (mixed in: SDL) */
    double vol;                        /* 0..1, as set */
    double speed;                      /* playback speed, 0.5..2 (1 = normal) */
    AVFilterGraph *tempo;              /* atempo: the sound at speed, same pitch */
    AVFilterContext *tempo_in, *tempo_out;
    AVFrame *tempo_frame;
    int fast;                          /* fast decoding: no deblocking filter */
    int vc;                            /* H.264 decoded in hardware: h264_reelhw (the VideoCore or the
                                          ARMX6's VPU) or h264_vchiq (the VideoCore) */
    char vc_name[48];                  /* ... which, for Media info and the log */
    int vc_vpu;                        /* ... the i.MX6's VPU (not the VideoCore) */
    int vpu_busy;                      /* the i.MX6's VPU refused: another program has it */
    int vc_rgb;                        /* ... its pictures convertible by the IPU (REELCORE_HW_RGB, zero copy) */
    int vc_keep;                       /* ... pictures it has buffers for reelcore to keep (pics_wanted) */
    double sent_pts[VPU_SENT];         /* the i.MX6's VPU: the times of the last packets it was given (vpu_ahead) */
    int sent_n;
    unsigned dropped_seen;             /* v->dropped when last looked at, and when it had grown (drawing_slow) */
    int64_t dropped_at;
    int64_t vpu_late_t0;               /* ... behind since (hb_skip), 0: not */
    int feeding;                       /* vpu_feed: packets given though the queue of pictures is full */
    int vc_inplace;                    /* ... its pictures left in its buffers (REELCORE_HW_RGB or _YUV) */
    AVFrame *rgb_frame;                /* the picture being shown (reelcore_draw_hw_start), held until done */
    int64_t rgb_t0, t_rgb;             /* when it started; total time from start to done (us) */
    unsigned rgb_n, rgb_refused;
    int rgb_done;                      /* 1 once rgb_advance has seen it on the screen */
    int rgb_way;                       /* the way hwvideo_frame_show took (HWVIDEO_SHOW_*), 0 none yet */
    long gpu_max;                      /* pictures over this many pixels not by the GPU (REELCORE_GPU_MAX) */
    int64_t arm_way_wait, arm_way_retry;   /* hwvideo's ARM way taken: how long without it (us; 0: a better way
                                              taken since), and until when */
    char rgb_said[96];                 /* the last reason logged for refusing, or for a slower way */
    int vc_failed;                     /* ... which failed part way: the ARM's decoder from here on */
    /* the chosen streams themselves: the reader thread's av_read_frame can
       add streams (MPEG-TS, HLS), reallocating fmt->streams, while this
       thread looks at them; the AVStreams don't move */
    AVStream *vst, *ast;
    int swr_bad[3];                    /* the sound's rate, format, channels the resampler couldn't take */
    int hb;                            /* the video decoded by the Pi 4's HEVC block (hevc_hwdec) */
    int hb_failed;                     /* ... which failed or refused part way: the ARM's from here on */
    AVFrame *cur_soft;                 /* the current frame as 8-bit YUV, when it's the block's or 10-bit (cur_frame) */
    AVFrame *narrow_spare;             /* the last 10-bit frame's narrowed copy, its memory used again */
    unsigned narrowed;                 /* 10-bit pictures narrowed (cur_frame) */
    int soft_narrowed;                 /* cur_soft is that (not the block's) */
    unsigned hw_draws;                 /* pictures converted straight into the caller's planes */
    unsigned hb_not_done;              /* times a due picture was left: the HEVC block not done with it */
    /* where the time goes behind (reelcore_stats): conversions with the
       block busy on the next picture or idle, the layers' rectangle, and
       the time the decoder took a packet in (send_packet) */
    unsigned hb_conv_busy, hb_conv_idle;
    int64_t t_conv_busy, t_conv_idle, t_rect, t_send;
    int hb_wait;                       /* one is being left now (reelcore_idle_time: look again soon) */
#ifdef REELCORE_HEVCDEC
    /* the HEVC block's pictures converted on a worker core (pre_*): the
       pictures waiting are prepared on this thread, converted on the
       converter thread, and swapped into the queue as 4:2:0 */
    struct PreJob {
        AVFrame *hw;                   /* a reference to the block's frame (kept while converted) */
        AVFrame *out;                  /* what it becomes */
        int half;                      /* halved (hevcdec_frame_to_i420_half_only) */
        int state;                     /* PRE_FREE, PRE_QUEUED, PRE_RUNNING, PRE_DONE, PRE_FAILED */
        double pts;                    /* when it's due: the earliest queued is converted first */
    } pre[PRE_IN_HAND];
    pthread_t pre_th[3];               /* the converters: one a worker core, at most 3 */
    int pre_nth;                       /* how many were started */
    int pre_started, pre_quit;
    pthread_mutex_t pre_lock;
    pthread_cond_t pre_go, pre_done;   /* a job for the converter; a job finished */
    unsigned pre_converted;            /* pictures converted that way */
    int pre_cant;                      /* the converters couldn't be started: not tried again */
    unsigned pre_polls;                /* the block polled while waiting for a converter (pre_wait) */
    unsigned pre_block_waits;          /* a due picture waited for from the block, then converted on a worker */
    AVBufferPool *pre_pool;            /* the converted pictures' memory, used again (pre_out) */
    int pre_pool_size;                 /* ... its buffers' size */
    unsigned pre_pool_made;            /* buffers the pool has made (not reused) */
    int64_t pre_due_us;                /* time this thread spent waiting in pre_due */
    hevcdec *pre_dec;                  /* the block's decoder, for its stats (until pre_stop) */
    unsigned pre_left;                 /* times a due picture was left for the converters to finish */
    unsigned pre_fed;                  /* packets given to the decoder while one was (fill) */
#endif
    int64_t behind_since;              /* slip_check: behind since (av_gettime_relative), 0 if not */
    int64_t slipped_at;                /* ... the last slip (0: none) */
    int slip;                          /* ... long enough: the timer to be moved back to the next picture */
    unsigned clock_slips;              /* times it was */
    int net_dry;                       /* fill: the stream's last read found no packet yet */
    int held;                          /* timer_hold: the timer held now */
    unsigned clock_holds;              /* ... times it was */
    uint8_t *rect_buf;                 /* a layer's rectangle of the block's picture, blended in cached memory */
    unsigned rect_size;
    int vmore;                         /* the video decoder has frames not taken yet (the queue was full, or at the
                                          end the VPU is still on them) */
    int64_t vc_drop;                   /* h264_vchiq's drop_before last set (INT64_MIN: off) */
    unsigned q_overflow;               /* pictures pushed out of a full queue (should never happen) */
    int auto_fast;                     /* too slow: deblocking off by itself (while fast is off) */
    unsigned auto_fast_spells;
    double auto_fast_since;            /* when turned off (real seconds; for FAST_HOLD) */
    double auto_fast_on_at;            /* when it was last turned on again (-1 never) */
    double auto_fast_probe;            /* seconds off before trying it on again */
    double dec_avg;                    /* moving average: seconds decoding a picture */
    int deint;                         /* REELCORE_DEINT_* */
    AVFilterGraph *dgraph;             /* buffer -> yadif -> buffersink, made when needed */
    AVFilterContext *din, *dout;
    AVFrame *dframe;
    int dg_w, dg_h, dg_fmt;            /* what it was made for */
    int deint_failed;                  /* couldn't be made: pictures go straight through */
    int dg_yadif;                      /* the graph has yadif (it may only turn the picture) */
    int seen_interlaced;               /* AUTO: an interlaced picture has come */
    int rot;                           /* the file says turn the picture: 0, 90, 180, 270 clockwise */
    int stepped;                       /* paused and stepped: the sound needs a seek on playing */
    /* the pictures just before the one shown while stepping, newest last:
       a step back takes one at once instead of decoding from the key frame */
    AVFrame *hist[HIST_N];
    double hist_pts[HIST_N];
    int hist_n;
    int bstep;                         /* a step back's seek: keep the pictures before it */
    int seek_skip;                     /* seeking: non-reference pictures well before it skipped */
    unsigned n_interlaced, n_deint;
    int64_t t_deint;                   /* microseconds */
    double ahead;                      /* seconds of sound to keep queued */
    double lead_asked;                 /* reelcore_set_audio_lead's, or 0: the default */
#ifdef USE_SSB
    int ssb;                           /* 1: SharedSoundBuffer, not SDL (dev is then 1) */
    int ssb_handle, sm_stream;
    int ssb_started, ssb_user_paused;
    uint8_t *pend;                     /* sound not yet given to StreamManager */
    unsigned pend_len, pend_size;
    unsigned added_bytes, added_blocks;
    unsigned ssb_refused, ssb_stat_added, ssb_stat_played;   /* for reelcore_debug */
    int ssb_restarts;                  /* the stream started again after it stopped playing ... */
    int64_t ssb_restart_t;             /* ... the last time */
#endif

    /* timer clock (no sound, or after the sound ended) */
    int64_t t0;                        /* av_gettime_relative() at pts 0 */
    int paused;
    double pause_pos;
    unsigned dropped;                  /* late frames skipped */
    unsigned late_skips;               /* times late non-reference pictures went undecoded (check_late) */

    /* conversion */
    struct SwsContext *sws;
    int sws_key[8];                     /* what sws was made for (sws_get) */
    int cs_key[8];
    struct SwsContext *sws1;            /* the same on one core (REELCORE_ONE_CORE) */
    int sws1_key[8], cs1_key[8];
    struct SwsContext *sws_yuv;         /* reelcore_draw_yuv420: other formats to 4:2:0 */
    int sws_yuv_key[8];
    uint8_t *half[REELCORE_HALVINGS];  /* big reductions: the picture halved, once per level */
    size_t half_size[REELCORE_HALVINGS];
    int halvings;                      /* how many the last conversion did (reelcore_stats) */

    /* a layer's own state (reelcore's textures), released on close */
    void *attach;
    Layer pan;                             /* the stats panel */
    /* what it shows (copied), so it can be made again at another size */
    char *pan_label[REELCORE_PANEL_ROWS], *pan_value[REELCORE_PANEL_ROWS];
    float *pan_graph[REELCORE_PANEL_ROWS];
    unsigned pan_rgb[REELCORE_PANEL_ROWS];
    int pan_rows, pan_graph_n;
    int pan_font;                          /* panel_fonts[] it was made with */
    int pan_lw, pan_made_rows;             /* its label column, and rows, as made */
    uint32_t pan_sum[REELCORE_PANEL_ROWS]; /* each row's text and graph as made (only changed rows made again) */
    double pan_dh, pan_k;                  /* where it was last drawn: display height, pixels a display pixel */
    double yuv_k;                          /* draw_yuv420: frame pixels per display pixel */
    /* subtitles */
    SubTrack sub_tracks[SUB_TRACKS];
    int sub_n, sub_track;                  /* tracks; the one shown (-1 none) */
    int sub_hidden;                        /* chosen but not shown (V) */
    int sub_stream;                        /* its stream in the file (-1: a file of its own, or none) */
    AVCodecContext *sdec;
    /* a picture subtitle file (Blu-ray .sup, VobSub): its packets kept, and
       decoded a little ahead of the picture shown (only SUB_BITMAPS
       pictures are kept, so decoding the whole file at once kept the last
       few only) */
    AVCodecContext *sfdec;
    AVPacket **sfpkt;
    double *sft, sfoff;                /* each packet's time (as the events'), the offset for sub_decoded */
    int sfn, sfnext;                   /* sfnext: the next to decode; -1: found again from the picture shown */
    SubEvent *sev;                         /* what it says when, in order of start */
    int sev_n, sev_cap;
    unsigned sub_ids;
    Layer sub_layer;                       /* what's on screen now ... */
    uint64_t sub_key;                  /* ... made for this (sub_mix of the size and events; 0: none) */
    int sub_shown, sub_bitmap;         /* ... shown?, a picture? */
    int sub_bx, sub_by, sub_cw, sub_ch;    /* a picture: where, on what canvas */
    int sub_cs, sub_cs_used;           /* files' character set (REELCORE_CS_*), what the one read was */
    void (*attach_release)(void *);
};

static char last_error[256];

static void layer_free(Layer *L);
static void pan_forget(ReelCore *v);
static void sub_close_track(ReelCore *v);
static void sub_packet(ReelCore *v, AVPacket *pkt);
static void sub_clear(ReelCore *v, int bitmaps_only);
static void swr_made(ReelCore *v, int rate, int fmt, const AVChannelLayout *layout);
static void sub_file_free(ReelCore *v);
static void sub_file_feed(ReelCore *v, double pos);
static void sub_setup(ReelCore *v);
static void fill(ReelCore *v);
static void rgb_advance(ReelCore *v);
static void take_frame(ReelCore *v);
static void hist_clear(ReelCore *v);
static void apk_clear(ReelCore *v);

/* The context the sound comes from */
static AVFormatContext *actx(const ReelCore *v) { return v->afmt ? v->afmt : v->fmt; }

static void set_error(const char *fmt, const char *arg)
{
    snprintf(last_error, sizeof(last_error), fmt, arg);
    av_log(NULL, AV_LOG_ERROR, "reelcore: %s\n", last_error);
}

const char *reelcore_last_error(void) { return last_error; }


/* ---------------------------------------------------------------- sound out */

#ifdef USE_SSB
#define OS_SWINumberFromString              0x39
#define SharedSoundBuffer_OpenStream        0x55FC0
#define SharedSoundBuffer_CloseStream       0x55FC1
#define SharedSoundBuffer_Volume            0x55FC4
#define SharedSoundBuffer_SampleRate        0x55FC5
#define SharedSoundBuffer_Pause             0x55FC9
#define SharedSoundBuffer_ReturnStreamHandle 0x55FCE
#define StreamManager_AddBlock              0x57282
#define StreamManager_SetBuffer             0x57287
#define StreamManager_BufferStats           0x57288
#define SSB_BLOCK_BYTES (SSB_BLOCK * 4)

static _kernel_oserror *ssb_swi(int n, int r0, int r1, int r2, _kernel_swi_regs *out)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof(r));
    r.r[0] = r0; r.r[1] = r1; r.r[2] = r2;
    return _kernel_swi(n, &r, out ? out : &r);
}

static int ssb_have(const char *swi)
{
    _kernel_swi_regs r;
    memset(&r, 0, sizeof(r));
    r.r[1] = (int)(intptr_t)swi;
    return _kernel_swi(OS_SWINumberFromString, &r, &r) == NULL;
}

/* SharedSoundBuffer_Volume: left and right, 16 bits each (0xFFFF full) */
static int ssb_volume_word(const ReelCore *v)
{
    unsigned l = (unsigned)(av_clipd(v->vol, 0, 1) * 0xFFFF + 0.5);
    return (int)(l | l << 16);
}

/* Opens the stream, paused; 0 or an error message. */
static const char *ssb_start(ReelCore *v)
{
    _kernel_swi_regs r;
    _kernel_oserror *e;
    static char msg[96];
    if ((e = ssb_swi(SharedSoundBuffer_OpenStream, 2, (int)(intptr_t)"reelcore", SSB_BLOCK_BYTES, &r))) {
        snprintf(msg, sizeof(msg), "SharedSoundBuffer_OpenStream: %.60s", e->errmess);
        return msg;
    }
    v->ssb_handle = r.r[0];
    if ((e = ssb_swi(SharedSoundBuffer_ReturnStreamHandle, v->ssb_handle, 0, 0, &r))) {
        ssb_swi(SharedSoundBuffer_CloseStream, v->ssb_handle, 0, 0, NULL);
        v->ssb_handle = 0;
        snprintf(msg, sizeof(msg), "SharedSoundBuffer_ReturnStreamHandle: %.50s", e->errmess);
        return msg;
    }
    v->sm_stream = r.r[0];
    av_log(NULL, AV_LOG_VERBOSE, "reelcore: SharedSoundBuffer stream %#x (StreamManager %#x), %d Hz, blocks of %d bytes\n",
           v->ssb_handle, v->sm_stream, v->rate, SSB_BLOCK_BYTES);
    /* room for more than we ever keep queued (the longest lead, and a
       second), so AddBlock doesn't refuse: 768 KB at 48 kHz */
    ssb_swi(StreamManager_SetBuffer, v->sm_stream,
            (int)(v->rate * 4 * (REELCORE_LEAD_MAX + 1)) + SSB_BLOCK_BYTES * 4, 0, NULL);
    ssb_swi(SharedSoundBuffer_SampleRate, v->ssb_handle, v->rate * 1024, 0, NULL);
    ssb_swi(SharedSoundBuffer_Volume, v->ssb_handle, ssb_volume_word(v), 0, NULL);
    ssb_swi(SharedSoundBuffer_Pause, v->ssb_handle, 0, 0, NULL);     /* R1 bit 0 clear: paused */
    v->ssb_started = 0;
    v->pend_len = 0;
    v->added_bytes = v->added_blocks = 0;
    return NULL;
}

static void ssb_stop(ReelCore *v)
{
    if (v->ssb_handle)
        ssb_swi(SharedSoundBuffer_CloseStream, v->ssb_handle, 0, 0, NULL);
    v->ssb_handle = v->sm_stream = 0;
}

/* Bytes StreamManager holds that haven't been played. BufferStats gives
   added and played; if they turn out to count blocks, convert. */
static unsigned ssb_unplayed(ReelCore *v)
{
    _kernel_swi_regs r;
    unsigned added, played;
    if (!v->sm_stream || ssb_swi(StreamManager_BufferStats, v->sm_stream, 0, 0, &r))
        return 0;
    added = (unsigned)r.r[0];
    played = (unsigned)r.r[1];
    v->ssb_stat_added = added;
    v->ssb_stat_played = played;
    if (added == v->added_blocks && added != v->added_bytes) {
        added *= SSB_BLOCK_BYTES;
        played *= SSB_BLOCK_BYTES;
    }
    /* (both wrap at 4 GB, after 6 hours at 48 kHz: the difference doesn't) */
    return (int)(added - played) > 0 ? added - played : 0;
}

/* Gives StreamManager whole blocks (all of it, padded, when FINAL), and
   starts playing once two blocks are there. */
static void ssb_push(ReelCore *v, int final)
{
    unsigned off = 0;
    if (!v->ssb_handle)
        return;
    while (v->pend_len - off >= SSB_BLOCK_BYTES || (final && v->pend_len > off)) {
        unsigned n = v->pend_len - off;
        if (n < SSB_BLOCK_BYTES) {                 /* the last bit: pad with silence */
            memset(v->pend + off + n, 0, SSB_BLOCK_BYTES - n);
            v->pend_len = off + SSB_BLOCK_BYTES;
        }
        {
            _kernel_oserror *e = ssb_swi(StreamManager_AddBlock, v->sm_stream,
                                         (int)(intptr_t)(v->pend + off), SSB_BLOCK_BYTES, NULL);
            if (e) {                               /* full: try again next time */
                if (!v->ssb_refused++)
                    av_log(NULL, AV_LOG_VERBOSE, "reelcore: StreamManager_AddBlock refused a block: %s\n", e->errmess);
                break;
            }
        }
        off += SSB_BLOCK_BYTES;
        v->added_bytes += SSB_BLOCK_BYTES;
        v->added_blocks++;
    }
    if (off) {
        memmove(v->pend, v->pend + off, v->pend_len - off);
        v->pend_len -= off;
    }
    if (!v->ssb_started && !v->ssb_user_paused &&
        (v->added_blocks >= 2 || (final && v->added_blocks > 0))) {
        _kernel_oserror *e = ssb_swi(SharedSoundBuffer_Pause, v->ssb_handle, 1, 0, NULL);   /* play */
        v->ssb_started = 1;
        av_log(NULL, AV_LOG_VERBOSE, "reelcore: sound starts (%u blocks given)%s%s\n", v->added_blocks,
               e ? "; SharedSoundBuffer_Pause: " : "", e ? e->errmess : "");
    }
}
#endif

/* Opens the sound output at about FREQ; 0, or -1 with audio_note set. */
static int aud_open(ReelCore *v, int freq)
{
    SDL_AudioSpec want, have;
#ifdef USE_SSB
    const char *which = getenv("REELCORE_AUDIO");
    if (!which || strcmp(which, "sdl")) {
        const char *err;
        if (!ssb_have("SharedSoundBuffer_OpenStream") || !ssb_have("StreamManager_AddBlock")) {
            snprintf(v->audio_note, sizeof(v->audio_note), "SharedSoundBuffer/StreamManager not loaded");
            return -1;
        }
        v->rate = freq;
        if ((err = ssb_start(v)) != NULL) {
            snprintf(v->audio_note, sizeof(v->audio_note), "%s", err);
            return -1;
        }
        v->ssb = 1;
        v->dev = 1;
        v->bytes_per_sec = freq * 4;
        v->latency = 0.02;                         /* SharedSound's own buffer, about */
        v->ahead = v->lead_asked > 0 ? v->lead_asked : SSB_AHEAD;
        v->ssb_user_paused = 1;                    /* until reelcore_open unpauses */
        return 0;
    }
#endif
#ifdef __riscos__
    /* Only SDL's RISC OS driver (SharedSoundBuffer + StreamManager) plays
       reliably. Without it SDL would fall back to UnixLib's /dev/dsp, which
       takes the sound and may never play it; better to say what's missing.
       SDL_AUDIODRIVER set by the user still wins. */
    if (!SDL_getenv("SDL_AUDIODRIVER"))
        SDL_setenv("SDL_AUDIODRIVER", "riscos", 1);
#endif
    if (!SDL_WasInit(SDL_INIT_AUDIO) && SDL_InitSubSystem(SDL_INIT_AUDIO) < 0) {
        snprintf(v->audio_note, sizeof(v->audio_note), "%s", SDL_GetError());
        return -1;
    }
    memset(&want, 0, sizeof(want));
    want.freq = freq;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 2048;
    v->dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
    if (!v->dev) {
        snprintf(v->audio_note, sizeof(v->audio_note), "%s", SDL_GetError());
        return -1;
    }
    v->rate = have.freq;
    v->bytes_per_sec = have.freq * 4;
    v->latency = have.samples / (double)have.freq;
    v->ahead = v->lead_asked > 0 ? v->lead_asked : AUDIO_AHEAD;
    av_log(NULL, AV_LOG_VERBOSE, "reelcore: SDL audio driver %s, %d Hz, %d samples a buffer\n",
           SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?", have.freq, have.samples);
    return 0;
}

static unsigned aud_queued(ReelCore *v)
{
#ifdef USE_SSB
    if (v->ssb)
        return ssb_unplayed(v) + v->pend_len;
#endif
    return SDL_GetQueuedAudioSize(v->dev);
}

static void aud_queue(ReelCore *v, const void *data, unsigned bytes)
{
#ifdef USE_SSB
    if (v->ssb) {
        /* room for the new sound plus padding to a whole block */
        if (v->pend_len + bytes + SSB_BLOCK_BYTES > v->pend_size) {
            unsigned size = v->pend_len + bytes + SSB_BLOCK_BYTES * 2;
            uint8_t *p = av_realloc(v->pend, size);
            if (!p)
                return;
            v->pend = p;
            v->pend_size = size;
        }
        memcpy(v->pend + v->pend_len, data, bytes);
        v->pend_len += bytes;
        v->aud_added += bytes;
        ssb_push(v, 0);
        return;
    }
#endif
    if (SDL_QueueAudio(v->dev, data, bytes) == 0)
        v->aud_added += bytes;
}

/* The sound has all been decoded: play what's left. */
static void aud_flush(ReelCore *v)
{
#ifdef USE_SSB
    if (v->ssb)
        ssb_push(v, 1);
#else
    (void)v;
#endif
}

static void aud_pause(ReelCore *v, int paused)
{
#ifdef USE_SSB
    if (v->ssb) {
        v->ssb_user_paused = paused;
        if (v->ssb_started)
            ssb_swi(SharedSoundBuffer_Pause, v->ssb_handle, paused ? 0 : 1, 0, NULL);
        else if (!paused)
            ssb_push(v, 0);
        return;
    }
#endif
    SDL_PauseAudioDevice(v->dev, paused);
}

/* Throws away everything queued (seek). */
static void aud_clear(ReelCore *v)
{
#ifdef USE_SSB
    if (v->ssb) {
        /* StreamManager has no "empty the buffer": start a new stream */
        const char *err;
        ssb_stop(v);
        if ((err = ssb_start(v)) != NULL) {
            av_log(NULL, AV_LOG_WARNING, "reelcore: can't reopen the sound after a seek: %s\n", err);
            v->stalled = 1;                        /* carry on without sound */
        }
        return;
    }
#endif
    SDL_ClearQueuedAudio(v->dev);
}

static void aud_close(ReelCore *v)
{
#ifdef USE_SSB
    if (v->ssb) {
        ssb_stop(v);
        av_freep(&v->pend);
        v->dev = 0;
        return;
    }
#endif
    SDL_CloseAudioDevice(v->dev);
}

/* ---------------------------------------------------------------- clock */

static double queued_audio(const ReelCore *v)
{
    return v->dev && !v->stalled ? aud_queued((ReelCore *)v) / (double)v->bytes_per_sec : 0;
}

/* queued_audio for fill(): the device asked once (with SharedSoundBuffer a
   StreamManager_BufferStats SWI), then what was queued since added to it,
   rather than a SWI for every packet (fill() sets aq_valid to 0 first).
   What the device plays meanwhile, a few ms, isn't taken off: the next
   update asks again. */
static double queued_audio_est(ReelCore *v)
{
    if (!v->dev || v->stalled)
        return 0;
    if (!v->aq_valid) {
        v->aq_q0 = queued_audio(v);
        v->aq_added0 = v->aud_added;
        v->aq_valid = 1;
    }
    return v->aq_q0 + (v->aud_added - v->aq_added0) / (double)v->bytes_per_sec;
}

/* The sound the device itself holds, not yet played. With SharedSoundBuffer
   that leaves out the bit still waiting to make a whole block: run dry (the
   sound from the network late, while the picture buffered), StreamManager
   has nothing to play and rightly plays nothing, and that isn't a stall. */
static double device_audio(const ReelCore *v)
{
#ifdef USE_SSB
    if (v->ssb)
        return v->dev && !v->stalled ? ssb_unplayed((ReelCore *)v) / (double)v->bytes_per_sec : 0;
#endif
    return queued_audio(v);
}

/* If the sound device takes none of the queued sound for this long while
   playing, it isn't playing (e.g. no SharedSoundBuffer on RISC OS): stop
   sending it sound and let the timer drive the pictures, which would
   otherwise stay on the first frame. */
#define STALL_SECONDS 1.0

static void timer_set(ReelCore *v, double pts);

/* SharedSoundBuffer streams that stop playing (after running dry, say)
   are started afresh, up to this many times a minute, before going on
   without sound */
#define SSB_RESTARTS 3

static void audio_stalled(ReelCore *v, double c)
{
    char d[200];
    reelcore_debug(v, d, sizeof(d));
#ifdef USE_SSB
    if (v->ssb && v->ssb_started && av_gettime_relative() - v->ssb_restart_t > 60 * 1000000LL)
        v->ssb_restarts = 0;
    if (v->ssb && v->ssb_started && v->ssb_restarts < SSB_RESTARTS) {
        /* it played before: a new stream, rather than no sound from here
           on (the sound it held is lost; the clock moves on past it) */
        v->ssb_restarts++;
        v->ssb_restart_t = av_gettime_relative();
        av_log(NULL, AV_LOG_WARNING, "reelcore: the sound stopped playing; starting it again (%d of %d; %s)\n",
               v->ssb_restarts, SSB_RESTARTS, d);
        aud_clear(v);
        if (!v->stalled) {
            aud_pause(v, v->paused);
            v->stall_since = 0;
            v->sm_valid = 0;
            return;
        }
    }
#endif
    av_log(NULL, AV_LOG_WARNING, "reelcore: the sound device isn't playing; carrying on without sound (%s)\n", d);
    v->stalled = 1;
    aud_clear(v);
    aud_pause(v, 1);
    v->audio_clock = 0;
    timer_set(v, c);
}

/* The clock pictures are shown by: the system timer, steered by the sound.

   The sound is the reference (the sound hardware plays at its own rate,
   and the pictures must keep to it), but the device only says how much it
   has played now and then: StreamManager a whole block (2048 sample
   frames, 46 ms at 44.1 kHz) at a time. Pictures timed by those steps come
   in bursts, and at 30 fps and more some were skipped as late (Reel
   0.1.18: 21-26 of 30 a second on a Pi 4). So the clock is the system
   timer (sm_base + time since sm_t, at the playback speed). Each time the
   sound's reading moves, where the sound really is is taken as that
   reading plus half the time since we last looked (the step came some time
   in between), and the clock moves a quarter of the way towards it: small
   errors (our lateness in looking, the timer and the sound hardware
   running at slightly different rates) are taken out gradually, and the
   pictures stay evenly spaced. More than 100 ms apart (a seek, a hiccup):
   the clock jumps to the sound. It never runs more than one and a half
   steps past the last reading (if the sound stops, so does the clock), and
   never goes backwards. It starts again after a seek, a resume or a change
   of speed. The stall check (clock_now) uses the raw readings. */
#define SM_GAIN    0.25
#define SM_RESYNC  0.1

static double clock_smooth(ReelCore *v, double c, int64_t now)
{
    double pred, cap;
    if (!v->sm_valid) {
        v->sm_valid = 1;
        v->sm_raw = v->sm_base = v->sm_last = c;
        v->sm_t = v->sm_prev = now;
        return c;
    }
    pred = v->sm_base + (now - v->sm_t) / 1e6 * v->speed;
    if (c > v->sm_raw + 0.0005 || c < v->sm_raw - 0.0005) {
        double m = c + (now - v->sm_prev) / 2e6 * v->speed, e;
        if (c > v->sm_raw) {
            double step = c - v->sm_raw;          /* learn the step's size */
            if (step < 0.25)
                v->sm_step = v->sm_step > 0 ? 0.75 * v->sm_step + 0.25 * step : step;
        }
        e = m - pred;
        if (c < v->sm_raw || e > SM_RESYNC || e < -SM_RESYNC) {
            pred = m;                             /* too far out: start from the sound */
            v->sm_last = m;
        } else
            pred += SM_GAIN * e;
        v->sm_err_sum += fabs(e);
        v->sm_err_n++;
        v->sm_base = pred;
        v->sm_t = now;
        v->sm_raw = c;
    }
    v->sm_prev = now;
    cap = v->sm_raw + 1.5 * (v->sm_step > 0.005 ? v->sm_step : 0.05) * (v->speed > 1 ? v->speed : 1);
    if (pred > cap)
        pred = cap;
    if (pred < v->sm_last)
        pred = v->sm_last;
    v->sm_last = pred;
    return pred;
}

/* How late a picture may be before it counts as late: a picture's time
   (at the playing speed), at most 40 ms */
static double late_tol(const ReelCore *v)
{
    double tol = v->fps > 0 ? 1 / (v->fps * (v->speed > 1 ? v->speed : 1)) : 0.04;
    return tol > 0.04 ? 0.04 : tol;
}

static double clock_now(ReelCore *v)
{
    if (v->paused)
        return v->pause_pos;
    if (v->audio_clock && v->audio_end >= 0) {
        double q = queued_audio(v);
        if (v->eof_audio && q <= 0) {
            /* the sound has finished: carry on with the timer */
            double c = v->audio_end - v->latency * v->speed;
            v->audio_clock = 0;
            timer_set(v, c);
            return c;
        }
        {
            /* q and the latency are real time; at speed s they hold s times
               as much of the file */
            double c = v->audio_end - (q + v->latency) * v->speed;
            int64_t now = av_gettime_relative();
            if (c > v->stall_clock + 0.001 || device_audio(v) <= 0 || !v->stall_since) {
                v->stall_clock = c;
                v->stall_since = now;
            } else if (now - v->stall_since > (int64_t)(STALL_SECONDS * 1e6)) {
                audio_stalled(v, c);
                return c;
            }
            return clock_smooth(v, c, now);
        }
    }
    return (av_gettime_relative() - v->t0) / 1e6 * v->speed;
}

/* Make the timer read pts now. */
static void timer_set(ReelCore *v, double pts)
{
    v->t0 = av_gettime_relative() - (int64_t)(pts / v->speed * 1e6);
}

/* ---------------------------------------------------------------- cores */

/* UnixLib 5.0.3.13-rc9 and later, with Multicore's MWC module: a thread
   runs on another core of the Pi 4 (MWC: pthread_mwc_default_np for every
   thread the program makes, pthread_attr_setmwc_np (attr, 0) to keep one
   on the program's own core). Weak, so that reelcore still links with an
   older UnixLib, where they're absent and nothing changes. */
int pthread_mwc_default_np(int on) __attribute__((weak));
int pthread_attr_setmwc_np(pthread_attr_t *attr, int on) __attribute__((weak));

static int cores = 1;                 /* reelcore_use_cores: cores to decode on */
static int hevc_converters = -1;      /* reelcore_set_hevc_converters: below 0 the default (a worker core each) */

/* By default no HEVC converters over 1080p above 30 fps: on the Pi
   (Multicore, mwc9) 4K 10-bit 60p with converters fell to 11-50 a second
   in cycles (1, 2 or 3 alike), and held 60 without; 30 fps and 1080p
   were fine with them. Reel$Converters overrides it. */
static int converters_for(double fps, int w, int h)
{
    if (cores <= 1 || hevc_converters == 0)
        return 0;
    return hevc_converters > 0 || !(fps > 31 && (int64_t)w * h > 1920 * 1088);
}
static int own_only;                  /* reelcore_use_cores_decoding: only reelcore's threads */

void reelcore_set_hevc_converters(int n)
{
    hevc_converters = n < 0 ? -1 : n > 3 ? 3 : n;
}

int reelcore_use_cores(void)
{
    long n;
    if (!pthread_mwc_default_np || pthread_mwc_default_np(1) != 0)
        return cores = 1;
    n = sysconf(_SC_NPROCESSORS_ONLN);    /* workers + 1 with MWC, else 1 */
    own_only = 0;
    return cores = n > 1 ? (n > 8 ? 8 : (int)n) : 1;
}

int reelcore_use_cores_decoding(void)
{
    int n = reelcore_use_cores();         /* (the program default on, to count the cores) */
    if (pthread_mwc_default_np && pthread_mwc_default_np(0) == 0)
        own_only = n > 1;                 /* then off, but for reelcore's own threads */
    return n;
}

/* Around the calls that make reelcore's decoding threads (avcodec_open2,
   swscale's and yadif's set-up): with reelcore_use_cores_decoding, the
   program default on for just that long (ON 1), then off (ON 0) */
static void own_threads(int on)
{
    if (own_only)
        pthread_mwc_default_np(on);
}

/* Threads for a decoder: one (none of its own) for sound, subtitles and the
   hardware decoders, and without other cores (threads on one core only add
   switching); else one a core, except dav1d, quickest with 3 (Multicore's
   measurements on a Pi 4: 56 fps for 1080p AV1 against 23 on one core). */
static int decoder_threads(const AVCodec *codec)
{
    if (cores <= 1 || codec->type != AVMEDIA_TYPE_VIDEO || (codec->capabilities & AV_CODEC_CAP_HARDWARE))
        return 1;
    if (!strcmp(codec->name, "libdav1d"))
        return cores < 3 ? cores : 3;
    return cores;
}

/* A thread that stays on the program's own core: it makes SWIs (sockets,
   AcornSSL), which an MWC worker would have to send back to it one by one */
static int create_home_thread(pthread_t *th, void *(*fn)(void *), void *arg)
{
    pthread_attr_t attr;
    int r;
    if (!pthread_attr_setmwc_np || pthread_attr_init(&attr) != 0)
        return pthread_create(th, NULL, fn, arg);
    pthread_attr_setmwc_np(&attr, 0);
    r = pthread_create(th, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return r;
}

/* ---------------------------------------------------------------- open */

static AVCodecContext *open_with_opts(AVStream *st, const AVCodec *codec, AVDictionary **opts)
{
    AVCodecContext *c;
    if (!codec || !(c = avcodec_alloc_context3(codec)))
        return NULL;
    if (avcodec_parameters_to_context(c, st->codecpar) < 0) {
        avcodec_free_context(&c);
        return NULL;
    }
    c->pkt_timebase = st->time_base;
    c->thread_count = decoder_threads(codec);   /* 1 unless there are other cores */
    own_threads(c->thread_count > 1);
    if (avcodec_open2(c, codec, opts) < 0)
        avcodec_free_context(&c);
    own_threads(0);
    return c;
}

static AVCodecContext *open_with(AVStream *st, const AVCodec *codec)
{
    return open_with_opts(st, codec, NULL);
}

static int pics_for(double rate);

static AVCodecContext *open_decoder(AVStream *st)
{
    return open_with(st, avcodec_find_decoder(st->codecpar->codec_id));
}

/* The hardware decoder h264_reelhw will use, for Media info: hwvideo's
   choice for this stream ("VideoCore", "i.MX6 VPU"), or NULL */
static const char *reelhw_backend(AVStream *st, unsigned *features)
{
#ifdef REELCORE_HWVIDEO
    hwvideo_config hc;
    hwvideo_caps caps;
    hwvideo_config_init(&hc);
    hc.codec = HWVIDEO_H264;
    hc.width = st->codecpar->width;
    hc.height = st->codecpar->height;
    *features = 0;
    if (hwvideo_probe(&hc, &caps) != HWVIDEO_OK || !caps.name)
        return NULL;
    *features = caps.features;
    return !strcmp(caps.name, "vcdec") ? "VideoCore" : !strcmp(caps.name, "coda") ? "i.MX6 VPU" : caps.name;
#else
    (void)st;
    *features = 0;
    return NULL;
#endif
}

/* A hardware H.264 decoder (h264_reelhw or h264_vchiq), or NULL if it
   refuses (NAME: which, as asked for). The VideoCore's frames are its own
   picture buffers (zero copy): enough of them for the pictures reelcore
   keeps (those decoded ahead, the one shown, one coming in; the decoder
   keeps 3), else the extra ones are copies. The i.MX6 VPU's are copied
   out as they're taken (zero_copy 0): its picture buffers are uncached,
   read quickly only in bursts (the copy is a memcpy a row), and slowly by
   swscale's loads: converting 720p from them took 19.8 ms a picture on
   the ARMX6 (ReelHWAccel measured about 5 ms to copy out and checksum a
   1080p picture). Copied, its buffers go back at once too. Unless the
   program will have the IPU convert them (REELCORE_HW_RGB, and hwvideo can:
   the ARMX6's IPU2 reads the VPU's buffers where they are): then zero copy,
   with enough buffers for the pictures kept, as the VideoCore. */
static AVCodecContext *open_hw_h264(ReelCore *v, AVStream *st, const AVCodec *codec, const char *name)
{
    AVRational fr = st->avg_frame_rate.num > 0 ? st->avg_frame_rate : st->r_frame_rate;
    double rate = fr.num > 0 && fr.den > 0 ? av_q2d(fr) : 25;
    int keep;
    if (v->from_io && rate < 50)
        rate = 50;                         /* (a browser's stream may go from 25 to 50 a second: rate_note) */
    keep = pics_for(rate) + 2;
    AVDictionary *opts = NULL;
    AVCodecContext *c;
    unsigned features = 0;
    const char *which = !strcmp(name, "h264_vchiq") ? "VideoCore" : reelhw_backend(st, &features);
    int vpu = which && !strcmp(which, "i.MX6 VPU");
#ifdef REELCORE_HWVIDEO
    int rgb = vpu && (v->flags & REELCORE_HW_RGB) && (features & HWVIDEO_FEAT_RGB);
    int yuv = vpu && (v->flags & REELCORE_HW_YUV) ? 2 : 0;   /* (a GPU's: the one drawn, one in flight) */
#else
    int rgb = 0, yuv = 0;
#endif
    int bufs = 3 + keep + rgb + yuv;                       /* (+1: the IPU's) */
    /* the i.MX6's VPU not waited for (patch 0037): at 1080p Reel spent 960 ms
       of every second waiting in reelcore_update, and the desktop had the
       rest. Its pictures are taken as they're done, between null events;
       hwvideo's VPU goes on to the next as each is taken */
    if (vpu)
        av_dict_set_int(&opts, "wait", 0, 0);
    if (vpu && !rgb && !yuv)
        av_dict_set_int(&opts, "zero_copy", 0, 0);
    else
        av_dict_set_int(&opts, "out_buffers", bufs > 16 ? 16 : bufs, 0);
    c = open_with_opts(st, codec, &opts);
    av_dict_free(&opts);
#ifdef REELCORE_HWVIDEO
    if (!c && !v->vpu_busy && strstr(hwvideo_open_error(), "already running")) {
        v->vpu_busy = 1;                   /* (for Media info) */
        av_log(NULL, AV_LOG_WARNING, "reelcore: another program has the i.MX6's VPU (or one that crashed left it "
               "running: a restart frees it)\n");
    }
#endif
    if (!c)
        return NULL;
    snprintf(v->vc_name, sizeof(v->vc_name), "%s (%s)", which ? which : "hardware decoder", name);
    v->vc_vpu = vpu;
    v->vc_rgb = rgb;
    if (rgb) {
        const char *e = getenv("REELCORE_GPU_MAX");
        v->gpu_max = e && *e ? strtol(e, NULL, 10) : GPU_MAX_PIXELS;
    }
    v->vc_inplace = vpu && (rgb || yuv);
    v->vc_keep = !vpu || v->vc_inplace ? keep - 2 : 0;
    v->sent_n = 0;
    v->vc = 1;
    v->vc_drop = INT64_MIN;
    av_log(NULL, AV_LOG_INFO, "reelcore: H.264 decoded by the %s\n", v->vc_name);
    return c;
}

/* The video's decoder: for H.264, the hardware decoder first (h264_reelhw,
   riscos-reelhwaccel's hwvideo: the Pi's VideoCore or the ARMX6's VPU;
   else h264_vchiq, its vcdec), unless REELCORE_NO_VIDEOCORE. They refuse
   streams they can't take (High 10, 4:2:2, over 1920x1088, 1080p with
   gpu_mem under 128 MB, no hardware), and builds without them don't have them:
   then FFmpeg's own decoder on the ARM. For HEVC, the same with the Pi 4's
   HEVC block (hevc_hwdec, riscos-reelhwaccel's hevcdec), unless
   REELCORE_NO_HEVC_BLOCK: it refuses 4:2:2, 4:4:4, 12-bit, over 4096x4096
   and machines without the block. */
static AVCodecContext *open_video_decoder(ReelCore *v, AVStream *st)
{
    AVCodecContext *c = NULL;
    const AVCodec *vc;
    v->vc = 0;
    v->vc_vpu = 0;
    v->vc_rgb = 0;
    v->hb = 0;
    if (st->codecpar->codec_id == AV_CODEC_ID_HEVC && !(v->flags & REELCORE_NO_HEVC_BLOCK) && !v->hb_failed &&
        (vc = avcodec_find_decoder_by_name("hevc_hwdec")) != NULL) {
        /* 10-bit comes out as 8-bit (each sample's top 8 bits) in the
           block's one conversion: everything reelcore draws is 8-bit, and
           10-bit then swscale would be two passes */
        AVDictionary *opts = NULL;
        av_dict_set_int(&opts, "output_8bit", 1, 0);
#ifdef REELCORE_HEVCDEC
        /* (devkit 0.2.8) its frames unconverted: each converted once, when
           shown, straight into the overlay (halved for 4K) */
        av_dict_set_int(&opts, "output_hw", 1, 0);
#endif
        {
            /* the block's frames kept for reuse when they come back, rather
               than given back to RISC OS and claimed again (devkit 0.2.15's
               spare_frames; 8 unless asked since devkit 0.2.27, 2
               before): enough for the pictures
               reelcore keeps (those decoded ahead, the one shown, one coming
               in). With 2, each picture Reel let go gave its frame back
               and the next claimed one again: thousands of
               Service_PagesUnsafe a second (Multicore's mwc4 results), and
               a 4K frame (12.6-16.6 MB) claimed each picture. Above 1080p
               no more than are kept ahead there (HB_4K_AHEAD). */
            AVRational fr = st->avg_frame_rate.num > 0 ? st->avg_frame_rate : st->r_frame_rate;
            int ahead = pics_for(fr.num > 0 && fr.den > 0 ? av_q2d(fr) : 25);
            if ((int64_t)st->codecpar->width * st->codecpar->height > 1920 * 1088 && ahead > HB_4K_AHEAD)
                ahead = HB_4K_AHEAD;
            /* with converters, the frames in their hands too: a frame goes
               back only once its job is collected (Multicore's mwc10; the
               pool may not run dry, ReelHWAccel's (b)) */
            if (converters_for(fr.num > 0 && fr.den > 0 ? av_q2d(fr) : 25, st->codecpar->width,
                               st->codecpar->height))
                ahead += PRE_IN_HAND;
            av_dict_set_int(&opts, "spare_frames", ahead + 2 > 32 ? 32 : ahead + 2, 0);
            /* (devkit 0.2.28) and as many made as the decoder opens, here,
               rather than one by one in the first pictures' time: each
               claims its pages, 0.2-0.3 s a frame at 4K, so the first
               seconds played unevenly (2.3-3.1 s to the first picture) */
            av_dict_set_int(&opts, "prealloc_frames", ahead + 2 > 32 ? 32 : ahead + 2, 0);
        }
        c = open_with_opts(st, vc, &opts);
        av_dict_free(&opts);
        if (c) {
            v->hb = 1;
            v->vc_drop = INT64_MIN;
            av_log(NULL, AV_LOG_INFO, "reelcore: HEVC decoded by the Pi 4's HEVC block (hevc_hwdec)\n");
            return c;
        }
        av_log(NULL, AV_LOG_INFO, "reelcore: the HEVC block can't take this HEVC: decoding on the ARM\n");
        return open_decoder(st);
    }
    if (st->codecpar->codec_id == AV_CODEC_ID_H264 && !(v->flags & REELCORE_NO_VIDEOCORE) && !v->vc_failed) {
        /* h264_reelhw first (devkit 0.2.33): whichever hardware decoder the
           machine has, the VideoCore on a Pi or (0.2.34) the ARMX6's VPU;
           then h264_vchiq, for a build without it. Both refuse (ENOSYS)
           what they can't take. */
        static const char *const names[] = { "h264_reelhw", "h264_vchiq" };
        int tried = 0;
        for (int i = 0; i < 2; i++) {
            if (!(vc = avcodec_find_decoder_by_name(names[i])))
                continue;
            tried = 1;
            if ((c = open_hw_h264(v, st, vc, names[i])) != NULL)
                return c;
        }
        if (tried)
            av_log(NULL, AV_LOG_INFO, "reelcore: no hardware decoder can take this H.264: decoding on the ARM\n");
    }
    return open_decoder(st);
}

static int open_audio(ReelCore *v)
{
    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    int freq = v->adec->sample_rate > 0 ? v->adec->sample_rate : 44100;

    if (freq != 44100 && freq != 48000 && freq != 22050)
        freq = 48000;
    if (aud_open(v, freq) < 0) {
        av_log(NULL, AV_LOG_WARNING, "reelcore: no sound (%s)\n", v->audio_note);
        return -1;
    }
    if (swr_alloc_set_opts2(&v->swr, &stereo, AV_SAMPLE_FMT_S16, v->rate,
                            &v->adec->ch_layout, v->adec->sample_fmt, v->adec->sample_rate,
                            0, NULL) < 0 || swr_init(v->swr) < 0) {
        aud_close(v);
        v->dev = 0;
        return -1;
    }
    swr_made(v, v->adec->sample_rate, v->adec->sample_fmt, &v->adec->ch_layout);
    return 0;
}

/* ---------------------------------------------------------------- network sources

   An address (http:, https:, and so on) is opened and read by a thread of
   its own, so that a slow or stalled connection never holds up the caller
   (on RISC OS: the desktop). The thread opens the input(s), chooses the
   streams, then reads packets ahead into a queue: up to NET_AHEAD seconds
   ahead of the picture being shown, or NET_MAX_BYTES. reelcore_update takes
   packets from the queue instead of calling av_read_frame; when it's empty
   the decoders simply wait (and, with sound, so does the clock). Seeking
   asks the thread to seek; a serial number tells old packets from new.

   RISC OS threads (UnixLib) only run while the task is paged in, and share
   one core: reelcore_update yields to the reader for a few milliseconds when
   the queue is low, and reelcore_idle_time asks to be woken sooner, so the
   reader gets time even when the caller would otherwise sleep. UnixLib's
   select() (which FFmpeg's sockets wait in) yields to the other threads
   while it waits, so a reader waiting for the network doesn't stop the
   caller. */

typedef struct NetPkt { AVPacket *pkt; int kind; } NetPkt;   /* kind 0 video, 1 sound */

struct Net {
    pthread_t th;
    int started;
    pthread_mutex_t lock;
    pthread_cond_t cond;               /* the reader waits here for room, or a seek */
    int quit;
    char *url, *audio_url, *headers, *user_agent;
    int state;                         /* 0 opening, 1 open, -1 failed */
    char error[200];
    NetPkt *q;
    int head, n, cap;
    size_t bytes;
    double last[3];                    /* seconds: the newest packet of each kind queued (video, sound, subtitles) */
    int eof[2], eof_all;
    int serial;                        /* bumped by each seek */
    int seek_req;
    double seek_to;
    double play_pos;                   /* the picture shown now (from the caller) */
    int64_t bytes_read;
    char read_error[160];              /* the connection failed while reading */
    /* an input opened again after it stopped early (net_reopen); the
       inputs replaced, kept until the close (the caller may still be using
       their streams) */
    AVFormatContext *old_fmt[2][NET_REOPENS];   /* [0] the picture's input, [1] the sound's */
    int reopens[2];
    AVFormatContext *vread;            /* the picture's input being read (v->fmt, or one opened again) */
    double skip_sound_to, skip_video_to;   /* after reopening: what was already read, dropped */
    /* a live stream's picture and sound from two inputs that start at
       different points: the one that starts earlier dropped up to where
       the other starts (the picture up to a keyframe there) */
    int align_video, align_sound;
    double align_to;
    /* reelcore_open_io: read through the caller's callbacks, not from addresses */
    struct NetIO *io[2];               /* [0] the picture's (and the sound's, if it's there), [1] the sound's own */
    int forward_only;                  /* one of them can't seek: reelcore_seek only goes forward */
};

/* An input read through the caller's callbacks (reelcore_open_io) */
struct NetIO {
    ReelCoreIO io;                     /* (its format and name copied below) */
    char *format, *name;
    struct Net *n;
    AVIOContext *pb;
};

int reelcore_is_network(const char *url)
{
    const char *c = url ? strstr(url, "://") : NULL;
    if (!c || c == url)
        return 0;
    for (const char *p = url; p < c; p++)                 /* a scheme: letters, digits, + - . */
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
              *p == '+' || *p == '-' || *p == '.'))
            return 0;
    return av_strncasecmp(url, "file:", 5) != 0;
}

static int net_interrupt(void *opaque)
{
    struct Net *n = opaque;
    return n && n->quit;
}

/* Waits for up to ms milliseconds, or until signalled; lock held */
static void net_wait(struct Net *n, int ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long)ms * 1000000;
    ts.tv_sec += ts.tv_nsec / 1000000000;
    ts.tv_nsec %= 1000000000;
    pthread_cond_timedwait(&n->cond, &n->lock, &ts);
}

/* ---- reading through the caller's callbacks (reelcore_open_io) ----

   For a web browser's Media Source Extensions: the page's script fetches
   the media and the browser hands it over in pieces, so there's no address
   to open. The reader thread asks for the bytes; "none yet"
   (REELCORE_IO_AGAIN) is waited out here, every IO_WAIT_MS, until there
   are some, the end (0) or the close, so FFmpeg's demuxers only ever see
   whole reads or the end (avio takes a short read of nothing, or an
   error, as the end for good). */

#define IO_BUF      65536
#define IO_WAIT_MS  10
#if REELCORE_SEEK_SIZE != AVSEEK_SIZE
#error "REELCORE_SEEK_SIZE isn't FFmpeg's AVSEEK_SIZE"
#endif

static int io_read(void *opaque, uint8_t *buf, int size)
{
    struct NetIO *c = opaque;
    for (;;) {
        int r = c->io.read(c->io.opaque, buf, size), quit;
        if (r > 0)
            return r > size ? size : r;
        if (r == 0)
            return AVERROR_EOF;
        if (r != REELCORE_IO_AGAIN)
            return AVERROR(EIO);
        pthread_mutex_lock(&c->n->lock);
        if (!c->n->quit)
            net_wait(c->n, IO_WAIT_MS);
        quit = c->n->quit;
        pthread_mutex_unlock(&c->n->lock);
        if (quit)
            return AVERROR_EXIT;
    }
}

static int64_t io_seek(void *opaque, int64_t offset, int whence)
{
    struct NetIO *c = opaque;
    return c->io.seek(c->io.opaque, offset, whence & ~AVSEEK_FORCE);   /* (AVSEEK_SIZE passed on) */
}

/* Copies the caller's description; NULL if there's no memory */
static struct NetIO *io_new(const ReelCoreIO *io, struct Net *n)
{
    struct NetIO *c = av_mallocz(sizeof(*c));
    if (!c)
        return NULL;
    c->io = *io;
    c->n = n;
    if ((io->format && !(c->format = av_strdup(io->format))) || (io->name && !(c->name = av_strdup(io->name)))) {
        av_free(c->format);
        av_free(c);
        return NULL;
    }
    c->io.format = c->format;
    c->io.name = c->name;
    return c;
}

static void io_free(struct NetIO **c)
{
    if (!*c)
        return;
    if ((*c)->pb) {
        av_freep(&(*c)->pb->buffer);
        avio_context_free(&(*c)->pb);
    }
    av_free((*c)->format);
    av_free((*c)->name);
    av_freep(c);
}

static int open_io_input(ReelCore *v, AVFormatContext **fc, struct NetIO *c)
{
    const AVInputFormat *ifmt = NULL;
    uint8_t *buf;
    int ret;
    if (c->io.format && !(ifmt = av_find_input_format(c->io.format)))
        return AVERROR_DEMUXER_NOT_FOUND;
    if (!(*fc = avformat_alloc_context()))
        return AVERROR(ENOMEM);
    if (!(buf = av_malloc(IO_BUF)) ||
        !(c->pb = avio_alloc_context(buf, IO_BUF, 0, c, io_read, NULL, c->io.seek ? io_seek : NULL))) {
        av_free(buf);
        avformat_free_context(*fc);
        *fc = NULL;
        return AVERROR(ENOMEM);
    }
    (*fc)->pb = c->pb;
    (*fc)->flags |= AVFMT_FLAG_CUSTOM_IO;  /* (pb is ours: io_free) */
    (*fc)->interrupt_callback.callback = net_interrupt;
    (*fc)->interrupt_callback.opaque = v->net;
    ret = avformat_open_input(fc, c->io.name ? c->io.name : "", ifmt, NULL);
    if (ret >= 0)
        ret = avformat_find_stream_info(*fc, NULL);
    return ret;
}

/* Opens one input: a file or an address, with the options network input
   needs (reconnecting, a timeout, a bigger socket buffer, the caller's HTTP
   headers), and local playlists (HLS .m3u8) allowed to refer to addresses.
   Not the other way round: a playlist from the network naming files of
   this machine. */
static int open_input(ReelCore *v, AVFormatContext **fc, const char *url, const ReelCoreSource *src)
{
    AVDictionary *o = NULL;
    int ret;
    if (!(*fc = avformat_alloc_context()))
        return AVERROR(ENOMEM);
    (*fc)->interrupt_callback.callback = net_interrupt;
    (*fc)->interrupt_callback.opaque = v->net;
    av_dict_set(&o, "protocol_whitelist", reelcore_is_network(url) ? "http,https,tcp,tls,crypto,data,httpproxy"
                                                                   : "file,http,https,tcp,tls,crypto,data,httpproxy", 0);
    if (reelcore_is_network(url)) {
        av_dict_set(&o, "reconnect", "1", 0);
        av_dict_set(&o, "reconnect_on_network_error", "1", 0);
        av_dict_set(&o, "reconnect_delay_max", "4", 0);
        av_dict_set(&o, "rw_timeout", "20000000", 0);       /* 20 s without data: give up */
        av_dict_set(&o, "recv_buffer_size", "262144", 0);
        /* Live HLS (YouTube's webcams, news): FFmpeg starts 3 segments
           behind the newest, only 6 s in hand with 2 s segments, and a slow
           first connection used that up at once (buffering straight away;
           a second try worked). 6 behind. (Only the hls demuxer reads it.) */
        av_dict_set(&o, "live_start_index", NET_LIVE_INDEX, 0);
        if (src && src->headers && *src->headers)
            av_dict_set(&o, "headers", src->headers, 0);
        if (src && src->user_agent && *src->user_agent)
            av_dict_set(&o, "user_agent", src->user_agent, 0);
    }
    ret = avformat_open_input(fc, url, NULL, &o);
    av_dict_free(&o);
    if (ret >= 0)
        ret = avformat_find_stream_info(*fc, NULL);
    return ret;
}

/* The streams to play: the best video, and the best sound (from the second
   input when there is one); the rest aren't read at all. */
static int select_streams(ReelCore *v)
{
    AVFormatContext *a;
    v->vs = av_find_best_stream(v->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (v->vs < 0) {
        set_error("%s", "no video in the file");
        return -1;
    }
    a = actx(v);
    v->as = v->flags & REELCORE_NO_AUDIO ? -1
          : av_find_best_stream(a, AVMEDIA_TYPE_AUDIO, -1, a == v->fmt ? v->vs : -1, NULL, 0);
    for (unsigned i = 0; i < v->fmt->nb_streams; i++)
        if ((int)i != v->vs && (v->afmt || (int)i != v->as))
            v->fmt->streams[i]->discard = AVDISCARD_ALL;
    if (v->afmt)
        for (unsigned i = 0; i < v->afmt->nb_streams; i++)
            if ((int)i != v->as)
                v->afmt->streams[i]->discard = AVDISCARD_ALL;
    v->vst = v->fmt->streams[v->vs];
    v->ast = v->as >= 0 ? actx(v)->streams[v->as] : NULL;
    return 0;
}

/* The video's decoder (slow for a hardware one: the HEVC block's frames
   are made as it opens), and what it says of the picture: no sound, no
   clock, so it can run on a thread of its own (setup_thread) */
static int setup_video(ReelCore *v)
{
    AVStream *st = v->vst;
    if (!(v->vdec = open_video_decoder(v, st))) {
        set_error("no decoder for the video (%s)", avcodec_get_name(st->codecpar->codec_id));
        return -1;
    }
    v->h = v->vdec->height;
    v->w = v->vdec->width;
    {
        AVRational sar = av_guess_sample_aspect_ratio(v->fmt, st, NULL);
        if (sar.num > 0 && sar.den > 0) {
            /* (within a pixel of the stored width, as an encoder's rounding
               gives: SAR 1280:1281 on 854x480 is 853.3, shown as stored, so
               a picture shown at its size isn't rescaled by one pixel, a
               whole extra swscale pass: 34 ms on an ARMX6, TubeSearch's
               figures) */
            int sw = (int)av_rescale(v->w, sar.num, sar.den);
            if (abs(sw - v->w) > 1)
                v->w = sw;
        }
    }
    {   /* a phone video: the display matrix says how to turn it */
        const int32_t *dm = (const int32_t *)av_stream_get_side_data(st, AV_PKT_DATA_DISPLAYMATRIX, NULL);
        if (dm && !(v->flags & REELCORE_NO_ROTATE)) {
            double r = -av_display_rotation_get(dm);
            int d = (int)lrint(r - 360 * floor(r / 360)) % 360;
            v->rot = d == 90 || d == 180 || d == 270 ? d : 0;
            if (v->rot == 90 || v->rot == 270) {
                int t = v->w;
                v->w = v->h;
                v->h = t;
            }
        }
    }
    {
        AVRational fr = av_guess_frame_rate(v->fmt, st, NULL);
        v->fps = fr.num > 0 && fr.den > 0 ? av_q2d(fr) : 0;
    }
    v->duration = v->fmt->duration > 0 ? v->fmt->duration / (double)AV_TIME_BASE :
                  v->afmt && v->afmt->duration > 0 ? v->afmt->duration / (double)AV_TIME_BASE : 0;
    return 0;
}

/* The rest, on the caller's thread: the sound's decoder and device, and
   the clock started */
static int setup_rest(ReelCore *v)
{
    if (v->as >= 0 && (!(v->adec = open_decoder(v->ast)) || open_audio(v) < 0)) {
        avcodec_free_context(&v->adec);
        v->as = -1;                        /* (its packets are dropped as they come) */
        v->ast = NULL;
    }
    v->audio_clock = v->dev != 0;
    v->pkt = av_packet_alloc();
    v->frame = av_frame_alloc();
    if (!v->pkt || !v->frame)
        return -1;
    if (v->flags & REELCORE_PAUSED) {
        v->paused = 1;
        v->pause_pos = 0;
    } else if (v->dev)
        aud_pause(v, 0);
    timer_set(v, 0);
    v->yuv_k = 1;
    return 0;
}

/* After the inputs are open and the streams chosen: the decoders, the
   picture's size and rate, the sound device. In the caller's thread. */
static int setup_decoders(ReelCore *v)
{
    return setup_video(v) < 0 ? -1 : setup_rest(v);
}

/* Set up: open now (on the caller's thread), and the subtitles chosen */
static void core_ready(ReelCore *v)
{
    v->ready = 1;
    sub_setup(v);
}

static void index_note(ReelCore *v);

/* The video's decoder set up on a thread of reelcore's own on the
   program's core (it makes SWIs: hevcdec claims its frames' pages); the
   caller's thread only asks how it's going (setup_poll) until it's done */
static int open_file_inputs(ReelCore *v, const ReelCoreSource *src);

/* What the thread does: a file's inputs opened first (REELCORE_ASYNC: the
   probing reads and decodes a little, a second at 4K), then the video's
   decoder */
static int setup_async(ReelCore *v)
{
    if (v->async_url) {
        ReelCoreSource src = { v->async_url, v->async_audio_url, NULL, NULL, NULL };
        if (open_file_inputs(v, &src) < 0)
            return -1;
    }
    return setup_video(v);
}

static void *setup_thread(void *arg)
{
    ReelCore *v = arg;
    int r = setup_async(v);
    pthread_mutex_lock(&v->setup_lock);
    v->setup_state = r < 0 ? -1 : 2;
    pthread_mutex_unlock(&v->setup_lock);
    return NULL;
}

static void setup_join(ReelCore *v)
{
    if (v->setup_started) {
        pthread_join(v->setup_th, NULL);
        pthread_mutex_destroy(&v->setup_lock);
        v->setup_started = 0;
    }
}

/* The inputs are open: the video decoder's set-up started on its thread
   (or, if no thread can be had, done here); REELCORE_OPENING while it
   runs; then the rest here, and REELCORE_READY, or REELCORE_FAILED */
static int setup_poll(ReelCore *v)
{
    int state;
    if (!v->setup_state) {
        v->setup_state = 1;
        if (pthread_mutex_init(&v->setup_lock, NULL) == 0) {
            if (create_home_thread(&v->setup_th, setup_thread, v) == 0) {
                v->setup_started = 1;
                return REELCORE_OPENING;
            }
            pthread_mutex_destroy(&v->setup_lock);
        }
        v->setup_state = setup_async(v) < 0 ? -1 : 2;
    } else if (v->setup_started) {
        pthread_mutex_lock(&v->setup_lock);
        state = v->setup_state;
        pthread_mutex_unlock(&v->setup_lock);
        if (state == 1)
            return REELCORE_OPENING;
        setup_join(v);
    }
    if (v->setup_state > 0 && setup_rest(v) < 0)
        v->setup_state = -1;
    if (v->setup_state < 0) {
        if (!last_error[0])
            set_error("%s", "can't play it");
        return REELCORE_FAILED;
    }
    core_ready(v);
    if (!v->net)
        index_note(v);
    return REELCORE_READY;
}

static void open_error(const char *what, int ret)
{
    char e[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, e, sizeof(e));
    snprintf(last_error, sizeof(last_error), "can't open %s: %s", what, e);
    av_log(NULL, AV_LOG_ERROR, "reelcore: %s\n", last_error);
}

static void net_push(struct Net *n, AVPacket *pkt, int kind, double t)
{
    if (n->n == n->cap) {
        int cap = n->cap ? n->cap * 2 : 256;
        NetPkt *q = av_malloc_array(cap, sizeof(*q));
        if (!q)
            return;
        for (int i = 0; i < n->n; i++)
            q[i] = n->q[(n->head + i) % n->cap];
        av_free(n->q);
        n->q = q;
        n->cap = cap;
        n->head = 0;
    }
    NetPkt *e = &n->q[(n->head + n->n) % n->cap];
    if (!(e->pkt = av_packet_alloc()))
        return;
    av_packet_move_ref(e->pkt, pkt);
    e->kind = kind;
    n->n++;
    n->bytes += e->pkt->size;
    if (t != AV_NOPTS_VALUE && t > n->last[kind])
        n->last[kind] = t;
}

static void net_flush(struct Net *n)
{
    while (n->n) {
        av_packet_free(&n->q[n->head].pkt);
        n->head = (n->head + 1) % n->cap;
        n->n--;
    }
    n->head = 0;
    n->bytes = 0;
    n->last[0] = n->last[1] = n->last[2] = -1e9;
}

/* Seconds read ahead of the picture shown (the kind behind); lock held */
static double net_ahead(const ReelCore *v)
{
    const struct Net *n = v->net;
    double a = n->eof[0] ? 1e9 : n->last[0] - n->play_pos;
    if (v->as >= 0 && !n->eof[v->afmt ? 1 : 0]) {
        double b = n->last[1] - n->play_pos;
        if (b < a)
            a = b;
    }
    return a;
}

/* Seconds of a packet from the start of the video's input. The sound from
   another input is on the same timeline (its packets are played by their
   own times): a live stream's two playlists start at different points
   (YouTube: the sound's 6 segments back can be seconds after the
   picture's), and measured from its own start the sound looked seconds
   behind where it was. */
static double pkt_time(const ReelCore *v, AVFormatContext *fc, const AVPacket *p)
{
    AVStream *st = fc->streams[p->stream_index];
    int64_t t = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
    int64_t start = v->fmt && v->fmt->start_time != AV_NOPTS_VALUE ? v->fmt->start_time : fc->start_time;
    double s;
    if (t == AV_NOPTS_VALUE)
        return AV_NOPTS_VALUE;
    s = t * av_q2d(st->time_base);
    if (start != AV_NOPTS_VALUE)
        s -= start / (double)AV_TIME_BASE;
    return s;
}

/* The kind of a packet read from fc: 0 video, 1 sound, -1 not played */
static int pkt_kind(const ReelCore *v, AVFormatContext *fc, const AVPacket *p)
{
    if (fc == v->fmt && p->stream_index == v->vs)
        return 0;
    if (fc == actx(v) && p->stream_index == v->as)
        return 1;
    if (fc == v->fmt && p->stream_index == v->sub_stream && v->sub_stream >= 0)
        return 2;
    return -1;
}

/* The kind of a packet the reader read from input K (0 the picture's, 1
   the sound's), by its stream: the same in an input opened again */
static int net_kind(const ReelCore *v, int k, const AVPacket *p)
{
    if (k)
        return p->stream_index == v->as ? 1 : -1;
    if (p->stream_index == v->vs)
        return 0;
    if (!v->afmt && p->stream_index == v->as)
        return 1;
    if (v->sub_stream >= 0 && p->stream_index == v->sub_stream)
        return 2;
    return -1;
}

static void seek_input(AVFormatContext *fc, double seconds);
/* Seeks the sound's own input to SECONDS from the start of the video's
   (pkt_time's timeline) */
static void seek_sound(const ReelCore *v, AVFormatContext *fc, double seconds)
{
    if (v->fmt->start_time != AV_NOPTS_VALUE && fc->start_time != AV_NOPTS_VALUE)
        seconds += (v->fmt->start_time - fc->start_time) / (double)AV_TIME_BASE;
    seek_input(fc, seconds);
}

static void seek_input(AVFormatContext *fc, double seconds)
{
    int64_t ts = (int64_t)(seconds * AV_TIME_BASE);
    if (fc->start_time != AV_NOPTS_VALUE)
        ts += fc->start_time;
    avformat_seek_file(fc, -1, INT64_MIN, ts, ts, 0);
}

/* An input stopped early: opened again, to go on from where it got to,
   rather than playing the rest without sound or ending.
   - The sound from an address of its own (TubeSearch's YouTube videos: the
     picture and the sound as two HLS playlists, or two DASH addresses):
     its connection failed, or it ended long before its length, while the
     picture goes on.
   - A live stream's picture (or the one input of a live stream with both):
     its playlist couldn't be reloaded (AcornSSL's connection dropped, as on
     a CM4 after 28 minutes of YouTube's Heathrow live stream); a live
     stream has no end to reach. It's joined again where its playlist now
     starts, from a keyframe, after what was read.
   K: 0 the picture's input, 1 the sound's. Returns 1, opened again; 2, it
   couldn't be yet, try again (after a wait that grows with each try: a
   server away for a while); 0, give up. Lock held, and dropped while
   opening. */
static int net_reopen(ReelCore *v, const ReelCoreSource *src, int err, int k)
{
    struct Net *n = v->net;
    AVFormatContext *nf = NULL, *old = k ? v->afmt : n->vread;
    const char *url = k ? n->audio_url : n->url, *what = k ? "the sound" : "the picture";
    double at = n->last[k] > 0 ? n->last[k] : n->play_pos;
    double len = old->duration > 0 ? old->duration / (double)AV_TIME_BASE : 0;
    int serial = n->serial, ret, st = k ? v->as : v->vs, tries = n->reopens[k];
    char e[AV_ERROR_MAX_STRING_SIZE] = "the end";
    if (!url || n->quit || tries >= NET_REOPENS || st < 0 ||
        (k ? n->eof[0] || (err == AVERROR_EOF && len > 0 && at >= len - 2)   /* (the real end; live: may be either) */
           : len > 0))                     /* (the picture: only a live stream's) */
        return 0;
    if (err != AVERROR_EOF)
        av_strerror(err, e, sizeof(e));
    av_log(NULL, AV_LOG_WARNING, "reelcore: %s stopped at %.2f s (%s): opening it again (%d of %d)\n",
           what, at, e, tries + 1, NET_REOPENS);
    pthread_mutex_unlock(&n->lock);
    ret = open_input(v, &nf, url, src);
    /* the stream it had, with the same time base (its packets' times would
       be wrong otherwise); and the sound too, if it's in this input */
    if (ret >= 0 && ((int)nf->nb_streams <= st ||
                     nf->streams[st]->codecpar->codec_type != old->streams[st]->codecpar->codec_type ||
                     av_cmp_q(nf->streams[st]->time_base, old->streams[st]->time_base) ||
                     (!k && !v->afmt && v->as >= 0 && ((int)nf->nb_streams <= v->as ||
                      av_cmp_q(nf->streams[v->as]->time_base, old->streams[v->as]->time_base)))))
        ret = AVERROR_STREAM_NOT_FOUND;
    if (ret >= 0) {
        for (unsigned i = 0; i < nf->nb_streams; i++)
            nf->streams[i]->discard = old->streams[i < old->nb_streams ? i : 0]->discard;
        if (k && len > 0)
            seek_sound(v, nf, at);
    }
    pthread_mutex_lock(&n->lock);
    if (ret < 0 || serial != n->serial || n->quit) {
        avformat_close_input(&nf);
        if (serial != n->serial || n->quit)
            return !n->quit;               /* (a seek meanwhile: go on with the old one) */
        av_strerror(ret, e, sizeof(e));
        av_log(NULL, AV_LOG_WARNING, "reelcore: can't open %s again: %s\n", what, e);
        if (++n->reopens[k] >= NET_REOPENS)
            return 0;
        {   /* 1, 2, 4, 8 s (or until a seek, or the close); the caller
               signals the condition for every packet taken, so time it */
            int64_t end = av_gettime_relative() + (1000000LL << (n->reopens[k] - 1 < 3 ? n->reopens[k] - 1 : 3));
            while (!n->quit && serial == n->serial && !n->seek_req && av_gettime_relative() < end)
                net_wait(n, 100);
        }
        return 2;
    }
    n->old_fmt[k][n->reopens[k]++] = old;
    if (k) {
        n->skip_sound_to = at;
        v->afmt = nf;                      /* (the caller reads it only for Media info) */
    } else {
        /* the picture again from a keyframe after what was read (and the
           sound, if it's in this input); v->fmt stays (the timeline) */
        n->skip_video_to = at;
        n->align_video = 1;
        n->align_to = at;
        if (!v->afmt)
            n->skip_sound_to = n->last[1];
        n->vread = nf;
    }
    return 1;
}

static void *net_thread(void *arg)
{
    ReelCore *v = arg;
    struct Net *n = v->net;
    ReelCoreSource src = { n->url, n->audio_url, n->headers, n->user_agent, NULL };
    AVPacket *pkt = av_packet_alloc();
    int ret;

    if (n->io[0]) {                        /* (reelcore_open_io) */
        ret = open_io_input(v, &v->fmt, n->io[0]);
        if (ret < 0)
            open_error(n->io[1] ? "the video" : "the stream", ret);
        else if (n->io[1] && (ret = open_io_input(v, &v->afmt, n->io[1])) < 0)
            open_error("the sound", ret);
        else if (select_streams(v) < 0)
            ret = -1;
    } else {
        ret = open_input(v, &v->fmt, n->url, &src);
        if (ret < 0)
            open_error(n->audio_url ? "the video" : "the address", ret);
        else if (n->audio_url && (ret = open_input(v, &v->afmt, n->audio_url, &src)) < 0)
            open_error("the sound", ret);
        else if (select_streams(v) < 0)
            ret = -1;
    }
    pthread_mutex_lock(&n->lock);
    n->vread = v->fmt;
    if (ret >= 0 && v->afmt && v->fmt->start_time != AV_NOPTS_VALUE && v->afmt->start_time != AV_NOPTS_VALUE) {
        double d = (v->afmt->start_time - v->fmt->start_time) / (double)AV_TIME_BASE;   /* the sound starts later by */
        if (d > 0.2 || d < -0.2) {
            n->align_video = d > 0;
            n->align_sound = d < 0;
            n->align_to = d > 0 ? d : 0;
            av_log(NULL, AV_LOG_INFO, "reelcore: the sound's input starts %.2f s %s the picture's: %s\n", fabs(d),
                   d > 0 ? "after" : "before", d > 0 ? "the picture from a keyframe there" : "the sound from the picture's start");
        }
    }
    n->state = ret < 0 || !pkt ? -1 : 1;
    if (n->state < 0)
        snprintf(n->error, sizeof(n->error), "%s", n->quit ? "stopped" : last_error);
    pthread_mutex_unlock(&n->lock);
    if (n->state < 0) {
        av_packet_free(&pkt);
        return NULL;
    }

    pthread_mutex_lock(&n->lock);
    while (!n->quit) {
        int serial, full, k;
        AVFormatContext *fc;
        if (n->seek_req) {
            double to = n->seek_to;
            serial = n->serial;
            n->seek_req = 0;
            pthread_mutex_unlock(&n->lock);
            seek_input(n->vread, to);
            if (v->afmt)
                seek_sound(v, v->afmt, to);
            pthread_mutex_lock(&n->lock);
            if (serial == n->serial) {
                net_flush(n);
                n->eof[0] = n->eof[1] = n->eof_all = 0;
                n->skip_sound_to = n->skip_video_to = -1e9;
                n->align_video = n->align_sound = 0;
            }
            continue;
        }
        full = n->bytes > NET_MAX_BYTES || (n->n && net_ahead(v) >= NET_AHEAD);
        if (full || n->eof_all) {
            net_wait(n, 50);                /* room, a seek or the end */
            continue;
        }
        /* from the input that's behind */
        k = v->afmt && !n->eof[1] && (n->eof[0] || n->last[1] < n->last[0]) ? 1 : 0;
        fc = k ? v->afmt : n->vread;
        serial = n->serial;
        pthread_mutex_unlock(&n->lock);
        ret = av_read_frame(fc, pkt);
        pthread_mutex_lock(&n->lock);
        if (serial != n->serial) {          /* a seek meanwhile: from before it */
            av_packet_unref(pkt);
            continue;
        }
        if (ret == AVERROR(EAGAIN)) {
            net_wait(n, 5);
            continue;
        }
        if (ret < 0) {
            if (ret != AVERROR_EOF && ret != AVERROR_EXIT && !n->quit) {
                char e[AV_ERROR_MAX_STRING_SIZE];
                av_strerror(ret, e, sizeof(e));
                snprintf(n->read_error, sizeof(n->read_error), "reading stopped: %s", e);
                av_log(NULL, AV_LOG_WARNING, "reelcore: %s\n", n->read_error);
            }
            if (ret != AVERROR_EXIT && net_reopen(v, &src, ret, k)) {
                n->read_error[0] = 0;
                continue;
            }
            n->eof[k] = 1;
            n->eof_all = n->eof[0] && (!v->afmt || n->eof[1]);
            continue;
        }
        n->bytes_read += pkt->size;
        {
            int kind = net_kind(v, k, pkt);
            double t = pkt_time(v, fc, pkt);
            if (t != AV_NOPTS_VALUE && ((kind == 1 && t <= n->skip_sound_to) || (kind == 0 && t <= n->skip_video_to)))
                kind = -1;                 /* (read before its input was opened again) */
            if (kind == 0 && n->align_video) {  /* (up to a second before the sound: late, decoded and passed over) */
                if (t != AV_NOPTS_VALUE && t >= n->align_to - 1.0 && (pkt->flags & AV_PKT_FLAG_KEY))
                    n->align_video = 0;
                else
                    kind = -1;
            }
            if (kind == 1 && n->align_sound) {
                if (t != AV_NOPTS_VALUE && t >= -0.05)
                    n->align_sound = 0;
                else
                    kind = -1;
            }
            if (kind >= 0)
                net_push(n, pkt, kind, t);
            av_packet_unref(pkt);
        }
    }
    pthread_mutex_unlock(&n->lock);
    av_packet_free(&pkt);
    return NULL;
}

/* Gives the reader some time (RISC OS: a single core, threads switched by
   UnixLib only while the task runs) while its queue is low */
static void net_give_time(ReelCore *v, int ms)
{
#ifdef __riscos__
    int64_t end = av_gettime_relative() + ms * 1000;
    if (v->flags & REELCORE_OWN_THREAD)    /* (the reader runs while the caller's thread sleeps) */
        return;
    for (;;) {
        int enough;
        pthread_mutex_lock(&v->net->lock);
        enough = v->net->state && (v->net->eof_all || (v->net->n && net_ahead(v) >= NET_LOW));
        pthread_mutex_unlock(&v->net->lock);
        if (enough || av_gettime_relative() >= end)
            break;
        pthread_yield();
    }
#else
    (void)v; (void)ms;                    /* real threads: it runs anyway */
#endif
}

static ReelCore *core_alloc(int flags)
{
    ReelCore *v = av_mallocz(sizeof(*v));
    if (!v)
        return NULL;
    v->flags = flags;
    v->vs = v->as = -1;
    v->vst = v->ast = NULL;
    v->last_dec_pts = -1e9;
    v->audio_end = v->audio_in = -1;
    v->seek_target = v->aseek_target = -1;
    v->need_first = 1;
    v->clock_seen = -1e9;
    v->volume = SDL_MIX_MAXVOLUME;
    v->vol = 1;
    v->speed = 1;
    v->deint = REELCORE_DEINT_AUTO;
    v->cs_key[0] = v->cs1_key[0] = -1;
    return v;
}

/* The reader thread's state, for an address or the caller's callbacks */
static struct Net *net_new(ReelCore *v)
{
    struct Net *n = av_mallocz(sizeof(*n));
    if (!(v->net = n))
        return NULL;
    pthread_mutex_init(&n->lock, NULL);
    pthread_cond_init(&n->cond, NULL);
    n->last[0] = n->last[1] = n->last[2] = -1e9;
    n->skip_sound_to = n->skip_video_to = -1e9;
    return n;
}

/* Starts the reader thread, which opens the input; with REELCORE_ASYNC
   returns at once (reelcore_update says when it's open), else waits for
   it here. On failure V is closed and NULL returned. */
static ReelCore *net_start(ReelCore *v, int flags)
{
    struct Net *n = v->net;
    if (create_home_thread(&n->th, net_thread, v) != 0) {
        set_error("%s", "can't start reading");
        reelcore_close(v);
        return NULL;
    }
    n->started = 1;
    if (flags & REELCORE_ASYNC)
        return v;
    for (;;) {
        int state;
        pthread_mutex_lock(&n->lock);
        state = n->state;
        pthread_mutex_unlock(&n->lock);
        if (state < 0) {
            snprintf(last_error, sizeof(last_error), "%s", n->error);
            reelcore_close(v);
            return NULL;
        }
        if (state > 0)
            break;
#ifdef __riscos__
        pthread_yield();
#else
        av_usleep(2000);
#endif
    }
    if (setup_decoders(v) < 0) {
        reelcore_close(v);
        return NULL;
    }
    core_ready(v);
    return v;
}

ReelCore *reelcore_open_io(const ReelCoreIO *video, const ReelCoreIO *audio, int flags)
{
    ReelCore *v;
    struct Net *n;
    if (!video || !video->read || (audio && !audio->read)) {
        set_error("%s", "nothing to read");
        return NULL;
    }
    if (!(v = core_alloc(flags)) || !(n = net_new(v)) || !(n->io[0] = io_new(video, n)) ||
        (audio && !(n->io[1] = io_new(audio, n)))) {
        set_error("%s", "no memory");
        reelcore_close(v);
        return NULL;
    }
    v->from_io = 1;
    n->forward_only = !video->seek || (audio && !audio->seek);
    return net_start(v, flags);
}

ReelCore *reelcore_open_source(const ReelCoreSource *src, int flags)
{
    ReelCore *v;

    if (!src || !src->url) {
        set_error("%s", "nothing to open");
        return NULL;
    }
    if (!(v = core_alloc(flags)))
        return NULL;
    if (src->title && !(v->title = av_strdup(src->title)))
        goto fail;

    if (reelcore_is_network(src->url) || (src->audio_url && reelcore_is_network(src->audio_url))) {
        struct Net *n = net_new(v);
        if (!n)
            goto fail;
        n->url = av_strdup(src->url);
        n->audio_url = src->audio_url ? av_strdup(src->audio_url) : NULL;
        n->headers = src->headers ? av_strdup(src->headers) : NULL;
        n->user_agent = src->user_agent ? av_strdup(src->user_agent) : NULL;
        if (!n->url)
            goto fail;
        return net_start(v, flags);
    }

    /* a file: read here; with REELCORE_ASYNC opened by a thread of
       reelcore's (reelcore_update says when it's open), else here */
    if (flags & REELCORE_ASYNC) {
        if (!(v->async_url = av_strdup(src->url)) ||
            (src->audio_url && !(v->async_audio_url = av_strdup(src->audio_url)))) {
            set_error("%s", "no memory");
            goto fail;
        }
        return v;
    }
    if (open_file_inputs(v, src) < 0 || setup_decoders(v) < 0)
        goto fail;
    core_ready(v);
    index_note(v);
    return v;

fail:
    reelcore_close(v);
    return NULL;
}

/* A file's input (and the sound's, if it's another file) opened, and its
   streams chosen */
static int open_file_inputs(ReelCore *v, const ReelCoreSource *src)
{
    int ret;
    if ((ret = open_input(v, &v->fmt, src->url, src)) < 0) {
        open_error("the file", ret);
        return -1;
    }
    if (src->audio_url && (ret = open_input(v, &v->afmt, src->audio_url, src)) < 0) {
        open_error("the sound", ret);
        return -1;
    }
    return select_streams(v);
}

ReelCore *reelcore_open(const char *url, int flags)
{
    ReelCoreSource src = { url, NULL, NULL, NULL, NULL };
    return reelcore_open_source(&src, flags & ~REELCORE_ASYNC);
}

/* The reader's state: 0 opening, 1 open, -1 failed */
static int net_state(const ReelCore *v)
{
    int state;
    pthread_mutex_lock(&v->net->lock);
    state = v->net->state;
    pthread_mutex_unlock(&v->net->lock);
    return state;
}

int reelcore_ready(const ReelCore *v)
{
    if (v->ready)
        return 1;
    return v->setup_state < 0 || (v->net && net_state(v) < 0) ? -1 : 0;
}

int reelcore_net(const ReelCore *v, ReelCoreNet *st)
{
    struct Net *n = v->net;
    memset(st, 0, sizeof(*st));
    if (!n)
        return 0;
    pthread_mutex_lock(&n->lock);
    st->opening = n->state == 0;
    st->ahead = n->state > 0 && v->ready ? net_ahead(v) : 0;
    if (st->ahead > 1e8)
        st->ahead = n->eof_all ? 0 : st->ahead;
    st->bytes_ahead = (unsigned)n->bytes;
    st->bytes_read = n->bytes_read;
    st->ended = n->eof_all;
    st->from = n->play_pos;
    st->buffering = v->ready && !n->eof_all && (n->n == 0 || v->live_hold) && !v->paused;
    snprintf(st->error, sizeof(st->error), "%s", n->state < 0 ? n->error : n->read_error);
    pthread_mutex_unlock(&n->lock);
    return 1;
}

/* Where playback has got to, for the reader's read-ahead (seconds from
   the start): the picture shown, or the clock if that's further on (no
   picture shown for a while: all of them late, or the decoder slow). By
   the picture alone, a video behind its sound looked read far ahead, the
   reader all but stopped, and the picture never caught up (a YouTube live
   stream on a CM4: no picture, then no sound either). */
static double play_position(const ReelCore *v)
{
    double p = reelcore_position(v);
    if (v->ready && v->cur && !v->paused && v->clock_seen > -1e8) {
        double c = v->clock_seen - (v->fmt->start_time != AV_NOPTS_VALUE ? v->fmt->start_time / (double)AV_TIME_BASE : 0);
        if (c > p)
            p = c;
    }
    return p;
}

/* The next packet to decode: 0 with *kind (0 video, 1 sound, -1 not
   played), AVERROR(EAGAIN) when none has arrived yet (network), or the
   end/an error. */
static int next_packet(ReelCore *v, AVPacket *pkt, int *kind)
{
    if (v->net) {
        struct Net *n = v->net;
        int ret;
        pthread_mutex_lock(&n->lock);
        n->play_pos = play_position(v);
        if (n->n) {
            NetPkt *e = &n->q[n->head];
            av_packet_move_ref(pkt, e->pkt);
            av_packet_free(&e->pkt);
            *kind = e->kind;
            n->bytes -= pkt->size;
            n->head = (n->head + 1) % n->cap;
            n->n--;
            pthread_cond_signal(&n->cond);  /* room */
            ret = 0;
        } else
            ret = n->eof_all ? AVERROR_EOF : AVERROR(EAGAIN);
        pthread_mutex_unlock(&n->lock);
        return ret;
    }
    if (v->afmt) {                         /* two files: from the one behind */
        for (;;) {
            int k = !v->leof[1] && (v->leof[0] || v->lpts[1] < v->lpts[0]) ? 1 : 0;
            AVFormatContext *fc = k ? v->afmt : v->fmt;
            int ret;
            if (v->leof[0] && v->leof[1])
                return AVERROR_EOF;
            ret = av_read_frame(fc, pkt);
            if (ret == AVERROR(EAGAIN))
                return ret;
            if (ret < 0) {
                v->leof[k] = 1;
                continue;
            }
            {
                double t = pkt_time(v, fc, pkt);
                if (t != AV_NOPTS_VALUE && t > v->lpts[k])
                    v->lpts[k] = t;
            }
            *kind = pkt_kind(v, fc, pkt);
            return 0;
        }
    }
    {
        int ret = av_read_frame(v->fmt, pkt);
        if (ret >= 0)
            *kind = pkt_kind(v, v->fmt, pkt);
        return ret;
    }
}

static void pre_stop(ReelCore *v);
static void pre_close(ReelCore *v);
static int pre_on(const ReelCore *v);
static int hb_waiting(const ReelCore *v);

static void clear_queue(ReelCore *v)
{
    for (int i = 0; i < v->qn; i++)
        av_frame_free(&v->q[i]);
    v->qn = 0;
}

static void vpk_clear(ReelCore *v);
static void tempo_close(ReelCore *v);
static void deint_close(ReelCore *v);
static int tempo_open(ReelCore *v);

void reelcore_close(ReelCore *v)
{
    if (!v)
        return;
    setup_join(v);                         /* (a set-up under way finishes first: it can't be stopped) */
    av_freep(&v->async_url);
    av_freep(&v->async_audio_url);
    if (v->net) {
        struct Net *n = v->net;
        if (n->started) {
            pthread_mutex_lock(&n->lock);
            n->quit = 1;                   /* (also interrupts what FFmpeg is waiting for) */
            pthread_cond_signal(&n->cond);
            pthread_mutex_unlock(&n->lock);
            pthread_join(n->th, NULL);
        }
        net_flush(n);
        for (int k = 0; k < 2; k++)
            for (int i = 0; i < NET_REOPENS; i++)
                if (n->old_fmt[k][i] != v->fmt)
                    avformat_close_input(&n->old_fmt[k][i]);
        if (n->vread != v->fmt)
            avformat_close_input(&n->vread);
        av_free(n->q);
        av_free(n->url);
        av_free(n->audio_url);
        av_free(n->headers);
        av_free(n->user_agent);
        pthread_mutex_destroy(&n->lock);
        pthread_cond_destroy(&n->cond);
    }
    if (v->dev)
        aud_close(v);
    pre_close(v);                          /* (before the decoder is closed) */
    clear_queue(v);
    vpk_clear(v);
    av_freep(&v->vpk);
    av_freep(&v->rect_buf);
    apk_clear(v);
    av_freep(&v->apk);
    av_frame_free(&v->cur);
    cur_changed(v);
    av_frame_free(&v->narrow_spare);
    av_frame_free(&v->frame);
    deint_close(v);
    av_packet_free(&v->pkt);
    reelcore_draw_hw_stop(v);
    avcodec_free_context(&v->vdec);
    avcodec_free_context(&v->adec);
    avformat_close_input(&v->fmt);
    avformat_close_input(&v->afmt);
    if (v->net) {
        io_free(&v->net->io[0]);          /* (after their inputs: CUSTOM_IO) */
        io_free(&v->net->io[1]);
    }
    av_free(v->net);
    av_free(v->title);
    swr_free(&v->swr);
    av_channel_layout_uninit(&v->swr_in_layout);
    while (v->nspare_pkt)
        av_packet_free(&v->spare_pkt[--v->nspare_pkt]);
    av_free(v->scratch);
    tempo_close(v);
    sws_freeContext(v->sws);
    sws_freeContext(v->sws1);
    sws_freeContext(v->sws_yuv);
    pan_forget(v);
    hist_clear(v);
    sub_close_track(v);
    av_free(v->sev);
    for (int i = 0; i < v->sub_n; i++)
        av_free(v->sub_tracks[i].path);
    for (int i = 0; i < REELCORE_HALVINGS; i++)
        av_free(v->half[i]);
    av_free(v->abuf);
    av_free(v->mixbuf);
    if (v->attach_release)
        v->attach_release(v->attach);
    av_free(v);
}

int reelcore_width(const ReelCore *v)        { return v->w; }
int reelcore_height(const ReelCore *v)       { return v->h; }
double reelcore_frame_rate(const ReelCore *v) { return v->fps; }
double reelcore_duration(const ReelCore *v)  { return v->duration; }
int reelcore_has_audio(const ReelCore *v)    { return v->dev != 0 && !v->stalled; }
unsigned reelcore_dropped_frames(const ReelCore *v) { return v->dropped; }

int reelcore_debug(const ReelCore *v, char *buf, int size)
{
    ReelCore *w = (ReelCore *)v;
    double q = v->dev ? aud_queued(w) / (double)(v->bytes_per_sec ? v->bytes_per_sec : 1) : 0;
    /* the clock as clock_now() would give it, without its stall check */
    double c = v->paused ? v->pause_pos
             : v->audio_clock && v->audio_end >= 0 ? v->audio_end - (q + v->latency) * v->speed
             : (av_gettime_relative() - v->t0) / 1e6 * v->speed;
    int n = snprintf(buf, size, "pos %.2f clock %.2f%s, %d pictures and %d packets (%u KB) waiting, "
                     "%u late%s, %u skip spells, %u late skips, %u clock slips, %u clock holds",
                     reelcore_position(v), c,
                     v->paused ? " (paused)" : v->audio_clock ? " (sound)" : " (timer)", v->qn,
                     v->vpk_n, (unsigned)(v->vpk_bytes >> 10), v->dropped,
                     v->skipping == 2 ? ", keyframes only" : v->skipping ? ", skipping non-reference frames" : "",
                     v->skip_spells, v->late_skips, v->clock_slips, v->clock_holds);
    if (n >= size)
        return n;
    /* the decoder's side: packets given, the next one's time, the pictures
       waiting's times, and pictures out of order (a hardware decoder that
       stopped keeping up) */
    n += snprintf(buf + n, size - n, "; video: %u packets given, %u out of order, %u given while skipping",
                  v->n_sent, v->n_backwards, v->n_sent_skipping);
    if (n < size && v->vst && v->vpk_n && v->vpk[v->vpk_head]->pts != AV_NOPTS_VALUE)
        n += snprintf(buf + n, size - n, ", next packet at %.2f", v->vpk[v->vpk_head]->pts * av_q2d(v->vst->time_base));
    if (n < size && v->qn)
        n += snprintf(buf + n, size - n, ", pictures at %.2f-%.2f", v->qpts[0], v->qpts[v->qn - 1]);
#ifdef REELCORE_HEVCDEC
    /* the HEVC block's pictures: those waiting still its frames; converted
       on the worker cores, and on this one (with the block busy) */
    if (n < size && v->hb)
        n += snprintf(buf + n, size - n, "; HEVC block: %d waiting unconverted, %u converted on workers (%d), "
                      "%u here (%u with the block busy), %u left not done, %u due waited for from the block, %u polls "
                      "while waiting, %.2f s waiting for them, %u buffers made for them, %u due left for them (%u packets "
                      "given meanwhile)", hb_waiting(v), v->pre_converted, v->pre_nth, v->hb_conv_busy + v->hb_conv_idle,
                      v->hb_conv_busy, v->hb_not_done, v->pre_block_waits, v->pre_polls, v->pre_due_us / 1e6,
                      v->pre_pool_made, v->pre_left, v->pre_fed);
    if (n < size && v->pre_dec) {         /* (the block's own: its frames, made and given back; its waits) */
        hevcdec_stats hs;
        hevcdec_get_stats(v->pre_dec, &hs);
        n += snprintf(buf + n, size - n, "; block frames %u (%u given back), waited for %u times, %u cs",
                      hs.frames, hs.frames_freed, hs.waits, hs.cs_wait);
    }
#endif
    if (n >= size)
        return n;
    if (v->net) {
        ReelCoreNet ns;
        reelcore_net(v, &ns);
        n += snprintf(buf + n, size - n, "; net %s%.1f s ahead of %.2f (%u KB), %lld KB read%s%s",
                      ns.opening ? "opening, " : ns.buffering ? "BUFFERING, " : "", ns.ahead, ns.from,
                      ns.bytes_ahead >> 10, ns.bytes_read >> 10, ns.ended ? ", all read" : "",
                      ns.error[0] ? ", " : "");
        if (ns.error[0] && n < size)
            n += snprintf(buf + n, size - n, "%s", ns.error);
        if (n >= size)
            return n;
    }
    if (!v->dev)
        return n + snprintf(buf + n, size - n, "; no sound%s%s", v->audio_note[0] ? ": " : "", v->audio_note);
#ifdef USE_SSB
    if (v->ssb)
        return n + snprintf(buf + n, size - n,
                            "; SSB %s%s, queued %.2f s, added %u played %u (StreamManager), waiting %u bytes, %u refused",
                            v->stalled ? "stalled" : v->ssb_started ? "playing" : "not started",
                            v->ssb_user_paused ? ", paused" : "", q,
                            v->ssb_stat_added, v->ssb_stat_played, v->pend_len, v->ssb_refused);
#endif
    return n + snprintf(buf + n, size - n, "; SDL %s, queued %.2f s", v->stalled ? "stalled" : "playing", q);
}

static int hw_frame(const AVFrame *f);

void reelcore_stats(const ReelCore *v, ReelCoreStats *st)
{
    ReelCore *w = (ReelCore *)v;
    memset(st, 0, sizeof(*st));
    st->position = reelcore_position(v);
    st->sound_queued = v->dev ? aud_queued(w) / (double)(v->bytes_per_sec ? v->bytes_per_sec : 1) : 0;
    st->clock_source = v->paused ? 2 : v->audio_clock ? 1 : 0;
    st->clock = v->paused ? v->pause_pos
              : v->audio_clock && v->audio_end >= 0 ? v->audio_end - (st->sound_queued + v->latency) * v->speed
              : (av_gettime_relative() - v->t0) / 1e6 * v->speed;
    st->fps = v->fps;
    st->pace_sum = v->pace_sum;
    st->pace_n = v->pace_n;
    st->sync_err_sum = v->sm_err_sum;
    st->sync_err_n = v->sm_err_n;
    st->decoded = v->n_decoded;
    st->shown = v->n_shown;
    st->late = v->dropped;
    st->late_skips = v->late_skips;
    st->given = v->n_sent;
    st->given_skipping = v->n_sent_skipping;
    st->reorder = v->vdec ? v->vdec->has_b_frames : 0;
    st->clock_slips = v->clock_slips;
    st->clock_holds = v->clock_holds;
    st->hb_not_done = v->hb_not_done;
    st->hb_conv_busy = v->hb_conv_busy;
    st->hb_conv_idle = v->hb_conv_idle;
    st->hb_conv_busy_time = v->t_conv_busy / 1e6;
    st->hb_conv_idle_time = v->t_conv_idle / 1e6;
    st->rect_time = v->t_rect / 1e6;
    st->send_time = v->t_send / 1e6;
    st->threads = v->vdec ? v->vdec->thread_count : 0;
    st->cores = cores;
    if (v->sws) {
        int64_t n = 0;
        st->convert_threads = av_opt_get_int(v->sws, "threads", 0, &n) >= 0 ? (int)n : 1;   /* (as swscale set them up) */
    }
    st->deinterlace_threads = v->dgraph ? v->dgraph->nb_threads : 0;
#ifdef REELCORE_HEVCDEC
    st->hb_worker_converted = v->pre_converted;
    st->hb_polls = v->pre_polls;
    st->hb_buffers_made = v->pre_pool_made;
    st->hb_left_for_converters = v->pre_left;
    st->hb_fed_while_left = v->pre_fed;
#endif
#ifdef REELCORE_HEVCDEC
    if (v->cur && hw_frame(v->cur)) {          /* the block's own: conversions that waited, cleans */
        hevcdec_stats hs;
        hevcdec_get_stats(hevcdec_frame_decoder((const hevcdec_frame *)v->cur->data[3]), &hs);
        st->hb_stats = 1;
        st->hb_convert_waits = hs.convert_waits;
        st->hb_cs_convert_wait = hs.cs_convert_wait;
        st->hb_cache_cleans = hs.cache_cleans;
        st->hb_cs_cache = hs.cs_cache;
    }
    if (v->hb) {                               /* (hevc_hwdec's count, devkit 0.2.11: non-reference pictures skipped) */
        int64_t n = 0;
        if (av_opt_get_int(v->vdec, "skipped", AV_OPT_SEARCH_CHILDREN, &n) >= 0)
            st->hb_skipped = (unsigned)n;
    }
#endif
    st->narrowed = v->narrowed;
    st->decode_time = v->t_decode / 1e6;
    st->audio_time = v->t_audio / 1e6;
    st->convert_time = v->t_convert / 1e6;
    st->hw_rgb = v->rgb_n;
    st->hw_rgb_time = v->t_rgb / 1e6;
    st->hw_way = v->rgb_way;
    st->hw_rgb_refused = v->rgb_refused;
    st->convert_w = v->conv_w;
    st->convert_h = v->conv_h;
    st->halvings = v->halvings;
    st->pictures_waiting = v->qn;
    st->hb_frames_waiting = hb_waiting(v);
    st->packets_waiting = v->vpk_n;
    st->packet_bytes = (unsigned)v->vpk_bytes;
    st->skip_level = v->skipping;
    st->skip_spells = v->skip_spells;
    st->sound = !v->dev ? 0 : 2;
    st->sound_stalled = v->stalled;
#ifdef USE_SSB
    if (v->ssb) {
        st->sound = 1;
        st->sound_added = v->ssb_stat_added;
        st->sound_played = v->ssb_stat_played;
    }
#endif
    if (v->net) {
        pthread_mutex_lock(&v->net->lock);
        st->bytes_read = v->net->bytes_read;
        pthread_mutex_unlock(&v->net->lock);
    } else
        st->bytes_read = (v->fmt && v->fmt->pb ? v->fmt->pb->bytes_read : 0) +
                         (v->afmt && v->afmt->pb ? v->afmt->pb->bytes_read : 0);
    st->speed = v->speed;
    st->fast = v->fast;
    st->auto_fast = v->auto_fast && v->fast != REELCORE_FAST_ON;
    st->decoder = v->vc ? (v->vc_vpu ? REELCORE_DECODER_IMX6_VPU : REELCORE_DECODER_VIDEOCORE) : v->hb ? REELCORE_DECODER_HEVC_BLOCK :
                  v->vc_failed || v->hb_failed ? REELCORE_DECODER_ARM_AFTER : REELCORE_DECODER_ARM;
    st->auto_fast_spells = v->auto_fast_spells;
    st->decode_avg = v->dec_avg;
    st->deinterlace = v->deint;
    st->interlaced = v->n_interlaced;
    st->deinterlaced = v->n_deint;
    st->deinterlace_time = v->t_deint / 1e6;
    st->audio_track = reelcore_audio_track(v);
    st->audio_tracks = reelcore_audio_tracks(v);
}

#define ADD(...) do { if (n < size) n += snprintf(buf + n, size - n, __VA_ARGS__); } while (0)

static void info_bitrate(char *b, size_t size, int64_t bps)
{
    if (bps <= 0)
        snprintf(b, size, "?");
    else if (bps >= 1000000)
        snprintf(b, size, "%.2f Mbit/s", bps / 1e6);
    else
        snprintf(b, size, "%lld kbit/s", (long long)(bps / 1000));
}

static const char *or_q(const char *s) { return s ? s : "?"; }

int reelcore_media_info(const ReelCore *v, char *buf, int size)
{
    const AVFormatContext *fc = v->fmt;
    const AVDictionaryEntry *t;
    char b[96];
    int n = 0;

    if (size > 0)
        buf[0] = 0;
    if (!v->ready)
        return 0;
    ADD("#File\n");
    if (v->title)
        ADD("Title\t%s\n", v->title);
    if (fc->url && v->net) {
        ADD("Address\t%.150s%s\n", fc->url, strlen(fc->url) > 150 ? "..." : "");
        if (v->afmt && v->afmt->url)
            ADD("Sound from\t%.150s%s\n", v->afmt->url, strlen(v->afmt->url) > 150 ? "..." : "");
    } else if (fc->url) {
        const char *leaf = strrchr(fc->url, fc->url[0] == '/' ? '/' : '.');
        ADD("Name\t%s\n", leaf ? leaf + 1 : fc->url);
        if (v->afmt && v->afmt->url)
            ADD("Sound from\t%s\n", v->afmt->url);
    }
    if (!v->title && (t = av_dict_get(fc->metadata, "title", NULL, 0)))
        ADD("Title\t%s\n", t->value);
    ADD("Container\t%s (%s)\n", or_q(fc->iformat->long_name), fc->iformat->name);
    if (fc->duration > 0) {
        int64_t d = fc->duration / AV_TIME_BASE;
        ADD("Length\t%d:%02d:%02d (%.2f s)\n", (int)(d / 3600), (int)(d / 60 % 60), (int)(d % 60),
            fc->duration / (double)AV_TIME_BASE);
    }
    if (fc->pb && avio_size(fc->pb) > 0)
        ADD("Size\t%.1f MB (%lld bytes)\n", avio_size(fc->pb) / 1048576.0, (long long)avio_size(fc->pb));
    info_bitrate(b, sizeof(b), fc->bit_rate);
    ADD("Bit rate\t%s\n", b);
    ADD("Streams\t%u\n", fc->nb_streams);
    if (fc->nb_chapters)
        ADD("Chapters\t%u\n", fc->nb_chapters);

    if (v->vs >= 0) {
        const AVStream *st = v->vst;
        const AVCodecParameters *p = st->codecpar;
        const AVCodecDescriptor *d = avcodec_descriptor_get(p->codec_id);
        const char *prof = avcodec_profile_name(p->codec_id, p->profile);
        AVRational dar;
        ADD("#Video\n");
        ADD("Codec\t%s (%s)\n", d ? d->long_name : "?", avcodec_get_name(p->codec_id));
        if (prof)
            ADD("Profile\t%s%s\n", prof, "");
        if (p->level > 0)
            ADD("Level\t%d.%d\n", p->level / 10, p->level % 10);
        ADD("Size\t%dx%d pixels\n", p->width, p->height);
        av_reduce(&dar.num, &dar.den, (int64_t)p->width * (p->sample_aspect_ratio.num ? p->sample_aspect_ratio.num : 1),
                  (int64_t)p->height * (p->sample_aspect_ratio.den ? p->sample_aspect_ratio.den : 1), 1 << 20);
        ADD("Aspect\t%d:%d (shown %dx%d)\n", dar.num, dar.den, v->w, v->h);
        if (v->fps > 0)
            ADD("Frame rate\t%.3f fps\n", v->fps);
        ADD("Pixels\t%s\n", or_q(av_get_pix_fmt_name(p->format)));
        ADD("Scan\t%s\n", p->field_order == AV_FIELD_PROGRESSIVE ? "progressive" :
                          p->field_order == AV_FIELD_TT || p->field_order == AV_FIELD_TB ? "interlaced, top field first" :
                          p->field_order == AV_FIELD_BB || p->field_order == AV_FIELD_BT ? "interlaced, bottom field first" :
                          v->n_interlaced ? "interlaced (the pictures say)" : "not given");
        if (v->rot)
            ADD("Turned\t%s (as the file says)\n", v->rot == 90 ? "90 degrees clockwise" :
                v->rot == 180 ? "upside down" : "90 degrees anticlockwise");
        if (p->color_space == AVCOL_SPC_UNSPECIFIED && p->color_range == AVCOL_RANGE_UNSPECIFIED)
            ADD("Colours\tnot given (shown as BT.601, limited range)\n");
        else
            ADD("Colours\t%s, %s range, %s primaries, %s transfer\n",
                or_q(av_color_space_name(p->color_space)), or_q(av_color_range_name(p->color_range)),
                or_q(av_color_primaries_name(p->color_primaries)), or_q(av_color_transfer_name(p->color_trc)));
        info_bitrate(b, sizeof(b), p->bit_rate);
        ADD("Bit rate\t%s\n", b);
        if (st->nb_frames > 0)
            ADD("Frames\t%lld\n", (long long)st->nb_frames);
        if (v->vc)
            ADD("Decoder\t%s\n", v->vc_name);
        else if (v->hb) {
            const char *via = "";
#ifdef REELCORE_HEVCDEC
            if (v->cur && hw_frame(v->cur)) { /* (RISC OS on Linux: the block is Linux's, devkit 0.2.22) */
                hevcdec_stats hs;
                hevcdec_get_stats(hevcdec_frame_decoder((const hevcdec_frame *)v->cur->data[3]), &hs);
                if (hs.backend == HEVCDEC_BACKEND_LINUX)
                    via = ", through Linux's rpivid";
            }
#endif
            ADD("Decoder\tHEVC block (hevc_hwdec%s)\n", via);
        }
        else
            ADD("Decoder\t%s, %d thread%s%s%s\n", v->vdec && v->vdec->codec ? v->vdec->codec->name : "?",
                v->vdec ? v->vdec->thread_count : 1, v->vdec && v->vdec->thread_count > 1 ? "s" : "",
                v->vdec && v->vdec->thread_count > 1 && cores > 1 ? " (MWC: on the worker cores)" : "",
                v->vc_failed ? " (the hardware decoder failed part way)" : v->hb_failed ? " (the HEVC block failed part way)" :
                v->vpu_busy ? " (another program has the i.MX6 VPU)" : "");
        if (v->vdec && v->vdec->has_b_frames)
            ADD("Reordering\t%d frame%s (B-frames)\n", v->vdec->has_b_frames, v->vdec->has_b_frames == 1 ? "" : "s");
    }
    if (v->as >= 0) {
        const AVStream *st = v->ast;
        const AVCodecParameters *p = st->codecpar;
        const AVCodecDescriptor *d = avcodec_descriptor_get(p->codec_id);
        const char *prof = avcodec_profile_name(p->codec_id, p->profile);
        char layout[64];
        ADD("#Audio\n");
        ADD("Codec\t%s (%s)\n", d ? d->long_name : "?", avcodec_get_name(p->codec_id));
        if (v->adec && v->adec->profile != FF_PROFILE_UNKNOWN &&
            (prof = avcodec_profile_name(p->codec_id, v->adec->profile)) != NULL)
            ADD("Profile\t%s\n", prof);
        else if (prof)
            ADD("Profile\t%s\n", prof);
        if (av_channel_layout_describe(&p->ch_layout, layout, sizeof(layout)) < 0)
            snprintf(layout, sizeof(layout), "%d channels", p->ch_layout.nb_channels);
        ADD("Channels\t%d (%s)\n", p->ch_layout.nb_channels, layout);
        ADD("Sample rate\t%d Hz\n", p->sample_rate);
        if (v->adec)
            ADD("Samples\t%s\n", or_q(av_get_sample_fmt_name(v->adec->sample_fmt)));
        info_bitrate(b, sizeof(b), p->bit_rate);
        ADD("Bit rate\t%s\n", b);
        if ((t = av_dict_get(st->metadata, "language", NULL, 0)))
            ADD("Language\t%s\n", t->value);
        ADD("Decoder\t%s\n", v->adec && v->adec->codec ? v->adec->codec->name : "?");
    }
    if (v->sub_n) {
        ADD("#Subtitles\n");
        for (int i = 0; i < v->sub_n; i++) {
            char name[96];
            reelcore_subtitle_track_name(v, i, name, sizeof(name));
            ADD("Track %d\t%s%s\n", i + 1, name, i == v->sub_track ? " (shown)" : "");
        }
    }
    ADD("#Sound output\n");
    if (!v->dev)
        ADD("Output\tnone%s%s\n", v->audio_note[0] ? ": " : "", v->audio_note);
#ifdef USE_SSB
    else if (v->ssb)
        ADD("Output\tSharedSoundBuffer (StreamManager), %d Hz 16-bit stereo\n", v->rate);
#endif
    else
        ADD("Output\tSDL (%s), %d Hz 16-bit stereo\n",
            SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?", v->rate);
    if (v->dev) {
        ADD("Kept queued\t%.2f s\n", v->ahead);
        if (v->stalled)
            ADD("State\tthe device isn't playing: no sound\n");
    }
    return n;
}
#undef ADD

static void (*log_fn)(int, const char *);

static void log_callback(void *avcl, int level, const char *fmt, va_list vl)
{
    /* one line at a time, put together from pieces; FFmpeg logs from the
       network reader's thread too, so one at a time */
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static char line[1024];
    static int len;
    char done[1024];
    int n;
    if (level > av_log_get_level())
        return;
    done[0] = 0;
    pthread_mutex_lock(&lock);
    n = vsnprintf(line + len, sizeof(line) - len, fmt, vl);
    if (n >= 0) {
        len += n;
        if (len >= (int)sizeof(line) - 1) {   /* longer than the line (a long address): given as it is, cut */
            len = sizeof(line) - 1;
            line[len - 1] = '\n';
        }
        if (len && line[len - 1] == '\n') {
            line[len - 1] = 0;
            memcpy(done, line, len);
            len = 0;
        }
    }
    pthread_mutex_unlock(&lock);
    if (done[0] && log_fn)
        log_fn(level, done);                   /* (not holding the lock: it may log itself) */
    (void)avcl;
}

void reelcore_set_log(void (*fn)(int level, const char *line), int verbose)
{
    log_fn = fn;
    if (fn) {
        av_log_set_level(verbose ? AV_LOG_VERBOSE : AV_LOG_INFO);
        av_log_set_callback(log_callback);
    } else {
        av_log_set_level(AV_LOG_INFO);
        av_log_set_callback(av_log_default_callback);
    }
}

int reelcore_info(const ReelCore *v, char *buf, int size)
{
    if (!v->ready)
        return snprintf(buf, size, "opening");
    const AVCodecParameters *vp = v->vst->codecpar;
    int n = snprintf(buf, size, "%s %dx%d", avcodec_get_name(vp->codec_id), vp->width, vp->height);
    if (v->fps > 0 && n < size)
        n += snprintf(buf + n, size - n, ", %.3g fps", v->fps);
    if (v->as >= 0 && n < size) {
        const AVCodecParameters *ap = v->ast->codecpar;
        n += snprintf(buf + n, size - n, "; %s %d Hz, %d channel%s%s", avcodec_get_name(ap->codec_id),
                      ap->sample_rate, ap->ch_layout.nb_channels, ap->ch_layout.nb_channels == 1 ? "" : "s",
                      !v->dev ? " (no sound device" : v->stalled ? " (the sound device isn't playing: no sound)" : "");
        if (!v->dev && n < size)
            n += snprintf(buf + n, size - n, "%s%s)", v->audio_note[0] ? ": " : "", v->audio_note);
    } else if (n < size && v->audio_note[0])      /* sound in the file, but no device */
        n += snprintf(buf + n, size - n, "; no sound device: %s", v->audio_note);
    else if (n < size)
        n += snprintf(buf + n, size - n, "; no sound");
    if (v->fmt->iformat && n < size)
        n += snprintf(buf + n, size - n, "; %s", v->fmt->iformat->name);
    return n;
}

double reelcore_start_time(const ReelCore *v)
{
    return v->ready && v->fmt->start_time != AV_NOPTS_VALUE ? v->fmt->start_time / (double)AV_TIME_BASE : 0;
}

double reelcore_position(const ReelCore *v)
{
    double start;
    if (!v->ready)
        return 0;
    start = v->fmt->start_time != AV_NOPTS_VALUE ? v->fmt->start_time / (double)AV_TIME_BASE : 0;
    return v->cur ? v->cur_pts - start : 0;
}
int reelcore_paused(const ReelCore *v)       { return v->paused; }

void reelcore_set_loop(ReelCore *v, int on)
{
    if (on)
        v->flags |= REELCORE_LOOP;
    else
        v->flags &= ~REELCORE_LOOP;
}

void reelcore_set_volume(ReelCore *v, double volume)
{
    v->vol = av_clipd(volume, 0, 1);
#ifdef USE_SSB
    if (v->ssb && v->ssb_handle) {
        /* SharedSoundBuffer's own volume: heard at once, not after the
           0.5 s already queued */
        ssb_swi(SharedSoundBuffer_Volume, v->ssb_handle, ssb_volume_word(v), 0, NULL);
        return;
    }
#endif
    v->volume = (int)(v->vol * SDL_MIX_MAXVOLUME + 0.5);
}

double reelcore_volume(const ReelCore *v) { return v->vol; }

/* (A Wimp task that goes without the processor for longer than the sound
   queued hears a gap: a web browser busy with a page, Strada's report.
   reelcore_update tops the sound up to v->ahead; nothing else changes.) */
static double default_lead(const ReelCore *v)
{
#ifdef USE_SSB
    if (v->ssb || !v->dev)                 /* (not open yet: SharedSoundBuffer, as a rule) */
        return SSB_AHEAD;
#endif
    (void)v;
    return AUDIO_AHEAD;
}

double reelcore_set_audio_lead(ReelCore *v, double seconds)
{
    v->lead_asked = seconds > 0 ? av_clipd(seconds, REELCORE_LEAD_MIN, REELCORE_LEAD_MAX) : 0;
    if (v->dev)                            /* (else open_audio takes it) */
        v->ahead = v->lead_asked > 0 ? v->lead_asked : default_lead(v);
    return reelcore_audio_lead(v);
}

double reelcore_audio_lead(const ReelCore *v)
{
    return v->dev ? v->ahead : v->lead_asked > 0 ? v->lead_asked : default_lead(v);
}

/* ---------------------------------------------------------------- decode */

static double frame_pts(AVFrame *f, AVStream *st, double fallback)
{
    int64_t t = f->best_effort_timestamp;
    return t == AV_NOPTS_VALUE ? fallback : t * av_q2d(st->time_base);
}

/* ---- the HEVC block's frames (hevc_hwdec output_hw, devkit 0.2.8) ----
   They stay unconverted (AV_PIX_FMT_HEVCDEC, data[3] the hevcdec_frame)
   until shown: reelcore_draw_yuv420 converts the one shown straight into
   the overlay, halved for 4K. Anything else that wants the pixels (RGB
   drawing, deinterlacing or turning, stepping back) gets a YUV420P copy. */
static int hw_frame(const AVFrame *f)
{
#ifdef REELCORE_HEVCDEC
    return f && f->format == AV_PIX_FMT_HEVCDEC;
#else
    (void)f;
    return 0;
#endif
}

/* the picture's part of a frame: the block's frames keep their left and top
   crop (FFmpeg takes only the right and bottom off a hardware frame) */
static void frame_window(const AVFrame *f, int *x, int *y, int *w, int *h)
{
    int l = hw_frame(f) ? (int)f->crop_left : 0, t = hw_frame(f) ? (int)f->crop_top : 0;
    *x = l;
    *y = t;
    *w = f->width - l;
    *h = f->height - t;
}

/* a new YUV420P frame of the block's frame f (NULL if no memory) */
static AVFrame *hw_soft(const AVFrame *f)
{
#ifdef REELCORE_HEVCDEC
    const hevcdec_frame *hf = (const hevcdec_frame *)f->data[3];
    AVFrame *s = av_frame_alloc();
    int x, y, w, h;
    frame_window(f, &x, &y, &w, &h);
    if (!s)
        return NULL;
    s->format = AV_PIX_FMT_YUV420P;
    s->width = w;
    s->height = h;
    if (av_frame_get_buffer(s, 32) < 0 || av_frame_copy_props(s, f) < 0) {
        av_frame_free(&s);
        return NULL;
    }
    if (hevcdec_frame_to_i420(hevcdec_frame_decoder(hf), hf, s->data, s->linesize, x, y, w, h) != HEVCDEC_OK)
        av_frame_free(&s);                     /* (the picture can't be finished: the decoder stopped) */
    return s;
#else
    (void)f;
    return NULL;
#endif
}

/* ---- the HEVC block's pictures converted on a worker core ----
   With other cores (MWC), the block's frames waiting in the queue are
   converted ahead of their time on the converter thread, which runs on a
   worker core, rather than on this one when each is due (the main thread's
   biggest piece of work for 4K and 10-bit HEVC). On this thread a frame is
   prepared (hevcdec_frame_prepare, devkit 0.2.26: once the block is done
   with it; its cache cleaned by address, which reaches every core); the
   converter then converts it with the _only calls, which touch nothing of
   the decoder's, while this thread goes on decoding; then it is swapped
   into the queue as an ordinary 4:2:0 frame, drawn as the ARM's pictures
   are (the overlay, RGB, EGL, layers). Halved in the same pass when the
   last picture was drawn at half size or less (4K into an HD overlay).
   The job holds a reference to the block's frame, so hevc_hwdec can't
   give it to the block again meanwhile; the decoder isn't flushed or
   closed while one is converted (pre_stop). Without other cores, nothing
   of this happens. */
#ifdef REELCORE_HEVCDEC
enum { PRE_FREE, PRE_QUEUED, PRE_RUNNING, PRE_DONE, PRE_FAILED };
#define PRE_JOBS  ((int)(sizeof(((ReelCore *)0)->pre) / sizeof(((ReelCore *)0)->pre[0])))
/* The pictures waiting that are looked at, and the jobs that may be in
   hand: one a converter and one more. One converter wasn't enough for 4K
   10-bit at 60 fps (a halved picture about 18 ms, one due every 16.7:
   pictures fell due unconverted and the main thread converted them with
   the block busy, at twice the time; Multicore's mwc5 results). */
#define PRE_AHEAD(v) ((v)->pre_nth + 1)

/* (UnixLib: !Cores shows the converters by this name. Weak and declared
   here: the header has it only with _GNU_SOURCE) */
int pthread_setname_np(pthread_t thread, const char *name) __attribute__((weak));

static void *pre_thread(void *arg)
{
    ReelCore *v = arg;
    if (pthread_setname_np)
        pthread_setname_np(pthread_self(), "hevc-convert");
    pthread_mutex_lock(&v->pre_lock);
    for (;;) {
        struct PreJob *j = NULL;
        int x, y, w, h, r;
        for (int i = 0; i < PRE_JOBS; i++)  /* (the one due first: it may be due now, pre_due) */
            if (v->pre[i].state == PRE_QUEUED && (!j || v->pre[i].pts < j->pts))
                j = &v->pre[i];
        if (!j) {
            if (v->pre_quit)
                break;
            pthread_cond_wait(&v->pre_go, &v->pre_lock);
            continue;
        }
        j->state = PRE_RUNNING;
        pthread_mutex_unlock(&v->pre_lock);
        frame_window(j->hw, &x, &y, &w, &h);
        if (j->half)
            r = hevcdec_frame_to_i420_half_only((const hevcdec_frame *)j->hw->data[3], j->out->data, j->out->linesize,
                                                x, y, j->out->width, j->out->height);
        else
            r = hevcdec_frame_to_i420_only((const hevcdec_frame *)j->hw->data[3], j->out->data, j->out->linesize, x, y,
                                           w, h);
        pthread_mutex_lock(&v->pre_lock);
        j->state = r == HEVCDEC_OK ? PRE_DONE : PRE_FAILED;
        pthread_cond_broadcast(&v->pre_done);
    }
    pthread_mutex_unlock(&v->pre_lock);
    return NULL;
}

static int pre_on(const ReelCore *v)
{
    return v->hb && !v->hb_failed && !v->pre_cant && v->vst &&
           converters_for(v->fps, v->vst->codecpar->width, v->vst->codecpar->height);
}

/* the job converting F (the block's frame), or NULL */
static struct PreJob *pre_job_of(ReelCore *v, const AVFrame *f)
{
    for (int i = 0; i < PRE_JOBS; i++)
        if (v->pre[i].state != PRE_FREE && v->pre[i].hw->data[3] == f->data[3])
            return &v->pre[i];
    return NULL;
}

static void pre_free_job(struct PreJob *j)
{
    av_frame_free(&j->hw);
    av_frame_free(&j->out);
    j->state = PRE_FREE;
}

/* Waits for a job to finish (pre_lock held), keeping the HEVC block
   going meanwhile: it starts its next phase only when this thread calls
   into hevcdec (the _only conversions don't), so a plain wait left it
   idle for as long as a conversion took. Reel mwc7 on the Pi, 4K 10-bit
   60p: no pictures ever got ahead, so each arrived due and was converted
   here. So every PRE_POLL_NS without a job finishing, the first picture
   waiting is looked at (hevcdec_frame_done), which starts the next phase
   if one has finished. */
#define PRE_POLL_NS 1000000
static void pre_wait(ReelCore *v)
{
    const hevcdec_frame *hf = v->qn && hw_frame(v->q[0]) ? (const hevcdec_frame *)v->q[0]->data[3] : NULL;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += PRE_POLL_NS;
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }
    if (pthread_cond_timedwait(&v->pre_done, &v->pre_lock, &ts) == ETIMEDOUT && hf) {
        pthread_mutex_unlock(&v->pre_lock);
        hevcdec_frame_done(hevcdec_frame_decoder(hf), hf);
        v->pre_polls++;
        pthread_mutex_lock(&v->pre_lock);
    }
}

/* The finished jobs' pictures into the queue, in place of the block's
   frames (a frame no longer waiting: its picture dropped). With WAIT, the
   first picture waiting, if it's being converted, is waited for: it's due. */
static void pre_collect(ReelCore *v, int wait)
{
    if (!v->pre_started)
        return;
    pthread_mutex_lock(&v->pre_lock);
    for (;;) {
        struct PreJob *head;
        for (int i = 0; i < PRE_JOBS; i++) {
            struct PreJob *j = &v->pre[i];
            int q = -1;
            if (j->state != PRE_DONE && j->state != PRE_FAILED)
                continue;
            for (int k = 0; k < v->qn && q < 0; k++)
                if (hw_frame(v->q[k]) && v->q[k]->data[3] == j->hw->data[3])
                    q = k;
            if (j->state == PRE_DONE && q >= 0) {
                av_frame_free(&v->q[q]);
                v->q[q] = j->out;           /* (its timestamps and colours: the block's frame's) */
                j->out = NULL;
                v->pre_converted++;
            }
            pre_free_job(j);              /* (failed: the block's frame stays, converted when shown) */
        }
        head = wait && v->qn && hw_frame(v->q[0]) ? pre_job_of(v, v->q[0]) : NULL;
        if (!head)
            break;
        pre_wait(v);
    }
    pthread_mutex_unlock(&v->pre_lock);
}

/* (the pool's allocator: counted, so the log shows memory is used again) */
static AVBufferRef *pre_pool_alloc(void *opaque, size_t size)
{
    ((ReelCore *)opaque)->pre_pool_made++;
    return av_buffer_alloc(size);
}

/* A W x H YUV420P frame for a converted picture, its memory from the pool:
   a new 3-12 MB block each picture went to and from the heap, every 16 ms
   at 60 fps, and with it possibly memory given back to RISC OS and claimed
   again (pages moved, which MWC's own bookkeeping has to follow). Reel
   mwc9 on the Pi: 4K 10-bit 60p fell from 50 to 11 a second in cycles
   with any number of converters, and held 60 with none. */
static AVFrame *pre_out(ReelCore *v, int w, int h)
{
    AVFrame *out = av_frame_alloc();
    int size = av_image_get_buffer_size(AV_PIX_FMT_YUV420P, w, h, 32);
    if (!out || size <= 0)
        goto fail;
    if (!v->pre_pool || v->pre_pool_size != size) {
        av_buffer_pool_uninit(&v->pre_pool);   /* (its buffers still out go when they're let go) */
        if (!(v->pre_pool = av_buffer_pool_init2(size, v, pre_pool_alloc, NULL)))
            goto fail;
        v->pre_pool_size = size;
    }
    out->format = AV_PIX_FMT_YUV420P;
    out->width = w;
    out->height = h;
    if (!(out->buf[0] = av_buffer_pool_get(v->pre_pool)) ||
        av_image_fill_arrays(out->data, out->linesize, out->buf[0]->data, AV_PIX_FMT_YUV420P, w, h, 32) < 0)
        goto fail;
    return out;
fail:
    av_frame_free(&out);
    return NULL;
}

/* The picture due is the block's, decoded, and only a converter's to
   finish (fill may go on giving the block packets meanwhile): not when
   the block hasn't finished it, the next picture is due too, or it's
   late */
static int pre_converting_due(ReelCore *v)
{
    const hevcdec_frame *hf;
    if (!pre_on(v) || !v->qn || !hw_frame(v->q[0]))
        return 0;
    if ((v->qn > 1 && v->qpts[1] <= clock_now(v) + 0.005) || v->qpts[0] < clock_now(v) - late_tol(v))
        return 0;                         /* (another due too, or it's late: decoding more only makes more late) */
    hf = (const hevcdec_frame *)v->q[0]->data[3];
    return hevcdec_frame_done(hevcdec_frame_decoder(hf), hf);
}

/* The converters started (the first time): 0, or -1 if none could be */
static int pre_start(ReelCore *v)
{
    int want = cores - 1 > 3 ? 3 : cores - 1;     /* a converter a worker core */
    if (hevc_converters > 0 && want > hevc_converters)
        want = hevc_converters;               /* (fewer asked for: Multicore's mwc8, the block slowed by the
                                                 converters' memory traffic at 4K 10-bit 60p) */
    if (v->pre_started)
        return 0;
    if (pthread_mutex_init(&v->pre_lock, NULL) || pthread_cond_init(&v->pre_go, NULL) ||
        pthread_cond_init(&v->pre_done, NULL)) {
        v->pre_cant = 1;
        return -1;
    }
    v->pre_quit = 0;
    own_threads(1);                       /* (reelcore_use_cores_decoding: ours, onto the workers) */
    for (v->pre_nth = 0; v->pre_nth < want; v->pre_nth++)
        if (pthread_create(&v->pre_th[v->pre_nth], NULL, pre_thread, v) != 0)
            break;
    own_threads(0);
    v->pre_started = v->pre_nth > 0;
    if (!v->pre_started) {
        v->pre_cant = 1;
        pthread_mutex_destroy(&v->pre_lock);
        pthread_cond_destroy(&v->pre_go);
        pthread_cond_destroy(&v->pre_done);
        return -1;
    }
    return 0;
}

/* The K'th picture waiting, the block's frame, prepared and given to a
   converter: 1; 0 if every job is in hand; -2 if the block isn't done
   with it yet; -1 if it can't be (being converted already, failed, no
   memory: converted when shown, if it comes to that) */
static int pre_submit_one(ReelCore *v, int k)
{
    AVFrame *f = v->q[k], *out;
    const hevcdec_frame *hf;
    struct PreJob *j = NULL;
    int x, y, w, h, half, busy = 0;
    if (!hw_frame(f) || pre_start(v) < 0)
        return -1;
    pthread_mutex_lock(&v->pre_lock);
    if (pre_job_of(v, f))
        busy = 1;
    else
        for (int i = 0; i < PRE_AHEAD(v) && i < PRE_JOBS && !j; i++)
            if (v->pre[i].state == PRE_FREE)
                j = &v->pre[i];
    pthread_mutex_unlock(&v->pre_lock);
    if (busy)
        return -1;
    if (!j)
        return 0;
    hf = (const hevcdec_frame *)f->data[3];
    switch (hevcdec_frame_prepare(hevcdec_frame_decoder(hf), hf)) {
    case 1:
        break;
    case 0:
        return -2;                        /* (not decoded yet: later) */
    default:
        return -1;                        /* (failed: converted when shown) */
    }
    frame_window(f, &x, &y, &w, &h);
    /* halved, as the last picture was drawn at half size or less */
    half = v->conv_w > 0 && v->conv_w * 2 <= w && v->conv_h * 2 <= h && !(x & 3) && !(y & 1) && w >= 8 && h >= 4;
    if (!(out = pre_out(v, half ? w / 2 : w, half ? h / 2 : h)))
        return -1;
    if (av_frame_copy_props(out, f) < 0) {
        av_frame_free(&out);
        return -1;
    }
    v->pre_dec = hevcdec_frame_decoder(hf);
    if (half) {                           /* the video's own size, for reelcore_frame_size */
        av_buffer_unref(&out->opaque_ref);
        if ((out->opaque_ref = av_buffer_allocz(sizeof(int) * 2)) != NULL) {
            ((int *)out->opaque_ref->data)[0] = w;
            ((int *)out->opaque_ref->data)[1] = h;
        }
    }
    pthread_mutex_lock(&v->pre_lock);
    j->hw = av_frame_clone(f);
    j->out = out;
    j->half = half;
    j->pts = v->qpts[k];
    j->state = j->hw ? PRE_QUEUED : PRE_FREE;
    if (!j->hw)
        av_frame_free(&j->out);
    pthread_cond_signal(&v->pre_go);
    pthread_mutex_unlock(&v->pre_lock);
    return j->hw ? 1 : -1;
}

/* The pictures waiting that are the block's frames, in the order they're
   due, given to the converters while there are jobs free. All of the
   queue is looked at, not only its first few: with more kept ahead
   (HB_PRE_AHEAD), the first are often converted already. */
static void pre_submit(ReelCore *v)
{
    if (!pre_on(v))
        return;
    for (int k = 0; k < v->qn; k++)
        if (pre_submit_one(v, k) == 0)
            break;                        /* (every job in hand; not decoded yet: looked at again later) */
}

/* The first picture waiting is due. With the converters on, a block's
   frame not yet converted is given to one now (first, pre_thread) and
   waited for, rather than converted on this thread: with the block busy
   that took 30-45 ms at 4K 10-bit, kept this core at 92% and the queue
   from ever getting ahead, so the converters starved (Multicore's mwc6
   results). If every job is in hand, one finishing is waited for. One
   the block hasn't finished (a picture that reached the queue already
   due: mwc7, 4K 10-bit 60p) is waited for from the block, then given to
   a converter, rather than converted here with the block busy, which
   waited for it all the same. Only a frame that can't be given (failed,
   no memory) is left to this thread. */
static void pre_due_once(ReelCore *v);
static void pre_due(ReelCore *v)
{
    int64_t t;
    if (!pre_on(v))
        return;
    t = av_gettime_relative();
    pre_due_once(v);
    v->pre_due_us += av_gettime_relative() - t;
}

static void pre_due_once(ReelCore *v)
{
    int waited = 0;
    for (int tries = 0; tries < 2 * PRE_JOBS; tries++) {
        int r;
        pre_collect(v, 1);                /* (being converted: waited for) */
        if (!v->qn || !hw_frame(v->q[0]))
            return;
        r = pre_submit_one(v, 0);
        if (r == -2 && !waited) {         /* the block still at it */
            hevcdec_frame *hf = (hevcdec_frame *)v->q[0]->data[3];
            waited = 1;
            v->pre_block_waits++;
            if (hevcdec_frame_wait(hevcdec_frame_decoder(hf), hf) != HEVCDEC_OK)
                return;                   /* (failed: converted, or not, when shown) */
            continue;
        }
        if (r < 0)
            return;
        if (r == 0) {                     /* every job in hand: wait for one */
            pthread_mutex_lock(&v->pre_lock);
            for (;;) {
                int ready = 0;
                for (int i = 0; i < PRE_AHEAD(v) && i < PRE_JOBS; i++)
                    ready |= v->pre[i].state == PRE_FREE || v->pre[i].state == PRE_DONE ||
                             v->pre[i].state == PRE_FAILED;
                if (ready)
                    break;
                pre_wait(v);
            }
            pthread_mutex_unlock(&v->pre_lock);
        }
    }
}

/* Every job finished and its picture dropped: before the decoder is
   flushed or closed (nothing of the block's may be in use then) */
static void pre_stop(ReelCore *v)
{
    v->pre_dec = NULL;                    /* (the decoder may go now) */
    if (!v->pre_started)
        return;
    pthread_mutex_lock(&v->pre_lock);
    for (int i = 0; i < PRE_JOBS; i++) {
        while (v->pre[i].state == PRE_QUEUED || v->pre[i].state == PRE_RUNNING)
            pthread_cond_wait(&v->pre_done, &v->pre_lock);
        if (v->pre[i].state != PRE_FREE)
            pre_free_job(&v->pre[i]);
    }
    pthread_mutex_unlock(&v->pre_lock);
}

/* pre_stop, and the converter thread ended (reelcore_close) */
static void pre_close(ReelCore *v)
{
    if (!v->pre_started)
        return;
    pre_stop(v);
    pthread_mutex_lock(&v->pre_lock);
    v->pre_quit = 1;
    pthread_cond_broadcast(&v->pre_go);
    pthread_mutex_unlock(&v->pre_lock);
    for (int i = 0; i < v->pre_nth; i++)
        pthread_join(v->pre_th[i], NULL);
    v->pre_nth = 0;
    pthread_mutex_destroy(&v->pre_lock);
    pthread_cond_destroy(&v->pre_go);
    pthread_cond_destroy(&v->pre_done);
    v->pre_started = 0;
    av_buffer_pool_uninit(&v->pre_pool);
}
#else
static int pre_on(const ReelCore *v) { (void)v; return 0; }
static int pre_converting_due(ReelCore *v) { (void)v; return 0; }
static void pre_collect(ReelCore *v, int wait) { (void)v; (void)wait; }
static void pre_submit(ReelCore *v) { (void)v; }
static void pre_due(ReelCore *v) { (void)v; }
static void pre_stop(ReelCore *v) { (void)v; }
static void pre_close(ReelCore *v) { (void)v; }
#endif

/* 10-bit video decoded on the ARM (HEVC Main 10 without the block, VP9
   profile 2, AV1 10-bit) narrowed to 8 bits once a picture, in NEON, so
   everything after (the overlay copy, halving, NEON RGB) is the 8-bit
   path: swscale did it in C, 8-13 ms a 1080p picture. The same bytes as
   swscale's own 10 to 8-bit copy (planarCopyWrapper, limited range, its
   ordered dither: (s + d) >> 2, d from a 2x2 pattern by row and column).
   vld1.16 needs 2-byte aligned addresses: the planes and pitches are. */
static const uint16_t narrow_dither[2][8] = { { 1, 2, 1, 2, 1, 2, 1, 2 }, { 3, 0, 3, 0, 3, 0, 3, 0 } };

/* One plane: w x h 10-bit samples at src (pitch in samples) to 8 at dst */
void reelcore_narrow10_plane(uint8_t *dst, int dpitch, const uint16_t *src, int spitch, int w, int h)
{
    for (int y = 0; y < h; y++) {
        const uint16_t *s = src + (ptrdiff_t)y * spitch, *dt = narrow_dither[y & 1];
        uint8_t *d = dst + (ptrdiff_t)y * dpitch;
        int x = 0;
#ifdef REELCORE_NEON
        uint16x8_t dv = vld1q_u16(dt);
        for (; x + 8 <= w; x += 8)
            vst1_u8(d + x, vqshrn_n_u16(vaddq_u16(vld1q_u16(s + x), dv), 2));   /* (s + d) >> 2, at most 255 */
#endif
        for (; x < w; x++) {
            unsigned n = (s[x] + dt[x & 7]) >> 2;
            d[x] = (uint8_t)(n - (n >> 8));
        }
    }
}

static enum AVPixelFormat narrow_to(int format)
{
    return format == AV_PIX_FMT_YUV420P10LE ? AV_PIX_FMT_YUV420P :
           format == AV_PIX_FMT_YUV422P10LE ? AV_PIX_FMT_YUV422P :
           format == AV_PIX_FMT_YUV444P10LE ? AV_PIX_FMT_YUV444P : AV_PIX_FMT_NONE;
}

static AVFrame *narrow_frame(ReelCore *v, const AVFrame *f)
{
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f->format);
    AVFrame *n = v->narrow_spare;
    v->narrow_spare = NULL;
    if (n && (n->format != narrow_to(f->format) || n->width != f->width || n->height != f->height ||
              !av_frame_is_writable(n)))
        av_frame_free(&n);                   /* (a different size: made afresh) */
    if (!n) {
        if (!(n = av_frame_alloc()))
            return NULL;
        n->format = narrow_to(f->format);
        n->width = f->width;
        n->height = f->height;
        if (av_frame_get_buffer(n, 0) < 0) {
            av_frame_free(&n);
            return NULL;
        }
    }
    while (n->nb_side_data)                  /* (a reused one: its last picture's go, or they'd pile up) */
        av_frame_remove_side_data(n, n->side_data[0]->type);
    av_dict_free(&n->metadata);
    if (av_frame_copy_props(n, f) < 0) {
        av_frame_free(&n);
        return NULL;
    }
    v->narrowed++;
    for (int p = 0; p < 3; p++)
        reelcore_narrow10_plane(n->data[p], n->linesize[p], (const uint16_t *)f->data[p], f->linesize[p] / 2,
                                p ? AV_CEIL_RSHIFT(f->width, d->log2_chroma_w) : f->width,
                                p ? AV_CEIL_RSHIFT(f->height, d->log2_chroma_h) : f->height);
    return n;
}

/* the current frame with its pixels (the block's converted once, a 10-bit
   one narrowed once, and kept until the frame changes); NULL if none */
static AVFrame *cur_frame(ReelCore *v)
{
    int narrow = v->cur && !hw_frame(v->cur) && narrow_to(v->cur->format) != AV_PIX_FMT_NONE;
    if (!hw_frame(v->cur) && !narrow)
        return v->cur;
    if (!v->cur_soft) {
        v->cur_soft = narrow ? narrow_frame(v, v->cur) : hw_soft(v->cur);
        v->soft_narrowed = narrow && v->cur_soft;
    }
    return v->cur_soft || hw_frame(v->cur) ? v->cur_soft : v->cur;   /* (no memory: as it is) */
}

/* the current frame changed: its copy goes (a narrowed one's memory kept
   for the next: 3 MB a 1080p picture not allocated each time) */
static void cur_changed(ReelCore *v)
{
    if (v->cur_soft && v->soft_narrowed && !v->narrow_spare) {
        v->narrow_spare = v->cur_soft;
        v->cur_soft = NULL;
    }
    av_frame_free(&v->cur_soft);
    v->soft_narrowed = 0;
}

static void hist_push(ReelCore *v, AVFrame *f, double pts)
{
    /* (the block's frames as copies: hevcdec's frames are kept for the
       pictures to come) */
    AVFrame *c = hw_frame(f) ? hw_soft(f) : av_frame_clone(f);
    if (!c)
        return;
    if (v->hist_n == HIST_N) {            /* the oldest goes */
        av_frame_free(&v->hist[0]);
        memmove(v->hist, v->hist + 1, (HIST_N - 1) * sizeof(v->hist[0]));
        memmove(v->hist_pts, v->hist_pts + 1, (HIST_N - 1) * sizeof(v->hist_pts[0]));
        v->hist_n--;
    }
    v->hist[v->hist_n] = c;
    v->hist_pts[v->hist_n++] = pts;
}

static void hist_clear(ReelCore *v)
{
    for (int i = 0; i < v->hist_n; i++)
        av_frame_free(&v->hist[i]);
    v->hist_n = 0;
}

/* The decoder's own skipping (check_late), as it was before a seek */
static void skip_restore(ReelCore *v)
{
    v->seek_skip = 0;
    v->vdec->skip_frame = v->skipping == 2 ? AVDISCARD_NONKEY : v->skipping ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
}

/* Queues a picture (a new reference to f) to be shown at pts. */
static void queue_picture(ReelCore *v, AVFrame *f, double pts)
{
    if (v->seek_target >= 0) {
        if (pts < v->seek_target - 0.001) {
            if (v->bstep)
                hist_push(v, f, pts);     /* stepping back: the ones before, for the next steps */
            return;                       /* before the seek point */
        }
        v->seek_target = -1;
        v->bstep = 0;
        if (v->seek_skip)
            skip_restore(v);
    }
    if (v->qn == QMAX) {                  /* full: the oldest goes (receive_all stops short of this) */
        if (!v->q_overflow++)
            av_log(NULL, AV_LOG_WARNING, "reelcore: a picture pushed out of the full queue\n");
        av_frame_free(&v->q[0]);
        memmove(v->q, v->q + 1, (QMAX - 1) * sizeof(v->q[0]));
        memmove(v->qpts, v->qpts + 1, (QMAX - 1) * sizeof(v->qpts[0]));
        v->qn--;
    }
    v->q[v->qn] = av_frame_clone(f);
    v->qpts[v->qn] = pts;
    if (v->q[v->qn])
        v->qn++;
}

/* ---- deinterlacing: yadif ---- */

static void deint_close(ReelCore *v)
{
    avfilter_graph_free(&v->dgraph);
    v->din = v->dout = NULL;
    av_frame_free(&v->dframe);
}

/* buffer -> yadif (a picture a frame) -> buffersink, for f's size and
   format; times in microseconds. */
static int deint_graph(ReelCore *v, const AVFrame *f, int yadif)
{
    char args[200];
    AVFilterContext *y = NULL, *last;
    AVRational sar = f->sample_aspect_ratio.num ? f->sample_aspect_ratio : (AVRational){ 1, 1 };
    deint_close(v);
    if (!(v->dgraph = avfilter_graph_alloc()) || !(v->dframe = av_frame_alloc()))
        goto fail;
    /* one thread (a Wimp task on one core), or with other cores one a core:
       yadif then does a picture in that many bands at once (1080i decoded
       by the VideoCore is deinterlaced here, on the ARM) */
    v->dgraph->nb_threads = cores;
    snprintf(args, sizeof(args), "video_size=%dx%d:pix_fmt=%d:time_base=1/1000000:pixel_aspect=%d/%d",
             f->width, f->height, f->format, sar.num, sar.den);
    if (avfilter_graph_create_filter(&v->din, avfilter_get_by_name("buffer"), "in", args, NULL, v->dgraph) < 0)
        goto fail;
    last = v->din;
    if (yadif) {
        snprintf(args, sizeof(args), "mode=send_frame:parity=auto:deint=%s", v->deint == REELCORE_DEINT_ON ? "all" : "interlaced");
        if (avfilter_graph_create_filter(&y, avfilter_get_by_name("yadif"), "yadif", args, NULL, v->dgraph) < 0 ||
            avfilter_link(last, 0, y, 0) < 0)
            goto fail;
        last = y;
    }
    if (v->rot) {                         /* phone videos: turned as the file says */
        static const char *const names[2] = { "r1", "r2" };
        const char *f1 = v->rot == 180 ? "hflip" : "transpose", *f2 = v->rot == 180 ? "vflip" : NULL;
        const char *a1 = v->rot == 90 ? "dir=clock" : v->rot == 270 ? "dir=cclock" : NULL;
        for (int i = 0; i < 2; i++) {
            AVFilterContext *r = NULL;
            const char *fn = i ? f2 : f1;
            if (!fn)
                break;
            if (avfilter_graph_create_filter(&r, avfilter_get_by_name(fn), names[i], i ? NULL : a1, NULL, v->dgraph) < 0 ||
                avfilter_link(last, 0, r, 0) < 0)
                goto fail;
            last = r;
        }
    }
    if (avfilter_graph_create_filter(&v->dout, avfilter_get_by_name("buffersink"), "out", NULL, NULL, v->dgraph) < 0 ||
        avfilter_link(last, 0, v->dout, 0) < 0 || avfilter_graph_config(v->dgraph, NULL) < 0)
        goto fail;
    v->dg_w = f->width;
    v->dg_h = f->height;
    v->dg_fmt = f->format;
    v->dg_yadif = yadif;
    av_log(NULL, AV_LOG_VERBOSE, "reelcore: %s%s%s %dx%d %s\n",
           !yadif ? "" : v->deint == REELCORE_DEINT_ON ? "deinterlacing every picture (yadif)" : "deinterlacing interlaced pictures (yadif)",
           yadif && v->rot ? ", " : "", !v->rot ? "" : v->rot == 90 ? "turned 90 degrees clockwise" :
           v->rot == 180 ? "turned upside down" : "turned 90 degrees anticlockwise", f->width, f->height,
           av_get_pix_fmt_name(f->format));
    return 0;
fail:
    av_log(NULL, AV_LOG_WARNING, "reelcore: can't %s (%s); pictures are shown as they are\n",
           yadif ? "deinterlace" : "turn the picture", av_get_pix_fmt_name(f->format));
    deint_close(v);
    v->deint_failed = 1;
    return -1;
}

/* deint_graph, its threads (yadif's, with other cores) asked onto the
   worker cores as reelcore's own (own_threads) */
static int deint_open(ReelCore *v, const AVFrame *f, int yadif)
{
    int r;
    own_threads(cores > 1);
    r = deint_graph(v, f, yadif);
    own_threads(0);
    return r;
}

/* Queues what yadif has ready */
static void deint_drain(ReelCore *v)
{
    AVFrame *o = v->dframe;
    double tb = av_q2d(av_buffersink_get_time_base(v->dout));
    while (av_buffersink_get_frame(v->dout, o) >= 0) {
        queue_picture(v, o, o->pts * tb);
        if (v->dg_yadif)
            v->n_deint++;
        av_frame_unref(o);
    }
}

/* Gives yadif a picture (it gives back the one before: it needs the next
   to deinterlace). Returns -1 if the picture must be queued as it is. */
static int deint_feed(ReelCore *v, AVFrame *f, double pts, int yadif)
{
    int64_t t0 = av_gettime_relative(), keep_pts = f->pts;
    int ret;
    if ((!v->dgraph || f->width != v->dg_w || f->height != v->dg_h || f->format != v->dg_fmt ||
         yadif != v->dg_yadif) && deint_open(v, f, yadif) < 0)
        return -1;
    f->pts = llrint(pts * 1e6);
    ret = av_buffersrc_add_frame_flags(v->din, f, AV_BUFFERSRC_FLAG_KEEP_REF);
    f->pts = keep_pts;
    if (ret < 0)
        return -1;
    deint_drain(v);
    v->t_deint += av_gettime_relative() - t0;
    return 0;
}

static void got_video(ReelCore *v, AVFrame *f)
{
    double pts = frame_pts(f, v->vst,
                           v->qn ? v->qpts[v->qn - 1] + (v->fps > 0 ? 1 / v->fps : 0.04)
                                 : v->cur ? v->cur_pts : 0);
    v->n_decoded++;
    if (v->last_dec_pts > -1e8 && pts <= v->last_dec_pts)
        v->n_backwards++;
    v->last_dec_pts = pts;
    if (f->interlaced_frame)
        v->n_interlaced++;
    if (f->interlaced_frame)
        v->seen_interlaced = 1;
    /* AUTO: yadif from the first interlaced picture on; and the picture
       turned when the file says (both in one graph) */
    {
        int yadif = v->deint == REELCORE_DEINT_ON || (v->deint == REELCORE_DEINT_AUTO && v->seen_interlaced);
        if (!v->deint_failed && (yadif || v->rot)) {
            /* (the block's frames to the filters as copies) */
            AVFrame *soft = hw_frame(f) ? hw_soft(f) : NULL;
            int r = deint_feed(v, soft ? soft : f, pts, yadif);
            av_frame_free(&soft);
            if (r == 0)
                return;
        }
    }
    queue_picture(v, f, pts);
}

/* Gives the device sound (16-bit stereo at v->rate), at the volume set
   when SDL is the output (SharedSoundBuffer has its own volume). */
static void queue_sound(ReelCore *v, const uint8_t *data, int bytes)
{
    if (v->volume < SDL_MIX_MAXVOLUME) {
        av_fast_malloc(&v->mixbuf, &v->mixbuf_size, bytes);   /* (kept: not a malloc for each frame) */
        if (v->mixbuf) {
            memset(v->mixbuf, 0, bytes);       /* (SDL mixes into it) */
            SDL_MixAudioFormat(v->mixbuf, data, AUDIO_S16SYS, bytes, v->volume);
            aud_queue(v, v->mixbuf, bytes);
        } else
            v->mixbuf_size = 0;
    } else
        aud_queue(v, data, bytes);
}

/* ---- speed: the sound through atempo (same pitch) ---- */

static void tempo_close(ReelCore *v)
{
    avfilter_graph_free(&v->tempo);
    v->tempo_in = v->tempo_out = NULL;
    av_frame_free(&v->tempo_frame);
    av_frame_free(&v->tempo_feed_frame);
}

/* A graph abuffer -> atempo=speed -> abuffersink for 16-bit stereo at
   v->rate; none at speed 1. */
static int tempo_open(ReelCore *v)
{
    char args[160];
    AVFilterContext *t = NULL;
    tempo_close(v);
    if (v->speed == 1 || !v->rate)
        return 0;
    if (!(v->tempo = avfilter_graph_alloc()) || !(v->tempo_frame = av_frame_alloc()))
        goto fail;
    v->tempo->nb_threads = 1;             /* no threads of its own (a Wimp task) */
    snprintf(args, sizeof(args), "sample_rate=%d:sample_fmt=s16:channel_layout=stereo:time_base=1/%d",
             v->rate, v->rate);
    if (avfilter_graph_create_filter(&v->tempo_in, avfilter_get_by_name("abuffer"), "in", args, NULL, v->tempo) < 0)
        goto fail;
    snprintf(args, sizeof(args), "tempo=%.4f", v->speed);
    if (avfilter_graph_create_filter(&t, avfilter_get_by_name("atempo"), "tempo", args, NULL, v->tempo) < 0 ||
        avfilter_graph_create_filter(&v->tempo_out, avfilter_get_by_name("abuffersink"), "out", NULL, NULL, v->tempo) < 0 ||
        avfilter_link(v->tempo_in, 0, t, 0) < 0 || avfilter_link(t, 0, v->tempo_out, 0) < 0 ||
        avfilter_graph_config(v->tempo, NULL) < 0)
        goto fail;
    return 0;
fail:
    av_log(NULL, AV_LOG_WARNING, "reelcore: can't change the sound's speed; it plays at normal speed\n");
    tempo_close(v);
    return -1;
}

/* Takes what atempo has ready: each output sample is v->speed of the file. */
static void tempo_drain(ReelCore *v)
{
    AVFrame *o = v->tempo_frame;
    while (av_buffersink_get_frame(v->tempo_out, o) >= 0) {
        queue_sound(v, o->data[0], o->nb_samples * 4);
        v->audio_end += o->nb_samples / (double)v->rate * v->speed;
        av_frame_unref(o);
    }
}

static void tempo_feed(ReelCore *v, const uint8_t *data, int n)
{
    AVFrame *f = v->tempo_feed_frame ? v->tempo_feed_frame : (v->tempo_feed_frame = av_frame_alloc());
    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    if (!f)
        return;
    f->nb_samples = n;
    f->format = AV_SAMPLE_FMT_S16;
    f->sample_rate = v->rate;
    av_channel_layout_copy(&f->ch_layout, &stereo);
    if (av_frame_get_buffer(f, 0) >= 0) {
        memcpy(f->data[0], data, (size_t)n * 4);
        if (av_buffersrc_add_frame(v->tempo_in, f) >= 0)   /* (takes the data: f left empty) */
            tempo_drain(v);
    }
    av_frame_unref(f);
}

/* What v->swr was made for, for swr_follow's look at each frame */
static void swr_made(ReelCore *v, int rate, int fmt, const AVChannelLayout *layout)
{
    v->swr_in_rate = rate;
    v->swr_in_fmt = fmt;
    av_channel_layout_uninit(&v->swr_in_layout);
    if (av_channel_layout_copy(&v->swr_in_layout, layout) < 0)
        v->swr_in_rate = -1;               /* (no copy: made again at the next frame) */
}

/* The resampler made again when the sound changes part way (a DVB
   recording going from 5.1 to stereo at the adverts, or 48 to 44.1 kHz):
   it was set up once, from the decoder at the start, and then read planes
   the frames didn't have, or played them at the wrong speed. 0, or -1
   (the frame can't be played). */
static int swr_follow(ReelCore *v, const AVFrame *f)
{
    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    if (f->sample_rate <= 0 || f->ch_layout.nb_channels <= 0)
        return v->swr ? 0 : -1;            /* (nothing to go on: as it is) */
    if (!v->swr && f->sample_rate == v->swr_bad[0] && f->format == v->swr_bad[1] &&
        f->ch_layout.nb_channels == v->swr_bad[2])
        return -1;                         /* (what failed last time: not tried again each frame) */
    if (v->swr && v->swr_in_rate == f->sample_rate && v->swr_in_fmt == f->format &&
        !av_channel_layout_compare(&v->swr_in_layout, &f->ch_layout))
        return 0;                          /* (as made: swr_made, not av_opt_get each frame) */
    av_log(NULL, AV_LOG_VERBOSE, "reelcore: the sound changed to %d Hz, %d channels\n", f->sample_rate,
           f->ch_layout.nb_channels);
    if (swr_alloc_set_opts2(&v->swr, &stereo, AV_SAMPLE_FMT_S16, v->rate, &f->ch_layout, f->format, f->sample_rate, 0,
                            NULL) < 0 || swr_init(v->swr) < 0) {
        swr_free(&v->swr);                 /* (none: this frame not played; a different one tries again) */
        v->swr_bad[0] = f->sample_rate;
        v->swr_bad[1] = f->format;
        v->swr_bad[2] = f->ch_layout.nb_channels;
        return -1;
    }
    swr_made(v, f->sample_rate, f->format, &f->ch_layout);
    return 0;
}

static void got_audio(ReelCore *v, AVFrame *f)
{
    int out_max;
    int n, bytes;
    double pts = frame_pts(f, v->ast, v->audio_in >= 0 ? v->audio_in : 0);

    if (v->aseek_target >= 0) {
        if (pts + f->nb_samples / (double)f->sample_rate < v->aseek_target)
            return;                       /* before the seek point */
        v->aseek_target = -1;
    }
    v->audio_in = pts + f->nb_samples / (double)f->sample_rate;
    if (v->stalled || swr_follow(v, f) < 0)
        return;
    out_max = swr_get_out_samples(v->swr, f->nb_samples);
    if (out_max <= 0)
        return;
    av_fast_malloc(&v->abuf, (unsigned *)&v->abuf_size, out_max * 4);
    if (!v->abuf)
        return;
    n = swr_convert(v->swr, &v->abuf, out_max, (const uint8_t **)f->extended_data, f->nb_samples);
    if (n <= 0)
        return;
    bytes = n * 4;
    if (v->audio_end < 0)
        v->audio_end = pts;
    if (v->tempo)
        tempo_feed(v, v->abuf, n);
    else {
        queue_sound(v, v->abuf, bytes);
        v->audio_end += n / (double)v->rate;
    }
}

/* ---- a gap in the sound (a recording that lost some, a part without any)

   The sound is the clock, and it's counted by its samples: with nothing
   played for the gap, the pictures were as late as the gap was long from
   there on, until a seek. So silence is played for it, an AUDIO_GAP_STEP at
   a time as the sound queued runs low. The same where the sound starts
   later than the pictures, at the start or after a seek into a gap: the
   clock started with the first sound, and the pictures before it were all
   too late to be shown. */
#define AUDIO_GAP      0.15   /* seconds between the sound decoded and the next packet: a gap (a decoder can hold a
                                 frame back, under 0.1 s) */
#define AUDIO_GAP_STEP 0.05
#define AUDIO_GAP_SURE 10.0   /* longer than this, silence only if there are pictures in it; else both jump on
                                 (recordings joined, a clock set): the clock jumps too */

/* Pictures waiting to be decoded between FROM and TO */
static int pictures_between(const ReelCore *v, double from, double to)
{
    for (int i = 0; i < v->vpk_n; i++) {
        const AVPacket *p = v->vpk[(v->vpk_head + i) % v->vpk_cap];
        double t = p->pts == AV_NOPTS_VALUE ? -1 : p->pts * av_q2d(v->vst->time_base);
        if (t > from && t < to)
            return 1;
    }
    return 0;
}

/* Is there a gap before p, the next sound packet? Then gap_left is set (or
   the clock moved on). Not in AVI: its sound has no times, only a byte
   rate, wrong for VBR MP3. */
static int gap_before(ReelCore *v, const AVPacket *p)
{
    double pts, from = v->audio_in, gap;
    if (!v->dev || v->stalled || p->pts == AV_NOPTS_VALUE || !strcmp(actx(v)->iformat->name, "avi"))
        return 0;
    if (from < 0 || v->audio_end < 0) {        /* the first since the start, or a seek */
        if (v->duration <= 0 || v->afmt || v->fmt->start_time == AV_NOPTS_VALUE)
            return 0;                          /* (live, or its own input: aligned as they're read) */
        from = v->aseek_target >= 0 ? v->aseek_target : v->fmt->start_time / (double)AV_TIME_BASE;
    }
    pts = p->pts * av_q2d(v->ast->time_base);
    gap = pts - from;
    if (gap < AUDIO_GAP)
        return 0;
    if (v->audio_end < 0)
        v->audio_end = from;
    v->aseek_target = -1;
    if (gap > AUDIO_GAP_SURE && !pictures_between(v, from + 1, pts - 1)) {
        av_log(NULL, AV_LOG_INFO, "reelcore: the times jump on %.2f s at %.2f s: the clock too\n", gap, from);
        v->audio_end += gap;
        v->sm_valid = 0;
    } else {
        av_log(NULL, AV_LOG_INFO, "reelcore: no sound for %.2f s at %.2f s: silence\n", gap, from);
        v->gap_left = gap;
    }
    v->audio_in = pts;
    return 1;
}

/* A step of the gap's silence queued */
static void gap_feed(ReelCore *v)
{
    double t = FFMIN(v->gap_left, AUDIO_GAP_STEP);
    int n = (int)(t * v->rate + 0.5);
    v->gap_left -= t;
    if (n <= 0 || !v->dev || v->stalled) {     /* (the last bit; or no sound now: the timer is the clock) */
        v->gap_left = 0;
        return;
    }
    av_fast_malloc(&v->abuf, (unsigned *)&v->abuf_size, n * 4);
    if (!v->abuf)
        return;
    memset(v->abuf, 0, n * 4);
    if (v->tempo)
        tempo_feed(v, v->abuf, n);
    else {
        queue_sound(v, v->abuf, n * 4);
        v->audio_end += n / (double)v->rate;
    }
}

/* ---- video packets waiting to be decoded ---- */

/* A packet for the queues: one given back before, else a new one */
static AVPacket *pkt_take(ReelCore *v)
{
    return v->nspare_pkt ? v->spare_pkt[--v->nspare_pkt] : av_packet_alloc();
}

/* A packet done with: emptied and kept for pkt_take (up to SPARE_PACKETS) */
static void pkt_give_back(ReelCore *v, AVPacket **p)
{
    if (!*p)
        return;
    av_packet_unref(*p);
    if (v->nspare_pkt < SPARE_PACKETS) {
        v->spare_pkt[v->nspare_pkt++] = *p;
        *p = NULL;
    } else
        av_packet_free(p);
}

static void rate_note(ReelCore *v, const AVPacket *p);

static int vpk_push(ReelCore *v, AVPacket *pkt)
{
    AVPacket *p;
    rate_note(v, pkt);
    if (v->vpk_n == v->vpk_cap) {
        int cap = v->vpk_cap ? v->vpk_cap * 2 : 256;
        AVPacket **q = av_malloc_array(cap, sizeof(*q));
        if (!q)
            return -1;
        for (int i = 0; i < v->vpk_n; i++)
            q[i] = v->vpk[(v->vpk_head + i) % v->vpk_cap];
        av_free(v->vpk);
        v->vpk = q;
        v->vpk_cap = cap;
        v->vpk_head = 0;
    }
    if (!(p = pkt_take(v)))
        return -1;
    av_packet_move_ref(p, pkt);
    v->vpk[(v->vpk_head + v->vpk_n) % v->vpk_cap] = p;
    v->vpk_n++;
    v->vpk_bytes += p->size;
    return 0;
}

static int rate_cmp(const void *a, const void *b)
{
    double d = *(const double *)a - *(const double *)b;
    return d < 0 ? -1 : d > 0;
}

/* The picture rate follows the stream's: iPlayer's goes from 25 a second to
   50 in one stream, and v->fps (how many pictures to keep ahead, and what
   counts as late) stayed at 25 (Strada, 24 Dec 2026). From the times of the
   last RATE_PKTS packets, in order, without the first and last few (pictures
   still to come between them): a steady rate more than RATE_CHANGE from
   v->fps replaces it. Not steady (a phone's video, a join, both rates in
   there): left alone. Nor for interlaced video, whose packets may be fields. */
static void rate_note(ReelCore *v, const AVPacket *p)
{
    enum { EDGE = 4, LAST = RATE_PKTS - 1 - EDGE };
    double t[RATE_PKTS], step, rate, lo = 1e9, hi = 0;
    int order = v->vst->codecpar->field_order;
    if (p->pts == AV_NOPTS_VALUE || v->seen_interlaced || (order != AV_FIELD_UNKNOWN && order != AV_FIELD_PROGRESSIVE))
        return;
    v->rate_pts[v->rate_n++ % RATE_PKTS] = p->pts * av_q2d(v->vst->time_base);
    if (v->rate_n < RATE_PKTS)
        return;
    memcpy(t, v->rate_pts, sizeof(t));
    qsort(t, RATE_PKTS, sizeof(t[0]), rate_cmp);
    step = (t[LAST] - t[EDGE]) / (LAST - EDGE);
    for (int i = EDGE; i < LAST; i++) {
        lo = FFMIN(lo, t[i + 1] - t[i]);
        hi = FFMAX(hi, t[i + 1] - t[i]);
    }
    if (step < 1 / 300.0 || step > 1 || lo < step * 0.75 || hi > step * 1.25)
        return;
    rate = 1 / step;
    if (fabs(rate - rint(rate)) < rate * 0.005)
        rate = rint(rate);                 /* (milliseconds, in Matroska) */
    if (v->fps > 0 && fabs(rate / v->fps - 1) < RATE_CHANGE)
        return;
    av_log(NULL, AV_LOG_VERBOSE, "reelcore: %.4g pictures a second now (the stream said %.4g)\n", rate, v->fps);
    v->fps = rate;
}

static AVPacket *vpk_pop(ReelCore *v)
{
    AVPacket *p;
    if (!v->vpk_n)
        return NULL;
    p = v->vpk[v->vpk_head];
    v->vpk_head = (v->vpk_head + 1) % v->vpk_cap;
    v->vpk_n--;
    v->vpk_bytes -= p->size;
    return p;
}

/* p back at the head (a decoder that couldn't take it yet) */
static void vpk_unpop(ReelCore *v, AVPacket *p)
{
    v->vpk_head = (v->vpk_head + v->vpk_cap - 1) % v->vpk_cap;
    v->vpk[v->vpk_head] = p;
    v->vpk_n++;
    v->vpk_bytes += p->size;
}

static void vpk_clear(ReelCore *v)
{
    AVPacket *p;
    while ((p = vpk_pop(v)) != NULL)
        pkt_give_back(v, &p);
    v->vpk_head = 0;
}

static int apk_push(ReelCore *v, AVPacket *pkt)
{
    AVPacket *p;
    if (v->apk_n == v->apk_cap) {
        int cap = v->apk_cap ? v->apk_cap * 2 : 256;
        AVPacket **q = av_malloc_array(cap, sizeof(*q));
        if (!q)
            return -1;
        for (int i = 0; i < v->apk_n; i++)
            q[i] = v->apk[(v->apk_head + i) % v->apk_cap];
        av_free(v->apk);
        v->apk = q;
        v->apk_cap = cap;
        v->apk_head = 0;
    }
    if (!(p = pkt_take(v)))
        return -1;
    av_packet_move_ref(p, pkt);
    v->apk[(v->apk_head + v->apk_n) % v->apk_cap] = p;
    v->apk_n++;
    v->apk_bytes += p->size;
    return 0;
}

static AVPacket *apk_pop(ReelCore *v)
{
    AVPacket *p;
    if (!v->apk_n)
        return NULL;
    p = v->apk[v->apk_head];
    v->apk_head = (v->apk_head + 1) % v->apk_cap;
    v->apk_n--;
    v->apk_bytes -= p->size;
    return p;
}

static void apk_clear(ReelCore *v)
{
    AVPacket *p;
    while ((p = apk_pop(v)) != NULL)
        pkt_give_back(v, &p);
    v->apk_head = 0;
}

static int decode(ReelCore *v, AVCodecContext *dec, AVPacket *pkt, int video);

/* The sound waits for the first picture, at the start and after a seek. It's
   the clock: a place far from a key frame took the ARMX6's VPU 5 s to get to,
   the sound played on meanwhile, and the pictures from there were all late
   (an A-B repeat was past B by then, went back, and showed nothing). Not for
   ever: a video whose pictures don't come still has its sound. */
static int sound_held(ReelCore *v)
{
    int64_t now;
    if (!v->need_first || v->eof_video || !v->dev || v->stalled)
        return 0;
    now = av_gettime_relative();
    if (!v->hold_t0)
        v->hold_t0 = now;
    return now - v->hold_t0 < (int64_t)(SOUND_HOLD_MAX * 1e6);
}

/* Sound packets decoded while the sound queued is short of v->ahead (all
   of them with no device, or a stalled one); at the end, the decoder's
   flush once they're done */
static void audio_drain(ReelCore *v)
{
    AVPacket *p;
    if (!v->adec || sound_held(v))
        return;
    while (v->apk_n && (!v->dev || v->stalled || queued_audio_est(v) < v->ahead)) {
        if (v->gap_left > 0) {
            gap_feed(v);
            continue;
        }
        if (gap_before(v, v->apk[v->apk_head]) || (p = apk_pop(v)) == NULL)
            continue;
        decode(v, v->adec, p, 0);
        pkt_give_back(v, &p);
    }
    if (v->eof_demux && !v->apk_n && !v->aflushed) {
        v->aflushed = 1;
        decode(v, v->adec, NULL, 0);
    }
}

static int decode_frames(ReelCore *v, AVCodecContext *dec, AVPacket *pkt, int video);

/* Sends pkt (NULL = flush) to a decoder and takes all it gives back. */
static int decode(ReelCore *v, AVCodecContext *dec, AVPacket *pkt, int video)
{
    int64_t t0 = av_gettime_relative();
    unsigned n0 = v->n_decoded;
    int taken = decode_frames(v, dec, pkt, video);
    if (video) {
        int64_t t = av_gettime_relative() - t0;
        v->t_decode += t;
        /* the recent time a picture takes (not on the way to a seek's
           picture, nor while frames are skipped: those are cheap) */
        if (pkt && v->n_decoded == n0 + 1 && !v->need_first && v->seek_target < 0 && !v->skipping)
            v->dec_avg = v->dec_avg > 0 ? v->dec_avg * 0.9 + t / 1e6 * 0.1 : t / 1e6;
    } else
        v->t_audio += av_gettime_relative() - t0;
    return taken;
}

/* The VideoCore's pictures taken at most: those wanted ahead and one
   more, so that what reelcore holds fits the decoder's buffers (see
   open_video_decoder); the rest wait in the decoder. */
static int pics_wanted(const ReelCore *v);
static int vc_room(const ReelCore *v)
{
    int n = pics_wanted(v) + 1;
    return n < QROOM ? n : QROOM;
}

/* Takes every frame the decoder has: 1 at the end of the stream, 0 when it
   wants more input, 2 when the pictures waiting are QROOM (the rest are
   left in the decoder, v->vmore: the VideoCore gives them in bursts), or a
   decoder error */
static int receive_all(ReelCore *v, AVCodecContext *dec, int video)
{
    if (video)
        v->vmore = 0;
    for (;;) {
        int ret;
        rgb_advance(v);                    /* (the IPU's next tile started, while decoding goes on) */
        if (video && v->qn >= (v->vc || v->hb ? vc_room(v) : QROOM)) {
            v->vmore = 1;
            return 2;
        }
        ret = avcodec_receive_frame(dec, v->frame);
        if (ret == AVERROR_EOF) {
            if (video) {
                if (v->dgraph && av_buffersrc_add_frame(v->din, NULL) >= 0)
                    deint_drain(v);       /* the last picture yadif held */
                v->eof_video = 1;
            } else {
                v->eof_audio = 1;
                if (v->tempo && av_buffersrc_add_frame(v->tempo_in, NULL) >= 0)
                    tempo_drain(v);       /* what atempo still holds */
                if (v->dev && !v->stalled)
                    aud_flush(v);
            }
            return 1;
        }
        if (ret == AVERROR(EAGAIN)) {
            if (video && v->vc_vpu && v->vflushed)
                v->vmore = 1;    /* (the end sent, the VPU not done: looked at again) */
            return 0;
        }
        if (ret < 0)
            return ret;
        if (video) got_video(v, v->frame); else got_audio(v, v->frame);
        av_frame_unref(v->frame);
    }
}

/* 1 if the decoder took pkt, 0 if it's to be sent again later (its input
   full and the pictures waiting are QROOM, or its input still full after
   16 tries; the ARMX6's VPU, which doesn't wait, after one) */
static int decode_frames(ReelCore *v, AVCodecContext *dec, AVPacket *pkt, int video)
{
    int ret, r = 0;
    if (video && v->vmore && !v->feeding && (r = receive_all(v, dec, video)) == 2)
        return 0;                          /* still full: nothing sent */
    {
        int64_t ts = av_gettime_relative();
        ret = r ? 0 : avcodec_send_packet(dec, pkt);
        if (video)
            v->t_send += av_gettime_relative() - ts;
    }
    /* A decoder whose input is full (the VideoCore's) refuses the packet
       for now: take its frames, then the packet again (the ARM's decoders
       always take it) */
    for (int tries = 0; !r && ret == AVERROR(EAGAIN) && tries < (v->vc_vpu ? 1 : 16); tries++) {
        if ((r = receive_all(v, dec, video)) != 0)
            break;
        {
            int64_t ts = av_gettime_relative();
            ret = avcodec_send_packet(dec, pkt);
            if (video)
                v->t_send += av_gettime_relative() - ts;
        }
    }
    if (ret == AVERROR(EAGAIN) && (r == 2 || (r == 0 && video)))
        return 0;                          /* kept for later: the queue full, or the decoder's input
                                              still full after 16 tries (it was taken as sent, and lost) */
    if (!r && (ret >= 0 || ret == AVERROR_EOF || ret == AVERROR(EAGAIN)))
        r = receive_all(v, dec, video);
    else if (!r && ret < 0)
        r = ret;                           /* (FFmpeg 5.1 runs a hardware decoder's receive_frame inside
                                              send_packet, and its error comes back from there) */
    if (r < 0 && video && v->vc && r == AVERROR_EXTERNAL && !v->vc_failed) {
        v->vc_failed = 1;                  /* switched at the next update: see hw_fallback */
        av_log(NULL, AV_LOG_WARNING, "reelcore: the %s failed: decoding on the ARM from here\n", v->vc_name);
    }
    /* hevc_hwdec: a raw stream it can't take is refused at its first
       picture (ENOSYS), and so is a change of depth part way */
    if (r < 0 && video && v->hb && (r == AVERROR_EXTERNAL || r == AVERROR(ENOSYS)) && !v->hb_failed) {
        v->hb_failed = 1;
        av_log(NULL, AV_LOG_WARNING, "reelcore: the HEVC block %s: decoding on the ARM from here\n",
               r == AVERROR(ENOSYS) ? "can't take this HEVC" : "failed");
    }
    return 1;
}

static void set_deblock(ReelCore *v);

/* Pictures decoding too slowly for the frame rate: deblocking off by
   itself before frames are skipped (4K, 4:4:4: about a quarter of the
   time); on again once decoding has plenty to spare. */
static void check_slow(ReelCore *v, double lag)
{
    double gap, now, off_for;
    if (v->fast == REELCORE_FAST_ON || (v->flags & REELCORE_NO_AUTOFAST) || v->paused)
        return;
    gap = 1.0 / ((v->fps > 0 ? v->fps : 25) * v->speed);
    now = av_gettime_relative() / 1e6;   /* (real time: the clock goes back at a loop or seek) */
    if (v->auto_fast_probe <= 0)
        v->auto_fast_probe = FAST_PROBE;
    if (!v->auto_fast) {
        if (v->dec_avg > gap * FAST_SLOW || (lag > LATE_FAST && v->dec_avg > gap * FAST_BUSY)) {
            if (v->auto_fast_spells && now - v->auto_fast_on_at < FAST_REGRET)
                v->auto_fast_probe = FFMIN(v->auto_fast_probe * 2, FAST_PROBE_MAX);   /* the try failed */
            v->auto_fast = 1;
            v->auto_fast_spells++;
            v->auto_fast_since = now;
            av_log(NULL, AV_LOG_VERBOSE, "reelcore: decoding too slowly (%.1f ms a picture of %.1f, %.2f s behind): "
                   "deblocking off\n", v->dec_avg * 1000, gap * 1000, lag);
            v->dec_avg *= 0.8;             /* (what it should come down to) */
            set_deblock(v);
        }
        return;
    }
    off_for = now - v->auto_fast_since;
    if (v->skipping || lag > LATE_OK || v->dec_avg <= 0)
        return;
    if ((v->dec_avg < gap * FAST_EASY && off_for > FAST_HOLD) ||
        (v->dec_avg < gap * FAST_SLOW && off_for > v->auto_fast_probe)) {
        int easy = v->dec_avg < gap * FAST_EASY;
        if (easy)
            v->auto_fast_probe = FAST_PROBE;
        v->auto_fast = 0;
        v->auto_fast_on_at = now;
        set_deblock(v);
        av_log(NULL, AV_LOG_VERBOSE, "reelcore: %s (%.1f ms a picture of %.1f): deblocking on\n",
               easy ? "decoding keeps up" : "trying", v->dec_avg * 1000, gap * 1000);
    }
}

/* The VideoCore decodes every frame whatever skip_frame says; the cost to
   the ARM is each picture's copy out of its memory, so the pictures that
   would only be skipped as late (or that come before a seek's) are given
   back to it uncopied: h264_vchiq's drop_before. hevc_hwdec has the same
   (devkit 0.2.7): its block decodes 4K far faster than the ARM converts,
   so only skip_frame nonref is used for it (hb_skip), never nonkey (which
   left it keyframes only). */
static void vc_drop(ReelCore *v)
{
    double before = -1;
    int64_t want = INT64_MIN;
    AVRational tb = v->vst->time_base;
    if (v->seek_target >= 0 && !v->bstep)
        before = v->seek_target - 0.001;     /* (queue_picture throws those away) */
    else if (!v->paused && v->cur && !v->need_first && v->seek_target < 0 && !v->slip) {
        before = clock_now(v) - 2.0 / (v->fps > 0 ? v->fps * (v->speed > 1 ? v->speed : 1) : 25);
#ifdef REELCORE_HEVCDEC
        /* The block's frames (output_hw) cost nothing until converted when
           shown, and one passed over in reelcore's queue costs nothing
           either; given back two pictures late, all but the odd one the
           block finished just in time were, while 0.08 s behind (its
           latency): 16-18 a second shown of the 30 or so the ARM can
           convert at 4K. Only those hopelessly late, then. */
        if (v->hb)
            before = clock_now(v) - HB_DROP_LATE;
#endif
    }
    if (before > 0 && tb.num > 0)
        want = (int64_t)floor(before / av_q2d(tb));
    if (want != v->vc_drop && av_opt_set_int(v->vdec, "drop_before", want, AV_OPT_SEARCH_CHILDREN) >= 0)
        v->vc_drop = want;
}

/* A hardware decoder (h264_vchiq, hevc_hwdec) decodes every picture, so
   skipping can't make up time: one that only just keeps up (the HEVC block
   with 4K 10-bit at 60 fps) never caught up once behind. Pictures came out
   a few tenths late, nearly all given back unconverted (drop_before) and
   the rest shown: 4K 10-bit with the stats panel, 9 a second for good
   after a moment's hold-up. With no sound to keep to, behind by two pictures
   with nothing in hand for SLIP_AFTER, the timer is moved back instead:
   nothing more is given back, and the next picture out is shown on time
   (a pause, as the sound-less pictures were held up anyway). With sound,
   the decoder must skip: hevc_hwdec (devkit 0.2.11) leaves the block the
   non-reference pictures while behind (hb_skip), which catches up first
   where a stream has them. */
/* 1 if it moved the clock (timer_set) */
static int slip_check(ReelCore *v, double now)
{
    int64_t t = av_gettime_relative();
    /* Behind: the picture on screen due more than two pictures ago (as
       drop_before), and none in hand that isn't due yet. (Not the newest
       picture decoded: the block hands each out as it starts on it, so on
       the Pi the newest was hardly late while those shown were 0.07-0.1 s
       late, given back unless only just in time, 15-20 a second shown even
       with the stats panel off again. Nor 0.1 s: at 60 fps it stayed
       0.08-0.14 s behind, never 0.1 for long enough.) */
    double late = 2.0 / (v->fps > 0 ? v->fps * (v->speed > 1 ? v->speed : 1) : 25);
    int in_hand = v->qn && v->qpts[v->qn - 1] > now;
    if (!(v->vc || v->hb) || v->audio_clock || v->paused || v->need_first || v->seek_target >= 0 || v->bstep ||
        !v->cur || in_hand || now - v->cur_pts < late) {
        v->behind_since = 0;
        v->slip = 0;
        return 0;
    }
    if (!v->behind_since)
        v->behind_since = t;
    if (!v->slip && t - v->behind_since >= (int64_t)(SLIP_AFTER * 1e6) &&
        (!v->slipped_at || t - v->slipped_at >= (int64_t)(SLIP_AGAIN * 1e6))) {
        v->slip = 1;
        vc_drop(v);                        /* (nothing more given back) */
    }
    if (v->slip && v->qn) {
        av_log(NULL, AV_LOG_VERBOSE, "reelcore: %.2f s behind with nothing in hand: the clock moved back\n",
               now - v->cur_pts);
        timer_set(v, v->qpts[0] - SLIP_AHEAD);
        v->clock_slips++;
        v->slipped_at = t;
        v->slip = 0;
        v->behind_since = 0;
        vc_drop(v);
        return 1;
    }
    return 0;
}

/* With no sound to keep to, the timer ran on while the stream had nothing
   more: on an ARMX6 reading about 1 Mbit/s (TubeSearch rc17, 14 Dec 2026)
   the clock reached 58 s with the picture still at 1 s, and once packets
   came every picture was late (keyframes only, none shown). The sound
   clock stops by itself when the sound runs out; the timer is held the
   same way: while the stream has no packet yet and none is waiting to be
   decoded, it doesn't run past the newest picture there is. */
/* 1 if it moved the clock (timer_set) */
static int timer_hold(ReelCore *v, double now)
{
    double newest = v->qn ? v->qpts[v->qn - 1] : v->cur_pts;
    int dry = v->net_dry && !v->vpk_n && !v->eof_demux && !v->audio_clock && !v->paused && v->cur &&
              !v->need_first && v->seek_target < 0 && !v->bstep;
    if (!dry) {
        v->held = 0;
        return 0;
    }
    if (now <= newest)
        return 0;
    if (!v->held) {
        v->clock_holds++;
        av_log(NULL, AV_LOG_VERBOSE, "reelcore: nothing more read yet: the timer held at %.2f s\n", newest);
    }
    v->held = 1;
    timer_set(v, newest);
    return 1;
}

/* 1 if pictures already decoded were dropped as late in the last
   DRAW_SLOW_FOR: the program's drawing doesn't keep up (or something held it up) */
static int drawing_slow(ReelCore *v)
{
    int64_t t = av_gettime_relative();
    if (v->dropped != v->dropped_seen) {
        v->dropped_seen = v->dropped;
        v->dropped_at = t;
    }
    return v->dropped_at && t - v->dropped_at < (int64_t)(DRAW_SLOW_FOR * 1e6);
}

/* The HEVC block decodes every picture it's given, so pictures given back
   unconverted (drop_before) don't make up time, and one that only just
   keeps up (4K 10-bit at 60 fps) stayed behind. hevc_hwdec passes
   skip_frame on (devkit 0.2.11): at AVDISCARD_NONREF the pictures nothing
   refers to never reach the block (a quarter to a third of most streams),
   so it gets ahead. Set while the last picture decoded is due more than
   two pictures ago, cleared once two pictures ahead again. NONKEY isn't
   used: 4K was left keyframes only. */
static void hb_skip(ReelCore *v)
{
    int slow_drawing = v->vc_vpu && drawing_slow(v);
    double gap = 2.0 / (v->fps > 0 ? v->fps * (v->speed > 1 ? v->speed : 1) : 25);
    int want = 0;
    if (!v->paused && v->cur && !v->need_first && v->seek_target < 0) {
        double last = v->qn ? v->qpts[v->qn - 1] : v->cur_pts, lag = clock_now(v) - last;
        want = lag > gap ? 1 : lag < -gap ? 0 : v->skipping;
        /* The ARMX6's VPU, kept in packets, makes up a moment's lag by
           itself when drawing is what's slow: pictures it had ready are then
           being dropped as late. ReelEGL was behind after each picture or
           two, and told to skip each time the VPU ran far ahead and left gaps
           (21 a second shown of 720p30, 24 before). With none dropped, the VPU
           is the limit (1080p): at once then (19 a second, not 16) */
        if (want && !v->skipping && slow_drawing) {
            int64_t t = av_gettime_relative();
            if (!v->vpu_late_t0)
                v->vpu_late_t0 = t;
            want = t - v->vpu_late_t0 >= (int64_t)(VPU_BEHIND * 1e6);
        } else
            v->vpu_late_t0 = 0;
    } else
        v->vpu_late_t0 = 0;
    if (want == v->skipping)
        return;
    if (want)
        v->skip_spells++;
    v->skipping = want;
    v->vdec->skip_frame = want ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
    av_log(NULL, AV_LOG_VERBOSE, "reelcore: the %s %s\n", v->hb ? "HEVC block" : v->vc_name,
           want ? "behind: not given non-reference pictures" : "caught up: given every picture");
}

/* Behind the clock: stop decoding the frames nothing else refers to (most
   B-frames) until caught up; far behind, decode only keyframes. Those
   frames would only be dropped as late anyway, and the sound (the clock)
   doesn't wait. */
static void check_late(ReelCore *v, const AVPacket *p)
{
    static const char *what[3] = { "decoding every frame", "skipping non-reference frames",
                                   "decoding only keyframes" };
    double lag, last;
    int want;
    if (v->vc || v->hb) {
        vc_drop(v);                        /* (the hardware decodes every picture: late ones go unconverted) */
        /* (the ARMX6's VPU too: h264_reelhw passes skip_frame to it, devkit
           0.2.39; the VideoCore can't skip) */
        if (v->hb || v->vc_vpu)
            hb_skip(v);
        return;
    }
    if (v->paused || !v->cur || v->need_first) {
        if (!v->skipping && v->seek_target < 0)
            v->vdec->skip_frame = AVDISCARD_DEFAULT;     /* (not left skipping late ones: steps, decoding ahead) */
        return;
    }
    last = v->qn ? v->qpts[v->qn - 1] : v->cur_pts;
    lag = clock_now(v) - last;
    check_slow(v, lag);
    want = lag > LATE_KEYS ? 2 : lag > LATE_SKIP ? (v->skipping > 1 ? 2 : 1) : lag < LATE_OK ? 0 : v->skipping;
    /* VP9 and AV1 decoded again from a frame after skipped ones are spoilt
       until the next keyframe (each frame's probabilities, motion vectors,
       follow from the last's, not only its pictures): only start again at
       a keyframe. (H.264 and HEVC smudge for a moment; better than waiting.) */
    if (want < 2 && v->skipping == 2 && !(p->flags & AV_PKT_FLAG_KEY) &&
        (v->vdec->codec_id == AV_CODEC_ID_VP9 || v->vdec->codec_id == AV_CODEC_ID_AV1))
        want = 2;
    if (want != v->skipping) {
        if (want > v->skipping)
            v->skip_spells++;
        v->skipping = want;
        v->vdec->skip_frame = want == 2 ? AVDISCARD_NONKEY : want ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
        av_log(NULL, AV_LOG_VERBOSE, "reelcore: %.2f s behind: %s\n", lag, what[want]);
    }
    /* A picture already late (due more than two pictures ago, as vc_drop)
       would only be thrown away when it came out: while nothing else is
       being skipped, a non-reference one isn't decoded at all (4-8 ms of a
       720p picture, 10-20 of 1080p); the reference ones must be, for the
       pictures after them. (VP9 can't skip just those: it doesn't try.) */
    if (!v->skipping && v->seek_target < 0 && v->vdec->codec_id != AV_CODEC_ID_VP9) {
        enum AVDiscard d = AVDISCARD_DEFAULT;
        if (p->pts != AV_NOPTS_VALUE) {
            double gap = 2.0 / (v->fps > 0 ? v->fps * (v->speed > 1 ? v->speed : 1) : 25);
            if (p->pts * av_q2d(v->vst->time_base) < clock_now(v) - gap)
                d = AVDISCARD_NONREF;
        }
        if (d != AVDISCARD_DEFAULT && v->vdec->skip_frame != d)
            v->late_skips++;
        v->vdec->skip_frame = d;
    }
}

/* How many pictures to keep decoded ahead: 0.13 s of them, 3 to 8. With
   only 3, a 60 fps video had 50 ms in hand, and one slow picture (or the
   desktop busy for a moment) made the next one late though decoding
   averaged twice real time. */
static int pics_for(double rate)
{
    int n = (int)ceil(PICS_AHEAD * rate);
    return n < PICS_MIN ? PICS_MIN : n > PICS_MAX ? PICS_MAX : n;
}

/* the block's frames among the pictures waiting (not converted yet) */
static int hb_waiting(const ReelCore *v)
{
    int n = 0;
    for (int k = 0; k < v->qn; k++)
        n += hw_frame(v->q[k]) != 0;
    return n;
}

static int pics_wanted(const ReelCore *v)
{
    int n = pics_for(v->fps > 0 ? v->fps * (v->speed > 1 ? v->speed : 1) : 25);
    if (v->vc && v->vc_keep && n > v->vc_keep)
        n = v->vc_keep;                    /* (the decoder's own buffers: it was opened with this many) */
    /* The HEVC block's frames above 1080p: each picture ahead holds a
       12.6 MB (8-bit) or 16.6 MB (10-bit) frame, as do the decoder's own
       (about 6) and the one shown. At 4K 60 fps 8 ahead were 133 MB of
       them; at most HB_4K_AHEAD (100 ms at 60 fps: the block only just
       keeps up at 4K 10-bit, so not the 2-3 ReelHWAccel suggested; its
       latency is 17 ms). ReelHWAccel's handoff, devkit 0.2.15. */
    if (v->hb && v->vst && (int64_t)v->vst->codecpar->width * v->vst->codecpar->height > 1920 * 1088) {
        if (pre_on(v)) {
            /* With the converters on, a converted picture is a 4:2:0 frame
               and its block frame goes back: count only the block's frames
               against HB_4K_AHEAD, and keep up to HB_PRE_AHEAD, so the
               converters have a backlog to work through (6 at 60 fps was
               100 ms: at most a few jobs for three; Multicore's mwc6) */
            int room = v->qn - hb_waiting(v) + HB_4K_AHEAD;
            n = room < HB_PRE_AHEAD ? room : HB_PRE_AHEAD;
        } else if (n > HB_4K_AHEAD)
            n = HB_4K_AHEAD;
    }
    return n;
}

/* No more packets from the input. A local file that stops well before its
   length says where, and why it may have: Ralph's 6.6 GB DVD rip on a NAS
   through LanMan98 couldn't be read past 2 GB, so it "ended" 43 minutes
   in (and a seek past that ended at once); RISC OS itself reads no file
   past 4 GB. */
#define EARLY_END 30.0                     /* s short of the length: not the end */
static void demux_ended(ReelCore *v, int ret)
{
    v->eof_demux = 1;
    if (!v->adec)
        v->eof_audio = 1;
    if (!v->net && v->duration > 0 && v->fmt->pb) {
        double at = reelcore_position(v), start = reelcore_start_time(v);
        int64_t byte = avio_tell(v->fmt->pb), size = avio_size(v->fmt->pb);
        const char *why = "";
        if (v->seek_target >= 0 && v->seek_target - start > at)
            at = v->seek_target - start;   /* (a seek past where it stopped) */
        if (at >= v->duration - EARLY_END)
            return;
        if (byte >= 2000000000LL && byte <= (1LL << 31))
            why = ": nothing past 2 GB could be read (LanMan98 and some other filing systems stop there)";
        else if (byte >= 4200000000LL && byte <= (1LL << 32))
            why = ": nothing past 4 GB could be read (the most RISC OS reads of a file)";
        av_log(NULL, AV_LOG_WARNING, "reelcore: the file ended at %.0f s of %.0f s (%s), after %lld bytes (%.2f GB) of %lld%s\n",
               at, v->duration, ret == AVERROR_EOF ? "its end" : av_err2str(ret), (long long)byte, byte / 1e9,
               (long long)size, why);
    }
}

/* Reads until there's a little sound queued and a video packet to decode,
   then decodes pictures until a few are ready. */
/* ---- packets kept ahead with the ARMX6's VPU ----
   HWVideoIPU 0.03 starts the VPU's next picture from its own interrupt, if
   the decoder already has the packet (riscos-reelhwaccel devkit 0.2.58).
   Packets were only given to it when there was room for a picture, so with
   the queue full it ran out, and stood idle until the next update: iPlayer's
   960x540 at 50 a second got about 30 (Strada, 24 Dec 2026), though a picture
   takes the VPU 7 ms. So it's given packets whether there's room or not,
   while fewer than VPU_AHEAD of its pictures are still to come. */

/* A packet the decoder took */
static void sent_note(ReelCore *v, const AVPacket *p)
{
    v->n_sent++;
    if (v->vdec->skip_frame > AVDISCARD_DEFAULT)
        v->n_sent_skipping++;
    if (v->vc_vpu)
        v->sent_pts[v->sent_n++ % VPU_SENT] = p->pts == AV_NOPTS_VALUE ? -1e9 : p->pts * av_q2d(v->vst->time_base);
}

/* The pictures the VPU has yet to give, of the packets it was given: those
   after the last one out, and not to be dropped as late (drop_before), by
   their times, as skipped pictures never come out */
static int vpu_ahead(const ReelCore *v)
{
    double from = v->last_dec_pts;
    int n = 0;
    if (v->vc_drop != INT64_MIN)
        from = FFMAX(from, v->vc_drop * av_q2d(v->vst->time_base) - 1e-6);
    for (int i = 0; i < FFMIN(v->sent_n, VPU_SENT); i++)
        n += v->sent_pts[i] > from;
    return n;
}

/* How many more packets the VPU should have now */
static int vpu_short(const ReelCore *v)
{
    if (!v->vc_vpu || v->vc_failed || v->paused || v->vflushed || v->seek_target >= 0)
        return 0;
    return FFMAX(VPU_AHEAD - vpu_ahead(v), 0);
}

static void vpu_feed(ReelCore *v)
{
    AVPacket *p;
    for (int n = 0; n < VPU_AHEAD && v->vpk_n && vpu_short(v); n++) {
        int taken;
        if (v->vpk[v->vpk_head]->pts == AV_NOPTS_VALUE)
            break;                         /* (no telling how far ahead it is) */
        p = vpk_pop(v);
        check_late(v, p);
        v->feeding = 1;
        taken = decode(v, v->vdec, p, 1);
        v->feeding = 0;
        if (!taken) {
            vpk_unpop(v, p);               /* (its input full: enough) */
            break;
        }
        sent_note(v, p);
        pkt_give_back(v, &p);
    }
}

static void fill(ReelCore *v)
{
    v->aq_valid = 0;                       /* (queued_audio_est: the device asked again) */
    for (int budget = READ_BUDGET; budget > 0 && !v->eof_demux; budget--) {
        rgb_advance(v);
        int need_a = v->apk_n == 0 && queued_audio_est(v) < v->ahead && v->dev && !v->stalled;
        int need_v = v->vpk_n < (v->qn < pics_wanted(v)) + vpu_short(v);
        int ret, kind;
        if (!need_a && !need_v)
            break;
        if (!need_v && v->vpk_bytes > VPK_MAX_BYTES)
            break;                         /* a strange file: don't eat all the memory */
        ret = next_packet(v, v->pkt, &kind);
        v->net_dry = ret == AVERROR(EAGAIN);
        if (v->net_dry)
            break;                         /* (the network: not here yet) */
        if (ret < 0) {                     /* the end: the sound decoder flushed after its */
            demux_ended(v, ret);           /* packets, the video's once its packets are done */
            break;
        }
        if (kind == 0)
            vpk_push(v, v->pkt);
        else if (kind == 1 && v->adec) {
            apk_push(v, v->pkt);
            audio_drain(v);
        } else if (kind == 2)
            sub_packet(v, v->pkt);
        av_packet_unref(v->pkt);
    }
    audio_drain(v);
    /* after a seek, decode on to the seek point in one go (as before) */
    int budget = v->need_first ? READ_BUDGET : DECODE_BUDGET, reads = 0;
    /* The ARMX6's VPU with no picture in hand: catching up goes as fast as
       packets are sent (FFmpeg's decoder holds one at a time, and the VPU
       runs only what it has), so it's fed back to back for up to
       VPU_CATCH_UP rather than DECODE_BUDGET packets an update: at 8, a
       720p stream 2 s behind stayed 2 s behind for 12 s (riscos-reelhwaccel,
       15 Dec 2026) */
    int64_t catch_up = v->vc_vpu && !v->qn && v->vpk_n > DECODE_BUDGET && !v->paused
                     ? av_gettime_relative() + (int64_t)(VPU_CATCH_UP * 1e6) : 0;
    if (catch_up)
        budget = READ_BUDGET;
    for (int n = 0; n < budget && v->qn < pics_wanted(v); n++) {
        if (catch_up && (v->qn || av_gettime_relative() > catch_up))
            break;                         /* (a picture, or long enough: the desktop's turn) */
        if (!v->vpk_n && !v->eof_demux && v->need_first) {
            /* more packets on the way to the seek point */
            int kind, ret = next_packet(v, v->pkt, &kind);
            if (ret < 0 && ret != AVERROR(EAGAIN)) {
                demux_ended(v, ret);
                audio_drain(v);
            } else if (ret >= 0) {
                if (kind == 0)
                    vpk_push(v, v->pkt);
                else if (kind == 1 && v->adec) {
                    apk_push(v, v->pkt);
                    audio_drain(v);
                }
                else if (kind == 2)
                    sub_packet(v, v->pkt);
                av_packet_unref(v->pkt);
                if (++reads < 4 * READ_BUDGET)
                    n--;                   /* (the budget is for decoding: the sound's packets are read past) */
                continue;
            }
        }
        /* a picture due now is shown first: decoding several in a row (to
           fill up after a slow one) would make it late, and the next ...
           But one the block has finished and a converter has yet to
           isn't held up by it: a packet an update goes on to the block
           meanwhile, or it runs dry and every picture after is late too
           (pre_left). Not while the block itself is still at it, or a
           second picture is due as well: more pictures then only made
           more late, and with the block just keeping up (4K 10-bit 60p)
           every picture was decoded, found due, left and dropped, and
           none shown (Multicore's mwc11) */
        if (v->qn && !v->need_first && !v->paused && v->qpts[0] <= clock_now(v) + 0.005) {
            if (!pre_converting_due(v) || n > 0)
                break;
#ifdef REELCORE_HEVCDEC
            v->pre_fed++;
#endif
        }
        if (v->vmore && !v->vpk_n && v->vflushed) {
            /* the end sent: the decoder's last frames, as there's room */
            decode(v, v->vdec, NULL, 1);
            if (v->vmore)
                break;
            continue;
        }
        AVPacket *p = vpk_pop(v);
        if (p) {
            check_late(v, p);
            if (v->seek_target >= 0 && p->pts != AV_NOPTS_VALUE) {
                /* on the way to a seek's picture: pictures nothing else is
                   predicted from, and more than half a second before it,
                   needn't be decoded at all (B-frames: about half) */
                double t = p->pts * av_q2d(v->vst->time_base);
                enum AVDiscard want = t < v->seek_target - 0.5 ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
                if (v->skipping == 0 && v->vdec->skip_frame != want) {
                    v->vdec->skip_frame = want;
                    v->seek_skip = 1;
                }
            }
            if (!decode(v, v->vdec, p, 1)) {
                vpk_unpop(v, p);           /* the decoder full and so is the queue: later */
                break;
            }
            sent_note(v, p);
            pkt_give_back(v, &p);
        } else if (v->eof_demux && !v->vflushed) {
            v->vflushed = 1;
            decode(v, v->vdec, NULL, 1);
        } else
            break;
    }
    vpu_feed(v);
    if (!v->adec)
        v->eof_audio = v->eof_demux;
}

/* How evenly pictures are handed out: for each that follows the one
   before (none skipped between), the difference between the real time
   since that one and the time between them in the file. */
static void pace_note(ReelCore *v)
{
    int64_t now = av_gettime_relative();
    unsigned seq = v->n_shown + v->dropped;
    if (v->pace_t && seq == v->pace_seq + 1 && v->cur_pts > v->pace_pts) {
        double want = (v->cur_pts - v->pace_pts) / v->speed, got = (now - v->pace_t) / 1e6;
        if (want < 0.5) {
            v->pace_sum += fabs(got - want);
            v->pace_n++;
        }
    }
    v->pace_t = now;
    v->pace_pts = v->cur_pts;
    v->pace_seq = seq;
}

static void take_frame(ReelCore *v)
{
    av_frame_free(&v->cur);
    cur_changed(v);
    v->cur = v->q[0];
    v->cur_pts = v->qpts[0];
    if (v->sfdec)
        sub_file_feed(v, v->cur_pts);         /* (a picture subtitle file: the ones coming up) */
    memmove(v->q, v->q + 1, (v->qn - 1) * sizeof(v->q[0]));
    memmove(v->qpts, v->qpts + 1, (v->qn - 1) * sizeof(v->qpts[0]));
    v->qn--;
}

/* The VideoCore or the HEVC block failed part way: FFmpeg's decoder on the
   ARM instead, from where the picture is (a seek there: it flushes and
   refills) */
static void hw_fallback(ReelCore *v)
{
    AVCodecContext *c = open_decoder(v->vst);
    double at = reelcore_position(v);
    const char *who = v->vc ? v->vc_name : "the HEVC block";
    pre_stop(v);
    if (!c) {
        av_log(NULL, AV_LOG_ERROR, "reelcore: no ARM decoder to take over from %s\n", who);
        v->vc = v->vc_vpu = v->hb = 0;
        return;
    }
    reelcore_draw_hw_stop(v);
    avcodec_free_context(&v->vdec);
    v->vdec = c;
    v->vmore = 0;
    v->vc = v->vc_vpu = v->hb = 0;
    v->skipping = v->seek_skip = 0;        /* (hb_skip's: the new decoder skips nothing yet) */
    v->hb_wait = v->slip = 0;
    v->behind_since = 0;
    set_deblock(v);                        /* (the fast setting, for the new decoder) */
    av_log(NULL, AV_LOG_INFO, "reelcore: %s on the ARM from %.2f s\n", c->codec ? c->codec->name : "?", at);
    reelcore_seek(v, at);
}

int reelcore_update(ReelCore *v)
{
    double now;

    rgb_advance(v);
    if (!v->ready) {                       /* opening (REELCORE_ASYNC) */
        int state = v->net ? net_state(v) : 1;
        if (state < 0) {
            pthread_mutex_lock(&v->net->lock);
            snprintf(last_error, sizeof(last_error), "%s", v->net->error);
            pthread_mutex_unlock(&v->net->lock);
            return REELCORE_FAILED;
        }
        if (state == 0) {
            net_give_time(v, 10);
            return REELCORE_OPENING;
        }
        if (v->setup_state < 0)            /* (said once: REELCORE_FAILED) */
            return REELCORE_FAILED;
        return setup_poll(v);
    }
    if ((v->vc && v->vc_failed) || (v->hb && v->hb_failed))
        hw_fallback(v);
    if (v->net) {
        int low;
        pthread_mutex_lock(&v->net->lock);
        v->net->play_pos = play_position(v);
        low = !v->net->eof_all && (v->net->n == 0 || net_ahead(v) < NET_LOW);   /* (nothing in hand: the picture and sound wait) */
        pthread_mutex_unlock(&v->net->lock);
        if (low)
            net_give_time(v, 8);
    }
    /* A live stream (no length): its first picture waits until
       NET_LIVE_START seconds are read (or NET_LIVE_WAIT has passed, or it
       ended), and nothing is decoded meanwhile, so the sound doesn't start
       either: started on the first packet, a slow segment soon after left
       it buffering at once. (Not a stream read through callbacks: there
       the caller, a browser, decides how much to have in hand.) */
    if (v->net && !v->net->io[0] && v->need_first && !v->cur && v->duration <= 0 && v->live_wait_t0 >= 0) {
        int64_t t = av_gettime_relative();
        double ahead;
        int ended;
        pthread_mutex_lock(&v->net->lock);
        ahead = net_ahead(v);
        ended = v->net->eof_all;
        pthread_mutex_unlock(&v->net->lock);
        if (!v->live_wait_t0)
            v->live_wait_t0 = t;
        v->live_hold = !ended && ahead < NET_LIVE_START && t - v->live_wait_t0 < (int64_t)(NET_LIVE_WAIT * 1e6);
        if (v->live_hold) {
            net_give_time(v, 10);
            return REELCORE_SAME_FRAME;
        }
        av_log(NULL, AV_LOG_INFO, "reelcore: live: started with %.1f s read, after %.1f s\n",
               ended ? 0.0 : ahead, (t - v->live_wait_t0) / 1e6);
        v->live_wait_t0 = -1;              /* (not again: a seek's first picture doesn't wait) */
    }
    fill(v);
    pre_collect(v, 0);                     /* (the block's pictures converted on a worker: in) */
    pre_submit(v);
    if (v->need_first) {
        if (!v->qn)
            goto end_check;
        pre_due(v);
        take_frame(v);
        v->need_first = 0;
        /* the timer starts at this frame; the sound clock starts itself */
        if (v->paused)
            v->pause_pos = v->cur_pts;
        else if (!v->audio_clock || v->audio_end < 0)
            timer_set(v, v->cur_pts);
        v->n_shown++;
        return REELCORE_NEW_FRAME;
    }
    if (v->paused)
        return REELCORE_SAME_FRAME;

    now = clock_now(v);                    /* (with SharedSoundBuffer each read is a SWI: */
    if (slip_check(v, now))                /*  again only when the clock was moved) */
        now = clock_now(v);
    if (timer_hold(v, now))
        now = clock_now(v);
    v->clock_seen = now;
    if (v->qn && v->qpts[0] <= now + 0.005) {
        /* skip the frames that are already late: those whose next is due
           more than a picture's time ago. A picture that took longer than
           that to decode (at 60 fps, anything over 16.7 ms) leaves two due
           at once; both are shown, one straight after the other, rather
           than one being thrown away. Falling further behind still skips. */
        double tol = late_tol(v);
        while (v->qn > 1 && v->qpts[1] <= now - tol) {
            take_frame(v);
            v->dropped++;
        }
#ifdef REELCORE_HEVCDEC
        /* The HEVC block's picture not decoded yet: converting it now would
           wait for it (its latency, both of the block's phases one after
           the other: 17 ms and more at 4K 10-bit), with nothing else given
           to the block meanwhile. Behind, that's every picture, and it
           never caught up (4K 10-bit with the stats panel: 14 a second).
           So leave it and look again: the one on screen stays a moment; if
           it's too late, the next one due takes its place (above). At most
           HB_WAIT_MAX, then wait. (fill doesn't decode more while one is
           due: the block goes on with what it has.) */
        if (v->hb && hw_frame(v->q[0]) && now - v->qpts[0] < HB_WAIT_MAX) {
            const hevcdec_frame *hf = (const hevcdec_frame *)v->q[0]->data[3];
            if (!hevcdec_frame_done(hevcdec_frame_decoder(hf), hf)) {
                v->hb_not_done++;
                v->hb_wait = 1;
                goto end_check;
            }
        }
        /* With the converters on, a picture due that they haven't finished
           is left too, while the block is fed (fill), for at most
           HB_WAIT_MAX, then waited for (pre_due). Waiting at once kept
           anything from reaching the block for the whole wait: on the Pi
           (Multicore, mwc10) 4K 10-bit 60p with converters spent 5 s of 12
           waiting, the block ran dry, and every picture after was late
           (10-45 a second in cycles); ReelHWAccel's reading */
        if (v->hb && hw_frame(v->q[0]) && pre_on(v) && now - v->qpts[0] < HB_WAIT_MAX) {
            pre_collect(v, 0);
            if (hw_frame(v->q[0])) {
                pre_submit(v);             /* (given to a converter, if it isn't yet) */
                v->pre_left++;
                v->hb_wait = 1;
                goto end_check;
            }
        }
        v->hb_wait = 0;
#endif
        pre_due(v);                        /* (converted on a worker: it's due) */
        take_frame(v);
        pace_note(v);
        v->n_shown++;
        return REELCORE_NEW_FRAME;
    }

end_check:
    if (v->eof_demux && v->eof_video && !v->qn && queued_audio(v) <= 0) {
        if ((v->flags & REELCORE_LOOP) && v->cur) {
            if (reelcore_seek(v, 0) < 0)
                return REELCORE_END;
            return reelcore_update(v);
        }
        return REELCORE_END;
    }
    return REELCORE_SAME_FRAME;
}

#define IDLE_MAX 0.1

static double reelcore_idle_time_play(ReelCore *v);

double reelcore_idle_time(ReelCore *v)
{
    if (!v->ready)
        return 0.02;                       /* opening: the reader needs time */
    if (v->net) {                          /* reading ahead: come back soon */
        int low;
        pthread_mutex_lock(&v->net->lock);
        low = !v->net->eof_all && (v->net->n == 0 || net_ahead(v) < NET_AHEAD - 1);
        pthread_mutex_unlock(&v->net->lock);
        if (low) {
            double d = reelcore_idle_time_play(v);
            return d > 0.02 ? 0.02 : d;
        }
    }
    return reelcore_idle_time_play(v);
}

static double reelcore_idle_time_play(ReelCore *v)
{
    double due;
    if (v->paused)
        return IDLE_MAX;
    if (v->need_first)
        return 0;
    /* a picture due, left for the HEVC block to finish: looked at again at
       once. Reel's sleeps are whole centiseconds, and while it's asleep
       nothing is given to the block: 10 ms each time took 4K 10-bit with
       the stats panel from 12-18 pictures a second to 9 (0.1.25-opt6) */
    if (v->hb_wait && v->qn && v->qpts[0] <= clock_now(v))
        return 0;                          /* (not after a slip, a seek, a pause: none due then) */
    /* pictures still to decode (the ARMX6's VPU: looked at each null event, as
       it goes on to its next picture only when one's taken; asleep a
       centisecond at a time instead, it stood idle and less was in hand) */
    if (v->qn < pics_wanted(v) && (v->vpk_n || !v->eof_demux || !v->vflushed || v->vmore))
        return 0;
    /* the sound to top up (fill() keeps it at v->ahead) */
    if (v->dev && !v->stalled && !v->eof_demux && queued_audio(v) < v->ahead - IDLE_MAX - 0.05)
        return 0;
    if (!v->qn)
        return v->eof_demux ? IDLE_MAX / 4 : 0;   /* the end: sound draining */
    due = (v->qpts[0] - clock_now(v)) / v->speed;   /* real seconds */
    if (due <= 0)
        return 0;
    return due > IDLE_MAX ? IDLE_MAX : due;
}

void reelcore_pause(ReelCore *v, int paused)
{
    paused = !!paused;
    if (paused == v->paused)
        return;
    if (paused) {
        v->pause_pos = v->cur ? clock_now(v) : 0;
        v->paused = 1;
        if (v->dev)
            aud_pause(v, 1);
    } else {
        v->paused = 0;
        v->stall_since = 0;                 /* the device needs a moment to start again */
        v->sm_valid = 0;                    /* and the smoothed clock starts again */
        v->pace_t = 0;
        if (!v->audio_clock || v->audio_end < 0)
            timer_set(v, v->pause_pos);
        if (v->dev)
            aud_pause(v, 0);
        if (v->stepped) {                   /* stepped while paused: the sound from here */
            v->stepped = 0;
            reelcore_seek(v, reelcore_position(v));
        }
        hist_clear(v);
    }
}

/* ---------------------------------------------------------------- an MKV without an index

   A Matroska file whose muxer wrote no Cues (ffmpeg writing to a pipe,
   some rippers) has no index: to seek, FFmpeg's matroska demuxer reads
   every cluster from the last one it knows (at first, the start) to the
   place asked for. Ralph's 8042 s DVD rip on a LanMan98 share: a seek half
   way would read some GBs, minutes with the desktop stopped.

   So before a seek further than SEEK_INDEX_GAP past the nearest known
   cluster, a cluster near the place is found by its bytes: a guess from
   the file's size and length (then from the clusters found), looking for
   the Cluster ID and reading its Timecode. Each one found goes into the
   demuxer's own index, as it would have put it there reading that far, so
   the ordinary seek starts from it (still from a keyframe: the demuxer
   skips to one) and reads only a few seconds. Played as before, exactly. */

#define SEEK_INDEX_GAP  20.0               /* s: a seek this much past the index reads its way */
#define SEEK_AIM        4.0                /* s: a cluster this much before the place aimed for */
#define SEEK_LOOKS      12                 /* guesses at most, each narrowing the range */
#define SCAN_CHUNK      65536
#define SCAN_MAX        (16 << 20)         /* bytes from a guess to its next cluster, at most */
#define SCAN_KEEP       64                 /* a cluster's start to its Timecode, at most */

/* An EBML number at b (n bytes): its length (0: not one); an ID keeps
   its length marker, a size doesn't */
static int ebml_num(const uint8_t *b, int n, int is_id, uint64_t *out)
{
    int len = 1;
    uint64_t x;
    if (n < 1 || !b[0])
        return 0;
    while (!(b[0] & (0x80 >> (len - 1))))
        len++;
    if (len > n || len > (is_id ? 4 : 8))
        return 0;
    x = is_id ? b[0] : b[0] & ((0x80 >> (len - 1)) - 1);
    for (int i = 1; i < len; i++)
        x = x << 8 | b[i];
    *out = x;
    return len;
}

/* A Cluster starting at b (n bytes): its Timecode, after any CRC-32,
   Position or PrevSize; 0 if it isn't one */
static int cluster_time(const uint8_t *b, int n, uint64_t *tc)
{
    uint64_t id, size;
    int p = 4, k;
    if (n < 8 || b[0] != 0x1F || b[1] != 0x43 || b[2] != 0xB6 || b[3] != 0x75 ||
        !(k = ebml_num(b + p, n - p, 0, &size)))
        return 0;
    p += k;
    for (int c = 0; c < 4; c++) {
        if (!(k = ebml_num(b + p, n - p, 1, &id)))
            return 0;
        p += k;
        if (!(k = ebml_num(b + p, n - p, 0, &size)) || size > 8)
            return 0;
        p += k;
        if (p + (int)size > n)
            return 0;
        if (id == 0xE7) {                  /* Timecode */
            *tc = 0;
            for (int i = 0; i < (int)size; i++)
                *tc = *tc << 8 | b[p + i];
            return 1;
        }
        if (id != 0xBF && id != 0xA7 && id != 0xAB)   /* CRC-32, Position, PrevSize */
            return 0;
        p += size;
    }
    return 0;
}

/* The first cluster at or after byte POS: where it is, and its time in
   seconds from the stream's start; -1 if none in SCAN_MAX bytes */
static int cluster_after(AVIOContext *pb, int64_t pos, const AVStream *st, double most,
                         int64_t *at, double *t)
{
    uint8_t *buf = av_malloc(SCAN_CHUNK + SCAN_KEEP);
    int64_t base = pos, start = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
    int keep = 0, n, found = -1;
    if (!buf || avio_seek(pb, pos, SEEK_SET) < 0) {
        av_free(buf);
        return -1;
    }
    while (found < 0 && base - pos < SCAN_MAX && (n = avio_read(pb, buf + keep, SCAN_CHUNK)) > 0) {
        n += keep;
        for (int i = 0; i + SCAN_KEEP <= n; i++) {
            uint64_t tc;
            if (buf[i] == 0x1F && cluster_time(buf + i, SCAN_KEEP, &tc)) {
                *t = ((int64_t)tc - start) * av_q2d(st->time_base);
                if (*t >= -1 && *t <= most) {   /* (else data that looked like one) */
                    *at = base + i;
                    found = 0;
                    break;
                }
            }
        }
        if (n < SCAN_KEEP)
            break;                          /* (the end) */
        memmove(buf, buf + n - SCAN_KEEP, SCAN_KEEP);
        base += n - SCAN_KEEP;
        keep = SCAN_KEEP;
    }
    av_free(buf);
    return found;
}

/* Before a seek to SECONDS in a local Matroska file: clusters near it put
   into the index if the index has nothing within SEEK_INDEX_GAP before it */
static void mkv_seek_index(ReelCore *v, double seconds)
{
    AVIOContext *pb = v->fmt->pb;
    AVStream *st = v->vst;
    int si = av_find_default_stream_index(v->fmt), looks = 0, n, top_known = 1;
    int64_t start, p0 = 0, p1, size;
    double tb, t0 = 0, t1 = v->duration, t;
    if (strncmp(v->fmt->iformat->name, "matroska", 8) || si != v->vs || !pb ||
        !(pb->seekable & AVIO_SEEKABLE_NORMAL) || v->duration <= 0 || (size = avio_size(pb)) <= 0)
        return;
    p1 = size;
    tb = av_q2d(st->time_base);
    start = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
    n = avformat_index_get_entries_count(st);
    for (int i = 0; i < n; i++) {          /* the known clusters either side */
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        double et = (e->timestamp - start) * tb;
        if (et <= seconds && et >= t0) {
            t0 = et;
            p0 = e->pos;
        } else if (et > seconds && et < t1) {
            t1 = et;
            p1 = e->pos;
        }
    }
    /* TOP_KNOWN 0: the top of the range is where a guess found nothing,
       its time unknown (Ralph's 6.6 GB film through LanMan98: nothing past
       2 GB, and a size that didn't say so); guessed from the rate so far,
       or half way */
    while (seconds - t0 > SEEK_INDEX_GAP && looks < SEEK_LOOKS && p1 > p0 && (!top_known || t1 > t0)) {
        double want = FFMAX(seconds - SEEK_AIM, t0);   /* (a little before: the rest read forward) */
        double frac = top_known ? (want - t0) / (t1 - t0) :
                      t0 > 0 && p0 > 0 ? (want - t0) * (p0 / t0) / (p1 - p0) : 0.5;
        int64_t at, guess = p0 + (int64_t)(FFMIN(frac, 0.95) * (p1 - p0));   /* (never the top itself) */
        looks++;
        if (guess <= p0)
            break;
        if (cluster_after(pb, guess, st, v->duration + 60, &at, &t) < 0) {
            p1 = guess;                    /* nothing there: past what can be read */
            top_known = 0;
            continue;
        }
        if (at <= p0 || at >= p1)
            break;                          /* (nothing new: as before, it reads its way) */
        av_add_index_entry(st, at, start + (int64_t)llrint(t / tb), 0, 0, AVINDEX_KEYFRAME);
        if (t <= seconds) {
            t0 = t;
            p0 = at;
        } else {
            t1 = t;
            p1 = at;
            top_known = 1;
        }
    }
    if (looks)
        av_log(NULL, AV_LOG_INFO, "reelcore: no index near %.1f s: a cluster at %.1f s found by its bytes (%d %s)\n",
               seconds, t0, looks, looks == 1 ? "look" : "looks");
}

/* When a local file opens: how much index it has, for the log. A
   Matroska file's Cues (usually at the end) are read now, as its first
   seek would, so it's known whether there are any. */
static void index_note(ReelCore *v)
{
    AVStream *st = v->vst;
    int n, mkv = !strncmp(v->fmt->iformat->name, "matroska", 8);
    double last = 0;
    if (mkv) {
        int64_t ts = v->fmt->start_time != AV_NOPTS_VALUE ? v->fmt->start_time : 0;
        avformat_seek_file(v->fmt, -1, INT64_MIN, ts, ts, 0);
    }
    n = avformat_index_get_entries_count(st);
    if (n) {
        const AVIndexEntry *e = avformat_index_get_entry(st, n - 1);
        last = (e->timestamp - (st->start_time != AV_NOPTS_VALUE ? st->start_time : 0)) * av_q2d(st->time_base);
    }
    if (last > SEEK_INDEX_GAP || v->duration <= SEEK_INDEX_GAP)
        av_log(NULL, AV_LOG_INFO, "reelcore: index: %d entries for the video, to %.0f s\n", n, last);
    else
        av_log(NULL, AV_LOG_INFO, "reelcore: no index for the video%s\n",
               mkv ? " (no Cues: a long seek finds its place by the file's bytes; remuxing adds them)" : "");
}

/* After any seek: the sound queued and the pictures decoded are from
   before it, and the clock starts again from the first picture at TS (in
   AV_TIME_BASE units, from the input's start; 0 = none to drop) */
static void seek_restart(ReelCore *v, int64_t ts, double seconds)
{
    v->clock_seen = -1e9;
    if (v->dev && !v->stalled)
        aud_clear(v);
    if (v->swr)
        swr_init(v->swr);                 /* drop what it buffered */
    if (v->tempo)
        tempo_open(v);                    /* and atempo */
    clear_queue(v);
    deint_close(v);                       /* the pictures it held are from before */
    v->audio_end = v->audio_in = -1;
    v->gap_left = 0;
    v->hold_t0 = 0;
    v->audio_clock = v->dev != 0 && !v->stalled;
    v->stall_since = 0;
    v->sm_valid = 0;
    v->pace_t = 0;
    v->seek_target = v->aseek_target = seconds > 0 ? ts / (double)AV_TIME_BASE : -1;
    v->need_first = 1;
    if (!v->bstep)
        hist_clear(v);
    if (v->seek_skip && v->seek_target < 0)
        skip_restore(v);
}

/* A stream read through callbacks that can't seek (reelcore_open_io
   without a seek): only forward, by decoding up to the place and passing
   over what's before it; the decoders and the packets read go on as they
   are. Back: AVERROR(ENOSYS) (the caller opens the stream again from
   there). */
static int seek_forward(ReelCore *v, int64_t ts, double seconds)
{
    if (v->cur && seconds < reelcore_position(v) - 0.001)
        return AVERROR(ENOSYS);
    pthread_mutex_lock(&v->net->lock);
    v->net->play_pos = seconds;           /* (the reader's read-ahead counts from here) */
    pthread_cond_signal(&v->net->cond);
    pthread_mutex_unlock(&v->net->lock);
    seek_restart(v, ts, seconds);
    return 0;
}

int reelcore_seek(ReelCore *v, double seconds)
{
    int64_t ts = (int64_t)(seconds * AV_TIME_BASE);
    int ret;
    if (!v->ready)
        return AVERROR(EAGAIN);
    if (v->fmt->start_time != AV_NOPTS_VALUE)
        ts += v->fmt->start_time;
    if (v->net && v->net->forward_only)
        return seek_forward(v, ts, seconds);
    if (v->net) {                          /* the reader seeks; its queue is from before */
        pthread_mutex_lock(&v->net->lock);
        v->net->serial++;
        v->net->seek_req = 1;
        v->net->seek_to = seconds;
        net_flush(v->net);
        v->net->eof[0] = v->net->eof[1] = v->net->eof_all = 0;
        v->net->align_video = v->net->align_sound = 0;
        v->net->play_pos = seconds;
        pthread_cond_signal(&v->net->cond);
        pthread_mutex_unlock(&v->net->lock);
    } else {
        mkv_seek_index(v, seconds);
        ret = avformat_seek_file(v->fmt, -1, INT64_MIN, ts, ts, 0);
        if (ret < 0)
            return ret;
        if (v->afmt) {
            seek_sound(v, v->afmt, seconds);
            v->lpts[0] = v->lpts[1] = -1e9;
            v->leof[0] = v->leof[1] = 0;
        }
    }
    /* what was read and decoded from the old place */
    pre_stop(v);                           /* (nothing of the block's in use while it's flushed) */
    avcodec_flush_buffers(v->vdec);
    v->vmore = 0;
    if (v->vc || v->hb)
        vc_drop(v);                        /* (the pictures before the seek's) */
    if (v->adec)
        avcodec_flush_buffers(v->adec);
    if (v->sdec) {
        avcodec_flush_buffers(v->sdec);
        sub_clear(v, 1);                  /* pictures come again; text is kept (and not doubled) */
    }
    if (v->sfdec) {
        sub_clear(v, 1);                  /* (a picture subtitle file: decoded again from the new place) */
        v->sfnext = -1;
    }
    vpk_clear(v);
    apk_clear(v);
    v->last_dec_pts = -1e9;
    v->sent_n = v->rate_n = 0;
    v->aflushed = 0;
    v->vflushed = 0;
    v->eof_demux = v->eof_video = v->eof_audio = 0;
    seek_restart(v, ts, seconds);
    return 0;
}

/* ---------------------------------------------------------------- draw */

/* Halving, for big reductions (the mini player: a 1280-pixel video in a
   320-pixel window is a quarter of its size).

   swscale's fast bilinear scaler, which Reel uses because it is quick,
   takes two source pixels for each output pixel whatever the reduction,
   so at a quarter size it skips three pixels in four: fine detail breaks
   up into jagged, blocky edges. Its better filters (area, bilinear) look
   at every pixel but cost three to six times as much.

   So while the picture is still at least twice the size wanted both ways,
   it is first halved: each output pixel the rounded average of a 2x2
   block, (a + b + c + d + 2) >> 2, for each plane. Halving twice is a 4x4
   box filter, as good as swscale's area filter, and cheap: in NEON, eight
   output pixels from two 16-byte loads, a pairwise add, an accumulate and
   a rounding narrow. swscale then does what's left (less than 2x), or,
   when the halving lands exactly on the size wanted (1280 -> 320), only
   the colour conversion.

   Only for 8-bit planar YUV (what nearly every video decodes to); other
   formats go straight to swscale as before. The NEON and C loops give
   the same bytes (tests/host/halve_test.c). vld1.8/vst1.8 never fault on
   RISC OS's alignment checking, whatever the addresses (docs/NEON.md). */

/* One plane: w x h output pixels at dst from 2w x 2h at src */
void reelcore_halve_plane(uint8_t *dst, int dpitch, const uint8_t *src, int spitch, int w, int h)
{
    for (int y = 0; y < h; y++) {
        const uint8_t *a = src + (ptrdiff_t)2 * y * spitch, *b = a + spitch;
        uint8_t *d = dst + (ptrdiff_t)y * dpitch;
        int x = 0;
#ifdef REELCORE_NEON
        for (; x + 8 <= w; x += 8) {
            uint16x8_t sum = vpaddlq_u8(vld1q_u8(a + 2 * x));    /* a0+a1, a2+a3, ... */
            sum = vpadalq_u8(sum, vld1q_u8(b + 2 * x));          /* + b0+b1, ... */
            vst1_u8(d + x, vrshrn_n_u16(sum, 2));               /* (sum + 2) >> 2 */
        }
#endif
        for (; x < w; x++)
            d[x] = (uint8_t)((a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1] + 2) >> 2);
    }
}

/* 8-bit planar YUV without alpha: what halving handles */
static int can_halve(const AVPixFmtDescriptor *d)
{
    if (!d || d->nb_components != 3 ||
        (d->flags & (AV_PIX_FMT_FLAG_BITSTREAM | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_HWACCEL |
                     AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_ALPHA | AV_PIX_FMT_FLAG_BE)))
        return 0;
    for (int i = 0; i < 3; i++)
        if (d->comp[i].plane != i || d->comp[i].step != 1 || d->comp[i].depth != 8 || d->comp[i].shift)
            return 0;
    return 1;
}

/* Halves src (cw x ch) into v->half[] while it is still at least twice
   w x h both ways. Updates src, pitch, cw and ch; returns the levels done. */
static int halve(ReelCore *v, const AVPixFmtDescriptor *d, const uint8_t *src[4], int pitch[4],
                 int *cw, int *ch, int w, int h)
{
    int n = 0, lw = d->log2_chroma_w, lh = d->log2_chroma_h;
    while (n < REELCORE_HALVINGS && *cw >= 2 * w && *ch >= 2 * h &&
           *cw >= (4 << lw) && *ch >= (4 << lh)) {
        /* whole chroma samples on both sides: trim to a multiple of 2 chroma samples */
        int iw = *cw & ~((2 << lw) - 1), ih = *ch & ~((2 << lh) - 1);
        int ow = iw / 2, oh = ih / 2;
        int op[3], ow_p[3], oh_p[3];
        size_t size = 0;
        uint8_t *out[3];
        for (int p = 0; p < 3; p++) {
            ow_p[p] = p ? ow >> lw : ow;
            oh_p[p] = p ? oh >> lh : oh;
            op[p] = FFALIGN(ow_p[p], 16);
            size += (size_t)op[p] * oh_p[p];
        }
        if (size > v->half_size[n]) {
            av_free(v->half[n]);
            v->half[n] = av_malloc(size);
            v->half_size[n] = v->half[n] ? size : 0;
            if (!v->half[n])
                break;                            /* no memory: swscale does it all */
        }
        out[0] = v->half[n];
        out[1] = out[0] + (size_t)op[0] * oh_p[0];
        out[2] = out[1] + (size_t)op[1] * oh_p[1];
        for (int p = 0; p < 3; p++) {
            reelcore_halve_plane(out[p], op[p], src[p], pitch[p], ow_p[p], oh_p[p]);
            src[p] = out[p];
            pitch[p] = op[p];
        }
        *cw = ow;
        *ch = oh;
        n++;
    }
    return n;
}

/* swscale on the worker cores. With other cores (reelcore_use_cores) a
   context has a thread a core, and a picture is converted in that many
   bands at once (swscale's own slice threads, through sws_scale_frame:
   sws_scale uses one); else it's as sws_getCachedContext and sws_scale
   made it. KEY keeps what *C was made for. */
static struct SwsContext *sws_get(struct SwsContext *c, int key[8], int sw, int sh, enum AVPixelFormat sf, int dw,
                                  int dh, enum AVPixelFormat df, int flags, int ncores)
{
    const int want[8] = { sw, sh, sf, dw, dh, df, flags, ncores };
    if (c && !memcmp(key, want, sizeof(want)))
        return c;
    sws_freeContext(c);
    if (ncores <= 1)
        c = sws_getContext(sw, sh, sf, dw, dh, df, flags, NULL, NULL, NULL);
    else if ((c = sws_alloc_context()) != NULL &&
             (av_opt_set_int(c, "srcw", sw, 0) < 0 || av_opt_set_int(c, "srch", sh, 0) < 0 ||
              av_opt_set_int(c, "src_format", sf, 0) < 0 || av_opt_set_int(c, "dstw", dw, 0) < 0 ||
              av_opt_set_int(c, "dsth", dh, 0) < 0 || av_opt_set_int(c, "dst_format", df, 0) < 0 ||
              av_opt_set_int(c, "sws_flags", flags, 0) < 0 || av_opt_set_int(c, "threads", ncores, 0) < 0 ||
              (own_threads(1), sws_init_context(c, NULL, NULL)) < 0)) {
        own_threads(0);
        sws_freeContext(c);
        c = NULL;
    }
    own_threads(0);
    if (c)
        memcpy(key, want, sizeof(want));
    else
        memset(key, 0, sizeof(want));
    return c;
}

static void buffer_kept(void *opaque, uint8_t *data)
{
    (void)opaque;
    (void)data;                            /* (not ours to free) */
}

/* SRC (sw x sh, sf) into DST (dw x dh, df) with C (sws_get): >= 0, or < 0 */
static int sws_run(struct SwsContext *c, const uint8_t *const src[4], const int sp[4], int sw, int sh,
                   enum AVPixelFormat sf, uint8_t *const dst[4], const int dp[4], int dw, int dh,
                   enum AVPixelFormat df, int ncores)
{
    static uint8_t none;
    AVFrame in = { 0 }, out = { 0 };
    int ret;
    if (ncores <= 1)
        return sws_scale(c, src, sp, 0, sh, dst, dp);
    /* the frames wrap the caller's memory: a buffer each that frees
       nothing, so swscale uses it as it is rather than copy or allocate */
    in.buf[0] = av_buffer_create(&none, 1, buffer_kept, NULL, 0);
    out.buf[0] = av_buffer_create(&none, 1, buffer_kept, NULL, 0);
    if (!in.buf[0] || !out.buf[0]) {
        av_buffer_unref(&in.buf[0]);
        av_buffer_unref(&out.buf[0]);
        return AVERROR(ENOMEM);
    }
    for (int i = 0; i < 4; i++) {
        in.data[i] = (uint8_t *)src[i];
        in.linesize[i] = sp[i];
        out.data[i] = dst[i];
        out.linesize[i] = dp[i];
    }
    in.extended_data = in.data;
    out.extended_data = out.data;
    in.width = sw;
    in.height = sh;
    in.format = sf;
    out.width = dw;
    out.height = dh;
    out.format = df;
    ret = sws_scale_frame(c, &out, &in);
    av_buffer_unref(&in.buf[0]);
    av_buffer_unref(&out.buf[0]);
    return ret;
}

/* Converts the part cw x ch at cx, cy of the current frame into w x h
   pixels at dst (fmt), with the frame's colour space and range; one: on
   the calling core only (its own context, so the two don't swap). */
static int convert(ReelCore *v, uint8_t *dst, int pitch, int w, int h, enum AVPixelFormat fmt,
                   int cx, int cy, int cw, int ch, int one)
{
    struct SwsContext **sc = one ? &v->sws1 : &v->sws;
    int *sk = one ? v->sws1_key : v->sws_key, *ck = one ? v->cs1_key : v->cs_key, n = one ? 1 : cores;
    AVFrame *f = cur_frame(v);
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(f->format);
    const uint8_t *src[4] = { f->data[0], f->data[1], f->data[2], f->data[3] };
    uint8_t *d[4] = { dst };
    int ds[4] = { pitch };
    int sp[4] = { f->linesize[0], f->linesize[1], f->linesize[2], f->linesize[3] };
    int cs = f->colorspace == AVCOL_SPC_BT709 ? SWS_CS_ITU709 : SWS_CS_ITU601;
    int full = f->color_range == AVCOL_RANGE_JPEG;
    int key[8];

    if (cx || cy || cw != f->width || ch != f->height) {
        if (!desc || (desc->flags & (AV_PIX_FMT_FLAG_BITSTREAM | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_HWACCEL))) {
            cx = cy = 0;                          /* can't crop this format: all of it */
            cw = f->width;
            ch = f->height;
        } else {
            /* the crop starts on a whole chroma sample */
            int mw = (1 << desc->log2_chroma_w) - 1, mh = (1 << desc->log2_chroma_h) - 1;
            int done[4] = { 0 };
            cx &= ~mw;
            cy &= ~mh;
            cw = FFMAX(cw & ~mw, mw + 1);
            ch = FFMAX(ch & ~mh, mh + 1);
            for (int i = 0; i < desc->nb_components; i++) {
                const AVComponentDescriptor *c = &desc->comp[i];
                int chroma = (i == 1 || i == 2) && !(desc->flags & AV_PIX_FMT_FLAG_RGB);
                if (done[c->plane])
                    continue;
                done[c->plane] = 1;
                src[c->plane] = f->data[c->plane] +
                                (cy >> (chroma ? desc->log2_chroma_h : 0)) * f->linesize[c->plane] +
                                (cx >> (chroma ? desc->log2_chroma_w : 0)) * c->step;
            }
        }
    }
    int64_t t0 = av_gettime_relative();         /* the conversion's time, halving included */
    v->halvings = can_halve(desc) ? halve(v, desc, src, sp, &cw, &ch, w, h) : 0;
    key[0] = cs; key[1] = full; key[2] = cw; key[3] = ch; key[4] = f->format;
    key[5] = w; key[6] = h; key[7] = fmt;
    {
        struct SwsContext *was = *sc;
        *sc = sws_get(*sc, sk, cw, ch, f->format, w, h, fmt, (w == cw && h == ch) ? SWS_POINT : SWS_FAST_BILINEAR, n);
        if (!*sc)
            return AVERROR(ENOMEM);
        if (*sc != was)
            memset(ck, 0, sizeof(key));       /* (a new context: its colours set again) */
    }
    if (memcmp(key, ck, sizeof(key))) {
        int *inv, *tab, sr, dr, b, c, s;
        if (sws_getColorspaceDetails(*sc, &inv, &sr, &tab, &dr, &b, &c, &s) >= 0)
            sws_setColorspaceDetails(*sc, sws_getCoefficients(cs), full, tab, dr, b, c, s);
        memcpy(ck, key, sizeof(key));
    }
    /* (swscale's arm NEON converters used to return 0 lines; only < 0 is an error) */
    {
        int ret = sws_run(*sc, src, sp, cw, ch, f->format, d, ds, w, h, fmt, n);
        v->t_convert += av_gettime_relative() - t0;
        v->conv_w = w;
        v->conv_h = h;
        return ret < 0 ? AVERROR_EXTERNAL : 0;
    }
}

/* ------------------------------------------ layers drawn into the picture */

/* A layer is premultiplied R,G,B,A (and, made when first wanted, the same
   as Y,Cb,Cr,A in the frame's colours for reelcore_draw_yuv420). It is
   drawn into the picture rather than over it, so it shows through a
   hardware overlay too, which covers anything drawn on the screen. Two:
   the stats panel and the subtitle. Each draw places it: its top left
   corner (x0, y0) and scale (sx, sy: destination pixels per layer pixel),
   nearest pixel. */

static void layer_free(Layer *L)
{
    av_freep(&L->rgba);
    av_freep(&L->pm);
    av_freep(&L->ia);
    L->w = L->h = 0;
}

static int layer_alloc(Layer *L, int w, int h)
{
    if (w != L->w || h != L->h || !L->rgba) {
        av_freep(&L->rgba);
        av_freep(&L->pm);
        av_freep(&L->ia);
        if (!(L->rgba = av_malloc((size_t)w * h * 4))) {
            L->w = L->h = 0;
            return AVERROR(ENOMEM);
        }
        L->w = w;
        L->h = h;
    }
    memset(L->rgba, 0, (size_t)w * h * 4);
    L->yuv_c = -1;                             /* made again when next wanted */
    return 0;
}

/* m / 255, exactly, for m 0..65025 (a product of two bytes, or a blend of them) */
#define DIV255(m) (((unsigned)(m) + 1 + ((unsigned)(m) >> 8)) >> 8)

/* src over the layer's pixel, alpha a (0-255), colour r,g,b */
static void layer_put(Layer *L, int x, int y, int r, int g, int b, int a)
{
    uint8_t *d;
    if (x < 0 || y < 0 || x >= L->w || y >= L->h || a <= 0)
        return;
    d = L->rgba + ((size_t)y * L->w + x) * 4;
    if (a >= 255) {
        d[0] = (uint8_t)r; d[1] = (uint8_t)g; d[2] = (uint8_t)b; d[3] = 255;
        return;
    }
    d[0] = (uint8_t)DIV255(r * a + d[0] * (255 - a));
    d[1] = (uint8_t)DIV255(g * a + d[1] * (255 - a));
    d[2] = (uint8_t)DIV255(b * a + d[2] * (255 - a));
    d[3] = (uint8_t)(a + DIV255(d[3] * (255 - a)));
}

/* Rows y0..y1 of the layer cleared to see-through black of alpha a */
static void layer_clear_rows(Layer *L, int y0, int y1, int a)
{
    uint8_t px[4] = { 0, 0, 0, (uint8_t)a };
    uint32_t v;
    uint32_t *d;
    memcpy(&v, px, 4);
    y0 = FFMAX(y0, 0);
    y1 = FFMIN(y1, L->h);
    if (y0 >= y1)
        return;
    d = (uint32_t *)(void *)(L->rgba + (size_t)y0 * L->w * 4);
    for (size_t i = 0, n = (size_t)(y1 - y0) * L->w; i < n; i++)
        d[i] = v;
}

static void layer_box(Layer *L, int x, int y, int w, int h, int r, int g, int b, int a)
{
    for (int j = 0; j < h; j++)
        for (int k = 0; k < w; k++)
            layer_put(L, x + k, y + j, r, g, b, a);
}

/* 16.16 fixed point: layer pixels per destination pixel */
static int layer_step(double s) { return s > 0 ? (int)(65536 / s) : 65536; }

/* The layer pixels a run of destination pixels takes, worked out once
   rather than for every pixel of every row: lx[i] for destination x =
   xa + i, while lx < lw. Kept for later calls with the same placing (a
   subtitle and the panel are drawn the same way picture after picture,
   row after row, into each plane: a few placings at once). Returns n, or
   -1 without memory. */
#define COLS_KEPT 4
static int layer_columns(int x0, int ix, int sub, int xa, int xb, int lw, const int **lx)
{
    static struct { int key[6], *t, cap, n; } kept[COLS_KEPT];
    static int next;
    int key[6] = { x0, ix, sub, xa, xb, lw }, k;
    for (k = 0; k < COLS_KEPT; k++)
#ifndef REELCORE_PLAIN_LAYERS
        if (kept[k].t && !memcmp(kept[k].key, key, sizeof(key))) {
#else
        if (0) {
#endif
            *lx = kept[k].t;
            return kept[k].n;
        }
    k = next;
    next = (next + 1) % COLS_KEPT;
    if (xb - xa > kept[k].cap) {
        int *b = av_realloc_array(kept[k].t, xb - xa, sizeof(*b));
        if (!b)
            return -1;
        kept[k].t = b;
        kept[k].cap = xb - xa;
    }
    kept[k].n = 0;
    for (int x = xa; x < xb; x++) {
        int c = (int)(((int64_t)(x * sub - x0) * ix) >> 16);
        if (c >= lw)
            break;
        kept[k].t[kept[k].n++] = c;
    }
    memcpy(kept[k].key, key, sizeof(key));
    *lx = kept[k].t;
    return kept[k].n;
}

/* d (32bpp: R,G,B,x, or B,G,R,x with bgr) = s + d * (255 - s's alpha) / 255
   for n pixels; s is the layer's premultiplied RGBA, pixel lx[i] of row
   (or row's own n pixels in turn, lx NULL); where s's alpha is 0, d is left
   as it was. Not static: blend_test checks it against the C. */
void reelcore_blend_rgb_run(uint8_t *d, const uint8_t *row, const int *lx, int n, int bgr);
void reelcore_blend_rgb_run(uint8_t *d, const uint8_t *row, const int *lx, int n, int bgr)
{
    int i = 0;
#ifdef LAYER_NEON
    for (; i + 8 <= n; i += 8, d += 32) {
        uint8x8x4_t sv, dv;
        uint8x8_t a, keep;
        if (!lx)
            sv = vld4_u8(row + i * 4);
        else {
            sv.val[0] = sv.val[1] = sv.val[2] = sv.val[3] = vdup_n_u8(0);
            sv = vld4_lane_u8(row + lx[i] * 4, sv, 0);     /* (bytes: no alignment needed) */
            sv = vld4_lane_u8(row + lx[i + 1] * 4, sv, 1);
            sv = vld4_lane_u8(row + lx[i + 2] * 4, sv, 2);
            sv = vld4_lane_u8(row + lx[i + 3] * 4, sv, 3);
            sv = vld4_lane_u8(row + lx[i + 4] * 4, sv, 4);
            sv = vld4_lane_u8(row + lx[i + 5] * 4, sv, 5);
            sv = vld4_lane_u8(row + lx[i + 6] * 4, sv, 6);
            sv = vld4_lane_u8(row + lx[i + 7] * 4, sv, 7);
        }
        dv = vld4_u8(d);
        a = vmvn_u8(sv.val[3]);                            /* 255 - alpha */
        keep = vceq_u8(sv.val[3], vdup_n_u8(0));
        for (int c = 0; c < 3; c++) {
            uint8x8_t sc = sv.val[c == 1 ? 1 : (c == 0) == !bgr ? 0 : 2];
            uint16x8_t m = vmull_u8(dv.val[c], a);          /* <= 65025 */
            m = vsraq_n_u16(vaddq_u16(m, vdupq_n_u16(1)), m, 8);   /* m + 1 + (m >> 8): DIV255 */
            dv.val[c] = vbsl_u8(keep, dv.val[c], vadd_u8(sc, vshrn_n_u16(m, 8)));
        }
        vst4_u8(d, dv);
    }
#endif
    for (; i < n; i++, d += 4) {
        const uint8_t *s = row + (lx ? lx[i] : i) * 4;
        int a;
        if (!s[3])
            continue;
        a = 255 - s[3];
        d[0] = (uint8_t)(s[bgr ? 2 : 0] + DIV255(d[0] * a));
        d[1] = (uint8_t)(s[1] + DIV255(d[1] * a));
        d[2] = (uint8_t)(s[bgr ? 0 : 2] + DIV255(d[2] * a));
    }
}

/* Over 32bpp pixels (R,G,B,x, or B,G,R,x with bgr), w x h */
static void layer_blend_rgb(const Place *pl, uint8_t *p, int pitch, int w, int h, int bgr)
{
    const Layer *L = pl->L;
    int x0 = pl->x0, y0 = pl->y0, ix = layer_step(pl->sx), iy = layer_step(pl->sy);
    int xa = FFMAX(0, x0), ya = FFMAX(0, y0);
    int xb = FFMIN(w, x0 + (int)(L->w * pl->sx + 0.5)), yb = FFMIN(h, y0 + (int)(L->h * pl->sy + 0.5));
    const int *lx = NULL;
    int n;
    if (xa >= xb)
        return;
    if (ix == 65536 && xa - x0 >= 0)           /* 1:1 (text subtitles, the panel): a run of the layer's row */
        n = FFMIN(xb - xa, L->w - (xa - x0));
    else if ((n = layer_columns(x0, ix, 1, xa, xb, L->w, &lx)) < 0)
        return;
    for (int y = ya; y < yb && n > 0; y++) {
        int ly = (int)(((int64_t)(y - y0) * iy) >> 16);
        const uint8_t *row;
        if (ly >= L->h)
            break;
        row = L->rgba + (size_t)ly * L->w * 4;
        reelcore_blend_rgb_run(p + (size_t)y * pitch + (size_t)xa * 4, lx ? row : row + (xa - x0) * 4, lx, n, bgr);
    }
}

/* The layer ready to blend into Y,Cb,Cr in the frame's colours (c:
   REELCORE_YUV_709/_FULL): only the rows changed since it was last made
   (the stats panel: the rows whose values changed, once a second). Fixed
   point (the colours to 1/65536, divides by a from a table): in doubles
   with three divides a pixel it was a hitch on the picture that drew it. */
static int layer_yuv(Layer *L, int c)
{
    static int32_t rc[256];                    /* 65536 / a, rounded */
    double kr = c & REELCORE_YUV_709 ? 0.2126 : 0.299, kb = c & REELCORE_YUV_709 ? 0.0722 : 0.114;
    double ys = c & REELCORE_YUV_FULL ? 255 : 219, cs = c & REELCORE_YUV_FULL ? 255 : 224;
    int64_t KR = (int64_t)(kr * 65536 + 0.5), KB = (int64_t)(kb * 65536 + 0.5), KG = 65536 - KR - KB;
    int64_t YS = (int64_t)(ys * 65536 + 0.5), CBS = (int64_t)(cs / (2 * (1 - kb)) * 65536 + 0.5);
    int64_t CRS = (int64_t)(cs / (2 * (1 - kr)) * 65536 + 0.5), YO = c & REELCORE_YUV_FULL ? 0 : 16;
    size_t n = (size_t)L->w * L->h;
    int y0 = L->dirty0, y1 = L->dirty1;
    if (L->pm && L->yuv_c == c && y0 >= y1)
        return 0;
    if (!L->pm || L->yuv_c != c) {             /* all of it */
        y0 = 0;
        y1 = L->h;
    }
    if (!rc[1])
        for (int a = 1; a < 256; a++)
            rc[a] = (65536 + a / 2) / a;
    if (!L->pm && (!(L->pm = av_malloc(n * 3 * sizeof(*L->pm))) || !(L->ia = av_malloc(n)))) {
        av_freep(&L->pm);
        return AVERROR(ENOMEM);
    }
    {
        /* Most of a subtitle's layer is clear (alpha 0: nothing to add, the
           picture kept), and the rest mostly runs of the same colour (the
           text, its outline): those two cases skip the 64-bit sums, giving
           exactly what they would. */
        uint32_t last = 0;
        uint16_t lY = 0, lU = 0, lV = 0;
        int have = 0;
        for (size_t i = (size_t)y0 * L->w; i < (size_t)y1 * L->w; i++) {
            const uint8_t *s = L->rgba + i * 4;
            int a = s[3], Y, U, V;
            uint32_t px;
#ifndef REELCORE_PLAIN_LAYERS
            if (!a) {
                L->pm[i] = L->pm[n + i] = L->pm[2 * n + i] = 0;
                L->ia[i] = 255;
                continue;
            }
#endif
            memcpy(&px, s, 4);
#ifdef REELCORE_PLAIN_LAYERS
            have = 0;
#endif
            if (!have || px != last) {
                int64_t r = (int64_t)s[0] * rc[a], g = (int64_t)s[1] * rc[a], b = (int64_t)s[2] * rc[a];   /* 0..65536 */
                int64_t yy = (KR * r + KG * g + KB * b + 32768) >> 16;
                Y = av_clip((int)(YO + ((yy * YS + ((int64_t)1 << 31)) >> 32)), 0, 255);
                U = av_clip((int)(128 + (((b - yy) * CBS + ((int64_t)1 << 31)) >> 32)), 0, 255);
                V = av_clip((int)(128 + (((r - yy) * CRS + ((int64_t)1 << 31)) >> 32)), 0, 255);
                lY = (uint16_t)(Y * a);
                lU = (uint16_t)(U * a);
                lV = (uint16_t)(V * a);
                last = px;
                have = 1;
            }
            L->pm[i] = lY;
            L->pm[n + i] = lU;
            L->pm[2 * n + i] = lV;
            L->ia[i] = (uint8_t)(255 - a);
        }
    }
    L->yuv_c = c;
    L->dirty0 = L->dirty1 = 0;
    return 0;
}

/* d[i] = (pm[k*i] + d[i] * ia[k*i]) / 255 for i < n, k 1 or 2 (every
   other layer pixel: a chroma row). Not static: panel_test checks it. */
void reelcore_blend_run(uint8_t *d, const uint16_t *pm, const uint8_t *ia, int n, int k);
void reelcore_blend_run(uint8_t *d, const uint16_t *pm, const uint8_t *ia, int n, int k)
{
    int i = 0;
#ifdef LAYER_NEON
    for (; i + 8 + (k - 1) <= n; i += 8) {      /* (k 2: vld2's last load stays in the run) */
        uint8x8_t a = k == 1 ? vld1_u8(ia + i) : vld2_u8(ia + 2 * i).val[0];
        uint16x8_t m = k == 1 ? vld1q_u16(pm + i) : vld2q_u16(pm + 2 * i).val[0];
        m = vmlal_u8(m, vld1_u8(d + i), a);                  /* <= 65025 */
        m = vsraq_n_u16(vaddq_u16(m, vdupq_n_u16(1)), m, 8); /* m + 1 + (m >> 8) */
        vst1_u8(d + i, vshrn_n_u16(m, 8));
    }
#endif
    for (; i < n; i++)
        d[i] = (uint8_t)DIV255(pm[k * i] + d[i] * ia[k * i]);
}

/* d[i] = (pm[lx[i]] + d[i] * ia[lx[i]]) / 255 for i < n: a layer scaled
   onto a plane's row (DVD, Blu-ray and DVB subtitles' pictures). Not
   static: blend_test checks it against the C. */
void reelcore_blend_cols(uint8_t *d, const uint16_t *pm, const uint8_t *ia, const int *lx, int n);
void reelcore_blend_cols(uint8_t *d, const uint16_t *pm, const uint8_t *ia, const int *lx, int n)
{
    int i = 0;
#ifdef LAYER_NEON
    for (; i + 8 <= n; i += 8) {
        uint16x8_t m = vdupq_n_u16(0);
        uint8x8_t a = vdup_n_u8(0);
        /* (lanes of 16 bits from a uint16_t array: always 2-aligned) */
        m = vld1q_lane_u16(pm + lx[i], m, 0);     a = vld1_lane_u8(ia + lx[i], a, 0);
        m = vld1q_lane_u16(pm + lx[i + 1], m, 1); a = vld1_lane_u8(ia + lx[i + 1], a, 1);
        m = vld1q_lane_u16(pm + lx[i + 2], m, 2); a = vld1_lane_u8(ia + lx[i + 2], a, 2);
        m = vld1q_lane_u16(pm + lx[i + 3], m, 3); a = vld1_lane_u8(ia + lx[i + 3], a, 3);
        m = vld1q_lane_u16(pm + lx[i + 4], m, 4); a = vld1_lane_u8(ia + lx[i + 4], a, 4);
        m = vld1q_lane_u16(pm + lx[i + 5], m, 5); a = vld1_lane_u8(ia + lx[i + 5], a, 5);
        m = vld1q_lane_u16(pm + lx[i + 6], m, 6); a = vld1_lane_u8(ia + lx[i + 6], a, 6);
        m = vld1q_lane_u16(pm + lx[i + 7], m, 7); a = vld1_lane_u8(ia + lx[i + 7], a, 7);
        m = vmlal_u8(m, vld1_u8(d + i), a);                  /* <= 65025 */
        m = vsraq_n_u16(vaddq_u16(m, vdupq_n_u16(1)), m, 8); /* m + 1 + (m >> 8) */
        vst1_u8(d + i, vshrn_n_u16(m, 8));
    }
#endif
    for (; i < n; i++)
        d[i] = (uint8_t)DIV255(pm[lx[i]] + d[i] * ia[lx[i]]);
}

/* Does the layer touch row y of plane p (0 Y, 1 Cb, 2 Cr) of a 4:2:0 picture? */
static int layer_touches(const Place *pl, int p, int y)
{
    int sub = p ? 2 : 1, fy = y * sub;
    return fy + sub > pl->y0 && fy < pl->y0 + pl->L->h * pl->sy;
}

/* Into row y of plane p, w pixels wide (that plane's pixels) */
static void layer_blend_row(const Place *pl, uint8_t *row, int p, int y, int w)
{
    const Layer *L = pl->L;
    int sub = p ? 2 : 1, ix = layer_step(pl->sx), iy = layer_step(pl->sy);
    int fy = y * sub, ly, xa, xb;
    const uint16_t *pm;
    if (fy < pl->y0)
        fy = pl->y0;                           /* (a chroma row half in: its lower half) */
    ly = (int)(((int64_t)(fy - pl->y0) * iy) >> 16);
    if (ly < 0 || ly >= L->h)
        return;
    xa = FFMAX(0, (pl->x0 + sub - 1) / sub);
    xb = FFMIN(w, (pl->x0 + (int)(L->w * pl->sx + 0.5)) / sub);
    pm = L->pm + (size_t)p * L->w * L->h;
    if (ix == 65536) {                         /* 1:1 (the panel): a run, 8 at a time */
        int lx = xa * sub - pl->x0, n = FFMIN(xb - xa, (L->w - lx + sub - 1) / sub);
        if (lx >= 0 && n > 0)
            reelcore_blend_run(row + xa, pm + (size_t)ly * L->w + lx, L->ia + (size_t)ly * L->w + lx, n, sub);
        return;
    }
    {   /* scaled: the layer's columns for this placing, once */
        const int *lx;
        int n;
        while (xa < xb && (int)(((int64_t)(xa * sub - pl->x0) * ix) >> 16) < 0)
            xa++;                              /* (left of the layer) */
        if (xa >= xb || (n = layer_columns(pl->x0, ix, sub, xa, xb, L->w, &lx)) <= 0)
            return;
        reelcore_blend_cols(row + xa, pm + (size_t)ly * L->w, L->ia + (size_t)ly * L->w, lx, n);
    }
}

/* ---------------------------------------------------------- the stats panel */

#include "panel_font.h"

/* Sizes at 15 px (panel_fonts[] has others: made at each font's size) */
#define PAN_PAD     8
#define PAN_GAP     12
#define PAN_LEAD    3                       /* between rows */
#define PAN_GRAPH_W 200
#define PAN_GRAPH_H 14
#define PAN_BG      150                     /* the background's alpha: see-through black */
#define PAN_MARGIN  10                      /* from the picture's top left corner */
#define PAN_SIZE    15                      /* the font's size (px, as seen) up to ... */
#define PAN_SIZE_H  900                     /* ... a picture this high on screen, then bigger with it */
#define PAN_SIZE_MAX 30

static int pan_px(const PanelFont *f, int n) { return (n * f->size + PAN_SIZE / 2) / PAN_SIZE; }

static int pan_textw(const PanelFont *f, const char *t) { return t ? (int)strlen(t) * f->w : 0; }

static void pan_text(Layer *L, const PanelFont *f, int x, int y, const char *t, int r, int g, int b)
{
    for (; t && *t; t++, x += f->w) {
        unsigned c = (unsigned char)*t;
        int i = c >= 32 && c < 127 ? (int)c - 32 : c >= 160 ? (int)c - 160 + 95 : '?' - 32;
        const unsigned char *gl = f->data + (size_t)i * f->w * f->h;
        for (int j = 0; j < f->h; j++)
            for (int k = 0; k < f->w; k++)
                layer_put(L, x + k, y + j, r, g, b, gl[j * f->w + k]);
    }
}

/* The panel's font for a picture shown dh display pixels high, k frame
   pixels a display pixel: drawn at the size it's seen, not drawn at one
   size and scaled (a 720p picture full screen on 1920x1200 through the
   overlay: k 0.67, and the 15 px text, pixels left out, was unreadable) */
static int pan_font_for(double dh, double k)
{
    double want = PAN_SIZE * (dh > PAN_SIZE_H ? FFMIN(dh / PAN_SIZE_H, (double)PAN_SIZE_MAX / PAN_SIZE) : 1) * k;
    int n = 0;
    for (int i = 0; i < (int)FF_ARRAY_ELEMS(panel_fonts); i++)
        if (panel_fonts[i].size <= want * 1.1)
            n = i;
    return n;
}

static uint32_t pan_hash(uint32_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 16777619u;            /* FNV-1a */
    return h;
}

/* A row's text and graph, summed (only rows whose sums change are made again) */
static uint32_t pan_row_sum(const ReelCore *v, int i)
{
    uint32_t h = 2166136261u;
    if (v->pan_label[i]) h = pan_hash(h, v->pan_label[i], strlen(v->pan_label[i]) + 1);
    h = pan_hash(h, "|", 1);
    if (v->pan_value[i]) h = pan_hash(h, v->pan_value[i], strlen(v->pan_value[i]) + 1);
    if (v->pan_graph[i]) {
        h = pan_hash(h, v->pan_graph[i], sizeof(float) * v->pan_graph_n);
        h = pan_hash(h, &v->pan_rgb[i], sizeof(v->pan_rgb[i]));
    }
    return h;
}

/* The panel made at font: all of it, or (the same font, rows and label
   column, and no wider) only the rows that changed. It's made again once a
   second, and making every pixel of it was a hitch; it doesn't get
   narrower while it's shown, so a value a letter shorter doesn't make all
   of it again. */
static void pan_build(ReelCore *v, int font)
{
    const PanelFont *f = &panel_fonts[font];
    Layer *L = &v->pan;
    int lw = 0, vw = 0, w, h, rows = v->pan_rows, all;
    int pad = pan_px(f, PAN_PAD), gap = pan_px(f, PAN_GAP), row = f->h + pan_px(f, PAN_LEAD);
    int gw = pan_px(f, PAN_GRAPH_W), gh = FFMAX(pan_px(f, PAN_GRAPH_H), 2);
    uint32_t sum[REELCORE_PANEL_ROWS];
    if (rows <= 0) {
        layer_free(L);
        v->pan_made_rows = 0;
        return;
    }
    for (int i = 0; i < rows; i++) {
        int g = v->pan_graph[i] ? gw + gap : 0;
        lw = FFMAX(lw, pan_textw(f, v->pan_label[i]));
        vw = FFMAX(vw, g + pan_textw(f, v->pan_value[i]));
        sum[i] = pan_row_sum(v, i);
    }
    w = pad + lw + gap + vw + pad;
    h = pad + rows * row + pad - pan_px(f, PAN_LEAD);
    all = !L->rgba || font != v->pan_font || rows != v->pan_made_rows || lw != v->pan_lw || h != L->h || w > L->w;
    v->pan_font = font;
    if (all) {
        if (layer_alloc(L, w, h) < 0) {
            v->pan_made_rows = 0;
            return;
        }
        v->pan_lw = lw;
        v->pan_made_rows = rows;
    }
    for (int i = 0; i < rows; i++) {
        int y = pad + i * row, x = pad + lw + gap;
        int b0 = i ? y : 0, b1 = i + 1 < rows ? y + row : h;   /* the row's band */
        if (!all && sum[i] == v->pan_sum[i])
            continue;
        v->pan_sum[i] = sum[i];
        layer_clear_rows(L, b0, b1, PAN_BG);
        if (!all) {                            /* (just these rows into Y,Cb,Cr again) */
            if (L->dirty0 >= L->dirty1) {
                L->dirty0 = b0;
                L->dirty1 = b1;
            }
            L->dirty0 = FFMIN(L->dirty0, b0);
            L->dirty1 = FFMAX(L->dirty1, b1);
        }
        if (v->pan_label[i])
            pan_text(L, f, pad + lw - pan_textw(f, v->pan_label[i]), y, v->pan_label[i], 255, 255, 255);
        if (v->pan_graph[i]) {
            int gy = y + (f->h - gh) / 2, n = v->pan_graph_n;
            int r = v->pan_rgb[i] >> 16 & 255, g = v->pan_rgb[i] >> 8 & 255, b = v->pan_rgb[i] & 255;
            layer_box(L, x, gy, gw, gh, 40, 40, 40, 255);
            for (int k = 0; k < gw; k++) {
                float s = v->pan_graph[i][k * n / gw];
                int bh = (int)(av_clipf(s, 0, 1) * gh + 0.5f);
                layer_box(L, x + k, gy + gh - bh, 1, bh, r, g, b, 255);
            }
            x += gw + gap;
        }
        if (v->pan_value[i])
            pan_text(L, f, x, y, v->pan_value[i], 230, 230, 230);
    }
}

static void pan_forget_rows(ReelCore *v)
{
    for (int i = 0; i < REELCORE_PANEL_ROWS; i++) {
        av_freep(&v->pan_label[i]);
        av_freep(&v->pan_value[i]);
        av_freep(&v->pan_graph[i]);
    }
    v->pan_rows = 0;
}

static void pan_forget(ReelCore *v)
{
    pan_forget_rows(v);
    layer_free(&v->pan);
    v->pan_made_rows = 0;
}

int reelcore_set_panel(ReelCore *v, const ReelCorePanel *p)
{
    int rows = p ? FFMIN(p->rows, REELCORE_PANEL_ROWS) : 0;
    if (rows <= 0) {
        pan_forget(v);
        return 0;
    }
    pan_forget_rows(v);                        /* (the picture kept: only changed rows made again) */
    if (p->yuv_scale > 0)
        v->yuv_k = p->yuv_scale;
    v->pan_graph_n = p->graph_n;
    for (int i = 0; i < rows; i++) {
        if ((p->label[i] && !(v->pan_label[i] = av_strdup(p->label[i]))) ||
            (p->value[i] && !(v->pan_value[i] = av_strdup(p->value[i]))))
            goto nomem;
        if (p->graph[i] && p->graph_n > 0) {
            if (!(v->pan_graph[i] = av_memdup(p->graph[i], sizeof(float) * p->graph_n)))
                goto nomem;
            v->pan_rgb[i] = p->graph_rgb[i];
        }
    }
    v->pan_rows = rows;
    /* made now at the size last drawn (reelcore_panel_size), again when drawn at another */
    pan_build(v, pan_font_for(v->pan_dh > 0 ? v->pan_dh : 0, v->pan_k > 0 ? v->pan_k : 1));
    return v->pan.rgba ? 0 : AVERROR(ENOMEM);
nomem:
    pan_forget(v);
    return AVERROR(ENOMEM);
}

void reelcore_panel_size(const ReelCore *v, int *w, int *h)
{
    *w = v->pan.rgba ? v->pan.w : 0;
    *h = v->pan.rgba ? v->pan.h : 0;
}

void reelcore_set_yuv_scale(ReelCore *v, double k)
{
    v->yuv_k = k > 0 ? k : 1;
}

/* -------------------------------------------------------------- subtitles */

static void sub_render(ReelCore *v, int dw, int dh);

/* Where the layers go in a w x h destination whose picture is shown
   k display pixels a destination pixel... (k: destination pixels per
   display pixel: 1 when drawn at the display's size, reelcore_set_yuv_scale's
   for an overlay). Returns how many. */
static int layers_place(ReelCore *v, Place *pl, int w, int h, double k)
{
    int n = 0;
    if (v->pan_rows > 0) {                     /* drawn at the size it's seen */
        int font = pan_font_for(h / k, k);
        v->pan_dh = h / k;
        v->pan_k = k;
        if (font != v->pan_font || !v->pan.rgba)
            pan_build(v, font);
        if (v->pan.rgba) {
            int m = pan_px(&panel_fonts[font], PAN_MARGIN);
            pl[n++] = (Place){ &v->pan, m, m, 1, 1 };
        }
    }
    sub_render(v, w, h);                       /* text: at the frame's own size */
    if (v->sub_layer.rgba && v->sub_shown) {
        if (v->sub_bitmap) {                   /* where the subtitle's own canvas puts it */
            double sx = (double)w / v->sub_cw, sy = (double)h / v->sub_ch;
            pl[n] = (Place){ &v->sub_layer, (int)(v->sub_bx * sx), (int)(v->sub_by * sy), sx, sy };
        } else                                 /* text: centred, near the bottom */
            pl[n] = (Place){ &v->sub_layer, (w - v->sub_layer.w) / 2, h - v->sub_layer.h - (int)(h * 0.04), 1, 1 };
        n++;
    }
    return n;
}

#include "sub_font.h"

static int sub_has_glyph(unsigned u);

/* u as UTF-8 at o (u < 0x10000): how many bytes */
static int put_utf8(char *o, unsigned u)
{
    if (u < 0x80) {
        o[0] = (char)u;
        return 1;
    }
    if (u < 0x800) {
        o[0] = (char)(0xC0 | u >> 6);
        o[1] = (char)(0x80 | (u & 0x3F));
        return 2;
    }
    o[0] = (char)(0xE0 | u >> 12);
    o[1] = (char)(0x80 | (u >> 6 & 0x3F));
    o[2] = (char)(0x80 | (u & 0x3F));
    return 3;
}

/* UTF-8 (as FFmpeg's text subtitle decoders give) made plain: ASS's
   override blocks ({\i1} ...) dropped and \N, \n, \h made plain. utf8:
   kept as UTF-8, characters the subtitle font hasn't got as near ones or
   '?'; else Latin-1 (menus), the same for what isn't in it. */
static void sub_plain_cs(char *out, size_t size, const char *in, int utf8)
{
    size_t n = 0;
    while (*in && n + 4 < size) {
        unsigned c = (unsigned char)*in;
        if (c == '{' && strchr(in, '}')) {
            in = strchr(in, '}') + 1;
            continue;
        }
        if (c == '\\' && (in[1] == 'N' || in[1] == 'n')) {
            out[n++] = '\n';
            in += 2;
            continue;
        }
        if (c == '\\' && in[1] == 'h') {
            out[n++] = ' ';
            in += 2;
            continue;
        }
        if (c == '\r') {
            in++;
            continue;
        }
        if (c < 0x80) {
            out[n++] = (char)c;
            in++;
            continue;
        }
        {
            unsigned u = 0;
            int len = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
            u = len == 1 ? c : c & (0x3F >> (len - 1));
            for (int i = 1; i < len; i++) {
                if ((in[i] & 0xC0) != 0x80) {
                    len = i;
                    break;
                }
                u = u << 6 | (in[i] & 0x3F);
            }
            in += len;
            if (utf8 && u >= 0xA0 && sub_has_glyph(u))
                n += put_utf8(out + n, u);
            else if (u >= 0xA0 && u <= 0xFF)
                out[n++] = (char)u;
            else if (u == 0x2018 || u == 0x2019 || u == 0x2032)
                out[n++] = '\'';
            else if (u == 0x201C || u == 0x201D || u == 0x2033)
                out[n++] = '"';
            else if (u == 0x2013 || u == 0x2014 || u == 0x2012)
                out[n++] = '-';
            else if (u == 0x2026) {
                out[n++] = '.'; out[n++] = '.'; out[n++] = '.';
            } else if (u == 0x266A || u == 0x266B)
                out[n++] = '#';
            else if (u >= 0x80)
                out[n++] = '?';
        }
    }
    out[n] = 0;
    while (n && (out[n - 1] == '\n' || out[n - 1] == ' '))
        out[--n] = 0;
}

static void sub_plain(char *out, size_t size, const char *in) { sub_plain_cs(out, size, in, 1); }

static void sub_event_free(SubEvent *e)
{
    av_freep(&e->text);
    av_freep(&e->rgba);
}

static void sub_clear(ReelCore *v, int bitmaps_only)
{
    int j = 0;
    for (int i = 0; i < v->sev_n; i++) {
        if (!bitmaps_only || v->sev[i].rgba)
            sub_event_free(&v->sev[i]);
        else
            v->sev[j++] = v->sev[i];
    }
    v->sev_n = j;
    v->sub_key = 0;
    v->sev_gen++;
}

/* Keeps an event (taking its text or bitmap), in order of start */
static void sub_add(ReelCore *v, SubEvent *e)
{
    int i, lo = 0, hi = v->sev_n;
    while (lo < hi) {                         /* (sorted by start: the first within 1 ms of it) */
        int mid = lo + (hi - lo) / 2;
        if (v->sev[mid].start <= e->start - 0.001)
            lo = mid + 1;
        else
            hi = mid;
    }
    for (i = lo; i < v->sev_n && v->sev[i].start < e->start + 0.001; i++) {
        SubEvent *o = &v->sev[i];
        if (e->text && o->text && !strcmp(o->text, e->text)) {
            sub_event_free(e);                /* already have it (read again after a seek) */
            return;
        }
    }
    v->sev_gen++;                             /* (indices move from here on) */
    if (e->rgba) {                            /* a picture subtitle ends the one before */
        for (i = 0; i < v->sev_n; i++)
            if (v->sev[i].rgba && v->sev[i].start < e->start && v->sev[i].end > e->start)
                v->sev[i].end = e->start;
    }
    if (v->sev_n == v->sev_cap) {
        int drop = e->rgba ? -1 : 0;
        if (v->sev_cap < SUB_MAX) {
            SubEvent *n = av_realloc_array(v->sev, v->sev_cap ? v->sev_cap * 2 : 64, sizeof(*n));
            if (n) {
                v->sev = n;
                v->sev_cap = v->sev_cap ? v->sev_cap * 2 : 64;
                drop = -2;
            }
        }
        if (drop != -2 && !v->sev_n) {         /* (no memory for the first: it isn't kept) */
            sub_event_free(e);
            return;
        }
        if (drop != -2) {                      /* full: the oldest goes */
            sub_event_free(&v->sev[0]);
            memmove(v->sev, v->sev + 1, (v->sev_n - 1) * sizeof(*v->sev));
            v->sev_n--;
        }
    }
    if (e->rgba) {
        int bitmaps = 0;                      /* only a few pictures are kept */
        for (i = 0; i < v->sev_n; i++)
            bitmaps += v->sev[i].rgba != NULL;
        if (bitmaps >= SUB_BITMAPS)
            for (i = 0; i < v->sev_n; i++)
                if (v->sev[i].rgba) {
                    sub_event_free(&v->sev[i]);
                    memmove(v->sev + i, v->sev + i + 1, (v->sev_n - i - 1) * sizeof(*v->sev));
                    v->sev_n--;
                    break;
                }
    }
    for (i = v->sev_n; i > 0 && v->sev[i - 1].start > e->start; i--)
        ;
    memmove(v->sev + i + 1, v->sev + i, (v->sev_n - i) * sizeof(*v->sev));
    e->id = ++v->sub_ids;
    v->sev[i] = *e;
    v->sev_n++;
    v->sub_key = 0;
}

/* A decoded AVSubtitle into events; offset: added to its times (an
   external file's times are from 0; the video's may not be) */
static void sub_decoded(ReelCore *v, AVSubtitle *sub, double offset, int cw, int ch)
{
    double base = sub->pts != AV_NOPTS_VALUE ? sub->pts / (double)AV_TIME_BASE + offset : 0;
    double start = base + sub->start_display_time / 1000.0;
    double end = sub->end_display_time && sub->end_display_time != UINT32_MAX ?
                 base + sub->end_display_time / 1000.0 : INFINITY;
    int bx0 = INT_MAX, by0 = INT_MAX, bx1 = 0, by1 = 0;
    char text[1024] = "";
    size_t tn = 0;
    for (unsigned r = 0; r < sub->num_rects; r++) {
        AVSubtitleRect *rc = sub->rects[r];
        if (rc->type == SUBTITLE_BITMAP && rc->w > 0 && rc->h > 0) {
            bx0 = FFMIN(bx0, rc->x); by0 = FFMIN(by0, rc->y);
            bx1 = FFMAX(bx1, rc->x + rc->w); by1 = FFMAX(by1, rc->y + rc->h);
        } else if (rc->type == SUBTITLE_ASS && rc->ass) {
            const char *t = rc->ass;
            for (int commas = 0; *t && commas < 8; t++)   /* ReadOrder,Layer,Style,Name,MarginL,R,V,Effect, */
                if (*t == ',')
                    commas++;
            if (tn && tn + 1 < sizeof(text))
                text[tn++] = '\n';
            sub_plain(text + tn, sizeof(text) - tn, t);
            tn = strlen(text);
        } else if (rc->type == SUBTITLE_TEXT && rc->text) {
            if (tn && tn + 1 < sizeof(text))
                text[tn++] = '\n';
            sub_plain(text + tn, sizeof(text) - tn, rc->text);
            tn = strlen(text);
        }
    }
    if (!(bx1 > bx0 && by1 > by0) && !tn) {   /* nothing (no rectangles, or empty ones: FFmpeg's PGS
                                                 clear): ends the picture before */
        for (int i = 0; i < v->sev_n; i++)
            if (v->sev[i].rgba && v->sev[i].start <= start && v->sev[i].end > start)
                v->sev[i].end = start;
        v->sub_key = 0;
        return;
    }
    if (bx1 > bx0 && by1 > by0) {
        SubEvent e = { 0 };
        int w = bx1 - bx0, h = by1 - by0;
        e.start = start;
        e.end = end;
        e.x = bx0; e.y = by0; e.w = w; e.h = h;
        e.cw = cw > 0 ? cw : FFMAX(bx1, v->cur ? v->cur->width : 720);
        e.ch = ch > 0 ? ch : FFMAX(by1, v->cur ? v->cur->height : 576);
        if (!(e.rgba = av_mallocz((size_t)w * h * 4)))
            return;
        for (unsigned r = 0; r < sub->num_rects; r++) {
            AVSubtitleRect *rc = sub->rects[r];
            const uint32_t *pal = (const uint32_t *)rc->data[1];
            if (rc->type != SUBTITLE_BITMAP || !pal)
                continue;
            for (int y = 0; y < rc->h; y++)
                for (int x = 0; x < rc->w; x++) {
                    uint32_t c = pal[rc->data[0][y * rc->linesize[0] + x]];   /* 0xAARRGGBB */
                    unsigned a = c >> 24;
                    uint8_t *d = e.rgba + ((size_t)(rc->y - by0 + y) * w + (rc->x - bx0 + x)) * 4;
                    d[0] = (uint8_t)((c >> 16 & 255) * a / 255);
                    d[1] = (uint8_t)((c >> 8 & 255) * a / 255);
                    d[2] = (uint8_t)((c & 255) * a / 255);
                    d[3] = (uint8_t)a;
                }
        }
        sub_add(v, &e);
    }
    if (tn) {
        SubEvent e = { 0 };
        e.start = start;
        e.end = end;
        if (!(e.text = av_strdup(text)))
            return;
        sub_add(v, &e);
    }
}

/* A packet of the chosen subtitle stream, as it's read */
static void sub_packet(ReelCore *v, AVPacket *pkt)
{
    AVSubtitle sub;
    int got = 0;
    if (!v->sdec || pkt->stream_index != v->sub_stream)
        return;
    if (avcodec_decode_subtitle2(v->sdec, &sub, &got, pkt) >= 0 && got) {
        sub_decoded(v, &sub, 0, v->sdec->width, v->sdec->height);
        avsubtitle_free(&sub);
    }
}

/* The events on screen at t: a text one may run until the next starts */
static double sub_end(const ReelCore *v, int i)
{
    const SubEvent *e = &v->sev[i];
    if (isfinite(e->end))
        return e->end;
    for (int j = i + 1; j < v->sev_n; j++)
        if (v->sev[j].start > e->start && !v->sev[j].rgba == !e->rgba)
            return FFMIN(v->sev[j].start, e->start + 10);
    return e->start + 10;
}

/* Unicode u's place in the font, or -1 */
static int sub_glyph_index(unsigned u)
{
    int lo = 0, hi = SUB_GLYPHS - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (sub_cps[m] == u)
            return m;
        if (sub_cps[m] < u)
            lo = m + 1;
        else
            hi = m - 1;
    }
    return -1;
}

static int sub_has_glyph(unsigned u) { return sub_glyph_index(u) >= 0; }

/* The glyph for Unicode u ('?' for one the font hasn't got) */
static const SubGlyph *sub_glyph(const SubFont *f, unsigned u)
{
    int i = sub_glyph_index(u);
    return &f->g[i >= 0 ? i : '?' - 32];
}

static int sub_textw(const SubFont *f, const unsigned *t, int n)
{
    int w = 0;
    for (int i = 0; i < n; i++)
        w += sub_glyph(f, t[i])->adv;
    return w;
}

/* UTF-8 to Unicode (a bad byte as itself); returns how many */
static int sub_decode(unsigned *out, int max, const char *in)
{
    int n = 0;
    while (*in && n < max) {
        unsigned c = (unsigned char)*in, u;
        int len = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
        u = len == 1 ? c : c & (0x3F >> (len - 1));
        for (int i = 1; i < len; i++) {
            if ((in[i] & 0xC0) != 0x80) {
                len = 1;
                u = c;
                break;
            }
            u = u << 6 | (in[i] & 0x3F);
        }
        out[n++] = u;
        in += len;
    }
    return n;
}

/* The outline: cov spread by r, round (every pixel within dx² + dy² <=
   r² + r), into dil. In two passes rather than (2r + 1)² taps a pixel:
   row by row, the maxima over x - k .. x + k for k = 0 .. r (each from the
   last: two more taps), then for each pixel the maximum down its column of
   those, k being the disc's half-width on that row (Reel 0.1.28 took about
   120 M instructions over a 1080p subtitle line: a hitch at each change). */
static int sub_outline(const uint8_t *cov, uint8_t *dil, int w, int h, int r)
{
    size_t n = (size_t)w * h;
    uint8_t *hm = av_malloc(n * (r + 1));      /* hm + k * n: the row maxima over x ± k */
    int kw[64];                                /* the half-width on row dy: floor(sqrt(r² + r - dy²)) */
    if (!hm || r >= 64) {
        av_free(hm);
        return -1;
    }
    memcpy(hm, cov, n);
    for (int k = 1; k <= r; k++) {
        const uint8_t *p = hm + (k - 1) * n;
        uint8_t *q = hm + k * n;
        for (int y = 0; y < h; y++) {
            const uint8_t *c = cov + (size_t)y * w, *pr = p + (size_t)y * w;
            uint8_t *qr = q + (size_t)y * w;
            for (int x = 0; x < w; x++) {
                uint8_t m = pr[x];
                if (x - k >= 0 && c[x - k] > m)
                    m = c[x - k];
                if (x + k < w && c[x + k] > m)
                    m = c[x + k];
                qr[x] = m;
            }
        }
    }
    for (int dy = 0; dy <= r; dy++) {
        int k = 0;
        while ((k + 1) * (k + 1) <= r * r + r - dy * dy)
            k++;
        kw[dy] = k;
    }
    memset(dil, 0, n);
    for (int y = 0; y < h; y++) {
        uint8_t *d = dil + (size_t)y * w;
        for (int dy = -r; dy <= r; dy++) {
            const uint8_t *s;
            if (y + dy < 0 || y + dy >= h)
                continue;
            s = hm + kw[dy < 0 ? -dy : dy] * n + (size_t)(y + dy) * w;
            for (int x = 0; x < w; x++)
                d[x] = d[x] > s[x] ? d[x] : s[x];
        }
    }
    av_free(hm);
    return 0;
}

/* Text into the subtitle layer: white with a black outline, each line
   centred, long lines wrapped at spaces to fit dw */
static void sub_render_text(ReelCore *v, const char *utext, int dw, int dh)
{
    const SubFont *f = &sub_fonts[0];
    int maxw, lines = 0, starts[64], lens[64], widest = 0, b, w, h, r, tn;
    unsigned text[2048];
    uint8_t *cov, *dil;
    double want = dh * 0.052;                 /* about 5% of the picture's height */
    for (unsigned i = 0; i < sizeof(sub_fonts) / sizeof(sub_fonts[0]); i++)
        if (sub_fonts[i].size <= want * 1.15)
            f = &sub_fonts[i];
    r = FFMAX(2, f->size / 12);                /* the outline */
    b = r + 1;
    maxw = FFMAX(dw * 92 / 100 - 2 * b, f->size * 4);
    tn = sub_decode(text, 2048, utext);
    for (const unsigned *p = text, *end = text + tn; p < end && lines < 64;) {  /* lines, wrapped */
        const unsigned *nl = p;
        int n;
        while (nl < end && *nl != '\n')
            nl++;
        n = (int)(nl - p);
        while (n > 0 && lines < 64) {
            int take = n;
            if (sub_textw(f, p, n) > maxw) {
                int sp = -1, w0 = 0;
                for (int i = 0; i < n; i++) {
                    w0 += sub_glyph(f, p[i])->adv;
                    if (w0 > maxw)
                        break;
                    if (p[i] == ' ')
                        sp = i;
                }
                take = sp > 0 ? sp : FFMAX(1, n / 2);
            }
            starts[lines] = (int)(p - text);
            lens[lines] = take;
            widest = FFMAX(widest, sub_textw(f, p, take));
            lines++;
            p += take;
            n -= take;
            while (n > 0 && *p == ' ') {
                p++;
                n--;
            }
        }
        p = nl < end ? nl + 1 : end;
    }
    if (!lines || !widest) {
        layer_free(&v->sub_layer);
        return;
    }
    w = widest + 2 * b;
    h = lines * f->line + 2 * b;
    cov = av_mallocz((size_t)w * h);
    dil = av_mallocz((size_t)w * h);
    if (!cov || !dil || layer_alloc(&v->sub_layer, w, h) < 0) {
        av_free(cov);
        av_free(dil);
        layer_free(&v->sub_layer);
        return;
    }
    for (int l = 0; l < lines; l++) {
        const unsigned *t = text + starts[l];
        int x = b + (widest - sub_textw(f, t, lens[l])) / 2, y = b + l * f->line;
        for (int i = 0; i < lens[l]; i++) {
            const SubGlyph *g = sub_glyph(f, t[i]);
            const unsigned char *d = f->data + g->off;
            for (int j = 0; j < g->h; j++)
                for (int k = 0; k < g->w; k++) {
                    int px = x + g->x + k, py = y + g->y + j;
                    if (px >= 0 && py >= 0 && px < w && py < h && d[j * g->w + k] > cov[py * w + px])
                        cov[py * w + px] = d[j * g->w + k];
                }
            x += g->adv;
        }
    }
    if (sub_outline(cov, dil, w, h, r) < 0)
        memcpy(dil, cov, (size_t)w * h);        /* (no memory for it: no outline) */
    for (int i = 0; i < w * h; i++) {          /* white over black: premultiplied */
        uint8_t *d = v->sub_layer.rgba + (size_t)i * 4;
        d[0] = d[1] = d[2] = cov[i];
        d[3] = FFMAX(dil[i], cov[i]);
    }
    av_free(cov);
    av_free(dil);
}

/* The subtitle layer for the current picture's time, made again when what's
   on screen (or the picture's size, for text) changes */
static uint64_t sub_mix(uint64_t h, int x)
{
    for (int b = 0; b < 4; b++, x >>= 8)
        h = (h ^ (uint8_t)x) * 1099511628211ull;
    return h;
}

static void sub_render(ReelCore *v, int dw, int dh)
{
    char text[2048];
    size_t tn = 0;
    uint64_t key = 14695981039346656037ull;   /* FNV-1a of the size and the events' ids */
    int bitmap = -1;
    double t;
    if (v->cur && v->sfdec)
        sub_file_feed(v, v->cur_pts);
    if (v->sub_track < 0 || v->sub_hidden || !v->cur || !v->sev_n) {
        v->sub_shown = 0;
        return;
    }
    t = v->cur_pts;
    key = sub_mix(sub_mix(key, dw), dh);
    text[0] = 0;
    /* the events before sub_first had all ended by sub_first_t: from there,
       not from 0, while the picture's time goes on and none are added
       (a film's 2000 cues looked through on every picture otherwise) */
    if (v->sub_first_gen != v->sev_gen || t < v->sub_first_t || v->sub_first > v->sev_n) {
        v->sub_first = 0;
        v->sub_first_gen = v->sev_gen;
    }
    while (v->sub_first < v->sev_n && t >= sub_end(v, v->sub_first) && v->sev[v->sub_first].start <= t + 0.001)
        v->sub_first++;
    v->sub_first_t = t;
    for (int i = v->sub_first; i < v->sev_n && v->sev[i].start <= t + 0.001; i++) {
        if (t >= sub_end(v, i))
            continue;
        key = sub_mix(key, v->sev[i].id);
        if (v->sev[i].rgba)
            bitmap = i;                        /* the latest picture */
        else if (v->sev[i].text && tn + strlen(v->sev[i].text) + 2 < sizeof(text)) {
            if (tn)
                text[tn++] = '\n';
            strcpy(text + tn, v->sev[i].text);
            tn += strlen(v->sev[i].text);
        }
    }
    if (bitmap < 0 && !tn) {
        v->sub_shown = 0;
        return;
    }
    v->sub_shown = 1;
    key |= 1;                                  /* (never 0: none) */
    if (key == v->sub_key)
        return;
    v->sub_key = key;
    if (bitmap >= 0) {
        const SubEvent *e = &v->sev[bitmap];
        if (layer_alloc(&v->sub_layer, e->w, e->h) == 0)
            memcpy(v->sub_layer.rgba, e->rgba, (size_t)e->w * e->h * 4);
        v->sub_bitmap = 1;
        v->sub_bx = e->x; v->sub_by = e->y; v->sub_cw = e->cw; v->sub_ch = e->ch;
    } else {
        v->sub_bitmap = 0;
        sub_render_text(v, text, dw, dh);
    }
}

/* ---- subtitle tracks: the file's streams, then files added ---- */

/* Stream s of the picture's input read, or not: v->fmt, and the input
   opened again in its place after a live stream stopped (net_reopen), whose
   packets are the ones read from then on */
static void sub_read_stream(ReelCore *v, int s, enum AVDiscard discard)
{
    AVFormatContext *now = v->net ? v->net->vread : NULL;
    if (s < 0)
        return;
    if (v->fmt && s < (int)v->fmt->nb_streams)
        v->fmt->streams[s]->discard = discard;
    if (now && now != v->fmt && s < (int)now->nb_streams)
        now->streams[s]->discard = discard;
}

static void sub_close_track(ReelCore *v)
{
    sub_read_stream(v, v->sub_stream, AVDISCARD_ALL);
    v->sub_stream = -1;
    avcodec_free_context(&v->sdec);
    sub_file_free(v);
    sub_clear(v, 0);
    layer_free(&v->sub_layer);
    v->sub_shown = 0;
}

static void sub_file_free(ReelCore *v)
{
    for (int i = 0; i < v->sfn; i++)
        av_packet_free(&v->sfpkt[i]);
    av_freep(&v->sfpkt);
    av_freep(&v->sft);
    v->sfn = 0;
    v->sfnext = -1;
    avcodec_free_context(&v->sfdec);
}

/* A picture subtitle file's packets up to 2 s ahead of pos decoded into
   events. From the start of the one shown 10 s before pos after a seek, or
   when the picture went back (stepped back) past what was decoded: Blu-ray
   and DVD subtitles carry everything they need from such a point. */
#define SUBF_AHEAD 2.0
#define SUBF_BACK 10.0
static void sub_file_feed(ReelCore *v, double pos)
{
    if (!v->sfdec || !v->sfn)
        return;
    if ((v->sfnext > 0 && v->sft[v->sfnext - 1] > pos + SUBF_AHEAD + SUBF_BACK) ||
        (v->sfnext >= 0 && v->sfnext < v->sfn && v->sft[v->sfnext] < pos - SUBF_BACK))
        v->sfnext = -1;                        /* back before what was decoded, or far past it (a seek) */
    if (v->sfnext < 0) {
        int lo = 0, hi = v->sfn;               /* the first at or after pos - SUBF_BACK */
        while (lo < hi) {
            int mid = (lo + hi) / 2;
            if (v->sft[mid] < pos - SUBF_BACK) lo = mid + 1; else hi = mid;
        }
        avcodec_flush_buffers(v->sfdec);
        sub_clear(v, 1);
        v->sfnext = lo;
    }
    while (v->sfnext < v->sfn && v->sft[v->sfnext] <= pos + SUBF_AHEAD) {
        AVSubtitle sub;
        int got = 0;
        if (avcodec_decode_subtitle2(v->sfdec, &sub, &got, v->sfpkt[v->sfnext]) >= 0 && got) {
            sub_decoded(v, &sub, v->sfoff, v->sfdec->width, v->sfdec->height);
            avsubtitle_free(&sub);
        }
        v->sfnext++;
    }
}

/* ---- subtitle files' character sets ---- */

#include "sub_charsets.h"

static const char *const cs_names[REELCORE_CS_N] = {
    "Automatic", "UTF-8", "Western (Windows-1252)", "Central European (Windows-1250)",
    "Cyrillic (Windows-1251)", "Greek (Windows-1253)", "Turkish (Windows-1254)"
};

const char *reelcore_charset_name(int cs) { return cs >= 0 && cs < REELCORE_CS_N ? cs_names[cs] : ""; }

/* The length of the good UTF-8 sequence at p (n bytes left), or 0 */
static int utf8_len(const uint8_t *p, size_t n)
{
    unsigned c = p[0];
    int len = c < 0x80 ? 1 : c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
    if (!len || (size_t)len > n)
        return 0;
    for (int k = 1; k < len; k++)
        if ((p[k] & 0xC0) != 0x80)
            return 0;
    if ((c == 0xE0 && p[1] < 0xA0) || (c == 0xED && p[1] >= 0xA0) ||    /* (too long; UTF-16's halves) */
        (c == 0xF0 && p[1] < 0x90) || (c == 0xF4 && p[1] >= 0x90))
        return 0;
    return len;
}

static int utf8_ok(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n;) {
        int len = utf8_len(p + i, n - i);
        if (!len)
            return 0;
        i += len;
    }
    return 1;
}

/* Not UTF-8: which code page? More letters past ASCII than in it: Greek
   or Cyrillic, by the bytes that are common letters in one and rare in
   the other (Greek α ι τ, the accented vowels; Cyrillic о а и в я ы, and
   Т, which isn't Greek at all), capitals too; else
   Turkish if its own letters (ğ ı ş ...) are most of the few, else
   Western. (Central European isn't guessed: its letters are Western's.) */
static int cs_guess(const uint8_t *p, size_t n)
{
    size_t ascii = 0, high = 0, greek = 0, cyr = 0, turk = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned c = p[i];
        if ((c | 0x20) >= 'a' && (c | 0x20) <= 'z')
            ascii++;
        else if (c >= 0xC0) {
            high++;
            cyr += c == 0xD2;                  /* (Т: nothing in Greek) */
            c |= c < 0xDC ? 0x20 : 0;          /* (capitals as small letters: the same in both) */
            greek += c == 0xE1 || c == 0xE9 || c == 0xF4 || (c >= 0xDC && c <= 0xDF) || c >= 0xFC;
            cyr += c == 0xEE || c == 0xE0 || c == 0xE8 || c == 0xE2 || c == 0xFF || c == 0xFB;
            turk += c == 0xD0 || c == 0xDD || c == 0xDE || c == 0xF0 || c == 0xFD || c == 0xFE;
        }
    }
    if (high > ascii)
        return greek > cyr ? REELCORE_CS_1253 : REELCORE_CS_1251;
    if (turk >= 3 && turk * 3 > high)
        return REELCORE_CS_1254;
    return REELCORE_CS_1252;
}

/* The file's bytes as UTF-8, in code page cs (UTF-8: bad bytes as '?') */
static uint8_t *cs_to_utf8(const uint8_t *p, size_t n, int cs, size_t *outn)
{
    static const signed char table[REELCORE_CS_N] = { -1, -1, 0, 1, 2, 3, 4 };
    uint8_t *o = av_malloc(n * 3 + 1), *q = o;
    if (!o)
        return NULL;
    for (size_t i = 0; i < n;) {
        unsigned c = p[i], u;
        if (cs == REELCORE_CS_UTF8) {
            int len = utf8_len(p + i, n - i);
            if (len) {
                memcpy(q, p + i, len);
                q += len;
                i += len;
            } else {
                *q++ = '?';
                i++;
            }
            continue;
        }
        u = c < 0x80 ? c : sub_cp_high[table[cs]][c - 0x80];
        q += put_utf8((char *)q, u == 0xFFFD ? '?' : u);
        i++;
    }
    *q = 0;
    *outn = (size_t)(q - o);
    return o;
}

/* The whole file (up to max), or NULL */
static uint8_t *file_slurp(const char *path, size_t max, size_t *outn)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b = NULL;
    size_t n = 0, cap = 0;
    if (!f)
        return NULL;
    for (;;) {
        size_t got;
        if (n == cap) {
            uint8_t *nb;
            if (cap >= max || !(nb = av_realloc(b, cap = cap ? cap * 2 : 65536))) {
                av_free(b);
                fclose(f);
                return NULL;
            }
            b = nb;
        }
        if (!(got = fread(b + n, 1, cap - n, f)))
            break;
        n += got;
    }
    fclose(f);
    *outn = n;
    return b;
}

typedef struct { const uint8_t *p; size_t n, pos; } MemIn;

static int mem_read(void *o, uint8_t *buf, int size)
{
    MemIn *m = o;
    size_t k = FFMIN((size_t)size, m->n - m->pos);
    if (!k)
        return AVERROR_EOF;
    memcpy(buf, m->p + m->pos, k);
    m->pos += k;
    return (int)k;
}

static int64_t mem_seek(void *o, int64_t off, int whence)
{
    MemIn *m = o;
    int64_t to;
    if (whence == AVSEEK_SIZE)
        return (int64_t)m->n;
    whence &= ~AVSEEK_FORCE;
    to = whence == SEEK_SET ? off : whence == SEEK_CUR ? (int64_t)m->pos + off : whence == SEEK_END ? (int64_t)m->n + off : -1;
    if (to < 0 || to > (int64_t)m->n)
        return AVERROR(EINVAL);
    m->pos = (size_t)to;
    return to;
}

#define SUB_FILE_MAX (16 << 20)

static int sub_read_file(ReelCore *v, const char *path);

int reelcore_set_subtitle_charset(ReelCore *v, int cs)
{
    int t = v->sub_track;
    if (cs < 0 || cs >= REELCORE_CS_N)
        return AVERROR(EINVAL);
    if (cs == v->sub_cs)
        return 0;
    v->sub_cs = cs;
    if (!v->ready || t < 0 || !v->sub_tracks[t].path)
        return 0;
    sub_close_track(v);                         /* the file shown: read again */
    v->sub_track = t;
    return sub_read_file(v, v->sub_tracks[t].path);
}

int reelcore_subtitle_charset_used(const ReelCore *v)
{
    return v->ready && v->sub_track >= 0 && v->sub_tracks[v->sub_track].path ? v->sub_cs_used : -1;
}

/* the subtitle format a file's name says it is: the part after the last
   '/' (RISC OS) or '.', if that's after the last directory separator */
static const AVInputFormat *sub_ext_format(const char *path)
{
    static const char *const map[][2] = {
        { "srt", "srt" }, { "ass", "ass" }, { "ssa", "ass" }, { "vtt", "webvtt" },
        { "sub", "microdvd" }, { "smi", "sami" }, { "sami", "sami" },
    };
    const char *slash = strrchr(path, '/'), *dot = strrchr(path, '.'), *e;
    size_t i;
    if (slash && (!dot || slash > dot))
        e = slash + 1;      /* RISC OS: Film/srt (directories are '.') */
    else if (dot && !strchr(dot, '/'))
        e = dot + 1;
    else
        return NULL;
    for (i = 0; i < FF_ARRAY_ELEMS(map); i++)
        if (!av_strcasecmp(e, map[i][0]))
            return av_find_input_format(map[i][1]);
    return NULL;
}

/* Reads a whole subtitle file into events (a picture one: its packets) */
static int sub_read_file(ReelCore *v, const char *path)
{
    AVFormatContext *fc = NULL;
    AVCodecContext *dec = NULL;
    AVPacket *pkt = av_packet_alloc();
    double offset = v->fmt && v->fmt->start_time != AV_NOPTS_VALUE ? v->fmt->start_time / (double)AV_TIME_BASE : 0;
    int s, ret, n = 0;
    size_t rn = 0, cn = 0;
    uint8_t *raw = file_slurp(path, SUB_FILE_MAX, &rn), *conv = NULL;
    AVIOContext *pb = NULL;
    const AVInputFormat *ifmt;
    MemIn mi;
    if (!pkt) {
        av_free(raw);
        return AVERROR(ENOMEM);
    }
    v->sub_cs_used = REELCORE_CS_UTF8;
    /* text that isn't UTF-8 (FFmpeg would drop every line): made UTF-8
       here. Not UTF-16 with its mark (FFmpeg reads that), nor anything
       with a nul in it (pictures: .sup ...) */
    if (raw && rn && !(rn >= 2 && ((raw[0] == 0xFF && raw[1] == 0xFE) || (raw[0] == 0xFE && raw[1] == 0xFF))) &&
        !memchr(raw, 0, rn) && (v->sub_cs != REELCORE_CS_AUTO || !utf8_ok(raw, rn))) {
        int cs = v->sub_cs == REELCORE_CS_AUTO ? cs_guess(raw, rn) : v->sub_cs;
        if (!(cs == REELCORE_CS_UTF8 && utf8_ok(raw, rn)) && (conv = cs_to_utf8(raw, rn, cs, &cn))) {
            uint8_t *iob = av_malloc(4096);
            mi = (MemIn){ conv, cn, 0 };
            if (!iob || !(pb = avio_alloc_context(iob, 4096, 0, &mi, mem_read, NULL, mem_seek)) ||
                !(fc = avformat_alloc_context())) {
                if (pb) {
                    av_freep(&pb->buffer);
                    avio_context_free(&pb);
                } else
                    av_free(iob);
                av_freep(&conv);
                pb = NULL;
            } else {
                fc->pb = pb;
                fc->flags |= AVFMT_FLAG_CUSTOM_IO;
            }
        }
        if (conv)
            v->sub_cs_used = cs;
        av_log(NULL, AV_LOG_INFO, "reelcore: %s read as %s\n", path, cs_names[cs]);
    }
    av_freep(&raw);
    ret = avformat_open_input(&fc, path, NULL, NULL);
    if (ret < 0 && (ifmt = sub_ext_format(path))) {
        /* FFmpeg's probe turned it down (an .srt whose first cue has no
           number, say): try again as what its name says it is */
        if (pb) {   /* (the probe gave pb back rewound, with what it read) */
            if ((fc = avformat_alloc_context())) {
                fc->pb = pb;
                fc->flags |= AVFMT_FLAG_CUSTOM_IO;
            }
        }
        if (!pb || fc)
            ret = avformat_open_input(&fc, path, ifmt, NULL);
        if (ret >= 0)
            av_log(NULL, AV_LOG_INFO, "reelcore: %s read as %s by its name\n", path, ifmt->name);
    }
    if (ret < 0 ||
        (ret = avformat_find_stream_info(fc, NULL)) < 0 ||
        (ret = s = av_find_best_stream(fc, AVMEDIA_TYPE_SUBTITLE, -1, -1, NULL, 0)) < 0 ||
        !(dec = open_decoder(fc->streams[s]))) {
        av_log(NULL, AV_LOG_WARNING, "reelcore: can't read subtitles from %s (%s)\n", path,
               ret < 0 ? av_err2str(ret) : "no decoder");
        av_packet_free(&pkt);
        avformat_close_input(&fc);
        if (pb) {
            av_freep(&pb->buffer);
            avio_context_free(&pb);
        }
        av_free(conv);
        return ret < 0 ? ret : AVERROR_DECODER_NOT_FOUND;
    }
    if (dec->codec_descriptor && (dec->codec_descriptor->props & AV_CODEC_PROP_BITMAP_SUB)) {
        AVRational tb = fc->streams[s]->time_base;
        double last = 0;
        int cap = 0;
        while (av_read_frame(fc, pkt) >= 0) {
            if (pkt->stream_index == s && pkt->size > 0) {
                if (v->sfn == cap) {                   /* (twice as many each time) */
                    int nc = cap ? cap * 2 : 256;
                    AVPacket **np = av_realloc_array(v->sfpkt, nc, sizeof(*np));
                    double *nt = np ? av_realloc_array(v->sft, nc, sizeof(*nt)) : NULL;
                    if (np)
                        v->sfpkt = np;
                    if (nt) {
                        v->sft = nt;
                        cap = nc;
                    }
                }
                if (v->sfn == cap || !(v->sfpkt[v->sfn] = av_packet_clone(pkt))) {
                    av_packet_unref(pkt);
                    break;                     /* (no memory: the subtitles read so far) */
                }
                if (pkt->pts != AV_NOPTS_VALUE)
                    last = pkt->pts * av_q2d(tb) + offset;
                v->sft[v->sfn++] = last;
            }
            av_packet_unref(pkt);
        }
        av_log(NULL, AV_LOG_VERBOSE, "reelcore: %d picture subtitle packets from %s\n", v->sfn, path);
        av_packet_free(&pkt);
        avformat_close_input(&fc);
        if (pb) {
            av_freep(&pb->buffer);
            avio_context_free(&pb);
        }
        av_free(conv);
        v->sfdec = dec;                        /* decoded as the picture comes to them (sub_file_feed) */
        v->sfoff = offset;
        v->sfnext = -1;
        return 0;
    }
    while (av_read_frame(fc, pkt) >= 0) {
        if (pkt->stream_index == s) {
            AVSubtitle sub;
            int got = 0;
            if (avcodec_decode_subtitle2(dec, &sub, &got, pkt) >= 0 && got) {
                sub_decoded(v, &sub, offset, dec->width, dec->height);
                avsubtitle_free(&sub);
                n++;
            }
        }
        av_packet_unref(pkt);
    }
    av_log(NULL, AV_LOG_VERBOSE, "reelcore: %d subtitles from %s\n", n, path);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    avformat_close_input(&fc);
    if (pb) {
        av_freep(&pb->buffer);
        avio_context_free(&pb);
    }
    av_free(conv);
    return 0;
}

/* The text on screen at the current picture (pictures: "[picture]") */
int reelcore_subtitle_text(const ReelCore *v, char *buf, int size)
{
    int n = 0;
    buf[0] = 0;
    if (v->sub_track < 0 || !v->cur)
        return 0;
    for (int i = 0; i < v->sev_n && v->sev[i].start <= v->cur_pts + 0.001; i++) {
        if (v->cur_pts >= sub_end(v, i))
            continue;
        n += snprintf(buf + n, n < size ? size - n : 0, "%s%s", n ? "\n" : "",
                      v->sev[i].text ? v->sev[i].text : "[picture]");
    }
    return n;
}

int reelcore_subtitle_tracks(const ReelCore *v) { return v->ready ? v->sub_n : 0; }

void reelcore_show_subtitles(ReelCore *v, int on) { v->sub_hidden = !on; }
int reelcore_subtitles_shown(const ReelCore *v) { return v->sub_track >= 0 && !v->sub_hidden; }
int reelcore_subtitle_track(const ReelCore *v) { return v->sub_track; }

int reelcore_subtitle_track_name(const ReelCore *v, int i, char *buf, int size)
{
    const SubTrack *t;
    if (!v->ready || i < 0 || i >= v->sub_n)
        return AVERROR(EINVAL);
    t = &v->sub_tracks[i];
    if (t->path) {                       /* the leaf: RISC OS after the last '.', Unix the last '/' */
        const char *leaf = strrchr(t->path, t->path[0] == '/' ? '/' : '.');
        return snprintf(buf, size, "File: %s", leaf ? leaf + 1 : t->path);
    } else {
        AVStream *st = v->fmt->streams[t->stream];
        AVDictionaryEntry *lang = av_dict_get(st->metadata, "language", NULL, 0);
        AVDictionaryEntry *title = av_dict_get(st->metadata, "title", NULL, 0);
        return snprintf(buf, size, "%s%s%s%s(%s)%s", title ? title->value : "", title && lang ? ", " : "",
                        lang ? lang->value : "", title || lang ? " " : "",
                        avcodec_get_name(st->codecpar->codec_id),
                        st->disposition & AV_DISPOSITION_FORCED ? ", forced" : "");
    }
}

int reelcore_set_subtitle_track(ReelCore *v, int i)
{
    if (!v->ready)
        return AVERROR(EAGAIN);
    if (i >= v->sub_n)
        return AVERROR(EINVAL);
    if (i == v->sub_track)
        return 0;
    sub_close_track(v);
    v->sub_track = i < 0 ? -1 : i;
    if (i < 0)
        return 0;
    if (v->sub_tracks[i].path)
        return sub_read_file(v, v->sub_tracks[i].path);
    {
        AVStream *st = v->fmt->streams[v->sub_tracks[i].stream];
        if (!(v->sdec = open_decoder(st))) {
            v->sub_track = -1;
            return AVERROR_DECODER_NOT_FOUND;
        }
        v->sub_stream = v->sub_tracks[i].stream;
        sub_read_stream(v, v->sub_stream, AVDISCARD_DEFAULT);
    }
    /* its packets from here: read from the picture shown again */
    if (v->cur && !v->need_first)
        return reelcore_seek(v, reelcore_position(v));
    return 0;
}

int reelcore_add_subtitle_file(ReelCore *v, const char *path)
{
    int i, ret;
    if (!v->ready)
        return AVERROR(EAGAIN);
    for (i = 0; i < v->sub_n; i++)
        if (v->sub_tracks[i].path && !strcmp(v->sub_tracks[i].path, path))
            break;
    if (i == v->sub_n) {
        if (v->sub_n == SUB_TRACKS || !(v->sub_tracks[i].path = av_strdup(path)))
            return AVERROR(ENOMEM);
        v->sub_tracks[i].stream = -1;
        v->sub_n++;
    }
    v->sub_track = -2;                          /* (so it's read again even if chosen) */
    sub_close_track(v);
    v->sub_track = i;
    if ((ret = sub_read_file(v, path)) < 0) {
        av_freep(&v->sub_tracks[i].path);
        memmove(v->sub_tracks + i, v->sub_tracks + i + 1, (v->sub_n - i - 1) * sizeof(*v->sub_tracks));
        v->sub_n--;
        v->sub_track = -1;
        return ret;
    }
    return i;
}

/* At setup: the file's subtitle streams; one marked default or forced is
   chosen (as mpv does), else none */
static void sub_setup(ReelCore *v)
{
    int pick = -1;
    v->sub_track = -1;
    v->sub_stream = -1;
    for (unsigned s = 0; s < v->fmt->nb_streams && v->sub_n < SUB_TRACKS; s++) {
        AVStream *st = v->fmt->streams[s];
        if (st->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE || !avcodec_find_decoder(st->codecpar->codec_id))
            continue;
        if (pick < 0 && st->disposition & (AV_DISPOSITION_DEFAULT | AV_DISPOSITION_FORCED))
            pick = v->sub_n;
        v->sub_tracks[v->sub_n].stream = s;
        v->sub_tracks[v->sub_n].path = NULL;
        v->sub_n++;
    }
    if (pick >= 0)
        reelcore_set_subtitle_track(v, pick);
}

/* ---------------------------------------------------------------- chapters */

int reelcore_chapters(const ReelCore *v) { return v->ready ? (int)v->fmt->nb_chapters : 0; }

double reelcore_chapter_start(const ReelCore *v, int i)
{
    const AVChapter *c;
    double start;
    if (!v->ready || i < 0 || i >= (int)v->fmt->nb_chapters)
        return -1;
    start = v->fmt->start_time != AV_NOPTS_VALUE ? v->fmt->start_time / (double)AV_TIME_BASE : 0;
    c = v->fmt->chapters[i];
    return FFMAX(0, c->start * av_q2d(c->time_base) - start);
}

int reelcore_chapter_title(const ReelCore *v, int i, char *buf, int size)
{
    AVDictionaryEntry *t;
    if (!v->ready || i < 0 || i >= (int)v->fmt->nb_chapters)
        return AVERROR(EINVAL);
    t = av_dict_get(v->fmt->chapters[i]->metadata, "title", NULL, 0);
    if (t) {
        char plain[256];
        sub_plain_cs(plain, sizeof(plain), t->value, 0);   /* (UTF-8 to Latin-1) */
        return snprintf(buf, size, "%s", plain);
    }
    return snprintf(buf, size, "Chapter %d", i + 1);
}

int reelcore_chapter_at(const ReelCore *v, double pos)
{
    int n = reelcore_chapters(v), c = -1;
    for (int i = 0; i < n; i++)
        if (reelcore_chapter_start(v, i) <= pos + 0.05)
            c = i;
    return c;
}

/* ----------------------------------------------------------- frame steps */

/* The ARMX6's VPU waited for, or not (as playing: open_hw_h264) */
static void vpu_wait(ReelCore *v, int on)
{
    if (v->vc && v->vc_vpu)
        av_opt_set_int(v->vdec, "wait", on, AV_OPT_SEARCH_CHILDREN);
}

int reelcore_step(ReelCore *v)
{
    if (!v->ready || !v->paused)
        return AVERROR(EINVAL);
    if (v->need_first)
        return reelcore_update(v);
    vpu_wait(v, 1);                        /* (one key press, one picture: waited for) */
    for (int tries = 0; !v->qn && tries < 200; tries++) {
        int before = v->n_decoded;
        fill(v);
        if (!v->qn && v->eof_demux && v->vflushed && v->n_decoded == before && !v->vpk_n)
            break;
    }
    vpu_wait(v, 0);
    if (!v->qn)
        return REELCORE_SAME_FRAME;
    if (v->cur)
        hist_push(v, v->cur, v->cur_pts);  /* (a step back again is at once) */
    pre_collect(v, 1);
    take_frame(v);
    v->n_shown++;
    v->pause_pos = v->cur_pts;
    v->stepped = 1;
    return REELCORE_NEW_FRAME;
}

int reelcore_step_back(ReelCore *v)
{
    double d = v->fps > 0 ? 1 / v->fps : 0.04, pos;
    int ret;
    if (!v->ready || !v->paused || !v->cur)
        return AVERROR(EINVAL);
    if (v->need_first)
        return AVERROR(EAGAIN);
    while (v->hist_n && v->hist_pts[v->hist_n - 1] >= v->cur_pts - 0.001)
        av_frame_free(&v->hist[--v->hist_n]);          /* (not before this one) */
    if (v->hist_n && v->qn < QMAX) {
        /* the picture before, kept: at once; the one shown goes back to the
           front of the queue for a step forward */
        memmove(v->q + 1, v->q, v->qn * sizeof(v->q[0]));
        memmove(v->qpts + 1, v->qpts, v->qn * sizeof(v->qpts[0]));
        v->q[0] = v->cur;
        v->qpts[0] = v->cur_pts;
        v->qn++;
        v->cur = v->hist[--v->hist_n];
        cur_changed(v);
        v->cur_pts = v->hist_pts[v->hist_n];
        v->pause_pos = v->cur_pts;
        if (v->sfdec)
            sub_file_feed(v, v->cur_pts);
        v->stepped = 1;
        return REELCORE_NEW_FRAME;
    }
    pos = reelcore_position(v) - 1.5 * d;
    if (pos < 0)
        pos = 0;
    v->stepped = 1;
    hist_clear(v);
    v->bstep = 1;                                      /* keep the ones before it this time */
    ret = reelcore_seek(v, pos);
    if (ret < 0)
        v->bstep = 0;
    return ret;
}

static void fill_black(uint8_t *p, int pitch, int x, int y, int w, int h)
{
    for (int j = 0; j < h; j++)
        memset(p + (y + j) * pitch + x * 4, 0, (size_t)w * 4);
}

/* Where the picture goes in w x h (x, y, rw x rh; the rest bars), and the
   part of the frame shown (cx, cy, cw x ch), for flags */
static void place_picture(const ReelCore *v, int fw, int fh, int w, int h, int flags,
                          int *px, int *py, int *prw, int *prh, int *pcx, int *pcy, int *pcw, int *pch)
{
    int x = 0, y = 0, rw = w, rh = h, cx = 0, cy = 0, cw = fw, ch = fh;
    if (flags & (REELCORE_FILL | REELCORE_ORIGINAL)) {
        /* the whole picture at scale s (display pixels, aspect applied):
           fill = cover the rectangle, original = 1:1; what's outside the
           rectangle is cropped, what's left over gets bars */
        double s = flags & REELCORE_FILL ? FFMAX((double)w / v->w, (double)h / v->h) : 1.0;
        double dw = v->w * s, dh = v->h * s;
        rw = FFMAX(dw < w ? (int)(dw + 0.5) : w, 1);
        rh = FFMAX(dh < h ? (int)(dh + 0.5) : h, 1);
        cw = FFMIN(FFMAX((int)(fw * rw / dw + 0.5), 1), fw);
        ch = FFMIN(FFMAX((int)(fh * rh / dh + 0.5), 1), fh);
        cx = (fw - cw) / 2;
        cy = (fh - ch) / 2;
        x = (w - rw) / 2;
        y = (h - rh) / 2;
    } else if (!(flags & REELCORE_STRETCH)) {
        rh = h;
        rw = (int)av_rescale(h, v->w, v->h);
        if (rw > w) {
            rw = w;
            rh = (int)av_rescale(w, v->h, v->w);
        }
        rw = FFMAX(rw, 1);
        rh = FFMAX(rh, 1);
        x = (w - rw) / 2;
        y = (h - rh) / 2;
    }
    *px = x; *py = y; *prw = rw; *prh = rh;
    *pcx = cx; *pcy = cy; *pcw = cw; *pch = ch;
}

int reelcore_place(const ReelCore *v, int w, int h, int flags, int *x, int *y, int *rw, int *rh)
{
    AVFrame *f = v->cur;
    int cx, cy, cw, ch;
    if (!f)
        return AVERROR(EAGAIN);
    if (w < 1 || h < 1)
        return AVERROR(EINVAL);
    place_picture(v, f->width, f->height, w, h, flags, x, y, rw, rh, &cx, &cy, &cw, &ch);
    return 0;
}

double reelcore_queued_time(ReelCore *v)
{
    double t;
    if (!v->qn || v->paused || !v->ready)
        return 0;
    t = (v->qpts[v->qn - 1] - clock_now(v)) / v->speed;
    return t > 0 ? t : 0;
}

int reelcore_draw_pixels(ReelCore *v, void *pixels, int pitch, int w, int h, int bgr, int flags)
{
    uint8_t *p = pixels;
    AVFrame *f = cur_frame(v);
    int x, y, rw, rh, cx, cy, cw, ch;

    if (!f)
        return AVERROR(EAGAIN);
    if (w < 1 || h < 1)
        return AVERROR(EINVAL);
    place_picture(v, f->width, f->height, w, h, flags, &x, &y, &rw, &rh, &cx, &cy, &cw, &ch);
    if ((x || y || rw < w || rh < h) && !(flags & REELCORE_NO_BORDERS)) {
        fill_black(p, pitch, 0, 0, w, y);
        fill_black(p, pitch, 0, y + rh, w, h - y - rh);
        fill_black(p, pitch, 0, y, x, rh);
        fill_black(p, pitch, x + rw, y, w - x - rw, rh);
    }
    /* RGBA/BGRA: the fourth byte isn't shown, and these get swscale's NEON */
    {
        int ret = convert(v, p + y * pitch + x * 4, pitch, rw, rh,
                          bgr ? AV_PIX_FMT_BGRA : AV_PIX_FMT_RGBA, cx, cy, cw, ch, !!(flags & REELCORE_ONE_CORE));
        if (ret == 0) {
            Place pl[2];
            int n = layers_place(v, pl, rw, rh, 1);
            for (int i = 0; i < n; i++)
                layer_blend_rgb(&pl[i], p + y * pitch + x * 4, pitch, rw, rh, bgr);
        }
        return ret;
    }
}

int reelcore_layers_shown(const ReelCore *v)
{
    return v && (v->pan_rows > 0 || (v->sub_layer.rgba && v->sub_shown));
}

/* ---- the picture converted and scaled in hardware (the ARMX6's IPU2) ---- */

static int rgb_refuse(ReelCore *v, const char *why)
{
    v->rgb_refused++;
    if (strcmp(why, v->rgb_said)) {            /* (each new reason once) */
        snprintf(v->rgb_said, sizeof(v->rgb_said), "%s", why);
        av_log(NULL, AV_LOG_INFO, "reelcore: not by the IPU: %s\n", why);
    }
    return AVERROR(ENOSYS);
}

/* the way hwvideo_frame_show took logged when it changes, with why a
   better one wasn't used (ours, when we left the GPU out; hwvideo's too,
   unless that explains it all: IPU2 is the next way) */
static void say_way(ReelCore *v, int way, const char *ours)
{
#ifdef REELCORE_HWVIDEO
    if (way != v->rgb_way) {
        const char *why = ours && way == HWVIDEO_SHOW_IPU2 ? "" : hwvideo_show_why();
        if (!why)
            why = "";
        av_log(NULL, AV_LOG_INFO, "reelcore: pictures shown by %s%s%s%s%s\n", hwvideo_show_way_name(way),
               ours ? ": " : "", ours ? ours : "", *why ? ours ? "; " : ": " : "", why);
        v->rgb_way = way;
    }
#else
    (void)v; (void)way; (void)ours;
#endif
}

#ifdef REELCORE_HWVIDEO
_Static_assert(REELCORE_HW_WAY_NONE == HWVIDEO_SHOW_NONE && REELCORE_HW_WAY_GPU == HWVIDEO_SHOW_GPU &&
               REELCORE_HW_WAY_IPU2 == HWVIDEO_SHOW_IPU2 && REELCORE_HW_WAY_CPU == HWVIDEO_SHOW_CPU,
               "reelcore's ways are hwvideo's");
#endif

int reelcore_draw_hw_start(ReelCore *v, void *pixels, int pitch, int sx, int sy, int w, int h, int bgr, int flags)
{
#ifdef REELCORE_HWVIDEO
    AVFrame *f = cur_frame(v);
    hwvideo_frame *hf;
    hwvideo_rect rect;
    uint8_t *p = pixels;
    int x, y, rw, rh, cx, cy, cw, ch, x8, w8, h2, r;
    unsigned how = 0;
    if (!f)
        return AVERROR(EAGAIN);
    if (v->rgb_frame)
        return AVERROR(EBUSY);
    if (!v->vc_rgb)
        return AVERROR(ENOSYS);                /* (not the VPU, or not asked for: nothing to say) */
    if (reelcore_layers_shown(v))
        return rgb_refuse(v, "something drawn over the picture");
    if (!(hf = hwvideo_frame_find(f->data[0])))
        return rgb_refuse(v, "not the VPU's own picture (copied or deinterlaced)");
    place_picture(v, f->width, f->height, w, h, flags, &x, &y, &rw, &rh, &cx, &cy, &cw, &ch);
    if (cx || cy || cw != f->width || ch != f->height)
        return rgb_refuse(v, "the picture cropped (hwvideo shows all of it)");
    /* IPU2 (the way after the GPU) writes w x h with w a multiple of 8 and
       h even, from an address in 8s: the picture a few pixels narrower
       (shorter), centred, the strips beside it black, whichever way shows
       it (so the ARM's nearest-pixel way is never needed for the size) */
    x8 = (x + 1) & ~1;
    w8 = (rw - (x8 - x)) & ~7;
    h2 = rh & ~1;
    if (pitch & 7 || ((uintptr_t)p & 7))
        return rgb_refuse(v, "the destination not in 8-byte steps");
    x8 += ((rw - (x8 - x) - w8) / 2) & ~1;
    if (w8 < 8 || h2 < 2 || f->width > 4 * w8 || f->height > 4 * h2)
        return rgb_refuse(v, "shrunk more than 4:1 (or too small)");
    if (f->colorspace == AVCOL_SPC_BT709)
        how |= HWVIDEO_SHOW_BT709;
    if (f->color_range == AVCOL_RANGE_JPEG)
        how |= HWVIDEO_SHOW_FULL_RANGE;
    if ((long)f->width * f->height > v->gpu_max && h2 != f->height)
        how |= HWVIDEO_SHOW_NO_GPU;            /* (at its own height the GPU's is the quicker: GPU_MAX_PIXELS) */
    if (bgr) {                                 /* (only the GPU writes TRGB) */
        if (how & HWVIDEO_SHOW_NO_GPU)
            return rgb_refuse(v, "the screen's colours are TRGB (IPU2 writes TBGR), the picture over 720p for the GPU "
                              "to scale");
        how |= HWVIDEO_SHOW_NO_IPU;
    }
    if (av_gettime_relative() < v->arm_way_retry)
        return rgb_refuse(v, "hwvideo could only use the ARM lately (swscale is quicker)");
    rect = (hwvideo_rect){ sx + x8, sy + y, w8, h2, 0, 0 };
    r = hwvideo_frame_show(hf, &rect, 1, w8, h2, how);
    if (r != HWVIDEO_OK)
        return rgb_refuse(v, hwvideo_show_why() && *hwvideo_show_why() ? hwvideo_show_why() : "refused");
    say_way(v, hwvideo_show_way(),
            how & HWVIDEO_SHOW_NO_GPU ? "not the GPU to scale pictures over 720p (REELCORE_GPU_MAX)" : NULL);
    if (hwvideo_show_way() == HWVIDEO_SHOW_CPU) {
        v->arm_way_wait = v->arm_way_wait ? FFMIN(2 * v->arm_way_wait, ARM_WAY_RETRY_MAX_US) : ARM_WAY_RETRY_US;
        v->arm_way_retry = av_gettime_relative() + v->arm_way_wait;
    } else
        v->arm_way_wait = 0;
    if (!(v->rgb_frame = av_frame_clone(f))) {     /* (held until it's on the screen) */
        hwvideo_show_wait(hf, -1);
        return AVERROR(ENOMEM);
    }
    v->rgb_t0 = av_gettime_relative();
    if (x8 > x)
        fill_black(p, pitch, x, y, x8 - x, rh);
    if (x + rw > x8 + w8)
        fill_black(p, pitch, x8 + w8, y, x + rw - (x8 + w8), rh);
    if (rh > h2)
        fill_black(p, pitch, x8, y + h2, w8, rh - h2);
    return 0;
#else
    (void)v; (void)pixels; (void)pitch; (void)sx; (void)sy; (void)w; (void)h; (void)bgr; (void)flags;
    return AVERROR(ENOSYS);
#endif
}

#ifdef REELCORE_HWVIDEO
static hwvideo_frame *shown_frame(const ReelCore *v)
{
    return v->rgb_frame ? hwvideo_frame_find(v->rgb_frame->data[0]) : NULL;
}
#endif

/* The picture being shown looked at again (IPU2's tiles move on inside
   hwvideo_show_done): called often while decoding too, not only when the
   program asks, so IPU2's tiles follow one another closely. */
static void rgb_advance(ReelCore *v)
{
#ifdef REELCORE_HWVIDEO
    if (v->rgb_frame && !v->rgb_done) {
        hwvideo_frame *hf = shown_frame(v);
        v->rgb_done = !hf || hwvideo_show_done(hf);
    }
#else
    (void)v;
#endif
}

int reelcore_draw_hw_poll(ReelCore *v)
{
#ifdef REELCORE_HWVIDEO
    if (!v || !v->rgb_frame)
        return 1;
    rgb_advance(v);
    if (!v->rgb_done)
        return 0;
    v->rgb_done = 0;
    av_frame_free(&v->rgb_frame);
    v->rgb_n++;
    v->t_rgb += av_gettime_relative() - v->rgb_t0;
    return 1;
#else
    (void)v;
    return 1;
#endif
}

int reelcore_draw_hw_busy(const ReelCore *v)
{
    return v && v->rgb_frame ? v->rgb_way : REELCORE_HW_WAY_NONE;
}

volatile const uint32_t *reelcore_draw_hw_pollword(const ReelCore *v)
{
#ifdef REELCORE_HWVIDEO
    return v && v->rgb_frame && !v->rgb_done && v->rgb_way == HWVIDEO_SHOW_IPU2 ? hwvideo_rgb_pollword() : NULL;
#else
    (void)v;
    return NULL;
#endif
}

int reelcore_draw_hw_ready(ReelCore *v)
{
#ifdef REELCORE_HWVIDEO
    AVFrame *f;
    return v && v->vc_rgb && !v->rgb_frame && !reelcore_layers_shown(v) && (f = cur_frame(v)) != NULL &&
           hwvideo_frame_find(f->data[0]) != NULL;
#else
    (void)v;
    return 0;
#endif
}

void reelcore_draw_hw_stop(ReelCore *v)
{
#ifdef REELCORE_HWVIDEO
    if (v && v->rgb_frame) {
        hwvideo_frame *hf = shown_frame(v);
        if (!v->rgb_done && hf)
            hwvideo_show_wait(hf, 20);          /* (the GPU or IPU2 can't be stopped part way: finished) */
        v->rgb_done = 0;
        av_frame_free(&v->rgb_frame);
    }
#else
    (void)v;
#endif
}

/* REELCORE_YUV_709 / _FULL for a frame, as convert() decides */
static int frame_colour(const AVFrame *f)
{
    int c = 0;
    if (f->colorspace == AVCOL_SPC_BT709)
        c |= REELCORE_YUV_709;
    if (f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P || f->format == AV_PIX_FMT_YUVJ422P ||
        f->format == AV_PIX_FMT_YUVJ444P || f->format == AV_PIX_FMT_YUVJ440P || f->format == AV_PIX_FMT_YUVJ411P)
        c |= REELCORE_YUV_FULL;                   /* (every yuvj format is full range) */
    return c;
}

/* ---- the picture read in place by a GPU (REELCORE_HW_YUV) ---------------- */

int reelcore_hw_yuv(ReelCore *v, ReelCoreHwYuv *y)
{
#ifdef REELCORE_HWVIDEO
    AVFrame *f;
    hwvideo_frame *hf;
    hwvideo_buffer b;
    if (!v || !(f = cur_frame(v)))
        return AVERROR(EAGAIN);
    if (!v->vc_inplace || reelcore_layers_shown(v) || f->format != AV_PIX_FMT_YUV420P ||
        !(hf = hwvideo_frame_find(f->data[0])) || hwvideo_frame_buffer(hf, &b) != HWVIDEO_OK ||
        b.layout != HWVIDEO_LAYOUT_I420)      /* (NV12 and the HEVC block's SAND: not described yet) */
        return AVERROR(ENOSYS);
    for (int i = 0; i < 3; i++) {                /* (cropping moves the planes' starts: from data[], not b's) */
        uintptr_t at = (uintptr_t)f->data[i] - (uintptr_t)b.base;
        int rows = i ? (f->height + 1) / 2 : f->height;
        if ((uintptr_t)f->data[i] < (uintptr_t)b.base || f->linesize[i] <= 0 ||
            at + (uintptr_t)f->linesize[i] * rows > b.size)
            return AVERROR(ENOSYS);
        y->offset[i] = (unsigned)at;
        y->pitch[i] = f->linesize[i];
    }
    y->base = b.base;
    y->size = b.size;
    y->id = b.id;
    y->cached = b.cached;
    y->w = f->width;
    y->h = f->height;
    y->colour = frame_colour(f);
    return 0;
#else
    (void)v; (void)y;
    return AVERROR(ENOSYS);
#endif
}

void *reelcore_hold(ReelCore *v)
{
    return v && v->cur ? av_frame_clone(v->cur) : NULL;
}

void reelcore_let_go(void *held)
{
    AVFrame *f = held;
    av_frame_free(&f);
}

/* ---------------------------------------------------------------- options */

int reelcore_set_speed(ReelCore *v, double speed)
{
    double pos;
    if (!v->ready)
        return AVERROR(EAGAIN);
    speed = av_clipd(speed, 0.5, 2.0);
    if (speed == v->speed)
        return 0;
    pos = v->paused ? v->pause_pos : v->cur ? clock_now(v) : 0;
    v->speed = speed;
    v->sm_valid = 0;
    v->sm_step = 0;
    av_log(NULL, AV_LOG_VERBOSE, "reelcore: speed %.2fx\n", speed);
    if (v->dev && !v->stalled && v->adec) {   /* (v->swr can be none for a moment: swr_follow) */
        /* the sound already queued was made at the old speed: start again
           from the picture on screen, through a new atempo */
        tempo_open(v);
        return reelcore_seek(v, reelcore_position(v));
    }
    if (!v->paused)
        timer_set(v, pos);
    return 0;
}

double reelcore_speed(const ReelCore *v) { return v->speed; }

void reelcore_set_fast(ReelCore *v, int mode)
{
    if (!v->ready)
        return;
    if (mode != REELCORE_FAST_ON && mode != REELCORE_FAST_LIGHT)
        mode = REELCORE_FAST_OFF;
    if (mode == v->fast)
        return;
    v->fast = mode;
    set_deblock(v);
    av_log(NULL, AV_LOG_VERBOSE, "reelcore: fast decoding %s\n",
           mode == REELCORE_FAST_ON ? "on (no deblocking)" :
           mode == REELCORE_FAST_LIGHT ? "light (no deblocking of pictures nothing is predicted from)" : "off");
}

/* The deblocking filter as fast (and auto_fast) say */
static void set_deblock(ReelCore *v)
{
    int mode = v->fast;
    if (!v->vdec)
        return;
    v->vdec->skip_loop_filter = mode == REELCORE_FAST_ON || v->auto_fast ? AVDISCARD_ALL :
                                mode == REELCORE_FAST_LIGHT ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
    if (mode == REELCORE_FAST_ON)       /* (the "fast" shortcuts change pictures others are predicted from) */
        v->vdec->flags2 |= AV_CODEC_FLAG2_FAST;
    else
        v->vdec->flags2 &= ~AV_CODEC_FLAG2_FAST;
}

int reelcore_fast(const ReelCore *v) { return v->fast; }

void reelcore_set_deinterlace(ReelCore *v, int mode)
{
    if (mode < REELCORE_DEINT_OFF || mode > REELCORE_DEINT_ON || mode == v->deint)
        return;
    v->deint = mode;
    v->deint_failed = 0;
    deint_close(v);                       /* made again as needed (the picture held is lost) */
    av_log(NULL, AV_LOG_VERBOSE, "reelcore: deinterlace %s\n",
           mode == REELCORE_DEINT_ON ? "on" : mode == REELCORE_DEINT_AUTO ? "auto" : "off");
}

int reelcore_deinterlace(const ReelCore *v) { return v->deint; }

/* The file's i-th sound stream (0 = the first), its index, or -1 */
static int audio_stream(const ReelCore *v, int i)
{
    AVFormatContext *a = v->ready ? actx(v) : NULL;
    for (unsigned s = 0; a && s < a->nb_streams; s++)
        if (a->streams[s]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && i-- == 0)
            return (int)s;
    return -1;
}

int reelcore_audio_tracks(const ReelCore *v)
{
    int n = 0;
    while (audio_stream(v, n) >= 0)
        n++;
    return n;
}

int reelcore_audio_track(const ReelCore *v)
{
    for (int i = 0, s; (s = audio_stream(v, i)) >= 0; i++)
        if (s == v->as)
            return i;
    return -1;
}

int reelcore_audio_track_name(const ReelCore *v, int i, char *buf, int size)
{
    int s = audio_stream(v, i), n;
    const AVStream *st;
    const AVDictionaryEntry *lang, *title;
    if (s < 0)
        return snprintf(buf, size, "?");
    st = actx(v)->streams[s];
    lang = av_dict_get(st->metadata, "language", NULL, 0);
    title = av_dict_get(st->metadata, "title", NULL, 0);
    n = snprintf(buf, size, "%s, %d ch", avcodec_get_name(st->codecpar->codec_id), st->codecpar->ch_layout.nb_channels);
    if (lang && strcmp(lang->value, "und") && n < size)
        n += snprintf(buf + n, size - n, ", %s", lang->value);
    if (title && n < size)
        n += snprintf(buf + n, size - n, ", %s", title->value);
    return n;
}

int reelcore_set_audio_track(ReelCore *v, int i)
{
    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    AVCodecContext *dec;
    SwrContext *swr = NULL;
    int s = audio_stream(v, i);
    if (s < 0)
        return AVERROR(EINVAL);
    if (s == v->as)
        return 0;
    if (!v->dev)
        return AVERROR(ENODEV);                /* no sound output to play it on */
    if (v->net)
        return AVERROR(ENOSYS);                /* (the reader chose the streams) */
    if (!(dec = open_decoder(actx(v)->streams[s])))
        return AVERROR_DECODER_NOT_FOUND;
    if (swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_S16, v->rate,
                            &dec->ch_layout, dec->sample_fmt, dec->sample_rate, 0, NULL) < 0 ||
        swr_init(swr) < 0) {
        swr_free(&swr);
        avcodec_free_context(&dec);
        return AVERROR(EINVAL);
    }
    if (v->as >= 0)
        v->ast->discard = AVDISCARD_ALL;
    actx(v)->streams[s]->discard = AVDISCARD_DEFAULT;
    avcodec_free_context(&v->adec);
    swr_free(&v->swr);
    v->adec = dec;
    v->swr = swr;
    swr_made(v, dec->sample_rate, dec->sample_fmt, &dec->ch_layout);
    v->as = s;
    v->ast = actx(v)->streams[s];
    av_log(NULL, AV_LOG_VERBOSE, "reelcore: sound track %d (stream %d)\n", i + 1, s);
    return reelcore_seek(v, reelcore_position(v));   /* the new track from here */
}

#ifdef REELCORE_HEVCDEC
/* The layers over the block's picture, already converted into the
   overlay: each layer's rectangle (overlapping ones as one) converted
   again into cached memory, blended there and written over the overlay's.
   The overlay is only written: reading it back a byte at a time (blending
   in place) cost 10-20 ms a picture with the stats panel on, and 4K
   stuttered. Rectangles start on even rows and columns (1:1 wants x and y
   even; halved, a source x a multiple of 4: fx is, and 2 * an even x). */
static int hw_layers(ReelCore *v, hevcdec *d, const hevcdec_frame *hf, uint8_t *const planes[3], const int pitch[3],
                     int w, int h, int fx, int fy, int half, const Place *pl, int nl)
{
    int r[2][4], owner[2], nr = 0;            /* x0, y0, x1, y1 (output pixels) */
    for (int i = 0; i < nl; i++) {
        const Layer *L = pl[i].L;
        int x0 = FFMAX(0, pl[i].x0) & ~1, y0 = FFMAX(0, pl[i].y0) & ~1;
        int x1 = FFMIN(w, (pl[i].x0 + (int)(L->w * pl[i].sx + 0.5) + 1) & ~1);
        int y1 = FFMIN(h, ((int)ceil(pl[i].y0 + L->h * pl[i].sy) + 1) & ~1);
        int j;
        owner[i] = -1;
        if (x0 >= x1 || y0 >= y1)
            continue;                          /* (off the picture) */
        for (j = 0; j < nr; j++)
            if (x0 < r[j][2] && r[j][0] < x1 && y0 < r[j][3] && r[j][1] < y1)
                break;
        if (j < nr) {                          /* overlapping: one rectangle round both */
            r[j][0] = FFMIN(r[j][0], x0); r[j][1] = FFMIN(r[j][1], y0);
            r[j][2] = FFMAX(r[j][2], x1); r[j][3] = FFMAX(r[j][3], y1);
        } else {
            r[nr][0] = x0; r[nr][1] = y0; r[nr][2] = x1; r[nr][3] = y1;
            j = nr++;
        }
        owner[i] = j;
    }
    for (int j = 0; j < nr; j++) {
        int lx = r[j][0], ly = r[j][1], lw = r[j][2] - lx, lh = r[j][3] - ly;
        int cw = (lw + 1) / 2, ch = (lh + 1) / 2, ts[3] = { lw, cw, cw };
        unsigned need = (unsigned)(lw * lh + 2 * cw * ch);
        uint8_t *t[3];
        av_fast_malloc(&v->rect_buf, &v->rect_size, need);
        if (v->rect_buf) {
            t[0] = v->rect_buf; t[1] = t[0] + lw * lh; t[2] = t[1] + cw * ch;
        }
        if (!v->rect_buf || (half && hevcdec_frame_to_i420_half(d, hf, t, ts, fx + 2 * lx, fy + 2 * ly, lw, lh) != HEVCDEC_OK)) {
            /* (no memory, or refused): this rectangle's layers and the
               ones after it blended in the overlay, reading it back; the
               rectangles before are done (blending them again doubled them) */
            for (int i = 0; i < nl; i++)
                if (owner[i] >= j)
                    for (int p = 0; p < 3; p++)
                        for (int y = 0; y < (p ? (h + 1) / 2 : h); y++)
                            if (layer_touches(&pl[i], p, y))
                                layer_blend_row(&pl[i], planes[p] + (size_t)y * pitch[p], p, y, p ? (w + 1) / 2 : w);
            return -1;
        }
        if (!half)
            hevcdec_frame_to_i420(d, hf, t, ts, fx + lx, fy + ly, lw, lh);
        for (int p = 0; p < 3; p++) {
            int sub = p ? 2 : 1, ox = lx / sub, oy = ly / sub, pw = p ? cw : lw, ph = p ? ch : lh;
            for (int y = 0; y < ph; y++) {
                uint8_t *row = t[p] + (size_t)y * ts[p];
                for (int i = 0; i < nl; i++)   /* (the row as if the plane's: x from 0) */
                    if (owner[i] == j && layer_touches(&pl[i], p, oy + y))
                        layer_blend_row(&pl[i], row - ox, p, oy + y, ox + pw);
                memcpy(planes[p] + (size_t)(oy + y) * pitch[p] + ox, row, pw);
            }
        }
    }
    return 0;
}
#endif

#ifdef REELCORE_HEVCDEC
/* One part of the block's frame (x, y, w x h of the output, x and y even)
   into planes at that part's top left */
static int hw_part(hevcdec *d, const hevcdec_frame *hf, uint8_t *const planes[3], const int pitch[3], int fx, int fy,
                   int half, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0)
        return HEVCDEC_OK;
    return half ? hevcdec_frame_to_i420_half(d, hf, planes, pitch, fx + 2 * x, fy + 2 * y, w, h)
                : hevcdec_frame_to_i420(d, hf, planes, pitch, fx + x, fy + y, w, h);
}

static void conv_note(ReelCore *v, int busy, int64_t t)
{
    if (busy) { v->hb_conv_busy++; v->t_conv_busy += t; }
    else      { v->hb_conv_idle++; v->t_conv_idle += t; }
}

/* The block's frame with layers over it (the stats panel, subtitles),
   each pixel converted once: the layers' rectangle (widened to the
   block's 128-pixel columns) into cached memory, blended there and
   written to the overlay; everything else straight into the overlay.
   Converting all of it into cached memory and copying it over (opt3)
   took 4K 10-bit from 9.5 to 18 ms a picture (twice the memory traffic,
   which the block's own decoding shares). The overlay is only written.
   (hevcdec 0.1.11 cleans a frame's cache once however many calls.) -1 if
   the block refused or no memory (the caller draws it another way). */
static int hw_bands(ReelCore *v, hevcdec *d, const hevcdec_frame *hf, uint8_t *const planes[3], const int pitch[3],
                    int w, int h, int fx, int fy, int half, const Place *pl, int nl)
{
    int x0 = w, y0 = h, x1 = 0, y1 = 0, col = half ? 64 : 128, rw, rh, cw, ch, ts[3];
    uint8_t *t[3] = { NULL, NULL, NULL };
    for (int i = 0; i < nl; i++) {
        const Layer *L = pl[i].L;
        int a = FFMAX(0, pl[i].x0), b = FFMAX(0, pl[i].y0);
        int c = FFMIN(w, pl[i].x0 + (int)(L->w * pl[i].sx + 0.5) + 1);
        int e = FFMIN(h, (int)ceil(pl[i].y0 + L->h * pl[i].sy) + 1);
        if (a < c && b < e) {
            x0 = FFMIN(x0, a); y0 = FFMIN(y0, b);
            x1 = FFMAX(x1, c); y1 = FFMAX(y1, e);
        }
    }
    if (x0 >= x1 || y0 >= y1)
        x0 = y0 = x1 = y1 = 0;                 /* (all off the picture) */
    x0 = x0 / col * col;                       /* (the block's columns: whole ones are its quick path) */
    x1 = FFMIN(w, (x1 + col - 1) / col * col);
    if ((x1 - x0) & 1)                         /* (even widths: up if there's room, so the layers' last column is in) */
        x1 += x1 < w ? 1 : -1;
    y0 &= ~1;
    y1 = FFMIN(h, (y1 + 1) & ~1);
    rw = x1 - x0; rh = y1 - y0;
    cw = (rw + 1) / 2; ch = (rh + 1) / 2;
    ts[0] = rw; ts[1] = ts[2] = cw;
    int64_t tr = av_gettime_relative();
    if (rw > 0 && rh > 0) {                    /* the layers' rectangle: into cached memory first */
        av_fast_malloc(&v->rect_buf, &v->rect_size, (size_t)rw * rh + 2 * (size_t)cw * ch);
        if (!v->rect_buf)
            return -1;
        t[0] = v->rect_buf; t[1] = t[0] + (size_t)rw * rh; t[2] = t[1] + (size_t)cw * ch;
        if (hw_part(d, hf, t, ts, fx, fy, half, x0, y0, rw, rh) != HEVCDEC_OK)
            return -1;                         /* (nothing written yet) */
    }
    tr = av_gettime_relative() - tr;
    {   /* the rest straight in: above, below, left and right of it */
        const int part[4][4] = { { 0, 0, w, y0 }, { 0, y1, w, h - y1 }, { 0, y0, x0, rh }, { x1, y0, w - x1, rh } };
        for (int k = 0; k < 4; k++) {
            int px = part[k][0], py = part[k][1];
            uint8_t *o[3];
            if (part[k][2] <= 0 || part[k][3] <= 0)
                continue;
            for (int p = 0; p < 3; p++)
                o[p] = planes[p] + (size_t)(p ? py / 2 : py) * pitch[p] + (p ? px / 2 : px);
            if (hw_part(d, hf, o, pitch, fx, fy, half, px, py, part[k][2], part[k][3]) != HEVCDEC_OK)
                return -1;                     /* (the caller draws all of it again) */
        }
    }
    {
    int64_t tb = av_gettime_relative();
    for (int p = 0; p < 3 && rw > 0 && rh > 0; p++) {   /* the rectangle: blended, then written once */
        int ox = p ? x0 / 2 : x0, oy = p ? y0 / 2 : y0, pw = p ? cw : rw, ph = p ? ch : rh;
        for (int y = 0; y < ph; y++) {
            uint8_t *row = t[p] + (size_t)y * ts[p];
            for (int i = 0; i < nl; i++)       /* (the row as if the plane's: x from 0) */
                if (layer_touches(&pl[i], p, oy + y))
                    layer_blend_row(&pl[i], row - ox, p, oy + y, ox + pw);
            memcpy(planes[p] + (size_t)(oy + y) * pitch[p] + ox, row, pw);
        }
    }
    v->t_rect += tr + av_gettime_relative() - tb;
    }
    return 0;
}
#endif

/* n bytes of v's scratch memory, kept between pictures (av_fast_malloc),
   not a malloc and free for each; NULL if there's none */
static uint8_t *scratch(ReelCore *v, size_t n)
{
    if (n > UINT_MAX)
        return NULL;
    av_fast_malloc(&v->scratch, &v->scratch_size, n);
    if (!v->scratch)
        v->scratch_size = 0;
    return v->scratch;
}

int reelcore_draw_yuv420(ReelCore *v, uint8_t *const planes[3], const int pitch[3], int w, int h, int *colour)
{
    AVFrame *f = v->cur;
    int64_t t0;
    int c = 0, nl, half;
    Place pl[2];
    if (!f)
        return AVERROR(EAGAIN);
    c = frame_colour(f);
    if (colour)
        *colour = c;
    if (!planes)
        return 0;                                   /* just the colours */
    {
        int wx, wy, ww, wh;                       /* (the block's frames: their window, after the crop) */
        frame_window(f, &wx, &wy, &ww, &wh);
        if (w < 2 || h < 2 || w > ww || h > wh)
            return AVERROR(EINVAL);
    }
    t0 = av_gettime_relative();
    {
        int k = 0;
        nl = layers_place(v, pl, w, h, v->yuv_k > 0 ? v->yuv_k : 1);
        for (int i = 0; i < nl; i++)
            if (layer_yuv((Layer *)pl[i].L, c) == 0)
                pl[k++] = pl[i];
        nl = k;
    }
#ifdef REELCORE_HEVCDEC
    if (hw_frame(f)) {
        /* the block's frame, converted straight into the overlay: 1:1, or
           (4K into an HD-sized overlay) halved in the same pass */
        const hevcdec_frame *hf = (const hevcdec_frame *)f->data[3];
        hevcdec *d = hevcdec_frame_decoder(hf);
        int fx, fy, fw, fh, done = 0, busy = 0;
        frame_window(f, &fx, &fy, &fw, &fh);
        if (v->qn && hw_frame(v->q[0])) {          /* (the block on the next picture meanwhile?) */
            const hevcdec_frame *nf = (const hevcdec_frame *)v->q[0]->data[3];
            busy = !hevcdec_frame_done(hevcdec_frame_decoder(nf), nf);
        } else
            busy = 1;                             /* (none in hand: it's on the next) */
        half = w * 2 <= fw && h * 2 <= fh;
        if (nl && ((!half && w <= fw && h <= fh) || (half && w * 4 > fw && h * 4 > fh && !(fx & 3) && !(fy & 1))) &&
            hw_bands(v, d, hf, planes, pitch, w, h, fx, fy, half, pl, nl) == 0) {
            v->hw_draws++;                        /* (with layers: one conversion call, then copied) */
            v->t_convert += av_gettime_relative() - t0;
            conv_note(v, busy, av_gettime_relative() - t0);
            v->conv_w = w;
            v->conv_h = h;
            v->halvings = half;
            return 0;
        }
        if (!half && w <= fw && h <= fh) {
            done = hevcdec_frame_to_i420(d, hf, planes, pitch, fx, fy, w, h) == HEVCDEC_OK;
        } else if (half && w * 4 > fw && h * 4 > fh && !(fx & 3) && !(fy & 1))
            done = hevcdec_frame_to_i420_half(d, hf, planes, pitch, fx, fy, w, h) == HEVCDEC_OK;
        if (done) {
            v->hw_draws++;
            if (nl)
                hw_layers(v, d, hf, planes, pitch, w, h, fx, fy, half, pl, nl);   /* (blends in place itself if it must) */
            v->t_convert += av_gettime_relative() - t0;
            conv_note(v, busy, av_gettime_relative() - t0);
            v->conv_w = w;
            v->conv_h = h;
            v->halvings = half;
            return 0;
        }
        if (!(f = cur_frame(v)))                  /* anything else: from a copy */
            return AVERROR(ENOMEM);
    }
#endif
    if (!(f = cur_frame(v)))                      /* (10-bit: narrowed, in NEON) */
        return AVERROR(ENOMEM);
    /* smaller than the frame (4K into an HD-sized overlay): halved */
    half = w * 2 <= f->width && h * 2 <= f->height;
    if ((f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P) &&
        (!half || (w * 4 > f->width && h * 4 > f->height))) {
        /* the decoder's own planes: row copies (the rows may be wider), or
           each output row the NEON average of two rows' 2x2 blocks */
        uint8_t *tmp = nl || half ? scratch(v, w) : NULL;
        if ((nl || half) && !tmp)
            return AVERROR(ENOMEM);
        for (int p = 0; p < 3; p++) {
            int pw = p ? w / 2 : w, ph = p ? h / 2 : h;
            for (int y = 0; y < ph; y++) {
                const uint8_t *src;
                int touched = half;
                if (half) {
                    reelcore_halve_plane(tmp, pw, f->data[p] + (size_t)y * 2 * f->linesize[p], f->linesize[p], pw, 1);
                    src = tmp;
                } else
                    src = f->data[p] + (size_t)y * f->linesize[p];
                for (int i = 0; tmp && i < nl; i++)
                    if (layer_touches(&pl[i], p, y)) {
                        if (!touched)                  /* blended in cached memory, then written once */
                            memcpy(tmp, src, pw);
                        touched = 1;
                        layer_blend_row(&pl[i], tmp, p, y, pw);
                    }
                memcpy(planes[p] + (size_t)y * pitch[p], touched ? tmp : src, pw);
            }
        }
    } else if ((f->format == AV_PIX_FMT_YUV444P || f->format == AV_PIX_FMT_YUVJ444P) && half &&
               w * 4 > f->width && h * 4 > f->height) {
        /* 4:4:4 (a mastering profile, e.g. a 4K trailer) into a half-size
           overlay: luma halved once, colour halved twice, all NEON (swscale
           took 176 ms a picture for 3996x1730 on a Pi 4) */
        uint8_t *tmp = scratch(v, (size_t)w * 3);
        if (!tmp)
            return AVERROR(ENOMEM);
        for (int p = 0; p < 3; p++) {
            int pw = p ? w / 2 : w, ph = p ? h / 2 : h;
            for (int y = 0; y < ph; y++) {
                if (!p)
                    reelcore_halve_plane(tmp, pw, f->data[0] + (size_t)y * 2 * f->linesize[0], f->linesize[0], pw, 1);
                else {                                 /* 4 rows -> 2 half rows -> 1 quarter row */
                    reelcore_halve_plane(tmp + w, w, f->data[p] + (size_t)y * 4 * f->linesize[p], f->linesize[p], w, 2);
                    reelcore_halve_plane(tmp, pw, tmp + w, w, pw, 1);
                }
                for (int i = 0; i < nl; i++)
                    if (layer_touches(&pl[i], p, y))
                        layer_blend_row(&pl[i], tmp, p, y, pw);
                memcpy(planes[p] + (size_t)y * pitch[p], tmp, pw);
            }
        }
    } else {
        /* anything else (10-bit, 4:2:2, 4:4:4, ... or 8K): to 4:2:0 at w x h
           (the same size: each pixel as it is; smaller: averaged) */
        const uint8_t *src[4] = { f->data[0], f->data[1], f->data[2], f->data[3] };
        uint8_t *d[4] = { planes[0], planes[1], planes[2], NULL };
        int dp[4] = { pitch[0], pitch[1], pitch[2], 0 };
        int how = !half ? SWS_POINT : w * 4 > f->width ? SWS_FAST_BILINEAR : SWS_BILINEAR;
        /* a yuvj format as its yuv one: swscale took yuvj as full range
           and made limited from it, though the range said (*colour) is
           the frame's own; the same range in and out, it's left as it is
           (and the cached context is kept: swscale renames yuvj inside) */
        enum AVPixelFormat sf = f->format == AV_PIX_FMT_YUVJ420P ? AV_PIX_FMT_YUV420P :
                                f->format == AV_PIX_FMT_YUVJ422P ? AV_PIX_FMT_YUV422P :
                                f->format == AV_PIX_FMT_YUVJ444P ? AV_PIX_FMT_YUV444P :
                                f->format == AV_PIX_FMT_YUVJ440P ? AV_PIX_FMT_YUV440P :
                                f->format == AV_PIX_FMT_YUVJ411P ? AV_PIX_FMT_YUV411P : f->format;
        v->sws_yuv = sws_get(v->sws_yuv, v->sws_yuv_key, f->width, f->height, sf, w, h, AV_PIX_FMT_YUV420P, how, cores);
        if (!v->sws_yuv ||
            sws_run(v->sws_yuv, src, f->linesize, f->width, f->height, sf, d, dp, w, h, AV_PIX_FMT_YUV420P, cores) < 0)
            return AVERROR_EXTERNAL;
        for (int i = 0; i < nl; i++)              /* (reads the rows back: slower, but rare) */
            for (int p = 0; p < 3; p++)
                for (int y = 0; y < (p ? h / 2 : h); y++)
                    if (layer_touches(&pl[i], p, y))
                        layer_blend_row(&pl[i], planes[p] + (size_t)y * pitch[p], p, y, p ? w / 2 : w);
    }
    v->t_convert += av_gettime_relative() - t0;
    v->conv_w = w;
    v->conv_h = h;
    v->halvings = half;
    return 0;
}

int reelcore_frame_size(const ReelCore *v, int *w, int *h)
{
    int x, y;
    if (!v->cur)
        return AVERROR(EAGAIN);
    frame_window(v->cur, &x, &y, w, h);
    if (v->cur->opaque_ref && v->cur->opaque_ref->size == sizeof(int) * 2) {
        *w = ((const int *)v->cur->opaque_ref->data)[0];   /* (the HEVC block's, halved on a worker: */
        *h = ((const int *)v->cur->opaque_ref->data)[1];   /*  the video's own size, as before) */
    }
    return 0;
}

void reelcore_attach(ReelCore *v, void *data, void (*release)(void *data))
{
    v->attach = data;
    v->attach_release = release;
}

void *reelcore_attachment(const ReelCore *v) { return v->attach; }

/* The ARMX6's VPU (hwvideo's coda, polled) only goes on to its next
   picture when the decoder is called: Reel called it once a picture, and
   each picture waited about 70 ms after the VPU had finished it (91 ms a
   run against ffmpeg's 21; riscos-reelhwaccel, 15 Dec 2026). The player
   calls this between its own steps (after converting, after drawing):
   pictures finished are taken into the queue while there's room, and the
   next is started. Cheap when none has finished; nothing for other decoders. */
void reelcore_poll_decoder(ReelCore *v)
{
    int r;
    if (!v || !v->ready || !v->vc || !v->vc_vpu || v->vc_failed || v->paused || v->eof_video || v->qn >= vc_room(v))
        return;
    {
        int64_t t0 = av_gettime_relative();
        r = receive_all(v, v->vdec, 1);
        v->t_decode += av_gettime_relative() - t0;   /* (the VPU's pictures copied out here too) */
    }
    if (r == AVERROR_EXTERNAL) {
        v->vc_failed = 1;                  /* switched at the next update: see hw_fallback */
        av_log(NULL, AV_LOG_WARNING, "reelcore: the %s failed: decoding on the ARM from here\n", v->vc_name);
    }
}

void reelcore_hw_close_all(void)
{
#ifdef REELCORE_HWVIDEO
    hwvideo_rgb_stop();                    /* (the IPU stopped writing first) */
    hwvideo_close_all();
#endif
#ifdef REELCORE_VCDEC
    vcdec_close_all();
#endif
#ifdef REELCORE_HEVCDEC
    hevcdec_close_all();
#endif
}
