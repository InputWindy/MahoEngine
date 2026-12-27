// Copyright (c) 2026 Maho Engine contributors.
#include <StreamingCore/InstanceTable.h>
#include <StreamingCore/PageAllocator.h>
#include <StreamingCore/Residency.h>
#include <StreamingCore/StreamingFeedback.h>
#include <cstdio>
#include <limits>
#include <numeric>

#define VERIFY(Expr) do { if (!(Expr)) { std::fprintf(stderr, "StreamingCore %d: %s\n", __LINE__, #Expr); return 1; } } while (false)

#include "StreamingPageTests.h"

int main()
{
    VERIFY(TestPageContracts());
    using namespace Maho::Streaming;
    FBinaryHeapPageAllocator Heap;
    Heap.Initialize(32);
    for (std::uint32_t I = 0; I < 32; ++I)
    {
        const auto Page = Heap.Allocate(I % 4, 1, I);
        VERIFY(Page < 32 && Heap.LockPage(Page));
    }
    VERIFY(Heap.GetLivePageCount() == 32 && Heap.GetLockedPageCount() == 32);
    VERIFY(Heap.Allocate(0, 1000, 1) == KPageAllocatorInvalidPage);
    VERIFY(Heap.UnlockPage(7, 1001) && Heap.Free(7));
    // A released physical page still observes Maho2's in-flight hysteresis.
    VERIFY(!Heap.Free(7) && Heap.Allocate(3, 1016, 9) == KPageAllocatorInvalidPage);
    VERIFY(Heap.Allocate(3, 1017, 9) == 7);

    FCompactLruPagePool Lru;
    Lru.Initialize(128);
    for (unsigned I = 0; I != 128; ++I) VERIFY(Lru.Allocate() < 128);
    VERIFY(Lru.GetLivePageCount() == 128);
    TUniquePageList<64, 128> Requests;
    for (unsigned I = 0; I < 128; ++I)
        VERIFY(Requests.AddWithParentClosure(3, I, 1));
    VERIFY(Requests.GetNumPages() == 2 && Requests.Find(3)->MaxPriority == 127 && Requests.Find(1));
    for (unsigned I = 4; I < 66; ++I) VERIFY(Requests.Add(I, 3));
    VERIFY(!Requests.Add(1000, 1) && Requests.GetOverflowCount() == 1);

    std::vector<std::uint32_t> Pages;
    constexpr std::array Parents{UINT32_MAX, 0u, 0u, 2u};
    constexpr std::array Counts{0u, 3u, 0u, 4u};
    VERIFY(PlanPages(Parents, Counts, {}, 3, 2, Pages));
    VERIFY((Pages == std::vector<std::uint32_t>{0, 2}));
    VERIFY(PlanPages(Parents, Counts, Pages, 3, 1, Pages));
    VERIFY((Pages == std::vector<std::uint32_t>{0, 2, 3}));
    constexpr std::array Cyclic{1u, 2u, 0u, 0u};
    VERIFY(!PlanPages(Cyclic, Counts, {}, 1, 1, Pages) && Pages.size() == 3);
    VERIFY(!PlanPages(Parents, Counts, std::array{3u}, 2, 2, Pages));

    constexpr std::array<std::uint64_t,4> Costs{1, 1, 10, 1};
    VERIFY(PlanPages(Parents, Counts, {}, 4, 4, Pages, Costs, 3));
    VERIFY((Pages == std::vector<std::uint32_t>{0, 1}));
    VERIFY(!PlanPages(Parents, Counts, {}, 4, 4, Pages, std::span(Costs).first(2), 5));

    FUnifiedInstanceTable Table;
    VERIFY(!Table.GetBounds({}) && !Table.GetMeta({0, 1}) && !Table.GetCustomData({}));
    Table.Reserve(4);
    std::vector<FUnifiedInstanceHandle> Handles;
    FUnifiedInstanceDesc Desc{};
    Desc.VertexFactoryType = 1u << KUnifiedVertexFactoryTypeNumBits;
    VERIFY(!Table.AddInstance(Desc).IsValid());
    Desc = {};
    Desc.MaterialInstanceId = 1u << KUnifiedMaterialIdNumBits;
    VERIFY(!Table.AddInstance(Desc).IsValid());
    Desc = {};
    Desc.NanoMeshAssetId = 1u << KUnifiedNanoMeshAssetIdNumBits;
    VERIFY(!Table.AddInstance(Desc).IsValid());
    Desc = {};
    Desc.SdfAssetId = 1u << KUnifiedSdfAssetIdNumBits;
    VERIFY(!Table.AddInstance(Desc).IsValid());
    Desc = {};
    for (unsigned I = 0; I < 8192; ++I)
    {
        Desc.Center[0] = float(I);
        Handles.push_back(Table.AddInstance(Desc));
        VERIFY(Handles.back().IsValid());
    }
    Table.Reserve(16);
    VERIFY(Table.GetLiveCount() == Handles.size());
    Table.ClearDirty();
    for (auto H : Handles)
    {
        VERIFY(Table.UpdateInstance(H, Desc) && Table.UpdateInstance(H, Desc));
    }
    std::vector<FUnifiedInstanceScatterRowGpu> Rows;
    VERIFY(Table.BuildScatterRows(Rows) == Handles.size());
    const auto Old = Handles.front();
    VERIFY(Table.RemoveInstance(Old) && !Table.UpdateInstance(Old, Desc));
    VERIFY(!Table.GetBounds(Old) && !Table.GetMeta(Old) && !Table.GetCustomData(Old));
    auto New = Table.AddInstance(Desc);
    VERIFY(Table.GetBounds(New) && Table.GetMeta(New) && Table.GetCustomData(New) && !Table.GetBounds(Old));
    VERIFY(Old.Index == New.Index && Old.Generation != New.Generation);
    Desc.Radius = std::numeric_limits<float>::infinity();
    VERIFY(!Table.UpdateInstance(New, Desc));
    return 0;
}
