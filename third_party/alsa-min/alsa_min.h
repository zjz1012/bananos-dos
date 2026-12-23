/*
 * Minimal declarations of the ALSA PCM API used by kairo98's Linux host.
 * The device links against the system's libasound.so.2 at runtime (same SONAME);
 * third_party/alsa-min/libasound.so.2 is a link-only stub.
 */
#ifndef KAIRO98_ALSA_MIN_H
#define KAIRO98_ALSA_MIN_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _snd_pcm snd_pcm_t;
typedef unsigned long snd_pcm_uframes_t;
typedef long snd_pcm_sframes_t;

enum {
    SND_PCM_STREAM_PLAYBACK = 0,
    SND_PCM_STREAM_CAPTURE = 1
};

enum {
    SND_PCM_FORMAT_S16_LE = 2
};

enum {
    SND_PCM_ACCESS_RW_INTERLEAVED = 3
};

int snd_pcm_open(snd_pcm_t **pcm, const char *name, int stream, int mode);
int snd_pcm_set_params(snd_pcm_t *pcm, int format, int access, unsigned int channels,
                       unsigned int rate, int soft_resample, unsigned int latency);
snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t *pcm, const void *buffer, snd_pcm_uframes_t size);
int snd_pcm_recover(snd_pcm_t *pcm, int err, int silent);
int snd_pcm_prepare(snd_pcm_t *pcm);
int snd_pcm_drop(snd_pcm_t *pcm);
int snd_pcm_close(snd_pcm_t *pcm);
const char *snd_strerror(int errnum);

#ifdef __cplusplus
}
#endif

#endif
