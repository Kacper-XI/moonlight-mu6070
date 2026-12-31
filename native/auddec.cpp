#include "moonlight.hpp"
#include "stats.hpp"

#include <assert.h>
#include <string.h>

#define MAX_CHANNEL_COUNT 2
#define FRAME_SIZE 240 // 5 ms at 48 kHz

// Must exceed MAX_QUEUED_FRAMES
#define RING_SIZE 32

// Most audio we let queue up (40 ms). After a Wi-Fi hiccup the backlog arrives all at once, and
// playing it all would leave the sound permanently behind the picture.
#define MAX_QUEUED_FRAMES 8

// Single producer (AudDecDecodeAndPlaySample), single consumer (AudioPlayerSampleCallback). The
// framework guarantees that each of them only ever runs on one thread at a time.
static short s_Ring[RING_SIZE][FRAME_SIZE * MAX_CHANNEL_COUNT];
static short s_DropBuffer[FRAME_SIZE * MAX_CHANNEL_COUNT];
static volatile int s_ReadIndex;
static volatile int s_WriteIndex;

static void AudioPlayerSampleCallback(void* samples, uint32_t bufferSize, void* data) {
    assert(bufferSize == FRAME_SIZE * MAX_CHANNEL_COUNT * sizeof(short));

    if (s_WriteIndex == s_ReadIndex) {
        memset(samples, 0, bufferSize);
        return;
    }

    // Make sure the frame is read after its index was seen, and released after it was copied
    __sync_synchronize();
    memcpy(samples, s_Ring[s_ReadIndex], bufferSize);
    __sync_synchronize();
    s_ReadIndex = (s_ReadIndex + 1) % RING_SIZE;
}

int MoonlightInstance::AudDecInit(int audioConfiguration, POPUS_MULTISTREAM_CONFIGURATION opusConfig, void* context, int flags) {
    int err;

    s_ReadIndex = s_WriteIndex = 0;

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
                                          pp::AudioConfig(g_Instance, PP_AUDIOSAMPLERATE_48000, FRAME_SIZE),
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
    const int queued = (s_WriteIndex - s_ReadIndex + RING_SIZE) % RING_SIZE;
    const bool drop = queued >= MAX_QUEUED_FRAMES;

    // Decode dropped frames too, otherwise the decoder state goes out of sync and it crackles
    const int decoded = opus_multistream_decode(g_Instance->m_OpusDecoder,
                                                (unsigned char*)sampleData, sampleLength,
                                                drop ? s_DropBuffer : s_Ring[s_WriteIndex], FRAME_SIZE, 0);
    if (drop) {
        stats::OnAudioDropped();
    } else if (decoded > 0) {
        // Publish the frame before its index
        __sync_synchronize();
        s_WriteIndex = (s_WriteIndex + 1) % RING_SIZE;
    }
}

AUDIO_RENDERER_CALLBACKS MoonlightInstance::s_ArCallbacks = {
    .init = MoonlightInstance::AudDecInit,
    .start = NULL,
    .stop = NULL,
    .cleanup = MoonlightInstance::AudDecCleanup,
    .decodeAndPlaySample = MoonlightInstance::AudDecDecodeAndPlaySample,
    .capabilities = CAPABILITY_DIRECT_SUBMIT
};
