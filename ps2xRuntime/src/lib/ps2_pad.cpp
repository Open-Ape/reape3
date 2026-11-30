#include "runtime/ps2_pad.h"
#include "ps2_host_backend.h"
#include "ps2_native_gamepad.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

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
    int activeGamepadIndex()
    {
        static int active = -1;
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

    // Buttons (low 16 bits) and stick directions the script holds right now (active-high mask).
    uint32_t scriptedPadMask()
    {
        const auto &presses = scriptedPresses();
        if (presses.empty())
            return 0u;
        static const auto t0 = std::chrono::steady_clock::now();
        static std::vector<ScriptedPressState> states(presses.size());
        const double t = std::chrono::duration<double>(
                             std::chrono::steady_clock::now() - t0).count();
        uint32_t mask = 0u;
        for (size_t i = 0; i < presses.size(); ++i)
        {
            const auto &p = presses[i];
            auto &st = states[i];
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
        static uint32_t previous = 0u;
        if (mask != previous)
        {
            std::cerr << "[PAD:scripted] t=" << t << "s mask=0x" << std::hex << mask
                      << std::dec << '\n';
            previous = mask;
        }
        return mask;
    }
}

bool PSPadBackend::readState(int /*port*/, int /*slot*/, uint8_t *data, size_t size)
{
    if (!data || size < 32)
        return false;

    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;
    data[2] = 0xFF;
    data[3] = 0xFF;
    data[4] = data[5] = data[6] = data[7] = kPadStickCenter;

    uint16_t btns = 0xFFFFu;
    // Select a host device independently of the game's physical PS2 port.
    // Unset/invalid values retain the original controller-zero behavior.
    const char *backend = std::getenv("PS2X_INPUT_BACKEND");
    const bool requestXInput = backend && std::strcmp(backend, "xinput") == 0;
    const int explicitIndex = explicitGamepadIndex();
    // The explicit XInput backend keeps its fixed slot; the default backend follows the last-used pad.
    const int kGamepad = explicitIndex >= 0 ? explicitIndex : requestXInput ? 0 : activeGamepadIndex();
    PSXInputState native;
    // PS2X_HOST_CONTROLLER_OFF=1: ignore physical controllers. Unattended test runs set it, because a
    // controller is read by every running copy of the game: someone playing in another copy would otherwise
    // steer the test as well. Scripted input (PS2X_SCRIPTED_PAD) is unaffected.
    static const bool hostControllerOff = std::getenv("PS2X_HOST_CONTROLLER_OFF") != nullptr;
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
        data[4] = axis(native.rightX);
        data[5] = axis(-static_cast<int32_t>(native.rightY));
        data[6] = axis(native.leftX);
        data[7] = axis(-static_cast<int32_t>(native.leftY));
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
        data[6] = static_cast<uint8_t>(128 + lx * 127);
        data[7] = static_cast<uint8_t>(128 + ly * 127);
        data[4] = static_cast<uint8_t>(128 + rx * 127);
        data[5] = static_cast<uint8_t>(128 + ry * 127);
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

    const uint32_t scripted = scriptedPadMask();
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
    static const bool trace = [] {
        const char *value = std::getenv("PS2X_INPUT_TRACE");
        return value && *value == '1';
    }();
    static thread_local uint32_t traceCount = 0u;
    static thread_local uint32_t previous = 0xFFFFFFFFu;
    const uint32_t traceState = btns | ((useXInput ? 2u : useGamepad ? 1u : 0u) << 16u);
    if (trace && previous != traceState && traceCount < 64u)
    {
        ++traceCount;
        previous = traceState;
        std::cerr << "[PAD:host-input] source=" << (useXInput ? "xinput" : useGamepad ? "gamepad" : "keyboard")
                  << " index=" << kGamepad
                  << " activeLowButtons=0x" << std::hex << btns << std::dec << '\n';
    }
    return true;
}
