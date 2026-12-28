// Copyright (c) 2026 Maho Engine contributors.
#include <Core/Module/Module.h>
#include <RenderScene/IRenderScene.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <limits>
#include <thread>
#include <unordered_map>
#include <utility>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;

struct FKeyHash
{
    std::size_t operator()(FRenderProxyKey Key) const noexcept
    {
        return FAssetGuid{Key.Object, static_cast<std::uint64_t>(Key.Kind)}.Hash();
    }
};

struct FLocation
{
    std::size_t Index;
    std::uint64_t Seen;
};
using FLocations = std::unordered_map<FRenderProxyKey, FLocation, FKeyHash>;

// Private working copy. Existing locations are committed only after all
// allocation and validation has succeeded. A failed attempt leaves its Seen
// stamps behind, but the following attempt always uses a fresh stamp.
class FBatch
{
public:
    FBatch(FLocations& InLocations, const FRenderSceneSnapshot& InCurrent,
        const FRenderSceneAllocator& InAllocator, std::uint64_t InStamp)
        : Locations(InLocations), Current(InCurrent), Allocator(InAllocator),
          Stamp(InStamp), Count(InLocations.size()) {}

    ~FBatch()
    {
        for (const auto& Key : Added) { Locations.erase(Key); }
    }

    bool Apply(const FRenderSceneUpdate& Update, ESpaceDimType Dimension, FRenderSceneSnapshot& Output)
    {
        if (!Update.Origin.IsFinite() || Update.Removals.size() > Count) { return false; }
        Holes.reserve(Update.Removals.size());
        Changes.reserve(Update.Removals.size());
        for (const auto Key : Update.Removals)
        {
            const auto It = Locations.find(Key);
            if (It == Locations.end() || It->second.Seen == Stamp) { return false; }
            It->second.Seen = Stamp;
            Holes.push_back(It->second.Index);
            Changes.push_back({Key, It->second.Index, FRenderProxyChange::Missing});
        }

        if (Locations.empty() && !Update.Upserts.empty())
        {
            Locations.reserve(Update.Upserts.size());
            Added.reserve(Update.Upserts.size());
        }
        auto Writes = Update.Upserts;
        if (Current && Holes.empty() && Writes.size() == Count && SameKeys(Writes))
        {
            // Stable full refresh. Matching the unique keys in order proves there
            // are no duplicates. Replace changed spans without per-object lookups.
            for (std::size_t I = 0; I < Current->Pages.size(); ++I)
            {
                const auto& Old = Current->Pages[I]->Proxies;
                const auto Rows = Writes.first(Old.size());
                const auto First = std::mismatch(Rows.begin(), Rows.end(), Old.begin()).first;
                if (First != Rows.end())
                {
                    if (!std::all_of(Rows.begin(), Rows.end(), IsValidRenderProxy)) { return false; }
                    for (auto J = static_cast<std::size_t>(First - Rows.begin()); J < Rows.size(); ++J)
                    {
                        if (Rows[J] == Old[J]) { continue; }
                        const auto Row = I * Capacity + J;
                        Changes.push_back({Rows[J].Key(), Row, Row});
                    }
                    Begin();
                    auto Page = Allocator.Page();
                    Page->Proxies.assign(Rows.begin(), Rows.end());
                    Next->Pages[I] = std::move(Page);
                }
                Writes = Writes.subspan(Old.size());
            }
        }
        for (const auto& P : Writes)
        {
            if (!IsValidRenderProxy(P)) { return false; }
            const auto Key = P.Key();
            const auto It = Locations.find(Key);
            if (It != Locations.end())
            {
                auto& Location = It->second;
                if (Location.Seen == Stamp) { return false; }
                Location.Seen = Stamp;
                if ((*Current)[Location.Index] != P) { Write(Location.Index, P, Location.Index); }
                continue;
            }

            // Reuse a vacated slot before growing. Record the key before the
            // allocation so even a failed insert cannot escape rollback.
            const auto Index = Holes.empty() ? Count++ : Holes.back();
            if (!Holes.empty()) { Holes.pop_back(); }
            Added.push_back(Key);
            Locations.emplace(Key, FLocation{Index, Stamp});
            Write(Index, P, FRenderProxyChange::Missing);
        }

        if (!Next && Current && Holes.empty() && Current->Origin == Update.Origin) { return true; }
        if (Current && Current->Revision == std::numeric_limits<std::uint64_t>::max()) { return false; }
        Begin();
        Next->Dimension = Dimension;
        Next->Origin = Update.Origin;
        Next->Revision = Current ? Current->Revision + 1 : 1;

        // Fill holes in the surviving prefix from live entries at the tail.
        // Sorting descending ensures each source is still inside the dense array.
        std::sort(Holes.begin(), Holes.end(), std::greater<>{});
        for (const auto Index : Holes)
        {
            --Count;
            if (Index != Count)
            {
                const auto& Source = (*Next)[Count];
                const auto Old = Locations.find(Source.Key())->second.Index;
                // An insertion may have reused a tail hole before compaction.
                const bool AddedHere = Old >= Current->Size() || (*Current)[Old].Key() != Source.Key();
                Write(Index, Source, AddedHere ? FRenderProxyChange::Missing : Old);
            }
        }
        if (!Holes.empty())
        {
            // A live row may have been updated and then moved several times.
            // Each vacated destination is written once. Only its last position
            // survives in the dense prefix, with its original Before index.
            std::erase_if(Changes, [this](const FRenderProxyChange& Row)
            {
                return !Row.IsRemoval() && Row.After >= Count;
            });
        }
        const auto PageCount = Count / Capacity + (Count % Capacity != 0);
        Next->Pages.resize(PageCount);
        if (Count % Capacity && Next->Pages.back()->Proxies.size() != Count % Capacity)
        {
            EditPage(PageCount - 1).Proxies.resize(Count % Capacity);
        }

        if (Current) { FRenderScenePacket::SetChanges(Current, Next, std::move(Changes)); }

        // No allocation or user code after this point.
        for (const auto Index : Holes)
        {
            if (Index < Count) { Locations.find((*Next)[Index].Key())->second.Index = Index; }
        }
        for (const auto Key : Update.Removals) { Locations.erase(Key); }
        Added.clear();
        Output = std::move(Next);
        return true;
    }

private:
    static constexpr std::size_t Capacity = FRenderProxyPage::Capacity;

    bool SameKeys(std::span<const FRenderProxy> Values) const noexcept
    {
        for (const auto& Page : Current->Pages)
        {
            for (const auto& P : Page->Proxies)
            {
                if (P.Key() != Values.front().Key()) { return false; }
                Values = Values.subspan(1);
            }
        }
        return true;
    }

    void Begin()
    {
        if (Next) { return; }
        Next = Allocator.Packet();
        if (Current) { Next->Pages = Current->Pages; }
        Edits.resize(Next->Pages.size());
    }

    FRenderProxyPage& EditPage(std::size_t Page)
    {
        if (Page < Edits.size() && Edits[Page]) { return *Edits[Page]; }
        auto Copy = Allocator.Page();
        Copy->Proxies.reserve(Capacity);
        if (Page == Next->Pages.size())
        {
            Edits.push_back(Copy.get());
            Next->Pages.push_back(std::move(Copy));
        }
        else
        {
            Copy->Proxies = Next->Pages[Page]->Proxies;
            Edits[Page] = Copy.get();
            Next->Pages[Page] = std::move(Copy);
        }
        return *Edits[Page];
    }

    void Write(std::size_t Index, const FRenderProxy& P, std::size_t Before)
    {
        Begin();
        if (Current) { Changes.push_back({P.Key(), Before, Index}); }
        auto& Values = EditPage(Index / Capacity).Proxies;
        if (Index % Capacity == Values.size()) { Values.push_back(P); }
        else { Values[Index % Capacity] = P; }
    }

    FLocations& Locations;
    const FRenderSceneSnapshot& Current;
    const FRenderSceneAllocator& Allocator;
    std::uint64_t Stamp;
    std::size_t Count;
    std::vector<FRenderProxyKey> Added;
    std::vector<std::size_t> Holes;
    std::vector<FRenderProxyChange> Changes;
    std::shared_ptr<FRenderScenePacket> Next;
    std::vector<FRenderProxyPage*> Edits;
};

class FScene final : public IRenderScene
{
public:
    FScene(ESpaceDimType InDimension, const std::atomic<bool>& InStopping)
        : Dimension(InDimension), Stopping(InStopping) {}

    FRenderSceneSnapshot Snapshot() const noexcept override
    {
        return Driver == std::this_thread::get_id() ? Current : nullptr;
    }

private:
    bool ApplyUpdate(const FRenderSceneUpdate& Update, const FRenderSceneAllocator& Allocator) noexcept override
    {
        if (Driver != std::this_thread::get_id() || Stopping.load()) { return false; }
        if (Current && Update.Upserts.empty() && Update.Removals.empty() && Current->Origin == Update.Origin)
        {
            return true;
        }
        if (++Stamp == 0)
        {
            for (auto& Entry : Locations) { Entry.second.Seen = 0; }
            ++Stamp;
        }
        try
        {
            FBatch Batch(Locations, Current, Allocator, Stamp);
            return Batch.Apply(Update, Dimension, Current);
        }
        catch (...) { return false; }
    }

    const ESpaceDimType Dimension;
    const std::atomic<bool>& Stopping;
    const std::thread::id Driver = std::this_thread::get_id();
    std::uint64_t Stamp = 0;
    FLocations Locations;
    FRenderSceneSnapshot Current;
};

class FRenderSceneModule final : public IModule, public IRenderSceneService
{
public:
    bool Startup(FModuleContext& Context) override
    {
        Driver = std::this_thread::get_id();
        return Context.Services.Register<IRenderSceneService>(this);
    }

    void RequestStop(FModuleContext&) noexcept override { Stopping.store(true); }

    void Shutdown(FModuleContext& Context) noexcept override
    {
        Scenes.clear();
        try { (void)Context.Services.Unregister<IRenderSceneService>(this); }
        catch (...) {}
    }

    IRenderScene* CreateScene(ESpaceDimType Dimension) noexcept override
    {
        if (Driver != std::this_thread::get_id() || Stopping.load() || Dimension > ESpaceDimType::Space3D)
        {
            return nullptr;
        }
        try { return Scenes.emplace_back(std::make_unique<FScene>(Dimension, Stopping)).get(); }
        catch (...) { return nullptr; }
    }

    void DestroyScene(IRenderScene* Scene) noexcept override
    {
        if (Driver != std::this_thread::get_id()) { return; }
        std::erase_if(Scenes, [Scene](const auto& Entry) { return Entry.get() == Scene; });
    }

private:
    std::thread::id Driver;
    std::atomic<bool> Stopping{false};
    std::vector<std::unique_ptr<FScene>> Scenes;
};
} // namespace

MAHO_IMPLEMENT_MODULE(FRenderSceneModule, "RenderScene", nullptr)
