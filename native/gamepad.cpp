#include "moonlight.hpp"

#include <math.h>
#include <string.h>

#define AXIS_DEAD_ZONE 0.1f

// Sunshine needs a moment to create the virtual controller after an arrival event. State sent
// before that is lost, so hold it back for this many 5 ms polls.
#define ARRIVAL_SETTLE_POLLS 20

// The chord that ends the stream in other Moonlight clients opens the in-stream menu here
#define MENU_CHORD (PLAY_FLAG | BACK_FLAG | LB_FLAG | RB_FLAG)

static const int k_ButtonMapping[] = {
    A_FLAG, B_FLAG, X_FLAG, Y_FLAG,
    LB_FLAG, RB_FLAG,
    0, 0, // Triggers
    BACK_FLAG, PLAY_FLAG,
    LS_CLK_FLAG, RS_CLK_FLAG,
    UP_FLAG, DOWN_FLAG, LEFT_FLAG, RIGHT_FLAG,
    SPECIAL_FLAG
};

struct PadState {
    int buttons;
    unsigned char leftTrigger, rightTrigger;
    short leftX, leftY, rightX, rightY;

    bool operator==(const PadState& o) const {
        return buttons == o.buttons && leftTrigger == o.leftTrigger && rightTrigger == o.rightTrigger &&
               leftX == o.leftX && leftY == o.leftY && rightX == o.rightX && rightY == o.rightY;
    }
};

struct PadSample {
    bool connected;
    PadState state;
};

struct PadTracking {
    bool arrivalSent;
    int settlePolls;
    bool hasSentState;
    PadState sentState;
};

// Only touched by the input thread, and by the main thread while no input thread is running
static PadTracking s_Pads[MAX_GAMEPADS];
static unsigned short s_LastMask;
static bool s_ChordHeld;

// While the in-stream menu is open the controller drives the menu, not the game
static volatile bool s_Paused;

// Pads as seen by the page (navigator.getGamepads()). Some Tizen firmwares expose controllers to
// the page but not to Native Client, so this backs up the Pepper gamepad API.
static pthread_mutex_t s_PagePadsMutex = PTHREAD_MUTEX_INITIALIZER;
static PadSample s_PagePads[MAX_GAMEPADS];

void MoonlightInstance::SetGamepadsPaused(bool paused) {
    s_Paused = paused;
}

static unsigned char ToTrigger(float value) {
    return (unsigned char)(fminf(fmaxf(value, 0.0f), 1.0f) * 0xFF);
}

static short ToAxis(float value) {
    if (fabsf(value) < AXIS_DEAD_ZONE) {
        return 0;
    }
    return (short)(fminf(fmaxf(value, -1.0f), 1.0f) * 0x7FFF);
}

static PadState MapStandardLayout(const float* buttons, unsigned int buttonCount,
                                  const float* axes, unsigned int axisCount) {
    PadState state;
    memset(&state, 0, sizeof(state));

    for (unsigned int i = 0; i < buttonCount && i < sizeof(k_ButtonMapping) / sizeof(k_ButtonMapping[0]); i++) {
        if (i == 6) {
            state.leftTrigger = ToTrigger(buttons[i]);
        } else if (i == 7) {
            state.rightTrigger = ToTrigger(buttons[i]);
        } else if (buttons[i] > 0.5f) {
            state.buttons |= k_ButtonMapping[i];
        }
    }

    if (axisCount >= 2) {
        state.leftX = ToAxis(axes[0]);
        state.leftY = ToAxis(-axes[1]);
    }
    if (axisCount >= 4) {
        state.rightX = ToAxis(axes[2]);
        state.rightY = ToAxis(-axes[3]);
    }
    return state;
}

// params: for each pad [connected, buttonCount, buttons..., axisCount, axes...]
void MoonlightInstance::HandlePageGamepads(pp::VarArray args) {
    PadSample pads[MAX_GAMEPADS];
    memset(pads, 0, sizeof(pads));

    const uint32_t length = args.GetLength();
    uint32_t pos = 0;
    for (int p = 0; p < MAX_GAMEPADS && pos + 2 < length; p++) {
        float buttons[32] = {}, axes[16] = {};
        pads[p].connected = args.Get(pos++).AsInt() != 0;

        const uint32_t buttonCount = args.Get(pos++).AsInt();
        for (uint32_t i = 0; i < buttonCount && pos < length; i++, pos++) {
            if (i < 32) buttons[i] = (float)args.Get(pos).AsDouble();
        }

        const uint32_t axisCount = pos < length ? args.Get(pos++).AsInt() : 0;
        for (uint32_t i = 0; i < axisCount && pos < length; i++, pos++) {
            if (i < 16) axes[i] = (float)args.Get(pos).AsDouble();
        }

        if (pos > length) {
            break;
        }
        pads[p].state = MapStandardLayout(buttons, buttonCount < 32 ? buttonCount : 32,
                                          axes, axisCount < 16 ? axisCount : 16);
    }

    pthread_mutex_lock(&s_PagePadsMutex);
    memcpy(s_PagePads, pads, sizeof(pads));
    pthread_mutex_unlock(&s_PagePadsMutex);
}

void MoonlightInstance::ResetGamepads() {
    memset(s_Pads, 0, sizeof(s_Pads));
    s_LastMask = 0;
    s_ChordHeld = false;
    s_Paused = false;

    pthread_mutex_lock(&s_PagePadsMutex);
    memset(s_PagePads, 0, sizeof(s_PagePads));
    pthread_mutex_unlock(&s_PagePadsMutex);
}

bool MoonlightInstance::PollGamepads() {
    PadSample pads[MAX_GAMEPADS];
    memset(pads, 0, sizeof(pads));
    bool anyConnected = false;

    if (m_GamepadApi != NULL) {
        PP_GamepadsSampleData data;
        memset(&data, 0, sizeof(data));
        m_GamepadApi->Sample(pp_instance(), &data);

        // Note: PP_GamepadSampleData.timestamp is deliberately ignored. Older Tizen firmwares
        // leave it at 0 forever, which made upstream discard every working controller.
        for (unsigned int p = 0; p < data.length && p < MAX_GAMEPADS; p++) {
            const PP_GamepadSampleData& item = data.items[p];
            if (item.connected) {
                pads[p].connected = true;
                pads[p].state = MapStandardLayout(item.buttons, item.buttons_length < 32 ? item.buttons_length : 32,
                                                  item.axes, item.axes_length < 16 ? item.axes_length : 16);
                anyConnected = true;
            }
        }
    }

    if (!anyConnected) {
        pthread_mutex_lock(&s_PagePadsMutex);
        memcpy(pads, s_PagePads, sizeof(pads));
        pthread_mutex_unlock(&s_PagePadsMutex);
    }

    unsigned short mask = 0;
    for (int p = 0; p < MAX_GAMEPADS; p++) {
        if (pads[p].connected) {
            mask |= 1 << p;
        }
    }

    bool chordHeld = false;
    for (int p = 0; p < MAX_GAMEPADS; p++) {
        PadTracking& pad = s_Pads[p];

        if (!pads[p].connected) {
            if (s_LastMask & (1 << p)) {
                // An event whose own bit is missing from the mask unplugs the virtual controller
                LiSendMultiControllerEvent(p, mask, 0, 0, 0, 0, 0, 0, 0);
                memset(&pad, 0, sizeof(pad));
            }
            continue;
        }

        PadState& state = pads[p].state;
        chordHeld |= (state.buttons & MENU_CHORD) == MENU_CHORD;
        if (s_Paused) {
            memset(&state, 0, sizeof(state));
        }

        if (!pad.arrivalSent) {
            pad.arrivalSent = LiSendControllerArrivalEvent(p, mask, LI_CTYPE_XBOX, 0xFFFF,
                                                           LI_CCAP_ANALOG_TRIGGERS) == 0;
            pad.settlePolls = ARRIVAL_SETTLE_POLLS;
            continue;
        }
        if (pad.settlePolls > 0) {
            pad.settlePolls--;
            continue;
        }

        // Only send changes. A constant 200 Hz flood fills the control stream's queue, which
        // shows up as growing input lag followed by a disconnect.
        if (pad.hasSentState && state == pad.sentState) {
            continue;
        }

        if (LiSendMultiControllerEvent(p, mask, state.buttons, state.leftTrigger, state.rightTrigger,
                                       state.leftX, state.leftY, state.rightX, state.rightY) == 0) {
            pad.sentState = state;
            pad.hasSentState = true;
        }
    }
    s_LastMask = mask;

    if (chordHeld && !s_ChordHeld) {
        PostMessage(pp::Var("menuChord"));
    }
    s_ChordHeld = chordHeld;
    return mask != 0;
}
