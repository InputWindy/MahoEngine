// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeDunes/Dunes.h>
#include <memory>
#include <span>

namespace Maho::ComputeDunes
{
struct FGrain
{
    float X{}, Y{}, Z{}, Size{}; // metres. Size is diameter.
    bool operator==(const FGrain&) const = default;
};

// Submit the newly completed field and the forcing that produced it.
// Identical retries are idempotent. Conflicting or skipped steps are rejected.
class FDust final
{
public:
    FDust();
    ~FDust();
    FDust(const FDust&) = delete;
    FDust& operator=(const FDust&) = delete;
    [[nodiscard]] bool Advance(const FField& After, const FForcing& Input);
    // A fresh instance accepts step one only. Joining a later world requires
    // a continuous window that reconstructs the supplied field exactly.
    [[nodiscard]] bool Restore(const FReplayWindow& History, const FField& Current);
    // Copy the rows into a render snapshot before advancing again.
    [[nodiscard]] std::span<const FGrain> Grains() const noexcept;
private:
    [[nodiscard]] bool Integrate(const FField& After, const FForcing& Input);
    struct FImpl;
    std::unique_ptr<FImpl> Impl;
};
}
