#include "moonlight.hpp"
#include "soundbuffer.hpp"
#include "stats.hpp"

#include <assert.h>

#define MAX_FRAME_SIZE 960 // 20 ms at 48 kHz

// Written by AudDecDecodeAndPlaySample, read by AudioPlayerSampleCallback. The framework guarantees
// that each of them only ever runs on one thread at a time.
static SoundBuffer s_Sound;
static short s_Decoded[MAX_FRAME_SIZE * SoundBuffer::CHANNELS];
static int s_FrameSize;

static void AudioPlayerSampleCallback(void* samples, uint32_t bufferSize, void* data) {
    assert(bufferSize == s_FrameSize * SoundBuffer::CHANNELS * sizeof(short));

    switch (s_Sound.Read((short*)samples, s_FrameSize)) {
        case SoundBuffer::RAN_DRY:
            stats::OnAudioGap();
            break;
        case SoundBuffer::SKIPPED:
            stats::OnAudioSkipped();
            break;
        default:
            break;
    }
}

int MoonlightInstance::AudDecInit(int audioConfiguration, POPUS_MULTISTREAM_CONFIGURATION opusConfig, void* context, int flags) {
    int err;

    s_Sound.Reset();
    s_FrameSize = opusConfig->samplesPerFrame;
    if (s_FrameSize <= 0 || s_FrameSize > MAX_FRAME_SIZE) {
        ClLogMessage("Unsupported audio frame size: %d", s_FrameSize);
        return -1;
    }

    g_Instance->m_OpusDecoder = opus_multistream_decoder_create(opusConfig->sampleRate,
                                                                opusConfig->channelCount,
                                                                opusConfig->streams,
                                                                opusConfig->coupledStreams,
                                                                opusConfig->mapping,
                                                                &err);
    if (g_Instance->m_OpusDecoder == NULL) {
        ClLogMessage("Opus decoder init failed: %d", err);
        return -1;
    }

    g_Instance->m_AudioPlayer = pp::Audio(g_Instance,
                                          pp::AudioConfig(g_Instance, PP_AUDIOSAMPLERATE_48000, s_FrameSize),
                                          AudioPlayerSampleCallback, NULL);
    g_Instance->m_AudioPlayer.StartPlayback();
    return 0;
}

void MoonlightInstance::AudDecCleanup(void) {
    g_Instance->m_AudioPlayer.StopPlayback();
    g_Instance->m_AudioPlayer = pp::Audio();

    if (g_Instance->m_OpusDecoder != NULL) {
        opus_multistream_decoder_destroy(g_Instance->m_OpusDecoder);
        g_Instance->m_OpusDecoder = NULL;
    }
}

void MoonlightInstance::AudDecDecodeAndPlaySample(char* sampleData, int sampleLength) {
    if (sampleData == NULL) {
        // This one got lost. The decoder comes up with something that fits.
        stats::OnAudioLost();
    }

    const int frames = opus_multistream_decode(g_Instance->m_OpusDecoder,
                                               (unsigned char*)sampleData, sampleLength,
                                               s_Decoded, MAX_FRAME_SIZE, 0);
    if (frames > 0) {
        s_Sound.Write(s_Decoded, frames);
    }
}

AUDIO_RENDERER_CALLBACKS MoonlightInstance::s_ArCallbacks = {
    .init = MoonlightInstance::AudDecInit,
    .start = NULL,
    .stop = NULL,
    .cleanup = MoonlightInstance::AudDecCleanup,
    .decodeAndPlaySample = MoonlightInstance::AudDecDecodeAndPlaySample,
    // Ask for 20 ms Opus packets instead of 5 ms/10 ms, cutting audio IPC packets by 4x/2x
    .capabilities = CAPABILITY_DIRECT_SUBMIT | CAPABILITY_SLOW_OPUS_DECODER | CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION
};
