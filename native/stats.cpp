#include "stats.hpp"

#include <Limelight.h>
#include <stdio.h>

namespace {

struct Counter {
    volatile uint32_t value;
    void Add(uint32_t n) { __sync_fetch_and_add(&value, n); }
    uint32_t Take() { return __sync_lock_test_and_set(&value, 0); }
};

Counter s_Received, s_Lost, s_Bytes, s_Decoded, s_DecodeMs, s_Rendered, s_Skipped;
Counter s_PaintMs, s_HostFrames, s_HostTenthsMs, s_AssemblyMs, s_AudioLost, s_AudioGaps, s_AudioSkipped;
volatile int32_t s_PlaneLagMs = -1;
volatile bool s_Enabled;
int s_LastFrameNumber;
uint64_t s_WindowStartMs;

double Average(uint32_t total, uint32_t count) {
    return count ? (double)total / count : 0.0;
}

}  // namespace

namespace stats {

void SetEnabled(bool enabled) {
    s_Enabled = enabled;
}

void Reset() {
    s_LastFrameNumber = 0;
    s_WindowStartMs = 0;
    s_PlaneLagMs = -1;
}

void OnFrameReceived(int frameNumber, uint32_t bytes, uint16_t hostLatencyTenthsMs, uint32_t assemblyMs) {
    if (s_LastFrameNumber != 0 && frameNumber > s_LastFrameNumber + 1) {
        s_Lost.Add(frameNumber - s_LastFrameNumber - 1);
    }
    s_LastFrameNumber = frameNumber;
    s_Received.Add(1);
    s_Bytes.Add(bytes);
    s_AssemblyMs.Add(assemblyMs);
    if (hostLatencyTenthsMs != 0) {
        s_HostFrames.Add(1);
        s_HostTenthsMs.Add(hostLatencyTenthsMs);
    }
}

void OnFrameDecoded(uint32_t decodeMs) {
    s_Decoded.Add(1);
    s_DecodeMs.Add(decodeMs);
}

void OnFrameRendered(uint32_t paintMs) {
    s_Rendered.Add(1);
    s_PaintMs.Add(paintMs);
}

void OnFrameSkipped() { s_Skipped.Add(1); }
void OnPlaneLag(int32_t lagMs) { s_PlaneLagMs = lagMs; }
void OnAudioLost() { s_AudioLost.Add(1); }
void OnAudioGap() { s_AudioGaps.Add(1); }
void OnAudioSkipped() { s_AudioSkipped.Add(1); }

bool MaybeFormat(uint64_t nowMs, char* buf, size_t len) {
    if (s_WindowStartMs != 0 && nowMs - s_WindowStartMs < 1000) {
        return false;
    }

    const bool firstWindow = s_WindowStartMs == 0;
    const double seconds = (nowMs - s_WindowStartMs) / 1000.0;
    s_WindowStartMs = nowMs;

    // Always drain the counters so that turning the overlay on starts with a clean window
    const uint32_t received = s_Received.Take(), lost = s_Lost.Take(), bytes = s_Bytes.Take();
    const uint32_t decoded = s_Decoded.Take(), decodeMs = s_DecodeMs.Take();
    const uint32_t rendered = s_Rendered.Take(), skipped = s_Skipped.Take();
    const uint32_t paintMs = s_PaintMs.Take();
    const uint32_t hostFrames = s_HostFrames.Take(), hostTenths = s_HostTenthsMs.Take();
    const uint32_t assemblyMs = s_AssemblyMs.Take(), audioLost = s_AudioLost.Take();
    const uint32_t audioGaps = s_AudioGaps.Take(), audioSkipped = s_AudioSkipped.Take();

    if (firstWindow || !s_Enabled) {
        return false;
    }

    uint32_t rtt = 0, rttVariance = 0;
    const bool haveRtt = LiGetEstimatedRttInfo(&rtt, &rttVariance);

    snprintf(buf, len,
             "{\"rx\":%.1f,\"lost\":%u,\"mbps\":%.1f,\"decoded\":%.1f,\"decodeMs\":%.1f,"
             "\"rendered\":%.1f,\"skipped\":%u,\"paintMs\":%.1f,\"hostMs\":%.1f,\"assemblyMs\":%.1f,"
             "\"rtt\":%d,\"rttVar\":%u,\"audioLost\":%u,\"audioGaps\":%u,\"audioSkipped\":%u,\"planeLagMs\":%d}",
             received / seconds, lost, bytes * 8 / seconds / 1000000.0,
             decoded / seconds, Average(decodeMs, decoded),
             rendered / seconds, skipped, Average(paintMs, rendered), Average(hostTenths, hostFrames) / 10.0,
             Average(assemblyMs, received), haveRtt ? (int)rtt : -1, rttVariance, audioLost, audioGaps, audioSkipped,
             (int)s_PlaneLagMs);
    return true;
}

}  // namespace stats
