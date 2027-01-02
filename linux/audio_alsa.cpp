#include "audio_alsa.hpp"
#include <alsa/asoundlib.h>
#include <cstdio>
#include <cstdlib>

namespace airp::linux_port {

AlsaOutput::~AlsaOutput() {
    close();
}

bool AlsaOutput::open(unsigned int sample_rate, unsigned int channels) {
    close();
    const char* dev = std::getenv("AIRPWIN_ALSA_DEVICE");
    if (!dev || !*dev) dev = "default";
    snd_pcm_t* pcm = nullptr;
    int err = snd_pcm_open(&pcm, dev, SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0) {
        std::fprintf(stderr, "[ALSA] snd_pcm_open(%s) failed: %s\n", dev, snd_strerror(err));
        return false;
    }
    std::printf("[ALSA] Opened %s (%u Hz, %u ch)\n", dev, sample_rate, channels);
    err = snd_pcm_set_params(pcm,
                             SND_PCM_FORMAT_S16_LE,
                             SND_PCM_ACCESS_RW_INTERLEAVED,
                             channels,
                             sample_rate,
                             1,
                             300000); // 300 ms latency for Wi-Fi jitter
    if (err < 0) {
        std::fprintf(stderr, "[ALSA] snd_pcm_set_params failed: %s\n", snd_strerror(err));
        snd_pcm_close(pcm);
        return false;
    }
    handle_ = pcm;
    return true;
}

void AlsaOutput::write_s16(const int16_t* samples, size_t frames) {
    if (!handle_ || !samples || frames == 0) return;
    auto* pcm = static_cast<snd_pcm_t*>(handle_);
    snd_pcm_sframes_t written = snd_pcm_writei(pcm, samples, frames);
    if (written < 0) {
        snd_pcm_recover(pcm, static_cast<int>(written), 1);
    }
}

void AlsaOutput::close() {
    if (!handle_) return;
    auto* pcm = static_cast<snd_pcm_t*>(handle_);
    snd_pcm_drain(pcm);
    snd_pcm_close(pcm);
    handle_ = nullptr;
}

} // namespace airp::linux_port
