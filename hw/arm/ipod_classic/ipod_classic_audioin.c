/*
 * Sources for the iPod classic's analog audio inputs. See
 * include/hw/arm/ipod_classic/ipod_classic_audioin.h for the property text.
 *
 * One machine has one of each input, so the sources live at file scope like
 * the rest of the audio path's shared state. They are host-side test signals,
 * not guest state: a reset and a migration leave them alone.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/units.h"
#include "audio/audio.h"
#include "hw/arm/ipod_classic/ipod_classic_audioin.h"

enum { SRC_SILENCE, SRC_TONE, SRC_NOISE, SRC_WAV, SRC_LIVE };

/* The largest WAV taken: 25 minutes of 44.1 kHz stereo. */
#define WAV_MAX_BYTES (256 * MiB)

#define LIVE_RATE   44100
#define LIVE_FRAMES 65536u                  /* 1.5 s, a power of two */
#define LIVE_MAX_LAG (LIVE_RATE * 3 / 10)
#define LIVE_LAG    (LIVE_RATE / 10)

typedef struct AudioSource {
    int kind;
    char *spec;
    double hz, beat;
    double gain;            /* linear */
    double noise;           /* linear peak of the added noise */
    double phase, beat_phase;
    int16_t *pcm;           /* wav: interleaved stereo, host order */
    uint32_t frames, rate;
    double pos;             /* wav, live: position in source frames */
} AudioSource;

static AudioSource sources[IPOD_CLASSIC_AUDIOIN_COUNT];

/* The host microphone. Open only while an input uses it. */
static struct {
    QEMUSoundCard card;
    bool registered;
    SWVoiceIn *voice;
    int16_t buf[LIVE_FRAMES][2];
    uint32_t wr;            /* free-running frame counter */
} live;

static double db_to_gain(double db)
{
    return pow(10.0, db / 20.0);
}

static double white_noise(void)
{
    static uint32_t state = 0x1d872b41;     /* the same noise in every run */

    state = state * 1664525u + 1013904223u;
    return (int32_t)state / 2147483648.0;
}

/* ---------------------------------------------------------------- WAV */

static bool wav_load(AudioSource *src, const char *path, Error **errp)
{
    g_autofree char *data = NULL;
    g_autoptr(GError) gerr = NULL;
    gsize size, at = 12;
    unsigned channels = 0, bits = 0, format = 0;
    struct stat st;

    if (stat(path, &st) == 0 && st.st_size > WAV_MAX_BYTES) {
        error_setg(errp, "%s: larger than 256 MiB", path);
        return false;
    }
    if (!g_file_get_contents(path, &data, &size, &gerr)) {
        error_setg(errp, "%s", gerr->message);
        return false;
    }
    if (size < 12 || memcmp(data, "RIFF", 4) || memcmp(data + 8, "WAVE", 4)) {
        error_setg(errp, "%s: not a WAV file", path);
        return false;
    }
    while (at + 8 <= size) {
        const char *chunk = data + at;
        gsize length = MIN((gsize)ldl_le_p(chunk + 4), size - at - 8);

        if (!memcmp(chunk, "fmt ", 4) && length >= 16) {
            format = lduw_le_p(chunk + 8);
            channels = lduw_le_p(chunk + 10);
            src->rate = ldl_le_p(chunk + 12);
            bits = lduw_le_p(chunk + 22);
        } else if (!memcmp(chunk, "data", 4)) {
            /* 0xfffe is WAVE_FORMAT_EXTENSIBLE, which recorders write too. */
            if ((format != 1 && format != 0xfffe) || bits != 16 ||
                (channels != 1 && channels != 2) || src->rate < 1000 ||
                src->rate > 384000) {
                error_setg(errp, "%s: needs 16-bit PCM, mono or stereo", path);
                return false;
            }
            src->frames = length / (2 * channels);
            if (!src->frames) {
                break;
            }
            src->pcm = g_new(int16_t, (gsize)src->frames * 2);
            for (uint32_t i = 0; i < src->frames; i++) {
                const char *frame = chunk + 8 + (gsize)i * 2 * channels;

                src->pcm[2 * i] = lduw_le_p(frame);
                src->pcm[2 * i + 1] = lduw_le_p(frame + 2 * (channels - 1));
            }
            return true;
        }
        at += 8 + length + (length & 1);
    }
    error_setg(errp, "%s: no audio data", path);
    return false;
}

/* --------------------------------------------------- the host's microphone */

static void live_read(void *opaque, int avail)
{
    while (avail >= 4) {
        uint32_t at = live.wr % LIVE_FRAMES;
        size_t want = MIN((size_t)avail / 4, LIVE_FRAMES - at) * 4;
        size_t got = AUD_read(live.voice, live.buf[at], want);

        live.wr += got / 4;
        if (got < want) {
            break;
        }
        avail -= got;
    }
}

static bool live_open(Error **errp)
{
    struct audsettings as = {
        .freq = LIVE_RATE,
        .nchannels = 2,
        .fmt = AUDIO_FORMAT_S16,
        .endianness = AUDIO_HOST_ENDIANNESS,
    };
    const char *on = getenv("AUDIOLIVE");

    if (live.voice) {
        return true;
    }
    /*
     * The audio layer only runs voices of a card it knew when the machine
     * started. With AUDIOLIVE the I2S model registers one at that point.
     */
    if (!on || !*on || *on == '0') {
        error_setg(errp, "live needs a VM with audio (AUDIOLIVE=1)");
        return false;
    }
    if (!live.registered) {
        if (!AUD_register_card("ipod.audio-in", &live.card, errp)) {
            return false;
        }
        live.registered = true;
    }
    live.voice = AUD_open_in(&live.card, NULL, "ipod.audio-in", NULL,
                             live_read, &as);
    if (!live.voice) {
        error_setg(errp, "the host's audio input did not open");
        return false;
    }
    AUD_set_active_in(live.voice, 1);
    return true;
}

static void live_close_unused(void)
{
    for (int i = 0; i < IPOD_CLASSIC_AUDIOIN_COUNT; i++) {
        if (sources[i].kind == SRC_LIVE) {
            return;
        }
    }
    if (live.voice) {
        AUD_set_active_in(live.voice, 0);
        AUD_close_in(&live.card, live.voice);
        live.voice = NULL;
    }
}

/* ---------------------------------------------------------- the property */

static bool parse_number(const char *text, double low, double high,
                         double *value, const char *key, Error **errp)
{
    double v;

    if (qemu_strtod_finite(text, NULL, &v) || v < low || v > high) {
        error_setg(errp, "%s must be %g to %g, not \"%s\"", key, low, high,
                   text);
        return false;
    }
    *value = v;
    return true;
}

bool ipod_classic_audioin_set(int input, const char *spec, Error **errp)
{
    static const char *const kinds[] = {
        "silence", "tone", "noise", "wav", "live"
    };
    AudioSource src = { .hz = 1000.0 };
    g_autofree char *copy = g_strdup(spec);
    char *rest = copy, *word = strsep(&rest, ",");
    const char *path = NULL;
    double db, noise_db = 0.0;
    bool has_noise = false;

    for (src.kind = 0; src.kind < ARRAY_SIZE(kinds); src.kind++) {
        if (!strcmp(word, kinds[src.kind])) {
            break;
        }
    }
    if (src.kind == ARRAY_SIZE(kinds)) {
        error_setg(errp, "unknown audio source \"%s\": use silence, tone, "
                   "noise, wav or live", word);
        return false;
    }
    db = src.kind == SRC_TONE ? -20.0 : src.kind == SRC_NOISE ? -30.0 : 0.0;

    while (rest) {
        const char *value;

        if (src.kind == SRC_WAV && strstart(rest, "path=", &path)) {
            break;
        }
        word = strsep(&rest, ",");
        if (src.kind != SRC_SILENCE && strstart(word, "db=", &value)) {
            if (!parse_number(value, -120, 40, &db, "db", errp)) {
                return false;
            }
        } else if (src.kind == SRC_TONE && strstart(word, "hz=", &value)) {
            if (!parse_number(value, 1, 24000, &src.hz, "hz", errp)) {
                return false;
            }
        } else if (src.kind == SRC_TONE && strstart(word, "beat=", &value)) {
            if (!parse_number(value, 0, 100, &src.beat, "beat", errp)) {
                return false;
            }
        } else if ((src.kind == SRC_TONE || src.kind == SRC_WAV) &&
                   strstart(word, "noise=", &value)) {
            if (!parse_number(value, -120, 0, &noise_db, "noise", errp)) {
                return false;
            }
            has_noise = true;
        } else {
            error_setg(errp, "%s does not take \"%s\"", kinds[src.kind], word);
            return false;
        }
    }
    src.gain = db_to_gain(db);
    src.noise = has_noise ? db_to_gain(noise_db) : 0.0;

    if (src.kind == SRC_WAV) {
        if (!path || !*path) {
            error_setg(errp, "wav needs path=FILE");
            return false;
        }
        if (!wav_load(&src, path, errp)) {
            return false;
        }
    }
    if (src.kind == SRC_LIVE) {
        if (!live_open(errp)) {
            return false;
        }
        src.pos = live.wr;
    }

    src.spec = g_strdup(spec);
    g_free(sources[input].spec);
    g_free(sources[input].pcm);
    sources[input] = src;
    live_close_unused();
    return true;
}

const char *ipod_classic_audioin_get(int input)
{
    return sources[input].spec ? sources[input].spec : "silence";
}

/* ---------------------------------------------------------------- frames */

static double between(double a, double b, double at)
{
    return (a + (b - a) * at) / 32768.0;
}

void ipod_classic_audioin_frame(int input, uint32_t rate, double out[2])
{
    AudioSource *src = &sources[input];
    double v[2] = { 0.0, 0.0 };

    switch (src->kind) {
    case SRC_TONE:
        v[0] = v[1] = sin(2.0 * M_PI * src->phase) *
                      (0.5 + 0.5 * cos(2.0 * M_PI * src->beat_phase));
        src->phase = fmod(src->phase + src->hz / rate, 1.0);
        src->beat_phase = fmod(src->beat_phase + src->beat / rate, 1.0);
        break;
    case SRC_NOISE:
        v[0] = v[1] = white_noise();
        break;
    case SRC_WAV: {
        uint32_t i = src->pos, next = i + 1 < src->frames ? i + 1 : 0;

        for (int ch = 0; ch < 2; ch++) {
            v[ch] = between(src->pcm[2 * i + ch], src->pcm[2 * next + ch],
                            src->pos - i);
        }
        src->pos = fmod(src->pos + (double)src->rate / rate, src->frames);
        break;
    }
    case SRC_LIVE: {
        /* The two clocks drift; stay LIVE_LAG behind the host. */
        double lag = live.wr - src->pos;

        if (lag > LIVE_MAX_LAG) {
            src->pos = live.wr - LIVE_LAG;
        } else if (lag < 2.0) {
            break;          /* nothing recorded yet */
        }
        uint32_t i = src->pos;

        for (int ch = 0; ch < 2; ch++) {
            v[ch] = between(live.buf[i % LIVE_FRAMES][ch],
                            live.buf[(i + 1) % LIVE_FRAMES][ch], src->pos - i);
        }
        src->pos += (double)LIVE_RATE / rate;
        break;
    }
    default:
        break;
    }
    for (int ch = 0; ch < 2; ch++) {
        out[ch] = v[ch] * src->gain;
    }
    if (src->noise > 0.0) {
        double n = white_noise() * src->noise;

        out[0] += n;
        out[1] += n;
    }
}
