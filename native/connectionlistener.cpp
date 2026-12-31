#include "moonlight.hpp"

#include <stdarg.h>
#include <stdio.h>

void MoonlightInstance::ClStageStarting(int stage) {
    g_Instance->PostMessage(pp::Var(std::string("stage: ") + LiGetStageName(stage)));
}

void MoonlightInstance::ClStageFailed(int stage, int errorCode) {
    char message[256];
    snprintf(message, sizeof(message), "stageFailed: %d|%u|%s", errorCode,
             LiGetPortFlagsFromStage(stage), LiGetStageName(stage));
    g_Instance->PostMessage(pp::Var(message));
}

void MoonlightInstance::ClConnectionStarted(void) {
    pp::Module::Get()->core()->CallOnMainThread(0,
        g_Instance->m_CallbackFactory.NewCallback(&MoonlightInstance::OnConnectionStarted));
}

void MoonlightInstance::ClConnectionTerminated(int errorCode) {
    pp::Module::Get()->core()->CallOnMainThread(0,
        g_Instance->m_CallbackFactory.NewCallback(&MoonlightInstance::OnConnectionEnded), errorCode);
}

void MoonlightInstance::ClConnectionStatusUpdate(int status) {
    g_Instance->PostMessage(pp::Var(status == CONN_STATUS_POOR ? "network: poor" : "network: ok"));
}

void MoonlightInstance::ClDisplayMessage(const char* message) {
    g_Instance->PostMessage(pp::Var(std::string("dialog: ") + message));
}

void MoonlightInstance::ClLogMessage(const char* format, ...) {
    va_list va;
    char message[1024];

    va_start(va, format);
    vsnprintf(message, sizeof(message), format, va);
    va_end(va);

    g_Instance->PostMessage(pp::Var(std::string("log: ") + message));
}

// No rumble callback: Tizen 3.0's Chromium 47 predates the gamepad vibration API.
CONNECTION_LISTENER_CALLBACKS MoonlightInstance::s_ClCallbacks = {
    .stageStarting = MoonlightInstance::ClStageStarting,
    .stageComplete = NULL,
    .stageFailed = MoonlightInstance::ClStageFailed,
    .connectionStarted = MoonlightInstance::ClConnectionStarted,
    .connectionTerminated = MoonlightInstance::ClConnectionTerminated,
    .logMessage = MoonlightInstance::ClLogMessage,
    .rumble = NULL,
    .connectionStatusUpdate = MoonlightInstance::ClConnectionStatusUpdate,
};
