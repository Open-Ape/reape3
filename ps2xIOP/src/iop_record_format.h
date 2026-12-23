#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// The file that PS2X_IOP_RECORD writes. It is a list of records; the first byte of a record is its Kind.
//
// Calls nest: a call into the IOP (Input kinds) may make calls to the host (Host kinds), and a host may call the IOP
// again before it answers. So a call is two records, its start with the arguments and its end with the result, and
// what happened in between stands in between. InputEnd and HostEnd close the innermost open call of their sort.
//
// Numbers are "varints": 7 bits per byte, lowest first, top bit set when another byte follows. `bytes` is a varint
// length and then chunks of up to 2048 bytes: varint 0 and the data, or varint n and the data is that of the n-th
// chunk that was written out (counted from 1; only full chunks count). `hash` is 8 bytes, content_hash() below.
//
// A file may end in the middle of a record when the program was stopped hard. Everything before it is usable.
namespace ps2x::iop::record
{
    inline constexpr char kMagic[8] = {'A', 'E', '3', 'I', 'O', 'P', '0', '1'};
    // After the magic: varint count of settings, then for each `bytes` name and `bytes` value (environment variables
    // that change what the IOP does; only those that were set).
    inline constexpr const char *kSettings[] = {"PS2X_IOP_RPC_PRIORITY", "PS2X_IOP_HEAP_GAP"};
    inline constexpr size_t kChunk = 2048;

    enum Kind : uint8_t
    {
        InputEnd = 0,         // the result of the call that it closes, see there
        Reset = 1,            //                                         end: -
        SetResident = 2,      // bytes image                             end: ok
        MountCard = 3,        // slot, present                           end: -
        LoadModule = 4,       // bytes path, bytes arguments             end: handled, id, start result
        LoadModuleBuffer = 5, // EE address, bytes arguments             end: the same
        LoadModuleIop = 6,    // IOP address, bytes arguments            end: the same
        StopModule = 7,       // id                                      end: ok, result
        Run = 8,              // EE cycles. No end record while nothing else was written since: see RunEnd
        Rpc = 9,              // request (14 numbers, order of RpcRequest without callToken)   end: result (12 numbers)
        RpcFromIop = 10,      // request, IOP address of the data        end: the same
        Transfer = 11,        // kind, phase, source, destination, size  end: -
        Command = 12,         // bytes packet                            end: ok
        Allocate = 13,        // size, alignment                         end: address
        AllocateHigh = 14,    // size, alignment                         end: address
        Free = 15,            // address                                 end: ok
        Read = 16,            // address, size                           end: ok, hash of what was read if ok
        Write = 17,           // address, bytes                          end: ok
        Zero = 18,            // address, size                           end: ok
        // Many calls of runEeCycles in a row that only moved the clock, added up. One call of the sum does the same.
        RunQuiet = 19,        // EE cycles. Has no end record
        Marker = 20,          // IOP cycles so far. Written about once a second; a replay compares its own clock
        VblankStart = 21,     // EE cycles of a field, EE cycles since it started            end: -
        // Calls that only start here. What they do later stands inside the Run records.
        StartRpc = 22,        // request (as Rpc), IOP address of the data, bytes end packet end: ok
        StartModuleIop = 23,  // IOP address, EE address and size of the result, bytes end packet and arguments   end: ok

        HostEnd = 64,         // the answer of the call that it closes, see there
        ReadGuest = 65,       // address, size                           end: ok, bytes if ok
        WriteGuest = 66,      // address, size, hash                     end: ok
        ZeroGuest = 67,       // address, size                           end: ok
        NormalizeGuest = 68,  // address                                 end: ok, address
        ReadIop = 69,         // address, size                           end: ok, bytes if ok
        WriteIop = 70,        // address, size, hash                     end: ok
        ZeroIop = 71,         // address, size                           end: ok
        NormalizeIop = 72,    // address                                 end: ok, address
        AllocateHandle = 73,  // kind                                    end: address
        AllocateGuest = 74,   // size, alignment                         end: address
        FreeGuest = 75,       // address                                 end: -
        AudioCommand = 76,    // sid, function, send address, size, receive address, size   end: -
        HostPath = 77,        // kind                                    end: bytes
        ReadSectors = 78,     // two numbers, size                       end: 0 none, 1 false, 2 true; bytes if 2
        TranslatePath = 79,   // bytes                                   end: bytes
        OpenFile = 80,        // bytes path                              end: handle
        FileSize = 81,        // handle                                  end: ok, size
        ReadFile = 82,        // handle, offset, size                    end: ok, bytes
        CloseFile = 83,       // handle                                  end: -
        MemoryCard = 84,      // operation, five numbers                 end: result
        ReadPad = 85,         // port                                    end: ok, connected, buttons, 4 sticks, 12 pressures
        PadVibration = 86,    // port, small, large                      end: -
        HasFunction = 87,     // address                                 end: ok
        InvokeFunction = 88,  // address, a0..a3, 1 if a result is wanted   end: ok, result
        SendCommand = 89,     // command, bytes packet                   end: ok
        // The guest asked only whether it may read; the data was thrown away, so it is not kept.
        ProbeGuest = 90,      // address, size                           end: ok
        CardRead = 91,        // slot, page offset                       end: error, bytes
        CardProgram = 92,     // slot, page offset, hash                 end: error
        CardErase = 93,       // slot, block offset                      end: error
        // Not a call: one value from ExternalValues.
        External = 94,        // bytes name, ok, bytes value
    };

    [[nodiscard]] inline uint64_t content_hash(const void *data, size_t size) noexcept
    {
        const auto *at = static_cast<const uint8_t *>(data);
        uint64_t hash = 0x9E3779B97F4A7C15ull ^ size;
        const auto mix = [&](uint64_t word) {
            hash = (hash ^ word) * 0xFF51AFD7ED558CCDull;
            hash ^= hash >> 32;
        };
        for (; size >= 8; at += 8, size -= 8)
        {
            uint64_t word;
            std::memcpy(&word, at, 8);
            mix(word);
        }
        uint64_t rest = 0;
        for (size_t i = 0; i < size; ++i)
            rest |= uint64_t{at[i]} << (8 * i);
        mix(rest);
        return hash;
    }
}
