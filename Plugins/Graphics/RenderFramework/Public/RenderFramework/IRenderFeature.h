// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Sole pluggable extension contract (`IRenderFeature`) for `TRenderFramework<Profile, TTraits>`.
///
/// Architectural Model:
///   - Symmetric to `IGameplayFeature` in `Plugins/Gameplay/GameplayFramework`:
///     Zero hard-coded `ERenderStage` enum, zero built-in shaders, zero scene data models.
///   - Each feature encapsulates one coherent rendering capability (e.g. Shadows, BasePass, 2D Sprites,
///     PostProcess, UI Overlay, Compute Bake):
///       * `GetRequirements()` declares minimum capabilities for centralized validation before attachment.
///       * `OnAttach(Context)` registers persistent RDG render targets and
///         `IMaterial*` templates while services are guaranteed live.
///       * `OnResize(Context, NewExtent)` rebuilds resolution-dependent persistent render targets.
///       * `OnRecord(FrameContext)` declares RDG passes & exchanges handles via `FRenderBlackboard`;
///         `FRDGBuilder` compiles the full GPU DAG, barriers, transient aliasing, and dead-pass culling.
///       * `OnDetach(Context)` runs in exact reverse attach order during `Shutdown()` before
///         `Material -> RDG -> RHI` are shut down or any `TServiceLease` is released (R0-3 / R1-10).
#pragma once

#include <Material/IMaterial.h>
#include <RDG/IRDG.h>
#include <RHI/IRHI.h>
#include <RenderFramework/RenderBlackboard.h>
#include <RenderFramework/RenderBudget.h>
#include <RenderFramework/RenderTraits.h>
#include <ShaderCompiler/IShaderCompiler.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <string_view>

namespace Maho
{

/// @brief Non-owning view of enabled Graphics mechanisms passed to `OnAttach`, `OnResize`, and `OnDetach`.
struct FRenderContext
{
    IRHIResources*             RHI            = nullptr;
    IRDGTargets*               RDG            = nullptr;
    IMaterialService*          Material       = nullptr; ///< Non-null only when `TTraits::bUseMaterial == true`
    IShaderCompiler*           ShaderCompiler = nullptr; ///< Non-null only when `TTraits::bUseShaderCompiler == true`
    const FResolvedRenderCaps* Caps           = nullptr;
    FRHIExtent2D               CurrentExtent{};
};

/// @brief One recording of an application frame. Multiple graphs can share FrameNumber.
struct FRenderFrameContext
{
    /// Borrow only while declaring passes. The framework owns execution and cancellation.
    FRDGGraphView&             Builder;
    IRDGPipelineCache&         Pipelines;
    FRenderBlackboard*         Blackboard    = nullptr;
    const FResolvedRenderCaps* Caps          = nullptr;
    /// Internal main scene grid. Independent captures may have their own grid.
    FRHIExtent2D               TargetExtent{};
    /// Consistent slot allocation captured before feature declaration when material pumping is enabled.
    FMaterialParameterSnapshot Parameters{};
    std::uint64_t              FrameNumber   = 0;
    /// @brief Optional opaque pointer carrying project-owned read-only frame extraction data
    ///        (e.g. a packet produced by a project's `IGameplayFeature` on `TGameplayFramework`).
    const void*                UserFrameData = nullptr;
    /// @brief Set to `true` by a feature to abort submission of the current frame cleanly.
    bool*                      bRequestAbort = nullptr;

    /// Logical presentation grid. An unspecified display matches the scene.
    FRHIExtent2D               DisplayExtent{};
    FRenderFeatureBudget       Budget{};

    [[nodiscard]] FRHIExtent2D GetDisplayExtent() const noexcept
    {
        return DisplayExtent == FRHIExtent2D{} ? TargetExtent : DisplayExtent;
    }

    void RequestAbort() const noexcept
    {
        if (bRequestAbort != nullptr) { *bRequestAbort = true; }
    }
};

/// Callbacks run serially on the driver. Do not reenter the framework from a callback.
/// Failed or throwing OnAttach must clean up its own partial state. OnRecord and OnResize
/// may propagate exceptions. Recording closures must not depend on the feature after drain.
/// @brief Sole pluggable extension contract for `TRenderFramework<Profile, TTraits>`.
class IRenderFeature
{
public:
    virtual ~IRenderFeature() = default;

    /// @brief Diagnostic / debug name for this render feature.
    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

    /// @brief Deterministic pass-declaration order (ascending; ties preserve registration order).
    ///        Ensures upstream features publish RDG handles into `FRenderBlackboard` before
    ///        downstream features read them; actual GPU scheduling, barriers, and parallelism are
    ///        computed automatically by `FRDGBuilder`.
    [[nodiscard]] virtual std::int32_t GetOrder() const noexcept { return 0; }

    /// Extra requirements beyond the framework's core RHI/RDG contract.
    /// Queried on the driver during registration, preflight and explicit enable.
    /// Keep them stable while attached. This must not inspect or modify the device.
    [[nodiscard]] virtual FRenderRequirements GetRequirements() const noexcept { return {}; }

    /// Required features reject the entire combination. Optional ones remain
    /// disabled and expose the reason via GetFeatureIncompatibility.
    [[nodiscard]] virtual bool IsRequired() const noexcept { return false; }

    /// @brief Called once when attached to an initialized framework (register RDG targets and Material templates).
    ///        Return `false` to abort initialization / attachment and roll back cleanly.
    virtual bool OnAttach(const FRenderContext& Context)
    {
        (void)Context;
        return true;
    }

    /// @brief Called whenever the logical display extent changes (window resize or off-screen extent change).
    virtual void OnResize(const FRenderContext& Context, FRHIExtent2D NewExtent)
    {
        (void)Context;
        (void)NewExtent;
    }

    /// @brief Declare passes once per RenderFrame call. Use Builder.GetSlot() for render resources.
    ///        RequestAbort() reports cancellation. Never retain, move, abort or execute the builder.
    virtual void OnRecord(const FRenderFrameContext& Context) = 0;

    /// Device drain failed during shutdown/rollback. Release CPU references only.
    /// RHI retains GPU objects until device teardown. No further OnDetach follows.
    virtual void OnDeviceFault() noexcept {}

    /// @brief Called during `Shutdown()` (or `DetachExternalFeature()`) in exact reverse attach order,
    ///        while `Material`, `RDG`, and `RHI` are still initialized and safe to clean up against.
    virtual void OnDetach(const FRenderContext& Context) noexcept
    {
        (void)Context;
    }
};

// Production features declare their minimum contract once. A configuration
// selected in the constructor may add requirements via GetRequirements().
template<class TTraits>
class TRenderFeatureBase : public IRenderFeature
{
public:
    using FFeatureTraits = TTraits;
    [[nodiscard]] std::string_view GetName() const noexcept override { return TTraits::Name; }
    [[nodiscard]] std::int32_t GetOrder() const noexcept override { return TTraits::Order; }
    [[nodiscard]] bool IsRequired() const noexcept override { return TTraits::Required; }
    [[nodiscard]] FRenderRequirements GetRequirements() const noexcept override { return TTraits::Requirements; }
};

// A graph-local backend. The concrete Traits define the data exchange and
// the implementation. Detach and device fault clear CPU program objects only.
// Persistent RHI owners implement the full IRenderFeature lifetime directly.
template<class TTraits>
class TGraphRenderFeature final : public TRenderFeatureBase<TTraits>
{
    using FBackend = typename TTraits::FBackend;
    using FInput = typename TTraits::FInput;
    using FOutput = typename TTraits::FOutput;
    std::unique_ptr<FBackend> Backend;
public:
    bool OnAttach(const FRenderContext& Ctx) override
    {
        if (Backend) return false;
        auto Next = std::make_unique<FBackend>();
        if (!Next->Initialize(Ctx)) return false;
        Backend = std::move(Next);
        return true;
    }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto* Board = Ctx.Blackboard;
        auto* Input = Board ? Board->Find<FInput>() : nullptr;
        if (!Backend || !Input || Board->Contains<FOutput>()) return Ctx.RequestAbort();
        FOutput Result{};
        if (!Backend->Record(Ctx, *Input, Result)) return Ctx.RequestAbort();
        Board->Emplace<FOutput>(std::move(Result));
    }

    void OnDetach(const FRenderContext&) noexcept override { Backend.reset(); }
    void OnDeviceFault() noexcept override { Backend.reset(); }
};

} // namespace Maho
