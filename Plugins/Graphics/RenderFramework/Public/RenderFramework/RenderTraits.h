// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Compile-time render traits (`TRenderTraits<Profile>`) and runtime hardware capability
///        negotiation (`FResolvedRenderCaps`) for `TRenderFramework<Profile, TTraits>`.
///
/// Design:
///   - Splits render configuration strictly into:
///       1. Compile-time plugin pruning & frame conventions (`TRenderTraits<Profile>`) evaluated
///          with `if constexpr` so unselected mechanisms (`Material`, `ShaderCompiler`, `WindowSurface`)
///          are never acquired, instantiated, or linked into the binary (aligns 1:1 with R1-12).
///       2. Runtime hardware negotiation (`bRequire*` hard gates vs `bPrefer*` soft preferences)
///          intersected once at `Initialize()` against `IRHI::GetCapabilities()` to yield an
///          immutable `FResolvedRenderCaps`.
///   - Zero hard-coded render stages (`ERenderStage`), zero built-in shaders, and zero scene/mesh
///     data models. Projects declare any pipeline-specific toggles on their own `TRenderTraits`
///     specializations and compose concrete `IRenderFeature`s on top of `IRDGBuilder`.
#pragma once

#include <RHI/IRHI.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace Maho
{

/// @brief Built-in canonical render profiles. Projects may ALSO pass their own enum values to
///        `TRenderFramework<MyProject::EMyRenderProfile::StylizedToon>` without touching engine headers.
enum class ERenderProfile : std::uint16_t
{
    HeadlessCompute = 0, ///< RHI + RDG only (no WindowSurface, no Material, no ShaderCompiler)
    Canvas2D        = 1, ///< RHI + RDG + Material; 2D / UI oriented, no depth, prefers direct swapchain
    MobileForward3D = 2, ///< RHI + RDG + Material; Reverse-Z Forward 3D, prefers TBDR transient & direct swapchain
    DesktopDeferred = 3, ///< RHI + RDG + Material; HDR FP16 + Reverse-Z, prefers Bindless & AsyncCompute
};

/// @brief Default compile-time render traits. Specialize for `<Profile>` in engine or project code.
template <auto Profile>
struct TRenderTraits
{
    // ── 1. Compile-time plugin pruning (aligns 1:1 with `maho_link_plugins`) ──────────────────────
    static constexpr bool bUseWindowSurface  = true;
    static constexpr bool bUseMaterial       = true;
    static constexpr bool bUseShaderCompiler = false;

    // ── 2. Frame & surface conventions ────────────────────────────────────────────────────────────
    static constexpr std::size_t     DefaultFramesInFlight = 2;
    static constexpr bool            bUseReverseZ          = true;
    static constexpr ERHIFormat      ColorFormat           = ERHIFormat::R8G8B8A8_UNorm;
    static constexpr ERHIFormat      DepthFormat           = ERHIFormat::D32_SFloat;
    static constexpr ERHISampleCount SampleCount           = ERHISampleCount::Count1;
    static constexpr bool            bUseGpuTimings        = false;

    // ── 3. Hardware capability requirements (fail-fast in Initialize if unsatisfied) ──────────────
    static constexpr bool bRequireBindless          = false;
    static constexpr bool bRequireTimelineSemaphore = false;
    static constexpr bool bRequireAsyncCompute      = false;
    static constexpr bool bRequireMultiDrawIndirect = false;
    static constexpr bool bRequireMeshShaders       = false;
    static constexpr bool bRequireRayTracing        = false;

    // ── 4. Hardware capability preferences (intersected with IRHI::GetCapabilities at startup) ────
    static constexpr bool bPreferBindless           = false;
    static constexpr bool bPreferAsyncCompute       = false;
    static constexpr bool bPreferDirectSwapchain    = true;
    static constexpr bool bPreferTileTransient      = false;
    static constexpr bool bPreferMultiDrawIndirect  = false;
    static constexpr bool bPreferMeshShaders        = false;
    static constexpr bool bPreferRayTracing         = false;
};

// ── Built-in Canonical Preset Specializations (R1-3 Zero-Config Defaults) ─────────────────────────

/// @brief Pure headless compute / baking profile: RHI + RDG only (ZERO Window, ZERO Material, ZERO ShaderCompiler).
template <>
struct TRenderTraits<ERenderProfile::HeadlessCompute>
{
    static constexpr bool            bUseWindowSurface         = false;
    static constexpr bool            bUseMaterial              = false;
    static constexpr bool            bUseShaderCompiler        = false;
    static constexpr std::size_t     DefaultFramesInFlight     = 2;
    static constexpr bool            bUseReverseZ              = false;
    static constexpr ERHIFormat      ColorFormat               = ERHIFormat::R8G8B8A8_UNorm;
    static constexpr ERHIFormat      DepthFormat               = ERHIFormat::Unknown;
    static constexpr ERHISampleCount SampleCount               = ERHISampleCount::Count1;
    static constexpr bool            bUseGpuTimings            = false;
    static constexpr bool            bRequireBindless          = false;
    static constexpr bool            bRequireTimelineSemaphore = false;
    static constexpr bool            bRequireAsyncCompute      = false;
    static constexpr bool            bRequireMultiDrawIndirect = false;
    static constexpr bool            bRequireMeshShaders       = false;
    static constexpr bool            bRequireRayTracing        = false;
    static constexpr bool            bPreferBindless           = false;
    static constexpr bool            bPreferAsyncCompute       = true;
    static constexpr bool            bPreferDirectSwapchain    = false;
    static constexpr bool            bPreferTileTransient      = false;
    static constexpr bool            bPreferMultiDrawIndirect  = false;
    static constexpr bool            bPreferMeshShaders        = false;
    static constexpr bool            bPreferRayTracing         = false;
};

/// @brief 2D / Canvas / Declarative UI profile: RHI + RDG + Material, no depth buffer, direct swapchain preferred.
template <>
struct TRenderTraits<ERenderProfile::Canvas2D>
{
    static constexpr bool            bUseWindowSurface         = true;
    static constexpr bool            bUseMaterial              = true;
    static constexpr bool            bUseShaderCompiler        = false;
    static constexpr std::size_t     DefaultFramesInFlight     = 2;
    static constexpr bool            bUseReverseZ              = false;
    static constexpr ERHIFormat      ColorFormat               = ERHIFormat::R8G8B8A8_UNorm;
    static constexpr ERHIFormat      DepthFormat               = ERHIFormat::Unknown;
    static constexpr ERHISampleCount SampleCount               = ERHISampleCount::Count1;
    static constexpr bool            bUseGpuTimings            = false;
    static constexpr bool            bRequireBindless          = false;
    static constexpr bool            bRequireTimelineSemaphore = false;
    static constexpr bool            bRequireAsyncCompute      = false;
    static constexpr bool            bRequireMultiDrawIndirect = false;
    static constexpr bool            bRequireMeshShaders       = false;
    static constexpr bool            bRequireRayTracing        = false;
    static constexpr bool            bPreferBindless           = false;
    static constexpr bool            bPreferAsyncCompute       = false;
    static constexpr bool            bPreferDirectSwapchain    = true;
    static constexpr bool            bPreferTileTransient      = true;
    static constexpr bool            bPreferMultiDrawIndirect  = false;
    static constexpr bool            bPreferMeshShaders        = false;
    static constexpr bool            bPreferRayTracing         = false;
};

/// @brief Mobile Forward 3D profile: Reverse-Z + Depth, prefers TBDR on-chip transient & direct swapchain.
template <>
struct TRenderTraits<ERenderProfile::MobileForward3D>
{
    static constexpr bool            bUseWindowSurface         = true;
    static constexpr bool            bUseMaterial              = true;
    static constexpr bool            bUseShaderCompiler        = false;
    static constexpr std::size_t     DefaultFramesInFlight     = 2;
    static constexpr bool            bUseReverseZ              = true;
    static constexpr ERHIFormat      ColorFormat               = ERHIFormat::R8G8B8A8_UNorm;
    static constexpr ERHIFormat      DepthFormat               = ERHIFormat::D32_SFloat;
    static constexpr ERHISampleCount SampleCount               = ERHISampleCount::Count1;
    static constexpr bool            bUseGpuTimings            = false;
    static constexpr bool            bRequireBindless          = false;
    static constexpr bool            bRequireTimelineSemaphore = false;
    static constexpr bool            bRequireAsyncCompute      = false;
    static constexpr bool            bRequireMultiDrawIndirect = false;
    static constexpr bool            bRequireMeshShaders       = false;
    static constexpr bool            bRequireRayTracing        = false;
    static constexpr bool            bPreferBindless           = false;
    static constexpr bool            bPreferAsyncCompute       = false;
    static constexpr bool            bPreferDirectSwapchain    = true;
    static constexpr bool            bPreferTileTransient      = true;
    static constexpr bool            bPreferMultiDrawIndirect  = false;
    static constexpr bool            bPreferMeshShaders        = false;
    static constexpr bool            bPreferRayTracing         = false;
};

/// @brief Desktop Deferred / GPU-driven 3D profile: HDR FP16 + Reverse-Z, prefers Bindless, AsyncCompute & MDI.
template <>
struct TRenderTraits<ERenderProfile::DesktopDeferred>
{
    static constexpr bool            bUseWindowSurface         = true;
    static constexpr bool            bUseMaterial              = true;
    static constexpr bool            bUseShaderCompiler        = false;
    static constexpr std::size_t     DefaultFramesInFlight     = 2;
    static constexpr bool            bUseReverseZ              = true;
    static constexpr ERHIFormat      ColorFormat               = ERHIFormat::R16G16B16A16_SFloat;
    static constexpr ERHIFormat      DepthFormat               = ERHIFormat::D32_SFloat;
    static constexpr ERHISampleCount SampleCount               = ERHISampleCount::Count1;
    static constexpr bool            bUseGpuTimings            = true;
    static constexpr bool            bRequireBindless          = false;
    static constexpr bool            bRequireTimelineSemaphore = false;
    static constexpr bool            bRequireAsyncCompute      = false;
    static constexpr bool            bRequireMultiDrawIndirect = false;
    static constexpr bool            bRequireMeshShaders       = false;
    static constexpr bool            bRequireRayTracing        = false;
    static constexpr bool            bPreferBindless           = true;
    static constexpr bool            bPreferAsyncCompute       = true;
    static constexpr bool            bPreferDirectSwapchain    = false;
    static constexpr bool            bPreferTileTransient      = false;
    static constexpr bool            bPreferMultiDrawIndirect  = true;
    static constexpr bool            bPreferMeshShaders        = false;
    static constexpr bool            bPreferRayTracing         = false;
};

/// @brief Immutable result of intersecting compile-time `TRenderTraits` with runtime `FRHICapabilities`.
///        Every `IRenderFeature` reads this single resolved struct rather than repeating ad-hoc checks.
struct FResolvedRenderCaps
{
    FRHICapabilities Raw{};

    bool            bHardwareSatisfiesRequirements = true;
    bool            bBindlessActive                = false;
    bool            bAsyncComputeActive            = false;
    bool            bDirectSwapchainActive         = false;
    bool            bTileTransientActive           = false;
    bool            bMultiDrawIndirectActive       = false;
    bool            bMeshShadersActive             = false;
    bool            bRayTracingActive              = false;
    bool            bReverseZ                      = true;
    ERHIFormat      ColorFormat                    = ERHIFormat::R8G8B8A8_UNorm;
    ERHIFormat      DepthFormat                    = ERHIFormat::Unknown;
    ERHISampleCount EffectiveSampleCount           = ERHISampleCount::Count1;
    std::string     FailureReason;
};

/// @brief Resolves `TTraits x FRHICapabilities` into `FResolvedRenderCaps`.
template <typename TTraits>
[[nodiscard]] inline FResolvedRenderCaps ResolveRenderCaps(
    const FRHICapabilities& DeviceCaps, bool bHasPresentationSurface)
{
    FResolvedRenderCaps Out{};
    Out.Raw         = DeviceCaps;
    Out.bReverseZ   = TTraits::bUseReverseZ;
    Out.ColorFormat = TTraits::ColorFormat;
    Out.DepthFormat = TTraits::DepthFormat;

    const auto AppendFailure = [&](const char* ReqName)
    {
        Out.bHardwareSatisfiesRequirements = false;
        if (!Out.FailureReason.empty())
        {
            Out.FailureReason += "; ";
        }
        Out.FailureReason += "Missing required GPU capability: ";
        Out.FailureReason += ReqName;
    };

    if constexpr (TTraits::bRequireBindless)
    {
        if (!DeviceCaps.bBindless) { AppendFailure("Bindless"); }
    }
    if constexpr (TTraits::bRequireTimelineSemaphore)
    {
        if (!DeviceCaps.bTimelineSemaphore) { AppendFailure("TimelineSemaphore"); }
    }
    if constexpr (TTraits::bRequireAsyncCompute)
    {
        if (!DeviceCaps.bHasDedicatedAsyncComputeQueue) { AppendFailure("DedicatedAsyncComputeQueue"); }
    }
    if constexpr (TTraits::bRequireMultiDrawIndirect)
    {
        if (!DeviceCaps.bMultiDrawIndirect) { AppendFailure("MultiDrawIndirect"); }
    }
    if constexpr (TTraits::bRequireMeshShaders)
    {
        if (!DeviceCaps.bMeshShaders) { AppendFailure("MeshShaders"); }
    }
    if constexpr (TTraits::bRequireRayTracing)
    {
        if (!DeviceCaps.bRayTracing) { AppendFailure("RayTracing"); }
    }

    // Effective active paths: enabled when either required or preferred AND supported by the live GPU.
    Out.bBindlessActive          = (TTraits::bRequireBindless || TTraits::bPreferBindless) && DeviceCaps.bBindless;
    Out.bAsyncComputeActive      = (TTraits::bRequireAsyncCompute || TTraits::bPreferAsyncCompute)
        && DeviceCaps.bHasDedicatedAsyncComputeQueue && DeviceCaps.bTimelineSemaphore;
    Out.bDirectSwapchainActive   = TTraits::bUseWindowSurface && TTraits::bPreferDirectSwapchain
        && bHasPresentationSurface && DeviceCaps.bSupportsDirectSwapchainRender;
    Out.bTileTransientActive     = TTraits::bPreferTileTransient
        && (DeviceCaps.bSupportsLazilyAllocatedMemory || DeviceCaps.bPreferTileBasedRendering);
    Out.bMultiDrawIndirectActive = (TTraits::bRequireMultiDrawIndirect || TTraits::bPreferMultiDrawIndirect)
        && DeviceCaps.bMultiDrawIndirect;
    Out.bMeshShadersActive       = (TTraits::bRequireMeshShaders || TTraits::bPreferMeshShaders)
        && DeviceCaps.bMeshShaders;
    Out.bRayTracingActive        = (TTraits::bRequireRayTracing || TTraits::bPreferRayTracing)
        && DeviceCaps.bRayTracing;

    // Clamp requested MSAA sample count down to highest supported power-of-two sample count.
    const std::uint32_t Mask      = (DeviceCaps.SupportedSampleCountsMask != 0u) ? DeviceCaps.SupportedSampleCountsMask : 1u;
    std::uint32_t       Requested = static_cast<std::uint32_t>(TTraits::SampleCount);
    while (Requested > 1u && (Mask & Requested) == 0u)
    {
        Requested >>= 1u;
    }
    switch (Requested)
    {
    case 8u:  Out.EffectiveSampleCount = ERHISampleCount::Count8; break;
    case 4u:  Out.EffectiveSampleCount = ERHISampleCount::Count4; break;
    case 2u:  Out.EffectiveSampleCount = ERHISampleCount::Count2; break;
    default:  Out.EffectiveSampleCount = ERHISampleCount::Count1; break;
    }

    return Out;
}

} // namespace Maho
