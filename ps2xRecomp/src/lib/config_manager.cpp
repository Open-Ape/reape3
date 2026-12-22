#include "ps2recomp/config_manager.h"
#include "ps2recomp/recompiler_reporter.h"
#include <toml.hpp>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <sstream>
#include <algorithm>
#include <limits>
#include <thread>
#include <filesystem>

namespace ps2recomp
{
    namespace
    {
        uint32_t tomlToU32(const toml::value &value)
        {
            if (value.is_string())
            {
                return static_cast<uint32_t>(std::stoul(value.as_string(), nullptr, 0));
            }
            if (value.is_integer())
            {
                return static_cast<uint32_t>(value.as_integer());
            }
            throw std::runtime_error("expected an integer or a numeric string");
        }

        // Tables are merged key by key. Any other value in 'from' replaces the one in 'into'.
        void mergeTomlTable(toml::value &into, const toml::value &from)
        {
            for (const auto &[key, value] : from.as_table())
            {
                if (key == "include")
                {
                    continue;
                }
                auto &target = into.as_table();
                const auto existing = target.find(key);
                if (existing != target.end() && existing->second.is_table() && value.is_table())
                {
                    mergeTomlTable(existing->second, value);
                }
                else
                {
                    target[key] = value;
                }
            }
        }

        // include = "other.toml" at the top level loads that file first (relative to the
        // including file) and then applies the including file on top of it.
        toml::value parseTomlWithIncludes(const std::filesystem::path &path, int depth = 0)
        {
            if (depth > 8)
            {
                throw std::runtime_error("config include nesting is too deep at " + path.string());
            }
            toml::value data = toml::parse(path.string());
            if (!data.contains("include"))
            {
                return data;
            }
            std::filesystem::path basePath = toml::find<std::string>(data, "include");
            if (basePath.is_relative())
            {
                basePath = path.parent_path() / basePath;
            }
            toml::value merged = parseTomlWithIncludes(basePath, depth + 1);
            mergeTomlTable(merged, data);
            return merged;
        }
    }

    ConfigManager::ConfigManager(const std::string &configPath)
        : m_configPath(configPath)
    {
    }

    ConfigManager::~ConfigManager() = default;

    void ConfigManager::setReporter(RecompilerReporter *reporter)
    {
        m_reporter = reporter;
    }

    RecompilerConfig ConfigManager::loadConfig() const
    {
        RecompilerConfig config;

        try
        {
            if (m_reporter)
            {
                m_reporter->info("config", "Parsing toml file: " + m_configPath);
            }
            auto data = parseTomlWithIncludes(m_configPath);
            const auto &general = toml::find(data, "general");

            config.inputPath = toml::find<std::string>(general, "input");
            config.ghidraMapPath = toml::find_or<std::string>(general, "ghidra_output", "");
            config.outputPath = toml::find<std::string>(general, "output");
            config.singleFileOutput = toml::find_or<bool>(general, "single_file_output", false);
            config.lowMemoryMode = toml::find_or<bool>(general, "low_memory_mode", config.lowMemoryMode);
            const int64_t configuredOutputWorkers = toml::find_or<int64_t>(
                general,
                "output_worker_threads",
                toml::find_or<int64_t>(general, "output_worker_thread", config.outputWorkerThreads));
            const int64_t clampedOutputWorkers = std::clamp<int64_t>(
                configuredOutputWorkers,
                0,
                std::thread::hardware_concurrency() * 2);
            if (configuredOutputWorkers != clampedOutputWorkers)
            {
                if (m_reporter)
                {
                    std::ostringstream msg;
                    msg << "output_worker_threads value " << configuredOutputWorkers
                        << " is out of range; clamped to " << clampedOutputWorkers << ".";
                    m_reporter->warning("config", msg.str());
                }
            }
            config.outputWorkerThreads = static_cast<uint32_t>(clampedOutputWorkers);
            config.patchSyscalls = toml::find_or<bool>(general, "patch_syscalls", config.patchSyscalls);
            config.patchCop0 = toml::find_or<bool>(general, "patch_cop0", config.patchCop0);
            config.patchCache = toml::find_or<bool>(general, "patch_cache", config.patchCache);

            if (general.contains("stubs") && general.at("stubs").is_array())
            {
                config.stubImplementations = toml::find<std::vector<std::string>>(general, "stubs");
            }
            else if (data.contains("stubs") && data.at("stubs").is_array())
            {
                config.stubImplementations = toml::find<std::vector<std::string>>(data, "stubs");
            }

            auto appendEntryPointHints = [&](const toml::value &table, const char *key)
            {
                if (!table.contains(key) || !table.at(key).is_array())
                {
                    return;
                }
                const auto values = toml::find<std::vector<std::string>>(table, key);
                config.entryPointHints.insert(
                    config.entryPointHints.end(), values.begin(), values.end());
            };
            appendEntryPointHints(general, "entry_points");
            appendEntryPointHints(data, "entry_points");
            // Backward compatibility
            appendEntryPointHints(general, "untracked_stubs");
            appendEntryPointHints(data, "untracked_stubs");

            std::sort(config.entryPointHints.begin(), config.entryPointHints.end());
            config.entryPointHints.erase(
                std::unique(config.entryPointHints.begin(), config.entryPointHints.end()),
                config.entryPointHints.end());

            if (general.contains("skip") && general.at("skip").is_array())
            {
                config.skipFunctions = toml::find<std::vector<std::string>>(general, "skip");
            }
            else if (data.contains("skip") && data.at("skip").is_array())
            {
                config.skipFunctions = toml::find<std::vector<std::string>>(data, "skip");
            }

            if (data.contains("patches") && data.at("patches").is_table())
            {
                const auto &patches = toml::find(data, "patches");

                if (patches.contains("instructions") && patches.at("instructions").is_array())
                {
                    const auto &instPatches = toml::find(patches, "instructions").as_array();
                    for (const auto &patch : instPatches)
                    {
                        if (patch.contains("address") && patch.contains("value"))
                        {
                            uint32_t address = 0;
                            const auto &addressValue = patch.at("address");
                            if (addressValue.is_string())
                            {
                                address = std::stoul(toml::find<std::string>(patch, "address"), nullptr, 0);
                            }
                            else if (addressValue.is_integer())
                            {
                                address = static_cast<uint32_t>(toml::find<int64_t>(patch, "address"));
                            }
                            else
                            {
                                continue;
                            }

                            const auto &valueField = patch.at("value");
                            if (valueField.is_string())
                            {
                                config.patches[address] = toml::find<std::string>(patch, "value");
                            }
                            else if (valueField.is_integer())
                            {
                                std::ostringstream valueStream;
                                valueStream << "0x" << std::hex
                                            << static_cast<uint32_t>(toml::find<int64_t>(patch, "value"));
                                config.patches[address] = valueStream.str();
                            }
                        }
                    }
                }
            }

            // [patches] code = [{ address = "0xFF000", words = ["0x...", ...] }]
            if (data.contains("patches") && data.at("patches").is_table() &&
                data.at("patches").contains("code") && data.at("patches").at("code").is_array())
            {
                for (const auto &segmentNode : data.at("patches").at("code").as_array())
                {
                    if (!segmentNode.is_table() || !segmentNode.contains("address") ||
                        !segmentNode.contains("words") || !segmentNode.at("words").is_array())
                    {
                        throw std::runtime_error("patches.code entries need 'address' and 'words'");
                    }
                    CodeSegment segment;
                    segment.address = tomlToU32(segmentNode.at("address"));
                    for (const auto &word : segmentNode.at("words").as_array())
                    {
                        segment.words.push_back(tomlToU32(word));
                    }
                    config.codeSegments.push_back(std::move(segment));
                }
            }

            if (data.contains("mmio") && data.at("mmio").is_table())
            {
                const auto &mmioTable = toml::find(data, "mmio").as_table();
                for (const auto &[key, value] : mmioTable)
                {
                    uint32_t instAddr = std::stoul(key, nullptr, 0);
                    uint32_t mmioAddr = 0;
                    if (value.is_string())
                    {
                        mmioAddr = std::stoul(value.as_string(), nullptr, 0);
                    }
                    else if (value.is_integer())
                    {
                        mmioAddr = static_cast<uint32_t>(value.as_integer());
                    }
                    config.mmioByInstructionAddress[instAddr] = mmioAddr;
                }
            }

            if (data.contains("jump_tables") && data.at("jump_tables").is_table())
            {
                const auto &jumpTablesNode = data.at("jump_tables");
                if (jumpTablesNode.contains("table") && jumpTablesNode.at("table").is_array())
                {
                    const auto &tables = jumpTablesNode.at("table").as_array();
                    for (const auto &tableNode : tables)
                    {
                        if (!tableNode.is_table())
                        {
                            continue;
                        }

                        JumpTable table{};

                        if (tableNode.contains("address"))
                        {
                            const auto &addressValue = tableNode.at("address");
                            if (addressValue.is_string())
                            {
                                table.address = std::stoul(addressValue.as_string(), nullptr, 0);
                            }
                            else if (addressValue.is_integer())
                            {
                                table.address = static_cast<uint32_t>(addressValue.as_integer());
                            }
                        }

                        if (tableNode.contains("base_register"))
                        {
                            const auto &baseRegisterValue = tableNode.at("base_register");
                            if (baseRegisterValue.is_string())
                            {
                                table.baseRegister = std::stoul(baseRegisterValue.as_string(), nullptr, 0);
                            }
                            else if (baseRegisterValue.is_integer())
                            {
                                table.baseRegister = static_cast<uint32_t>(baseRegisterValue.as_integer());
                            }
                        }

                        if (table.address == 0u || !tableNode.contains("entries") || !tableNode.at("entries").is_array())
                        {
                            continue;
                        }

                        const auto &entries = tableNode.at("entries").as_array();
                        uint32_t fallbackIndex = 0u;
                        for (const auto &entryNode : entries)
                        {
                            if (!entryNode.is_table())
                            {
                                ++fallbackIndex;
                                continue;
                            }

                            JumpTableEntry entry{};
                            entry.index = fallbackIndex;

                            if (entryNode.contains("index"))
                            {
                                const auto &indexValue = entryNode.at("index");
                                if (indexValue.is_string())
                                {
                                    entry.index = std::stoul(indexValue.as_string(), nullptr, 0);
                                }
                                else if (indexValue.is_integer())
                                {
                                    entry.index = static_cast<uint32_t>(indexValue.as_integer());
                                }
                            }

                            bool hasTarget = false;
                            if (entryNode.contains("target"))
                            {
                                const auto &targetValue = entryNode.at("target");
                                if (targetValue.is_string())
                                {
                                    entry.target = std::stoul(targetValue.as_string(), nullptr, 0);
                                    hasTarget = true;
                                }
                                else if (targetValue.is_integer())
                                {
                                    entry.target = static_cast<uint32_t>(targetValue.as_integer());
                                    hasTarget = true;
                                }
                            }

                            if (hasTarget)
                            {
                                table.entries.push_back(entry);
                            }
                            ++fallbackIndex;
                        }

                        if (!table.entries.empty())
                        {
                            config.jumpTables.push_back(std::move(table));
                        }
                    }
                }
            }
        }
        catch (const std::exception &e)
        {
            if (m_reporter)
            {
                m_reporter->error("config", std::string("Error parsing configuration file: ") + e.what());
            }
            throw;
        }

        return config;
    }

    void ConfigManager::saveConfig(const RecompilerConfig &config) const
    {
        toml::value data;

        toml::table general;
        general["input"] = config.inputPath;
        general["ghidra_output"] = config.ghidraMapPath;
        general["output"] = config.outputPath;
        general["single_file_output"] = config.singleFileOutput;
        general["low_memory_mode"] = config.lowMemoryMode;
        general["output_worker_threads"] = static_cast<int64_t>(config.outputWorkerThreads);
        general["patch_syscalls"] = config.patchSyscalls;
        general["patch_cop0"] = config.patchCop0;
        general["patch_cache"] = config.patchCache;
        general["skip"] = config.skipFunctions;
        general["stubs"] = config.stubImplementations;
        general["entry_points"] = config.entryPointHints;
        data["general"] = general;

        if (!config.mmioByInstructionAddress.empty())
        {
            toml::table mmioTable;
            for (const auto &[instAddr, mmioAddr] : config.mmioByInstructionAddress)
            {
                std::ostringstream keyStream;
                keyStream << "0x" << std::hex << instAddr;
                std::ostringstream valStream;
                valStream << "0x" << std::hex << mmioAddr;
                mmioTable[keyStream.str()] = valStream.str();
            }
            data["mmio"] = mmioTable;
        }

        if (!config.jumpTables.empty())
        {
            toml::table jumpTables;
            toml::array tableArray;
            for (const auto &table : config.jumpTables)
            {
                toml::table tableNode;
                std::ostringstream addressStream;
                addressStream << "0x" << std::hex << table.address;
                tableNode["address"] = addressStream.str();
                tableNode["base_register"] = static_cast<int64_t>(table.baseRegister);

                toml::array entries;
                for (const auto &entry : table.entries)
                {
                    toml::table entryNode;
                    entryNode["index"] = static_cast<int64_t>(entry.index);
                    std::ostringstream targetStream;
                    targetStream << "0x" << std::hex << entry.target;
                    entryNode["target"] = targetStream.str();
                    entries.push_back(entryNode);
                }
                tableNode["entries"] = entries;
                tableArray.push_back(tableNode);
            }
            jumpTables["table"] = tableArray;
            data["jump_tables"] = jumpTables;
        }

        toml::table patches;
        toml::array instPatches;
        for (const auto &[addr, value] : config.patches)
        {
            std::ostringstream addrStream;
            addrStream << "0x" << std::hex << addr;

            toml::table p;
            p["address"] = addrStream.str();
            p["value"] = value;
            instPatches.push_back(p);
        }
        patches["instructions"] = instPatches;
        if (!config.codeSegments.empty())
        {
            const auto hex = [](uint32_t value)
            {
                std::ostringstream stream;
                stream << "0x" << std::hex << value;
                return stream.str();
            };
            toml::array codeSegments;
            for (const auto &segment : config.codeSegments)
            {
                toml::array words;
                for (uint32_t word : segment.words)
                {
                    words.push_back(hex(word));
                }
                toml::table node;
                node["address"] = hex(segment.address);
                node["words"] = words;
                codeSegments.push_back(node);
            }
            patches["code"] = codeSegments;
        }
        data["patches"] = patches;

        std::ofstream file(m_configPath);
        if (!file)
        {
            throw std::runtime_error("Failed to open file for writing: " + m_configPath);
        }

        file << data;
    }

} // namespace ps2recomp
