// Adapted from Maho2 GPUDriven and StreamingCore (73e19235e358).
// Copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace Maho::Streaming
{
// Parent UINT32_MAX pins the boundary of the page forest. Fold per-page
// demand in descending order, install ancestors before children and retain
// unused pages while budget permits. Failure preserves the caller's old cut.
[[nodiscard]] inline bool PlanPages(std::span<const std::uint32_t> Parents,
    std::span<const std::uint32_t> Hits, std::span<const std::uint32_t> Resident,
    std::uint32_t PageBudget, std::uint32_t InstallBudget, std::vector<std::uint32_t>& NextPages,
    std::span<const std::uint64_t> Costs = {}, std::uint64_t Available = UINT64_MAX)
{
    if (Parents.size() != Hits.size() || Parents.size() > UINT32_MAX) return false;
    if ((!Costs.empty() && (Costs.size() != Parents.size() || std::ranges::find(Costs, 0) != Costs.end()))
        || (Costs.empty() && !Parents.empty() && Available != UINT64_MAX)) return false;
    std::vector<bool> Active(Hits.size()), Retained(Hits.size());
    for (const auto Page : Resident)
    {
        if (Page >= Hits.size() || Active[Page]) return false;
        Active[Page] = true;
    }
    std::vector<std::uint32_t> Requested;
    std::vector<std::uint8_t> Depth(Hits.size());
    std::array<std::uint32_t, 32> Trail{};
    for (std::uint32_t I = 0; I < Hits.size(); ++I)
    {
        std::uint32_t Count = 0, P = I;
        while (P != UINT32_MAX)
        {
            if (P >= Hits.size()) return false;
            if (Depth[P]) break;
            if (Count == Trail.size()) return false;
            Trail[Count++] = P;
            P = Parents[P];
        }
        auto D = P == UINT32_MAX ? 0u : unsigned(Depth[P]);
        if (D + Count > Trail.size()) return false;
        while (Count) Depth[Trail[--Count]] = static_cast<std::uint8_t>(++D);
        if (Active[I] && Parents[I] != UINT32_MAX && !Active[Parents[I]]) return false;
        if (Hits[I] || Active[I]) Requested.push_back(I);
    }
    std::ranges::sort(Requested, [&](auto A, auto B)
    {
        if (Hits[A] != Hits[B]) return Hits[A] > Hits[B];
        if (Active[A] != Active[B]) return static_cast<bool>(Active[A]);
        return A < B;
    });

    std::vector<std::uint32_t> Next;
    std::array<std::uint32_t, 32> Chain{};
    for (auto Id : Requested)
    {
        if (Next.size() >= PageBudget) break;
        unsigned Count = 0;
        for (auto P = Id; P != UINT32_MAX && !Retained[P]; P = Parents[P])
        {
            if (Count == Chain.size()) return false;
            Chain[Count++] = P;
        }
        while (Count && Next.size() < PageBudget)
        {
            const auto P = Chain[--Count];
            const auto Cost = Costs.empty() ? 0ull : Costs[P];
            if (Cost > Available) break; // A child can never outlive this parent.
            if (!Active[P])
            {
                if (!InstallBudget) break;
                --InstallBudget;
            }
            Available -= Cost;
            Retained[P] = true;
            Next.push_back(P);
        }
    }
    NextPages = std::move(Next);
    return true;
}
} // namespace Maho::Streaming
