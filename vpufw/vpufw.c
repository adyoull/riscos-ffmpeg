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
 * Options (mostly for the tests): --url URL, --bin FILE (no download),
 * --dest DIR, --scrap DIR, --bin-sha HEX, --fw-sha HEX, --yes (accepts
 * without asking: the tests), --no-view (doesn't open the licence).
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

#ifdef __riscos__
#include <kernel.h>
#include <swis.h>
#include <unixlib/local.h>
int __riscosify_control = __RISCOSIFY_NO_PROCESS;   /* every file name is a RISC OS one */
#define SEP "."
#else
#define SEP "/"
#endif

#define VERSION "1.00"
#define NXP_URL "https://www.nxp.com/lgfiles/NMG/MAD/YOCTO/firmware-imx-8.11.bin"
/* firmware-imx 8.11 as NXP publishes it (meta-digi's recipe), and the
   i.MX6 Quad VPU firmware inside it (as riscos-reelhwaccel tested) */
#define BIN_SHA "1a7aaab69cd8c48d10ffb0118c938f4b3daf4c7fd86f0342f4d352906f8e0ecb"
#define FW_SHA  "b5aef13ff5c9ec0b65c742dd2447f4115cd45b3f66d0afa1b3e9de3240eea311"

typedef struct {
    const char *url, *bin, *dest, *scrap, *bin_sha, *fw_sha;
    int yes, no_view;
} Opts;

/* the files wanted from the archive */
enum { F_LICENCE, F_SCR, F_FW_Q, F_FW_D, F_N };
static const struct { const char *suffix; int top; const char *out; } wanted[F_N] = {
    { "/COPYING", 1, "Licence" },
    { "/SCR.txt", 1, "SCR" },
    { "/firmware/vpu/vpu_fw_imx6q.bin", 0, "vpu_fw_imx6q" },
    { "/firmware/vpu/vpu_fw_imx6d.bin", 0, "vpu_fw_imx6d" },
};
typedef struct { uint8_t *data; size_t len; int found; } Member;

static void fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("\nvpufw: ", stdout);
    vprintf(fmt, ap);
    va_end(ap);
    fputs("\nNothing was installed.\n", stdout);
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

static void download(const char *url, const char *to)
{
    AVIOContext *in = NULL;
    static uint8_t buf[65536];
    FILE *out;
    int64_t size, got = 0, said = -1;
    int r = avio_open2(&in, url, AVIO_FLAG_READ, NULL, NULL);
    if (r < 0) {
        char e[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(r, e, sizeof e);
        fail("can't open %s: %s.\n(Is the network up, and AcornSSL loaded?)", url, e);
    }
    if (!(out = fopen(to, "wb")))
        fail("can't write %s: %s", to, strerror(errno));
    size = avio_size(in);
    printf("Downloading %s\n", url);
    while ((r = avio_read(in, buf, sizeof buf)) > 0) {
        if (fwrite(buf, 1, r, out) != (size_t)r)
            fail("can't write %s (is the disc full?)", to);
        got += r;
        if (got >> 20 != said) {
            said = got >> 20;
            if (size > 0)
                printf("\r  %d of %d MB", (int)(got >> 20), (int)(size >> 20));
            else
                printf("\r  %d MB", (int)(got >> 20));
            fflush(stdout);
        }
    }
    avio_closep(&in);
    if (fclose(out) || (r < 0 && r != AVERROR_EOF) || got == 0 || (size > 0 && got != size))
        fail("the download stopped part way (%lld bytes of %lld)", (long long)got, (long long)size);
    printf("\r  %.1f MB, done\n", got / 1048576.0);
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
            printf("The archive: %s at byte %ld of the download\n", bz ? "bzip2" : "gzip", at);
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
    printf("(%s set to %s)\n", name, value);
#endif
}

static int accepted(const Opts *o, const char *licence)
{
    char line[64];
    printf("\nThe firmware is NXP's, under NXP's licence (LA_OPT_NXP_Software_License):\n"
           "  %s\n"
           "It is shown in your text editor. Read it before you go on.\n\n"
           "Do you accept NXP's licence? Type yes and press Return to accept it and\n"
           "install the firmware; anything else stops here: ", licence);
    fflush(stdout);
    if (o->yes) {
        printf("yes (--yes)\n");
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

int main(int argc, char **argv)
{
    Opts o = { NXP_URL, NULL, NULL, NULL, BIN_SHA, FW_SHA, 0, 0 };
    char dest[1024], scrap[1024], bin[1100], licence[1100], hex[65], fwpath[1100];
    Member m[F_N];
    struct AVSHA *sha;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--yes")) o.yes = 1;
        else if (!strcmp(a, "--no-view")) o.no_view = 1;
        else if (v && !strcmp(a, "--url")) o.url = v, i++;
        else if (v && !strcmp(a, "--bin")) o.bin = v, i++;
        else if (v && !strcmp(a, "--dest")) o.dest = v, i++;
        else if (v && !strcmp(a, "--scrap")) o.scrap = v, i++;
        else if (v && !strcmp(a, "--bin-sha")) o.bin_sha = v, i++;
        else if (v && !strcmp(a, "--fw-sha")) o.fw_sha = v, i++;
        else {
            printf("usage: vpufw [--url URL | --bin FILE] [--dest DIR] [--scrap DIR] [--bin-sha HEX] [--fw-sha HEX]"
                   " [--yes] [--no-view]\n");
            return 2;
        }
    }
    printf("VPU firmware %s: NXP's i.MX6 VPU firmware for Reel, ReelEGL and ReelHWAccel (ARMX6)\n\n", VERSION);
    if (o.dest)
        snprintf(dest, sizeof dest, "%s", o.dest);
    else if (getenv("Choices$Write"))
        snprintf(dest, sizeof dest, "%s" SEP "ReelHWAccel", getenv("Choices$Write"));
    else
        fail("Choices$Write isn't set (no !Boot?)");
    snprintf(scrap, sizeof scrap, "%s", o.scrap ? o.scrap : getenv("Wimp$ScrapDir") ? getenv("Wimp$ScrapDir") : ".");
#ifdef __riscos__
    if (!o.scrap)
        strncat(scrap, ".VPUFirmware", sizeof scrap - strlen(scrap) - 1);
#endif
    make_dir(scrap);

    /* 1. the download (or the file given) */
    if (o.bin)
        snprintf(bin, sizeof bin, "%s", o.bin);
    else {
        /* (one left by a run that stopped at the question: used again) */
        snprintf(bin, sizeof bin, "%s" SEP "firmware-imx", scrap);
        if (file_sha(bin, hex) || strcmp(hex, o.bin_sha))
            download(o.url, bin);
        else
            printf("Using the download from before (%s)\n", bin);
    }
    if (file_sha(bin, hex))
        fail("can't read %s", bin);
    if (strcmp(hex, o.bin_sha))
        printf("Note: the download isn't the firmware-imx file this was made for (sha256 %s);\n"
               "the firmware inside it is checked below.\n", hex);

    /* 2. what's in it */
    read_bin(bin, m);
    if (!m[F_LICENCE].found)
        fail("no licence (COPYING) in %s", bin);

    /* 3. the licence, then the question */
    snprintf(licence, sizeof licence, "%s" SEP "Licence", scrap);
    write_file(scrap, "Licence", m[F_LICENCE].data, m[F_LICENCE].len, 0xfff);
#ifdef __riscos__
    if (!o.no_view) {
        char cmd[1200];
        snprintf(cmd, sizeof cmd, "Filer_Run %s", licence);
        system(cmd);
    }
#endif
    if (!accepted(&o, licence)) {
        printf("\nNot accepted: nothing was installed. (The download is in %s.)\n", scrap);
        return 1;
    }

    /* 4. checked, then installed with its licence */
    sha = av_sha_alloc();
    if (!sha)
        fail("out of memory");
    sha_hex(m[F_FW_Q].data, m[F_FW_Q].len, sha, hex);
    if (strcmp(hex, o.fw_sha))
        fail("vpu_fw_imx6q isn't the firmware this was made for (sha256 %s, not %s)", hex, o.fw_sha);
    make_dir(dest);
    write_file(dest, wanted[F_FW_Q].out, m[F_FW_Q].data, m[F_FW_Q].len, 0xffd);
    if (m[F_FW_D].found)
        write_file(dest, wanted[F_FW_D].out, m[F_FW_D].data, m[F_FW_D].len, 0xffd);
    write_file(dest, wanted[F_LICENCE].out, m[F_LICENCE].data, m[F_LICENCE].len, 0xfff);
    if (m[F_SCR].found)
        write_file(dest, wanted[F_SCR].out, m[F_SCR].data, m[F_SCR].len, 0xfff);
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
                         o.bin ? o.bin : o.url, VERSION, hex);
        write_file(dest, "ReadMe", (const uint8_t *)readme, n, 0xfff);
    }
    snprintf(fwpath, sizeof fwpath, "%s" SEP "%s", dest, wanted[F_FW_Q].out);
    set_variable("ReelHWAccel$CODAFirmware", fwpath);
    if (!o.bin)
        remove(bin);
    printf("\nInstalled: %s\n"
           "Reel and ReelEGL now decode H.264 on the ARMX6's VPU (they find it there\n"
           "when they start). You can close this window.\n", fwpath);
    for (int i = 0; i < F_N; i++)
        free(m[i].data);
    av_free(sha);
    return 0;
}
