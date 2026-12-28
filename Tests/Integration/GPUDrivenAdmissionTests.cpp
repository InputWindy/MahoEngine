// Copyright (c) 2026 Maho Engine contributors.
#include "SceneBuffers.h"

#include <stdexcept>

void TestGPUDrivenAdmission(Maho::IRHI& Device)
{
    using namespace Maho;
    using GPUDriven::Private::FSceneBuffers;
    using GPUDriven::Private::FBuffer;
    const auto Require = [](bool Ok)
    {
        if (!Ok) throw std::runtime_error("GPUDriven scene buffer admission failure");
    };
    FRHIResourceInspectStats Before{}, After{};
    Device.GetResourceInspectStats(Before);
    const auto Allocate = [&](FBuffer& B, std::uint64_t Capacity)
    {
        B.Desc = {Capacity, ERHIBufferUsage::Storage, ERHIMemoryUsage::CpuToGpu, "Test.SceneAdmission"};
        B.Handle = Device.CreateBuffer(B.Desc);
        B.Owned = B.Handle.IsValid();
        Require(B.Owned);
    };
    auto Slot = std::make_shared<FSceneBuffers>();
    Slot->Device = &Device.ResourceAccess();
    Allocate(Slot->Vertices, 64);
    Allocate(Slot->Candidates, 64);
    Allocate(Slot->Rows, 64);
    const std::array<std::byte, 16> Data{std::byte{42}};

    // Two slots initially hold the same packet. Replacing one candidate
    // table leaves both slots reading the same vertex and material buffers.
    auto Original = Slot;
    auto Split = std::make_shared<FSceneBuffers>();
    Split->Device = Slot->Device;
    const auto Share = [](FBuffer& From, FBuffer& To)
    {
        if (!From.Readers) From.Readers = std::make_shared<FBuffer::FReaders>();
        To = From;
        To.Owned = false;
    };
    Share(Original->Vertices, Split->Vertices);
    Share(Original->Rows, Split->Rows);
    Allocate(Split->Candidates, 64);
    const std::array Edit{FRHIHostBufferWrite{Split->Candidates.Handle, Data, 0}};
    Require(FSceneBuffers::Admit<FSceneBuffers>(Slot, Split, nullptr, Edit));
    Split.reset();
    Require(Slot->Vertices.Shared() && Slot->Rows.Shared() && Original->Vertices.Owned);

    // Retire the original holder through a failed admission. Only the
    // candidate table is exclusive. Adopt must leave the shared handle alone.
    auto Failed = std::make_shared<FSceneBuffers>();
    Failed->Device = Slot->Device;
    Share(Original->Vertices, Failed->Vertices);
    Failed->Candidates = Original->Candidates;
    Failed->Candidates.Owned = false;
    const std::array Invalid{FRHIHostBufferWrite{Failed->Candidates.Handle, Data, 64}};
    Require(!FSceneBuffers::Admit(Original, Failed, Original.get(), Invalid));
    Require(!Original && Failed->Candidates.Owned && !Failed->Vertices.Owned && Failed->Vertices.Shared());
    Failed.reset();
    Require(!Slot->Vertices.Owned && Slot->Vertices.Readers.use_count() == 1
        && !Slot->Rows.Owned && Slot->Rows.Readers.use_count() == 1);
    Device.GetResourceInspectStats(After);
    Require(After.LiveBufferCount == Before.LiveBufferCount + 3);

    // Reproduce Plan's exclusive precondition for the vertex buffer. Leave
    // Rows as the sole non-owner reader: retiring this packet must free it.
    Slot->Vertices.Owned = true;
    Slot->Vertices.Readers.reset();
    auto Next = std::make_shared<FSceneBuffers>();
    Next->Device = &Device.ResourceAccess();
    Next->Vertices = Slot->Vertices;
    Next->Vertices.Owned = false;
    Allocate(Next->Candidates, 128);

    // First write goes to the old allocation. Reject the second write at
    // its end offset. A retry must not treat the partially written slot as
    // a cache hit. No fault injection hook or device wait is needed.
    std::array Writes{FRHIHostBufferWrite{Next->Vertices.Handle, Data, 0},
                      FRHIHostBufferWrite{Next->Candidates.Handle, Data, 128}};
    auto OtherSlot = Slot;
    Require(!FSceneBuffers::Admit(Slot, Next, Slot.get(), Writes));
    Require(OtherSlot == Slot && !Next->Vertices.Owned && Slot->Vertices.Owned);
    OtherSlot.reset();
    Require(!FSceneBuffers::Admit(Slot, Next, Slot.get(), Writes));
    Require(!Slot && Next->Vertices.Owned && Next->Candidates.Owned);
    Next.reset();
    Device.GetResourceInspectStats(After);
    Require(After.LiveBufferCount == Before.LiveBufferCount && After.LiveBufferBytes == Before.LiveBufferBytes);

    auto Retry = std::make_shared<FSceneBuffers>();
    Retry->Device = &Device.ResourceAccess();
    Allocate(Retry->Vertices, 64);
    Allocate(Retry->Candidates, 128);
    Writes[0].Buffer = Retry->Vertices.Handle;
    Writes[1] = {Retry->Candidates.Handle, Data, 112};
    Require(FSceneBuffers::Admit(Slot, Retry, Slot.get(), Writes));
    Require(Slot == Retry);
    Retry.reset();
    Slot.reset();
    Device.GetResourceInspectStats(After);
    Require(After.BufferCreates - Before.BufferCreates == 7 && After.LiveBufferCount == Before.LiveBufferCount
        && After.LiveBufferBytes == Before.LiveBufferBytes);
}
