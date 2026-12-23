#pragma once

#include "ps2x/iop/card_store.h"
#include "ps2x/iop/iop_host.h"

#include <initializer_list>
#include <memory>
#include <span>
#include <string_view>

namespace ps2x::iop::detail
{
    // Writes everything that enters an IopSubsystem to a file (iop_record_format.h), so that the file alone repeats
    // the session. create() gives nothing unless PS2X_IOP_RECORD names a file; then every hook below is one test of a
    // pointer. It stands between the subsystem and its host, so it sees the host's answers without the host's help.
    class IopRecorder
    {
    public:
        static std::unique_ptr<IopRecorder> create(IopHost &host);
        ~IopRecorder();
        IopRecorder(const IopRecorder &) = delete;
        IopRecorder &operator=(const IopRecorder &) = delete;

        [[nodiscard]] IopHost &host() noexcept; // what the IOP must use in place of the real host
        [[nodiscard]] CardStore *card(unsigned slot, CardStore *store);

        void input(uint8_t kind, std::initializer_list<uint64_t> numbers, std::span<const uint8_t> bytes, bool hasBytes);
        void input(uint8_t kind, std::initializer_list<uint64_t> numbers = {}) { input(kind, numbers, {}, false); }
        void end(std::initializer_list<uint64_t> numbers = {});
        void loadModule(std::string_view path, std::span<const uint8_t> arguments);
        void endRead(bool ok, const void *data, size_t size);
        void runBegins(uint64_t eeCycles);
        // `quiet`: the call did nothing but move the clock, so it may be added to its neighbours.
        void runEnds(bool quiet, uint64_t iopCycles);

        // While true, readGuest data is going to be thrown away and is not kept.
        inline static bool probing = false;

    private:
        class Impl;
        explicit IopRecorder(std::unique_ptr<Impl> impl);
        std::unique_ptr<Impl> m_impl;
    };
}
