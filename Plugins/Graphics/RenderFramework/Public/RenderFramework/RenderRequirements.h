// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RHI/IRHI.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace Maho
{
// Minimum contract for one selected implementation. False / zero / unknown
// means no restriction. A profile preference alone never satisfies a demand.
// Per-graph inputs and limits that depend on actual data stay with the producer.
struct FRenderRequirements
{
    bool Material = false;
    bool ShaderCompiler = false;
    bool WindowSurface = false;
    bool Bindless = false;
    bool MultiDrawIndirect = false;
    bool AsyncCompute = false;
    bool MeshShaders = false;
    bool RayTracing = false;
    bool DrawIndirectCount = false;
    bool DrawIndirectFirstInstance = false;
    bool ShaderBufferInt64Atomics = false;
    bool ExtendedStorageImageFormats = false;
    bool DirectSwapchain = false;
    bool DepthAttachment = false;
    bool ReadOnlyDepthAttachment = false;
    std::optional<bool> ReverseZ{};
    ERHIFormat DepthFormat = ERHIFormat::Unknown;
    std::optional<ERHISampleCount> SampleCount{};
    ERHIShaderFormat ShaderFormat = ERHIShaderFormat::Unknown;
    std::uint32_t MinIndirectDrawCount = 0;
    std::uint32_t MinVertexClipDistances = 0;
    std::uint32_t MinTextureDimension2D = 0;
    std::uint32_t MinColorAttachments = 0;
    std::uint32_t MinPushConstantBytes = 0;
    std::uint32_t MinBindlessTextures = 0;
    // Per-axis maxima may come from different kernels. Declare the maximum
    // actual group product separately. Ordinary compute needs no async queue.
    std::uint32_t MinComputeWorkGroupInvocations = 0;
    std::array<std::uint32_t, 3> MinComputeWorkGroupSize{};
    std::array<std::uint32_t, 3> MinComputeWorkGroupCount{};
    std::uint64_t MinUniformBufferRange = 0;
    std::uint64_t MinStorageBufferRange = 0;

    template<class TPolicy>
    [[nodiscard]] constexpr bool FitsBuild() const noexcept
    {
        return (!Material || TPolicy::bUseMaterial) && (!ShaderCompiler || TPolicy::bUseShaderCompiler)
            && (!(WindowSurface || DirectSwapchain) || TPolicy::bUseWindowSurface);
    }
};

// Combine the contracts of the code paths actually compiled together.
// Equal conventions must agree. Incompatible combinations are ill-formed,
// even on hardware that happens to support both formats separately.
[[nodiscard]] consteval FRenderRequirements CombineRenderRequirements(
    FRenderRequirements A, const FRenderRequirements& B)
{
    const auto Convention = [](auto& Lhs, auto Rhs, auto Unspecified)
    {
        if (Rhs == Unspecified) return;
        if (Lhs != Unspecified && Lhs != Rhs) throw "Conflicting render conventions";
        Lhs = Rhs;
    };
    Convention(A.ReverseZ, B.ReverseZ, std::nullopt);
    Convention(A.SampleCount, B.SampleCount, std::nullopt);
    Convention(A.ShaderFormat, B.ShaderFormat, ERHIShaderFormat::Unknown);
    Convention(A.DepthFormat, B.DepthFormat, ERHIFormat::Unknown);
    A.Material |= B.Material;
    A.ShaderCompiler |= B.ShaderCompiler;
    A.WindowSurface |= B.WindowSurface;
    A.Bindless |= B.Bindless;
    A.MultiDrawIndirect |= B.MultiDrawIndirect;
    A.AsyncCompute |= B.AsyncCompute;
    A.MeshShaders |= B.MeshShaders;
    A.RayTracing |= B.RayTracing;
    A.DrawIndirectCount |= B.DrawIndirectCount;
    A.DrawIndirectFirstInstance |= B.DrawIndirectFirstInstance;
    A.ShaderBufferInt64Atomics |= B.ShaderBufferInt64Atomics;
    A.ExtendedStorageImageFormats |= B.ExtendedStorageImageFormats;
    A.DirectSwapchain |= B.DirectSwapchain;
    A.DepthAttachment |= B.DepthAttachment;
    A.ReadOnlyDepthAttachment |= B.ReadOnlyDepthAttachment;
    A.MinIndirectDrawCount = std::max(A.MinIndirectDrawCount, B.MinIndirectDrawCount);
    A.MinVertexClipDistances = std::max(A.MinVertexClipDistances, B.MinVertexClipDistances);
    A.MinTextureDimension2D = std::max(A.MinTextureDimension2D, B.MinTextureDimension2D);
    A.MinColorAttachments = std::max(A.MinColorAttachments, B.MinColorAttachments);
    A.MinPushConstantBytes = std::max(A.MinPushConstantBytes, B.MinPushConstantBytes);
    A.MinBindlessTextures = std::max(A.MinBindlessTextures, B.MinBindlessTextures);
    A.MinComputeWorkGroupInvocations = std::max(A.MinComputeWorkGroupInvocations, B.MinComputeWorkGroupInvocations);
    A.MinUniformBufferRange = std::max(A.MinUniformBufferRange, B.MinUniformBufferRange);
    A.MinStorageBufferRange = std::max(A.MinStorageBufferRange, B.MinStorageBufferRange);
    for (std::size_t I = 0; I < 3; ++I)
    {
        A.MinComputeWorkGroupSize[I] = std::max(A.MinComputeWorkGroupSize[I], B.MinComputeWorkGroupSize[I]);
        A.MinComputeWorkGroupCount[I] = std::max(A.MinComputeWorkGroupCount[I], B.MinComputeWorkGroupCount[I]);
    }
    return A;
}

/// @brief Immutable result of intersecting compile-time `TPolicy` x runtime `FRenderDeviceProfile`
///        x live `FRHICapabilities`. Every `IRenderFeature` reads this single resolved struct.
struct FResolvedRenderCaps
{
    FRHICapabilities Raw{};

    std::string     ActiveTierName                 = "Default";
    bool            bHardwareSatisfiesRequirements = true;
    bool            bUseMaterial                  = false;
    bool            bUseShaderCompiler            = false;
    bool            bUseWindowSurface             = false; ///< Compiled in and a live presentation surface exists.
    bool            bBindlessActive                = false;
    /// @brief Limits RDG queue assignment for every frame driven by this framework.
    bool            bAsyncComputeActive            = false;
    bool            bDirectSwapchainActive         = false;
    bool            bTileTransientActive           = false;
    bool            bMultiDrawIndirectActive       = false;
    bool            bMeshShadersActive             = false;
    bool            bRayTracingActive              = false;
    bool            bUseGpuTimingsActive           = false;
    bool            bReverseZ                      = true;
    ERHIFormat      ColorFormat                    = ERHIFormat::R8G8B8A8_UNorm;
    ERHIFormat      DepthFormat                    = ERHIFormat::Unknown;
    ERHISampleCount EffectiveSampleCount           = ERHISampleCount::Count1;
    std::string     FailureReason;
};

// Use the same check at startup, dynamic insertion and explicit enable.
// Missing is replaced on every call. A successful check allocates nothing.
// This function never probes a device, changes policy or selects an alternative.
[[nodiscard]] inline bool CheckRenderRequirements(const FRenderRequirements& R,
    const FResolvedRenderCaps& Caps, std::string* Missing = nullptr)
{
    if (Missing) Missing->clear();
    bool Compatible = true;
    const auto Report = [&](std::string_view Name, std::string_view Reason)
    {
        Compatible = false;
        if (!Missing) return;
        if (!Missing->empty()) *Missing += ", ";
        Missing->append(Name);
        *Missing += ' ';
        Missing->append(Reason);
    };
    const auto Require = [&](bool Needed, bool Available, std::string_view Name, bool Active = true)
    {
        if (!Needed) return;
        if (!Available) Report(Name, "unsupported");
        else if (!Active) Report(Name, "disabled by policy");
    };
    const auto Minimum = [&](std::uint64_t Needed, std::uint64_t Available, std::string_view Name)
    {
        if (Needed <= Available) return;
        Report(Name, "requires");
        if (Missing) *Missing += " >= " + std::to_string(Needed) + " (available " + std::to_string(Available) + ")";
    };

    if (R.Material && !Caps.bUseMaterial) Report("Material", "not compiled in");
    if (R.ShaderCompiler && !Caps.bUseShaderCompiler) Report("ShaderCompiler", "not compiled in");
    if ((R.WindowSurface || R.DirectSwapchain) && !Caps.bUseWindowSurface)
        Report("WindowSurface", "unavailable");
    const auto& D = Caps.Raw;
    Require(R.Bindless || R.MinBindlessTextures, D.bBindless, "Bindless", Caps.bBindlessActive);
    Require(R.MultiDrawIndirect || R.MinIndirectDrawCount > 1, D.bMultiDrawIndirect, "MultiDrawIndirect", Caps.bMultiDrawIndirectActive);
    Require(R.AsyncCompute, D.bSupportsAsyncComputeBatches, "AsyncComputeBatches", Caps.bAsyncComputeActive);
    Require(R.MeshShaders, D.bMeshShaders, "MeshShaders", Caps.bMeshShadersActive);
    Require(R.RayTracing, D.bRayTracing, "RayTracing", Caps.bRayTracingActive);
    Require(R.DrawIndirectCount, D.bDrawIndirectCount, "DrawIndirectCount");
    Require(R.DrawIndirectFirstInstance, D.bDrawIndirectFirstInstance, "DrawIndirectFirstInstance");
    Require(R.ShaderBufferInt64Atomics, D.bShaderBufferInt64Atomics, "ShaderBufferInt64Atomics");
    Require(R.ReadOnlyDepthAttachment, D.bReadOnlyDepthAttachment, "ReadOnlyDepthAttachment");
    Require(R.ExtendedStorageImageFormats, D.bExtendedStorageImageFormats, "ExtendedStorageImageFormats");
    Require(R.DirectSwapchain, D.bSupportsDirectSwapchainRender, "DirectSwapchain", Caps.bDirectSwapchainActive);
    if (R.ReverseZ && *R.ReverseZ != Caps.bReverseZ)
        Report("ReverseZ", *R.ReverseZ ? "requires reverse depth" : "requires forward depth");
    if ((R.DepthAttachment || R.ReadOnlyDepthAttachment) && !IsDepthFormat(Caps.DepthFormat))
        Report("DepthFormat", "requires a depth attachment");
    if (R.DepthFormat != ERHIFormat::Unknown && R.DepthFormat != Caps.DepthFormat)
        Report("DepthFormat", "does not match the active profile");
    if (R.SampleCount && *R.SampleCount != Caps.EffectiveSampleCount)
        Report("SampleCount", "does not match the active profile");
    if (R.ShaderFormat != ERHIShaderFormat::Unknown && R.ShaderFormat != D.ShaderFormat)
        Report("ShaderFormat", "unsupported");
    Minimum(R.MinIndirectDrawCount, D.MaxIndirectDrawCount, "MaxIndirectDrawCount");
    Minimum(R.MinVertexClipDistances, D.MaxVertexClipDistances, "MaxVertexClipDistances");
    Minimum(R.MinTextureDimension2D, D.MaxTextureDimension2D, "MaxTextureDimension2D");
    Minimum(R.MinColorAttachments, D.MaxColorAttachments, "MaxColorAttachments");
    Minimum(R.MinPushConstantBytes, D.MaxPushConstantBytes, "MaxPushConstantBytes");
    Minimum(R.MinBindlessTextures, D.MaxBindlessTextures, "MaxBindlessTextures");
    Minimum(R.MinComputeWorkGroupInvocations, D.MaxComputeWorkGroupInvocations, "MaxComputeWorkGroupInvocations");
    constexpr std::string_view Size[] = {"MaxComputeWorkGroupSize[0]", "MaxComputeWorkGroupSize[1]", "MaxComputeWorkGroupSize[2]"};
    constexpr std::string_view Count[] = {"MaxComputeWorkGroupCount[0]", "MaxComputeWorkGroupCount[1]", "MaxComputeWorkGroupCount[2]"};
    for (std::size_t I = 0; I < 3; ++I)
    {
        Minimum(R.MinComputeWorkGroupSize[I], D.MaxComputeWorkGroupSize[I], Size[I]);
        Minimum(R.MinComputeWorkGroupCount[I], D.MaxComputeWorkGroupCount[I], Count[I]);
    }
    Minimum(R.MinUniformBufferRange, D.MaxUniformBufferRange, "MaxUniformBufferRange");
    Minimum(R.MinStorageBufferRange, D.MaxStorageBufferRange, "MaxStorageBufferRange");
    return Compatible;
}
} // namespace Maho
