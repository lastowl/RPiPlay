#ifndef RAOP_CLASSIC_H
#define RAOP_CLASSIC_H

/* Classic RAOP audio: the SDP body of ANNOUNCE and the text Transport header
 * of SETUP. Parsing only, so both can be tested without a connection. */

/* Frames, as the Audio-Latency answer to RECORD. A sync packet names the frame
 * that enters the device now, to be heard this much later. Senders budget for
 * exactly this figure, so it is a promise that timed playback keeps, not a
 * measurement: the real output delay is taken off when scheduling. */
#define RAOP_CLASSIC_LATENCY 11025

enum { RAOP_MUSIC_ALAC = 0, RAOP_MUSIC_PCM, RAOP_MUSIC_AAC };

typedef struct {
    unsigned char ekey[72];     /* FairPlay-wrapped AES key */
    unsigned char iv[16];
    int encrypted;              /* 0: the sender uses no encryption */
    int codec;                  /* RAOP_MUSIC_* */
    unsigned rate, spf, bits;
} raop_classic_audio_t;

enum {
    RAOP_CLASSIC_OK = 0,
    RAOP_CLASSIC_INVALID = -1,     /* malformed or incomplete */
    RAOP_CLASSIC_UNSUPPORTED = -2  /* valid, but not something we can play */
};

int raop_classic_parse_sdp(const char *data, int length, raop_classic_audio_t *audio);

/* UDP transport with the sender's control and timing ports. */
int raop_classic_parse_transport(const char *transport, unsigned short *control,
                                 unsigned short *timing);

#endif
