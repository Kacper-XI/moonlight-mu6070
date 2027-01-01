#include "moonlight.hpp"
#include "stats.hpp"

#include "libgamestream/pairing.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

MoonlightInstance* g_Instance;

class MoonlightModule : public pp::Module {
    public:
        virtual pp::Instance* CreateInstance(PP_Instance instance) {
            return new MoonlightInstance(instance);
        }
};

MoonlightInstance::MoonlightInstance(PP_Instance instance) :
        pp::Instance(instance),
        pp::MouseLock(this),
        m_MouseLockingFeatureEnabled(false),
        m_UseVideoPlane(false),
        m_UseCompositor(false),
        m_LowLatencyDecoding(false),
        m_Running(false),
        m_ConnectionThreadActive(false),
        m_InputThreadActive(false),
        m_StopInProgress(false),
        m_StopErrorCode(0),
        m_HasPendingStart(false),
        m_PendingStartCallbackId(0),
        m_VideoDecoder(NULL),
        m_DecoderFailed(false),
        m_SurfaceWidth(0),
        m_SurfaceHeight(0),
        m_SurfaceUsesCompositor(false),
        m_DecoderWantedLowLatency(false),
        m_DecoderIsLowLatency(false),
        m_PictureGeneration(0),
        m_PaintsWithBacklog(0),
        m_FrontIsDrawn(false),
        m_IsPainting(false),
        m_OpusDecoder(NULL),
        m_MouseLocked(false),
        m_WaitingForAllModifiersUp(false),
        m_AccumulatedTicks(0),
        m_MouseDeltaX(0),
        m_MouseDeltaY(0),
        m_MousePositionX(0),
        m_MousePositionY(0),
        m_HttpThreadPoolSequence(0),
        m_CallbackFactory(this) {
#ifdef MOONLIGHT_DIAG
    m_DiagPaintDelayMs = 0;
#endif

    // This function MUST be used otherwise sockets don't work (nacl_io_init() doesn't work!)
    nacl_io_init_ppapi(pp_instance(), pp::Module::Get()->get_browser_interface());

    LiInitializeStreamConfiguration(&m_StreamConfig);

    pp::TextInputController(this).SetTextInputType(PP_TEXTINPUT_TYPE_NONE);

    m_GamepadApi = static_cast<const PPB_Gamepad*>(
        pp::Module::Get()->GetBrowserInterface(PPB_GAMEPAD_INTERFACE));

    for (int i = 0; i < HTTP_HANDLER_THREADS; i++) {
        m_HttpThreadPool[i] = new pp::SimpleThread(this);
        m_HttpThreadPool[i]->Start();
    }

    m_PlayerThread = new pp::SimpleThread(this);
    m_PlayerThread->Start();
}

MoonlightInstance::~MoonlightInstance() {
    m_PlayerThread->Join();
    delete m_PlayerThread;

    for (int i = 0; i < HTTP_HANDLER_THREADS; i++) {
        m_HttpThreadPool[i]->Join();
        delete m_HttpThreadPool[i];
    }
}

bool MoonlightInstance::Init(uint32_t argc, const char* argn[], const char* argv[]) {
    g_Instance = this;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Stream lifecycle

void MoonlightInstance::OnConnectionStarted(int32_t unused) {
    PostMessage(pp::Var("connected"));

    // Start receiving input events
    RequestInputEvents(PP_INPUTEVENT_CLASS_MOUSE | PP_INPUTEVENT_CLASS_WHEEL);

    // Filtering is suboptimal but it lets the page see keys that we don't consume. That is how
    // the TV remote keeps working while a stream is running.
    RequestFilteringInputEvents(PP_INPUTEVENT_CLASS_KEYBOARD);
}

void MoonlightInstance::OnConnectionEnded(int32_t errorCode) {
    if (m_StopInProgress) {
        // We are already being torn down on the user's request
        return;
    }

    m_StopErrorCode = errorCode;
    StopConnection();
}

void MoonlightInstance::StopConnection() {
    if (m_StopInProgress) {
        return;
    }
    m_StopInProgress = true;

    // If we are still connecting, make LiStartConnection() give up instead of waiting it out
    LiInterruptConnection();

    // Stopping needs to happen in a separate thread to avoid a potential deadlock caused by us
    // getting a callback to the main thread while inside LiStopConnection. The page is only told
    // that the stream ended once teardown has finished, so a new stream can never start while the
    // old decoder and rendering surface are still alive.
    pthread_t t;
    pthread_create(&t, NULL, MoonlightInstance::StopThreadFunc, this);
    pthread_detach(t);
}

void* MoonlightInstance::StopThreadFunc(void* context) {
    MoonlightInstance* me = (MoonlightInstance*)context;

    // We must join the connection thread first, because LiStopConnection must not be invoked
    // during LiStartConnection.
    if (me->m_ConnectionThreadActive) {
        pthread_join(me->m_ConnectionThread, NULL);
        me->m_ConnectionThreadActive = false;
    }

    // Force raise all modifier keys to avoid leaving them down after disconnecting
    for (short key = 0xA0; key <= 0xA5; key++) {
        LiSendKeyboardEvent(0x8000 | key, KEY_ACTION_UP, 0);
    }

    // The input thread is created by the connection thread, so it has to go second
    me->m_Running = false;
    if (me->m_InputThreadActive) {
        pthread_join(me->m_InputThread, NULL);
        me->m_InputThreadActive = false;
    }

    LiStopConnection();

    pp::Module::Get()->core()->CallOnMainThread(0,
        me->m_CallbackFactory.NewCallback(&MoonlightInstance::OnStopComplete));
    return NULL;
}

void MoonlightInstance::OnStopComplete(int32_t unused) {
    const int errorCode = m_StopErrorCode;
    m_StopErrorCode = 0;
    m_StopInProgress = false;

    // Stop receiving input events
    ClearInputEventRequest(PP_INPUTEVENT_CLASS_MOUSE |
                           PP_INPUTEVENT_CLASS_WHEEL |
                           PP_INPUTEVENT_CLASS_KEYBOARD);
    UnlockMouseOrJustReleaseInput();
    ResetGamepads();

    // The decoder stays for the next stream, and so does the surface it belongs to. Without a
    // decoder, we failed before it was ever set up.
    if (m_VideoDecoder == NULL) {
        ReleaseRenderingSurface();
    }

    if (m_HasPendingStart) {
        // The page has already moved on to the next stream, so don't report the end of this one
        m_HasPendingStart = false;
        HandleStartStream(m_PendingStartCallbackId, m_PendingStartArgs);
        return;
    }

    PostMessage(pp::Var("streamTerminated: " + std::to_string(errorCode)));
}

void* MoonlightInstance::InputThreadFunc(void* context) {
    MoonlightInstance* me = (MoonlightInstance*)context;
    char report[512];

    while (me->m_Running) {
        const bool active = me->PollGamepads() | me->ReportMouseMovement();

        if (stats::MaybeFormat(LiGetMillis(), report, sizeof(report))) {
            me->PostMessage(pp::Var(std::string("stats: ") + report));
        }

        // Poll at 200 Hz when a TV-attached controller or mouse is active, 40 Hz while idle
        usleep(active ? 5 * 1000 : 25 * 1000);
    }

    return NULL;
}

void* MoonlightInstance::ConnectionThreadFunc(void* context) {
    MoonlightInstance* me = (MoonlightInstance*)context;
    SERVER_INFORMATION serverInfo;

    LiInitializeServerInformation(&serverInfo);
    serverInfo.address = me->m_Host.c_str();
    serverInfo.serverInfoAppVersion = me->m_AppVersion.c_str();
    serverInfo.serverInfoGfeVersion = me->m_GfeVersion.c_str();
    serverInfo.rtspSessionUrl = me->m_RtspUrl.c_str();
    serverInfo.serverCodecModeSupport = (me->m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_MASK_H265)
        ? (SCM_H264 | SCM_HEVC) : SCM_H264;

    int err = LiStartConnection(&serverInfo, &me->m_StreamConfig,
                                &MoonlightInstance::s_ClCallbacks,
                                &MoonlightInstance::s_DrCallbacks,
                                &MoonlightInstance::s_ArCallbacks,
                                NULL, 0, NULL, 0);
    if (err != 0) {
        // The failed stage was reported separately, so end without an additional error
        pp::Module::Get()->core()->CallOnMainThread(0,
            me->m_CallbackFactory.NewCallback(&MoonlightInstance::OnConnectionEnded), 0);
        return NULL;
    }

    me->m_Running = true;
    pthread_create(&me->m_InputThread, NULL, MoonlightInstance::InputThreadFunc, me);
    me->m_InputThreadActive = true;
    return NULL;
}

static void HexStringToBytes(const std::string& str, char* output, size_t outputLength) {
    for (size_t i = 0; i + 1 < str.length() && i / 2 < outputLength; i += 2) {
        sscanf(&str[i], "%2hhx", (unsigned char*)&output[i / 2]);
    }
}

void MoonlightInstance::HandleStartStream(int32_t callbackId, pp::VarArray args) {
    // Never start over a previous stream that hasn't been fully torn down: its cleanup would
    // destroy the new rendering surface, and the TV only has one hardware decoder to hand out.
    // Park the request until teardown completes.
    if (m_StopInProgress || m_ConnectionThreadActive) {
        m_PendingStartCallbackId = callbackId;
        m_PendingStartArgs = args;
        m_HasPendingStart = true;
        StopConnection();
        return;
    }

    m_Host = args.Get(0).AsString();
    m_AppVersion = args.Get(8).AsString();
    m_GfeVersion = args.Get(9).AsString();
    m_RtspUrl = args.Get(10).AsString();
    m_MouseLockingFeatureEnabled = args.Get(7).AsString() == "1";
    SetRenderer(args.Get(11).AsString(), args.Get(12).AsString() == "1");

    LiInitializeStreamConfiguration(&m_StreamConfig);
    m_StreamConfig.width = atoi(args.Get(1).AsString().c_str());
    m_StreamConfig.height = atoi(args.Get(2).AsString().c_str());
    m_StreamConfig.fps = atoi(args.Get(3).AsString().c_str());
    m_StreamConfig.bitrate = atoi(args.Get(4).AsString().c_str()); // kilobits per second
    m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
    m_StreamConfig.streamingRemotely = STREAM_CFG_AUTO;
    // Every packet passes through several processes of the TV's browser, which takes it about 0.7 ms of
    // CPU time. An MU6070 loses 12% of an 80 Mbps burst in packets of the usual size and nothing in
    // these, although the network splits them up. Streams from outside of the local network are
    // limited to small ones by moonlight-common-c.
    m_StreamConfig.packetSize = 5568;
#ifdef MOONLIGHT_DIAG
    if (g_DiagPacketSize > 0) {
        m_StreamConfig.packetSize = g_DiagPacketSize;
    }
    if (g_DiagSlices > 0) {
        s_DrCallbacks.capabilities = CAPABILITY_SLICES_PER_FRAME(g_DiagSlices);
    } else {
        s_DrCallbacks.capabilities = CAPABILITY_SLICES_PER_FRAME(4);
    }
#endif
    // Auto uses HEVC (H.265) for 4K on Direct (required for 4K60 on MU6070) and H.264 up to 1440p
    // (lower ~34 ms buffer floor vs ~55-68 ms for HEVC). Standard GL is H.264 only.
    const std::string codec = args.GetLength() > 13 ? args.Get(13).AsString() : "auto";
    const bool wantHevc = m_UseVideoPlane &&
        (codec == "hevc" || (codec == "auto" && (m_StreamConfig.width >= 3840 || m_StreamConfig.height >= 2160)));
    m_StreamConfig.supportedVideoFormats = wantHevc ? (VIDEO_FORMAT_H265 | VIDEO_FORMAT_H264) : VIDEO_FORMAT_H264;
    // Skip per-packet audio AES-CBC on LAN unless the host explicitly requests it (SdpGenerator
    // still honors host-required encryption automatically).
    m_StreamConfig.encryptionFlags = ENCFLG_NONE;

    HexStringToBytes(args.Get(5).AsString(), m_StreamConfig.remoteInputAesKey,
                     sizeof(m_StreamConfig.remoteInputAesKey));
    int riKeyIv = htonl(atoi(args.Get(6).AsString().c_str()));
    memcpy(m_StreamConfig.remoteInputAesIv, &riKeyIv, sizeof(riKeyIv));

    stats::Reset();

    // The video plane sits below the page and needs no GL surface, but it does need the decoder
    if (m_UseVideoPlane) {
        DeleteDecoder();
    }
    if (m_UseVideoPlane || InitializeRenderingSurface(m_StreamConfig.width, m_StreamConfig.height)) {
        pthread_create(&m_ConnectionThread, NULL, MoonlightInstance::ConnectionThreadFunc, this);
        m_ConnectionThreadActive = true;
    } else {
        PostMessage(pp::Var("streamTerminated: 0"));
    }

    PostResult(callbackId, true, pp::Var());
}

void MoonlightInstance::HandleStopStream(int32_t callbackId) {
    m_HasPendingStart = false;
    StopConnection();
    PostResult(callbackId, true, pp::Var());
}

// ---------------------------------------------------------------------------------------------
// Messages from the page

void MoonlightInstance::PostResult(int32_t callbackId, bool ok, const pp::Var& value) {
    pp::VarDictionary result;
    result.Set("callbackId", pp::Var(callbackId));
    result.Set("type", pp::Var(ok ? "resolve" : "reject"));
    result.Set("ret", value);
    PostMessage(result);
}

void MoonlightInstance::HandleMessage(const pp::Var& message) {
    if (!message.is_dictionary()) {
        return;
    }

    pp::VarDictionary msg(message);
    const int32_t callbackId = msg.Get("callbackId").AsInt();
    const std::string method = msg.Get("method").AsString();
    pp::VarArray params(msg.Get("params"));
    pp::MessageLoop http = m_HttpThreadPool[m_HttpThreadPoolSequence % HTTP_HANDLER_THREADS]->message_loop();

    if (method == "sendKey") {
        HandleSendKey(params);
    } else if (method == "gamepads") {
        HandlePageGamepads(params);
    } else if (method == "pauseGamepads") {
        SetGamepadsPaused(params.Get(0).AsInt() != 0);
    } else if (method == "setStats") {
        stats::SetEnabled(params.Get(0).AsString() == "1");
        PostResult(callbackId, true, pp::Var());
    } else if (method == "startRequest") {
        HandleStartStream(callbackId, params);
#ifdef MOONLIGHT_DIAG
    } else if (method == "replay") {
        HandleReplay(callbackId, params);
    } else if (method == "diag") {
        HandleDiag(callbackId, params);
    } else if (method == "testDirect") {
        HandleTestDirect(callbackId, params);
#endif
    } else if (method == "stopRequest") {
        HandleStopStream(callbackId);
    } else if (method == "openUrl") {
        m_HttpThreadPoolSequence++;
        http.PostWork(m_CallbackFactory.NewCallback(&MoonlightInstance::NvHTTPRequest, callbackId, params));
    } else if (method == "pair") {
        m_HttpThreadPoolSequence++;
        http.PostWork(m_CallbackFactory.NewCallback(&MoonlightInstance::PairCallback, callbackId, params));
    } else if (method == "makeCert") {
        MakeCert(callbackId);
    } else if (method == "httpInit") {
        NvHTTPInit(callbackId, params);
    } else if (method == "wake") {
        HandleWake(callbackId, params);
    } else {
        PostResult(callbackId, false, pp::Var("Unknown method: " + method));
    }
}

void MoonlightInstance::PairCallback(int32_t result, int32_t callbackId, pp::VarArray args) {
    char* ppkstr = NULL;
    int err = gs_pair(atoi(args.Get(0).AsString().c_str()), args.Get(1).AsString().c_str(),
                      args.Get(2).AsString().c_str(), &ppkstr);
    if (err == 0) {
        PostResult(callbackId, true, pp::Var(ppkstr));
        free(ppkstr);
    } else {
        PostResult(callbackId, false, pp::Var(err));
    }
}

static void* WakeThreadFunc(void* context) {
    std::string* mac = (std::string*)context;
    unsigned int octets[6];
    unsigned char packet[102];

    if (sscanf(mac->c_str(), "%2x:%2x:%2x:%2x:%2x:%2x", &octets[0], &octets[1], &octets[2],
               &octets[3], &octets[4], &octets[5]) == 6) {
        memset(packet, 0xFF, 6);
        for (int i = 6; i < (int)sizeof(packet); i++) {
            packet[i] = (unsigned char)octets[i % 6];
        }

        int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s >= 0) {
            int enable = 1;
            setsockopt(s, SOL_SOCKET, SO_BROADCAST, &enable, sizeof(enable));

            // Same ports as the other Moonlight clients: plain WoL plus the GameStream ones
            const unsigned short ports[] = { 9, 7, 47998, 47999, 48000 };
            for (size_t i = 0; i < sizeof(ports) / sizeof(ports[0]); i++) {
                struct sockaddr_in addr;
                memset(&addr, 0, sizeof(addr));
                addr.sin_family = AF_INET;
                addr.sin_port = htons(ports[i]);
                addr.sin_addr.s_addr = htonl(INADDR_BROADCAST);
                sendto(s, packet, sizeof(packet), 0, (struct sockaddr*)&addr, sizeof(addr));
            }
            close(s);
        }
    }

    delete mac;
    return NULL;
}

void MoonlightInstance::HandleWake(int32_t callbackId, pp::VarArray args) {
    // Sockets block, which isn't allowed on the main thread
    pthread_t t;
    pthread_create(&t, NULL, WakeThreadFunc, new std::string(args.Get(0).AsString()));
    pthread_detach(t);
    PostResult(callbackId, true, pp::Var());
}

namespace pp {
Module* CreateModule() {
    return new MoonlightModule();
}
}  // namespace pp
