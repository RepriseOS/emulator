/*
 * What is connected to the iPod classic's two analog audio inputs.
 *
 * The dock connector's line-in (codec AIN1) carries a dock microphone or the
 * audio of Apple's Radio Remote. The headphone jack's microphone contact
 * (codec AIN2) carries a headset microphone. The machine's "line-in" and
 * "headset-mic" properties take one of
 *
 *   silence
 *   tone[,hz=1000][,db=-20][,beat=0][,noise=DB]
 *   noise[,db=-30]
 *   wav[,db=0][,noise=DB],path=FILE     16-bit PCM, mono or stereo, looped
 *   live[,db=0]                         the host's own microphone
 *
 * db is the level in dBFS at the ADC with the codec's input gain at 0 dB (for
 * wav and live, a change to the material's own level). beat turns the tone's
 * level up and down that many times a second, for a level meter to follow.
 * noise adds white noise to the source. path comes last, because it takes the
 * rest of the text.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_IPOD_CLASSIC_AUDIOIN_H
#define HW_ARM_IPOD_CLASSIC_AUDIOIN_H

#include "qapi/error.h"

enum {
    IPOD_CLASSIC_AUDIOIN_LINE,
    IPOD_CLASSIC_AUDIOIN_HEADSET,
    IPOD_CLASSIC_AUDIOIN_COUNT
};

/* Connect `spec` to an input. On an error the input keeps its old source. */
bool ipod_classic_audioin_set(int input, const char *spec, Error **errp);
const char *ipod_classic_audioin_get(int input);

/*
 * The next stereo frame at `rate`. A source advances only when frames are
 * taken from it.
 */
void ipod_classic_audioin_frame(int input, uint32_t rate, double out[2]);

#endif
