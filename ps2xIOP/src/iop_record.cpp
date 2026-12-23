#include "iop_record.h"

#include "emulator/iop_emulator_const.h"
#include "iop_external.h"
#include "iop_record_format.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace ps2x::iop::detail
{
    namespace
    {
        using namespace record;

        std::span<const uint8_t> view(const void *data, size_t size)
        {
            return {static_cast<const uint8_t *>(data), data ? size : 0u};
        }

        std::span<const uint8_t> view(std::string_view text)
        {
            return view(text.data(), text.size());
        }

        // Collects one record, then appends it whole: a second thread that asks something cannot tear it.
        class File
        {
        public:
            explicit File(std::FILE *file) : m_file(file)
            {
                std::setvbuf(m_file, nullptr, _IOFBF, 1u << 20u);
                raw(kMagic, sizeof(kMagic));
            }
            ~File() { std::fclose(m_file); }
            File(const File &) = delete;
            File &operator=(const File &) = delete;

            void byte(uint8_t value) { raw(&value, 1); }

            void number(uint64_t value)
            {
                std::array<uint8_t, 10> out;
                size_t count = 0;
                do
                {
                    out[count++] = static_cast<uint8_t>((value & 0x7Fu) | (value > 0x7Fu ? 0x80u : 0u));
                    value >>= 7u;
                } while (value != 0u);
                raw(out.data(), count);
            }

            void hash(uint64_t value) { raw(&value, sizeof(value)); }

            void bytes(std::span<const uint8_t> data)
            {
                number(data.size());
                while (!data.empty())
                {
                    const auto chunk = data.first(std::min(kChunk, data.size()));
                    data = data.subspan(chunk.size());
                    if (chunk.size() == kChunk)
                    {
                        // Two independent hashes: a mix-up of two different chunks is not a practical risk.
                        const uint64_t key = content_hash(chunk.data(), chunk.size());
                        const uint64_t check = content_hash(chunk.data() + 8, chunk.size() - 8);
                        const auto known = m_chunks.find(key);
                        if (known != m_chunks.end() && known->second.check == check)
                        {
                            number(known->second.index);
                            continue;
                        }
                        ++m_chunkCount;
                        m_chunks.try_emplace(key, Chunk{check, m_chunkCount});
                    }
                    number(0);
                    raw(chunk.data(), chunk.size());
                }
            }

            void flush() { std::fflush(m_file); }
            [[nodiscard]] bool failed() const { return m_failed; }

        private:
            struct Chunk
            {
                uint64_t check;
                uint64_t index;
            };

            void raw(const void *data, size_t size)
            {
                if (!m_failed && std::fwrite(data, 1, size, m_file) != size)
                    m_failed = true;
            }

            std::FILE *m_file;
            bool m_failed = false;
            uint64_t m_chunkCount = 0;
            std::unordered_map<uint64_t, Chunk> m_chunks;
        };
    }

    class IopRecorder::Impl final : public IopHost, public ExternalValues
    {
    public:
        Impl(IopHost &real, std::FILE *file) : m_real(real), m_file(file)
        {
            std::vector<std::array<std::string_view, 2>> settings;
            for (const char *name : kSettings)
                if (const char *value = std::getenv(name))
                    settings.push_back({name, value});
            m_file.number(settings.size());
            for (const auto &[name, value] : settings)
            {
                m_file.bytes(view(name));
                m_file.bytes(view(value));
            }
            ExternalValues::active = this;
        }

        ~Impl()
        {
            if (ExternalValues::active == this)
                ExternalValues::active = nullptr;
            const std::scoped_lock lock(m_mutex);
            settleRun();
        }

        template <typename Body>
        void write(uint8_t kind, Body body)
        {
            const std::scoped_lock lock(m_mutex);
            settleRun();
            m_file.byte(kind);
            body(m_file);
            checkFile();
        }

        void numbers(uint8_t kind, std::initializer_list<uint64_t> values)
        {
            write(kind, [&](File &file) {
                for (const uint64_t value : values)
                    file.number(value);
            });
        }

        // The clock calls are far more frequent than everything else together. While they do nothing but add, they are
        // kept back and written as one sum when something else comes.
        void runBegins(uint64_t eeCycles)
        {
            const std::scoped_lock lock(m_mutex);
            m_running = true;
            m_current = eeCycles;
        }

        void runEnds(bool quiet, uint64_t iopCycles)
        {
            {
                const std::scoped_lock lock(m_mutex);
                if (m_running && quiet)
                {
                    m_quiet += m_current;
                    m_running = false;
                }
                else if (m_running)
                {
                    settleRun(); // it ran, but asked nothing: its start record is all there is
                }
                else
                {
                    m_file.byte(InputEnd);
                }
            }
            if (iopCycles - m_lastMark < kIopClockHz && iopCycles >= m_lastMark)
                return;
            m_lastMark = iopCycles;
            write(Marker, [&](File &file) {
                file.number(iopCycles);
                file.flush();
            });
        }

        // ExternalValues
        void exchange(const char *name, bool &ok, void *data, size_t size) noexcept override
        {
            write(External, [&](File &file) {
                file.bytes(view(std::string_view(name)));
                file.number(ok);
                file.bytes(view(data, size));
            });
        }

        // IopHost: ask the real host, note what was asked and what it said.
        bool readGuest(uint32_t address, void *destination, size_t size) const override
        {
            const bool probe = IopRecorder::probing;
            self().numbers(probe ? ProbeGuest : ReadGuest, {address, size});
            const bool ok = m_real.readGuest(address, destination, size);
            return probe ? answer(ok) : answerBytes(ok, destination, size);
        }

        bool writeGuest(uint32_t address, const void *source, size_t size) override
        {
            hashed(WriteGuest, {address, size}, source, size);
            return answer(m_real.writeGuest(address, source, size));
        }

        bool zeroGuest(uint32_t address, size_t size) override
        {
            numbers(ZeroGuest, {address, size});
            return answer(m_real.zeroGuest(address, size));
        }

        bool normalizeGuestAddress(uint32_t address, uint32_t &normalized) const override
        {
            self().numbers(NormalizeGuest, {address});
            const bool ok = m_real.normalizeGuestAddress(address, normalized);
            self().numbers(HostEnd, {ok, normalized});
            return ok;
        }

        bool readIopMemory(uint32_t address, void *destination, size_t size) const override
        {
            self().numbers(ReadIop, {address, size});
            return answerBytes(m_real.readIopMemory(address, destination, size), destination, size);
        }

        bool writeIopMemory(uint32_t address, const void *source, size_t size) override
        {
            hashed(WriteIop, {address, size}, source, size);
            return answer(m_real.writeIopMemory(address, source, size));
        }

        bool zeroIopMemory(uint32_t address, size_t size) override
        {
            numbers(ZeroIop, {address, size});
            return answer(m_real.zeroIopMemory(address, size));
        }

        bool normalizeIopAddress(uint32_t address, uint32_t &normalized) const override
        {
            self().numbers(NormalizeIop, {address});
            const bool ok = m_real.normalizeIopAddress(address, normalized);
            self().numbers(HostEnd, {ok, normalized});
            return ok;
        }

        uint32_t allocateIopHandle(IopHandleKind kind) override
        {
            numbers(AllocateHandle, {static_cast<uint32_t>(kind)});
            return answer(m_real.allocateIopHandle(kind));
        }

        uint32_t allocateGuest(uint32_t size, uint32_t alignment) override
        {
            numbers(AllocateGuest, {size, alignment});
            return answer(m_real.allocateGuest(size, alignment));
        }

        void freeGuest(uint32_t address) override
        {
            numbers(FreeGuest, {address});
            m_real.freeGuest(address);
            numbers(HostEnd, {});
        }

        void audioCommand(uint32_t sid, uint32_t function, GuestBuffer send, GuestBuffer receive) override
        {
            numbers(AudioCommand, {sid, function, send.address, send.size, receive.address, receive.size});
            m_real.audioCommand(sid, function, send, receive);
            numbers(HostEnd, {});
        }

        std::string hostPath(HostPathKind kind) const override
        {
            self().numbers(HostPath, {static_cast<uint32_t>(kind)});
            return answerText(m_real.hostPath(kind));
        }

        std::optional<bool> readDiscSectors(uint32_t first, uint32_t count, void *destination, size_t size) override
        {
            numbers(ReadSectors, {first, count, size});
            const auto result = m_real.readDiscSectors(first, count, destination, size);
            write(HostEnd, [&](File &file) {
                file.number(!result ? 0u : *result ? 2u : 1u);
                if (result && *result)
                    file.bytes(view(destination, size));
            });
            return result;
        }

        std::string translateGuestPath(std::string_view path) const override
        {
            self().text(TranslatePath, path);
            return answerText(m_real.translateGuestPath(path));
        }

        uint64_t openHostFile(std::string_view path) override
        {
            text(OpenFile, path);
            return answer(m_real.openHostFile(path));
        }

        bool hostFileSize(uint64_t handle, uint64_t &size) const override
        {
            self().numbers(FileSize, {handle});
            const bool ok = m_real.hostFileSize(handle, size);
            self().numbers(HostEnd, {ok, size});
            return ok;
        }

        bool readHostFile(uint64_t handle, uint64_t offset, void *destination, size_t size, size_t &bytesRead) override
        {
            numbers(ReadFile, {handle, offset, size});
            const bool ok = m_real.readHostFile(handle, offset, destination, size, bytesRead);
            write(HostEnd, [&](File &file) {
                file.number(ok);
                file.bytes(view(destination, std::min(bytesRead, size)));
            });
            return ok;
        }

        void closeHostFile(uint64_t handle) override
        {
            numbers(CloseFile, {handle});
            m_real.closeHostFile(handle);
            numbers(HostEnd, {});
        }

        int32_t memoryCard(const MemoryCardRequest &request) override
        {
            const auto &a = request.arguments;
            numbers(MemoryCard, {static_cast<uint32_t>(request.operation), a[0], a[1], a[2], a[3], a[4]});
            const int32_t result = m_real.memoryCard(request);
            numbers(HostEnd, {static_cast<uint32_t>(result)});
            return result;
        }

        bool readPad(uint32_t port, PadInputState &state) override
        {
            numbers(ReadPad, {port});
            const bool ok = m_real.readPad(port, state);
            write(HostEnd, [&](File &file) {
                for (const uint64_t value : {uint64_t{ok}, uint64_t{state.connected}, uint64_t{state.buttons},
                                             uint64_t{state.rightX}, uint64_t{state.rightY}, uint64_t{state.leftX},
                                             uint64_t{state.leftY}})
                    file.number(value);
                for (const uint8_t pressure : state.pressure)
                    file.number(pressure);
            });
            return ok;
        }

        void padVibration(uint32_t port, uint8_t small, uint8_t large) override
        {
            numbers(PadVibration, {port, small, large});
            m_real.padVibration(port, small, large);
            numbers(HostEnd, {});
        }

        bool hasGuestFunction(uint32_t address) const override
        {
            self().numbers(HasFunction, {address});
            return answer(m_real.hasGuestFunction(address));
        }

        bool invokeGuestFunction(uint64_t callToken, uint32_t address, uint32_t a0, uint32_t a1, uint32_t a2,
                                 uint32_t a3, uint32_t *resultAddress) override
        {
            // The token names a call of the running program and means nothing in a replay.
            numbers(InvokeFunction, {address, a0, a1, a2, a3, resultAddress != nullptr});
            const bool ok = m_real.invokeGuestFunction(callToken, address, a0, a1, a2, a3, resultAddress);
            numbers(HostEnd, {ok, resultAddress ? *resultAddress : 0u});
            return ok;
        }

        bool sendSifCommand(uint32_t commandId, const void *packet, size_t packetSize) override
        {
            write(SendCommand, [&](File &file) {
                file.number(commandId);
                file.bytes(view(packet, packetSize));
            });
            return answer(m_real.sendSifCommand(commandId, packet, packetSize));
        }

        void log(LogLevel level, std::string_view message) override { m_real.log(level, message); }

        void text(uint8_t kind, std::string_view value)
        {
            write(kind, [&](File &file) { file.bytes(view(value)); });
        }

        void hashed(uint8_t kind, std::initializer_list<uint64_t> values, const void *data, size_t size)
        {
            write(kind, [&](File &file) {
                for (const uint64_t value : values)
                    file.number(value);
                file.hash(data ? content_hash(data, size) : 0u);
            });
        }

    private:
        // The question methods of IopHost are const; writing them down is not a change anybody can see.
        [[nodiscard]] Impl &self() const { return const_cast<Impl &>(*this); }

        template <typename Value>
        Value answer(Value value) const
        {
            self().numbers(HostEnd, {static_cast<uint64_t>(value)});
            return value;
        }

        std::string answerText(std::string value) const
        {
            self().text(HostEnd, value);
            return value;
        }

        bool answerBytes(bool ok, const void *data, size_t size) const
        {
            self().write(HostEnd, [&](File &file) {
                file.number(ok);
                if (ok)
                    file.bytes(view(data, size));
            });
            return ok;
        }

        void settleRun()
        {
            if (m_quiet != 0u)
            {
                m_file.byte(RunQuiet);
                m_file.number(m_quiet);
                m_quiet = 0u;
            }
            if (m_running)
            {
                m_running = false;
                m_file.byte(Run);
                m_file.number(m_current);
            }
        }

        void checkFile()
        {
            if (!m_file.failed() || m_reported)
                return;
            m_reported = true;
            m_real.log(LogLevel::Error, "[IOP:record] writing failed; the recording ends here");
        }

        IopHost &m_real;
        std::mutex m_mutex;
        File m_file;
        bool m_running = false; // between runBegins and the first record written after it
        uint64_t m_current = 0u;
        uint64_t m_quiet = 0u;
        uint64_t m_lastMark = 0u;
        bool m_reported = false;

    public:
        // Notes what is read from a memory card image and passes the call on.
        struct Card final : CardStore
        {
            Impl *owner = nullptr;
            CardStore *real = nullptr;
            unsigned slot = 0;

            Error programPage(nand::PageIndex page, std::span<const uint8_t, nand::pageSize> after) noexcept override
            {
                owner->hashed(CardProgram, {slot, page.offset()}, after.data(), after.size());
                return owner->answer(real->programPage(page, after));
            }
            Error eraseBlock(nand::BlockIndex block) noexcept override
            {
                owner->numbers(CardErase, {slot, block.offset()});
                return owner->answer(real->eraseBlock(block));
            }
            Error readPage(nand::PageIndex page, std::span<uint8_t, nand::pageSize> out) noexcept override
            {
                owner->numbers(CardRead, {slot, page.offset()});
                const Error error = real->readPage(page, out);
                owner->write(HostEnd, [&](File &file) {
                    file.number(static_cast<uint32_t>(error));
                    file.bytes(out);
                });
                return error;
            }
        };
        std::array<Card, 2> cards;
    };

    IopRecorder::IopRecorder(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}
    IopRecorder::~IopRecorder() = default;

    std::unique_ptr<IopRecorder> IopRecorder::create(IopHost &host)
    {
        const char *name = std::getenv("PS2X_IOP_RECORD");
        if (!name || !*name)
            return nullptr;
        // One file holds one IOP. A program that makes a second one gets a second file.
        static std::atomic<unsigned> instances{0};
        std::string path = name;
        if (const unsigned earlier = instances++)
            path += '.' + std::to_string(earlier + 1u);
        std::FILE *file = std::fopen(path.c_str(), "wb");
        if (!file)
        {
            host.log(LogLevel::Error, "[IOP:record] cannot create '" + path + "'; nothing is recorded");
            return nullptr;
        }
        host.log(LogLevel::Info, "[IOP:record] recording to '" + path + "'");
        return std::unique_ptr<IopRecorder>(new IopRecorder(std::make_unique<Impl>(host, file)));
    }

    IopHost &IopRecorder::host() noexcept
    {
        return *m_impl;
    }

    CardStore *IopRecorder::card(unsigned slot, CardStore *store)
    {
        if (!store || slot >= m_impl->cards.size())
            return store;
        Impl::Card &card = m_impl->cards[slot];
        card.owner = m_impl.get();
        card.real = store;
        card.slot = slot;
        return &card;
    }

    void IopRecorder::input(uint8_t kind, std::initializer_list<uint64_t> numbers, std::span<const uint8_t> bytes,
                            bool hasBytes)
    {
        m_impl->write(kind, [&](File &file) {
            for (const uint64_t value : numbers)
                file.number(value);
            if (hasBytes)
                file.bytes(bytes);
        });
    }

    void IopRecorder::end(std::initializer_list<uint64_t> numbers)
    {
        m_impl->numbers(InputEnd, numbers);
    }

    void IopRecorder::loadModule(std::string_view path, std::span<const uint8_t> arguments)
    {
        m_impl->write(LoadModule, [&](File &file) {
            file.bytes(view(path));
            file.bytes(arguments);
        });
    }

    void IopRecorder::endRead(bool ok, const void *data, size_t size)
    {
        m_impl->write(InputEnd, [&](File &file) {
            file.number(ok);
            if (ok)
                file.hash(content_hash(data, size));
        });
    }

    void IopRecorder::runBegins(uint64_t eeCycles)
    {
        m_impl->runBegins(eeCycles);
    }

    void IopRecorder::runEnds(bool quiet, uint64_t iopCycles)
    {
        m_impl->runEnds(quiet, iopCycles);
    }
}
