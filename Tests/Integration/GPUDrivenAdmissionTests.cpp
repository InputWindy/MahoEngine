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
    auto Next = std::make_shared<FSceneBuffers>();
    Next->Device = &Device.ResourceAccess();
    Next->Vertices = Slot->Vertices;
    Next->Vertices.Owned = false;
    Allocate(Next->Candidates, 128);

    // First write goes to the old allocation. Reject the second write at
    // its end offset. A retry must not treat the partially written slot as
    // a cache hit. No fault injection hook or device wait is needed.
    const std::array<std::byte, 16> Data{std::byte{42}};
    std::array Writes{FRHIHostBufferWrite{Next->Vertices.Handle, Data, 0},
                      FRHIHostBufferWrite{Next->Candidates.Handle, Data, 128}};
    auto OtherSlot = Slot;
    Require(!FSceneBuffers::Admit(Slot, Next, Slot.get(), Writes));
    Require(OtherSlot == Slot && !Next->Vertices.Owned && Slot->Vertices.Owned);
    OtherSlot.reset();
    Require(!FSceneBuffers::Admit(Slot, Next, Slot.get(), Writes));
    Require(!Slot && Next->Vertices.Owned && Next->Candidates.Owned);
    Next.reset();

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
    Require(After.BufferCreates - Before.BufferCreates == 5 && After.LiveBufferCount == Before.LiveBufferCount
        && After.LiveBufferBytes == Before.LiveBufferBytes);
}
