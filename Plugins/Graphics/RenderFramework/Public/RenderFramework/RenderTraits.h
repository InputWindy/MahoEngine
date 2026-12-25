// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief VCGLib / VCLib-inspired two-tier Render Policy assembly (`FEmptyRenderPolicy` +
///        `TComposeRenderPolicy<...>` + build-macro mixins + runtime OCF `FRenderDeviceProfile`)
///        and hardware capability negotiation (`FResolvedRenderCaps`) for `TRenderFramework`.
///
/// Architectural Model (Two-Tier Horizontal / Vertical Split):
///   1. Compile-Time Horizontal Layer (Platform / Build-Target Macro Assembly):
///        - Projects do NOT have to lock into one engine-wide preset `TRenderTraits<Profile>`.
///        - Start from `FEmptyRenderPolicy` and linearly compose Mixin layers via
///          `TComposeRenderPolicy<Mixins...>` (zero vtable, static shadowing, VCGLib derivation-chain
///          philosophy) selected by platform / target build macros (`MAHO_PLATFORM_*`,
///          `MAHO_BUILD_DEVELOPMENT` / `MAHO_BUILD_SHIPPING`, or project CMake defines).
///        - Controls binary pruning (`bUseWindowSurface`, `bUseMaterial`, `bUseShaderCompiler`),
///          pipeline conventions (`bUseReverseZ`, default surface formats), and inline frame-loop
///          orchestration hooks (`OnBeginFrameInline`, `OnBeforeRecordInline`, `OnAfterSubmitInline`)
///          so each shipping target compiles its own zero-overhead specialized frame pipeline.
///   2. Runtime Vertical / OCF Layer (`FRenderDeviceProfile`):
///        - Per-device tier overrides within the SAME platform binary (e.g., Android Low/Mid/High or
///          PC Medium/Ultra): `ColorFormat`, `DepthFormat`, `SampleCount`, `FramesInFlight`,
///          `bUseGpuTimings`, `bRequire*`, `bPrefer*`, and optional feature-enable toggles.
///        - Defaults initialize directly from the compile-time Policy (zero-config R1-3), while
///          allowing runtime tier tables / settings to override or toggle optional paths without
///          instantiating redundant `TRenderFramework` template clones per device tier.
///   3. Backward Compatibility:
///        - `TRenderTraits<Profile>` and built-in `ERenderProfile` presets remain first-class and
///          compose seamlessly on top of `FEmptyRenderPolicy`.
#pragma once

#include <Core/Base/Platform.h>
#include <RHI/IRHI.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>

namespace Maho
{

// ── 1. Platform / Build-Target Macro Convenience Classification ──────────────────────────────────

#if !defined(MAHO_RENDER_TARGET_MOBILE)
#  if MAHO_PLATFORM_ANDROID || MAHO_PLATFORM_IOS
#    define MAHO_RENDER_TARGET_MOBILE 1
#  else
#    define MAHO_RENDER_TARGET_MOBILE 0
#  endif
#endif

#if !defined(MAHO_RENDER_TARGET_DESKTOP)
#  if MAHO_PLATFORM_WINDOWS || MAHO_PLATFORM_MACOS || MAHO_PLATFORM_LINUX
#    define MAHO_RENDER_TARGET_DESKTOP 1
#  else
#    define MAHO_RENDER_TARGET_DESKTOP 0
#  endif
#endif

// ── 2. VCGLib-Style EmptyCore + Linear Mixin Derivation Chain ────────────────────────────────────

/// @brief Base contract for compile-time render policies (VCGLib `EmptyCore` analogue).
///        Every policy field has a safe zero-config default; mixins selectively shadow only the
///        fields or inline pipeline hooks they specialize, with ZERO virtual functions.
struct FEmptyRenderPolicy
{
    // ── Compile-time plugin pruning (aligns 1:1 with `maho_link_plugins`, R1-12) ──────────────────
    static constexpr bool bUseWindowSurface  = true;
    static constexpr bool bUseMaterial       = true;
    static constexpr bool bUseShaderCompiler = false;

    // ── Default frame & surface conventions (overridable at runtime via FRenderDeviceProfile) ─────
    static constexpr std::size_t     DefaultFramesInFlight = 2;
    static constexpr bool            bUseReverseZ          = true;
    static constexpr ERHIFormat      ColorFormat           = ERHIFormat::R8G8B8A8_UNorm;
    static constexpr ERHIFormat      DepthFormat           = ERHIFormat::D32_SFloat;
    static constexpr ERHISampleCount SampleCount           = ERHISampleCount::Count1;
    static constexpr bool            bUseGpuTimings        = false;

    // ── Default hardware capability gates & preferences ───────────────────────────────────────────
    static constexpr bool bRequireBindless          = false;
    static constexpr bool bRequireTimelineSemaphore = false;
    static constexpr bool bRequireAsyncCompute      = false;
    static constexpr bool bRequireMultiDrawIndirect = false;
    static constexpr bool bRequireMeshShaders       = false;
    static constexpr bool bRequireRayTracing        = false;

    static constexpr bool bPreferBindless           = false;
    static constexpr bool bPreferAsyncCompute       = false;
    static constexpr bool bPreferDirectSwapchain    = true;
    static constexpr bool bPreferTileTransient      = false;
    static constexpr bool bPreferMultiDrawIndirect  = false;
    static constexpr bool bPreferMeshShaders        = false;
    static constexpr bool bPreferRayTracing         = false;

    // ── Inline main-flow orchestration hooks (zero virtual dispatch; compiled inline into RenderFrame)
    static constexpr bool bHasInlineFrameHooks = false;
};

namespace Detail
{

template <typename TBase, template <typename> class... TMixins>
struct TApplyPolicyChain
{
    using Type = TBase;
};

template <typename TBase, template <typename> class TFirst, template <typename> class... TRest>
struct TApplyPolicyChain<TBase, TFirst, TRest...>
{
    using Type = typename TApplyPolicyChain<TFirst<TBase>, TRest...>::Type;
};

template <typename T, typename = void>
struct THasPolicyInlineHooks : std::false_type {};

template <typename T>
struct THasPolicyInlineHooks<T, std::void_t<decltype(T::bHasInlineFrameHooks)>>
    : std::bool_constant<T::bHasInlineFrameHooks> {};

} // namespace Detail

/// @brief Linearly composes render policy mixins on top of `FEmptyRenderPolicy`:
///        `using MyPolicy = TComposeRenderPolicy<FHeadlessPolicyMixin, FNoMaterialMixin, ...>;`
///        Later mixins shadow earlier mixins (zero vtable, zero runtime indirection).
template <template <typename> class... TMixins>
using TComposeRenderPolicy = typename Detail::TApplyPolicyChain<FEmptyRenderPolicy, TMixins...>::Type;

/// @brief Linearly composes additional mixins on top of an existing base policy `TBase`.
template <typename TBase, template <typename> class... TMixins>
using TExtendRenderPolicy = typename Detail::TApplyPolicyChain<TBase, TMixins...>::Type;

// ── 3. Composable Compile-Time Policy Mixins (Select via Platform / Target Build Macros) ─────────

namespace RenderPolicyMixins
{

/// @brief Disables window presentation surface (headless compute / baking / CI test targets).
template <typename TBase>
struct THeadlessSurface : TBase
{
    static constexpr bool bUseWindowSurface      = false;
    static constexpr bool bPreferDirectSwapchain = false;
};

/// @brief Enables window presentation surface.
template <typename TBase>
struct TWindowedSurface : TBase
{
    static constexpr bool bUseWindowSurface = true;
};

/// @brief Compiles out `IMaterialService` (2D sprites, pure RDG compute, lightweight RTS).
template <typename TBase>
struct TPruneMaterial : TBase
{
    static constexpr bool bUseMaterial = false;
};

/// @brief Links and acquires `IMaterialService`.
template <typename TBase>
struct TEnableMaterial : TBase
{
    static constexpr bool bUseMaterial = true;
};

/// @brief Links and acquires runtime `IShaderCompiler` (typically Development or live authoring builds).
template <typename TBase>
struct TEnableShaderCompiler : TBase
{
    static constexpr bool bUseShaderCompiler = true;
};

/// @brief Compiles out runtime `IShaderCompiler` (typically Shipping precompiled shader builds).
template <typename TBase>
struct TPruneShaderCompiler : TBase
{
    static constexpr bool bUseShaderCompiler = false;
};

/// @brief 2D / Isometric canvas defaults (no depth buffer, no Reverse-Z).
template <typename TBase>
struct TCanvas2DDefaults : TBase
{
    static constexpr bool       bUseReverseZ = false;
    static constexpr ERHIFormat ColorFormat  = ERHIFormat::R8G8B8A8_UNorm;
    static constexpr ERHIFormat DepthFormat  = ERHIFormat::Unknown;
};

/// @brief Mobile TBDR architectural defaults (prefer on-chip tile transient & direct swapchain).
template <typename TBase>
struct TMobileTBDRArch : TBase
{
    static constexpr std::size_t DefaultFramesInFlight    = 2;
    static constexpr bool        bUseReverseZ             = true;
    static constexpr ERHIFormat  ColorFormat              = ERHIFormat::R8G8B8A8_UNorm;
    static constexpr ERHIFormat  DepthFormat              = ERHIFormat::D32_SFloat;
    static constexpr bool        bUseGpuTimings           = false;
    static constexpr bool        bPreferBindless          = false;
    static constexpr bool        bPreferAsyncCompute      = false;
    static constexpr bool        bPreferDirectSwapchain   = true;
    static constexpr bool        bPreferTileTransient     = true;
    static constexpr bool        bPreferMultiDrawIndirect = false;
};

/// @brief Desktop Deferred / GPU-driven architectural defaults (HDR FP16, Bindless, AsyncCompute, MDI).
template <typename TBase>
struct TDesktopDeferredArch : TBase
{
    static constexpr std::size_t DefaultFramesInFlight    = 2;
    static constexpr bool        bUseReverseZ             = true;
    static constexpr ERHIFormat  ColorFormat              = ERHIFormat::R16G16B16A16_SFloat;
    static constexpr ERHIFormat  DepthFormat              = ERHIFormat::D32_SFloat;
    static constexpr bool        bUseGpuTimings           = true;
    static constexpr bool        bPreferBindless          = true;
    static constexpr bool        bPreferAsyncCompute      = true;
    static constexpr bool        bPreferDirectSwapchain   = false;
    static constexpr bool        bPreferTileTransient     = false;
    static constexpr bool        bPreferMultiDrawIndirect = true;
};

/// @brief Macro-selected platform architecture mixin:
///        expands to `TMobileTBDRArch` on Android/iOS and `TDesktopDeferredArch` on Windows/macOS/Linux.
#if MAHO_RENDER_TARGET_MOBILE
template <typename TBase>
using TPlatformDefaultArch = TMobileTBDRArch<TBase>;
#else
template <typename TBase>
using TPlatformDefaultArch = TDesktopDeferredArch<TBase>;
#endif

/// @brief Macro-selected shader compiler policy:
///        enables runtime `IShaderCompiler` in Development builds and prunes it in Shipping builds.
#if MAHO_BUILD_DEVELOPMENT
template <typename TBase>
using TBuildConfigShaderCompiler = TEnableShaderCompiler<TBase>;
#else
template <typename TBase>
using TBuildConfigShaderCompiler = TPruneShaderCompiler<TBase>;
#endif

} // namespace RenderPolicyMixins

/// @brief Convenience macro for assembling a project render policy from mixins under `#if` build branches.
#define MAHO_COMPOSE_RENDER_POLICY(Name, ...) using Name = ::Maho::TComposeRenderPolicy<__VA_ARGS__>

// ── 4. Legacy / Canonical Profile Enum & TRenderTraits<Profile> (Fully Preserved) ────────────────

/// @brief Built-in canonical render profiles. Projects may ALSO pass their own enum values to
///        `TRenderFramework<MyProject::EMyRenderProfile::StylizedToon>` or pass a macro-assembled
///        policy type directly via `TRenderFrameworkWithPolicy<MyPlatformPolicy>`.
enum class ERenderProfile : std::uint16_t
{
    HeadlessCompute = 0, ///< RHI + RDG only (no WindowSurface, no Material, no ShaderCompiler)
    Canvas2D        = 1, ///< RHI + RDG + Material; 2D / UI oriented, no depth, prefers direct swapchain
    MobileForward3D = 2, ///< RHI + RDG + Material; Reverse-Z Forward 3D, prefers TBDR transient & direct swapchain
    DesktopDeferred = 3, ///< RHI + RDG + Material; HDR FP16 + Reverse-Z, prefers Bindless & AsyncCompute
    CustomPolicy    = 0xFFFF, ///< Sentinel profile used by `TRenderFrameworkWithPolicy<TPolicy>`
};

/// @brief Default compile-time render traits. Specialize for `<Profile>` in engine or project code.
template <auto Profile>
struct TRenderTraits : FEmptyRenderPolicy
{
};

// ── Built-in Canonical Preset Specializations (R1-3 Zero-Config Defaults) ─────────────────────────

/// @brief Pure headless compute / baking profile: RHI + RDG only (ZERO Window, ZERO Material, ZERO ShaderCompiler).
template <>
struct TRenderTraits<ERenderProfile::HeadlessCompute>
    : TComposeRenderPolicy<
          RenderPolicyMixins::THeadlessSurface,
          RenderPolicyMixins::TPruneMaterial,
          RenderPolicyMixins::TPruneShaderCompiler,
          RenderPolicyMixins::TCanvas2DDefaults>
{
    static constexpr bool bPreferAsyncCompute = true;
};

/// @brief 2D / Canvas / Declarative UI profile: RHI + RDG + Material, no depth buffer, direct swapchain preferred.
template <>
struct TRenderTraits<ERenderProfile::Canvas2D>
    : TComposeRenderPolicy<
          RenderPolicyMixins::TWindowedSurface,
          RenderPolicyMixins::TEnableMaterial,
          RenderPolicyMixins::TPruneShaderCompiler,
          RenderPolicyMixins::TCanvas2DDefaults>
{
    static constexpr bool bPreferDirectSwapchain = true;
    static constexpr bool bPreferTileTransient   = true;
};

/// @brief Mobile Forward 3D profile: Reverse-Z + Depth, prefers TBDR on-chip transient & direct swapchain.
template <>
struct TRenderTraits<ERenderProfile::MobileForward3D>
    : TComposeRenderPolicy<
          RenderPolicyMixins::TWindowedSurface,
          RenderPolicyMixins::TEnableMaterial,
          RenderPolicyMixins::TPruneShaderCompiler,
          RenderPolicyMixins::TMobileTBDRArch>
{
};

/// @brief Desktop Deferred / GPU-driven 3D profile: HDR FP16 + Reverse-Z, prefers Bindless, AsyncCompute & MDI.
template <>
struct TRenderTraits<ERenderProfile::DesktopDeferred>
    : TComposeRenderPolicy<
          RenderPolicyMixins::TWindowedSurface,
          RenderPolicyMixins::TEnableMaterial,
          RenderPolicyMixins::TPruneShaderCompiler,
          RenderPolicyMixins::TDesktopDeferredArch>
{
};

// ── 5. Runtime Vertical / OCF Layer: Device Tier & Quality Profile ───────────────────────────────

/// @brief Runtime quality / device-tier profile (VCLib Vertical / OCF analogue).
///        Allows the SAME compiled binary to select per-device settings (Low / Medium / High / Ultra)
///        and dynamically toggle optional `IRenderFeature`s without instantiating multiple
///        `TRenderFramework` template classes.
///
///        All fields default to `std::nullopt` (inherit from the compile-time `TPolicy`), preserving
///        100% zero-config behavior (R1-3).
struct FRenderDeviceProfile
{
    std::string                    TierName = "Default";
    std::optional<std::size_t>     FramesInFlight;
    std::optional<bool>            bUseReverseZ;
    std::optional<ERHIFormat>      ColorFormat;
    std::optional<ERHIFormat>      DepthFormat;
    std::optional<ERHISampleCount> SampleCount;
    std::optional<bool>            bUseGpuTimings;

    // Runtime hard requirements & soft preferences (override compile-time policy defaults when set).
    std::optional<bool> bRequireBindless;
    std::optional<bool> bRequireTimelineSemaphore;
    std::optional<bool> bRequireAsyncCompute;
    std::optional<bool> bRequireMultiDrawIndirect;
    std::optional<bool> bRequireMeshShaders;
    std::optional<bool> bRequireRayTracing;

    std::optional<bool> bPreferBindless;
    std::optional<bool> bPreferAsyncCompute;
    std::optional<bool> bPreferDirectSwapchain;
    std::optional<bool> bPreferTileTransient;
    std::optional<bool> bPreferMultiDrawIndirect;
    std::optional<bool> bPreferMeshShaders;
    std::optional<bool> bPreferRayTracing;

    /// @brief Optional OCF-style feature kill-list: named optional features listed here are skipped
    ///        at `Initialize()` / `Attach` (or disabled at runtime via `SetFeatureEnabled`) so low-end
    ///        tiers pay zero pass/RT cost while keeping the exact same compiled binary.
    std::unordered_set<std::string> DisabledOptionalFeatures;

    [[nodiscard]] bool IsFeatureDisabledByProfile(std::string_view Name) const noexcept
    {
        if (DisabledOptionalFeatures.empty()) { return false; }
        return DisabledOptionalFeatures.find(std::string(Name)) != DisabledOptionalFeatures.end();
    }

    /// @brief Materializes a concrete `FRenderDeviceProfile` seeded with compile-time `TTraits` defaults.
    template <typename TTraits>
    [[nodiscard]] static FRenderDeviceProfile FromTraits(std::string InTierName = "Default")
    {
        FRenderDeviceProfile P{};
        P.TierName                  = std::move(InTierName);
        P.FramesInFlight            = TTraits::DefaultFramesInFlight;
        P.bUseReverseZ              = TTraits::bUseReverseZ;
        P.ColorFormat               = TTraits::ColorFormat;
        P.DepthFormat               = TTraits::DepthFormat;
        P.SampleCount               = TTraits::SampleCount;
        P.bUseGpuTimings            = TTraits::bUseGpuTimings;
        P.bRequireBindless          = TTraits::bRequireBindless;
        P.bRequireTimelineSemaphore = TTraits::bRequireTimelineSemaphore;
        P.bRequireAsyncCompute      = TTraits::bRequireAsyncCompute;
        P.bRequireMultiDrawIndirect = TTraits::bRequireMultiDrawIndirect;
        P.bRequireMeshShaders       = TTraits::bRequireMeshShaders;
        P.bRequireRayTracing        = TTraits::bRequireRayTracing;
        P.bPreferBindless           = TTraits::bPreferBindless;
        P.bPreferAsyncCompute       = TTraits::bPreferAsyncCompute;
        P.bPreferDirectSwapchain    = TTraits::bPreferDirectSwapchain;
        P.bPreferTileTransient      = TTraits::bPreferTileTransient;
        P.bPreferMultiDrawIndirect  = TTraits::bPreferMultiDrawIndirect;
        P.bPreferMeshShaders        = TTraits::bPreferMeshShaders;
        P.bPreferRayTracing         = TTraits::bPreferRayTracing;
        return P;
    }
};

/// @brief Immutable result of intersecting compile-time `TPolicy` x runtime `FRenderDeviceProfile`
///        x live `FRHICapabilities`. Every `IRenderFeature` reads this single resolved struct.
struct FResolvedRenderCaps
{
    FRHICapabilities Raw{};

    std::string     ActiveTierName                 = "Default";
    bool            bHardwareSatisfiesRequirements = true;
    bool            bBindlessActive                = false;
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

/// @brief Resolves `TTraits x FRenderDeviceProfile x FRHICapabilities` into `FResolvedRenderCaps`.
template <typename TTraits>
[[nodiscard]] inline FResolvedRenderCaps ResolveRenderCaps(
    const FRHICapabilities& DeviceCaps,
    bool bHasPresentationSurface,
    const FRenderDeviceProfile& DeviceProfile = {})
{
    const bool bReqBindless          = DeviceProfile.bRequireBindless.value_or(TTraits::bRequireBindless);
    const bool bReqTimeline          = DeviceProfile.bRequireTimelineSemaphore.value_or(TTraits::bRequireTimelineSemaphore);
    const bool bReqAsyncCompute      = DeviceProfile.bRequireAsyncCompute.value_or(TTraits::bRequireAsyncCompute);
    const bool bReqMDI               = DeviceProfile.bRequireMultiDrawIndirect.value_or(TTraits::bRequireMultiDrawIndirect);
    const bool bReqMeshShaders       = DeviceProfile.bRequireMeshShaders.value_or(TTraits::bRequireMeshShaders);
    const bool bReqRayTracing        = DeviceProfile.bRequireRayTracing.value_or(TTraits::bRequireRayTracing);

    const bool bPrefBindless         = DeviceProfile.bPreferBindless.value_or(TTraits::bPreferBindless);
    const bool bPrefAsyncCompute     = DeviceProfile.bPreferAsyncCompute.value_or(TTraits::bPreferAsyncCompute);
    const bool bPrefDirectSwapchain  = DeviceProfile.bPreferDirectSwapchain.value_or(TTraits::bPreferDirectSwapchain);
    const bool bPrefTileTransient    = DeviceProfile.bPreferTileTransient.value_or(TTraits::bPreferTileTransient);
    const bool bPrefMDI              = DeviceProfile.bPreferMultiDrawIndirect.value_or(TTraits::bPreferMultiDrawIndirect);
    const bool bPrefMeshShaders      = DeviceProfile.bPreferMeshShaders.value_or(TTraits::bPreferMeshShaders);
    const bool bPrefRayTracing       = DeviceProfile.bPreferRayTracing.value_or(TTraits::bPreferRayTracing);

    FResolvedRenderCaps Out{};
    Out.Raw                   = DeviceCaps;
    Out.ActiveTierName        = DeviceProfile.TierName;
    Out.bReverseZ             = DeviceProfile.bUseReverseZ.value_or(TTraits::bUseReverseZ);
    Out.ColorFormat           = DeviceProfile.ColorFormat.value_or(TTraits::ColorFormat);
    Out.DepthFormat           = DeviceProfile.DepthFormat.value_or(TTraits::DepthFormat);
    Out.bUseGpuTimingsActive  = DeviceProfile.bUseGpuTimings.value_or(TTraits::bUseGpuTimings);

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

    if (bReqBindless && !DeviceCaps.bBindless)
    {
        AppendFailure("Bindless");
    }
    if (bReqTimeline && !DeviceCaps.bTimelineSemaphore)
    {
        AppendFailure("TimelineSemaphore");
    }
    if (bReqAsyncCompute && !DeviceCaps.bHasDedicatedAsyncComputeQueue)
    {
        AppendFailure("DedicatedAsyncComputeQueue");
    }
    if (bReqMDI && !DeviceCaps.bMultiDrawIndirect)
    {
        AppendFailure("MultiDrawIndirect");
    }
    if (bReqMeshShaders && !DeviceCaps.bMeshShaders)
    {
        AppendFailure("MeshShaders");
    }
    if (bReqRayTracing && !DeviceCaps.bRayTracing)
    {
        AppendFailure("RayTracing");
    }

    // Effective active paths: enabled when either required or preferred AND supported by the live GPU.
    Out.bBindlessActive          = (bReqBindless || bPrefBindless) && DeviceCaps.bBindless;
    Out.bAsyncComputeActive      = (bReqAsyncCompute || bPrefAsyncCompute)
        && DeviceCaps.bHasDedicatedAsyncComputeQueue && DeviceCaps.bTimelineSemaphore;
    Out.bDirectSwapchainActive   = TTraits::bUseWindowSurface && bPrefDirectSwapchain
        && bHasPresentationSurface && DeviceCaps.bSupportsDirectSwapchainRender;
    Out.bTileTransientActive     = bPrefTileTransient
        && (DeviceCaps.bSupportsLazilyAllocatedMemory || DeviceCaps.bPreferTileBasedRendering);
    Out.bMultiDrawIndirectActive = (bReqMDI || bPrefMDI) && DeviceCaps.bMultiDrawIndirect;
    Out.bMeshShadersActive       = (bReqMeshShaders || bPrefMeshShaders) && DeviceCaps.bMeshShaders;
    Out.bRayTracingActive        = (bReqRayTracing || bPrefRayTracing) && DeviceCaps.bRayTracing;

    // Clamp requested MSAA sample count down to highest supported power-of-two sample count.
    const ERHISampleCount DesiredSamples = DeviceProfile.SampleCount.value_or(TTraits::SampleCount);
    const std::uint32_t   Mask           = (DeviceCaps.SupportedSampleCountsMask != 0u) ? DeviceCaps.SupportedSampleCountsMask : 1u;
    std::uint32_t         Requested      = static_cast<std::uint32_t>(DesiredSamples);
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
