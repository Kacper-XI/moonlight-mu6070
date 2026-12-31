#pragma once

#include <math.h>
#include <stdint.h>
#include <string.h>

// Holds decoded sound until it is played. Sound doesn't arrive evenly: now and then nothing comes
// for 50 ms and then everything at once. Pictures take about 80 ms from their arrival to the screen,
// so the sound can wait for a while too without falling behind them.
//
// One thread writes and one thread reads. All corrections happen on the reading side.
class SoundBuffer {
    public:
        static const int CHANNELS = 2;
        static const int RATE = 48000;
        static const int TARGET = RATE * 60 / 1000;    // What we try to keep in store
        static const int LIMIT = RATE * 120 / 1000;    // More than this is thrown away at once
        static const int TOLERANCE = RATE * 8 / 1000;  // Deviation from the target that doesn't matter
        static const int FADE = RATE * 2 / 1000;

        enum Event { NOTHING, RAN_DRY, SKIPPED };

        SoundBuffer() { Reset(); }

        // Not while the other thread is active
        void Reset() {
            m_Write = m_Read = 0;
            m_Fraction = 0;
            m_Average = TARGET;
            m_Filling = true;
            m_FadeIn = FADE;
            m_Last[0] = m_Last[1] = 0;
        }

        // Returns false if there is no room, which only happens when nobody reads
        bool Write(const short* samples, int frames) {
            if (Stored() + frames > SIZE - 8) {
                return false;
            }
            const uint32_t write = m_Write;
            for (int i = 0; i < frames; i++) {
                short* to = &m_Samples[((write + i) % SIZE) * CHANNELS];
                to[0] = samples[i * CHANNELS];
                to[1] = samples[i * CHANNELS + 1];
            }
            // Publish the samples before their index
            __sync_synchronize();
            m_Write = write + frames;
            return true;
        }

        int Stored() const { return (int)(m_Write - m_Read); }

        Event Read(short* output, int frames) {
            int stored = Stored();
            __sync_synchronize();
            Event event = NOTHING;

            if (m_Filling) {
                if (stored < TARGET) {
                    memset(output, 0, frames * CHANNELS * sizeof(short));
                    return NOTHING;
                }
                m_Filling = false;
                m_FadeIn = 0;
                m_Average = stored;
            }

            if (stored > LIMIT) {
                // Too far behind to catch up unnoticed
                m_Read += stored - TARGET;
                m_FadeIn = 0;
                stored = TARGET;
                m_Average = stored;
                event = SKIPPED;
            }

            // The clocks of the PC and the TV differ a little, and pauses leave a surplus or a
            // shortage behind. Playing up to 0.5% faster or slower evens that out inaudibly.
            m_Average += (stored - m_Average) * frames / (float)RATE;
            const float excess = m_Average - TARGET;
            float step = 1.0f;
            if (fabsf(excess) > TOLERANCE) {
                step += fmaxf(-0.005f, fminf(0.005f, excess / TARGET * 0.01f));
            }

            uint32_t read = m_Read;
            if (frames > 0 && step == 1.0f && m_Fraction == 0.0f && m_FadeIn >= FADE &&
                (int)(m_Write - read) >= frames + 3) {
                const int start = (int)((read + 1) % SIZE);
                const int samples = frames * CHANNELS;
                const int first = (SIZE - start) * CHANNELS;
                if (first >= samples) {
                    memcpy(output, &m_Samples[start * CHANNELS], samples * sizeof(short));
                } else {
                    memcpy(output, &m_Samples[start * CHANNELS], first * sizeof(short));
                    memcpy(output + first, m_Samples, (samples - first) * sizeof(short));
                }
                m_Last[0] = output[(frames - 1) * CHANNELS];
                m_Last[1] = output[(frames - 1) * CHANNELS + 1];
                read += frames;
            } else {
                for (int i = 0; i < frames; i++) {
                    if ((int)(m_Write - read) < 4) {
                        // Nothing left. Let the last sample fade away instead of cutting it off.
                        for (int n = 0; i < frames; i++, n++) {
                            const float gain = n < FADE ? 1.0f - (float)n / FADE : 0.0f;
                            output[i * CHANNELS] = (short)(m_Last[0] * gain);
                            output[i * CHANNELS + 1] = (short)(m_Last[1] * gain);
                        }
                        m_Filling = true;
                        event = RAN_DRY;
                        break;
                    }
                    float gain = 1.0f;
                    if (m_FadeIn < FADE) {
                        gain = (float)m_FadeIn++ / FADE;
                    }
                    for (int c = 0; c < CHANNELS; c++) {
                        const float a = At(read, c), b = At(read + 1, c), d = At(read + 2, c), e = At(read + 3, c);
                        // Cubic interpolation between b and d
                        const float t = m_Fraction;
                        const float value = b + 0.5f * t * (d - a + t * (2 * a - 5 * b + 4 * d - e + t * (3 * (b - d) + e - a)));
                        const float out = fmaxf(-32768.0f, fminf(32767.0f, value * gain));
                        output[i * CHANNELS + c] = (short)out;
                        m_Last[c] = out;
                    }
                    m_Fraction += step;
                    const int whole = (int)m_Fraction;
                    m_Fraction -= whole;
                    read += whole;
                }
            }
            // The samples were copied before their room is given back
            __sync_synchronize();
            m_Read = read;
            return event;
        }

    private:
        static const int SIZE = 16384;  // 340 ms, a power of two so that the indexes may wrap around

        float At(uint32_t index, int channel) const { return m_Samples[(index % SIZE) * CHANNELS + channel]; }

        short m_Samples[SIZE * CHANNELS];
        volatile uint32_t m_Write, m_Read;
        float m_Fraction, m_Average, m_Last[CHANNELS];
        bool m_Filling;
        int m_FadeIn;
};
