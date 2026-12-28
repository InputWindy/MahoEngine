// Copyright (c) 2026 Maho Engine contributors.
// Simple tools provider. Rebuild in key order instead of updating dense pages in place.
#include <Core/Module/Module.h>
#include <RenderScene/IRenderScene.h>

#include <algorithm>
#include <atomic>
#include <limits>
#include <map>
#include <set>
#include <thread>
#include <utility>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;

using FKey = std::pair<std::uint64_t, ERenderProxyKind>;

class FToolScene final : public IRenderScene
{
public:
    FToolScene(ESpaceDimType Dim, const std::atomic<bool>& Stop) : Dimension(Dim), Stopping(Stop) {}

    FRenderSceneSnapshot Snapshot() const noexcept override
    {
        return Driver == std::this_thread::get_id() ? Current : nullptr;
    }

private:
    bool ApplyUpdate(const FRenderSceneUpdate& Update, const FRenderSceneAllocator& Allocate) noexcept override
    try
    {
        if (Driver != std::this_thread::get_id() || Stopping.load() || !Update.Origin.IsFinite()) { return false; }
        if (Current && Update.Upserts.empty() && Update.Removals.empty() && Update.Origin == Current->Origin)
        {
            return true;
        }
        auto Next = Proxies;
        std::set<FKey> Seen;
        for (auto [Object, Kind] : Update.Removals)
        {
            const FKey Key{Object, Kind};
            if (!Seen.insert(Key).second || !Next.erase(Key)) { return false; }
        }
        for (const auto& Proxy : Update.Upserts)
        {
            FKey Key{Proxy.Object, Proxy.Key().Kind};
            if (!IsValidRenderProxy(Proxy) || !Seen.insert(Key).second) { return false; }
            Next.insert_or_assign(Key, Proxy);
        }
        if (Current && Current->Origin == Update.Origin && Proxies == Next) { return true; }
        if (Current && Current->Revision == std::numeric_limits<std::uint64_t>::max()) { return false; }
        auto Packet = Allocate.Packet();
        Packet->Dimension = Dimension;
        Packet->Origin = Update.Origin;
        Packet->Revision = Current ? Current->Revision + 1 : 1;
        std::shared_ptr<FRenderProxyPage> Page;
        for (const auto& Entry : Next)
        {
            if (!Page || Page->Proxies.size() == FRenderProxyPage::Capacity)
            {
                Page = Allocate.Page();
                Page->Proxies.reserve(FRenderProxyPage::Capacity);
                Packet->Pages.push_back(Page);
            }
            Page->Proxies.push_back(Entry.second);
        }
        if (Current)
        {
            // The tools backend publishes key order. Merge the sorted rows to
            // report all relocations, including untouched rows after an erase.
            std::vector<FRenderProxyChange> Changes;
            std::size_t I = 0, J = 0;
            const auto KeyAt = [](const FRenderScenePacket& Scene, std::size_t At)
            {
                const auto Key = Scene[At].Key();
                return FKey{Key.Object, Key.Kind};
            };
            while (I < Current->Size() || J < Packet->Size())
            {
                if (J == Packet->Size() || (I < Current->Size() && KeyAt(*Current, I) < KeyAt(*Packet, J)))
                {
                    Changes.push_back({(*Current)[I].Key(), I, FRenderProxyChange::Missing});
                    ++I;
                }
                else if (I == Current->Size() || KeyAt(*Packet, J) < KeyAt(*Current, I))
                {
                    Changes.push_back({(*Packet)[J].Key(), FRenderProxyChange::Missing, J});
                    ++J;
                }
                else
                {
                    if (I != J || (*Current)[I] != (*Packet)[J])
                    {
                        Changes.push_back({(*Packet)[J].Key(), I, J});
                    }
                    ++I;
                    ++J;
                }
            }
            FRenderScenePacket::SetChanges(Current, Packet, std::move(Changes));
        }
        Proxies.swap(Next);
        Current = std::move(Packet);
        return true;
    }
    catch (...) { return false; }

    ESpaceDimType Dimension;
    const std::atomic<bool>& Stopping;
    const std::thread::id Driver = std::this_thread::get_id();
    std::map<FKey, FRenderProxy> Proxies;
    FRenderSceneSnapshot Current;
};

class FToolModule final : public IModule, public IRenderSceneService
{
    bool Startup(FModuleContext& C) override
    {
        Driver = std::this_thread::get_id();
        return C.Services.Register<IRenderSceneService>(this);
    }
    void RequestStop(FModuleContext&) noexcept override { Stopping.store(true); }
    void Shutdown(FModuleContext& C) noexcept override
    {
        Instances.clear();
        try { (void)C.Services.Unregister<IRenderSceneService>(this); }
        catch (...) {}
    }
    IRenderScene* CreateScene(ESpaceDimType Dim) noexcept override
    {
        if (Driver != std::this_thread::get_id() || Stopping.load() || Dim > ESpaceDimType::Space3D) { return nullptr; }
        try { return Instances.emplace_back(std::make_unique<FToolScene>(Dim, Stopping)).get(); }
        catch (...) { return nullptr; }
    }
    void DestroyScene(IRenderScene* Scene) noexcept override
    {
        if (Driver != std::this_thread::get_id()) { return; }
        std::erase_if(Instances, [Scene](const auto& Value) { return Value.get() == Scene; });
    }

    std::thread::id Driver;
    std::atomic<bool> Stopping{false};
    std::vector<std::unique_ptr<FToolScene>> Instances;
};
} // namespace

MAHO_IMPLEMENT_MODULE(FToolModule, "RenderScene", nullptr)
