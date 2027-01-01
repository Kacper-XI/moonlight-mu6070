// Two ways of getting H.264 onto the panel:
//
//  "gl"     pp::VideoDecoder (hardware) -> texture -> GL quad composited with the page.
//           Known to work on 2017 Tizen 3.0 sets. The page is composited at 1080p, so there is
//           nothing to gain from streaming above 1080p this way.
//
//  "compositor"  Same decoder, but its textures go straight to the browser's compositor instead of
//           being drawn into a GL surface first. Saves a full screen pass per frame. This is a
//           "dev" interface, so it may be missing, in which case "gl" is used.
//
//  "plane"  Samsung's NaCl Player in low latency mode -> the TV's own video plane under the page.
//           Skips the GL compositor and can show real 4K, but Samsung only guarantees the player's
//           *default* mode on every model, hence opt-in.
#include "moonlight.hpp"
#include "stats.hpp"

#include "ppapi/lib/gl/gles2/gl2ext_ppapi.h"

#include "ppapi/cpp/samsung/video_decoder_samsung.h"

#include "nacl_player/buffering_listener.h"
#include "nacl_player/elementary_stream_listener.h"
#include "nacl_player/es_data_source.h"
#include "nacl_player/media_events_listener.h"
#include "nacl_player/media_player.h"

#include <h264_stream.h>

#include <memory>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define INITIAL_DECODE_BUFFER_LEN (256 * 1024)
#define SPS_EXTRA_BYTES 32

#define HW_DECODER_INIT_ATTEMPTS 15
#define HW_DECODER_RETRY_DELAY_MS 200
// After this many attempts, stop insisting on Samsung's low latency mode
#define HW_DECODER_LOW_LATENCY_ATTEMPTS 10

// The TV rejects streams that claim a higher level than its FHD decoder, even when it can decode
// them. 4.2 covers 1080p60.
#define MAX_SPS_LEVEL 42

// Decoded pictures that may wait for their turn. Keeping two absorbs brief pairs where one picture
// arrives slightly late and the next right behind it.
#define MAX_WAITING_PICTURES 2
// Drain a lingering extra queued frame after 2 seconds so it does not become permanent latency.
#define MAX_PAINTS_WITH_BACKLOG 120
// Request enough output picture textures so holding m_CurrentPicture + queued frames never stalls
// the hardware decoder during slow browser swaps.
#define MIN_DECODER_PICTURES 6

namespace NaClPlayer = Samsung::NaClPlayer;

static unsigned char* s_DecodeBuffer;
static unsigned int s_DecodeBufferLength;
static GLenum s_LastTextureTarget;
static bool s_FirstFrameDisplayed;
static bool s_LoggedDecodeError;
static bool s_LoggedCompositorError;
static uint64_t s_PaintStartMs;

static bool s_LowLatencyModeRejected;

static std::unique_ptr<NaClPlayer::MediaPlayer> s_Player;
static std::unique_ptr<NaClPlayer::ESDataSource> s_PlayerDataSource;
static std::unique_ptr<NaClPlayer::VideoElementaryStream> s_PlayerStream;
static bool s_PlayerAttached;
static uint64_t s_PlayerStartMs;
static double s_LastPacketPts;
static int32_t s_PlayerError;  // 0: this TV has no supported NaCl player mode
static int s_PlayerFps = 60;
static bool s_PlayerDefaultMode = false;
static bool s_PlayerIsHevc = false;

static pthread_mutex_t s_PlaneMutex = PTHREAD_MUTEX_INITIALIZER;
static struct {
    uint32_t generation;
    bool ready;          // Set once OnSeekData arrives so initial packets are never flushed
    bool playRequested;
    bool playing;
    bool buffering;
    bool haveTime;
    bool haveHostPts;
    int bufferedFrames;
    int framesPushed;
    uint32_t playBaseHostMs;
    uint64_t playWallMs;
    double playBasePts;
    double lastTime;
    uint64_t lastTimeWallMs;
} s_Plane;

class PlaneESListener : public NaClPlayer::ElementaryStreamListener {
    public:
        void OnNeedData(int32_t bytes) override {
#ifdef MOONLIGHT_DIAG
            if (++m_NeedCount <= 3) {
                MoonlightInstance::ClLogMessage("PlayerDefault: OnNeedData(%d) #%d at %llu ms",
                    bytes, m_NeedCount, (unsigned long long)(LiGetMillis() - s_PlayerStartMs));
            }
#else
            (void)bytes;
#endif
        }
        void OnEnoughData() override {
#ifdef MOONLIGHT_DIAG
            MoonlightInstance::ClLogMessage("PlayerDefault: OnEnoughData at %llu ms",
                (unsigned long long)(LiGetMillis() - s_PlayerStartMs));
#endif
        }
        void OnSeekData(NaClPlayer::TimeTicks new_position) override {
            pthread_mutex_lock(&s_PlaneMutex);
            s_Plane.ready = true;
            pthread_mutex_unlock(&s_PlaneMutex);
#ifdef MOONLIGHT_DIAG
            MoonlightInstance::ClLogMessage("PlayerDefault: OnSeekData(%.3f) at %llu ms",
                new_position, (unsigned long long)(LiGetMillis() - s_PlayerStartMs));
#else
            (void)new_position;
#endif
        }
        void Reset() { m_NeedCount = 0; }
    private:
        int m_NeedCount = 0;
};

class PlaneBufferingListener : public NaClPlayer::BufferingListener {
    public:
        void OnBufferingStart() override {
            pthread_mutex_lock(&s_PlaneMutex);
            s_Plane.buffering = true;
            const int pushed = s_Plane.framesPushed;
            pthread_mutex_unlock(&s_PlaneMutex);
#ifdef MOONLIGHT_DIAG
            MoonlightInstance::ClLogMessage("PlayerDefault: OnBufferingStart at %llu ms (pushed %d)",
                (unsigned long long)(LiGetMillis() - s_PlayerStartMs), pushed);
#else
            (void)pushed;
#endif
        }
        void OnBufferingProgress(uint32_t percent) override {
#ifdef MOONLIGHT_DIAG
            MoonlightInstance::ClLogMessage("PlayerDefault: OnBufferingProgress %u%% at %llu ms",
                percent, (unsigned long long)(LiGetMillis() - s_PlayerStartMs));
#else
            (void)percent;
#endif
        }
        void OnBufferingComplete() override {
            pthread_mutex_lock(&s_PlaneMutex);
            s_Plane.buffering = false;
            const bool needPlay = !s_Plane.playRequested;
            if (needPlay) {
                s_Plane.playRequested = true;
            }
            const uint32_t gen = s_Plane.generation;
            const int pushed = s_Plane.framesPushed;
            const double lastPts = s_LastPacketPts;
            pthread_mutex_unlock(&s_PlaneMutex);

#ifdef MOONLIGHT_DIAG
            MoonlightInstance::ClLogMessage("PlayerDefault: OnBufferingComplete at %llu ms (pushed %d, lastPts %.3f, needPlay %d)",
                (unsigned long long)(LiGetMillis() - s_PlayerStartMs), pushed, lastPts, needPlay ? 1 : 0);
#else
            (void)pushed;
            (void)lastPts;
#endif
            if (needPlay && s_Player) {
                s_Player->Play([gen](int32_t r) {
                    bool showVideo = false;
                    pthread_mutex_lock(&s_PlaneMutex);
                    if (gen == s_Plane.generation && r == NaClPlayer::ErrorCodes::Success) {
                        s_Plane.playing = true;
                        s_Plane.playWallMs = LiGetMillis();
                        s_Plane.playBasePts = s_LastPacketPts > 0.0 ? s_LastPacketPts : 0.0;
                        if (!s_FirstFrameDisplayed) {
                            s_FirstFrameDisplayed = true;
                            showVideo = true;
                        }
                    }
                    pthread_mutex_unlock(&s_PlaneMutex);
#ifdef MOONLIGHT_DIAG
                    MoonlightInstance::ClLogMessage("PlayerDefault: Play() -> %d at %llu ms",
                        r, (unsigned long long)(LiGetMillis() - s_PlayerStartMs));
#endif
                    if (showVideo && g_Instance != NULL) {
                        g_Instance->PostMessage(pp::Var("displayVideo"));
                    }
                });
            }
        }
};

class PlaneMediaEventsListener : public NaClPlayer::MediaEventsListener {
    public:
        void OnTimeUpdate(NaClPlayer::TimeTicks time) override {
            pthread_mutex_lock(&s_PlaneMutex);
            s_Plane.lastTime = time;
            s_Plane.lastTimeWallMs = LiGetMillis();
            s_Plane.haveTime = true;
            const double pushedPts = s_LastPacketPts;
            const int pushed = s_Plane.framesPushed;
            const double lagMs = (pushedPts - time) * 1000.0;
            // Gently guard against long-session PC vs TV clock drift without perturbing frame pacing
            if (s_Plane.playing && s_Plane.haveHostPts) {
                if (lagMs < 18.0) {
                    s_Plane.playBasePts += 0.002;
                } else if (lagMs > 120.0) {
                    s_Plane.playBasePts -= 0.002;
                }
            }
            pthread_mutex_unlock(&s_PlaneMutex);
            stats::OnPlaneLag(lagMs >= 0.0 ? (int32_t)(lagMs + 0.5) : 0);
#ifdef MOONLIGHT_DIAG
            MoonlightInstance::ClLogMessage("PlayerDefault: time=%.3f pushedPts=%.3f lag=%.0f ms (pushed %d)",
                time, pushedPts, lagMs, pushed);
#else
            (void)pushed;
#endif
        }
        void OnEnded() override {
#ifdef MOONLIGHT_DIAG
            MoonlightInstance::ClLogMessage("PlayerDefault: OnEnded");
#endif
        }
        void OnError(NaClPlayer::MediaPlayerError error) override {
            MoonlightInstance::ClLogMessage("Video plane: player error %d", (int)error);
        }
};

static PlaneESListener s_PlaneESListener;
static PlaneBufferingListener s_PlaneBufferingListener;
static PlaneMediaEventsListener s_PlaneMediaEventsListener;

// Runs a function on another thread and waits for it. Never call this from the main thread.
class Waiter {
    public:
        Waiter() : m_Done(false), m_Result(0) {
            pthread_mutex_init(&m_Mutex, NULL);
            pthread_cond_init(&m_Cond, NULL);
        }
        ~Waiter() {
            pthread_cond_destroy(&m_Cond);
            pthread_mutex_destroy(&m_Mutex);
        }
        void Signal(int result) {
            pthread_mutex_lock(&m_Mutex);
            m_Result = result;
            m_Done = true;
            pthread_cond_signal(&m_Cond);
            pthread_mutex_unlock(&m_Mutex);
        }
        int Wait() {
            pthread_mutex_lock(&m_Mutex);
            while (!m_Done) {
                pthread_cond_wait(&m_Cond, &m_Mutex);
            }
            pthread_mutex_unlock(&m_Mutex);
            return m_Result;
        }

    private:
        pthread_mutex_t m_Mutex;
        pthread_cond_t m_Cond;
        bool m_Done;
        int m_Result;
};

// ---------------------------------------------------------------------------------------------
// Video plane renderer

struct PlayerWork {
    bool setup;
    bool isHevc;
    int width, height, fps;
    Waiter waiter;
};

static void DestroyPlayer() {
    pthread_mutex_lock(&s_PlaneMutex);
    s_Plane.generation++;
    s_Plane.ready = false;
    s_Plane.playRequested = false;
    s_Plane.playing = false;
    s_Plane.buffering = false;
    pthread_mutex_unlock(&s_PlaneMutex);

    if (s_PlayerAttached) {
        s_Player->Stop();
        s_PlayerAttached = false;
    }
    if (s_Player) {
        s_Player->SetBufferingListener((NaClPlayer::BufferingListener*)nullptr);
        s_Player->SetMediaEventsListener((NaClPlayer::MediaEventsListener*)nullptr);
    }

    // AttachDataSource() has no counterpart. Destroying the source and player releases it.
    s_PlayerStream.reset();
    s_PlayerDataSource.reset();
    s_Player.reset();
}

static int CreatePlayer(int width, int height, int fps, bool isHevc) {
    s_PlayerError = 0;
    s_PlayerFps = fps > 0 ? fps : 60;
    s_PlayerIsHevc = isHevc;
    s_PlaneESListener.Reset();

    pthread_mutex_lock(&s_PlaneMutex);
    s_Plane.generation++;
    s_Plane.ready = false;
    s_Plane.playRequested = false;
    s_Plane.playing = false;
    s_Plane.buffering = false;
    s_Plane.haveTime = false;
    s_Plane.haveHostPts = false;
    s_Plane.bufferedFrames = 0;
    s_Plane.framesPushed = 0;
    s_Plane.playBaseHostMs = 0;
    s_Plane.playWallMs = 0;
    s_Plane.playBasePts = 0.0;
    s_Plane.lastTime = 0.0;
    s_Plane.lastTimeWallMs = 0;
    s_LastPacketPts = -1.0;
    pthread_mutex_unlock(&s_PlaneMutex);

    // Prefer Samsung's low latency player mode when the TV supports it, otherwise fall back to
    // MediaPlayerModeDefault (guaranteed on Tizen 3.0 sets like MU6070, running on the hardware
    // video plane at ~7% TV CPU with a 2-frame / ~34 ms decoder pipeline floor).
    s_PlayerDefaultMode = false;
    s_Player.reset(new NaClPlayer::MediaPlayer(NaClPlayer::MediaPlayer::BindPlayerToDisplay,
                                               NaClPlayer::MediaPlayer::MediaPlayerModeLowLatency));
    if (!s_Player->IsValid()) {
        s_PlayerDefaultMode = true;
        s_Player.reset(new NaClPlayer::MediaPlayer(NaClPlayer::MediaPlayer::BindPlayerToDisplay,
                                                   NaClPlayer::MediaPlayer::MediaPlayerModeDefault));
        if (!s_Player->IsValid()) {
            MoonlightInstance::ClLogMessage("Video plane: NaCl MediaPlayer is not supported by this TV");
            return -1;
        }
        s_Player->SetBufferingListener(&s_PlaneBufferingListener);
        s_Player->SetMediaEventsListener(&s_PlaneMediaEventsListener);
    }

    s_PlayerDataSource.reset(new NaClPlayer::ESDataSource());
    s_PlayerStream.reset(new NaClPlayer::VideoElementaryStream());

    int32_t err = s_PlayerDataSource->AddStream<NaClPlayer::VideoElementaryStream>(
        *s_PlayerStream, s_PlayerDefaultMode ? &s_PlaneESListener : nullptr);
    if (err == NaClPlayer::ErrorCodes::Success) {
        if (isHevc) {
            s_PlayerStream->SetVideoCodecType(NaClPlayer::VIDEOCODEC_TYPE_H265);
        } else {
            s_PlayerStream->SetVideoCodecType(NaClPlayer::VIDEOCODEC_TYPE_H264);
            s_PlayerStream->SetVideoCodecProfile(NaClPlayer::VIDEOCODEC_PROFILE_H264_HIGH);
        }
        s_PlayerStream->SetVideoFrameFormat(NaClPlayer::VIDEOFRAME_FORMAT_I420);
        s_PlayerStream->SetVideoFrameSize(NaClPlayer::Size(width, height));
        s_PlayerStream->SetFrameRate(NaClPlayer::Rational(s_PlayerFps, 1));
        err = s_PlayerStream->InitializeDone();
    }
    if (err == NaClPlayer::ErrorCodes::Success) {
        err = s_Player->AttachDataSource(*s_PlayerDataSource);
        s_PlayerAttached = err == NaClPlayer::ErrorCodes::Success;
    }
    if (err == NaClPlayer::ErrorCodes::Success) {
        s_PlayerStartMs = LiGetMillis();
        if (s_PlayerDefaultMode) {
            // In MediaPlayerModeDefault, Play() must be called after OnBufferingComplete().
            MoonlightInstance::ClLogMessage("Video plane: using default player mode (%s %dx%d@%d)",
                                            isHevc ? "HEVC" : "H.264", width, height, s_PlayerFps);
            return 0;
        }
        err = s_Player->Play();
    }
    if (err != NaClPlayer::ErrorCodes::Success) {
        MoonlightInstance::ClLogMessage("Video plane: player setup failed: %d", err);
        s_PlayerError = err;
        return -1;
    }

    return 0;
}

static void PlayerThreadCallback(void* userData, int32_t result) {
    PlayerWork* work = (PlayerWork*)userData;
    int err = -1;
    if (result == PP_OK && work->setup) {
        err = CreatePlayer(work->width, work->height, work->fps, work->isHevc);
    }
    if (err != 0) {
        DestroyPlayer();
    }
    work->waiter.Signal(err);
}

static int RunOnPlayerThread(pp::SimpleThread* thread, bool setup, int width, int height, int fps, bool isHevc) {
    PlayerWork work;
    work.setup = setup;
    work.isHevc = isHevc;
    work.width = width;
    work.height = height;
    work.fps = fps;
    if (thread->message_loop().PostWork(pp::CompletionCallback(&PlayerThreadCallback, &work)) != PP_OK) {
        return -1;
    }
    return work.waiter.Wait();
}

static int SubmitToPlayer(PDECODE_UNIT decodeUnit, unsigned int length) {
    double pts;
    if (s_PlayerDefaultMode) {
        // Wait for the player's initial OnSeekData(0.000) so the first IDR keyframe is never flushed.
        uint64_t waitStart = LiGetMillis();
        for (;;) {
            pthread_mutex_lock(&s_PlaneMutex);
            const bool ready = s_Plane.ready;
            pthread_mutex_unlock(&s_PlaneMutex);
            if (ready || LiGetMillis() - waitStart >= 500) {
                break;
            }
            usleep(1000);
        }

        const uint64_t nowMs = LiGetMillis();
        double pktDur = 1.0 / s_PlayerFps;
        pthread_mutex_lock(&s_PlaneMutex);
        if (!s_Plane.playing) {
            // Samsung's MediaPlayerModeDefault triggers OnBufferingComplete() after 4-6 frames
            // regardless of PTS span. Spacing initial frames 5 ms apart gives ~15-25 ms of Wi-Fi
            // jitter absorption without locking in 50+ ms of unnecessary startup latency.
            pts = s_Plane.bufferedFrames * 0.005;
            pktDur = 0.005;
            s_Plane.bufferedFrames++;
        } else if (decodeUnit->presentationTimeMs != 0) {
            // Stamp frames using the PC's smooth 90 kHz RTP capture timestamps so Wi-Fi arrival
            // jitter is never baked into presentation times (which would otherwise cause frame
            // skips and micro-stutters on MediaPlayerModeDefault).
            if (!s_Plane.haveHostPts) {
                s_Plane.haveHostPts = true;
                s_Plane.playBaseHostMs = decodeUnit->presentationTimeMs;
                s_Plane.playBasePts = s_LastPacketPts + (1.0 / s_PlayerFps);
            }
            const int32_t deltaMs = (int32_t)(decodeUnit->presentationTimeMs - s_Plane.playBaseHostMs);
            if (deltaMs < 0) {
                // Host encoder restarted and reset its timestamp epoch
                s_Plane.playBaseHostMs = decodeUnit->presentationTimeMs;
                s_Plane.playBasePts = s_LastPacketPts + (1.0 / s_PlayerFps);
                pts = s_Plane.playBasePts;
            } else {
                pts = s_Plane.playBasePts + deltaMs / 1000.0;
            }
        } else {
            pts = s_Plane.playBasePts + (nowMs - s_Plane.playWallMs) / 1000.0;
        }
        if (pts <= s_LastPacketPts) {
            pts = s_LastPacketPts + 0.001;
        }
        s_LastPacketPts = pts;
        pthread_mutex_unlock(&s_PlaneMutex);

        NaClPlayer::ESPacket packet;
        packet.pts = pts;
        packet.dts = pts;
        packet.duration = pktDur;
        packet.is_key_frame = decodeUnit->frameType == FRAME_TYPE_IDR;
        packet.size = length;
        packet.buffer = s_DecodeBuffer;

        const int32_t err = s_PlayerStream->AppendPacket(packet);
        if (err != NaClPlayer::ErrorCodes::Success) {
            if (!s_LoggedDecodeError) {
                MoonlightInstance::ClLogMessage("Video plane: AppendPacket failed: %d", err);
                s_LoggedDecodeError = true;
            }
            return DR_NEED_IDR;
        }
        pthread_mutex_lock(&s_PlaneMutex);
        s_Plane.framesPushed++;
        pthread_mutex_unlock(&s_PlaneMutex);
        return DR_OK;
    }

    // Low-latency mode: timestamps live in the player's running time, which started at Play().
    pts = (LiGetMillis() - s_PlayerStartMs) / 1000.0;
    if (pts <= s_LastPacketPts) {
        pts = s_LastPacketPts + 0.001;
    }
    s_LastPacketPts = pts;

    NaClPlayer::ESPacket packet;
    packet.pts = pts;
    packet.dts = pts;
    packet.duration = 0;
    packet.is_key_frame = decodeUnit->frameType == FRAME_TYPE_IDR;
    packet.size = length;
    packet.buffer = s_DecodeBuffer;

    const int32_t err = s_PlayerStream->AppendPacket(packet);
    if (err != NaClPlayer::ErrorCodes::Success) {
        if (!s_LoggedDecodeError) {
            MoonlightInstance::ClLogMessage("Video plane: AppendPacket failed: %d", err);
            s_LoggedDecodeError = true;
        }
        return DR_NEED_IDR;
    }

    if (!s_FirstFrameDisplayed) {
        s_FirstFrameDisplayed = true;
        g_Instance->PostMessage(pp::Var("displayVideo"));
    }
    return DR_OK;
}

// ---------------------------------------------------------------------------------------------
// GL and compositor renderers

#ifdef MOONLIGHT_DIAG
#define PAINT_FINISHED DelayedPaintFinished
#else
#define PAINT_FINISHED PaintFinished
#endif

static void IgnoreResult(void*, int32_t) {}

static const char k_VertexShader[] =
    "varying vec2 v_texCoord;            \n"
    "attribute vec4 a_position;          \n"
    "attribute vec2 a_texCoord;          \n"
    "uniform vec2 v_scale;               \n"
    "void main()                         \n"
    "{                                   \n"
    "    v_texCoord = v_scale * a_texCoord; \n"
    "    gl_Position = a_position;       \n"
    "}";

static const char k_FragmentShader2D[] =
    "precision mediump float;            \n"
    "varying vec2 v_texCoord;            \n"
    "uniform sampler2D s_texture;        \n"
    "void main()                         \n"
    "{"
    "    gl_FragColor = texture2D(s_texture, v_texCoord); \n"
    "}";

static const char k_FragmentShaderRectangle[] =
    "#extension GL_ARB_texture_rectangle : require\n"
    "precision mediump float;            \n"
    "varying vec2 v_texCoord;            \n"
    "uniform sampler2DRect s_texture;    \n"
    "void main()                         \n"
    "{"
    "    gl_FragColor = texture2DRect(s_texture, v_texCoord).rgba; \n"
    "}";

static const char k_FragmentShaderExternal[] =
    "#extension GL_OES_EGL_image_external : require\n"
    "precision mediump float;            \n"
    "varying vec2 v_texCoord;            \n"
    "uniform samplerExternalOES s_texture; \n"
    "void main()                         \n"
    "{"
    "    gl_FragColor = texture2D(s_texture, v_texCoord); \n"
    "}";

void MoonlightInstance::DidChangeFocus(bool gotFocus) {
    // Request an IDR frame to dump the frame queue that may have built up from the GL pipeline
    // being stalled.
    if (gotFocus && m_Running) {
        LiRequestIdrFrame();
    }
}

void MoonlightInstance::DidChangeView(const pp::View& view) {
    m_PluginRect = view.GetRect();
}

// Deleting the decoder crashes the TV's browser about one time in twelve, no matter how idle it is,
// and the TV may then refuse to open the app again for minutes. So keep it from one stream to the
// next, together with the GL context that it was made for.
bool MoonlightInstance::CanReuseDecoder(int width, int height) const {
    return m_VideoDecoder != NULL && !m_DecoderFailed && width == m_SurfaceWidth && height == m_SurfaceHeight &&
        m_UseCompositor == m_SurfaceUsesCompositor && m_LowLatencyDecoding == m_DecoderWantedLowLatency;
}

bool MoonlightInstance::InitializeRenderingSurface(int width, int height) {
    if (CanReuseDecoder(width, height)) {
        return true;
    }
    DeleteDecoder();

    if (!glInitializePPAPI(pp::Module::Get()->get_browser_interface())) {
        ClDisplayMessage("Unable to initialize OpenGL");
        return false;
    }

    int32_t contextAttributes[32];
    int attrIdx = 0;
    auto pushAttr = [&](int32_t k, int32_t v) {
        contextAttributes[attrIdx++] = k;
        contextAttributes[attrIdx++] = v;
    };
    pushAttr(PP_GRAPHICS3DATTRIB_ALPHA_SIZE,     0);
    pushAttr(PP_GRAPHICS3DATTRIB_BLUE_SIZE,      8);
    pushAttr(PP_GRAPHICS3DATTRIB_GREEN_SIZE,     8);
    pushAttr(PP_GRAPHICS3DATTRIB_RED_SIZE,       8);
    pushAttr(PP_GRAPHICS3DATTRIB_DEPTH_SIZE,     0);
    pushAttr(PP_GRAPHICS3DATTRIB_STENCIL_SIZE,   0);
    pushAttr(PP_GRAPHICS3DATTRIB_SAMPLES,        0);
    pushAttr(PP_GRAPHICS3DATTRIB_SAMPLE_BUFFERS, 0);
    pushAttr(PP_GRAPHICS3DATTRIB_WIDTH,          width);
    pushAttr(PP_GRAPHICS3DATTRIB_HEIGHT,         height);
    // By default the browser copies the whole picture at every swap to preserve it, which costs an
    // MU6070 almost half of its frames. It only listens to this here: SetAttribs() does nothing.
    pushAttr(PP_GRAPHICS3DATTRIB_SWAP_BEHAVIOR,  PP_GRAPHICS3DATTRIB_BUFFER_DESTROYED);
#ifdef MOONLIGHT_DIAG
    if (g_DiagSurface & 1) {
        pushAttr(PP_GRAPHICS3DATTRIB_FULLSCREEN_SAMSUNG, PP_TRUE);
    }
    if (g_DiagSurface & 2) {
        pushAttr(PP_GRAPHICS3DATTRIB_SINGLE_BUFFER, PP_TRUE);
    }
#endif
    contextAttributes[attrIdx++] = PP_GRAPHICS3DATTRIB_NONE;
    m_Graphics3D = pp::Graphics3D(this, contextAttributes);
#ifdef MOONLIGHT_DIAG
    ClLogMessage("Graphics3D(diag=%d) -> %s", g_DiagSurface, m_Graphics3D.is_null() ? "NULL" : "OK");
#endif
    if (m_Graphics3D.is_null()) {
        ClDisplayMessage("Unable to create OpenGL context");
        return false;
    }

    m_WaitingPictures.clear();
    m_PaintsWithBacklog = 0;
    m_FrontIsDrawn = false;
    m_IsPainting = false;
    s_LastTextureTarget = 0;
    m_SurfaceWidth = width;
    m_SurfaceHeight = height;
    m_SurfaceUsesCompositor = m_UseCompositor;

    if (m_UseCompositor) {
        m_Compositor = pp::Compositor(this);
        if (!m_Compositor.is_null() && BindGraphics(m_Compositor)) {
            // The GL context only lends its textures
            m_CompositorLayer = m_Compositor.AddLayer();

            // The compositor expects textures the way GL draws them, bottom row first. Decoded
            // pictures start at the top, so mirror the layer (around its center).
            static const float k_FlipVertically[16] = { 1, 0, 0, 0,  0, -1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 };
            m_CompositorLayer.SetTransform(k_FlipVertically);
            return true;
        }
        m_Compositor = pp::Compositor();
        m_UseCompositor = false;
        PostMessage(pp::Var("compositorUnsupported"));
    }

    if (!BindGraphics(m_Graphics3D)) {
        ClDisplayMessage("Unable to bind OpenGL context");
        m_Graphics3D = pp::Graphics3D();
        return false;
    }

    glSetCurrentContextPPAPI(m_Graphics3D.pp_resource());

    glDisable(GL_DITHER);
    glViewport(0, 0, width, height);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    static const float k_Vertices[] = {
        -1, -1, -1, 1, 1, -1, 1, 1,  // Position coordinates.
        0,  1,  0,  0, 1, 1,  1, 0,  // Texture coordinates.
    };
    GLuint buffer;
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof(k_Vertices), k_Vertices, GL_STATIC_DRAW);

    // The main thread can't block, so don't wait for this one
    m_Graphics3D.SwapBuffers(pp::CompletionCallback(&IgnoreResult, NULL));
    return true;
}

void MoonlightInstance::ReleaseRenderingSurface() {
    if (m_Graphics3D.is_null()) {
        return;
    }

    // The programs and buffers die with the context
    m_Texture2DShader = Shader();
    m_RectangleArbShader = Shader();
    m_ExternalOesShader = Shader();

    glSetCurrentContextPPAPI(0);
    BindGraphics(pp::Graphics3D());
    m_CompositorLayer = pp::CompositorLayer();
    m_Compositor = pp::Compositor();
    m_Graphics3D = pp::Graphics3D();

    // Release callbacks may still arrive for pictures of the decoder that is gone now
    m_PictureGeneration++;
}

// These must run on the main thread: that is where the GL context is current and where the decoder's
// picture callbacks and the paint callbacks run. Tearing down anywhere else races with them.
void MoonlightInstance::DeleteDecoder() {
    if (m_VideoDecoder == NULL) {
        return;
    }
    delete m_VideoDecoder;
    m_VideoDecoder = NULL;
    m_DecoderFailed = false;
    m_WaitingPictures.clear();
    m_PaintsWithBacklog = 0;
    m_FrontIsDrawn = false;
    m_IsPainting = false;
    ReleaseRenderingSurface();
}

void MoonlightInstance::ParkDecoder(int32_t result, void* waiter) {
    // A picture that is being painted right now goes back in PaintFinished()
    m_FrontIsDrawn = false;
    m_PaintsWithBacklog = 0;
    while (!m_WaitingPictures.empty()) {
        m_VideoDecoder->RecyclePicture(m_WaitingPictures.front());
        m_WaitingPictures.pop_front();
    }
    ((Waiter*)waiter)->Signal(0);
}

void MoonlightInstance::DispatchGetPicture(int32_t unused) {
    if (m_VideoDecoder != NULL) {
        m_VideoDecoder->GetPicture(
            m_CallbackFactory.NewCallbackWithOutput(&MoonlightInstance::PictureReady));
    }
}

void MoonlightInstance::SkipOldestPicture() {
    m_FrontIsDrawn = false;
    m_VideoDecoder->RecyclePicture(m_WaitingPictures.front());
    m_WaitingPictures.pop_front();
    stats::OnFrameSkipped();
}

void MoonlightInstance::PictureReady(int32_t result, PP_VideoPicture picture) {
    if (result != PP_OK || m_VideoDecoder == NULL) {
        return;
    }

    // Decode IDs are the low 32 bits of the submission time
    stats::OnFrameDecoded((uint32_t)LiGetMillis() - picture.decode_id);

    // Pictures don't arrive evenly: occasionally one is late and the next follows immediately.
    // Buffering up to two absorbs those pairs without losing a refresh.
    m_WaitingPictures.push_back(picture);
    if (m_WaitingPictures.size() > MAX_WAITING_PICTURES) {
        SkipOldestPicture();
    }

    DispatchGetPicture(0);

    if (!m_IsPainting) {
        PaintPicture();
    } else {
        DrawAhead();
    }
}

void MoonlightInstance::PictureReleased(int32_t result, PP_VideoPicture picture, uint32_t generation) {
    if (generation != m_PictureGeneration || m_VideoDecoder == NULL) {
        return;
    }
    if (result != PP_OK && !s_LoggedCompositorError) {
        ClLogMessage("Compositor: texture of type 0x%x failed: %d", picture.texture_target, result);
        s_LoggedCompositorError = true;
    }
    m_VideoDecoder->RecyclePicture(picture);
}

void MoonlightInstance::PresentPicture() {
    m_IsPainting = true;
    m_CompositorLayer.SetTexture(
        m_Graphics3D, m_CurrentPicture.texture_target, m_CurrentPicture.texture_id, m_PluginRect.size(),
        m_CallbackFactory.NewCallback(&MoonlightInstance::PictureReleased, m_CurrentPicture, m_PictureGeneration));
    m_Compositor.CommitLayers(m_CallbackFactory.NewCallback(&MoonlightInstance::PAINT_FINISHED));
}

bool MoonlightInstance::DrawPicture(const PP_VideoPicture& picture) {
    Shader* shader;
    const char* fragmentShader;
    float scaleX = 1.0f, scaleY = 1.0f;
    switch (picture.texture_target) {
        case GL_TEXTURE_2D:
            shader = &m_Texture2DShader;
            fragmentShader = k_FragmentShader2D;
            break;
        case GL_TEXTURE_RECTANGLE_ARB:
            shader = &m_RectangleArbShader;
            fragmentShader = k_FragmentShaderRectangle;
            scaleX = picture.texture_size.width;
            scaleY = picture.texture_size.height;
            break;
        case GL_TEXTURE_EXTERNAL_OES:
            shader = &m_ExternalOesShader;
            fragmentShader = k_FragmentShaderExternal;
            break;
        default:
            return false;
    }

    // Only touch GL state that changed since the last picture
    const bool targetChanged = picture.texture_target != s_LastTextureTarget;
    if (targetChanged) {
        if (!shader->program) {
            *shader = CreateProgram(k_VertexShader, fragmentShader);
        }
        glUseProgram(shader->program);
        glUniform2f(shader->texcoord_scale_location, scaleX, scaleY);
        glActiveTexture(GL_TEXTURE0);
        s_LastTextureTarget = picture.texture_target;
    }
    // Always, because a new stream may bring new textures under the same names
    glBindTexture(picture.texture_target, picture.texture_id);

    // The quad covers everything, but clearing tells tile based GPUs (like this TV's Mali) that
    // they don't have to load the previous contents.
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    return true;
}

void MoonlightInstance::DrawAhead() {
    if (m_UseCompositor || m_FrontIsDrawn || !m_IsPainting || m_WaitingPictures.empty()) {
        return;
    }
#ifdef MOONLIGHT_DIAG
    if (g_DiagSurface & 2) {
        return;
    }
#endif
    if (DrawPicture(m_WaitingPictures.front())) {
        glFlush();
        m_FrontIsDrawn = true;
    }
}

void MoonlightInstance::PaintPicture() {
    // Every picture that stays behind in the queue is a frame of delay. Drop it once it hasn't
    // been needed for a while.
    if (m_WaitingPictures.size() < 2) {
        m_PaintsWithBacklog = 0;
    } else if (++m_PaintsWithBacklog >= MAX_PAINTS_WITH_BACKLOG) {
        SkipOldestPicture();
        m_PaintsWithBacklog = 0;
    }

    m_CurrentPicture = m_WaitingPictures.front();
    m_WaitingPictures.pop_front();
    s_PaintStartMs = LiGetMillis();

    if (m_UseCompositor) {
        PresentPicture();
        return;
    }

    if (m_FrontIsDrawn) {
        m_FrontIsDrawn = false;
        m_IsPainting = true;
        m_Graphics3D.SwapBuffers(m_CallbackFactory.NewCallback(&MoonlightInstance::PAINT_FINISHED));
        DrawAhead();
        return;
    }

    if (!DrawPicture(m_CurrentPicture)) {
        // Recycle bogus pictures immediately
        m_VideoDecoder->RecyclePicture(m_CurrentPicture);
        return;
    }

    m_IsPainting = true;
    m_Graphics3D.SwapBuffers(m_CallbackFactory.NewCallback(&MoonlightInstance::PAINT_FINISHED));
    DrawAhead();
}

void MoonlightInstance::PaintFinished(int32_t result) {
    m_IsPainting = false;

    // Aborted because the stream is being torn down
    if (result != PP_OK || m_VideoDecoder == NULL) {
        return;
    }

    stats::OnFrameRendered((uint32_t)(LiGetMillis() - s_PaintStartMs));
    if (!s_FirstFrameDisplayed) {
        s_FirstFrameDisplayed = true;
        PostMessage(pp::Var("displayVideo"));
    }

    // The compositor hands its pictures back through PictureReleased()
    if (!m_UseCompositor) {
        m_VideoDecoder->RecyclePicture(m_CurrentPicture);
    }

    if (!m_WaitingPictures.empty()) {
        PaintPicture();
    }
}

void MoonlightInstance::CreateShader(GLuint program, GLenum type, const char* source, int size) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, &size);
    glCompileShader(shader);
    glAttachShader(program, shader);
    glDeleteShader(shader);
}

Shader MoonlightInstance::CreateProgram(const char* vertexShader, const char* fragmentShader) {
    Shader shader;

    shader.program = glCreateProgram();
    CreateShader(shader.program, GL_VERTEX_SHADER, vertexShader, strlen(vertexShader));
    CreateShader(shader.program, GL_FRAGMENT_SHADER, fragmentShader, strlen(fragmentShader));
    glLinkProgram(shader.program);
    glUseProgram(shader.program);

    glUniform1i(glGetUniformLocation(shader.program, "s_texture"), 0);
    shader.texcoord_scale_location = glGetUniformLocation(shader.program, "v_scale");

    GLint positionLocation = glGetAttribLocation(shader.program, "a_position");
    GLint texCoordLocation = glGetAttribLocation(shader.program, "a_texCoord");
    glEnableVertexAttribArray(positionLocation);
    glVertexAttribPointer(positionLocation, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glEnableVertexAttribArray(texCoordLocation);
    glVertexAttribPointer(texCoordLocation, 2, GL_FLOAT, GL_FALSE, 0, static_cast<float*>(0) + 8);
    return shader;
}

// ---------------------------------------------------------------------------------------------
// moonlight-common-c decoder callbacks

static void FreeDecodeBuffer() {
    free(s_DecodeBuffer);
    s_DecodeBuffer = NULL;
    s_DecodeBufferLength = 0;
}

void MoonlightInstance::SetRenderer(const std::string& renderer, bool lowLatency) {
    m_UseVideoPlane = renderer == "plane";
    m_UseCompositor = renderer == "compositor";
    m_LowLatencyDecoding = lowLatency;
}

int MoonlightInstance::VidDecSetup(int videoFormat, int width, int height, int redrawRate, void* context, int drFlags) {
    s_FirstFrameDisplayed = false;
    s_LoggedDecodeError = false;

    s_DecodeBufferLength = INITIAL_DECODE_BUFFER_LEN;
    s_DecodeBuffer = (unsigned char*)malloc(s_DecodeBufferLength);
    if (s_DecodeBuffer == NULL) {
        return -1;
    }

    if (g_Instance->m_UseVideoPlane) {
        const bool isHevc = (videoFormat & VIDEO_FORMAT_MASK_H265) != 0;
        if (RunOnPlayerThread(g_Instance->m_PlayerThread, true, width, height, redrawRate, isHevc) != 0) {
            FreeDecodeBuffer();
            g_Instance->PostMessage(pp::Var("planeUnsupported: " + std::to_string(s_PlayerError)));
            return -1;
        }
        g_Instance->PostMessage(pp::Var(std::string("decoderMode: ") + (isHevc ? "HEVC" : "H.264")));
        g_Instance->PostMessage(pp::Var("planeActive"));
        return 0;
    }

    if (g_Instance->m_VideoDecoder != NULL) {
        // Kept from the last stream. The new one begins with an IDR frame and its own SPS.
        g_Instance->PostMessage(pp::Var(std::string("decoderMode: ") +
            (g_Instance->m_DecoderIsLowLatency ? "low latency" : "normal")));
        pp::Module::Get()->core()->CallOnMainThread(0,
            g_Instance->m_CallbackFactory.NewCallback(&MoonlightInstance::DispatchGetPicture));
        return 0;
    }

    // The TV has a single hardware decoder and the previous owner (another app's video, or our
    // own last stream) gives it up asynchronously, so be patient. There is no CPU fallback: the
    // TV's CPU can't keep up with even 720p.
    int32_t err = PP_ERROR_FAILED;
    bool lowLatencyMode = false, lowLatencyFailed = false;
    for (int attempt = 0; attempt < HW_DECODER_INIT_ATTEMPTS; attempt++) {
        g_Instance->m_VideoDecoder = new pp::VideoDecoder(g_Instance);

        // By default the decoder holds on to several frames before it outputs the first one
        // (3 to 4 on the MU6070). Samsung's extension turns that off.
        lowLatencyMode = false;
        if (g_Instance->m_LowLatencyDecoding && !s_LowLatencyModeRejected &&
                attempt < HW_DECODER_LOW_LATENCY_ATTEMPTS) {
            pp::VideoDecoderSamsung samsung(*g_Instance->m_VideoDecoder);
            lowLatencyMode = samsung.SetLatencyMode(PP_VIDEOLATENCYMODE_LOW) == PP_OK;
        }
        err = g_Instance->m_VideoDecoder->Initialize(g_Instance->m_Graphics3D, PP_VIDEOPROFILE_H264HIGH,
#ifdef MOONLIGHT_DIAG
                                                     // The desktop test rig has no hardware H.264
                                                     PP_HARDWAREACCELERATION_WITHFALLBACK,
                                                     (g_DiagSurface & 4) ? MIN_DECODER_PICTURES : 0,
                                                     pp::BlockUntilComplete());
#else
                                                     PP_HARDWAREACCELERATION_ONLY,
                                                     0,
                                                     pp::BlockUntilComplete());
#endif
        if (err == PP_OK) {
            s_LowLatencyModeRejected = s_LowLatencyModeRejected || (lowLatencyFailed && !lowLatencyMode);
            break;
        }
        lowLatencyFailed = lowLatencyFailed || lowLatencyMode;

        delete g_Instance->m_VideoDecoder;
        g_Instance->m_VideoDecoder = NULL;
        if (err != PP_ERROR_NOTSUPPORTED && err != PP_ERROR_RESOURCE_FAILED) {
            break;
        }
        usleep(HW_DECODER_RETRY_DELAY_MS * 1000);
    }

    if (err != PP_OK) {
        FreeDecodeBuffer();
        ClLogMessage("Hardware decoder init failed: %d", err);
        g_Instance->PostMessage(pp::Var("decoderUnavailable: " + std::to_string(err)));
        return -1;
    }

    g_Instance->m_DecoderFailed = false;
    g_Instance->m_DecoderWantedLowLatency = g_Instance->m_LowLatencyDecoding;
    g_Instance->m_DecoderIsLowLatency = lowLatencyMode;
    g_Instance->PostMessage(pp::Var(std::string("decoderMode: ") +
        (lowLatencyMode ? "low latency" : "normal")));

    pp::Module::Get()->core()->CallOnMainThread(0,
        g_Instance->m_CallbackFactory.NewCallback(&MoonlightInstance::DispatchGetPicture));
    return 0;
}

void MoonlightInstance::VidDecCleanup(void) {
    if (g_Instance->m_UseVideoPlane) {
        RunOnPlayerThread(g_Instance->m_PlayerThread, false, 0, 0, 0, false);
    } else {
        // Drop what is left of this stream. This also ends the pending GetPicture().
        if (g_Instance->m_VideoDecoder->Reset(pp::BlockUntilComplete()) != PP_OK) {
            g_Instance->m_DecoderFailed = true;
        }

        Waiter waiter;
        pp::Module::Get()->core()->CallOnMainThread(0,
            g_Instance->m_CallbackFactory.NewCallback(&MoonlightInstance::ParkDecoder, (void*)&waiter));
        waiter.Wait();
    }
    FreeDecodeBuffer();
}

static void WriteSpsNalu(PLENTRY nalu, unsigned char* outBuffer, unsigned int* offset) {
    const int startLen = nalu->data[2] == 0x01 ? 3 : 4;
    h264_stream_t* stream = h264_new();

    read_nal_unit(stream, (unsigned char*)&nalu->data[startLen], nalu->length - startLen);

    if (stream->sps->level_idc > MAX_SPS_LEVEL && !g_Instance->UsesVideoPlane()) {
        stream->sps->level_idc = MAX_SPS_LEVEL;
    }

    // Declare that frames are never reordered and that only one needs to be buffered. Without
    // these restrictions the decoder has to assume the worst case for the level and sits on
    // several frames before it outputs the first one, which is pure added latency.
    stream->sps->num_ref_frames = 1;
    stream->sps->vui_parameters_present_flag = 1;
    if (!stream->sps->vui.bitstream_restriction_flag) {
        stream->sps->vui.bitstream_restriction_flag = 1;
        stream->sps->vui.motion_vectors_over_pic_boundaries_flag = 1;
        stream->sps->vui.max_bytes_per_pic_denom = 2;
        stream->sps->vui.max_bits_per_mb_denom = 1;
        stream->sps->vui.log2_max_mv_length_horizontal = 16;
        stream->sps->vui.log2_max_mv_length_vertical = 16;
    }
    stream->sps->vui.num_reorder_frames = 0;
    stream->sps->vui.max_dec_frame_buffering = 1;

    // Copy the Annex B prefix over from the original SPS
    memcpy(&outBuffer[*offset], nalu->data, startLen);
    *offset += startLen;

    *offset += write_nal_unit(stream, &outBuffer[*offset], nalu->length + SPS_EXTRA_BYTES - startLen);
    h264_free(stream);
}

int MoonlightInstance::VidDecSubmitDecodeUnit(PDECODE_UNIT decodeUnit) {
    unsigned int totalLength = decodeUnit->fullLength;
    if (decodeUnit->frameType == FRAME_TYPE_IDR) {
        totalLength += SPS_EXTRA_BYTES;
    }

    if (totalLength > s_DecodeBufferLength) {
        unsigned char* bigger = (unsigned char*)realloc(s_DecodeBuffer, totalLength);
        if (bigger == NULL) {
            return DR_NEED_IDR;
        }
        s_DecodeBuffer = bigger;
        s_DecodeBufferLength = totalLength;
    }

    unsigned int offset = 0;
    for (PLENTRY entry = decodeUnit->bufferList; entry != NULL; entry = entry->next) {
        if (entry->bufferType == BUFFER_TYPE_SPS && !s_PlayerIsHevc) {
            WriteSpsNalu(entry, s_DecodeBuffer, &offset);
        } else {
            memcpy(&s_DecodeBuffer[offset], entry->data, entry->length);
            offset += entry->length;
        }
    }

    stats::OnFrameReceived(decodeUnit->frameNumber, decodeUnit->fullLength, decodeUnit->frameHostProcessingLatency,
                           (uint32_t)(decodeUnit->enqueueTimeMs - decodeUnit->receiveTimeMs));

    if (g_Instance->m_UseVideoPlane) {
        return SubmitToPlayer(decodeUnit, offset);
    }

    const int32_t err = g_Instance->m_VideoDecoder->Decode((uint32_t)LiGetMillis(), offset, s_DecodeBuffer,
                                                           pp::BlockUntilComplete());
    if (err != PP_OK) {
        // The decoder doesn't recover from errors, so the page has to start over
        g_Instance->m_DecoderFailed = true;
        if (!s_LoggedDecodeError && err != PP_ERROR_ABORTED) {
            g_Instance->PostMessage(pp::Var("decoderFailed: " + std::to_string(err)));
            s_LoggedDecodeError = true;
        }
        return DR_NEED_IDR;
    }
    return DR_OK;
}

DECODER_RENDERER_CALLBACKS MoonlightInstance::s_DrCallbacks = {
    .setup = MoonlightInstance::VidDecSetup,
    .start = NULL,
    .stop = NULL,
    .cleanup = MoonlightInstance::VidDecCleanup,
    .submitDecodeUnit = MoonlightInstance::VidDecSubmitDecodeUnit,
    .capabilities = CAPABILITY_SLICES_PER_FRAME(4)
};
