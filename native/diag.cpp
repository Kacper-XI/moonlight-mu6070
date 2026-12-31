// Test rig only (tools/build-native.mjs --diag): plays a recorded clip through the real decoder
// and renderer at a steady frame rate, without a host. The clip is a little-endian frame count,
// the frame sizes, and then the Annex B frames themselves.
#ifdef MOONLIGHT_DIAG
#include "direct_udp.h"
#include "moonlight.hpp"
#include "stats.hpp"

#include "ppapi/cpp/var_array_buffer.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vector>

static std::vector<unsigned char> s_Clip;
static int s_Width, s_Height, s_Fps, s_Seconds;
int g_DiagSurface = 0;
int g_DiagPlayerMode = 0;
int g_DiagPacketSize = 0;
int g_DiagSlices = 0;

void MoonlightInstance::HandleDiag(int32_t callbackId, pp::VarArray args) {
    if (args.GetLength() >= 1 && args.Get(0).is_number()) {
        g_DiagSurface = args.Get(0).AsInt();
    }
    if (args.GetLength() >= 2 && args.Get(1).is_number()) {
        g_DiagPlayerMode = args.Get(1).AsInt();
    }
    if (args.GetLength() >= 3 && args.Get(2).is_number()) {
        g_DiagPacketSize = args.Get(2).AsInt();
    }
    if (args.GetLength() >= 4 && args.Get(3).is_number()) {
        g_DiagSlices = args.Get(3).AsInt();
    }
    PostResult(callbackId, true, pp::Var());
}

void* MoonlightInstance::ReplayThreadFunc(void* context) {
    MoonlightInstance* me = (MoonlightInstance*)context;
    const uint32_t* header = (const uint32_t*)&s_Clip[0];
    const uint32_t frames = header[0];
    char report[512];

    if (s_DrCallbacks.setup(VIDEO_FORMAT_H264, s_Width, s_Height, s_Fps, NULL, 0) == 0) {
        const uint64_t start = LiGetMillis();
        unsigned char* data = NULL;
        // g_DiagPlayerMode == 3 simulates real-world desktop/gaming transitions:
        //   0..2 s: 20 fps (static desktop), 2..7 s: 60 fps, 7..9.5 s: 2.5 s pause, 9.5..15 s: 60 fps
        const bool transitionTest = g_DiagPlayerMode == 3;
        uint32_t totalFrames = (uint32_t)(s_Fps * s_Seconds);
        uint64_t nextFrameMs = start;
        for (uint32_t i = 0; i < totalFrames; i++) {
            const uint32_t n = i % frames;
            if (n == 0) {
                data = &s_Clip[4 + 4 * frames];
            }

            // Split off the parameter sets like moonlight-common-c does
            std::vector<LENTRY> entries;
            const uint32_t size = header[1 + n];
            uint32_t begin = 0;
            for (uint32_t p = 1; p <= size; p++) {
                const bool startCode = p + 4 < size && !data[p] && !data[p + 1] && !data[p + 2] && data[p + 3] == 1;
                if (p == size || startCode) {
                    LENTRY entry;
                    memset(&entry, 0, sizeof(entry));
                    entry.data = (char*)&data[begin];
                    entry.length = p - begin;
                    const int startLen = data[begin + 2] == 1 ? 3 : 4;
                    const int type = data[begin + startLen] & 0x1F;
                    entry.bufferType = type == 7 ? BUFFER_TYPE_SPS : type == 8 ? BUFFER_TYPE_PPS : BUFFER_TYPE_PICDATA;
                    entries.push_back(entry);
                    begin = p;
                }
            }
            for (size_t e = 0; e + 1 < entries.size(); e++) {
                entries[e].next = &entries[e + 1];
            }

            DECODE_UNIT unit;
            memset(&unit, 0, sizeof(unit));
            unit.frameNumber = i + 1;
            unit.frameType = n == 0 ? FRAME_TYPE_IDR : FRAME_TYPE_PFRAME;
            unit.fullLength = size;
            unit.bufferList = &entries[0];
            s_DrCallbacks.submitDecodeUnit(&unit);
            data += size;

            if (stats::MaybeFormat(LiGetMillis(), report, sizeof(report))) {
                me->PostMessage(pp::Var(std::string("stats: ") + report));
            }

            if (transitionTest) {
                if (i == 40) {
                    // End of 2 s @ 20 fps -> switch to 60 fps
                    nextFrameMs += 1000 / s_Fps;
                } else if (i < 40) {
                    nextFrameMs += 50; // 20 fps
                } else if (i == 340) {
                    // 5 s @ 60 fps done -> 2.5 s pause (zero frames)
                    MoonlightInstance::ClLogMessage("PlayerDefault: [test] pausing 2500 ms at frame %u", i);
                    nextFrameMs += 2500;
                } else {
                    nextFrameMs += 1000 / s_Fps;
                }
                if (nextFrameMs > start + (uint64_t)s_Seconds * 1000) {
                    break;
                }
                const int64_t wait = (int64_t)nextFrameMs - (int64_t)LiGetMillis();
                if (wait > 0) {
                    usleep(wait * 1000);
                }
            } else {
                const int64_t wait = (int64_t)(start + (i + 1) * 1000 / s_Fps) - (int64_t)LiGetMillis();
                if (wait > 0) {
                    usleep(wait * 1000);
                }
            }
        }
        s_DrCallbacks.cleanup();
    }
    me->PostMessage(pp::Var("replayDone"));
    return NULL;
}

// Pretends that the browser took longer to confirm a frame, like the TV does
void MoonlightInstance::DelayedPaintFinished(int32_t result) {
    if (result == PP_OK && m_DiagPaintDelayMs > 0) {
        pp::Module::Get()->core()->CallOnMainThread(m_DiagPaintDelayMs,
            m_CallbackFactory.NewCallback(&MoonlightInstance::PaintFinished));
    } else {
        PaintFinished(result);
    }
}

// clip (null: the last one), width, height, fps, seconds, renderer, low latency, paint delay in ms
void MoonlightInstance::HandleReplay(int32_t callbackId, pp::VarArray args) {
    if (args.Get(0).is_array_buffer()) {
        pp::VarArrayBuffer buffer(args.Get(0));
        s_Clip.assign((unsigned char*)buffer.Map(), (unsigned char*)buffer.Map() + buffer.ByteLength());
        buffer.Unmap();
    }
    s_Width = args.Get(1).AsInt();
    s_Height = args.Get(2).AsInt();
    s_Fps = args.Get(3).AsInt();
    s_Seconds = args.Get(4).AsInt();
    SetRenderer(args.Get(5).AsString(), args.Get(6).AsBool());
    m_DiagPaintDelayMs = args.Get(7).AsInt();

    stats::Reset();
    if (m_UseVideoPlane) {
        DeleteDecoder();
    }
    const bool ok = m_UseVideoPlane || InitializeRenderingSurface(s_Width, s_Height);
    if (ok) {
        pthread_t t;
        pthread_create(&t, NULL, MoonlightInstance::ReplayThreadFunc, this);
        pthread_detach(t);
    }
    PostResult(callbackId, ok, pp::Var());
}

struct DirectTestCtx {
    MoonlightInstance* me;
    int32_t callbackId;
    int port;
    int expectedCount;
    int expectedSize;
};

static void DummyAudioCb(void* samples, uint32_t bufferSize, void* data) {
    memset(samples, 0, bufferSize);
    __sync_fetch_and_add((volatile int*)data, 1);
}

static void* DirectTestRecvThread(void* arg) {
    void** pair = (void**)arg;
    DirectUdpSocket* sock = (DirectUdpSocket*)pair[0];
    int* out = (int*)pair[1];
    std::vector<char> buf(65536);
    for (;;) {
        int n = directUdpRecvFrom(sock, &buf[0], (int)buf.size());
        if (n <= 0) {
            out[2] = n;
            break;
        }
        out[0]++;
        out[1] += n;
    }
    return NULL;
}

static void* DirectTestThread(void* arg) {
    DirectTestCtx* ctx = (DirectTestCtx*)arg;
    uint64_t t0 = LiGetMillis();
    // Pass 23 MB to verify the 2 MB cap avoids the 1,280-IPC storm
    DirectUdpSocket* sock = directUdpBind(AF_INET, NULL, 0, 23 * 1024 * 1024);
    uint64_t bindMs = LiGetMillis() - t0;
    if (sock == NULL) {
        ctx->me->PostResult(ctx->callbackId, false, pp::Var("bind failed"));
        delete ctx;
        return NULL;
    }

    int statsOut[3] = { 0, 0, -999 };
    void* pair[2] = { sock, statsOut };
    pthread_t rt;
    pthread_create(&rt, NULL, DirectTestRecvThread, pair);

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)ctx->port);
    inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
    int sent = directUdpSendTo(sock, "go", 2, (const struct sockaddr*)&dst, sizeof(dst));

    // Wait up to 3 s for all packets, then verify directUdpClose unblocks a waiting RecvFrom cleanly
    uint64_t deadline = LiGetMillis() + 3000;
    while (statsOut[0] < ctx->expectedCount && LiGetMillis() < deadline) {
        usleep(10 * 1000);
    }
    usleep(50 * 1000); // Ensure RecvFrom is blocked waiting for the next packet
    uint64_t closeT0 = LiGetMillis();
    directUdpClose(sock);
    pthread_join(rt, NULL);
    uint64_t closeMs = LiGetMillis() - closeT0;
    directUdpDestroy(sock);

    // Also verify 20 ms (960-sample) pp::AudioConfig playback works on Chromium 47
    volatile int audioTicks = 0;
    pp::Audio audio(ctx->me, pp::AudioConfig(ctx->me, PP_AUDIOSAMPLERATE_48000, 960),
                    DummyAudioCb, (void*)&audioTicks);
    bool audioValid = !audio.is_null();
    if (audioValid) {
        audio.StartPlayback();
        usleep(150 * 1000);
        audio.StopPlayback();
    }

    char res[256];
    snprintf(res, sizeof(res),
             "{\"bindMs\":%llu,\"sent\":%d,\"rxCount\":%d,\"rxBytes\":%d,\"closeRet\":%d,\"closeMs\":%llu,\"audioValid\":%s,\"audioTicks\":%d}",
             (unsigned long long)bindMs, sent, statsOut[0], statsOut[1], statsOut[2],
             (unsigned long long)closeMs, audioValid ? "true" : "false", (int)audioTicks);
    ctx->me->PostResult(ctx->callbackId, true, pp::Var(res));
    delete ctx;
    return NULL;
}

void MoonlightInstance::HandleTestDirect(int32_t callbackId, pp::VarArray args) {
    DirectTestCtx* ctx = new DirectTestCtx();
    ctx->me = this;
    ctx->callbackId = callbackId;
    ctx->port = args.Get(0).AsInt();
    ctx->expectedCount = args.Get(1).AsInt();
    ctx->expectedSize = args.Get(2).AsInt();
    pthread_t t;
    pthread_create(&t, NULL, DirectTestThread, ctx);
    pthread_detach(t);
}
#endif
