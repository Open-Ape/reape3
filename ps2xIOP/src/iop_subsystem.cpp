#include "ps2x/iop/iop_subsystem.h"

#include "iop_service.h"
#include "ps2x/iop/legacy_card.h"
#include "iop_module_manager.h"
#include "emulator/iop_emulator.h"
#include "module_factories.h"
#include "ps2x/iop/ps2_path.h"

#include <algorithm>
#include <cstdlib>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ps2x::iop
{
    class IopSubsystem::Impl
    {
    public:
        explicit Impl(IopHost &hostRef)
            : host(hostRef),
              emulator(hostRef)
        {
#ifdef REAPE3_DEV_LEGACY_MC
            if (legacyCardEnabled())
                coreServices.emplace_back(detail::createMcservService(host));
#endif
            coreServices.emplace_back(detail::createDbcmanService(host));
            coreServices.emplace_back(detail::createLibSdService(host));
            refreshServiceModuleKeys();
            rebuildRoutes();
        }

        bool serviceActive(const detail::IopService &service) const
        {
            return moduleManager.isLoaded(service.moduleAliases());
        }

        void refreshServiceModuleKeys()
        {
            std::vector<std::string> keys;
            for (const auto &service : coreServices)
            {
                for (std::string_view alias : service->moduleAliases())
                    keys.emplace_back(alias);
            }
            moduleManager.setServiceModuleKeys(std::move(keys));
        }

        void rebuildRoutes()
        {
            routes.clear();
            lastError.clear();
            for (const auto &service : coreServices)
            {
                if (!serviceActive(*service))
                    continue;
                for (const uint32_t sid : service->sids())
                {
                    if (!routes.emplace(sid, service.get()).second)
                    {
                        std::ostringstream out;
                        out << "duplicate IOP SID 0x" << std::hex << sid << " in core services";
                        lastError = out.str();
                        routes.clear();
                        return;
                    }
                }
            }
        }

        // Only the explicit developer comparison build can register this service.
        detail::IopService *hostMemoryCardService(uint32_t sid) const
        {
            constexpr uint32_t kMcservSid = 0x80000400u;
            constexpr uint32_t kMcservDev9Sid = 0x80000480u;
            if (!legacyCardEnabled() || (sid != kMcservSid && sid != kMcservDev9Sid) || !emulator.hasRpcServer(sid))
                return nullptr;
            for (const auto &service : coreServices)
            {
                const auto sids = service->sids();
                if (std::find(sids.begin(), sids.end(), sid) == sids.end())
                    continue;
                return service.get();
            }
            return nullptr;
        }

        void logHostMemoryCardOnce()
        {
            if (hostMemoryCardLogged)
                return;
            hostMemoryCardLogged = true;
            host.log(LogLevel::Info,
                     "[IOP:HLE] developer comparison using legacy host-folder memory card");
        }

        void recordLoadOutcome(std::string_view path, bool hle)
        {
            constexpr size_t maxOutcomes = 32u;
            if (loadOutcomes.size() >= maxOutcomes || !loggedLoadPaths.emplace(path).second)
                return;
            std::string message = hle ? "[IOP:HLE] fallback module='" : "[IOP:load-failed] module='";
            message.append(path);
            message += hle ? "' physical IRX unavailable; using registered HLE provider"
                           : "' no HLE provider accepted the module; physical IRX was not loaded";
            loadOutcomes.push_back(message);
            host.log(hle ? LogLevel::Info : LogLevel::Warning, message);
        }

        std::vector<uint8_t> resident;

        bool startResident()
        {
            if (resident.empty())
                return true;
            const auto size = static_cast<uint32_t>(resident.size());
            const auto staging = emulator.allocateMemoryHigh(size, 16);
            if (!staging)
                return false;
            const bool copied = emulator.writeMemory(staging, resident.data(), size);
            const auto loaded = copied ? emulator.loadModuleIopBuffer(staging, nullptr, 0) : ModuleLoadResult{};
            (void)emulator.freeMemory(staging);
            return loaded.moduleId > 0 && loaded.startResult == 0;
        }

        IopHost &host;
        detail::ServiceList coreServices;
        std::unordered_map<uint32_t, detail::IopService *> routes;
        std::vector<std::string> loadOutcomes;
        std::unordered_set<std::string> loggedLoadPaths;
        std::string lastError;
        bool hostMemoryCardLogged = false;
        detail::IopModuleManager moduleManager;
        detail::IopEmulator emulator;
    };

    IopSubsystem::IopSubsystem(IopHost &host)
        : m_impl(std::make_unique<Impl>(host))
    {
    }

    IopSubsystem::~IopSubsystem() = default;
    IopSubsystem::IopSubsystem(IopSubsystem &&) noexcept = default;
    IopSubsystem &IopSubsystem::operator=(IopSubsystem &&) noexcept = default;

    bool IopSubsystem::setResident(std::vector<uint8_t> image)
    {
        if (image.size() > 0x200000 || (!image.empty() && !m_impl->resident.empty()))
            return false;
        m_impl->resident = std::move(image);
        if (m_impl->startResident())
            return true;
        m_impl->resident.clear();
        return false;
    }

    void IopSubsystem::mountCard(unsigned slot, CardStore *store) noexcept
    {
        m_impl->emulator.mountCard(slot, store);
    }

    void IopSubsystem::reset()
    {
        m_impl->moduleManager.reset();
        m_impl->loadOutcomes.clear();
        m_impl->loggedLoadPaths.clear();
        m_impl->hostMemoryCardLogged = false;
        for (auto &service : m_impl->coreServices)
        {
            if (service)
            {
                service->reset();
            }
        }
        m_impl->emulator.reset();
        if (!m_impl->startResident())
        {
            m_impl->host.log(LogLevel::Error, "[IOP] resident failed to restart, ejecting media");
            for (unsigned slot = 0; slot < 2; ++slot)
                mountCard(slot, nullptr);
        }
        m_impl->refreshServiceModuleKeys();
        m_impl->rebuildRoutes();
    }

    ModuleLoadResult IopSubsystem::loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
    {
        const ParsedPs2Path parsed = parsePs2Path(path);
        if (!parsed)
            return {true, -1, -1};

        if (parsed.device != Ps2PathDevice::Rom0)
        {
            ModuleLoadResult physical = m_impl->emulator.loadModule(path, arguments, argumentSize);
            if (physical.moduleId > 0)
            {
                m_impl->moduleManager.observePhysicalLoad(physical.moduleId, path);
                m_impl->rebuildRoutes();
                return physical;
            }
        }

        ModuleLoadResult hle = m_impl->moduleManager.loadHle(path);
        if (hle.moduleId > 0)
        {
            m_impl->rebuildRoutes();
            if (parsed.device != Ps2PathDevice::Rom0)
                m_impl->recordLoadOutcome(path, true);
        }
        else
        {
            m_impl->recordLoadOutcome(path, false);
        }
        return hle;
    }

    ModuleLoadResult IopSubsystem::loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
    {
        return m_impl->emulator.loadModuleBuffer(guestAddress, arguments, argumentSize);
    }

    bool IopSubsystem::stopModule(int32_t moduleId, int32_t *result)
    {
        if (m_impl->moduleManager.stopHle(moduleId, result))
        {
            m_impl->rebuildRoutes();
            return true;
        }
        if (!m_impl->emulator.stopModule(moduleId, result))
            return false;
        m_impl->moduleManager.observePhysicalStop(moduleId);
        m_impl->rebuildRoutes();
        return true;
    }

    void IopSubsystem::runEeCycles(uint64_t eeCycles) noexcept
    {
        m_impl->emulator.runEeCycles(eeCycles);
    }

    RpcAbi IopSubsystem::selectRpcAbi(const RpcAbiRequest &request) const
    {
        for (const auto &service : m_impl->coreServices)
        {
            if (service && m_impl->serviceActive(*service))
            {
                const RpcAbi selected = service->selectRpcAbi(request);
                if (selected != RpcAbi::RuntimeDefault)
                {
                    return selected;
                }
            }
        }
        return RpcAbi::RuntimeDefault;
    }

    bool IopSubsystem::canBindRpc(uint32_t sid) const noexcept
    {
        if (m_impl->routes.find(sid) != m_impl->routes.end())
        {
            return true;
        }
        return m_impl->emulator.hasRpcServer(sid);
    }

    RpcResult IopSubsystem::handleRpc(const RpcRequest &request)
    {
        if (detail::IopService *card = m_impl->hostMemoryCardService(request.sid))
        {
            m_impl->logHostMemoryCardOnce();
            return card->handleRpc(request);
        }

        const auto route = m_impl->routes.find(request.sid);
        detail::IopService *hle = route != m_impl->routes.end() ? route->second : nullptr;

        RpcResult emulated = m_impl->emulator.handleRpc(request);
        if (emulated.handled || !hle)
        {
            return emulated;
        }
        return hle->handleRpc(request);
    }

    RpcResult IopSubsystem::handleRpcFromIopBuffer(const RpcRequest &request, uint32_t source)
    {
        // This is a physical-IOP transport path, not an HLE success fallback.
        return m_impl->emulator.handleRpcFromIopBuffer(request, source);
    }

    bool IopSubsystem::hasEmulatedRpcServer(uint32_t sid) const noexcept
    {
        // A memory-card SID taken over by the host-folder card must go through handleRpc (EE-buffer
        // packets), not through the physical server's IOP-buffer transport.
        if (m_impl->hostMemoryCardService(sid))
            return false;
        return m_impl->emulator.hasRpcServer(sid);
    }

    void IopSubsystem::onSifTransfer(const SifTransfer &transfer)
    {
        for (auto &service : m_impl->coreServices)
        {
            if (service && m_impl->serviceActive(*service))
            {
                service->onSifTransfer(transfer);
            }
        }
        m_impl->emulator.onSifTransfer(transfer);
    }

    uint32_t IopSubsystem::allocateMemoryHigh(uint32_t size, uint32_t alignment)
    {
        return m_impl->emulator.allocateMemoryHigh(size,alignment);
    }

    bool IopSubsystem::receiveSifCommand(const void *packet, size_t size)
    {
        return m_impl->emulator.receiveSifCommand(packet,size);
    }

    ModuleLoadResult IopSubsystem::loadModuleIopBuffer(uint32_t address, const void *arguments, uint32_t argumentSize)
    {
        return m_impl->emulator.loadModuleIopBuffer(address,arguments,argumentSize);
    }

    uint32_t IopSubsystem::allocateMemory(uint32_t size, uint32_t alignment)
    {
        return m_impl->emulator.allocateMemory(size, alignment);
    }

    bool IopSubsystem::freeMemory(uint32_t address)
    {
        return m_impl->emulator.freeMemory(address);
    }

    bool IopSubsystem::readMemory(uint32_t address, void *destination, size_t size) const
    {
        return m_impl->emulator.readMemory(address, destination, size);
    }

    bool IopSubsystem::writeMemory(uint32_t address, const void *source, size_t size)
    {
        return m_impl->emulator.writeMemory(address, source, size);
    }

    bool IopSubsystem::zeroMemory(uint32_t address, size_t size)
    {
        return m_impl->emulator.zeroMemory(address, size);
    }

    bool IopSubsystem::isMemoryRange(uint32_t address, size_t size) const
    {
        return m_impl->emulator.isMemoryRange(address, size);
    }

    std::vector<std::string> IopSubsystem::debugThreadReport() const
    {
        return m_impl->emulator.threadReport();
    }

    DebugSnapshot IopSubsystem::debugSnapshot() const
    {
        DebugSnapshot snapshot;
        snapshot.emulatorCycles = m_impl->emulator.cycles();
        snapshot.emulatorInstructions = m_impl->emulator.instructions();
        snapshot.emulatorLoadedModules = m_impl->emulator.loadedModuleCount();
        snapshot.emulatorThreads = m_impl->emulator.threadCount();
        snapshot.emulatorRpcServers = m_impl->emulator.rpcServerCount();
        snapshot.diagnostics = m_impl->loadOutcomes;
        if (!m_impl->lastError.empty())
        {
            snapshot.diagnostics.push_back(m_impl->lastError);
        }

        for (const auto &service : m_impl->coreServices)
        {
            DebugService row;
            row.name = service->name();
            row.sids.assign(service->sids().begin(), service->sids().end());
            row.active = m_impl->serviceActive(*service);
            service->appendDebugMetrics(row.metrics);
            snapshot.services.push_back(std::move(row));
        }
        return snapshot;
    }
}
