/* Link-only libasound.so.2 stub for cross-compiling the host against the
 * device's ALSA ABI. Never shipped: the device uses its own libasound.so.2. */
#include "alsa_min.h"

int snd_pcm_open(snd_pcm_t **pcm, const char *name, int stream, int mode)
{
    (void)pcm; (void)name; (void)stream; (void)mode;
    return -1;
}

int snd_pcm_set_params(snd_pcm_t *pcm, int format, int access, unsigned int channels,
                       unsigned int rate, int soft_resample, unsigned int latency)
{
    (void)pcm; (void)format; (void)access; (void)channels; (void)rate; (void)soft_resample; (void)latency;
    return -1;
}

snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t *pcm, const void *buffer, snd_pcm_uframes_t size)
{
    (void)pcm; (void)buffer; (void)size;
    return -1;
}

int snd_pcm_recover(snd_pcm_t *pcm, int err, int silent)
{
    (void)pcm; (void)err; (void)silent;
    return -1;
}

int snd_pcm_prepare(snd_pcm_t *pcm) { (void)pcm; return 0; }
int snd_pcm_drop(snd_pcm_t *pcm) { (void)pcm; return 0; }
int snd_pcm_close(snd_pcm_t *pcm) { (void)pcm; return 0; }
const char *snd_strerror(int errnum) { (void)errnum; return "alsa stub"; }
