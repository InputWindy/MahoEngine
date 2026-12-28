// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ShadowRenderFeature/Sampling.h>
#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>

#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <typeindex>
#include <utility>
#include <vector>

namespace Maho::Shadow
{
// A sampling-only policy cannot submit live geometry. Its request is the
// source itself, so linking a page producer or a depth pipeline is optional.
template<class TSource, CSamplingPolicy TOutput>
struct TPrebuiltShadowBackend
{
    bool Initialize(const FRenderContext&, std::string&) noexcept { return true; }
    [[nodiscard]] bool Record(const FRenderFrameContext& Context, const TSource& Source,
        const FRenderViewResources*, std::size_t, TOutput& Out) const
    {
        return BindSampling(Context, Source, Out);
    }
};

// Borrow until the end of declaration. Null means intentionally unshadowed.
// Capture indices match FRenderViews, including depth-only slots. An empty
// span requests only the main view. Publish only for a selected backend.
template<class TTraits>
struct TShadowRequests
{
    static constexpr bool bDeclarationOnly = true;
    using FRequest = typename TTraits::FRequest;
    const FRequest* Main = nullptr;
    std::span<const FRequest* const> Captures{};
};

template<class TTraits, class TPipeline>
class TShadowRenderFeature;

namespace Detail
{
// Independent of the selected output types. A mismatched reader must not
// interpret the absence of its own typed entry as an unshadowed scene.
struct FShadowPublication
{
    std::type_index Layout;
    bool Reading = false;
    bool Written = false;
};

// Consumer protocol. Handles belong to one graph. Copy shader parameters
// during declaration, never the blackboard or a pointer into a request.
template<class FSampling>
struct TShadowViews
{
    FSampling Main;
    std::vector<FSampling> Captures;

    // Check on consumption too. A forward pipeline can publish shadows
    // before the producer of FRenderViews is attached to this graph.
    [[nodiscard]] bool MatchesViews(const FRenderViews& Views) const noexcept
    {
        if (Main.IsEnabled() && Views.Main.bDepthOnly) return false;
        if (Captures.empty()) return true;
        if (Captures.size() != Views.Captures.size()) return false;
        for (std::size_t I = 0; I < Captures.size(); ++I)
            if (Captures[I].IsEnabled() && Views.Captures[I].bDepthOnly) return false;
        return true;
    }

    // Index zero is the main view, 1 + i identifies capture i.
    [[nodiscard]] const FSampling* Find(std::size_t Index) const noexcept
    {
        if (!Index) return &Main;
        return Index <= Captures.size() ? &Captures[Index - 1] : nullptr;
    }
};

} // namespace Detail

// The pipeline lists supported *sampling layouts*, once per distinct type.
// A prebuilt provider and a live provider can produce the same layout.
template<CSamplingPolicy... Policies>
struct TShadowPipeline
{
    static_assert((Detail::Unique<Policies, FNoShadow, Policies...> && ...),
                  "List each output policy once. The unshadowed variant is implicit.");
    using FSampling = Detail::TSampling<Policies...>;
    using FViews = Detail::TShadowViews<FSampling>;
    using FPolicies = std::tuple<FNoShadow, Policies...>;

    template<class TTraits>
    static constexpr bool Supports = (std::same_as<typename TTraits::FSamplingPolicy, Policies> || ...);

    template<class TTraits> requires Supports<TTraits>
    using TProducer = TShadowRenderFeature<TTraits, TShadowPipeline>;

private:
    static consteval FRenderRequirements RequiredCapabilities()
    {
        FRenderRequirements R{};
        ((R = CombineRenderRequirements(R, Policies::Requirements)), ...);
        return R;
    }
public:
    static constexpr FRenderRequirements Requirements = RequiredCapabilities();

    // A custom producer may publish a bound packet without a live backend.
    // No caller receives a mutable slot or a reference to the writer.
    template<class T> requires (std::same_as<std::remove_cvref_t<T>, Policies> || ...)
    [[nodiscard]] static bool Publish(const FRenderFrameContext& Context, T&& Value,
                                      std::size_t Index = 0, std::size_t CaptureCount = 0)
    {
        if (!Context.Blackboard || Index > CaptureCount || !Value.IsEnabled() || !Value.IsValidFor(Context.Builder))
            return false;
        const auto* Views = Context.Blackboard->Find<FRenderViews>();
        if (Views && (Index ? Index > Views->Captures.size() || Views->Captures[Index-1].bDepthOnly
                           : Views->Main.bDepthOnly)) return false;
        auto* Output = Open(*Context.Blackboard, CaptureCount);
        if (!Output) return false;
        auto& Slot = Index ? Output->Captures[Index-1] : Output->Main;
        return Slot.Set(std::forward<T>(Value), Context.Builder);
    }

    // Read seals publication even when no producer supplied any input.
    // Success with a null output denotes an intentionally unshadowed graph.
    [[nodiscard]] static bool Read(FRenderBlackboard& Board, const FViews*& Out)
    {
        Out = nullptr;
        auto& State = Publication(Board);
        if (State.Layout != typeid(FViews)) return false;
        State.Reading = true;
        if (!State.Written) return true;
        const auto* Store = Board.Find<FStore>();
        if (!Store) return false;
        Out = &Store->Views;
        return true;
    }
private:
    template<class, class> friend class TShadowRenderFeature;
    struct FStore { FViews Views; };

    static FViews* Open(FRenderBlackboard& Board, std::size_t Count)
    {
        auto& State = Publication(Board);
        if (State.Layout != typeid(FViews) || State.Reading) return nullptr;
        const auto* Images = Board.Find<FRenderViews>();
        if (Count && Images && Images->Captures.size() != Count) return nullptr;
        auto* Store = State.Written ? Board.Find<FStore>() : &Board.Emplace<FStore>();
        if (!Store) return nullptr;
        State.Written = true;
        auto& Views = Store->Views;
        if (Count && Views.Captures.empty()) Views.Captures.resize(Count);
        if (Count && Views.Captures.size() != Count) return nullptr;
        return &Views;
    }

    static Detail::FShadowPublication& Publication(FRenderBlackboard& Board)
    {
        if (auto* State = Board.Find<Detail::FShadowPublication>()) return *State;
        return Board.Emplace<Detail::FShadowPublication>(Detail::FShadowPublication{typeid(FViews)});
    }
};

// One instance per attachment. TTraits chooses a backend and declaration
// order, independently of the host profile or platform. Initialize and Record
// run on the driver. Backends own only CPU programs, graph-local resources
// and borrowed inputs. No backend may retain a request or wait for the GPU.
template<class TTraits, class TPipeline>
class TShadowRenderFeature final : public TRenderFeatureBase<TTraits>
{
    static_assert(TPipeline::template Supports<TTraits>);
    using FSampling = typename TPipeline::FSampling;
    using FBackend = typename TTraits::Backend;
    using FRequests = TShadowRequests<TTraits>;
    struct FNoConfig {};
    static auto DefaultConfig()
    {
        if constexpr (requires { typename FBackend::FConfig; }) return typename FBackend::FConfig{};
        else return FNoConfig{};
    }
    using FConfig = decltype(DefaultConfig());
    FConfig Config{};
    std::optional<FBackend> Backend;
public:
    TShadowRenderFeature() = default;
    explicit TShadowRenderFeature(FConfig Settings) requires (!std::same_as<FConfig, FNoConfig>)
        : Config(std::move(Settings)) {}
    [[nodiscard]] FRenderRequirements GetRequirements() const noexcept override
    {
        if constexpr (!std::same_as<FConfig, FNoConfig>)
            return FBackend::Requirements(TTraits::Requirements, Config);
        else return TTraits::Requirements;
    }
    using FShadowPipeline = TPipeline;
    using FSamplingPolicy = typename TTraits::FSamplingPolicy;
    template<class... Peers>
    static consteval bool CanComposeWith()
    {
        constexpr auto Match = []<class Peer>()
        {
            if constexpr (requires { typename Peer::FShadowPipeline; })
                return std::is_same_v<TPipeline, typename Peer::FShadowPipeline>;
            else if constexpr (requires { typename Peer::FFeatureTraits::FShadowPipeline; })
                return std::is_same_v<TPipeline, typename Peer::FFeatureTraits::FShadowPipeline>;
            else return true;
        };
        return (Match.template operator()<Peers>() && ...);
    }

    bool OnAttach(const FRenderContext& Context) override
    {
        if (Backend) return false;
        std::string Error;
        try
        {
            if constexpr (!std::same_as<FConfig, FNoConfig>)
            {
                if (Backend.emplace().Initialize(Context, Error, Config)) return true;
            }
            else if (Backend.emplace().Initialize(Context, Error)) return true;
        }
        catch (...)
        {
            Backend.reset();
            throw;
        }
        Backend.reset();
        return false;
    }
    void OnDetach(const FRenderContext&) noexcept override { Backend.reset(); }
    void OnDeviceFault() noexcept override { Backend.reset(); }

    void OnRecord(const FRenderFrameContext& Context) override
    {
        auto* Board = Context.Blackboard;
        if (!Board || !Context.Caps || !Backend) return Context.RequestAbort();
        const auto* Inputs = Board->Find<FRequests>();
        if (!Inputs) return;
        const auto* Views = Board->Find<FRenderViews>();
        const auto Count = Inputs->Captures.size();
        // A producer may run before the scene attachments exist. The reader
        // validates the published view indices again when they are available.
        auto* Output = TPipeline::Open(*Board, Count);
        if (!Output) return Context.RequestAbort();
        // Partition once using this producer's actual typed request set.
        // Keep the plan local to this declaration, including on abort.
        [[maybe_unused]] auto Plan = [&]
        {
            if constexpr (requires { FBackend::PlanViews(Context.Budget, Inputs->Main, Inputs->Captures); })
                return FBackend::PlanViews(Context.Budget, Inputs->Main, Inputs->Captures);
            else return FNoConfig{};
        }();
        const auto Record = [&](const typename FRequests::FRequest* Input, FSampling& Slot,
                                const FRenderViewResources* View, std::size_t Index)
        {
            if (!Input) return true;
            if (Slot.IsEnabled() || (View && View->bDepthOnly)) return false;
            FSamplingPolicy Result{};
            if constexpr (std::same_as<decltype(Plan), FNoConfig>)
            {
                if (!Backend->Record(Context, *Input, View, Index, Result)) return false;
            }
            else if (!Backend->Record(Context, *Input, View, Index, Result, Plan)) return false;
            return Slot.Set(std::move(Result), Context.Builder);
        };
        if (!Record(Inputs->Main, Output->Main, Views ? &Views->Main : nullptr, 0))
            return Context.RequestAbort();
        for (std::size_t I = 0; I < Count; ++I)
            if (!Record(Inputs->Captures[I], Output->Captures[I], Views ? &Views->Captures[I] : nullptr, I+1))
                return Context.RequestAbort();
    }
};
} // namespace Maho::Shadow
