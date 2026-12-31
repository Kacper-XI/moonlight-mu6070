#pragma once

#include <stddef.h>
#include <stdint.h>

// Counters behind the on-screen statistics overlay. Each counter is only ever written by one
// thread and read-and-cleared once a second by the input thread, so relaxed atomics are enough.
namespace stats {

void SetEnabled(bool enabled);
void Reset();

void OnFrameReceived(int frameNumber, uint32_t bytes, uint16_t hostLatencyTenthsMs, uint32_t assemblyMs);
void OnFrameDecoded(uint32_t decodeMs);
void OnFrameRendered(uint32_t paintMs);
void OnFrameSkipped();
void OnPlaneLag(int32_t lagMs);  // Player buffer lag in Direct (video plane) mode
void OnAudioLost();     // Never arrived
void OnAudioGap();      // Arrived too late, so there was silence
void OnAudioSkipped();  // Piled up, so some of it was left out

// Fills buf with a JSON object once per second while the overlay is enabled.
bool MaybeFormat(uint64_t nowMs, char* buf, size_t len);

}  // namespace stats
