// Copyright (c) 2026 Maho Engine contributors.
#pragma once

[[nodiscard]] static bool TestPageContracts()
{
    using namespace Maho::Streaming;
    FBinaryHeapPageAllocator Heap;
    if (Heap.GetPageRecord(0) || !Heap.Validate()) return false;
    Heap.Initialize(1, 2);
    const auto End = std::numeric_limits<std::uint64_t>::max();
    if (Heap.GetPageRecord(1) || Heap.Allocate(0, End-3, 7) != 0
        || Heap.Allocate(0, End-1) != KPageAllocatorInvalidPage
        || Heap.Allocate(0, End, 8) != 0 || Heap.GetPageRecord(0)->OwnerId != 8
        || Heap.Allocate(0, End) != KPageAllocatorInvalidPage || !Heap.Validate()) return false;

    // Compare high-epoch deterministic eviction against a linear oracle.
    constexpr unsigned N = 53;
    Heap.Initialize(N, 0);
    std::array<std::uint64_t,N> Last{};
    std::array<unsigned,N> Mip{};
    for (unsigned I=0; I<N; ++I)
    {
        Last[I] = (1ull<<59)-1;
        Mip[I] = I%5;
        if (Heap.Allocate(Mip[I],Last[I]) != I) return false;
    }
    for (unsigned I=0; I<4096; ++I)
    {
        const auto Epoch = (1ull<<59) + I;
        const auto Touched = (I*41u)%N;
        Last[Touched] = Epoch;
        Mip[Touched] = (I>>1u)%7u;
        Heap.Touch(Touched, Epoch, Mip[Touched]);
        unsigned Least = 0;
        for (unsigned J=1; J<N; ++J)
            if (Last[J]<Last[Least] || (Last[J]==Last[Least] && Mip[J]<Mip[Least])) Least = J;
        Last[Least] = Epoch;
        Mip[Least] = (I>>3u)%9u;
        if (Heap.Allocate(Mip[Least],Epoch) != Least || !Heap.Validate()) return false;
    }
    if (!Heap.LockPage(1) || !Heap.SetPinnedRoot(1,true) || !Heap.Validate()
        || !Heap.UnlockPage(1,End) || !Heap.Validate() || !Heap.SetPinnedRoot(1,false)
        || !Heap.Validate()) return false;

    FCompactLruPagePool Pool;
    Pool.Initialize(3);
    // Internal compaction preserves the referenced bits until CompactLRU.
    for (unsigned I=0; I<65536; ++I) Pool.Touch(I%3);
    if (!Pool.Validate() || Pool.GetMaxObservedLength()>6 || Pool.Allocate()!=KPageAllocatorInvalidPage
        || Pool.CompactLRU()!=3 || Pool.Allocate()!=1 || Pool.Allocate()!=2 || Pool.Allocate()!=0
        || Pool.AllocateFresh()!=3 || Pool.GetPageCount()!=4 || !Pool.Validate()) return false;
    if (!Pool.Free(3) || Pool.Free(3) || Pool.GetStats().FreePages!=1 || !Pool.Validate()) return false;
    try { Pool.Initialize(KCompactLruIndexNone); return false; }
    catch (const std::length_error&) {}
    if (!Pool.Validate() || Pool.CompactLRU()!=1 || Pool.Allocate()!=3) return false;

    TUniquePageList<4,4> Requests;
    if (!Requests.Add(5,1) || !Requests.Add(6,9) || !Requests.Add(7,9)) return false;
    if (Requests.AddWithParentClosure(8,100,10) || Requests.Find(8) || Requests.Find(10)
        || Requests.GetNumPages()!=3 || Requests.GetTotalHits()!=3 || Requests.GetOverflowCount()!=1)
        return false;
    if (!Requests.AddWithParentClosureThreadSafe(8,99,5) || Requests.GetNumPages()!=4) return false;
    if (Requests.AddWithParentClosureThreadSafe(8,999,11) || Requests.GetTotalHits()!=5
        || Requests.Find(8)->MaxPriority!=99 || Requests.Add(KUniquePageInvalid,1)) return false;
    std::array<std::uint32_t,3> Order{};
    if (Requests.BuildSortedOrder(Order)!=3 || Order!=std::array{0u,3u,1u}) return false;
    if (!Requests.AddWithParentClosure(8,101,5) || Requests.GetTotalHits()!=7) return false;

    FStreamingSortKeyInput Input{};
    Input.bLocked = Input.bStreaming = Input.bInvalidate = true;
    Input.ProducerPriority = 5;
    Input.HitCount = 33;
    Input.MipLevel = 3;
    Input.ResourceId = 7;
    const auto Key = MakeStreamingSortKey(Input);
    const auto Fields = UnpackStreamingSortKey(Key.Packed);
    if (!Fields.bLocked || !Fields.bStreaming || !Fields.bInvalidate
        || Fields.ProducerPriority!=5 || Fields.PagePriority!=132) return false;
    Input.ResourceId = 8;
    if (!IsStreamingSortKeyBefore(Key,MakeStreamingSortKey(Input))) return false;
    Input.HitCount = Input.MipLevel = UINT32_MAX;
    const auto Highest = MakeStreamingSortKey(Input);
    if (!IsStreamingSortKeyBefore(Highest,Key)
        || UnpackStreamingSortKey(Highest.Packed).PagePriority!=KStreamingSortKeyPagePriorityMask) return false;
    static_assert(MakeStreamingRequest(3,KStreamingResourceIdMask,KStreamingMaxPageStart,1,1).IsValid());
    static_assert(!MakeStreamingRequest(4,0,0,1,1).IsValid());
    static_assert(!MakeStreamingRequest(0,KStreamingResourceIdMask+1,0,1,1).IsValid());
    static_assert(!MakeStreamingRequest(0,0,KStreamingMaxPageStart+1,1,1).IsValid());
    static_assert(!MakeStreamingRequest(0,0,0,KStreamingMaxPagesPerRequest+2,1).IsValid());
    return true;
}
