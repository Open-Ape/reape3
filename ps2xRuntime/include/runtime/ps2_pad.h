#ifndef PS2_PAD_H
#define PS2_PAD_H

#include <cstddef>
#include <cstdint>
#include <memory>

class PSPadBackend
{
public:
    PSPadBackend();
    ~PSPadBackend();

    // The window thread starts a session before launching the EE and publishes
    // host state after each event poll. Guest reads never call window APIs.
    void startSession();
    void holdReplayField();
    void pollHost();
    bool readState(int port, int slot, uint8_t *data, size_t size, uint64_t vblanks = 0);

private:
    struct State;
    std::unique_ptr<State> m_state;
};

#endif
