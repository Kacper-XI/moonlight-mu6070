#pragma once

#include "ppapi/cpp/audio.h"
#include "ppapi/cpp/compositor.h"
#include "ppapi/cpp/compositor_layer.h"
#include "ppapi/cpp/graphics_3d.h"
#include "ppapi/cpp/instance.h"
#include "ppapi/cpp/module.h"
#include "ppapi/cpp/mouse_lock.h"
#include "ppapi/cpp/text_input_controller.h"
#include "ppapi/cpp/var.h"
#include "ppapi/cpp/var_array.h"
#include "ppapi/cpp/var_dictionary.h"
#include "ppapi/cpp/video_decoder.h"

#include "ppapi/c/pp_input_event.h"
#include "ppapi/c/ppb_gamepad.h"
#include "ppapi/c/ppb_opengles2.h"

#include "ppapi/utility/completion_callback_factory.h"
#include "ppapi/utility/threading/simple_thread.h"

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include "nacl_io/nacl_io.h"

#include <deque>
#include <pthread.h>
#include <stdint.h>
#include <string>

#include <Limelight.h>
#include <opus_multistream.h>

// These are mostly I/O bound, and our HTTP library is synchronous, so keep several around
// to allow concurrent requests.
#define HTTP_HANDLER_THREADS 8

#define MAX_GAMEPADS 4

struct Shader {
    Shader() : program(0), texcoord_scale_location(0) {}

    GLuint program;
    GLint texcoord_scale_location;
};

class MoonlightInstance : public pp::Instance, public pp::MouseLock {
    public:
        explicit MoonlightInstance(PP_Instance instance);
        virtual ~MoonlightInstance();

        bool Init(uint32_t argc, const char* argn[], const char* argv[]);

        // Messages from the page
        void HandleMessage(const pp::Var& message);
        void HandleStartStream(int32_t callbackId, pp::VarArray args);
        void HandleStopStream(int32_t callbackId);
        void HandleSendKey(pp::VarArray args);
        void HandlePageGamepads(pp::VarArray args);
        void HandleWake(int32_t callbackId, pp::VarArray args);
        void PostResult(int32_t callbackId, bool ok, const pp::Var& value);

        // HTTP and pairing (run on the HTTP thread pool)
        void MakeCert(int32_t callbackId);
        void LoadCert(const char* certStr, const char* keyStr);
        void NvHTTPInit(int32_t callbackId, pp::VarArray args);
        void NvHTTPRequest(int32_t result, int32_t callbackId, pp::VarArray args);
        void PairCallback(int32_t result, int32_t callbackId, pp::VarArray args);
        static void OSSLThreadLock(int mode, int n, const char*, int);
        static unsigned long OSSLThreadId(void);

        // Input
        bool HandleInputEvent(const pp::InputEvent& event);
        bool ReportMouseMovement();
        void MouseLockLost();
        void DidLockMouse(int32_t result);
        void LockMouseOrJustCaptureInput();
        void UnlockMouseOrJustReleaseInput();
        bool PollGamepads();
        static void ResetGamepads();
        static void SetGamepadsPaused(bool paused);

        // Stream lifecycle. Everything except the thread functions runs on the main thread, and
        // there is exactly one teardown path (StopConnection -> StopThreadFunc -> OnStopComplete)
        // no matter whether the user, the host or a failed connection ended the stream.
        void StopConnection();
        void OnConnectionStarted(int32_t unused);
        void OnConnectionEnded(int32_t errorCode);
        void OnStopComplete(int32_t unused);
        static void* ConnectionThreadFunc(void* context);
        static void* InputThreadFunc(void* context);
        static void* StopThreadFunc(void* context);

        // moonlight-common-c callbacks
        static void ClStageStarting(int stage);
        static void ClStageFailed(int stage, int errorCode);
        static void ClConnectionStarted(void);
        static void ClConnectionTerminated(int errorCode);
        static void ClConnectionStatusUpdate(int status);
        static void ClLogMessage(const char* format, ...);
        static void ClDisplayMessage(const char* message);

        static int VidDecSetup(int videoFormat, int width, int height, int redrawRate, void* context, int drFlags);
        static void VidDecCleanup(void);
        static int VidDecSubmitDecodeUnit(PDECODE_UNIT decodeUnit);

        static int AudDecInit(int audioConfiguration, POPUS_MULTISTREAM_CONFIGURATION opusConfig, void* context, int flags);
        static void AudDecCleanup(void);
        static void AudDecDecodeAndPlaySample(char* sampleData, int sampleLength);

        // Rendering (main thread)
        void DidChangeFocus(bool gotFocus);
        void DidChangeView(const pp::View& view);
        bool InitializeRenderingSurface(int width, int height);
        void ReleaseRenderingSurface();
        void DispatchGetPicture(int32_t unused);
        void PictureReady(int32_t result, PP_VideoPicture picture);
        void SkipOldestPicture();
        void PaintPicture();
        bool DrawPicture(const PP_VideoPicture& picture);
        void DrawAhead();
        void PresentPicture();
        void PictureReleased(int32_t result, PP_VideoPicture picture, uint32_t generation);
        void PaintFinished(int32_t result);
        bool CanReuseDecoder(int width, int height) const;
        void DeleteDecoder();
        void ParkDecoder(int32_t result, void* waiter);
        bool UsesVideoPlane() const { return m_UseVideoPlane; }
        void SetRenderer(const std::string& renderer, bool lowLatency);
#ifdef MOONLIGHT_DIAG
        // Feeds a recorded clip through the decoder and renderer, without a host
        void HandleReplay(int32_t callbackId, pp::VarArray args);
        void HandleDiag(int32_t callbackId, pp::VarArray args);
        void HandleTestDirect(int32_t callbackId, pp::VarArray args);
        void DelayedPaintFinished(int32_t result);
        static void* ReplayThreadFunc(void* context);
        int32_t m_DiagPaintDelayMs;
#endif
        static Shader CreateProgram(const char* vertexShader, const char* fragmentShader);
        static void CreateShader(GLuint program, GLenum type, const char* source, int size);

    private:
        static CONNECTION_LISTENER_CALLBACKS s_ClCallbacks;
        static DECODER_RENDERER_CALLBACKS s_DrCallbacks;
        static AUDIO_RENDERER_CALLBACKS s_ArCallbacks;

        const PPB_Gamepad* m_GamepadApi;

        // Stream parameters
        std::string m_Host;
        std::string m_AppVersion;
        std::string m_GfeVersion;
        std::string m_RtspUrl;
        STREAM_CONFIGURATION m_StreamConfig;
        bool m_MouseLockingFeatureEnabled;
        bool m_UseVideoPlane;
        bool m_UseCompositor;
        bool m_LowLatencyDecoding;

        // Stream lifecycle
        volatile bool m_Running;
        bool m_ConnectionThreadActive;
        bool m_InputThreadActive;
        bool m_StopInProgress;
        int m_StopErrorCode;
        bool m_HasPendingStart;
        int32_t m_PendingStartCallbackId;
        pp::VarArray m_PendingStartArgs;
        pthread_t m_ConnectionThread;
        pthread_t m_InputThread;

        // GL renderer
        pp::Graphics3D m_Graphics3D;
        pp::VideoDecoder* m_VideoDecoder;
        bool m_DecoderFailed;
        int m_SurfaceWidth, m_SurfaceHeight;
        bool m_SurfaceUsesCompositor;
        bool m_DecoderWantedLowLatency, m_DecoderIsLowLatency;
        Shader m_Texture2DShader;
        Shader m_RectangleArbShader;
        Shader m_ExternalOesShader;
        pp::Compositor m_Compositor;
        pp::CompositorLayer m_CompositorLayer;
        uint32_t m_PictureGeneration;
        std::deque<PP_VideoPicture> m_WaitingPictures;
        int m_PaintsWithBacklog;
        bool m_FrontIsDrawn;
        PP_VideoPicture m_CurrentPicture;
        bool m_IsPainting;
        pp::Rect m_PluginRect;

        // Audio
        OpusMSDecoder* m_OpusDecoder;
        pp::Audio m_AudioPlayer;

        // Mouse and keyboard
        bool m_MouseLocked;
        bool m_WaitingForAllModifiersUp;
        float m_AccumulatedTicks;
        int32_t m_MouseDeltaX, m_MouseDeltaY;
        int32_t m_MousePositionX, m_MousePositionY;

        // Samsung's player API must be driven from one thread that owns a message loop
        pp::SimpleThread* m_PlayerThread;
        pp::SimpleThread* m_HttpThreadPool[HTTP_HANDLER_THREADS];
        uint32_t m_HttpThreadPoolSequence;

        pp::CompletionCallbackFactory<MoonlightInstance> m_CallbackFactory;
};

#ifdef MOONLIGHT_DIAG
extern int g_DiagSurface;
extern int g_DiagPlayerMode;
extern int g_DiagPacketSize;
extern int g_DiagSlices;
#endif

extern MoonlightInstance* g_Instance;
