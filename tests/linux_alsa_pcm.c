#include <alsa/asoundlib.h>
#include <stdint.h>
#include <stdio.h>
int main(void) {
    snd_pcm_t *pcm;
    int r = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0);
    if (r < 0) { printf("HBOS_ALSA: open %s\n", snd_strerror(r)); return 1; }
    r = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE,
                          SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 0, 100000);
    if (r < 0) { printf("HBOS_ALSA: params %s\n", snd_strerror(r)); return 2; }
    int16_t samples[960];
    for (unsigned block=0; block<100; block++) {
        for (unsigned i=0; i<480; i++)
            samples[i*2]=samples[i*2+1]=((block*480+i)%120<60)?5000:-5000;
        snd_pcm_sframes_t n = snd_pcm_writei(pcm, samples, 480);
        if (n != 480) {
            printf("HBOS_ALSA: write %ld (%s)\n", (long)n,
                   n < 0 ? snd_strerror((int)n) : "short write");
            return 3;
        }
    }
    r = snd_pcm_drain(pcm);
    snd_pcm_close(pcm);
    printf("HBOS_ALSA: %s (48000 frames, 400Hz)\n",r<0?"FAIL":"PASS");
    return r<0?4:0;
}
