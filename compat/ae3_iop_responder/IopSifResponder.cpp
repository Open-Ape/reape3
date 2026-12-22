#include "IopSifResponder.h"

#include "ps2_runtime.h"
#include "runtime/ps2_memory.h"

#include <array>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace ps2x_iop_responder
{
    namespace
    {
        // A SIF command packet: 16-byte header {psize|dsize<<8, dest, cid, opt}
        // followed by command-specific payload words.
        constexpr uint32_t kSifCmdHeaderBytes = 16u;
        constexpr uint32_t kMaxPacketWords = 32u;

        // SifInitRpc sends its INIT_CMD as a 16-byte packet; SifInitCmd sends a
        // different 20-byte packet under the same command id. Only the former is
        // followed by the sreg[0] wait, so the size discriminates the two.
        constexpr uint32_t kInitRpcPacketBytes = 16u;

        constexpr uint32_t kMaxLogLines = 64u;

        struct ArchiveEntry
        {
            uint64_t offset = 0u;
            uint32_t size = 0u;
        };

        struct DirectoryEntry
        {
            std::string name;
            uint32_t mode = 0u;
            uint32_t size = 0u;
        };

        struct InboundPacket
        {
            std::array<uint32_t, kMaxPacketWords> words{};
            uint32_t wordCount = 0u;
            // Optional: guest range to zero just before this packet is
            // delivered. A real IOP DMAs the RPC result into the caller's
            // receive buffer before sending RPC_END; the probe substitutes
            // zeroes. Zeroing happens at stage time, where rdram is writable.
            uint32_t zeroAddr = 0u;
            uint32_t zeroSize = 0u;
            // File bytes must reach EE RAM before the completion handler runs.
            uint32_t writeAddr = 0u;
            std::vector<uint8_t> writeBytes;
        };

        // All mutable state lives behind a function-local static.
        //
        // This is load-bearing, not style: SIF.cpp's `g_sifStateInitializer` is a
        // namespace-scope object whose constructor calls reset(). Static
        // initialisation order across translation units is unspecified, so with
        // namespace-scope state here that constructor could - and did - run
        // against unconstructed std::map/std::deque objects and segfault before
        // main() produced any output at all. A function-local static is
        // constructed on first use, so the ordering problem cannot occur.
        struct State
        {
            std::mutex mutex;
            std::deque<InboundPacket> inbound;
            std::map<uint32_t, uint32_t> serverBySid;
            std::map<uint32_t, uint32_t> sidByServer;
            uint32_t nextServerIndex = 1u;
            bool rpcInitAnswered = false;
            // Mirror of the sregs the EE has pushed to the IOP, so the reply
            // can be built from the parameters the guest actually chose rather
            // than from hardcoded constants.
            std::array<uint32_t, kSregCount> iopSregs{};
            bool fileHandshakeAnswered = false;
            // File server command ring (IOP-space addresses).
            uint32_t fileRingBase = 0u;
            uint32_t fileRingEnd = 0u;
            uint32_t fileConsumePtr = 0u;
            uint32_t fileReqCount = 0u;
            bool archiveIndexAttempted = false;
            std::filesystem::path archivePath;
            std::map<std::string, ArchiveEntry> archiveEntries;
            std::map<std::string, std::vector<DirectoryEntry>> archiveDirectories;
            uint32_t delivered = 0u;
            uint32_t logCount = 0u;
        };

        State &state()
        {
            static State s_state;
            return s_state;
        }

        bool validRamRange(uint32_t addr, size_t size)
        {
            // Reject MMIO, scratchpad and wrapped ranges. getMemPtr alone
            // intentionally folds many other addresses onto RAM.
            const uint32_t segment = addr & ~PS2_RAM_MASK;
            if (segment != 0u && segment != 0x20000000u &&
                segment != 0x30000000u && segment != 0x80000000u &&
                segment != 0xA0000000u)
            {
                return false;
            }
            return size <= PS2_RAM_SIZE - (addr & PS2_RAM_MASK);
        }

        bool readGuestU32(const uint8_t *rdram, uint32_t addr, uint32_t &out)
        {
            const uint8_t *ptr = getConstMemPtr(rdram, addr);
            if (ptr == nullptr)
            {
                return false;
            }
            std::memcpy(&out, ptr, sizeof(out));
            return true;
        }

        bool readLe16(const std::vector<uint8_t> &bytes, size_t offset, uint16_t &out)
        {
            if (offset > bytes.size() || bytes.size() - offset < sizeof(out))
            {
                return false;
            }
            std::memcpy(&out, bytes.data() + offset, sizeof(out));
            return true;
        }

        bool readLe32(const std::vector<uint8_t> &bytes, size_t offset, uint32_t &out)
        {
            if (offset > bytes.size() || bytes.size() - offset < sizeof(out))
            {
                return false;
            }
            std::memcpy(&out, bytes.data() + offset, sizeof(out));
            return true;
        }

        std::string readArchiveName(const std::vector<uint8_t> &bytes,
                                    size_t offset,
                                    size_t size)
        {
            if (offset > bytes.size() || size > bytes.size() - offset)
            {
                return {};
            }

            const char *begin = reinterpret_cast<const char *>(bytes.data() + offset);
            size_t length = 0u;
            while (length < size && begin[length] != '\0')
            {
                ++length;
            }
            return std::string(begin, length);
        }

        std::string normalizeArchivePath(std::string path)
        {
            for (char &ch : path)
            {
                if (ch == '\\')
                {
                    ch = '/';
                }
                else
                {
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                }
            }
            while (!path.empty() && path.front() == '/')
            {
                path.erase(path.begin());
            }
            while (path.rfind("./", 0u) == 0u)
            {
                path.erase(0u, 2u);
            }
            return path;
        }

        bool loadArchiveIndexLocked(State &st)
        {
            if (st.archiveIndexAttempted)
            {
                return !st.archiveEntries.empty();
            }
            st.archiveIndexAttempted = true;

            const char *overridePath = std::getenv("PS2X_DATA_BIN");
            if (overridePath != nullptr && overridePath[0] != '\0')
            {
                st.archivePath = std::filesystem::path(overridePath);
            }
            else
            {
                st.archivePath = PS2Runtime::getIoPaths().elfDirectory / "DATA.BIN";
            }

            std::ifstream archive(st.archivePath, std::ios::binary);
            if (!archive)
            {
                std::cerr << "[IopFileServer] DATA.BIN not found: "
                          << st.archivePath.string() << std::endl;
                return false;
            }

            std::array<uint8_t, 32u> header{};
            archive.read(reinterpret_cast<char *>(header.data()),
                         static_cast<std::streamsize>(header.size()));
            if (!archive || std::memcmp(header.data(), "VFI\0", 4u) != 0)
            {
                std::cerr << "[IopFileServer] invalid DATA.BIN VFI header: "
                          << st.archivePath.string() << std::endl;
                return false;
            }

            uint16_t fileCount = 0u;
            uint16_t folderCount = 0u;
            uint32_t infoOffset = 0u;
            uint32_t infoEnd = 0u;
            std::memcpy(&fileCount, header.data() + 0x10u, sizeof(fileCount));
            std::memcpy(&folderCount, header.data() + 0x12u, sizeof(folderCount));
            std::memcpy(&infoOffset, header.data() + 0x14u, sizeof(infoOffset));
            std::memcpy(&infoEnd, header.data() + 0x1Cu, sizeof(infoEnd));

            constexpr uint32_t kMaxMetadataBytes = 64u << 20u;
            if (fileCount == 0u || infoOffset < header.size() ||
                infoEnd <= infoOffset || infoEnd > kMaxMetadataBytes)
            {
                std::cerr << "[IopFileServer] invalid VFI metadata bounds"
                          << " files=" << fileCount
                          << " info=0x" << std::hex << infoOffset
                          << "..0x" << infoEnd << std::dec << std::endl;
                return false;
            }

            std::vector<uint8_t> metadata(infoEnd);
            archive.clear();
            archive.seekg(0, std::ios::beg);
            archive.read(reinterpret_cast<char *>(metadata.data()),
                         static_cast<std::streamsize>(metadata.size()));
            if (!archive)
            {
                std::cerr << "[IopFileServer] could not read VFI metadata" << std::endl;
                return false;
            }

            struct RawFileEntry
            {
                uint16_t parent = 0u;
                uint32_t sector = 0u;
                uint32_t size = 0u;
                std::string name;
            };

            std::vector<RawFileEntry> rawFiles;
            rawFiles.reserve(fileCount);
            size_t cursor = infoOffset;
            for (uint32_t i = 0u; i < fileCount; ++i)
            {
                uint16_t entrySize = 0u;
                RawFileEntry entry{};
                if (!readLe16(metadata, cursor + 0u, entrySize) ||
                    !readLe16(metadata, cursor + 2u, entry.parent) ||
                    !readLe32(metadata, cursor + 4u, entry.sector) ||
                    !readLe32(metadata, cursor + 8u, entry.size) ||
                    entrySize < 12u || entrySize > metadata.size() - cursor)
                {
                    std::cerr << "[IopFileServer] malformed VFI file entry #"
                              << i << std::endl;
                    st.archiveEntries.clear();
                    return false;
                }
                entry.name = readArchiveName(metadata, cursor + 12u, entrySize - 12u);
                rawFiles.push_back(std::move(entry));
                cursor += entrySize;
            }

            const size_t folderBase = cursor;
            struct RawFolder
            {
                uint16_t parent;
                std::string name;
            };
            std::map<uint16_t, RawFolder> rawFolders;
            for (uint32_t i = 0u; i < folderCount; ++i)
            {
                uint16_t entrySize = 0u, parent = 0u;
                if (cursor - folderBase > 0xFFFFu ||
                    !readLe16(metadata, cursor, entrySize) ||
                    !readLe16(metadata, cursor + 4u, parent) ||
                    entrySize < 8u || entrySize > metadata.size() - cursor)
                    return false;
                rawFolders.emplace(static_cast<uint16_t>(cursor - folderBase),
                    RawFolder{parent, readArchiveName(metadata, cursor + 8u, entrySize - 8u)});
                cursor += entrySize;
            }
            // Zero is the root parent sentinel in the VFI path walk. Resolve
            // only validated record offsets; reject dangling/cyclic parents.
            const auto folderPath = [&](uint16_t parent, std::string &path) {
                path.clear();
                size_t depth = 0u;
                while (parent != 0u)
                {
                    const auto it = rawFolders.find(parent);
                    if (it == rawFolders.end() || ++depth > rawFolders.size())
                        return false;
                    path = it->second.name + (path.empty() ? "" : "/" + path);
                    parent = it->second.parent;
                }
                path = normalizeArchivePath(std::move(path));
                return true;
            };
            std::map<std::string, std::vector<DirectoryEntry>> directories;
            std::map<std::string, ArchiveEntry> files;
            directories[""];
            // file3.irx 0xDEC enumerates immediate subdirectories first, then
            // files, each in VFI table order. Preserve names' original case.
            for (const auto &[offset, raw] : rawFolders)
            {
                if (offset == 0u)
                    continue;
                std::string path, parentPath;
                if (!folderPath(offset, path) || !folderPath(raw.parent, parentPath))
                    return false;
                directories[path]; // Keep empty folders distinguishable from missing ones.
                directories[parentPath].push_back({raw.name, 0x1000u, 0u});
            }
            for (const RawFileEntry &raw : rawFiles)
            {
                std::string fullPath;
                if (!folderPath(raw.parent, fullPath))
                    return false;
                directories[fullPath].push_back({raw.name, 0x2000u, raw.size});
                if (!fullPath.empty())
                {
                    fullPath.push_back('/');
                }
                fullPath += raw.name;

                files[normalizeArchivePath(std::move(fullPath))] = {
                    static_cast<uint64_t>(raw.sector) * 0x800ull,
                    raw.size,
                };
            }
            st.archiveEntries = std::move(files);
            st.archiveDirectories = std::move(directories);

            std::cerr << "[IopFileServer] indexed " << st.archiveEntries.size()
                      << " VFI files from " << st.archivePath.string() << std::endl;
            return !st.archiveEntries.empty();
        }

        const ArchiveEntry *findArchiveEntryLocked(State &st, const std::string &requestedPath)
        {
            if (!loadArchiveIndexLocked(st))
            {
                return nullptr;
            }

            const std::string normalized = normalizeArchivePath(requestedPath);
            auto it = st.archiveEntries.find(normalized);
            if (it == st.archiveEntries.end() && normalized.rfind("debug/us/", 0u) != 0u)
            {
                it = st.archiveEntries.find("debug/us/" + normalized);
            }
            return it == st.archiveEntries.end() ? nullptr : &it->second;
        }

        int32_t buildDirectoryReply(State &st, const std::string &path,
                                    uint32_t destination, uint32_t maxEntries,
                                    uint32_t nameCapacity, uint32_t flags,
                                    std::vector<uint8_t> &bytes)
        {
            bytes.clear();
            if ((flags & 4u) == 0u || (flags & ~7u) != 0u || destination == 0u ||
                !validRamRange(destination, 0u))
                return -1;
            // file3.irx 0xF84..0xF94 requires at least 260 bytes of scratch.
            if (nameCapacity < 260u)
                return -12;
            if (!loadArchiveIndexLocked(st))
                return -1;
            std::string normalized = normalizeArchivePath(path);
            while (!normalized.empty() && normalized.back() == '/')
                normalized.pop_back();
            // Unlike the legacy individual-file helper, this matches the
            // requested VFI folder exactly: the EE already prefixes debug/us.
            const auto found = st.archiveDirectories.find(normalized);
            if (found == st.archiveDirectories.end())
                return -2;
            const auto &entries = found->second;
            const size_t count = entries.size();
            if (count > maxEntries)
                return -12;
            size_t nameBytes = count * 4u;
            for (const auto &entry : entries)
                nameBytes += entry.name.size() + 1u;
            if (nameBytes > nameCapacity)
                return -12;
            const size_t total = count * 64u + nameBytes;
            if (!validRamRange(destination, total))
                return -1;
            bytes.resize(total, 0u);
            size_t nameCursor = total;
            for (size_t i = 0; i < count; ++i)
            {
                const auto &entry = entries[i];
                std::memcpy(bytes.data() + i * 64u, &entry.mode, 4u);
                std::memcpy(bytes.data() + i * 64u + 8u, &entry.size, 4u);
                // 0x111C..0x1140 pushes names backwards; 0x11D8..0x1248
                // compacts and relocates their pointers after the stat array.
                nameCursor -= entry.name.size() + 1u;
                std::memcpy(bytes.data() + nameCursor, entry.name.c_str(), entry.name.size() + 1u);
                const uint32_t nameAddress = destination + static_cast<uint32_t>(nameCursor);
                std::memcpy(bytes.data() + count * 64u + i * 4u, &nameAddress, 4u);
            }
            return static_cast<int32_t>(count);
        }

        bool readArchiveSlice(const State &st, const ArchiveEntry &entry,
                              uint32_t offset, uint32_t requested,
                              std::vector<uint8_t> &bytes)
        {
            bytes.clear();
            if (offset > entry.size)
            {
                return false;
            }
            const uint32_t count = std::min(requested, entry.size - offset);
            if (count > PS2_RAM_SIZE)
            {
                return false;
            }
            std::ifstream archive(st.archivePath, std::ios::binary);
            archive.seekg(static_cast<std::streamoff>(entry.offset + offset));
            if (!archive)
            {
                return false;
            }
            bytes.resize(count);
            if (count != 0u)
            {
                archive.read(reinterpret_cast<char *>(bytes.data()), count);
            }
            if (!archive)
            {
                bytes.clear();
                return false;
            }
            return true;
        }

        // Build the packet a real IOP sends to set one of the EE's software
        // registers. The EE's set_sreg handler (guest 0x4388c8) reads the index
        // from +0x10 and the value from +0x14.
        InboundPacket makeSetSregPacket(uint32_t index, uint32_t value)
        {
            InboundPacket pkt{};
            pkt.wordCount = 6u;
            pkt.words[0] = pkt.wordCount * 4u; // psize = 24, dsize = 0
            pkt.words[1] = 0u;                 // dest (unused for sregs)
            pkt.words[2] = kSifCmdSetSreg;     // cid
            pkt.words[3] = 0u;                 // opt
            pkt.words[4] = index;
            pkt.words[5] = value;
            return pkt;
        }

        // The reply a real IOP sends when a BIND or CALL request completes. The
        // EE's _request_end (0x4393a0) reads rec_id to decide what to do, then
        // signals the semaphore the caller is blocked on.
        InboundPacket makeRpcEndPacket(uint32_t client,
                                       uint32_t recId,
                                       uint32_t server,
                                       uint32_t buff)
        {
            InboundPacket pkt{};
            pkt.wordCount = 11u;               // covers through +0x28
            pkt.words[0] = pkt.wordCount * 4u; // psize = 44, dsize = 0
            pkt.words[1] = 0u;                 // dest
            pkt.words[2] = kSifCmdRpcEnd;      // cid
            pkt.words[3] = 0u;                 // opt
            pkt.words[kRpcPktClient / 4u] = client;
            pkt.words[kRpcEndRecId / 4u] = recId;
            pkt.words[kRpcEndServer / 4u] = server;
            pkt.words[kRpcEndBuff / 4u] = buff;
            return pkt;
        }


        std::string readGuestCString(const uint8_t *rdram, uint32_t addr, uint32_t maxLen)
        {
            std::string out;
            for (uint32_t i = 0; i < maxLen; ++i)
            {
                const uint8_t *q = getConstMemPtr(rdram, addr + i);
                if (q == nullptr || *q == 0u)
                {
                    break;
                }
                out.push_back(static_cast<char>(*q));
            }
            return out;
        }

        const char *opcodeName(uint32_t op)
        {
            switch (op)
            {
            case kFileOpPad: return "PAD";
            case kFileOpVersion: return "VERSION";
            case kFileOpNop: return "NOP";
            case kFileOpOpen: return "OPEN";
            case kFileOpClose: return "CLOSE";
            case 5u: return "op5";
            case 6u: return "op6";
            case kFileOpRead: return "READ";
            case 8u: return "op8";
            case kFileOpGetStat: return "GETSTAT";
            case kFileOpGetDir: return "GETDIR";
            case kFileOpLoad: return "LOAD";
            case 12u: return "op12";
            case 13u: return "op13";
            default: return "?";
            }
        }

        // The IOP->EE completion notification. Layout is fixed; see
        // docs/spec_file3_ring_protocol.md. The EE handler dereferences
        // eeRecord unconditionally, so it must never be zero.
        InboundPacket makeFileNotifyPacket(uint32_t notifyCid,
                                           uint32_t opcode,
                                           uint32_t eeRecord,
                                           uint32_t reqId,
                                           int32_t result,
                                           uint32_t consumePtr,
                                           uint32_t completeFlag)
        {
            InboundPacket pkt{};
            pkt.wordCount = kNotifyBytes / 4u; // 12 words = 48 bytes
            pkt.words[0] = kNotifyBytes;       // psize, dsize = 0
            pkt.words[1] = 0u;                 // dest - no bulk transfer
            pkt.words[2] = notifyCid;
            pkt.words[3] = 0u;                 // opt
            pkt.words[4] = 32u;                // constant; never read by the EE
            pkt.words[kNotifyOpcode / 4u] = opcode;
            pkt.words[kNotifyEeRecord / 4u] = eeRecord;
            pkt.words[kNotifyReqId / 4u] = reqId;
            pkt.words[kNotifyResult / 4u] = static_cast<uint32_t>(result);
            pkt.words[kNotifyConsumePtr / 4u] = consumePtr;
            pkt.words[kNotifyComplete / 4u] = completeFlag;
            pkt.words[kNotifyStatDest / 4u] = 0u;
            return pkt;
        }

        InboundPacket makeFileStatNotifyPacket(uint32_t notifyCid,
                                               uint32_t eeRecord,
                                               uint32_t reqId,
                                               int32_t result,
                                               uint32_t consumePtr,
                                               uint32_t statDest,
                                               const ArchiveEntry &entry)
        {
            InboundPacket pkt = makeFileNotifyPacket(
                notifyCid, kFileOpGetStat, eeRecord, reqId,
                result, consumePtr, 1u);
            pkt.wordCount = 112u / 4u;
            pkt.words[0] = 112u;
            pkt.words[kNotifyStatDest / 4u] = statDest;

            // 64-byte iox_stat_t begins at +0x30. DATA.BIN entries are regular,
            // read-only files; timestamps/private fields can truthfully remain 0.
            constexpr uint32_t kRegularReadOnlyMode = 0x2000u | 0x0100u | 0x0020u | 0x0004u;
            pkt.words[0x30u / 4u] = kRegularReadOnlyMode;
            pkt.words[0x34u / 4u] = 0u; // attr
            pkt.words[0x38u / 4u] = entry.size;
            pkt.words[0x54u / 4u] = 0u; // iox_stat_t.hisize (stat + 0x24)
            return pkt;
        }

        // Drain the command records the EE just DMA'd into the ring.
        //
        // Decoding and logging always happen. Completion notifications are only
        // synthesised when the file server is explicitly enabled. Supported
        // requests use real archive data; other operations report failure.
        void drainFileRingLocked(State &st,
                                 const uint8_t *rdram,
                                 uint32_t dest,
                                 uint32_t size)
        {
            // The 16-byte SIF command packet carries the same cid as the bulk
            // ring payload and is observed separately. It is not itself a ring
            // record. Only decode writes that actually land inside the ring
            // allocated during the file3 handshake.
            if (size == 0u || dest < st.fileRingBase || dest >= st.fileRingEnd ||
                size > st.fileRingEnd - dest)
            {
                return;
            }

            const uint32_t end = dest + size;
            uint32_t p = dest;
            uint32_t guard = 0u;

            while (p + 16u <= end && guard++ < 64u)
            {
                uint32_t recSize = 0u, opcode = 0u, eeRecord = 0u, reqId = 0u;
                if (!readGuestU32(rdram, p + kRingRecSize, recSize) ||
                    !readGuestU32(rdram, p + kRingRecOpcode, opcode) ||
                    !readGuestU32(rdram, p + kRingRecEeRecord, eeRecord) ||
                    !readGuestU32(rdram, p + kRingRecReqId, reqId))
                {
                    break;
                }

                if (recSize < 16u || (recSize & 15u) != 0u || recSize > end - p)
                {
                    std::cerr << "[IopFileServer] malformed ring record at 0x" << std::hex
                              << p << " size=0x" << recSize << std::dec
                              << " - stopping drain" << std::endl;
                    break;
                }

                ++st.fileReqCount;

                if (opcode != kFileOpPad && opcode != kFileOpNop && st.logCount < kMaxLogLines)
                {
                    uint32_t a0 = 0u, a1 = 0u, a2 = 0u, a3 = 0u;
                    readGuestU32(rdram, p + kRingRecArgs + 0u, a0);
                    readGuestU32(rdram, p + kRingRecArgs + 4u, a1);
                    readGuestU32(rdram, p + kRingRecArgs + 8u, a2);
                    readGuestU32(rdram, p + kRingRecArgs + 12u, a3);

                    std::cerr << "[IopFileServer] #" << st.fileReqCount
                              << " op=" << opcode << " (" << opcodeName(opcode) << ")"
                              << " rec=0x" << std::hex << eeRecord
                              << " id=0x" << reqId
                              << " args=" << a0 << "," << a1 << "," << a2 << "," << a3
                              << std::dec << " recSize=" << recSize;
                    if (opcode == kFileOpRead)
                    {
                        std::cerr << "  [fd=" << a0 << " eeDst=0x" << std::hex << a1
                                  << std::dec << " len=" << a2 << " iopDst=" << a3 << "]";
                    }
                    if (recSize > kRingRecName)
                    {
                        const std::string name = readGuestCString(rdram, p + kRingRecName, 96u);
                        if (!name.empty())
                        {
                            std::cerr << "  name=" << name;
                        }
                    }
                    std::cerr << std::endl;
                    ++st.logCount;
                }

                p += recSize;

                if (fileServerEnabled() && opcode != kFileOpPad && opcode != kFileOpNop &&
                    opcode <= kFileOpMax && eeRecord != 0u)
                {
                    if (opcode == kFileOpGetStat && recSize > 0x18u)
                    {
                        uint32_t statDest = 0u;
                        readGuestU32(rdram, p - recSize + kRingRecArgs, statDest);
                        const std::string path = readGuestCString(
                            rdram, p - recSize + 0x18u, recSize - 0x18u);
                        const ArchiveEntry *entry = findArchiveEntryLocked(st, path);
                        if (entry != nullptr && statDest != 0u && validRamRange(statDest, 64u))
                        {
                            st.inbound.push_back(makeFileStatNotifyPacket(
                                st.iopSregs[kFileSregNotifyCid], eeRecord, reqId,
                                0, p, statDest, *entry));
                            std::cerr << "[IopFileServer] GETSTAT hit " << path
                                      << " size=" << entry->size << std::endl;
                        }
                        else
                        {
                            st.inbound.push_back(makeFileNotifyPacket(
                                st.iopSregs[kFileSregNotifyCid], opcode, eeRecord,
                                reqId, -1, p, 1u));
                            std::cerr << "[IopFileServer] GETSTAT miss " << path
                                      << std::endl;
                        }
                    }
                    else if (opcode == kFileOpGetDir && recSize > kRingRecName)
                    {
                        const uint32_t record = p - recSize;
                        uint32_t destination = 0u, maxEntries = 0u, nameCapacity = 0u, flags = 0u;
                        readGuestU32(rdram, record + 0x10u, destination);
                        readGuestU32(rdram, record + 0x14u, maxEntries);
                        readGuestU32(rdram, record + 0x18u, nameCapacity);
                        readGuestU32(rdram, record + 0x1Cu, flags);
                        const std::string path = readGuestCString(
                            rdram, record + kRingRecName, recSize - kRingRecName);
                        InboundPacket reply = makeFileNotifyPacket(
                            st.iopSregs[kFileSregNotifyCid], opcode, eeRecord, reqId, -1, p, 1u);
                        const int32_t result = buildDirectoryReply(st, path, destination,
                            maxEntries, nameCapacity, flags, reply.writeBytes);
                        reply.writeAddr = destination;
                        reply.words[kNotifyResult / 4u] = static_cast<uint32_t>(result);
                        std::cerr << "[IopFileServer] GETDIR " << path << " result=" << result
                                  << " bytes=" << reply.writeBytes.size() << " eeDst=0x"
                                  << std::hex << destination << std::dec << std::endl;
                        st.inbound.push_back(std::move(reply));
                    }
                    else if (opcode == kFileOpLoad && recSize > kRingRecName)
                    {
                        uint32_t destination = 0u, offset = 0u, length = 0u, flags = 0u;
                        const uint32_t record = p - recSize;
                        readGuestU32(rdram, record + 0x10u, destination);
                        readGuestU32(rdram, record + 0x14u, offset);
                        readGuestU32(rdram, record + 0x18u, length);
                        readGuestU32(rdram, record + 0x1Cu, flags);
                        const std::string path = readGuestCString(
                            rdram, record + kRingRecName, recSize - kRingRecName);
                        const ArchiveEntry *entry = findArchiveEntryLocked(st, path);
                        InboundPacket reply = makeFileNotifyPacket(
                            st.iopSregs[kFileSregNotifyCid], opcode, eeRecord,
                            reqId, -1, p, 1u);
                        // file3.irx 0x12BC selects VFI with mode bit 2. The
                        // high halfword selects IOP destinations, not modelled
                        // by this EE-only load path. Reject other modes.
                        const bool supported = (flags & 4u) != 0u && (flags & ~7u) == 0u;
                        if (entry != nullptr && supported && destination != 0u &&
                            validRamRange(destination, length) &&
                            readArchiveSlice(st, *entry, offset, length, reply.writeBytes))
                        {
                            reply.writeAddr = destination;
                            // The async worker uses READ notifications even for
                            // LOAD requests (file3.irx 0x2034/0x2038). The EE
                            // accumulates the byte count on that path.
                            reply.words[kNotifyOpcode / 4u] = kFileOpRead;
                            reply.words[kNotifyResult / 4u] = static_cast<uint32_t>(reply.writeBytes.size());
                            std::cerr << "[IopFileServer] LOAD hit " << path
                                      << " offset=" << offset << " bytes=" << reply.writeBytes.size()
                                      << " eeDst=0x" << std::hex << destination
                                      << std::dec << " -> READ completion" << std::endl;
                        }
                        else
                        {
                            std::cerr << "[IopFileServer] LOAD failed " << path
                                      << " offset=" << offset << " length=" << length
                                      << " flags=0x" << std::hex << flags
                                      << " eeDst=0x" << destination << std::dec << std::endl;
                        }
                        st.inbound.push_back(std::move(reply));
                    }
                    else
                    {
                        // Unimplemented operations report failure instead of
                        // claiming success without supplying real file data.
                        st.inbound.push_back(makeFileNotifyPacket(
                            st.iopSregs[kFileSregNotifyCid], opcode, eeRecord,
                            reqId, -1, p, 1u));
                    }
                }
            }

            st.fileConsumePtr = p;
        }

        // sid <-> synthetic server handle, so a later CALL packet (which carries
        // only the server handle, at +0x34) can be routed back to a service.
        uint32_t serverHandleForSidLocked(State &st, uint32_t sid)
        {
            const auto it = st.serverBySid.find(sid);
            if (it != st.serverBySid.end())
            {
                return it->second;
            }
            const uint32_t handle = kSyntheticServerBase + (st.nextServerIndex++ * 0x100u);
            st.serverBySid[sid] = handle;
            st.sidByServer[handle] = sid;
            return handle;
        }
    }

    bool enabled()
    {
        static const bool s_enabled = []() {
            const char *v = std::getenv("PS2X_IOP_RESPONDER");
            return !(v != nullptr && v[0] == '0' && v[1] == '\0');
        }();
        return s_enabled;
    }

    bool probeEnabled()
    {
        static const bool s_probe = []() {
            const char *v = std::getenv("PS2X_IOP_RPC_PROBE");
            return v != nullptr && v[0] == '1' && v[1] == '\0';
        }();
        return s_probe;
    }

    bool fileServerEnabled()
    {
        static const bool s_on = []() {
            const char *v = std::getenv("PS2X_IOP_FILESERVER");
            return v != nullptr && v[0] == '1' && v[1] == 0;
        }();
        return s_on;
    }

    void reset()
    {
        State &st = state();
        std::lock_guard<std::mutex> lock(st.mutex);
        st.inbound.clear();
        st.serverBySid.clear();
        st.sidByServer.clear();
        st.nextServerIndex = 1u;
        st.rpcInitAnswered = false;
        st.iopSregs.fill(0u);
        st.fileHandshakeAnswered = false;
        st.fileRingBase = 0u;
        st.fileRingEnd = 0u;
        st.fileConsumePtr = 0u;
        st.fileReqCount = 0u;
        st.archiveIndexAttempted = false;
        st.archivePath.clear();
        st.archiveEntries.clear();
        st.archiveDirectories.clear();
        st.delivered = 0u;
        st.logCount = 0u;
    }

    void observeOutboundBulk(const uint8_t *rdram,
                             uint32_t pktSrc,
                             uint32_t bulkDest,
                             uint32_t bulkSize)
    {
        if (rdram == nullptr || bulkSize == 0u)
        {
            return;
        }

        uint32_t cid = 0u;
        if (!readGuestU32(rdram, pktSrc + 8u, cid))
        {
            return;
        }

        State &st = state();
        std::lock_guard<std::mutex> lock(st.mutex);
        if (!st.fileHandshakeAnswered)
        {
            return;
        }

        // Diagnostic: after the handshake, report every multi-descriptor send so
        // a mismatch between the expected file cid and reality is visible rather
        // than silently producing no requests.
        if (st.logCount < kMaxLogLines)
        {
            std::cerr << "[IopFileServer] bulk send: cid=0x" << std::hex << cid
                      << " (fileCid=0x" << st.iopSregs[kFileSregHandlerCid] << ")"
                      << " bulkDest=0x" << bulkDest << std::dec
                      << " bulkSize=" << bulkSize << std::endl;
            ++st.logCount;
        }

        if (cid == 0u || cid != st.iopSregs[kFileSregHandlerCid])
        {
            return;
        }
        drainFileRingLocked(st, rdram, bulkDest, bulkSize);
    }

    void observeOutboundTransfer(const uint8_t *rdram,
                                 uint32_t src,
                                 uint32_t dest,
                                 uint32_t size)
    {
        if (rdram == nullptr || size < kSifCmdHeaderBytes)
        {
            return;
        }

        uint32_t word0 = 0u;
        uint32_t cid = 0u;
        if (!readGuestU32(rdram, src + 0u, word0) ||
            !readGuestU32(rdram, src + 8u, cid))
        {
            return;
        }

        const uint32_t psize = word0 & 0xFFu;

        State &st = state();
        std::lock_guard<std::mutex> lock(st.mutex);

        switch (cid)
        {
        case kSifCmdInitCmd:
        {
            if (psize != kInitRpcPacketBytes)
            {
                // SifInitCmd's own INIT_CMD packet. The IOP does not answer it
                // with an sreg write, and answering here would set the flag
                // before SifInitRpc has installed its RPC command handlers.
                if (st.logCount < kMaxLogLines)
                {
                    std::cerr << "[IopSifResponder] INIT_CMD psize=" << psize
                              << " (not SifInitRpc) - ignored" << std::endl;
                    ++st.logCount;
                }
                break;
            }
            if (st.rpcInitAnswered)
            {
                break;
            }
            // The IOP's SIF RPC layer signals that it is ready by setting the
            // EE's sreg[0]. This is the flag SifInitRpc spins on at 0x4391f8.
            st.inbound.push_back(makeSetSregPacket(0u, 1u));
            st.rpcInitAnswered = true;
            if (st.logCount < kMaxLogLines)
            {
                std::cerr << "[IopSifResponder] INIT_CMD from SifInitRpc"
                          << " -> queued SET_SREG(0, 1)" << std::endl;
                ++st.logCount;
            }
            break;
        }
        case kSifCmdSetSreg:
        {
            // The EE configuring the IOP. Previously ignored entirely.
            uint32_t index = 0u;
            uint32_t value = 0u;
            if (!readGuestU32(rdram, src + kSetSregIndex, index) ||
                !readGuestU32(rdram, src + kSetSregValue, value))
            {
                break;
            }
            if (index < kSregCount)
            {
                st.iopSregs[index] = value;
            }

            if (index != kFileSregGo || value == 0u || st.fileHandshakeAnswered)
            {
                break;
            }

            // "go" received: stand in for file3.irx's worker thread.
            const uint32_t ringSize = st.iopSregs[kFileSregRingSize];
            const uint32_t units = st.iopSregs[kFileSregUnitCount];
            const uint64_t need = static_cast<uint64_t>(ringSize) +
                                  (static_cast<uint64_t>(units) << 12) +
                                  kFileCtxHeaderBytes;

            uint32_t ctx = 0u;
            if (need <= 0x7FFFFFFFull)
            {
                ctx = allocateIopHeapBlock(static_cast<uint32_t>(need));
            }

            if (ctx == 0u)
            {
                // Answering with zero is file3's failure signal and the guest
                // treats it as fatal. Stay silent instead and leave the spin
                // visible, rather than pushing it down its own error path.
                std::cerr << "[IopSifResponder] file3 handshake: IOP heap alloc of "
                          << need << " bytes FAILED - not answering" << std::endl;
                break;
            }

            InboundPacket base = makeSetSregPacket(kFileSregRingBase,
                                                   ctx + kFileCtxHeaderBytes);
            // Hand back a clean block; the allocator may recycle memory.
            base.zeroAddr = ctx;
            base.zeroSize = static_cast<uint32_t>(need);
            st.inbound.push_back(base);
            st.inbound.push_back(makeSetSregPacket(kFileSregGo, 1u));
            st.fileHandshakeAnswered = true;
            st.fileRingBase = ctx + kFileCtxHeaderBytes;
            st.fileRingEnd = st.fileRingBase + ringSize;
            st.fileConsumePtr = st.fileRingBase;

            if (st.logCount < kMaxLogLines)
            {
                std::cerr << "[IopSifResponder] file3 handshake: ringSize=" << ringSize
                          << " units=" << units
                          << " alloc=" << need << " bytes"
                          << " at 0x" << std::hex << ctx
                          << " -> SET_SREG(30, 0x" << (ctx + kFileCtxHeaderBytes)
                          << ") + SET_SREG(31, 1)" << std::dec << std::endl;
                ++st.logCount;
            }
            break;
        }
        case kSifCmdRpcBind:
        {
            uint32_t client = 0u;
            uint32_t sid = 0u;
            if (!readGuestU32(rdram, src + kRpcPktClient, client) ||
                !readGuestU32(rdram, src + kRpcBindSid, sid))
            {
                break;
            }

            const uint32_t server = serverHandleForSidLocked(st, sid);
            // buff is the IOP-side receive buffer used only by
            // SifRpcGetOtherData. Report none rather than inventing a pointer
            // the guest might dereference.
            st.inbound.push_back(makeRpcEndPacket(client, kSifCmdRpcBind, server, 0u));

            if (st.logCount < kMaxLogLines)
            {
                std::cerr << "[IopSifResponder] RPC_BIND sid=0x" << std::hex << sid
                          << " client=0x" << client
                          << " -> queued RPC_END server=0x" << server
                          << std::dec << std::endl;
                ++st.logCount;
            }
            break;
        }
        case kSifCmdRpcCall:
        {
            // Not answered yet. Log everything needed to design the reply:
            // which service, which function, and the buffer sizes.
            uint32_t client = 0u;
            uint32_t number = 0u;
            uint32_t sendSize = 0u;
            uint32_t recvBuf = 0u;
            uint32_t recvSize = 0u;
            uint32_t server = 0u;
            readGuestU32(rdram, src + kRpcPktClient, client);
            readGuestU32(rdram, src + kRpcCallNumber, number);
            readGuestU32(rdram, src + kRpcCallSendSize, sendSize);
            readGuestU32(rdram, src + kRpcCallRecvBuf, recvBuf);
            readGuestU32(rdram, src + kRpcCallRecvSize, recvSize);
            readGuestU32(rdram, src + kRpcCallServer, server);

            const auto it = st.sidByServer.find(server);
            const uint32_t sid = (it != st.sidByServer.end()) ? it->second : 0u;

            if (probeEnabled())
            {
                InboundPacket reply = makeRpcEndPacket(client, kSifCmdRpcCall, 0u, 0u);
                reply.zeroAddr = recvBuf;
                reply.zeroSize = recvSize;
                st.inbound.push_back(reply);
            }

            if (st.logCount < kMaxLogLines)
            {
                std::cerr << "[IopSifResponder] RPC_CALL server=0x" << std::hex << server
                          << " sid=0x" << sid
                          << " fn=0x" << number
                          << " client=0x" << client
                          << " sendSize=" << std::dec << sendSize
                          << " recvBuf=0x" << std::hex << recvBuf
                          << " recvSize=" << std::dec << recvSize
                          << (probeEnabled() ? "  (PROBE: answered with zeroes)"
                                             : "  (UNANSWERED)")
                          << std::endl;
                ++st.logCount;
            }
            break;
        }
        case kSifCmdRpcRdata:
        {
            // SifRpcGetOtherData. _request_end treats any rec_id above
            // RPC_CALL as "just signal the caller", so the same reply shape
            // releases it.
            uint32_t client = 0u;
            uint32_t dst = 0u;
            uint32_t sz = 0u;
            readGuestU32(rdram, src + kRpcPktClient, client);
            readGuestU32(rdram, src + 0x24u, dst);
            readGuestU32(rdram, src + 0x28u, sz);

            if (probeEnabled())
            {
                InboundPacket reply = makeRpcEndPacket(client, kSifCmdRpcRdata, 0u, 0u);
                reply.zeroAddr = dst;
                reply.zeroSize = sz;
                st.inbound.push_back(reply);
            }

            if (st.logCount < kMaxLogLines)
            {
                std::cerr << "[IopSifResponder] RPC_RDATA client=0x" << std::hex << client
                          << " dst=0x" << dst << " size=" << std::dec << sz
                          << (probeEnabled() ? "  (PROBE: answered with zeroes)"
                                             : "  (UNANSWERED)")
                          << std::endl;
                ++st.logCount;
            }
            break;
        }
        default:
            // The file server's command cid is whatever the EE put in sreg28.
            if (st.fileHandshakeAnswered && cid != 0u &&
                cid == st.iopSregs[kFileSregHandlerCid])
            {
                drainFileRingLocked(st, rdram, dest, size);
                break;
            }
            if (cid >= kSifCmdRpcEnd && cid <= kSifCmdRpcRdata && st.logCount < kMaxLogLines)
            {
                std::cerr << "[IopSifResponder] unanswered outbound cid=0x"
                          << std::hex << cid << std::dec
                          << " psize=" << psize << std::endl;
                ++st.logCount;
            }
            break;
        }
    }

    bool stageNextInboundPacket(uint8_t *rdram)
    {
        if (rdram == nullptr || !enabled())
        {
            return false;
        }

        State &st = state();
        std::lock_guard<std::mutex> lock(st.mutex);
        if (st.inbound.empty())
        {
            return false;
        }

        // The EE publishes its SIF0 receive buffer in _sif_cmd_data +0x00 during
        // SifInitCmd. If it is still null the EE has not initialised the command
        // channel yet, so hold the packet until it has.
        uint32_t pktbuf = 0u;
        if (!readGuestU32(rdram, kGuestSifCmdData + kSifCmdDataPktBufOffset, pktbuf) ||
            pktbuf == 0u)
        {
            return false;
        }

        const InboundPacket &pkt = st.inbound.front();
        uint8_t *dst = getMemPtr(rdram, pktbuf);
        if (dst == nullptr || !validRamRange(pktbuf, pkt.wordCount * sizeof(uint32_t)))
        {
            return false;
        }

        // Stand in for the IOP's result DMA before releasing the caller.
        if (pkt.zeroSize != 0u && pkt.zeroAddr != 0u)
        {
            constexpr uint32_t kMaxZero = 1u << 20;
            const uint32_t n = (pkt.zeroSize > kMaxZero) ? kMaxZero : pkt.zeroSize;
            if (uint8_t *rb = getMemPtr(rdram, pkt.zeroAddr);
                rb != nullptr && validRamRange(pkt.zeroAddr, n))
            {
                std::memset(rb, 0, n);
            }
        }

        if (!pkt.writeBytes.empty())
        {
            uint8_t *fileDst = getMemPtr(rdram, pkt.writeAddr);
            if (fileDst == nullptr || !validRamRange(pkt.writeAddr, pkt.writeBytes.size()))
            {
                return false;
            }
            std::memcpy(fileDst, pkt.writeBytes.data(), pkt.writeBytes.size());
        }

        std::memcpy(dst, pkt.words.data(), pkt.wordCount * sizeof(uint32_t));

        if (st.logCount < kMaxLogLines)
        {
            std::cerr << "[IopSifResponder] staged inbound cid=0x" << std::hex
                      << pkt.words[2] << " at pktbuf=0x" << pktbuf << std::dec
                      << " psize=" << (pkt.words[0] & 0xFFu) << std::endl;
            ++st.logCount;
        }

        st.inbound.pop_front();
        ++st.delivered;
        return true;
    }

    void reportConsumption(const uint8_t *rdram)
    {
        if (rdram == nullptr)
        {
            return;
        }
        uint32_t pktbuf = 0u;
        if (!readGuestU32(rdram, kGuestSifCmdData + kSifCmdDataPktBufOffset, pktbuf) ||
            pktbuf == 0u)
        {
            return;
        }
        const uint8_t *ptr = getConstMemPtr(rdram, pktbuf);
        if (ptr == nullptr)
        {
            return;
        }
        State &st = state();
        std::lock_guard<std::mutex> lock(st.mutex);
        if (st.logCount >= kMaxLogLines)
        {
            return;
        }
        std::cerr << "[IopSifResponder] after dispatch: pktbuf[0]=" << unsigned(*ptr)
                  << (*ptr == 0u ? "  (CONSUMED by guest handler)"
                                 : "  (NOT consumed - handler did not accept it)")
                  << std::endl;
        ++st.logCount;
    }

    bool hasPendingInbound()
    {
        State &st = state();
        std::lock_guard<std::mutex> lock(st.mutex);
        return !st.inbound.empty();
    }

    uint32_t deliveredPacketCount()
    {
        State &st = state();
        std::lock_guard<std::mutex> lock(st.mutex);
        return st.delivered;
    }
}
