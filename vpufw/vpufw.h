/*
 * vpufw.h: the steps !VPUFirmware's two front ends share (vpufw.c): the
 * command line's (in vpufw.c) and the desktop's window (vpufw_wimp.c).
 *
 * Part of riscos-ffmpeg. GPL version 2 or later.
 */
#ifndef VPUFW_H
#define VPUFW_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define VPUFW_VERSION "1.01"

typedef struct {
    const char *url, *bin, *dest, *scrap, *bin_sha, *fw_sha;
    int yes, no_view;
} Opts;

/* where things go */
typedef struct {
    char dest[1024];        /* Choices:ReelHWAccel (or --dest) */
    char scrap[1024];       /* <Wimp$ScrapDir>.VPUFirmware (or --scrap) */
    char bin[1100];         /* the download there (or --bin) */
    char licence[1100];     /* NXP's licence, written out for reading */
} Paths;

/* the files wanted from the archive */
enum { F_LICENCE, F_SCR, F_FW_Q, F_FW_D, F_N };
typedef struct { uint8_t *data; size_t len; int found; } Member;

/* a download a little at a time */
struct AVIOContext;
typedef struct {
    struct AVIOContext *in;
    FILE *out;
    const char *to;
    int64_t size, got;      /* size -1 or 0 if the server didn't say */
} Download;

/* Telling the user. say: a line of progress (printed, unless the hook is
   set); fail: gives up with nothing installed (the hook, if set, reports
   it; then the program ends). */
extern void (*vpufw_say_hook)(const char *line);
extern void (*vpufw_fail_hook)(const char *message);
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void fail(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));

int vpufw_options(int argc, char **argv, Opts *o, int *cli);
void vpufw_paths(const Opts *o, Paths *p);
int vpufw_downloaded(const Opts *o, const Paths *p);
void dl_open(Download *d, const char *url, const char *to);
int dl_step(Download *d, int max);
void dl_abandon(Download *d);
void vpufw_unpack(const Opts *o, const Paths *p, Member m[F_N]);
void vpufw_show_licence(const Paths *p);
void vpufw_install(const Opts *o, const Paths *p, Member m[F_N], char fwpath[1100]);
void vpufw_free(Member m[F_N]);

#ifdef __riscos__
int wimp_main(const Opts *o);   /* vpufw_wimp.c */
#endif

#endif
