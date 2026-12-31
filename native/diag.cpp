// Test rig only (tools/build-native.mjs --diag): plays a recorded clip through the real decoder
// and renderer at a steady frame rate, without a host. The clip is a little-endian frame count,
// the frame sizes, and then the Annex B frames themselves.
#ifdef MOONLIGHT_DIAG
#include "moonlight.hpp"
#include "stats.hpp"

#include "ppapi/cpp/var_array_buffer.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vector>

static std::vector<unsigned char> s_Clip;
static int s_Width, s_Height, s_Fps, s_Seconds;

void* MoonlightInstance::ReplayThreadFunc(void* context) {
    MoonlightInstance* me = (MoonlightInstance*)context;
    const uint32_t* header = (const uint32_t*)&s_Clip[0];
    const uint32_t frames = header[0];
    char report[512];

    if (s_DrCallbacks.setup(VIDEO_FORMAT_H264, s_Width, s_Height, s_Fps, NULL, 0) == 0) {
        const uint64_t start = LiGetMillis();
        unsigned char* data = NULL;
        for (uint32_t i = 0; i < (uint32_t)(s_Fps * s_Seconds); i++) {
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

            const int64_t wait = (int64_t)(start + (i + 1) * 1000 / s_Fps) - (int64_t)LiGetMillis();
            if (wait > 0) {
                usleep(wait * 1000);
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
    const bool ok = InitializeRenderingSurface(s_Width, s_Height);
    if (ok) {
        pthread_t t;
        pthread_create(&t, NULL, MoonlightInstance::ReplayThreadFunc, this);
        pthread_detach(t);
    }
    PostResult(callbackId, ok, pp::Var());
}
#endif
