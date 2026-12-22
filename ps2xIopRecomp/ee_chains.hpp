#pragma once
#include <array>
#include <cstdint>
#include <optional>

namespace iop {
enum class Transfer { unknown, queued, active, complete, cancelled, fault };

// Tickets come from the EE owner. This queue observes channel 6 only.
// It cannot allocate a guest ID, decode a packet or acknowledge an IRQ.
class EeChains {
    using Word = std::uint32_t;
    struct Entry {
        Word ticket{}, address{};
        Transfer state{};
    };
    std::array<Entry, 16> entries{};
    std::size_t head{}, count{};

  public:
    Transfer status(Word ticket) const {
        for (const auto& entry : entries)
            if (entry.ticket == ticket)
                return entry.state;
        return Transfer::unknown;
    }
    bool enqueue(Word ticket, Word address) {
        if (!ticket || count == entries.size() || status(ticket) != Transfer::unknown)
            return false;
        entries[(head + count) % entries.size()] = {ticket, address, Transfer::queued};
        ++count;
        return true;
    }
    bool pending() const {
        return count != 0;
    }
    std::optional<Word> begin() {
        auto& entry = entries[head];
        if (!count || entry.state != Transfer::queued)
            return {};
        entry.state = Transfer::active;
        return entry.address;
    }
    void finish(Transfer result) {
        if (!count || entries[head].state != Transfer::active)
            return;
        entries[head].state = result;
        head = (head + 1) % entries.size();
        --count;
    }
    void cancel() {
        while (count) {
            entries[head].state = Transfer::cancelled;
            head = (head + 1) % entries.size();
            --count;
        }
    }
};
} // namespace iop
