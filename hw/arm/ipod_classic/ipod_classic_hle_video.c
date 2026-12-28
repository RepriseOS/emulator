/*
 * Host decoding for the S5L8702 video decoder blocks.
 *
 * The guest hands its decoder one compressed frame at a time, straight out of
 * a file on its disk. Finding those bytes in the file names the frame, as
 * ipod_classic_hle_audio.c does for music. The ffmpeg program, run as a
 * separate process, decodes the file's video track and this file hands the
 * frame with the same number back.
 *
 * So the picture comes from the file. Reference frames and slice settings the
 * guest programs do not affect it.
 *
 * One thread writes the track's samples to ffmpeg as an elementary stream,
 * another reads the pictures into a short queue. Playback runs forward; a jump
 * starts ffmpeg again at the sync sample before the wanted frame.
 *
 * VDECTRACE=1 prints matches and decoder starts.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <sys/wait.h>
#include "qemu/error-report.h"
#include "qemu/thread.h"
#include "sysemu/cpu-timers.h"
#include "sysemu/runstate.h"
#include "hw/arm/ipod_classic/ipod_classic_hle_audio.h"
#include "hw/arm/ipod_classic/ipod_classic_hle_video.h"

#define HV_QUEUE        8       /* decoded frames kept ready */
#define HV_NEAR         90      /* frames to decode ahead rather than restart */
#define HV_NEEDLE       64      /* bytes of a frame that identify it */
#define HV_TIMEOUT_MS   10000   /* wait for ffmpeg */
#define HV_MAX_EDGE     2048

typedef struct {
    bool parsed;
    IPodVideoCodec codec;       /* NONE: no video track to decode */
    const uint8_t *data;        /* the whole file */
    size_t size;
    uint32_t nsamples;
    uint32_t *off, *len;
    bool *sync;
    bool *skip;                 /* no picture: an MPEG-4 VOP "not coded" */
    uint8_t *config;            /* stream headers, sent first */
    size_t config_len;
    unsigned nal_len;           /* H.264: bytes in a NAL length */
} HVTrack;

typedef struct {
    uint32_t sample;
    uint8_t *pixels;
} HVPicture;

static struct {
    HVTrack track[64];
    int ntracks;                /* files looked at */

    /* The running ffmpeg. */
    bool open;
    GPid pid;
    int in, out;
    HVTrack *t;
    uint32_t first;             /* sample it started at */
    QemuThread writer, reader;
    QemuMutex lock;             /* covers the rest of this block */
    QemuCond cond;
    bool quit, eof;
    unsigned width, height;
    uint32_t next;              /* sample of the next picture to be read */
    HVPicture queue[HV_QUEUE];
    unsigned head, count;

    IPodVideoFrame frame;       /* the last one returned */
    uint8_t *pixels;

    HVTrack *at;                /* where the guest is */
    uint32_t at_sample;
    unsigned misses;            /* in a row */
    bool no_ffmpeg, said_missing, said_late;
} hv;

static bool hv_trace(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("VDECTRACE");
        on = e && *e && *e != '0';
    }
    return on;
}

/* ------------------------------------------------------------------ files */

static uint32_t hv_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

/* Has data, all of it in the file. */
static bool hv_sample_ok(HVTrack *t, uint32_t s)
{
    return t->len[s] && t->off[s] <= t->size &&
           t->len[s] <= t->size - t->off[s];
}

/* avcC to start codes and parameter sets. */
static bool hv_h264_config(HVTrack *t, const uint8_t *c, size_t n)
{
    g_autoptr(GByteArray) out = g_byte_array_new();
    static const uint8_t start[4] = { 0, 0, 0, 1 };
    size_t o = 5;

    if (n < 7) {
        return false;
    }
    t->nal_len = (c[4] & 3) + 1;
    for (int set = 0; set < 2; set++) {     /* SPS, then PPS */
        unsigned count;

        if (o >= n) {
            return false;
        }
        count = set ? c[o] : c[o] & 0x1f;
        o++;
        while (count--) {
            unsigned len;

            if (o + 2 > n) {
                return false;
            }
            len = c[o] << 8 | c[o + 1];
            o += 2;
            if (len > n - o) {
                return false;
            }
            g_byte_array_append(out, start, 4);
            g_byte_array_append(out, c + o, len);
            o += len;
        }
    }
    t->config_len = out->len;
    t->config = g_byte_array_free(g_steal_pointer(&out), FALSE);
    return true;
}

/* The DecoderSpecificInfo of an esds box: the MPEG-4 stream headers. */
static bool hv_mpeg4_config(HVTrack *t, const uint8_t *c, size_t n)
{
    size_t o = 4;                           /* version and flags */

    while (o + 2 <= n) {
        unsigned tag = c[o++], len = 0;

        for (int i = 0; i < 4 && o < n; i++) {
            uint8_t b = c[o++];

            len = len << 7 | (b & 0x7f);
            if (!(b & 0x80)) {
                break;
            }
        }
        if (tag == 3) {                     /* ES descriptor: go inside */
            unsigned flags;

            if (o + 3 > n) {
                return false;
            }
            flags = c[o + 2];
            o += 3 + (flags & 0x80 ? 2 : 0) + (flags & 0x20 ? 2 : 0);
            if (flags & 0x40) {             /* URL */
                if (o >= n) {
                    return false;
                }
                o += 1 + c[o];
            }
        } else if (tag == 4) {              /* decoder configuration: too */
            if (o >= n || c[o] != 0x20) {   /* 0x20: MPEG-4 video */
                return false;
            }
            o += 13;
        } else if (tag == 5) {
            if (o > n || len > n - o || !len) {
                return false;
            }
            t->config = g_memdup2(c + o, len);
            t->config_len = len;
            return true;
        } else {
            o += len;
        }
    }
    return false;
}

static unsigned hv_bits(const uint8_t *d, size_t n, size_t *bit, unsigned count)
{
    unsigned v = 0;

    while (count--) {
        size_t at = (*bit)++;

        v = v << 1 | (at / 8 < n ? d[at / 8] >> (7 - at % 8) & 1 : 0);
    }
    return v;
}

/* Bits of a VOP's time increment, from the VOL header. */
static unsigned hv_mpeg4_time_bits(HVTrack *t)
{
    const uint8_t *d = t->config;
    size_t n = t->config_len, bit;
    unsigned verid = 1, resolution, bits = 1;

    for (size_t i = 0; i + 4 < n; i++) {
        if (d[i] || d[i + 1] || d[i + 2] != 1 || (d[i + 3] & 0xf0) != 0x20) {
            continue;
        }
        bit = (i + 4) * 8 + 9;              /* random access, object type */
        if (hv_bits(d, n, &bit, 1)) {
            verid = hv_bits(d, n, &bit, 4);
            hv_bits(d, n, &bit, 3);
        }
        if (hv_bits(d, n, &bit, 4) == 15) { /* aspect ratio, its own */
            hv_bits(d, n, &bit, 16);
        }
        if (hv_bits(d, n, &bit, 1)) {       /* control parameters */
            hv_bits(d, n, &bit, 3);
            if (hv_bits(d, n, &bit, 1)) {   /* VBV */
                bit += 79;
            }
        }
        if (hv_bits(d, n, &bit, 2) == 3 && verid != 1) {
            hv_bits(d, n, &bit, 4);
        }
        hv_bits(d, n, &bit, 1);
        resolution = hv_bits(d, n, &bit, 16);
        while (resolution > 1u << bits) {
            bits++;
        }
        return bits;
    }
    return 0;
}

/*
 * A VOP "not coded" repeats the picture before it. The guest copies that
 * itself without starting the decoder, and ffmpeg gives no picture for it.
 */
static bool hv_mpeg4_not_coded(const uint8_t *d, size_t n, unsigned time_bits)
{
    static const uint8_t vop[4] = { 0, 0, 1, 0xb6 };
    const uint8_t *p = memmem(d, MIN(n, 256), vop, 4);
    size_t bit;

    if (!p || !time_bits) {
        return false;
    }
    bit = (p - d + 4) * 8 + 2;              /* past the coding type */
    while (hv_bits(d, n, &bit, 1) && bit < n * 8) {
        continue;                           /* whole seconds */
    }
    bit += 1 + time_bits + 1;
    return bit < n * 8 && !hv_bits(d, n, &bit, 1);
}

static void hv_parse(HVTrack *t)
{
    const uint8_t *d = t->data;
    size_t ms, me, ts, te, a, b, sa, sb, ds, de, cs, ce;

    if (!ipod_classic_mp4_box(d, 0, t->size, "moov", &ms, &me)) {
        return;
    }
    for (size_t at = ms; ipod_classic_mp4_box(d, at, me, "trak", &ts, &te);
         at = te) {
        bool h264;

        if (!ipod_classic_mp4_box(d, ts, te, "mdia", &a, &b) ||
            !ipod_classic_mp4_box(d, a, b, "minf", &a, &b) ||
            !ipod_classic_mp4_box(d, a, b, "stbl", &sa, &sb) ||
            !ipod_classic_mp4_box(d, sa, sb, "stsd", &ds, &de) ||
            de - ds < 8 + 86) {
            continue;
        }
        h264 = !memcmp(d + ds + 12, "avc1", 4);
        if ((!h264 && memcmp(d + ds + 12, "mp4v", 4)) ||
            /* The boxes inside a visual sample entry follow 86 bytes of it. */
            !ipod_classic_mp4_box(d, ds + 8 + 86, de, h264 ? "avcC" : "esds",
                                  &cs, &ce) ||
            !(h264 ? hv_h264_config(t, d + cs, ce - cs)
                   : hv_mpeg4_config(t, d + cs, ce - cs))) {
            continue;
        }
        t->nsamples = ipod_classic_mp4_samples(d, t->size, sa, sb, &t->off,
                                               &t->len);
        if (!t->nsamples) {
            continue;
        }
        t->skip = g_new0(bool, t->nsamples);
        t->sync = g_new0(bool, t->nsamples);
        if (ipod_classic_mp4_box(d, sa, sb, "stss", &cs, &ce) && ce - cs >= 8) {
            uint32_t n = MIN(hv_be32(d + cs + 4), (ce - cs - 8) / 4);

            for (uint32_t i = 0; i < n; i++) {
                uint32_t s = hv_be32(d + cs + 8 + (size_t)i * 4);

                if (s >= 1 && s <= t->nsamples) {
                    t->sync[s - 1] = true;
                }
            }
        } else {                            /* no list: all of them are */
            memset(t->sync, 1, t->nsamples);
        }
        if (!h264) {
            unsigned bits = hv_mpeg4_time_bits(t);

            for (uint32_t s = 0; s < t->nsamples; s++) {
                t->skip[s] = hv_sample_ok(t, s) &&
                             hv_mpeg4_not_coded(d + t->off[s], t->len[s], bits);
            }
        }
        t->codec = h264 ? IPOD_VIDEO_H264 : IPOD_VIDEO_MPEG4;
        return;
    }
}

/* File k of the disk as a track; NULL past the last file. */
static HVTrack *hv_track(int k)
{
    HVTrack *t;

    if (k >= ARRAY_SIZE(hv.track)) {
        return NULL;
    }
    t = &hv.track[k];
    if (!t->parsed) {
        if (!ipod_classic_hle_audio_video_file(k, &t->data, &t->size)) {
            return NULL;
        }
        t->parsed = true;
        if (t->data) {
            hv_parse(t);
        }
        if (hv_trace() && t->data) {
            fprintf(stderr, "VDECTRACE file %d: codec %d, %u samples\n", k,
                    t->codec, t->nsamples);
        }
    }
    return t;
}

static bool hv_sample_has(HVTrack *t, uint32_t s, const uint8_t *data, size_t n)
{
    return s < t->nsamples && !t->skip[s] && hv_sample_ok(t, s) &&
           memmem(t->data + t->off[s], t->len[s], data, n);
}

/* The first sample from `from` on with this data, then those before it. */
static bool hv_search(HVTrack *t, uint32_t from, const uint8_t *data, size_t n,
                      uint32_t *sample)
{
    for (uint32_t i = 0; i < t->nsamples; i++) {
        uint32_t s = ((uint64_t)from + i) % t->nsamples;

        if (hv_sample_has(t, s, data, n)) {
            *sample = s;
            return true;
        }
    }
    return false;
}

/* Which frame the guest is decoding: hv.at and hv.at_sample. */
static bool hv_locate(IPodVideoCodec codec, const uint8_t *data, size_t len)
{
    size_t n = MIN(len, HV_NEEDLE);
    HVTrack *t = hv.at, *other;
    uint32_t s;

    if (!n) {
        return false;
    }
    /* Playback moves forward a frame at a time. */
    if (t && t->codec == codec) {
        for (s = hv.at_sample + 1; s <= hv.at_sample + 8; s++) {
            if (hv_sample_has(t, s, data, n)) {
                hv.at_sample = s;
                return true;
            }
        }
    }
    /* A frame of a few bytes, all of it "no change", can be anywhere. After a
     * few misses look through whole files only now and then: it is slow. */
    if (n < 16 || (hv.misses > 4 && hv.misses % 32)) {
        return false;
    }
    if (t && t->codec == codec && hv_search(t, hv.at_sample, data, n, &s)) {
        hv.at_sample = s;
        return true;
    }
    for (int k = 0; (other = hv_track(k)); k++) {
        if (other != t && other->codec == codec &&
            hv_search(other, 0, data, n, &s)) {
            hv.at = other;
            hv.at_sample = s;
            return true;
        }
    }
    return false;
}

/* ----------------------------------------------------------------- ffmpeg */

static bool hv_write(int fd, const uint8_t *data, size_t len)
{
    while (len) {
        ssize_t n = write(fd, data, len);

        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        data += n;
        len -= n;
    }
    return true;
}

/* One sample as an elementary stream. */
static bool hv_write_sample(HVTrack *t, uint32_t s, int fd)
{
    static const uint8_t start[4] = { 0, 0, 0, 1 };
    const uint8_t *p = t->data + t->off[s];
    size_t left = t->len[s];

    if (t->codec != IPOD_VIDEO_H264) {
        return hv_write(fd, p, left);
    }
    while (left > t->nal_len) {
        uint32_t len = 0;

        for (unsigned i = 0; i < t->nal_len; i++) {
            len = len << 8 | *p++;
        }
        left -= t->nal_len;
        len = MIN(len, left);
        if (!hv_write(fd, start, 4) || !hv_write(fd, p, len)) {
            return false;
        }
        p += len;
        left -= len;
    }
    return true;
}

static void *hv_writer(void *opaque)
{
    HVTrack *t = hv.t;
    bool ok = hv_write(hv.in, t->config, t->config_len);

    for (uint32_t s = hv.first; ok && s < t->nsamples; s++) {
        if (!t->skip[s] && hv_sample_ok(t, s)) {
            ok = hv_write_sample(t, s, hv.in);
        }
    }
    close(hv.in);
    return NULL;
}

/* The next sample from `s` on that decodes to a picture. */
static uint32_t hv_pictured(HVTrack *t, uint32_t s)
{
    while (s < t->nsamples && (t->skip[s] || !hv_sample_ok(t, s))) {
        s++;
    }
    return s;
}

/* yuv4mpeg: a header line, then "FRAME" and the planes of each picture. */
static void *hv_reader(void *opaque)
{
    FILE *f = fdopen(hv.out, "rb");
    char line[256];
    unsigned w = 0, h = 0;
    bool c420 = true;           /* the default without a C field */
    size_t size = 0;

    if (f && fgets(line, sizeof(line), f) && g_str_has_prefix(line, "YUV4MPEG2 ")) {
        g_auto(GStrv) field = g_strsplit(g_strchomp(line), " ", 0);

        for (int i = 1; field[i]; i++) {
            if (field[i][0] == 'W') {
                w = strtoul(field[i] + 1, NULL, 10);
            } else if (field[i][0] == 'H') {
                h = strtoul(field[i] + 1, NULL, 10);
            } else if (field[i][0] == 'C') {
                /* C420p10 and the like hold wider samples. */
                c420 = g_str_has_prefix(field[i], "C420") &&
                       !g_str_has_prefix(field[i], "C420p1");
            }
        }
        if (c420 && w && h && w <= HV_MAX_EDGE && h <= HV_MAX_EDGE) {
            size = w * h + 2 * (size_t)((w + 1) / 2) * ((h + 1) / 2);
        }
    }
    qemu_mutex_lock(&hv.lock);
    hv.width = w;
    hv.height = h;
    while (size && !hv.quit) {
        uint8_t *pixels;
        bool ok;

        if (hv.count == HV_QUEUE) {
            qemu_cond_wait(&hv.cond, &hv.lock);
            continue;
        }
        qemu_mutex_unlock(&hv.lock);
        pixels = g_malloc(size);
        ok = fgets(line, sizeof(line), f) && g_str_has_prefix(line, "FRAME") &&
             fread(pixels, 1, size, f) == size;
        qemu_mutex_lock(&hv.lock);
        if (!ok) {
            g_free(pixels);
            break;
        }
        hv.queue[(hv.head + hv.count++) % HV_QUEUE] =
            (HVPicture) { hv.next, pixels };
        hv.next = hv_pictured(hv.t, hv.next + 1);
        qemu_cond_broadcast(&hv.cond);
    }
    hv.eof = true;
    qemu_cond_broadcast(&hv.cond);
    qemu_mutex_unlock(&hv.lock);
    if (f) {
        fclose(f);
    } else {
        close(hv.out);
    }
    return NULL;
}

void ipod_classic_hle_video_stop(void)
{
    if (!hv.open) {
        return;
    }
    qemu_mutex_lock(&hv.lock);
    hv.quit = true;
    qemu_cond_broadcast(&hv.cond);
    qemu_mutex_unlock(&hv.lock);
    /* Both threads' pipes end with the process. */
    kill(hv.pid, SIGKILL);
    qemu_thread_join(&hv.writer);
    qemu_thread_join(&hv.reader);
    while (waitpid(hv.pid, NULL, 0) < 0 && errno == EINTR) {
        continue;
    }
    g_spawn_close_pid(hv.pid);
    while (hv.count) {
        g_free(hv.queue[hv.head].pixels);
        hv.head = (hv.head + 1) % HV_QUEUE;
        hv.count--;
    }
    hv.open = false;
}

static bool hv_start(HVTrack *t, uint32_t sample)
{
    const char *argv[] = {
        "ffmpeg", "-nostdin", "-v", "error", "-probesize", "65536",
        "-analyzeduration", "0", "-f", t->codec == IPOD_VIDEO_H264 ? "h264" : "m4v",
        /* One rate for input, times and output: ffmpeg then neither drops
         * nor repeats a picture, whatever the rate of the video. */
        "-r", "25", "-i", "pipe:0", "-an",
        "-vf", "settb=1/25,setpts=N", "-r", "25",
        "-f", "yuv4mpegpipe", "pipe:1", NULL
    };
    static bool inited;
    g_autoptr(GError) err = NULL;

    ipod_classic_hle_video_stop();
    if (!inited) {
        qemu_mutex_init(&hv.lock);
        qemu_cond_init(&hv.cond);
        inited = true;
    }
    if (!g_spawn_async_with_pipes(NULL, (char **)argv, NULL,
                                  G_SPAWN_SEARCH_PATH |
                                  G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL,
                                  &hv.pid, &hv.in, &hv.out, NULL, &err)) {
        warn_report("video: cannot run ffmpeg (%s); videos stay without a "
                    "picture. Install ffmpeg and start the VM again.",
                    err->message);
        hv.no_ffmpeg = true;
        return false;
    }
    qemu_set_cloexec(hv.in);
    qemu_set_cloexec(hv.out);
    if (hv_trace()) {
        fprintf(stderr, "VDECTRACE ffmpeg starts at sample %u of file %d\n",
                sample, (int)(t - hv.track));
    }
    hv.t = t;
    hv.first = sample;
    hv.next = hv_pictured(t, sample);
    hv.quit = hv.eof = false;
    hv.width = hv.height = 0;
    hv.head = hv.count = 0;
    hv.open = true;
    qemu_thread_create(&hv.writer, "vdec-in", hv_writer, NULL,
                       QEMU_THREAD_JOINABLE);
    qemu_thread_create(&hv.reader, "vdec-out", hv_reader, NULL,
                       QEMU_THREAD_JOINABLE);
    return true;
}

/* Take pictures off the queue up to `sample`. Lock held. */
static bool hv_take(uint32_t sample)
{
    while (hv.count && hv.queue[hv.head].sample <= sample) {
        HVPicture p = hv.queue[hv.head];

        hv.head = (hv.head + 1) % HV_QUEUE;
        hv.count--;
        qemu_cond_broadcast(&hv.cond);
        if (p.sample == sample) {
            size_t luma = hv.width * hv.height;
            size_t chroma = (hv.width + 1) / 2 * ((hv.height + 1) / 2);

            g_free(hv.pixels);
            hv.pixels = p.pixels;
            hv.frame = (IPodVideoFrame) {
                sample, hv.width, hv.height, p.pixels, p.pixels + luma,
                p.pixels + luma + chroma,
            };
            return true;
        }
        g_free(p.pixels);
    }
    return false;
}

static bool hv_fetch(HVTrack *t, uint32_t sample)
{
    int64_t deadline = g_get_monotonic_time() / 1000 + HV_TIMEOUT_MS;
    uint32_t key = sample, ready;
    bool got;

    while (key && !t->sync[key]) {
        key--;
    }
    if (hv.open && hv.t == t) {
        qemu_mutex_lock(&hv.lock);
        /* The first picture still to come out of the queue. */
        ready = hv.count ? hv.queue[hv.head].sample : hv.next;
        qemu_mutex_unlock(&hv.lock);
    } else {
        ready = UINT32_MAX;
    }
    if (ready == UINT32_MAX || sample < ready ||
        (key > ready && sample - ready > HV_NEAR)) {
        if (!hv_start(t, key)) {
            return false;
        }
    }

    qemu_mutex_lock(&hv.lock);
    /* Still queued pictures are later ones: this one is not coming. */
    while (!(got = hv_take(sample)) && !hv.count && !hv.eof &&
           g_get_monotonic_time() / 1000 < deadline) {
        qemu_cond_timedwait(&hv.cond, &hv.lock, 100);
    }
    qemu_mutex_unlock(&hv.lock);
    return got;
}

static const IPodVideoFrame *hv_frame(IPodVideoCodec codec,
                                      const uint8_t *data, size_t len)
{
    HVTrack *before = hv.at;
    uint32_t was = hv.at_sample;

    if (hv.no_ffmpeg) {
        return NULL;
    }
    if (!hv_locate(codec, data, len)) {
        if (hv_trace()) {
            fprintf(stderr, "VDECTRACE no file has these %zu bytes\n", len);
        }
        if (hv.misses++ == 4 && !hv.said_missing) {
            warn_report("video: the frames being decoded are in no video file "
                        "found on the disk; the picture does not change");
            hv.said_missing = true;
        }
        return NULL;
    }
    hv.misses = 0;
    if (hv_trace()) {
        fprintf(stderr, "VDECTRACE file %d sample %u\n",
                (int)(hv.at - hv.track), hv.at_sample);
    }
    if (hv.pixels && hv.at == before && hv.at_sample == was &&
        hv.t == hv.at && hv.frame.sample == was) {
        return &hv.frame;
    }
    if (!hv_fetch(hv.at, hv.at_sample)) {
        if (!hv.no_ffmpeg && !hv.said_late) {
            warn_report("video: ffmpeg gave no picture for frame %u; the "
                        "picture does not change", hv.at_sample);
            hv.said_late = true;
        }
        return NULL;
    }
    return &hv.frame;
}

const IPodVideoFrame *ipod_classic_hle_video_frame(IPodVideoCodec codec,
                                                   const uint8_t *data,
                                                   size_t len)
{
    /* The guest gives a frame 132 ms and must not see the wait. */
    bool freeze = runstate_is_running();
    const IPodVideoFrame *f;

    if (freeze) {
        cpu_disable_ticks();
    }
    f = hv_frame(codec, data, len);
    if (freeze) {
        cpu_enable_ticks();
    }
    return f;
}
