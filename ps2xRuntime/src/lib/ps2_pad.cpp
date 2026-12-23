#include "runtime/ps2_pad.h"
#include "ps2_host_backend.h"
#include "ps2_native_gamepad.h"
#include <algorithm>
#include <chrono>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <array>
#include <mutex>

namespace
{
    // PS2X_GAMEPAD_INDEX=0..3 forces one host controller; anything else means "not set".
    int explicitGamepadIndex()
    {
        const char *value = std::getenv("PS2X_GAMEPAD_INDEX");
        return value && value[0] >= '0' && value[0] <= '3' && value[1] == '\0' ? value[0] - '0' : -1;
    }

    bool gamepadHasInput(int index)
    {
        for (int button = GAMEPAD_BUTTON_LEFT_FACE_UP; button <= GAMEPAD_BUTTON_RIGHT_THUMB; ++button)
            if (IsGamepadButtonDown(index, button))
                return true;
        for (int axis = GAMEPAD_AXIS_LEFT_X; axis <= GAMEPAD_AXIS_RIGHT_Y; ++axis)
            if (std::fabs(GetGamepadAxisMovement(index, axis)) > 0.5f)
                return true;
        return false;
    }

    // Without an explicit index, follow the controller the player last used. Slot 0 is often a virtual
    // pad (keyboard gamepad emulation, Steam, DS4Windows), which would otherwise hide a real PS5/PS4 pad.
    int activeGamepadIndex(int &active)
    {
        if (active >= 0 && IsGamepadAvailable(active) && gamepadHasInput(active))
            return active;
        for (int index = 0; index < 4; ++index)
            if (IsGamepadAvailable(index) && gamepadHasInput(index))
                return active = index;
        if (active < 0 || !IsGamepadAvailable(active))
        {
            active = -1;
            for (int index = 0; index < 4 && active < 0; ++index)
                if (IsGamepadAvailable(index))
                    active = index;
        }
        return active < 0 ? 0 : active;
    }

    constexpr uint8_t kPadAnalogMarker = 0x73;
    constexpr uint8_t kPadStickCenter = 0x80;

    constexpr uint16_t PAD_LEFT = 0x0080u;
    constexpr uint16_t PAD_DOWN = 0x0040u;
    constexpr uint16_t PAD_RIGHT = 0x0020u;
    constexpr uint16_t PAD_UP = 0x0010u;
    constexpr uint16_t PAD_START = 0x0008u;
    constexpr uint16_t PAD_R3 = 0x0004u;
    constexpr uint16_t PAD_L3 = 0x0002u;
    constexpr uint16_t PAD_SELECT = 0x0001u;
    constexpr uint16_t PAD_SQUARE = 0x8000u;
    constexpr uint16_t PAD_CROSS = 0x4000u;
    constexpr uint16_t PAD_CIRCLE = 0x2000u;
    constexpr uint16_t PAD_TRIANGLE = 0x1000u;
    constexpr uint16_t PAD_R1 = 0x0800u;
    constexpr uint16_t PAD_L1 = 0x0400u;
    constexpr uint16_t PAD_R2 = 0x0200u;
    constexpr uint16_t PAD_L2 = 0x0100u;

    // Scripted input for unattended, reproducible probes.
    //
    // PS2X_SCRIPTED_PAD is a comma-separated list of
    //     button:start:hold[:period]
    // in seconds measured from the first pad poll, e.g.
    //     PS2X_SCRIPTED_PAD=cross:25:0.4:6
    // presses Cross for 0.4 s at t=25 s and every 6 s after that (period 0 or
    // omitted = once). The presses are overlaid on whichever host backend is
    // active, so a probe no longer needs a person at a controller - and the same
    // script replays identically on every run.
    //
    // A slow (Debug) guest can poll the pad only every few hundred ms, so a
    // wall-clock window alone can fall between two polls and the press is lost.
    // Every press is therefore held for at least kScriptedMinPolls polls, and a
    // button is released for as many polls before its next press begins.
    constexpr int kScriptedMinPolls = 3;

    // Scripted stick directions (full deflection) use bits above the 16 button bits:
    //     lup ldown lleft lright (left stick), rup rdown rleft rright (right stick)
    // with the same name:start:hold[:period] syntax, e.g. lup:400:3 walks forward for 3 s.
    constexpr uint32_t kScriptLeftUp = 1u << 16, kScriptLeftDown = 1u << 17, kScriptLeftLeft = 1u << 18,
                       kScriptLeftRight = 1u << 19, kScriptRightUp = 1u << 20, kScriptRightDown = 1u << 21,
                       kScriptRightLeft = 1u << 22, kScriptRightRight = 1u << 23;

    struct ScriptedPress
    {
        uint32_t mask;
        double start;
        double hold;
        double period;
    };

    struct ScriptedPressState
    {
        long occurrence = -1;
        int pressedPolls = 0;
        int releasedPolls = kScriptedMinPolls;
    };

    uint32_t scriptedButtonMask(const std::string &name)
    {
        static const struct { const char *name; uint32_t mask; } kButtons[] = {
            {"cross", PAD_CROSS}, {"circle", PAD_CIRCLE}, {"square", PAD_SQUARE},
            {"triangle", PAD_TRIANGLE}, {"start", PAD_START}, {"select", PAD_SELECT},
            {"up", PAD_UP}, {"down", PAD_DOWN}, {"left", PAD_LEFT}, {"right", PAD_RIGHT},
            {"l1", PAD_L1}, {"r1", PAD_R1}, {"l2", PAD_L2}, {"r2", PAD_R2},
            {"l3", PAD_L3}, {"r3", PAD_R3},
            {"lup", kScriptLeftUp}, {"ldown", kScriptLeftDown}, {"lleft", kScriptLeftLeft},
            {"lright", kScriptLeftRight}, {"rup", kScriptRightUp}, {"rdown", kScriptRightDown},
            {"rleft", kScriptRightLeft}, {"rright", kScriptRightRight},
        };
        for (const auto &b : kButtons)
            if (name == b.name)
                return b.mask;
        return 0u;
    }

    const std::vector<ScriptedPress> &scriptedPresses()
    {
        static const std::vector<ScriptedPress> presses = [] {
            std::vector<ScriptedPress> out;
            const char *spec = std::getenv("PS2X_SCRIPTED_PAD");
            if (spec == nullptr)
                return out;
            std::stringstream all(spec);
            std::string entry;
            while (std::getline(all, entry, ','))
            {
                std::stringstream fields(entry);
                std::string name, start, hold, period;
                std::getline(fields, name, ':');
                std::getline(fields, start, ':');
                std::getline(fields, hold, ':');
                std::getline(fields, period, ':');
                const uint32_t mask = scriptedButtonMask(name);
                if (mask == 0u || start.empty() || hold.empty())
                {
                    std::cerr << "[PAD:scripted] ignoring malformed entry '" << entry << "'\n";
                    continue;
                }
                out.push_back({mask, std::atof(start.c_str()), std::atof(hold.c_str()),
                               period.empty() ? 0.0 : std::atof(period.c_str())});
                std::cerr << "[PAD:scripted] " << name << " at " << out.back().start
                          << "s hold " << out.back().hold << "s period "
                          << out.back().period << "s\n";
            }
            return out;
        }();
        return presses;
    }

    struct ScriptState
    {
        std::chrono::steady_clock::time_point start{};
        std::vector<ScriptedPressState> states;
        uint32_t previous = 0;
    };

    uint32_t scriptedPadMask(ScriptState &script, uint64_t vblanks)
    {
        const auto &presses = scriptedPresses();
        if (presses.empty())
            return 0u;
        if (script.states.empty())
        {
            script.start = std::chrono::steady_clock::now();
            script.states.resize(presses.size());
        }
        static const bool vblankClock = [] {
            const char *value = std::getenv("PS2X_SCRIPTED_PAD_CLOCK");
            return value != nullptr && std::strcmp(value, "vblank") == 0;
        }();
        const double t = vblankClock ? static_cast<double>(vblanks) / 60.0
                                     : std::chrono::duration<double>(std::chrono::steady_clock::now() - script.start).count();
        uint32_t mask = 0u;
        for (size_t i = 0; i < presses.size(); ++i)
        {
            const auto &p = presses[i];
            auto &st = script.states[i];
            bool active = false;
            if (t >= p.start)
            {
                const long k = p.period > 0.0
                                   ? static_cast<long>((t - p.start) / p.period)
                                   : 0;
                // A new occurrence starts only after the release has been seen.
                if (k != st.occurrence && st.releasedPolls >= kScriptedMinPolls)
                {
                    st.occurrence = k;
                    st.pressedPolls = 0;
                }
                const double into = t - p.start - double(st.occurrence) * p.period;
                active = st.pressedPolls < kScriptedMinPolls || into < p.hold;
            }
            if (active)
            {
                ++st.pressedPolls;
                st.releasedPolls = 0;
                mask |= p.mask;
            }
            else
            {
                ++st.releasedPolls;
            }
        }
        if (mask != script.previous)
        {
            std::cerr << "[PAD:scripted] t=" << t << "s mask=0x" << std::hex << mask
                      << std::dec << '\n';
            script.previous = mask;
        }
        return mask;
    }

    // PS2X_INPUT_RECORD=<file> writes every guest pad change with its field number.
    // PS2X_INPUT_REPLAY=<file> feeds such a file back, in place of any host input.
    // PS2X_INPUT_REPLAY_CARD_WAITS=1: the file was made when calls for a memory card took the game no time. The recording
    // stands still in the fields in which such a call runs. With PS2X_INPUT_RECORD the result is written as a new recording.
    // Line format: "<field> <six hex bytes: two button bytes, then RX RY LX LY>" or "M <field>" for a marked moment.
    // One sample is used for a whole field, so a replay does not depend on how often the guest polls.
    struct InputLog
    {
        struct Entry
        {
            uint64_t field;
            std::array<uint8_t, 6> bytes;
        };
        static constexpr std::array<uint8_t, 6> kNeutral{0xFF, 0xFF, kPadStickCenter, kPadStickCenter,
                                                         kPadStickCenter, kPadStickCenter};
        std::ofstream out;
        std::vector<Entry> entries;
        size_t cursor = 0;
        bool replaying = false;
        bool cardWaits = false;
        uint64_t waited = 0; // fields in which the recording stood still
        uint64_t field = UINT64_MAX;
        uint64_t marksWritten = 0;
        std::array<uint8_t, 6> held = kNeutral;

        void open()
        {
            if (const char *path = std::getenv("PS2X_INPUT_REPLAY"); path && *path)
            {
                std::ifstream in(path);
                std::string line;
                bool ok = in.good();
                while (ok && std::getline(in, line))
                {
                    if (line.empty() || line[0] == '#' || line[0] == 'M')
                        continue;
                    unsigned long long at = 0;
                    std::array<unsigned, 6> v{};
                    ok = std::sscanf(line.c_str(), "%llu %2x%2x%2x%2x%2x%2x", &at, &v[0], &v[1], &v[2], &v[3], &v[4],
                                     &v[5]) == 7 &&
                         (entries.empty() || entries.back().field < at);
                    Entry entry{at, {}};
                    for (size_t i = 0; i < v.size(); ++i)
                        entry.bytes[i] = static_cast<uint8_t>(v[i]);
                    if (ok)
                        entries.push_back(entry);
                }
                replaying = true;
                const char *waits = std::getenv("PS2X_INPUT_REPLAY_CARD_WAITS");
                cardWaits = waits && *waits == '1';
                if (!ok)
                    entries.clear();
                std::cerr << "[PAD:replay] " << (ok ? "entries=" : "unreadable recording, entries=") << entries.size() << '\n';
            }
            if (const char *path = std::getenv("PS2X_INPUT_RECORD"); path && *path)
            {
                out.open(path, std::ios::trunc);
                out << "# reape3 input 1" << std::endl;
                std::cerr << "[PAD:record] " << (out ? "started" : "cannot write the recording") << '\n';
            }
        }

        void apply(uint8_t *pad, uint64_t now, uint64_t marks)
        {
            if (!replaying && !out.is_open())
                return;
            if (now != field)
            {
                std::array<uint8_t, 6> next = kNeutral;
                if (replaying)
                {
                    while (cursor < entries.size() && entries[cursor].field + waited <= now)
                        ++cursor;
                    if (cursor != 0)
                        next = entries[cursor - 1].bytes;
                }
                else
                    std::copy(pad, pad + next.size(), next.begin());
                if (out.is_open() && (next != held || field == UINT64_MAX))
                {
                    char line[48];
                    std::snprintf(line, sizeof(line), "%llu %02x%02x%02x%02x%02x%02x",
                                  static_cast<unsigned long long>(now), next[0], next[1], next[2], next[3], next[4], next[5]);
                    out << line << std::endl;
                }
                held = next;
                field = now;
            }
            if (out.is_open() && marks != marksWritten)
            {
                marksWritten = marks;
                out << "M " << now << std::endl;
                std::cerr << "[PAD:mark] field=" << now << '\n';
            }
            std::copy(held.begin(), held.end(), pad);
        }
    };
}

#if defined(PS2X_PAD_PORT2)
namespace
{
    // PS2X_PAD_PORT2 (off in the normal build) connects a controller to the second PS2 port.
    // Host input for it:
    //   - a second gamepad: PS2X_GAMEPAD2_INDEX=0..3, else the first connected one that port 1 does not use
    //   - the keyboard: F5 Select, F6 Start, I/J/K/L d-pad, N Cross, M Circle, U Square, O Triangle,
    //     7 L1, 8 R1, 9 L2, 0 R2
    // Recording and replay use the port 1 file name plus ".p2", in the same format. A replay without
    // that file leaves port 2 untouched (nothing pressed).
    struct Port2Sample
    {
        uint16_t buttons = 0xFFFFu;
        std::array<uint8_t, 4> axes{kPadStickCenter, kPadStickCenter, kPadStickCenter, kPadStickCenter};
    };

    int port2GamepadIndex(int port1Index)
    {
        const char *value = std::getenv("PS2X_GAMEPAD2_INDEX");
        if (value && value[0] >= '0' && value[0] <= '3' && value[1] == '\0')
            return value[0] - '0';
        for (int index = 0; index < 4; ++index)
            if (index != port1Index && IsGamepadAvailable(index))
                return index;
        return -1;
    }

    // port1Index: the gamepad port 1 reads, or -1 if it reads none.
    Port2Sample pollPort2Host(int port1Index)
    {
        Port2Sample sample;
        if (std::getenv("PS2X_HOST_CONTROLLER_OFF") == nullptr)
        {
            const int pad = port2GamepadIndex(port1Index);
            if (pad >= 0 && IsGamepadAvailable(pad))
            {
                constexpr struct { int host; uint16_t guest; } mapping[] = {
                    {GAMEPAD_BUTTON_LEFT_FACE_UP, PAD_UP}, {GAMEPAD_BUTTON_LEFT_FACE_DOWN, PAD_DOWN},
                    {GAMEPAD_BUTTON_LEFT_FACE_LEFT, PAD_LEFT}, {GAMEPAD_BUTTON_LEFT_FACE_RIGHT, PAD_RIGHT},
                    {GAMEPAD_BUTTON_RIGHT_FACE_DOWN, PAD_CROSS}, {GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, PAD_CIRCLE},
                    {GAMEPAD_BUTTON_RIGHT_FACE_LEFT, PAD_SQUARE}, {GAMEPAD_BUTTON_RIGHT_FACE_UP, PAD_TRIANGLE},
                    {GAMEPAD_BUTTON_LEFT_TRIGGER_1, PAD_L1}, {GAMEPAD_BUTTON_RIGHT_TRIGGER_1, PAD_R1},
                    {GAMEPAD_BUTTON_LEFT_TRIGGER_2, PAD_L2}, {GAMEPAD_BUTTON_RIGHT_TRIGGER_2, PAD_R2},
                    {GAMEPAD_BUTTON_MIDDLE_RIGHT, PAD_START}, {GAMEPAD_BUTTON_MIDDLE_LEFT, PAD_SELECT},
                    {GAMEPAD_BUTTON_LEFT_THUMB, PAD_L3}, {GAMEPAD_BUTTON_RIGHT_THUMB, PAD_R3},
                };
                for (const auto &button : mapping)
                    if (IsGamepadButtonDown(pad, button.host))
                        sample.buttons &= static_cast<uint16_t>(~button.guest);
                const auto axis = [pad](int id) {
                    return static_cast<uint8_t>(128 + GetGamepadAxisMovement(pad, id) * 127);
                };
                sample.axes = {axis(GAMEPAD_AXIS_RIGHT_X), axis(GAMEPAD_AXIS_RIGHT_Y),
                               axis(GAMEPAD_AXIS_LEFT_X), axis(GAMEPAD_AXIS_LEFT_Y)};
            }
        }
        constexpr struct { int key; uint16_t guest; } keys[] = {
            {KEY_F5, PAD_SELECT}, {KEY_F6, PAD_START},
            {KEY_I, PAD_UP}, {KEY_K, PAD_DOWN}, {KEY_J, PAD_LEFT}, {KEY_L, PAD_RIGHT},
            {KEY_N, PAD_CROSS}, {KEY_M, PAD_CIRCLE}, {KEY_U, PAD_SQUARE}, {KEY_O, PAD_TRIANGLE},
            {KEY_SEVEN, PAD_L1}, {KEY_EIGHT, PAD_R1}, {KEY_NINE, PAD_L2}, {KEY_ZERO, PAD_R2},
        };
        for (const auto &key : keys)
            if (IsKeyDown(key.key))
                sample.buttons &= static_cast<uint16_t>(~key.guest);
        return sample;
    }

    // InputLog::open for port 2: the same environment variables, file name plus ".p2".
    void openPort2Log(InputLog &log)
    {
        if (const char *path = std::getenv("PS2X_INPUT_REPLAY"); path && *path)
        {
            log.replaying = true;
            std::ifstream in(std::string(path) + ".p2");
            std::string line;
            while (std::getline(in, line))
            {
                unsigned long long at = 0;
                std::array<unsigned, 6> v{};
                if (line.empty() || line[0] == '#' || line[0] == 'M' ||
                    std::sscanf(line.c_str(), "%llu %2x%2x%2x%2x%2x%2x", &at, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 7 ||
                    (!log.entries.empty() && log.entries.back().field >= at))
                    continue;
                InputLog::Entry entry{at, {}};
                for (size_t i = 0; i < v.size(); ++i)
                    entry.bytes[i] = static_cast<uint8_t>(v[i]);
                log.entries.push_back(entry);
            }
            std::cerr << "[PAD:replay] port 2 entries=" << log.entries.size() << '\n';
        }
        if (const char *path = std::getenv("PS2X_INPUT_RECORD"); path && *path)
        {
            log.out.open(std::string(path) + ".p2", std::ios::trunc);
            log.out << "# reape3 input 1" << std::endl;
        }
    }
}
#endif

struct PSPadBackend::State
{
    struct Sample
    {
        uint16_t buttons = 0xFFFFu;
        std::array<uint8_t, 4> axes{kPadStickCenter, kPadStickCenter, kPadStickCenter, kPadStickCenter};
        bool useXInput = false;
        bool useGamepad = false;
        int index = 0;
    };
#if defined(PS2X_PAD_PORT2)
    Port2Sample sample2; // guarded by mutex
    InputLog log2;       // same thread as log
#endif
    std::mutex mutex;
    Sample sample;
    int active = -1; // window thread only
    ScriptState script; // EE thread only
    InputLog log;       // EE thread only, after startSession
    bool markHeld = false; // window thread only
    std::atomic<uint64_t> marks{0};
};

PSPadBackend::PSPadBackend() : m_state(std::make_unique<State>()) {}
PSPadBackend::~PSPadBackend()
{
    if (m_state && m_state->log.cardWaits)
        std::cerr << "[PAD:replay] fields in which the recording stood still: " << m_state->log.waited << '\n';
}

void PSPadBackend::holdReplayField()
{
    if (m_state->log.cardWaits)
        ++m_state->log.waited;
}

void PSPadBackend::startSession()
{
    m_state->script = {};
    m_state->log = {};
    m_state->log.open();
    m_state->marks = 0;
    m_state->active = -1;
#if defined(PS2X_PAD_PORT2)
    m_state->log2 = {};
    openPort2Log(m_state->log2);
#endif
    pollHost();
}

void PSPadBackend::pollHost()
{
    State::Sample next{};
    auto &axes = next.axes;
    uint16_t btns = 0xFFFFu;
    // Select a host device independently of the game's physical PS2 port.
    // Unset/invalid values retain the original controller-zero behavior.
    const char *backend = std::getenv("PS2X_INPUT_BACKEND");
    const bool requestXInput = backend && std::strcmp(backend, "xinput") == 0;
    const int explicitIndex = explicitGamepadIndex();
    // The explicit XInput backend keeps its fixed slot; the default backend follows the last-used pad.
    const bool hostControllerOff = std::getenv("PS2X_HOST_CONTROLLER_OFF") != nullptr;
    const int kGamepad = explicitIndex >= 0 ? explicitIndex :
                         (requestXInput || hostControllerOff) ? 0 : activeGamepadIndex(m_state->active);
    PSXInputState native;
    const bool useXInput = !hostControllerOff && requestXInput && ps2ReadXInputState(kGamepad, native);
    const bool useGamepad = !hostControllerOff && !requestXInput && IsGamepadAvailable(kGamepad);
    auto clearBit = [&btns](uint16_t mask)
    { btns &= ~mask; };

    if (useXInput)
    {
        // XInput slots are not GLFW joystick indices. This explicit candidate
        // option reads the selected Windows slot without remapping any device.
        constexpr struct { uint16_t host; uint16_t guest; } mapping[] = {
            {0x0001u, PAD_UP}, {0x0002u, PAD_DOWN}, {0x0004u, PAD_LEFT}, {0x0008u, PAD_RIGHT},
            {0x0010u, PAD_START}, {0x0020u, PAD_SELECT}, {0x0040u, PAD_L3}, {0x0080u, PAD_R3},
            {0x0100u, PAD_L1}, {0x0200u, PAD_R1}, {0x1000u, PAD_CROSS}, {0x2000u, PAD_CIRCLE},
            {0x4000u, PAD_SQUARE}, {0x8000u, PAD_TRIANGLE},
        };
        for (const auto &button : mapping)
            if ((native.buttons & button.host) != 0u)
                clearBit(button.guest);
        if (native.leftTrigger > 30u) clearBit(PAD_L2);
        if (native.rightTrigger > 30u) clearBit(PAD_R2);
        const auto axis = [](int32_t value) {
            return static_cast<uint8_t>(std::clamp((value + 32768) >> 8, 0, 255));
        };
        axes[0] = axis(native.rightX);
        axes[1] = axis(-static_cast<int32_t>(native.rightY));
        axes[2] = axis(native.leftX);
        axes[3] = axis(-static_cast<int32_t>(native.leftY));
    }
    else if (useGamepad)
    {
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_UP))
            clearBit(PAD_UP);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_DOWN))
            clearBit(PAD_DOWN);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_LEFT))
            clearBit(PAD_LEFT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_RIGHT))
            clearBit(PAD_RIGHT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_DOWN))
            clearBit(PAD_CROSS);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT))
            clearBit(PAD_CIRCLE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_LEFT))
            clearBit(PAD_SQUARE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_UP))
            clearBit(PAD_TRIANGLE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_1))
            clearBit(PAD_L1);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_1))
            clearBit(PAD_R1);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_2))
            clearBit(PAD_L2);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_2))
            clearBit(PAD_R2);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_MIDDLE_RIGHT))
            clearBit(PAD_START);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_MIDDLE_LEFT))
            clearBit(PAD_SELECT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_THUMB))
            clearBit(PAD_L3);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_THUMB))
            clearBit(PAD_R3);

        float lx = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_X);
        float ly = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_Y);
        float rx = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_X);
        float ry = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_Y);
        axes[2] = static_cast<uint8_t>(128 + lx * 127);
        axes[3] = static_cast<uint8_t>(128 + ly * 127);
        axes[0] = static_cast<uint8_t>(128 + rx * 127);
        axes[1] = static_cast<uint8_t>(128 + ry * 127);
    }
    // The keyboard always works alongside a controller (a virtual pad is often connected permanently).
    // Only the explicit XInput backend bypasses it, as before.
    if (!useXInput)
    {
        if (IsKeyDown(KEY_UP) || IsKeyDown(KEY_W))
            clearBit(PAD_UP);
        if (IsKeyDown(KEY_DOWN) || IsKeyDown(KEY_S))
            clearBit(PAD_DOWN);
        if (IsKeyDown(KEY_LEFT) || IsKeyDown(KEY_A))
            clearBit(PAD_LEFT);
        if (IsKeyDown(KEY_RIGHT) || IsKeyDown(KEY_D))
            clearBit(PAD_RIGHT);
        if (IsKeyDown(KEY_X) || IsKeyDown(KEY_SPACE))
            clearBit(PAD_CROSS);
        if (IsKeyDown(KEY_C) || IsKeyDown(KEY_ESCAPE))
            clearBit(PAD_CIRCLE);
        if (IsKeyDown(KEY_Z) || IsKeyDown(KEY_KP_0))
            clearBit(PAD_SQUARE);
        if (IsKeyDown(KEY_V) || IsKeyDown(KEY_KP_1))
            clearBit(PAD_TRIANGLE);
        if (IsKeyDown(KEY_Q))
            clearBit(PAD_L1);
        if (IsKeyDown(KEY_E))
            clearBit(PAD_R1);
        if (IsKeyDown(KEY_LEFT_SHIFT))
            clearBit(PAD_L2);
        if (IsKeyDown(KEY_RIGHT_SHIFT))
            clearBit(PAD_R2);
        if (IsKeyDown(KEY_ENTER))
            clearBit(PAD_START);
        if (IsKeyDown(KEY_TAB))
            clearBit(PAD_SELECT);
    }

    // F9 marks a moment in the input recording. It never reaches the guest.
    if (m_state->log.out.is_open())
    {
        const bool mark = IsKeyDown(KEY_F9);
        if (mark && !m_state->markHeld)
            m_state->marks.fetch_add(1, std::memory_order_relaxed);
        m_state->markHeld = mark;
    }

    next.buttons = btns;
    next.useXInput = useXInput;
    next.useGamepad = useGamepad;
    next.index = kGamepad;
#if defined(PS2X_PAD_PORT2)
    const Port2Sample second = pollPort2Host(useGamepad ? kGamepad : -1);
#endif
    std::lock_guard lock(m_state->mutex);
    m_state->sample = next;
#if defined(PS2X_PAD_PORT2)
    m_state->sample2 = second;
#endif
}

#if defined(PS2X_PAD_PORT2)
bool PSPadBackend::readState(int port, int /*slot*/, uint8_t *data, size_t size, uint64_t vblanks)
{
    if (!data || size < 32)
        return false;
    if (port == 1)
    {
        Port2Sample second;
        {
            std::lock_guard lock(m_state->mutex);
            second = m_state->sample2;
        }
        std::memset(data, 0, 32);
        data[0] = 0x01;
        data[1] = kPadAnalogMarker;
        data[2] = static_cast<uint8_t>(second.buttons & 0xFF);
        data[3] = static_cast<uint8_t>(second.buttons >> 8);
        std::copy(second.axes.begin(), second.axes.end(), data + 4);
        m_state->log2.apply(data + 2, vblanks, 0);
        return true;
    }
#else
bool PSPadBackend::readState(int /*port*/, int /*slot*/, uint8_t *data, size_t size, uint64_t vblanks)
{
    if (!data || size < 32)
        return false;
#endif
    State::Sample sample;
    {
        std::lock_guard lock(m_state->mutex);
        sample = m_state->sample;
    }
    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;
    std::copy(sample.axes.begin(), sample.axes.end(), data + 4);
    uint16_t btns = sample.buttons;
    const uint32_t scripted = scriptedPadMask(m_state->script, vblanks);
    btns &= static_cast<uint16_t>(~scripted);
    // Scripted stick directions override the host sticks (PS2: 0x00 = up / left, 0xFF = down / right).
    if ((scripted & kScriptLeftUp) != 0u) data[7] = 0x00u;
    if ((scripted & kScriptLeftDown) != 0u) data[7] = 0xFFu;
    if ((scripted & kScriptLeftLeft) != 0u) data[6] = 0x00u;
    if ((scripted & kScriptLeftRight) != 0u) data[6] = 0xFFu;
    if ((scripted & kScriptRightUp) != 0u) data[5] = 0x00u;
    if ((scripted & kScriptRightDown) != 0u) data[5] = 0xFFu;
    if ((scripted & kScriptRightLeft) != 0u) data[4] = 0x00u;
    if ((scripted & kScriptRightRight) != 0u) data[4] = 0xFFu;

    data[2] = static_cast<uint8_t>(btns & 0xFF);
    data[3] = static_cast<uint8_t>(btns >> 8);
    m_state->log.apply(data + 2, vblanks, m_state->marks.load(std::memory_order_relaxed));
    btns = static_cast<uint16_t>(data[2] | (data[3] << 8));
    static const bool trace = [] {
        const char *value = std::getenv("PS2X_INPUT_TRACE");
        return value && *value == '1';
    }();
    static thread_local uint32_t traceCount = 0u;
    static thread_local uint32_t previous = 0xFFFFFFFFu;
    const uint32_t traceState = btns | ((sample.useXInput ? 2u : sample.useGamepad ? 1u : 0u) << 16u);
    if (trace && previous != traceState && traceCount < 64u)
    {
        ++traceCount;
        previous = traceState;
        std::cerr << "[PAD:host-input] source=" << (sample.useXInput ? "xinput" : sample.useGamepad ? "gamepad" : "keyboard")
                  << " index=" << sample.index
                  << " activeLowButtons=0x" << std::hex << btns << std::dec << '\n';
    }
    return true;
}
