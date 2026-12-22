/*
 * vpufw: fetches the i.MX6 VPU firmware (NXP's vpu_fw_imx6q) for an
 * R-Comp ARMX6, once the user has read and accepted NXP's licence, and
 * puts it where Reel, ReelEGL and riscos-reelhwaccel's programs find it
 * (ReelHWAccel$CODAFirmware). The firmware can't be shipped with them:
 * it is NXP's, under its own licence (LA_OPT_NXP_Software_License), so
 * each user fetches it from NXP and accepts that licence themselves.
 *
 *   1. downloads NXP's firmware-imx-8.11.bin (https, through AcornSSL:
 *      FFmpeg's https, riscos-ffmpeg's patch 0018) into the scrap folder;
 *   2. finds the compressed tar inside it (the .bin is a shell script
 *      that shows the licence, with the archive after it) and reads
 *      COPYING (the licence), SCR.txt and firmware/vpu/vpu_fw_imx6*.bin;
 *   3. shows the licence (opened in a text editor, and its file named in
 *      the window) and asks: only "yes" goes on;
 *   4. checks the firmware's sha256 and writes vpu_fw_imx6q (and
 *      vpu_fw_imx6d), with the licence, SCR.txt and a ReadMe, into
 *      <Choices$Write>.ReelHWAccel, and sets ReelHWAccel$CODAFirmware.
 *
 * Two front ends over the same steps (vpufw.h): in the desktop (RISC OS,
 * no arguments) a window of its own, vpufw_wimp.c, with buttons to read
 * the licence and to accept or decline it; on the command line (--cli,
 * any other option, and the host tests) the question in the text.
 *
 * Options (mostly for the tests): --url URL, --bin FILE (no download),
 * --dest DIR, --scrap DIR, --bin-sha HEX, --fw-sha HEX, --yes (accepts
 * without asking: the tests), --no-view (doesn't open the licence),
 * --cli (the command line in a task window).
 *
 * Built with FFmpeg's protocols.c compiled again with vpufw's own short
 * list of protocols (vpufw/libavformat/protocol_list.c: https and what it
 * uses), so the rest of FFmpeg isn't linked in.
 *
 * Part of riscos-ffmpeg. GPL version 2 or later. bzip2's library is
 * third_party/bzip2 (its own licence).
 */
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifndef VPUFW_NO_GZIP
#include <zlib.h>                       /* (a gzip archive too; NXP's are bzip2) */
#endif
#include "bzlib.h"
#include "libavformat/avio.h"
#include "libavutil/error.h"
#include "libavutil/mem.h"
#include "libavutil/sha.h"
#include "vpufw.h"

#ifdef __riscos__
#include <kernel.h>
#include <swis.h>
#include <unixlib/local.h>
int __riscosify_control = __RISCOSIFY_NO_PROCESS;   /* every file name is a RISC OS one */
#define SEP "."
#else
#define SEP "/"
#endif

#define NXP_URL "https://www.nxp.com/lgfiles/NMG/MAD/YOCTO/firmware-imx-8.11.bin"
/* firmware-imx 8.11 as NXP publishes it (meta-digi's recipe), and the
   i.MX6 Quad VPU firmware inside it (as riscos-reelhwaccel tested) */
#define BIN_SHA "1a7aaab69cd8c48d10ffb0118c938f4b3daf4c7fd86f0342f4d352906f8e0ecb"
#define FW_SHA  "b5aef13ff5c9ec0b65c742dd2447f4115cd45b3f66d0afa1b3e9de3240eea311"

/* the files wanted from the archive (F_LICENCE ... in vpufw.h) */
static const struct { const char *suffix; int top; const char *out; } wanted[F_N] = {
    { "/COPYING", 1, "Licence" },
    { "/SCR.txt", 1, "SCR" },
    { "/firmware/vpu/vpu_fw_imx6q.bin", 0, "vpu_fw_imx6q" },
    { "/firmware/vpu/vpu_fw_imx6d.bin", 0, "vpu_fw_imx6d" },
};
/* ------------------------------------------------------------ telling the user */

void (*vpufw_say_hook)(const char *line);
void (*vpufw_fail_hook)(const char *message);

/* A line of progress: printed, or the desktop's status line */
void say(const char *fmt, ...)
{
    char line[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (vpufw_say_hook)
        vpufw_say_hook(line);
    else {
        fputs(line, stdout);
        fflush(stdout);
    }
}

/* Gives up: nothing installed (the desktop reports it in an error box) */
void fail(const char *fmt, ...)
{
    char m[700];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, sizeof m, fmt, ap);
    va_end(ap);
    if (vpufw_fail_hook)
        vpufw_fail_hook(m);
    printf("\nvpufw: %s\nNothing was installed.\n", m);
    exit(1);
}

/* ------------------------------------------------------------ sha256 */

static void sha_hex(const uint8_t *d, size_t n, struct AVSHA *s, char hex[65])
{
    uint8_t out[32];
    if (d) {
        av_sha_init(s, 256);
        av_sha_update(s, d, n);
    }
    av_sha_final(s, out);
    for (int i = 0; i < 32; i++)
        sprintf(hex + 2 * i, "%02x", out[i]);
}

static int file_sha(const char *path, char hex[65])
{
    struct AVSHA *s = av_sha_alloc();
    static uint8_t buf[65536];
    FILE *f = fopen(path, "rb");
    size_t n;
    if (!f || !s) {
        if (f) fclose(f);
        av_free(s);
        return -1;
    }
    av_sha_init(s, 256);
    while ((n = fread(buf, 1, sizeof buf, f)) > 0)
        av_sha_update(s, buf, n);
    fclose(f);
    sha_hex(NULL, 0, s, hex);
    av_free(s);
    return 0;
}

/* ------------------------------------------------------------ download */

/* A download a little at a time, so the desktop keeps going meanwhile */
void dl_open(Download *d, const char *url, const char *to)
{
    int r;
    memset(d, 0, sizeof *d);
    d->to = to;
    if ((r = avio_open2(&d->in, url, AVIO_FLAG_READ, NULL, NULL)) < 0) {
        char e[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(r, e, sizeof e);
        fail("can't open %s: %s.\n(Is the network up, and AcornSSL loaded?)", url, e);
    }
    if (!(d->out = fopen(to, "wb")))
        fail("can't write %s: %s", to, strerror(errno));
    d->size = avio_size(d->in);
}

/* Up to about max bytes more: 1 while there's more to come, 0 done
   (all of it, checked against the size given) */
int dl_step(Download *d, int max)
{
    static uint8_t buf[65536];
    int r = 0;
    for (int done = 0; done < max; done += r) {
        if ((r = avio_read(d->in, buf, sizeof buf)) <= 0)
            break;
        if (fwrite(buf, 1, r, d->out) != (size_t)r)
            fail("can't write %s (is the disc full?)", d->to);
        d->got += r;
    }
    if (r > 0)
        return 1;
    avio_closep(&d->in);
    if (fclose(d->out) || (r < 0 && r != AVERROR_EOF) || d->got == 0 || (d->size > 0 && d->got != d->size)) {
        d->out = NULL;
        remove(d->to);                           /* (the part isn't left to be taken for the whole) */
        fail("the download stopped part way (%lld bytes of %lld)", (long long)d->got, (long long)d->size);
    }
    d->out = NULL;
    return 0;
}

/* One given up part way (the desktop's window closed): the part removed */
void dl_abandon(Download *d)
{
    avio_closep(&d->in);
    if (d->out) {
        fclose(d->out);
        d->out = NULL;
        remove(d->to);
    }
}

static void download(const char *url, const char *to)
{
    Download d;
    int64_t said = -1;
    dl_open(&d, url, to);
    say("Downloading %s\n", url);
    while (dl_step(&d, 1 << 20)) {
        if (d.got >> 20 != said) {
            said = d.got >> 20;
            if (d.size > 0)
                say("\r  %d of %d MB", (int)(d.got >> 20), (int)(d.size >> 20));
            else
                say("\r  %d MB", (int)(d.got >> 20));
        }
    }
    say("\r  %.1f MB, done\n", d.got / 1048576.0);
}

/* ------------------------------------------------------------ the archive */

/* A compressed stream read from FILE from an offset: bzip2 or gzip */
typedef struct {
    FILE *f;
    int bz;                               /* 1 bzip2, 0 gzip */
    bz_stream b;
#ifndef VPUFW_NO_GZIP
    z_stream z;
#endif
    uint8_t in[65536];
    int end;
} Stream;

static int stream_open(Stream *s, FILE *f, long off, int bz)
{
    memset(s, 0, sizeof *s);
    s->f = f;
    s->bz = bz;
    if (fseek(f, off, SEEK_SET))
        return -1;
    if (bz)
        return BZ2_bzDecompressInit(&s->b, 0, 0) == BZ_OK ? 0 : -1;
#ifndef VPUFW_NO_GZIP
    return inflateInit2(&s->z, 15 + 16) == Z_OK ? 0 : -1;
#else
    return -1;
#endif
}

static void stream_close(Stream *s)
{
    if (s->bz)
        BZ2_bzDecompressEnd(&s->b);
#ifndef VPUFW_NO_GZIP
    else
        inflateEnd(&s->z);
#endif
}

/* Reads exactly n bytes (0), or -1 at the end or on an error */
static int stream_read(Stream *s, uint8_t *out, size_t n)
{
    while (n) {
        size_t left;
        int r;
        if (s->end)
            return -1;
        if (s->bz) {
            if (!s->b.avail_in) {
                s->b.avail_in = fread(s->in, 1, sizeof s->in, s->f);
                s->b.next_in = (char *)s->in;
                if (!s->b.avail_in)
                    return -1;
            }
            s->b.next_out = (char *)out;
            s->b.avail_out = n;
            r = BZ2_bzDecompress(&s->b);
            left = s->b.avail_out;
            if (r == BZ_STREAM_END) s->end = 1;
            else if (r != BZ_OK) return -1;
        } else {
#ifndef VPUFW_NO_GZIP
            if (!s->z.avail_in) {
                s->z.avail_in = fread(s->in, 1, sizeof s->in, s->f);
                s->z.next_in = s->in;
                if (!s->z.avail_in)
                    return -1;
            }
            s->z.next_out = out;
            s->z.avail_out = n;
            r = inflate(&s->z, Z_NO_FLUSH);
            left = s->z.avail_out;
            if (r == Z_STREAM_END) s->end = 1;
            else if (r != Z_OK && r != Z_BUF_ERROR) return -1;
#else
            return -1;
#endif
        }
        out += n - left;
        n = left;
    }
    return 0;
}

static uint64_t octal(const uint8_t *p, int n)
{
    uint64_t v = 0;
    for (int i = 0; i < n && p[i]; i++)
        if (p[i] >= '0' && p[i] <= '7')
            v = v * 8 + (p[i] - '0');
    return v;
}

static int wanted_member(const char *name)
{
    size_t len;
    while (name[0] == '.' && name[1] == '/')   /* (NXP's: ./firmware-imx-8.11/COPYING) */
        name += 2;
    len = strlen(name);
    for (int i = 0; i < F_N; i++) {
        size_t sl = strlen(wanted[i].suffix);
        if (len > sl && !strcmp(name + len - sl, wanted[i].suffix) &&
            (!wanted[i].top || !memchr(name, '/', len - sl)))
            return i;
    }
    return -1;
}

/* Walks the tar in S, keeping the wanted members: 0, or -1 if it isn't a
   tar this can read */
static int read_tar(Stream *s, Member m[F_N])
{
    uint8_t h[512], skip[512];
    char name[1024], longname[1024] = "";
    int headers = 0;
    for (;;) {
        uint64_t size, blocks;
        int which, type;
        if (stream_read(s, h, 512))
            return headers ? 0 : -1;       /* (ended without the two zero blocks: fine once some were read) */
        if (!h[0])
            return headers ? 0 : -1;
        if (memcmp(h + 257, "ustar", 5))
            return -1;
        headers++;
        size = octal(h + 124, 12);
        type = h[156];
        if (longname[0]) {
            snprintf(name, sizeof name, "%s", longname);
            longname[0] = 0;
        } else if (h[345])
            snprintf(name, sizeof name, "%.155s/%.100s", (char *)h + 345, (char *)h);
        else
            snprintf(name, sizeof name, "%.100s", (char *)h);
        blocks = (size + 511) / 512;
        which = (type == '0' || type == 0) ? wanted_member(name) : -1;
        if (type == 'L' && size < sizeof longname) {      /* GNU: the next member's long name */
            uint8_t *p = malloc(blocks * 512);
            if (!p || stream_read(s, p, blocks * 512)) { free(p); return -1; }
            memcpy(longname, p, size);
            longname[size] = 0;
            free(p);
            continue;
        }
        if (which >= 0 && size < 16 << 20) {
            free(m[which].data);
            m[which].data = malloc(blocks * 512 + 1);
            if (!m[which].data || stream_read(s, m[which].data, blocks * 512))
                return -1;
            m[which].len = size;
            m[which].data[size] = 0;
            m[which].found = 1;
            continue;
        }
        while (blocks--)
            if (stream_read(s, skip, 512))
                return -1;
    }
}

/* Finds the archive in the .bin (after the shell script and its licence
   text: a bzip2 or gzip stream that is a tar) and reads the wanted
   members from it */
static void read_bin(const char *bin, Member m[F_N])
{
    static const uint8_t bzmagic[6] = { 0x31, 0x41, 0x59, 0x26, 0x53, 0x59 };   /* a bzip2 block */
    FILE *f = fopen(bin, "rb");
    uint8_t *buf;
    long size, at;
    if (!f)
        fail("can't read %s", bin);
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    /* the script part is small: look for the archive's start in the first 4 MB */
    buf = malloc(size < 4 << 20 ? size : 4 << 20);
    if (!buf)
        fail("out of memory");
    fseek(f, 0, SEEK_SET);
    size = fread(buf, 1, size < 4 << 20 ? size : 4 << 20, f);
    for (at = 0; at + 10 <= size; at++) {
        int bz = buf[at] == 'B' && buf[at + 1] == 'Z' && buf[at + 2] == 'h' && buf[at + 3] >= '1' && buf[at + 3] <= '9' &&
                 !memcmp(buf + at + 4, bzmagic, 6);
        int gz = buf[at] == 0x1f && buf[at + 1] == 0x8b && buf[at + 2] == 8;
        Stream s;
        if (!bz && !gz)
            continue;
        if (stream_open(&s, f, at, bz))
            continue;
        memset(m, 0, sizeof(Member) * F_N);
        if (!read_tar(&s, m) && m[F_FW_Q].found) {
            stream_close(&s);
            say("The archive: %s at byte %ld of the download\n", bz ? "bzip2" : "gzip", at);
            free(buf);
            fclose(f);
            return;
        }
        stream_close(&s);
        for (int i = 0; i < F_N; i++)
            free(m[i].data);
    }
    free(buf);
    fclose(f);
    fail("no firmware in %s (not NXP's firmware-imx?)", bin);
}

/* ------------------------------------------------------------ installing */

static void write_file(const char *dir, const char *name, const uint8_t *d, size_t n, int type)
{
    char path[1024];
    FILE *f;
    snprintf(path, sizeof path, "%s" SEP "%s", dir, name);
    if (!(f = fopen(path, "wb")) || fwrite(d, 1, n, f) != n || fclose(f))
        fail("can't write %s", path);
#ifdef __riscos__
    _swix(OS_File, _INR(0, 2), 18, path, type);
#else
    (void)type;
#endif
}

static void set_variable(const char *name, const char *value)
{
#ifdef __riscos__
    _swix(OS_SetVarVal, _INR(0, 4), name, value, strlen(value), 0, 0);
#else
    say("(%s set to %s)\n", name, value);
#endif
}

static int accepted(const Opts *o, const char *licence)
{
    char line[64];
    say("\nThe firmware is NXP's, under NXP's licence (LA_OPT_NXP_Software_License):\n"
        "  %s\n"
        "It is shown in your text editor. Read it before you go on.\n\n"
        "Do you accept NXP's licence? Type yes and press Return to accept it and\n"
        "install the firmware; anything else stops here: ", licence);
    if (o->yes) {
        say("yes (--yes)\n");
        return 1;
    }
    if (!fgets(line, sizeof line, stdin))
        return 0;
    for (char *p = line; *p; p++)
        *p = tolower((unsigned char)*p);
    return !strncmp(line, "yes", 3) && (line[3] == '\n' || line[3] == '\r' || !line[3]);
}

static void make_dir(const char *dir)
{
    if (mkdir(dir, 0755) && errno != EEXIST)
        fail("can't make %s: %s", dir, strerror(errno));
}

/* ------------------------------------------------------------ the steps */

/* The options: 0, or 2 for a usage message (*cli: --cli or any option) */
int vpufw_options(int argc, char **argv, Opts *o, int *cli)
{
    *o = (Opts){ NXP_URL, NULL, NULL, NULL, BIN_SHA, FW_SHA, 0, 0 };
    *cli = argc > 1;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--yes")) o->yes = 1;
        else if (!strcmp(a, "--no-view")) o->no_view = 1;
        else if (!strcmp(a, "--cli")) ;
        else if (v && !strcmp(a, "--url")) o->url = v, i++;
        else if (v && !strcmp(a, "--bin")) o->bin = v, i++;
        else if (v && !strcmp(a, "--dest")) o->dest = v, i++;
        else if (v && !strcmp(a, "--scrap")) o->scrap = v, i++;
        else if (v && !strcmp(a, "--bin-sha")) o->bin_sha = v, i++;
        else if (v && !strcmp(a, "--fw-sha")) o->fw_sha = v, i++;
        else {
            printf("usage: vpufw [--cli] [--url URL | --bin FILE] [--dest DIR] [--scrap DIR] [--bin-sha HEX]"
                   " [--fw-sha HEX] [--yes] [--no-view]\n");
            return 2;
        }
    }
    return 0;
}

/* Where things go: Choices:ReelHWAccel (or --dest), the scrap folder, the
   download in it (or --bin) */
void vpufw_paths(const Opts *o, Paths *p)
{
    if (o->dest)
        snprintf(p->dest, sizeof p->dest, "%s", o->dest);
    else if (getenv("Choices$Write"))
        snprintf(p->dest, sizeof p->dest, "%s" SEP "ReelHWAccel", getenv("Choices$Write"));
    else
        fail("Choices$Write isn't set (no !Boot?)");
    snprintf(p->scrap, sizeof p->scrap, "%s",
             o->scrap ? o->scrap : getenv("Wimp$ScrapDir") ? getenv("Wimp$ScrapDir") : ".");
#ifdef __riscos__
    if (!o->scrap)
        strncat(p->scrap, ".VPUFirmware", sizeof p->scrap - strlen(p->scrap) - 1);
#endif
    make_dir(p->scrap);
    if (o->bin)
        snprintf(p->bin, sizeof p->bin, "%s", o->bin);
    else
        snprintf(p->bin, sizeof p->bin, "%s" SEP "firmware-imx", p->scrap);
    snprintf(p->licence, sizeof p->licence, "%s" SEP "Licence", p->scrap);
}

/* 1 if there's nothing to download: --bin, or one left by a run that
   stopped at the question */
int vpufw_downloaded(const Opts *o, const Paths *p)
{
    char hex[65];
    if (o->bin)
        return 1;
    if (!file_sha(p->bin, hex) && !strcmp(hex, o->bin_sha)) {
        say("Using the download from before (%s)\n", p->bin);
        return 1;
    }
    return 0;
}

/* What's in the download; the licence written out (and opened in the
   text editor) for the question */
void vpufw_unpack(const Opts *o, const Paths *p, Member m[F_N])
{
    char hex[65];
    if (file_sha(p->bin, hex))
        fail("can't read %s", p->bin);
    if (strcmp(hex, o->bin_sha))
        say("Note: the download isn't the firmware-imx file this was made for (sha256 %s);\n"
            "the firmware inside it is checked below.\n", hex);
    read_bin(p->bin, m);
    if (!m[F_LICENCE].found)
        fail("no licence (COPYING) in %s", p->bin);
    write_file(p->scrap, "Licence", m[F_LICENCE].data, m[F_LICENCE].len, 0xfff);
    if (!o->no_view)
        vpufw_show_licence(p);
}

void vpufw_show_licence(const Paths *p)
{
#ifdef __riscos__
    char cmd[1200];
    snprintf(cmd, sizeof cmd, "Filer_Run %s", p->licence);
    system(cmd);
#else
    (void)p;
#endif
}

/* Accepted: the firmware checked, then installed with its licence, and
   ReelHWAccel$CODAFirmware set (its name in fwpath) */
void vpufw_install(const Opts *o, const Paths *p, Member m[F_N], char fwpath[1100])
{
    char hex[65];
    struct AVSHA *sha = av_sha_alloc();
    if (!sha)
        fail("out of memory");
    sha_hex(m[F_FW_Q].data, m[F_FW_Q].len, sha, hex);
    av_free(sha);
    if (strcmp(hex, o->fw_sha))
        fail("vpu_fw_imx6q isn't the firmware this was made for (sha256 %s, not %s)", hex, o->fw_sha);
    make_dir(p->dest);
    write_file(p->dest, wanted[F_FW_Q].out, m[F_FW_Q].data, m[F_FW_Q].len, 0xffd);
    if (m[F_FW_D].found)
        write_file(p->dest, wanted[F_FW_D].out, m[F_FW_D].data, m[F_FW_D].len, 0xffd);
    write_file(p->dest, wanted[F_LICENCE].out, m[F_LICENCE].data, m[F_LICENCE].len, 0xfff);
    if (m[F_SCR].found)
        write_file(p->dest, wanted[F_SCR].out, m[F_SCR].data, m[F_SCR].len, 0xfff);
    {
        char readme[2048];
        int n = snprintf(readme, sizeof readme,
                         "NXP's i.MX6 VPU firmware (vpu_fw_imx6q, vpu_fw_imx6d), from NXP's\n"
                         "firmware-imx-8.11.bin (%s), fetched and installed\n"
                         "by !VPUFirmware %s after its licence was accepted. The firmware is NXP's,\n"
                         "under the licence in Licence (with SCR, NXP's Software Content Register):\n"
                         "it may not be passed on except as that licence allows.\n\n"
                         "vpu_fw_imx6q sha256 %s\n"
                         "Used by riscos-reelhwaccel's coda decoder (Reel, ReelEGL, h264_reelhw)\n"
                         "through ReelHWAccel$CODAFirmware.\n",
                         o->bin ? o->bin : o->url, VPUFW_VERSION, hex);
        write_file(p->dest, "ReadMe", (const uint8_t *)readme, n, 0xfff);
    }
    snprintf(fwpath, 1100, "%s" SEP "%s", p->dest, wanted[F_FW_Q].out);
    set_variable("ReelHWAccel$CODAFirmware", fwpath);
    if (!o->bin)
        remove(p->bin);
}

void vpufw_free(Member m[F_N])
{
    for (int i = 0; i < F_N; i++) {
        free(m[i].data);
        m[i].data = NULL;
    }
}

/* ------------------------------------------------------------ the command line */

static int cli_main(const Opts *o)
{
    Paths p;
    Member m[F_N];
    char fwpath[1100];
    say("VPU firmware %s: NXP's i.MX6 VPU firmware for Reel, ReelEGL and ReelHWAccel (ARMX6)\n\n", VPUFW_VERSION);
    vpufw_paths(o, &p);
    if (!vpufw_downloaded(o, &p))
        download(o->url, p.bin);
    vpufw_unpack(o, &p, m);
    if (!accepted(o, p.licence)) {
        say("\nNot accepted: nothing was installed. (The download is in %s.)\n", p.scrap);
        return 1;
    }
    vpufw_install(o, &p, m, fwpath);
    say("\nInstalled: %s\n"
        "Reel and ReelEGL now decode H.264 on the ARMX6's VPU (they find it there\n"
        "when they start). You can close this window.\n", fwpath);
    vpufw_free(m);
    return 0;
}

int main(int argc, char **argv)
{
    Opts o;
    int cli;
    if (vpufw_options(argc, argv, &o, &cli))
        return 2;
#ifdef __riscos__
    if (!cli)
        return wimp_main(&o);
#endif
    (void)cli;
    return cli_main(&o);
}
