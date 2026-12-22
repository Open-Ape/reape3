#include "runtime/ps2_pad.h"
#include "ps2_native_gamepad.h"
#include "raylib.h"
#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <utility>
#include <thread>

namespace {
std::array<bool,4> available{};
std::array<int,4> button{};
bool keyboardCross=false;
int reads=-1;
std::array<bool,4> nativeAvailable{};
std::array<PSXInputState,4> nativeState{};
unsigned nativeCalls=0,raylibCalls=0,keyboardCalls=0;
int nativeReads=-1;
bool nativeOutOfRange=false;
void selectDevice(const char *value) {
#ifdef _WIN32
    _putenv_s("PS2X_GAMEPAD_INDEX",value);
#else
    if(*value) setenv("PS2X_GAMEPAD_INDEX",value,1);
    else unsetenv("PS2X_GAMEPAD_INDEX");
#endif
}
void setOption(const char *name, const std::string &value) {
#ifdef _WIN32
    _putenv_s(name,value.c_str());
#else
    if(!value.empty()) setenv(name,value.c_str(),1);
    else unsetenv(name);
#endif
}
void selectBackend(const char *value) {
#ifdef _WIN32
    _putenv_s("PS2X_INPUT_BACKEND",value);
#else
    if(*value) setenv("PS2X_INPUT_BACKEND",value,1);
    else unsetenv("PS2X_INPUT_BACKEND");
#endif
}
}
extern "C" bool IsGamepadAvailable(int index) {
    ++raylibCalls;
    return index>=0 && index<4 && available[index];
}
extern "C" bool IsGamepadButtonDown(int index,int value) {
    ++raylibCalls;
    reads=index;return button[index]==value;
}
extern "C" float GetGamepadAxisMovement(int index,int) {++raylibCalls;reads=index;return 0.0f;}
extern "C" bool IsKeyDown(int key) {++keyboardCalls;return keyboardCross && key==KEY_X;}
bool ps2ReadXInputState(unsigned int index,PSXInputState &state) noexcept {
    ++nativeCalls;
    if(index>=nativeState.size()) {
        nativeOutOfRange=true;nativeReads=-2;return false;
    }
    nativeReads=static_cast<int>(index);
    // Deliberately supply poisoned/stale state even on failure: callers must honor the success flag.
    state=nativeState[index];
    return nativeAvailable[index];
}

int main() {
#ifdef _WIN32
    _putenv_s("PS2X_SCRIPTED_PAD", "cross:1:0.1");
    _putenv_s("PS2X_SCRIPTED_PAD_CLOCK", "vblank");
    _putenv_s("PS2X_HOST_CONTROLLER_OFF", "");
#else
    setenv("PS2X_SCRIPTED_PAD", "cross:1:0.1", 1);
    setenv("PS2X_SCRIPTED_PAD_CLOCK", "vblank", 1);
    unsetenv("PS2X_HOST_CONTROLLER_OFF");
#endif
    PSPadBackend backend;
    bool ok=true;unsigned checks=0;
    auto check=[&](bool value,const char *message){++checks;if(!value){ok=false;std::cerr<<message<<'\n';}};
    selectBackend("");
    available.fill(true);button.fill(GAMEPAD_BUTTON_UNKNOWN);
    uint8_t initial[32]{};
    check(backend.readState(0,0,initial,sizeof(initial)) && initial[3]==0xFF && initial[7]==128,
          "guest should start with a neutral snapshot");
    check(!raylibCalls && !nativeCalls && !keyboardCalls, "guest read called a window API");
    auto sample = [&](int port, int slot, uint8_t *out, size_t size) {
        backend.pollHost();
        return backend.readState(port, slot, out, size);
    };
    // A phantom neutral device in slot zero must not mask an explicitly selected pad.
    for(int index=0;index<4;++index) {
        selectDevice(std::to_string(index).c_str());
        for(auto pair: {std::pair{GAMEPAD_BUTTON_RIGHT_FACE_DOWN,0x4000u},
                       std::pair{GAMEPAD_BUTTON_RIGHT_FACE_RIGHT,0x2000u},
                       std::pair{GAMEPAD_BUTTON_MIDDLE_RIGHT,0x0008u}}) {
            button.fill(GAMEPAD_BUTTON_UNKNOWN);button[index]=pair.first;
            std::array<uint8_t,34> bytes;bytes.fill(0xA5);
            reads=-1;
            check(sample(0,0,bytes.data()+1,32),"selected pad read");
            const unsigned wire=bytes[3]|(unsigned(bytes[4])<<8);
            check(wire==(0xFFFFu&~pair.second),"selected pad button mapping");
            check(reads==index,"wrong controller queried");
            check(bytes.front()==0xA5 && bytes.back()==0xA5,"output guard");
            check(bytes[5]==128 && bytes[6]==128 && bytes[7]==128 && bytes[8]==128,"centered sticks");
        }
    }
    for(const char *invalid: {"","-1","4","1x","99"," 1"}) {
        selectDevice(invalid);button.fill(GAMEPAD_BUTTON_UNKNOWN);
        button[0]=GAMEPAD_BUTTON_RIGHT_FACE_DOWN;uint8_t bytes[32]{};reads=-1;
        check(sample(0,0,bytes,sizeof(bytes)),"default read");
        check(reads==0 && bytes[3]==0xBF,"invalid/unset index preserves controller zero");
    }
    selectDevice("1");available[1]=false;keyboardCross=true;uint8_t bytes[32]{};
    check(sample(0,0,bytes,sizeof(bytes)) && bytes[3]==0xBF,"absent selected pad keyboard fallback");
    std::memset(bytes,0xA5,sizeof(bytes));
    check(!backend.readState(0,0,bytes,31),"short buffer rejected");
    for(auto b:bytes)check(b==0xA5,"short buffer untouched");
    check(!backend.readState(0,0,nullptr,32),"null buffer rejected");
    selectDevice("");

    // Unset index: follow the pad that has input, not slot 0 (slot 0 is often a virtual pad).
    keyboardCross=false;available.fill(true);
    button.fill(GAMEPAD_BUTTON_UNKNOWN);button[2]=GAMEPAD_BUTTON_RIGHT_FACE_RIGHT;
    {uint8_t active[32]{};reads=-1;
     check(sample(0,0,active,sizeof(active)) && active[3]==0xDF && reads==2,"unset index follows the pad with input");
     button.fill(GAMEPAD_BUTTON_UNKNOWN);reads=-1;
     check(sample(0,0,active,sizeof(active)) && active[3]==0xFF && reads==2,"the last-used pad stays selected while idle");
     available[2]=false;reads=-1;
     check(sample(0,0,active,sizeof(active)) && reads==0,"an unplugged active pad falls back to the first available");}
    available.fill(true);button.fill(GAMEPAD_BUTTON_UNKNOWN);

    // The original 107 checks above stay intact; all additional input queries use the fake APIs.
    auto resetAccess=[&] {
        nativeCalls=raylibCalls=keyboardCalls=0;
        reads=nativeReads=-1;nativeOutOfRange=false;
    };
    auto guardedRead=[&](std::array<uint8_t,34> &output) {
        output.fill(0xA5);resetAccess();
        check(sample(0,0,output.data()+1,32),"guarded backend read");
        check(output.front()==0xA5 && output.back()==0xA5,"native/backend output guards");
        check(output[1]==0x01 && output[2]==0x73,"native/backend pad header");
        bool reservedZero=true;
        for(size_t i=9;i<33;++i)reservedZero &= output[i]==0u;
        check(reservedZero,"native/backend reserved output bytes");
        return unsigned(output[3])|(unsigned(output[4])<<8);
    };
    auto checkNativeAccess=[&](int index) {
        check(nativeCalls==1u && nativeReads==index && !nativeOutOfRange,"native selected slot queried exactly once");
        check(raylibCalls==0u && keyboardCalls==0u,"connected native pad must bypass Raylib and keyboard");
    };
    auto centered=[&](const std::array<uint8_t,34> &output) {
        return output[5]==128u && output[6]==128u && output[7]==128u && output[8]==128u;
    };
    constexpr std::pair<uint16_t,uint16_t> nativeButtons[] = {
        {0x0001u,0x0010u}, // D-pad up
        {0x0002u,0x0040u}, // down
        {0x0004u,0x0080u}, // left
        {0x0008u,0x0020u}, // right
        {0x0010u,0x0008u}, // start
        {0x0020u,0x0001u}, // back/select
        {0x0040u,0x0002u}, // left stick
        {0x0080u,0x0004u}, // right stick
        {0x0100u,0x0400u}, // left shoulder
        {0x0200u,0x0800u}, // right shoulder
        {0x1000u,0x4000u}, // A/cross
        {0x2000u,0x2000u}, // B/circle
        {0x4000u,0x8000u}, // X/square
        {0x8000u,0x1000u}, // Y/triangle
    };
    struct AxisCase {int16_t raw;uint8_t x,y;};
    constexpr AxisCase axes[] = {
        {-32768,0,255},{-32767,0,255},{-257,126,129},{-256,127,129},
        {-1,127,128},{0,128,128},{1,128,127},{255,128,127},
        {256,129,127},{32766,255,0},{32767,255,0},
    };
    struct TriggerCase {uint8_t left,right;uint16_t pressed;};
    constexpr TriggerCase triggers[] = {
        {0,0,0u},{29,29,0u},{30,30,0u},{31,0,0x0100u},{0,31,0x0200u},
        {30,31,0x0200u},{31,30,0x0100u},{31,31,0x0300u},{255,255,0x0300u},
    };
    selectBackend("xinput");
    nativeAvailable.fill(true);available.fill(true);
    button.fill(GAMEPAD_BUTTON_RIGHT_FACE_RIGHT);keyboardCross=true;
    std::array<uint8_t,34> output{};
    for(int index=0;index<4;++index) {
        selectDevice(std::to_string(index).c_str());
        for(auto pair:nativeButtons) {
            // Every other native slot and Raylib disagree with the selected state.
            nativeState.fill(PSXInputState{});
            for(auto &state:nativeState)state.buttons=0xFFFFu;
            nativeState[index]=PSXInputState{};nativeState[index].buttons=pair.first;
            check(guardedRead(output)==(0xFFFFu&~unsigned(pair.second)),"native digital button mapping");
            checkNativeAccess(index);
            check(centered(output),"native button-only sticks centered");
        }
        nativeState[index]=PSXInputState{};
        check(guardedRead(output)==0xFFFFu && centered(output),"native neutral state ignores keyboard and phantom slots");
        checkNativeAccess(index);
        nativeState[index].buttons=0x0C00u;
        check(guardedRead(output)==0xFFFFu,"unmapped native button bits ignored");
        checkNativeAccess(index);
        nativeState[index].buttons=0xFFFFu;
        nativeState[index].leftTrigger=nativeState[index].rightTrigger=255u;
        check(guardedRead(output)==0u,"all sixteen PS2 buttons can be pressed together");
        checkNativeAccess(index);

        for(const auto &test:triggers) {
            nativeState[index]=PSXInputState{};
            nativeState[index].leftTrigger=test.left;nativeState[index].rightTrigger=test.right;
            check(guardedRead(output)==(0xFFFFu&~unsigned(test.pressed)),"native trigger strict greater-than-30 boundary");
            checkNativeAccess(index);
            check(centered(output),"native triggers do not alter sticks");
        }
        // Independently deflect each wire axis: right X/Y first, then left X/Y.
        for(int axis=0;axis<4;++axis)for(const auto &test:axes) {
            nativeState[index]=PSXInputState{};
            if(axis==0)nativeState[index].rightX=test.raw;
            if(axis==1)nativeState[index].rightY=test.raw;
            if(axis==2)nativeState[index].leftX=test.raw;
            if(axis==3)nativeState[index].leftY=test.raw;
            std::array<uint8_t,4> expected={128,128,128,128};
            expected[axis]=(axis==1 || axis==3)?test.y:test.x;
            check(guardedRead(output)==0xFFFFu,"native axes do not press buttons");
            checkNativeAccess(index);
            check(output[5]==expected[0] && output[6]==expected[1] &&
                  output[7]==expected[2] && output[8]==expected[3],"native axis quantization, order, or 32-bit Y inversion");
        }
    }
    for(const char *invalid:{"","-1","4","1x","99"," 1","01","+1","0x1"}) {
        selectDevice(invalid);nativeState.fill(PSXInputState{});
        nativeState[0].buttons=0x1000u;
        check(guardedRead(output)==0xBFFFu,"native invalid/unset index preserves Windows slot zero");
        checkNativeAccess(0);
    }
    for(int index=0;index<4;++index)for(bool pressed:{false,true}) {
        selectDevice(std::to_string(index).c_str());
        nativeAvailable.fill(true);nativeAvailable[index]=false;
        nativeState.fill(PSXInputState{});
        for(auto &state:nativeState) {
            state.buttons=0xFFFFu;state.leftTrigger=state.rightTrigger=255u;
            state.leftX=-32768;state.rightY=-32768;
        }
        keyboardCross=pressed;
        check(guardedRead(output)==(pressed?0xBFFFu:0xFFFFu),"explicit absent native slot uses keyboard, not Raylib or another native slot");
        check(nativeCalls==1u && nativeReads==index && !nativeOutOfRange && raylibCalls==0u && keyboardCalls>0u,
              "absent native provider access/fallback routing");
        check(centered(output),"absent native state cannot leak stale axes");
    }
    nativeAvailable.fill(true);nativeState.fill(PSXInputState{});
    for(auto &state:nativeState)state.buttons=0x1000u;
    for(const char *mode:{"","raylib","XINPUT","XInput","xinput "," xinput","xinputx","auto"}) {
        selectBackend(mode);selectDevice("2");keyboardCross=true;
        for(bool connected:{false,true}) {
            available[2]=connected;
            // Keyboard input is merged with a connected Raylib pad (circle from the pad, cross from the keyboard).
            check(guardedRead(output)==(connected?0x9FFFu:0xBFFFu),"unset/unrecognized backend merges Raylib pad and keyboard");
            check(nativeCalls==0u && nativeReads==-1 && !nativeOutOfRange && raylibCalls>0u &&
                  (connected?(reads==2 && keyboardCalls>0u):(reads==-1 && keyboardCalls>0u)),
                  "non-exact backend opt-in must not call native API");
            check(centered(output),"legacy backend centered sticks preserved");
        }
    }
    for(const char *mode:{"","xinput","XINPUT"}) {
        selectBackend(mode);selectDevice("1");
        for(size_t size:{size_t(0),size_t(1),size_t(7),size_t(31)}) {
            output.fill(0xA5);resetAccess();
            check(!backend.readState(0,0,output.data()+1,size),"invalid short native/legacy buffer rejected");
            bool untouched=true;for(auto value:output)untouched &= value==0xA5;
            check(untouched,"short native/legacy buffer and guards untouched");
            check(nativeCalls==0u && raylibCalls==0u && keyboardCalls==0u,"short buffer must not access any input API");
        }
        for(size_t size:{size_t(0),size_t(31),size_t(32),size_t(64)}) {
            resetAccess();
            check(!backend.readState(0,0,nullptr,size),"null native/legacy buffer rejected");
            check(nativeCalls==0u && raylibCalls==0u && keyboardCalls==0u,"null buffer must not access any input API");
        }
    }
    selectBackend("xinput");selectDevice("3");nativeState[3]=PSXInputState{};
    std::array<uint8_t,42> oversized;oversized.fill(0xA5);resetAccess();
    check(sample(0,0,oversized.data()+1,40),"oversized native buffer accepted");
    bool oversizedGuards=oversized.front()==0xA5;
    for(size_t i=33;i<oversized.size();++i)oversizedGuards &= oversized[i]==0xA5;
    check(oversizedGuards,"native backend writes only the 32-byte state in oversized buffer");
    checkNativeAccess(3);
    selectBackend("");selectDevice("");
    button.fill(GAMEPAD_BUTTON_UNKNOWN);
    keyboardCross = false;
    button[1] = GAMEPAD_BUTTON_RIGHT_FACE_RIGHT;
    backend.startSession();
    available[1] = false;
    resetAccess();
    std::thread guest([&] {
        check(backend.readState(0,0,bytes,sizeof(bytes)) && bytes[3]==0xDF, "guest lost last published sample");
        for (unsigned i = 0; i < 16; ++i)
            backend.readState(0,0,bytes,sizeof(bytes),120);
        check(bytes[3]==0xDF, "script should have released");
    });
    guest.join();
    check(!nativeCalls && !raylibCalls && !keyboardCalls, "EE must never query physical input");
    check(sample(0,0,bytes,sizeof(bytes)) && bytes[3]==0xFF, "disconnect published on next poll");
#ifdef _WIN32
    _putenv_s("PS2X_HOST_CONTROLLER_OFF", "1");
#else
    setenv("PS2X_HOST_CONTROLLER_OFF", "1", 1);
#endif
    available[1] = true;
    resetAccess();
    backend.startSession();
    check(backend.readState(0,0,bytes,sizeof(bytes),120) && bytes[3]==0xBF, "new session restarts scripted polls");
    PSPadBackend fresh;
    fresh.startSession();
    check(fresh.readState(0,0,bytes,sizeof(bytes),0) && bytes[3]==0xFF, "fresh clock starts at zero");
    check(!nativeCalls && !raylibCalls, "controller-off must bypass the active pad scan");

    // Record a session, then replay it without any host or scripted input.
    const auto recording=std::filesystem::temp_directory_path()/"reape3-pad-recording-test.txt";
    const auto copy=std::filesystem::temp_directory_path()/"reape3-pad-recording-copy.txt";
    const auto read=[](const std::filesystem::path &path) {
        std::ifstream in(path);
        return std::string(std::istreambuf_iterator<char>(in),{});
    };
    setOption("PS2X_INPUT_RECORD",recording.string());
    const auto cross=[&](PSPadBackend &pad,uint64_t field) {
        uint8_t state[32]{};
        return pad.readState(0,0,state,sizeof(state),field) && state[3]==0xBF && state[6]==128;
    };
    {
        keyboardCross=false;
        PSPadBackend recorder;recorder.startSession();
        check(!cross(recorder,10),"recording starts neutral");
        keyboardCross=true;recorder.pollHost();
        check(!cross(recorder,10),"one sample serves the whole field");
        check(cross(recorder,11) && cross(recorder,12),"recorded press reaches the guest");
        keyboardCross=false;recorder.pollHost();
        check(!cross(recorder,20),"recorded release reaches the guest");
    }
    check(read(recording)=="# reape3 input 1\n10 ffff80808080\n11 ffbf80808080\n20 ffff80808080\n","recording text");
    setOption("PS2X_INPUT_REPLAY",recording.string());
    setOption("PS2X_INPUT_RECORD",copy.string());
    {
        keyboardCross=true; // Host input must not leak into a replay.
        PSPadBackend replay;replay.startSession();
        check(!cross(replay,10) && cross(replay,11) && cross(replay,19) && !cross(replay,20),"replay follows the field clock");
        keyboardCross=false;
    }
    check(read(copy)==read(recording),"recording a replay gives the same recording");
    std::ofstream(recording) << "10 broken\n";
    setOption("PS2X_INPUT_RECORD","");
    {
        PSPadBackend replay;replay.startSession();
        check(!cross(replay,11),"a damaged recording stays neutral");
    }
    setOption("PS2X_INPUT_REPLAY","");
    std::filesystem::remove(recording);std::filesystem::remove(copy);

    std::cout<<checks<<" controller backend checks "<<(ok?"passed":"FAILED")<<'\n';
    return ok?0:1;
}
