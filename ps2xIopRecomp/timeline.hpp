#pragma once
#include "bus.hpp"
#include <algorithm>
#include <tuple>

namespace iop {
enum class Event {
    command,
    flags,
    horizontal,
    vertical,
    line
};

class Timeline {
    struct Item {
        Cycle at;
        Event kind;
        Cycle sequence;
        Word value;
        bool operator<(const Item& other) const {
            return std::tie(at, kind, sequence) > std::tie(other.at, other.kind, other.sequence);
        }
    };
    std::array<Item, 256> queue{};
    std::size_t used{};
    Cycle sequence{}, peer{}, remainder{}, generation{};

  public:
    Cycle epoch() const {
        return generation;
    }
    void cancel() {
        ++generation;
        used = 0;
        sequence = 0;
    }
    std::optional<Cycle> advanceEE(Cycle elapsed) {
        const Cycle fraction = remainder + elapsed % 8;
        const Cycle delta = elapsed / 8 + fraction / 8;
        if (delta > UINT64_MAX - peer)
            return {};
        remainder = fraction % 8;
        peer += delta;
        return peer;
    }
    bool post(Cycle at, Event kind, Word value) {
        if (used == queue.size() || sequence == UINT64_MAX)
            return false;
        queue[used++] = {at, kind, sequence++, value};
        std::push_heap(queue.begin(), queue.begin() + used);
        return true;
    }
    void deliver(Cycle now, Bus& bus) {
        while (used && queue.front().at <= now) {
            std::pop_heap(queue.begin(), queue.begin() + used);
            const auto item = queue[--used];
            switch (item.kind) {
            case Event::command:
                bus.eeWrite(0x1000f200, item.value);
                break;
            case Event::flags:
                bus.eeWrite(0x1000f220, item.value);
                break;
            case Event::horizontal:
                bus.video(Blank::horizontal, item.value != 0);
                break;
            case Event::vertical:
                bus.video(Blank::vertical, item.value != 0);
                break;
            case Event::line:
                bus.raise(item.value);
                break;
            }
        }
    }
};
} // namespace iop
