/*
 * reelcore.h - the player core of riscos-ffmpeg (used by !Reel and, through
 * ffegl, by !ReelEGL and the EGL examples).
 *
 * A small layer over libavformat/libavcodec/libswscale/libswresample that
 * plays a video file (or a network stream) with its sound and gives each
 * picture at its time. Open a file, call reelcore_update() from your event
 * loop, and when it says there's a new frame put it where you want it with
 * reelcore_draw_pixels(): any 32bpp memory, e.g. a sprite. For EGL surfaces
 * and OpenGL textures, ffegl.h adds ffegl_draw_surface() and
 * ffegl_texture() on top. reelcore itself has no EGL in it.
 *
 * Sound plays through SharedSoundBuffer/StreamManager on RISC OS, given
 * the sound from reelcore_update() itself (SDL2's audio elsewhere, or with
 * REELCORE_AUDIO=sdl), and is the clock the pictures follow. There are no
 * threads: decoding happens inside reelcore_update(), so call it often
 * (every Wimp null event, or every frame); reelcore_idle_time() says how
 * long you may sleep in between.
 *
 *   ReelCore *v = reelcore_open("SDFS::Pi.$.clip/mp4", 0);
 *   ...
 *   int r = reelcore_update(v);          // in the event loop
 *   if (r == REELCORE_NEW_FRAME)
 *       reelcore_draw_pixels(v, pixels, pitch, w, h, 0, 0);
 *   else if (r == REELCORE_END) ...
 *   ...
 *   reelcore_close(v);
 *
 * Part of riscos-ffmpeg. LGPL 2.1 or later (as FFmpeg's libraries).
 */
#ifndef REELCORE_H
#define REELCORE_H
#include <stdint.h>


#ifdef __cplusplus
extern "C" {
#endif

typedef struct ReelCore ReelCore;

/* reelcore_open flags */
#define REELCORE_NO_AUDIO   1   /* don't play the sound (pictures follow a timer) */
#define REELCORE_LOOP       2   /* start again at the end */
#define REELCORE_PAUSED     4   /* open paused (reelcore_pause(v, 0) starts it) */
#define REELCORE_ASYNC      8   /* reelcore_open_source: return at once; see below */
#define REELCORE_NO_ROTATE 16   /* show the picture as stored, not turned as the file says */
#define REELCORE_NO_AUTOFAST 32 /* never turn the deblocking filter off by itself (see reelcore_set_fast) */
#define REELCORE_NO_VIDEOCORE 64 /* no hardware H.264 decoder (h264_reelhw, h264_vchiq): decode on the ARM */
#define REELCORE_NO_HEVC_BLOCK 128 /* don't try the Pi 4's HEVC block (hevc_hwdec) for HEVC: decode on the ARM */
#define REELCORE_HW_RGB    256  /* the program will use reelcore_draw_hw_start where it can: the ARMX6's VPU's
                                   pictures kept as its own buffers (zero copy), for the IPU to read */
#define REELCORE_HW_YUV    512  /* the program will have a GPU read the decoder's own pictures (reelcore_hw_yuv):
                                   the ARMX6's VPU's kept as its buffers (zero copy), as for REELCORE_HW_RGB */
#define REELCORE_OWN_THREAD 1024 /* reelcore_update is called from a thread that does nothing else and sleeps
                                   between calls (reelcore_idle_time), not from a Wimp_Poll loop: it then never
                                   lingers to give the reader thread time, which it gets while the caller sleeps */

/* reelcore_update results */
#define REELCORE_SAME_FRAME 0   /* nothing new to show */
#define REELCORE_NEW_FRAME  1   /* a new frame is current: draw it */
#define REELCORE_END        2   /* played to the end (not with REELCORE_LOOP) */
#define REELCORE_OPENING    3   /* (REELCORE_ASYNC) still opening: call again later */
#define REELCORE_READY      4   /* (REELCORE_ASYNC) open now: the size etc. are known */
#define REELCORE_FAILED     5   /* (REELCORE_ASYNC) couldn't open: reelcore_last_error() */

/* reelcore_draw_pixels flags (also for ffegl_draw_surface) */
#define REELCORE_STRETCH    1   /* fill the rectangle (default: keep the shape, black bars) */
#define REELCORE_NO_BORDERS 2   /* keep the shape but leave the bars alone */
#define REELCORE_FILL       4   /* keep the shape and cover the rectangle (the rest is cropped) */
#define REELCORE_ORIGINAL   8   /* one display pixel a pixel, centred (cropped or with bars) */
#define REELCORE_ONE_CORE  16   /* reelcore_draw_pixels: convert on the calling core only, not in bands on
                                   MWC's workers (writing screen memory from them was 4x slower on the ARMX6) */

/* Opens a file or URL. NULL on failure (the reason is logged through
   av_log; reelcore_last_error() gives it too). */
ReelCore *reelcore_open(const char *url, int flags);

/* What to play, more fully: a video file or address, and optionally the
   sound from another (as yt-dlp gives a site's best video and best sound,
   "bestvideo+bestaudio"), HTTP headers ("Name: value\r\n" lines) and a
   user agent the site wants (yt-dlp's http_headers), and a title. */
typedef struct ReelCoreSource {
    const char *url;
    const char *audio_url;             /* or NULL: the sound is in url */
    const char *headers;               /* or NULL */
    const char *user_agent;            /* or NULL: FFmpeg's */
    const char *title;                 /* or NULL: from the file */
} ReelCoreSource;

/* Opens a source. Network addresses (reelcore_is_network) are opened and
   read by a thread of reelcore's own, reading up to 30 s ahead, so a slow
   connection doesn't hold up the caller; everything else is still called
   from the caller's thread. With REELCORE_ASYNC the call returns at once
   (NULL only if it couldn't even start) and reelcore_update() returns
   REELCORE_OPENING until the address is open, then REELCORE_READY once
   (reelcore_width etc. now answer), or REELCORE_FAILED. Without it, the
   call waits until it's open. A file's input is opened at once; with
   REELCORE_ASYNC its decoders are then set up on a thread of reelcore's
   own (the Pi 4's HEVC block makes its frames as it opens, 2-3 s at 4K),
   with the same REELCORE_OPENING, then REELCORE_READY or REELCORE_FAILED
   from reelcore_update(). reelcore_close() meanwhile waits for the set-up
   to finish. */
ReelCore *reelcore_open_source(const ReelCoreSource *src, int flags);
/* 1: an address (a "scheme://" other than file:), read over the network */
int reelcore_is_network(const char *url);

/* Reading through the caller's callbacks instead of from an address: for
   a web browser's Media Source Extensions (YouTube and most video sites),
   where the page's script fetches the media and hands the browser the
   bytes in pieces. A stream is the initialisation segment (fMP4's
   ftyp+moov, WebM's header and Tracks), then media segments in time
   order (moof+mdat, Clusters).

   read: like read(), into buf, at most size bytes: how many (> 0); 0, the
   stream has ended for good; REELCORE_IO_AGAIN, none yet but more will
   come (reelcore asks again every 10 ms until there are some, or the
   close; meanwhile the player says it's buffering, as for an address);
   any other negative number, it failed. Don't block for long in it: the
   close waits for it to return.
   seek: NULL if the stream can only be read forward. Otherwise as lseek
   (SEEK_SET, SEEK_CUR, SEEK_END: the new position, or negative), and
   whence REELCORE_SEEK_SIZE: the stream's size in bytes, or negative if
   unknown.
   format: FFmpeg's short name ("mp4", "webm", "matroska", "mpegts"), or
   NULL to tell from the data.
   name: for messages, or NULL.

   The callbacks are called on reelcore's reader thread (as addresses are
   read), so they must take care of their own locking. Use REELCORE_ASYNC:
   without it reelcore_open_io waits for the stream to be open, and the
   data to open it has to come from somewhere else meanwhile.

   Video from one stream and the sound, optionally, from another (one
   SourceBuffer each); AUDIO NULL: the sound, if any, is in VIDEO. The
   strings are copied; the callbacks are used until reelcore_close.

   Times: reelcore_position(), reelcore_seek() and reelcore_duration()
   count from the first time in the stream, reelcore_start_time() (a
   browser that opens a ReelCore at a segment 120 s in gets 0 there and
   adds 120). Seeking: with no seek callback only forward (after
   REELCORE_READY), by decoding up to the place and passing over the
   pictures and sound before it; back gives AVERROR(ENOSYS), and the
   browser opens a new ReelCore from the segment wanted, then seeks into
   it. */
#define REELCORE_IO_AGAIN  (-1000)
#define REELCORE_SEEK_SIZE 0x10000      /* (FFmpeg's AVSEEK_SIZE) */
typedef struct ReelCoreIO {
    void *opaque;                      /* given to the callbacks */
    int (*read)(void *opaque, uint8_t *buf, int size);
    int64_t (*seek)(void *opaque, int64_t offset, int whence);
    const char *format;
    const char *name;
} ReelCoreIO;
ReelCore *reelcore_open_io(const ReelCoreIO *video, const ReelCoreIO *audio, int flags);
/* Where the times reelcore gives count from: the first time in the
   stream, in seconds (0 for most files; a stream that starts later, at a
   media segment or a live stream's, more) */
double reelcore_start_time(const ReelCore *v);
/* 1 open, 0 still opening (REELCORE_ASYNC), -1 failed */
int reelcore_ready(const ReelCore *v);

/* Reading from the network, for a "buffering" display and Media info */
typedef struct ReelCoreNet {
    int opening;                       /* not open yet */
    int buffering;                     /* nothing read ahead: the picture and sound wait */
    int ended;                         /* read to the end */
    double ahead;                      /* seconds read ahead of the picture shown */
    unsigned bytes_ahead;              /* ... in bytes */
    long long bytes_read;              /* in all */
    char error[200];                   /* why it failed, or reading stopped; "" */
    double from;                       /* where the read-ahead counts from: the picture shown, or the
                                          clock when that's further on (no picture for a while) */
} ReelCoreNet;
/* 0 (st cleared) for a file; 1 for an address */
int reelcore_net(const ReelCore *v, ReelCoreNet *st);
const char *reelcore_last_error(void);
void reelcore_close(ReelCore *v);

/* The video's size in pixels (display aspect applied to the width), its
   frame rate and length in seconds (0 when unknown, e.g. a live stream),
   and whether it has sound that is being played. */
int reelcore_width(const ReelCore *v);
int reelcore_height(const ReelCore *v);
double reelcore_frame_rate(const ReelCore *v);
double reelcore_duration(const ReelCore *v);
int reelcore_has_audio(const ReelCore *v);

/* The other cores of a Raspberry Pi 4, through Multicore's MWC module
   (MultiWorkerCores) and UnixLib 5.0.3.13-rc9 or later: asks UnixLib to
   run every thread the program then makes (FFmpeg's and dav1d's decoder
   threads) on the worker cores, and gives software video decoders that
   many threads. Call it at the start of main, before any thread exists.
   Returns the cores there are to use: 4 on a Pi 4 with MWC loaded, else 1
   (without MWC, or with an older UnixLib, nothing changes: every thread
   stays on the program's own core, and decoders keep one thread). The
   threads that make SWIs (the reader of a web address) stay on the
   program's own core. Without this call every decoder has one thread. */
int reelcore_use_cores(void);
/* The same for a program that places its own threads (a web browser):
   only the threads reelcore's decoding makes (the decoders', swscale's,
   yadif's) are asked onto the worker cores, while reelcore makes them;
   the program's own aren't (UnixLib's program default is on only for
   that moment, so a thread another of the program's threads makes in
   that moment would go too). Returns the cores, as reelcore_use_cores. */
int reelcore_use_cores_decoding(void);
/* With other cores, the HEVC block's pictures are converted ahead on up
   to 3 converter threads (one a worker core). N 1-3 uses at most that
   many, 0 none (each converted on the program's own core when shown);
   below 0, the default: 3, but none over 1080p above 30 fps. */
void reelcore_set_hevc_converters(int n);

/* A one-line description of the streams, e.g. "h264 1280x720, 30 fps;
   aac 48000 Hz, 2 channels; mov,mp4,m4a,3gp,3g2,mj2". Returns its length
   (as snprintf). */
int reelcore_info(const ReelCore *v, char *buf, int size);

/* Frames skipped because they were already late (the CPU fell behind). */
unsigned reelcore_dropped_frames(const ReelCore *v);

/* For logs: one line on the state of playback now: position and clock,
   pictures waiting, late frames, and the sound (which output, how much is
   queued; with SharedSoundBuffer, StreamManager's added and played counts).
   Returns its length (as snprintf). */
int reelcore_debug(const ReelCore *v, char *buf, int size);

/* What's in the file, for an information window: lines of "Label\tValue\n",
   with "#Section\n" lines between (File, Video, Audio, Sound output).
   Returns the length (as snprintf). */
int reelcore_media_info(const ReelCore *v, char *buf, int size);

/* Running totals, for "stats for nerds": take two, some time apart, and
   divide the differences by the time. Times are the processor time spent,
   in seconds (measured with the centisecond clock on RISC OS, so only
   right on average over many frames). */
/* ReelCoreStats.decoder */
#define REELCORE_DECODER_ARM        0   /* FFmpeg's decoder, on the CPU */
#define REELCORE_DECODER_VIDEOCORE  1   /* the Pi's VideoCore (h264_reelhw or h264_vchiq) */
#define REELCORE_DECODER_ARM_AFTER  2   /* the CPU, after the VideoCore or the HEVC block failed part way */
#define REELCORE_DECODER_HEVC_BLOCK 3   /* the Pi 4's HEVC block (hevc_hwdec) */
#define REELCORE_DECODER_IMX6_VPU   4   /* the ARMX6's i.MX6 VPU (h264_reelhw) */

typedef struct ReelCoreStats {
    double position, clock;
    int clock_source;                 /* 0 timer, 1 sound, 2 paused */
    double fps;                       /* the video's own frame rate (followed if it changes part way) */
    unsigned decoded;                 /* pictures decoded */
    unsigned shown;                   /* pictures handed out (REELCORE_NEW_FRAME) */
    unsigned late;                    /* pictures skipped as late */
    double decode_time;               /* decoding pictures */
    double audio_time;                /* decoding and resampling sound */
    double convert_time;              /* converting and scaling pictures (swscale) */
    int convert_w, convert_h;         /* the last conversion's size */
    int pictures_waiting, packets_waiting;
    unsigned packet_bytes;
    int skip_level;                   /* 0 every frame, 1 not non-reference ones, 2 keyframes only */
    unsigned skip_spells;
    int sound;                        /* 0 none, 1 SharedSoundBuffer, 2 SDL */
    int sound_stalled;
    double sound_queued;              /* seconds */
    unsigned sound_added, sound_played;   /* StreamManager's counts (SharedSoundBuffer) */
    long long bytes_read;             /* from the file */
    double speed;                     /* reelcore_set_speed */
    int fast;                         /* reelcore_set_fast */
    int auto_fast;                    /* deblocking turned off by itself (too slow): 1 now */
    unsigned auto_fast_spells;        /* how many times it has been */
    int decoder;                      /* who decodes the video: REELCORE_DECODER_... */
    double decode_avg;                /* recent seconds a picture takes to decode (0 unknown) */
    int audio_track, audio_tracks;    /* the sound track played (0 = the first; -1 none), and how many */
    int deinterlace;                  /* REELCORE_DEINT_* */
    unsigned interlaced;              /* pictures decoded that were interlaced */
    unsigned deinterlaced;            /* pictures that came out of the deinterlacer */
    double deinterlace_time;          /* seconds spent deinterlacing */
    int halvings;                     /* the last conversion halved the picture this many times first */
    /* how evenly pictures are handed out: running totals of |real time
       between two pictures - their time apart in the file| (seconds), for
       each picture that followed the one before; the mean is pace_sum /
       pace_n (take the difference of two readings for a recent mean) */
    double pace_sum;
    unsigned pace_n;
    /* how far the clock pictures follow was from the sound each time the
       sound's reading moved (running totals, seconds): the lip sync */
    double sync_err_sum;
    unsigned sync_err_n;
    unsigned late_skips;              /* times late non-reference pictures weren't decoded at all */
    unsigned clock_slips;             /* a hardware decoder behind with no sound: times the clock was moved back */
    unsigned narrowed;                /* 10-bit pictures narrowed to 8 bits (NEON) */
    unsigned hb_not_done;             /* due pictures left a moment: the HEVC block not done with them */
    int hb_stats;                     /* the HEVC block's own (hevcdec_get_stats), so far: */
    unsigned hb_convert_waits, hb_cs_convert_wait;   /* conversions that waited for their picture, cs */
    unsigned hb_cache_cleans, hb_cs_cache;           /* frames cleaned and invalidated, cs */
    unsigned hb_skipped;              /* non-reference pictures not given to the block, behind (skip_frame) */
    /* where the time goes (running totals, seconds): the block's pictures
       converted while it was busy on the next one, or idle; the layers'
       rectangle (cached memory, blended, copied); and video packets given
       to the decoder (send_packet: the block's input full, it waits) */
    unsigned hb_conv_busy, hb_conv_idle;
    double hb_conv_busy_time, hb_conv_idle_time, rect_time, send_time;
    int threads;                      /* the video decoder's threads (1: none of its own) */
    int cores;                        /* cores there are (reelcore_use_cores): more than 1 with MWC */
    int convert_threads;              /* swscale's threads for the last conversion (0 none yet) */
    int deinterlace_threads;          /* the deinterlacer's (0 not deinterlacing) */
    unsigned hb_worker_converted;     /* the HEVC block's pictures converted on a worker core (MWC) */
    int hb_frames_waiting;            /* of pictures_waiting, the HEVC block's frames not converted yet */
    unsigned hb_polls;                /* the block looked at while waiting for a worker's conversion (kept going) */
    unsigned hb_buffers_made;         /* memory made for the pictures converted on workers (the rest used again) */
    unsigned hb_left_for_converters;  /* due pictures left a moment for the workers to finish */
    unsigned hb_fed_while_left;       /* ... video packets given to the decoder meanwhile */
    unsigned clock_holds;             /* no sound, the stream with nothing more yet: times the timer was held */
    unsigned hw_rgb;                  /* pictures shown by hwvideo (reelcore_draw_hw_start) */
    double hw_rgb_time;               /* ... seconds from start to on the screen, in all (not the CPU's) */
    unsigned hw_rgb_refused;          /* refused (drawn by swscale) */
    int hw_way;                       /* the way hwvideo_frame_show last took: REELCORE_HW_WAY_* */
    /* where pictures went that were never decoded (running totals): given -
       decoded, less the few still in the decoder, didn't come out of it.
       With given_skipping standing still, skipping isn't why */
    unsigned given;                   /* video packets (a picture each, mostly) the decoder took */
    unsigned given_skipping;          /* ... while told to skip some (non-reference ones, all but keyframes) */
    int reorder;                      /* pictures the decoder holds back to put them in order (B-frames) */
} ReelCoreStats;
void reelcore_stats(const ReelCore *v, ReelCoreStats *st);

/* Sends FFmpeg's (and reelcore's) messages, one line at a time without the
   newline, to FN instead of stderr; VERBOSE adds reelcore's sound details
   (stream opened, started, refused blocks) and FFmpeg's verbose messages.
   FN NULL puts things back. */
void reelcore_set_log(void (*fn)(int level, const char *line), int verbose);

/* Decodes what is needed and chooses the frame for "now".
   Returns REELCORE_NEW_FRAME, REELCORE_SAME_FRAME, REELCORE_END, or a negative
   AVERROR code. The first call after opening (or seeking) always gives
   REELCORE_NEW_FRAME once a picture is decoded.
   With a hardware decoder (the VideoCore's, the HEVC block's, the ARMX6's
   VPU) call it, and everything else that opens, seeks, draws or closes,
   on the program's own core (core 0): those decoders enter SVC mode
   themselves (OS_EnterOS), which on an MWC worker is done by core 0, not
   the worker: riscos-reelhwaccel 0.2.48's refuse there (an error, the
   message in the log), older ones fault. Their frames are let go here too.
   reelcore's own threads (the decoders', the HEVC converters) look after
   their own placing. */
int reelcore_update(ReelCore *v);

/* After reelcore_update(): how long the caller can sleep (e.g. Wimp_PollIdle)
   before calling it again, in seconds. 0 while there's work to do now
   (pictures to decode, sound to top up, a picture due); otherwise the time
   until the next picture is due, at most 0.1 s (the sound is kept 0.5 s
   ahead, so that's plenty). Pictures are decoded ahead before sleeping, so
   waking when one is due is enough to show it on time. */
double reelcore_idle_time(ReelCore *v);

/* How long the pictures already decoded would last: until the last one
   queued is due, in seconds (0 if none, or paused). A caller with a
   picture to show at the next refresh can leave decoding (reelcore_update)
   until after it while this is more than a refresh or two. */
double reelcore_queued_time(ReelCore *v);

/* Position of the current frame in seconds. */
double reelcore_position(const ReelCore *v);

void reelcore_pause(ReelCore *v, int paused);
int reelcore_paused(const ReelCore *v);
/* Seeks to a time in seconds (to the key frame at or before it). */
int reelcore_seek(ReelCore *v, double seconds);
/* Sound volume, 0.0 to 1.0. */
/* Starts again at the end (REELCORE_LOOP), or stops there, from now on */
void reelcore_set_loop(ReelCore *v, int on);
void reelcore_set_volume(ReelCore *v, double volume);
double reelcore_volume(const ReelCore *v);

/* How much sound is kept queued ahead of what's playing, in seconds: by
   default 0.5 with SharedSoundBuffer (0.25 with SDL). reelcore_update()
   tops it up, so a caller whose task can go without the processor for
   longer than that (a web browser busy with a page) hears gaps; 1.5 to 2
   rides those out. From REELCORE_LEAD_MIN to REELCORE_LEAD_MAX; 0 = the
   default. Call it at any time, before the sound starts too (straight
   after reelcore_open_source() with REELCORE_ASYNC, say). Lip sync doesn't
   change (the clock is the sound playing), nor do pausing and seeking;
   with SharedSoundBuffer a volume change is heard at once too (with SDL,
   after what's queued). Returns the lead now in use. */
#define REELCORE_LEAD_MIN 0.1
#define REELCORE_LEAD_MAX 3.0
double reelcore_set_audio_lead(ReelCore *v, double seconds);
double reelcore_audio_lead(const ReelCore *v);

/* Playback speed, 0.5 to 2 (1 = normal). The sound keeps its pitch
   (FFmpeg's atempo filter). Changing it restarts the sound from the picture
   on screen (a short gap). */
int reelcore_set_speed(ReelCore *v, double speed);
double reelcore_speed(const ReelCore *v);

/* Deinterlacing (FFmpeg's yadif, one picture per frame; NEON on ARM with
   riscos-ffmpeg's patch 0015). AUTO (the default) deinterlaces the pictures
   the decoder marks as interlaced, and costs nothing for progressive video;
   ON deinterlaces every picture (for files that don't say); OFF never. */
#define REELCORE_DEINT_OFF  0
#define REELCORE_DEINT_AUTO 1
#define REELCORE_DEINT_ON   2
void reelcore_set_deinterlace(ReelCore *v, int mode);
int reelcore_deinterlace(const ReelCore *v);

/* Fast decoding: skips the deblocking filter (H.264, HEVC and others).
   REELCORE_FAST_ON (1, as "on" always was): on every picture, about 20% less
   decoding time, a slightly softer and blockier picture; the errors carry
   on into the pictures predicted from them until the next keyframe.
   REELCORE_FAST_LIGHT: only on pictures no other picture is predicted from
   (most B-frames), so nothing carries over: about 15% less for typical
   H.264 with B-frames, and invisible once the picture is shown smaller
   (Reel's mini player). Can be changed at any time.
   Without REELCORE_NO_AUTOFAST, a video that decodes too slowly for its
   frame rate (a 4K or 4:4:4 file on a Pi) has deblocking turned off on
   every picture by itself, before any frames are skipped, and back on once
   decoding keeps up with plenty to spare; ReelCoreStats.auto_fast says when. */
#define REELCORE_FAST_OFF   0
#define REELCORE_FAST_ON    1
#define REELCORE_FAST_LIGHT 2
void reelcore_set_fast(ReelCore *v, int mode);
int reelcore_fast(const ReelCore *v);

/* Big reductions are halved first (2x2 averages, NEON on ARM) while the
   picture is at least twice the size wanted both ways, up to this many
   times; see reelcore.c. reelcore_halve_plane is exported for the tests. */
#define REELCORE_HALVINGS 3
void reelcore_halve_plane(uint8_t *dst, int dpitch, const uint8_t *src, int spitch, int w, int h);
/* 10-bit samples to 8 (as swscale's own copy, its dither); exported for the tests */
void reelcore_narrow10_plane(uint8_t *dst, int dpitch, const uint16_t *src, int spitch, int w, int h);

/* The file's sound tracks: how many, which one plays (0 = the first; -1 =
   none), a short description ("aac, 2 ch, eng, Commentary"), and changing
   track (the new one starts from the picture on screen). */
int reelcore_audio_tracks(const ReelCore *v);
int reelcore_audio_track(const ReelCore *v);
int reelcore_audio_track_name(const ReelCore *v, int track, char *buf, int size);
int reelcore_set_audio_track(ReelCore *v, int track);

/* Draws the current frame into 32bpp memory: w x h pixels, pitch bytes a
   row, top row first. bgr = 0: bytes R,G,B,x (sprite type 6 / TBGR, 0x00BBGGRR);
   bgr = 1: bytes B,G,R,x (0x00RRGGBB). */
int reelcore_draw_pixels(ReelCore *v, void *pixels, int pitch, int w, int h,
                      int bgr, int flags);

/* 1 if reelcore_draw_pixels blends something over the picture now (the
   stats panel, a subtitle): it reads back the pixels under them, which is
   slow from screen memory. */
int reelcore_layers_shown(const ReelCore *v);

/* The current picture shown on the screen by riscos-reelhwaccel's
   hwvideo_frame_show (opened with REELCORE_HW_RGB; the ARMX6's VPU), placed
   as reelcore_draw_pixels would place it in w x h at pixels, which is the
   screen's memory at screen pixel sx, sy (from the top left; with
   REELCORE_NO_BORDERS the bars left alone), while the program does
   something else. hwvideo takes the best way it has: the GPU (RISC3D's YUV
   present, the GC320 on the ARMX6), else IPU2, else the ARM. The picture is
   made a few pixels narrower to a multiple of 8 (shorter to even), centred,
   the strips beside it black (IPU2's sizes). 0 started: call
   reelcore_draw_hw_poll often until it says it's on the screen, and leave
   that part of the screen alone until then; AVERROR(ENOSYS) not here
   (another decoder, a copied, deinterlaced or cropped picture, something
   drawn over it, a TRGB screen without the GPU, ...): use
   reelcore_draw_pixels; AVERROR(EBUSY) one under way. Pictures over 720p
   shown at another height than their own aren't given to the GPU (no
   quicker than IPU2 there): the REELCORE_GPU_MAX variable (pixels)
   changes that. When hwvideo could only use the ARM, ENOSYS for some
   seconds after (reelcore_draw_pixels is quicker, and better scaled). */
int reelcore_draw_hw_start(ReelCore *v, void *pixels, int pitch, int sx, int sy, int w, int h, int bgr, int flags);
/* 1 on the screen (or none under way), 0 not yet (never waits) */
int reelcore_draw_hw_poll(ReelCore *v);
int reelcore_draw_hw_busy(const ReelCore *v);   /* one under way: its way (REELCORE_HW_WAY_*), else 0 */
/* while one is under way, a word that becomes non-zero when it has ended
   (when IPU2 is showing it, with the ARMX6's HWVideoIPU module: IPU2's
   interrupt moves it on): give it to
   Wimp_Poll (bit 22) and sleep, then reelcore_draw_hw_poll. NULL: none
   under way, or no module (call reelcore_draw_hw_poll often instead) */
volatile const uint32_t *reelcore_draw_hw_pollword(const ReelCore *v);
int reelcore_draw_hw_ready(ReelCore *v);         /* the current picture likely to go (none under way) */
void reelcore_draw_hw_stop(ReelCore *v);         /* one under way finished first, then let go (also at close) */
/* the ways (ReelCoreStats.hw_way): as hwvideo's HWVIDEO_SHOW_* */
#define REELCORE_HW_WAY_NONE 0
#define REELCORE_HW_WAY_GPU  1
#define REELCORE_HW_WAY_IPU2 2
#define REELCORE_HW_WAY_CPU  3

/* The current picture where the hardware decoder wrote it, for a GPU to
   read in place (riscos-mesa's EGL_RISCOS_image_memory_yuv): opened with
   REELCORE_HW_YUV, the ARMX6's VPU (riscos-reelhwaccel's
   hwvideo_frame_buffer). I420: Y, Cb and Cr at offset[] from base, pitch[]
   bytes a row, in one block of size bytes (base 4 KB aligned, physically
   contiguous, uncached unless cached). The decoder reuses its blocks for
   later pictures; id changes only when other memory is put at base, so
   key anything made over a block by (base, id), and read it again for
   each new picture. w x h: the picture; colour: REELCORE_YUV_709 /
   REELCORE_YUV_FULL, as reelcore_draw_yuv420 says. 0; AVERROR(EAGAIN) no
   picture yet; AVERROR(ENOSYS) not one here (another decoder, a copied or
   deinterlaced picture, the stats panel or subtitles over it): draw it
   another way. */
typedef struct ReelCoreHwYuv {
    void *base;
    unsigned size, id;
    unsigned offset[3];
    int pitch[3];
    int w, h;
    int colour;
    int cached;
} ReelCoreHwYuv;
int reelcore_hw_yuv(ReelCore *v, ReelCoreHwYuv *y);
/* The current picture kept, its decoder block not given a new picture,
   until reelcore_let_go (while a GPU reads it: until its fence has
   passed). NULL if there's none. Both on the program's own core (core 0),
   and every one let go before reelcore_close. */
void *reelcore_hold(ReelCore *v);
void reelcore_let_go(void *held);

/* Where reelcore_draw_pixels puts the picture in w x h with these flags:
   x, y (from the top left) and rw x rh; the rest is bars. 0, or
   AVERROR(EAGAIN) before the first frame. */
int reelcore_place(const ReelCore *v, int w, int h, int flags, int *x, int *y, int *rw, int *rh);

/* The current frame's own size in pixels (as decoded, before the display
   aspect): for converting it 1:1 with reelcore_draw_pixels(..., REELCORE_STRETCH).
   0, or AVERROR(EAGAIN) before the first frame. */
int reelcore_frame_size(const ReelCore *v, int *w, int *h);

/* The current frame as planar 4:2:0, Y then Cb then Cr (RISC OS's "YV12",
   FFmpeg's yuv420p), for a hardware overlay: w x h pixels (even, at most
   the frame's size: normally reelcore_frame_size rounded down to even), no
   scaling; or half the frame's size or less (w*2 <= width, h*2 <= height:
   a 4K video into an HD-sized overlay), averaged. yuv420p frames are
   copied row by row, or halved row by row with NEON (write-only: fine for
   uncached overlay memory); other formats (and more than halving) go
   through swscale. *colour (may
   be NULL): REELCORE_YUV_709 (else BT.601) | REELCORE_YUV_FULL (else video
   range), for the overlay's ModeFlags; planes NULL: only *colour. 0, or a
   negative AVERROR. */
#define REELCORE_YUV_709   1
#define REELCORE_YUV_FULL  2
int reelcore_draw_yuv420(ReelCore *v, uint8_t *const planes[3], const int pitch[3], int w, int h,
                         int *colour);

/* A stats panel drawn into the picture (as YouTube's "Stats for nerds"):
   drawn into it rather than over it, so it shows through a hardware
   overlay too, which covers anything drawn on the screen. Rows of a label
   (right-aligned) and a value; a row with a graph has graph_n samples
   (0..1, oldest first) drawn as bars in graph_rgb (0xRRGGBB) before its
   value. reelcore_draw_pixels() draws it at the top left of the picture
   area 1:1; reelcore_draw_yuv420() draws it scaled by yuv_scale (frame
   pixels per panel pixel: the overlay's scaling undone, so it shows about
   the same size). NULL or rows 0: no panel. The text is copied; set it
   again to change it (once a second is plenty). Latin-1 text. */
#define REELCORE_PANEL_ROWS 14
typedef struct ReelCorePanel {
    int rows;
    const char *label[REELCORE_PANEL_ROWS];
    const char *value[REELCORE_PANEL_ROWS];
    const float *graph[REELCORE_PANEL_ROWS];
    unsigned graph_rgb[REELCORE_PANEL_ROWS];
    int graph_n;
    double yuv_scale;
} ReelCorePanel;
int reelcore_set_panel(ReelCore *v, const ReelCorePanel *p);
/* Its size in panel pixels (0 x 0 without one). */
void reelcore_panel_size(const ReelCore *v, int *w, int *h);

/* reelcore_draw_yuv420 for a hardware overlay that the display scales: k
   frame pixels are shown as one screen pixel (a 1280-wide video shown
   640 wide: 2). Subtitles and the stats panel are drawn that much bigger
   in the frame, so they show at the size they would in the window.
   Default 1; ReelCorePanel.yuv_scale sets it too. */
void reelcore_set_yuv_scale(ReelCore *v, double k);

/* Subtitles, drawn into the picture (both reelcore_draw_pixels and
   reelcore_draw_yuv420): white text with a black outline, centred near
   the bottom, sized to the picture shown; or DVD / Blu-ray / DVB pictures
   where they belong. Tracks: the file's subtitle streams (SubRip, ASS/SSA
   as plain text, MP4 text, WebVTT, DVD, PGS, DVB), then files added.
   One marked default or forced in the file is shown at the start, as mpv
   does; else none. */
int reelcore_subtitle_tracks(const ReelCore *v);
/* The subtitle on screen now as text (UTF-8, lines apart by \n; a
   picture subtitle: "[picture]"), "" for none. Returns its length. */
int reelcore_subtitle_text(const ReelCore *v, char *buf, int size);
/* Its name, e.g. "English (subrip)" or "File: film/srt". */
int reelcore_subtitle_track_name(const ReelCore *v, int i, char *buf, int size);
/* The track shown, or -1 for none. */
int reelcore_subtitle_track(const ReelCore *v);
/* Hides or shows the chosen track's subtitles, keeping the track (mpv's V):
   quicker than choosing none and the track again, which reads it again. */
void reelcore_show_subtitles(ReelCore *v, int on);
int reelcore_subtitles_shown(const ReelCore *v);
/* Shows track i (-1: none). A track in the file is read again from the
   picture shown (a seek there); a file is read whole. */
int reelcore_set_subtitle_track(ReelCore *v, int i);
/* Adds a subtitle file (SubRip .srt, .ass/.ssa, WebVTT ...; any name
   FFmpeg can open) as a track and shows it. Its times are from the
   start of the video. Returns the track, or a negative AVERROR. */
int reelcore_add_subtitle_file(ReelCore *v, const char *path);
/* A subtitle file that isn't UTF-8 (nor UTF-16 with its mark, which is
   always read as such) is read in this character set: REELCORE_CS_AUTO
   (default) guesses between Western, Greek, Cyrillic and Turkish; UTF-8
   shows bytes that aren't as '?'. A file shown now is read again. The
   text is drawn with Latin-1, Latin Extended-A, Greek and Cyrillic. */
enum { REELCORE_CS_AUTO, REELCORE_CS_UTF8, REELCORE_CS_1252, REELCORE_CS_1250, REELCORE_CS_1251,
       REELCORE_CS_1253, REELCORE_CS_1254, REELCORE_CS_N };
int reelcore_set_subtitle_charset(ReelCore *v, int cs);
/* What the file shown was read as (Automatic: its guess); -1: no file */
int reelcore_subtitle_charset_used(const ReelCore *v);
/* A character set's name, e.g. "Greek (Windows-1253)" */
const char *reelcore_charset_name(int cs);

/* Chapters (MKV, MP4 ...): how many, where each starts (seconds, as
   reelcore_position), its title (Latin-1; "Chapter N" if it has none),
   and which one a position is in (-1: before the first). */
int reelcore_chapters(const ReelCore *v);
double reelcore_chapter_start(const ReelCore *v, int i);
int reelcore_chapter_title(const ReelCore *v, int i, char *buf, int size);
int reelcore_chapter_at(const ReelCore *v, double pos);

/* Paused: the next picture (REELCORE_NEW_FRAME; REELCORE_SAME_FRAME at
   the end), or back one: reelcore_step_back returns REELCORE_NEW_FRAME
   (done), or 0 when it has sought the picture before, and reelcore_update
   then gives it (REELCORE_NEW_FRAME, while still
   paused). The pictures just before are kept as they're decoded (up to
   10), so further steps back return REELCORE_NEW_FRAME at once, without
   a seek. Playing again afterwards starts the sound from the picture
   shown. */
int reelcore_step(ReelCore *v);
int reelcore_step_back(ReelCore *v);

/* For a layer on top (ffegl keeps its texture state here): one pointer per
   video, and a function that frees it, called by reelcore_close(). */
void reelcore_attach(ReelCore *v, void *data, void (*release)(void *data));
void *reelcore_attachment(const ReelCore *v);

/* A hardware decoder that only works when called (the ARMX6's VPU) given
   a call between the player's own steps, such as after converting a
   picture and after drawing it: pictures it has finished are queued and
   its next started. Cheap; does nothing for other decoders. */
void reelcore_poll_decoder(ReelCore *v);
/* Closes every hardware decoder the program has open (the Pi's VideoCore,
   the Pi 4's HEVC block, the ARMX6's VPU), with the pictures they still hold.
   - For a handler of a signal that ends the program (a crash): RISC OS
     doesn't free them, so one left open holds the VideoCore's memory or the
     VPU, and every later hardware decode fails, until a restart. (They're
     closed at a normal exit anyway.)
   - For a program that stays on after its last reelcore_close: the ARMX6's
     VPU is kept ready for the next video otherwise, and no other program
     can use it. Call it with no player open; the next one opens as usual.
   Nothing to do in a build without them. */
void reelcore_hw_close_all(void);

#ifdef __cplusplus
}
#endif

#endif
