// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeGraph/Types.h>
#include <functional>
#include <initializer_list>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <typeinfo>
#include <vector>
#include <utility>

namespace Maho::Compute
{
template<class T> class TTimeline;
namespace Detail
{
struct FWork;
struct FState;
struct FExecution;
struct FTaskAdapter;
}

// Read has callback lifetime. Use Share when an output needs to retain its input.
class FContext final
{
public:
    template<class T> const T& Read(std::size_t Index) const
    {
        return *static_cast<const T*>(Input(Index, typeid(T)).get());
    }
    template<class T> std::shared_ptr<const T> Share(std::size_t Index) const
    {
        return std::static_pointer_cast<const T>(Input(Index, typeid(T)));
    }
    template<class T> bool Write(T Value)
    {
        return WriteShared(std::make_shared<const T>(std::move(Value)));
    }
    template<class T> bool WriteShared(std::shared_ptr<const T> Value)
    {
        return Publish(std::move(Value), typeid(T));
    }
    [[nodiscard]] FViewKey View() const noexcept;
    [[nodiscard]] FRevision InputRevision(std::size_t Index) const;
    [[nodiscard]] FValueIdentity InputIdentity(std::size_t Index) const;
    FContext(const FContext&) = delete;
    FContext& operator=(const FContext&) = delete;
private:
    friend struct Detail::FExecution;
    friend class FGraph;
    bool Ranges(std::size_t Count, std::size_t Grain, std::span<const std::byte> Source, std::span<std::byte> Dest,
                const std::function<void(std::size_t,std::size_t)>& Body);
    explicit FContext(Detail::FWork& In) : Work(In) {}
    const std::shared_ptr<const void>& Input(std::size_t, const std::type_info&) const;
    bool Publish(std::shared_ptr<const void>, const std::type_info&);
    Detail::FWork& Work;
};

using FKernel = std::function<bool(FContext&)>;

// Append-only, single producer per port. Time feedback must re-enter as an input.
class FGraph final
{
public:
    FGraph();
    FGraph(const FGraph&) = delete;
    FGraph& operator=(const FGraph&) = delete;
    FGraph(FGraph&&) noexcept = default;
    FGraph& operator=(FGraph&&) noexcept = default;

    template<class T> TResourceRef<T> Input(std::string_view Name, bool PerView = false,
                                          std::string_view Semantic = {}, unsigned Width = 0)
    {
        FKernelDesc Desc{Name};
        Desc.Semantic = Semantic;
        Desc.Width = Width;
        return TResourceRef<T>(Declare(Desc, typeid(T), {}, {}, true, PerView));
    }
    // Producer declaration. String views expire on the next declaration or destruction.
    [[nodiscard]] std::optional<FKernelDesc> Describe(FPort Port) const noexcept;
    template<class T> TResourceRef<T> Add(std::string_view Name, std::initializer_list<FPort> Inputs,
                                         FKernel Kernel, FRevision Revision = 1,
                                         EPolicy Policy = EPolicy::Reusable)
    {
        return Add<T>(FKernelDesc{Name, Revision, Policy}, std::span<const FPort>(Inputs), std::move(Kernel));
    }
    template<class T> TResourceRef<T> Add(FKernelDesc Desc, std::span<const FPort> Inputs, FKernel Kernel)
    {
        return TResourceRef<T>(Declare(Desc, typeid(T), Inputs, std::move(Kernel), false, false));
    }
    // A pure function receives exactly the declared inputs. Its signature and output
    // are checked at compile time. Use Add for kernels that can reject a batch.
    template<class Fn, class... T>
    auto Map(std::string_view Name, Fn Function, TResourceRef<T>... Sources)
    {
        using Out = std::remove_cvref_t<std::invoke_result_t<const Fn&, const T&...>>;
        return Add<Out>(Name, {Sources...}, [Function = std::move(Function)](FContext& C)
        {
            return [&]<std::size_t... I>(std::index_sequence<I...>)
            {
                return C.Write(std::invoke(Function, C.Read<T>(I)...));
            }(std::index_sequence_for<T...>{});
        });
    }
    // The first input is the exact previous step. Additional time-dependent
    // inputs describe the target step. Views can consume, never drive, this edge.
    template<class T, class Fn, class... U>
    TResourceRef<T> Evolve(std::string_view Name, TResourceRef<T> Previous, Fn Function,
                           TResourceRef<U>... Inputs)
    {
        static_assert(std::is_same_v<std::invoke_result_t<const Fn&, const T&, const U&...>, T>);
        return Add<T>(Name, {Previous, Inputs...}, [Function=std::move(Function)](FContext& C)
        {
            return [&]<std::size_t... I>(std::index_sequence<I...>)
            {
                return C.Write(std::invoke(Function,C.Read<T>(0),C.Read<U>(I+1)...));
            }(std::index_sequence_for<U...>{});
        }, 1, EPolicy::Evolution);
    }
    // One output per input row. The callable is pure and each chunk owns a separate copy.
    // A fixed bound permits rejecting over-budget plans before allocating any row storage.
    template<class T, class Fn>
    auto MapRows(std::string_view Name, TResourceRef<std::vector<T>> Source, std::size_t Capacity,
                 std::size_t Grain, Fn Function)
    {
        using Out = std::remove_cvref_t<std::invoke_result_t<const Fn&, const T&>>;
        static_assert(!std::is_same_v<Out,bool> && !std::is_same_v<T,bool>,
                      "Packed bool vectors cannot be accessed as independent rows");
        if (!Grain || Capacity > std::size_t(-1) / sizeof(Out))
            throw std::invalid_argument("Invalid row bound or grain");
        const FPort Parents[]{Source};
        const FKernelDesc Desc{Name, 1, EPolicy::Batch, Capacity * sizeof(Out)};
        return Add<std::vector<Out>>(Desc, Parents,
            [Capacity,Grain,Function=std::move(Function)](FContext& C)
        {
            const auto& Rows = C.Read<std::vector<T>>(0);
            if (Rows.size() > Capacity) return false;
            std::vector<Out> Result(Rows.size());
            if (!C.Ranges(Rows.size(),Grain,std::as_bytes(std::span(Rows)),std::as_writable_bytes(std::span(Result)),
                [&Rows,&Result,Function](std::size_t Begin,std::size_t End)
            {
                for (auto I = Begin; I < End; ++I) Result[I] = std::invoke(Function,Rows[I]);
            })) return false;
            return C.Write(std::move(Result));
        });
    }
    [[nodiscard]] bool Compile(std::string& Error, FCapabilities Capabilities = {});
    [[nodiscard]] bool IsCompiled() const noexcept;
    [[nodiscard]] bool Supports(FPort Port, EDeadline Deadline) const noexcept;
    [[nodiscard]] bool Evolves(FPort Previous, FPort Next) const noexcept;
private:
    friend class FRun;
    FPort Declare(FKernelDesc, const std::type_info&, std::span<const FPort>, FKernel, bool, bool);
    std::shared_ptr<Detail::FDefinition> Definition;
};

// One driver per instance. Plans can be shared across instances and worlds.
class FInstance final
{
public:
    FInstance();
    FInstance(const FInstance&) = delete;
    FInstance& operator=(const FInstance&) = delete;
    FInstance(FInstance&&) noexcept = default;
    FInstance& operator=(FInstance&&) noexcept = default;
    void Reset(std::uint64_t Step = 0);
    [[nodiscard]] std::uint64_t Step() const noexcept;
private:
    friend class FRun;
    template<class T> friend class TTimeline;
    std::shared_ptr<Detail::FState> State;
};

// An immutable handoff from a committed host output. The original identity
// (including the entire sample window) survives subsequent graph boundaries.
template<class T>
class TDelivery final
{
    friend class FRun;
    std::shared_ptr<const T> Value;
    std::shared_ptr<const FValueIdentity> Source;
    std::string Semantic;
    unsigned Width{};
    TDelivery(std::shared_ptr<const T> In, FValueIdentity Key, std::string_view Tag, unsigned Size)
        : Value(std::move(In)), Source(std::make_shared<const FValueIdentity>(std::move(Key))),
          Semantic(Tag), Width(Size) {}
public:
    [[nodiscard]] const FValueIdentity& Identity() const noexcept { return *Source; }
};

// Execute creates a candidate. Only an explicit Commit can replace the last confirmed snapshot.
// Destruction or Cancel discards a candidate. Binding the same revision promises identical content.
class FRun final
{
public:
    FRun(const FGraph&, FInstance&, FLimits Limits = {});
    ~FRun();
    FRun(const FRun&) = delete;
    FRun& operator=(const FRun&) = delete;
    FRun(FRun&&) noexcept;
    FRun& operator=(FRun&&) noexcept;
    template<class T> bool Bind(FPort Port, FRevision Revision, T Value, FViewKey View = 0)
    {
        return BindShared(Port, Revision, std::make_shared<const T>(std::move(Value)), View);
    }
    template<class T> bool BindShared(FPort Port, FRevision Revision, std::shared_ptr<const T> Value,
                                      FViewKey View = 0)
    {
        return Supply(Port, Revision, View, typeid(T), std::move(Value));
    }
    bool Require(FPort Port, FViewKey View = 0);
    // The timeline owner alone may request a step. Pure display runs never advance it.
    bool AdvanceFrom(std::uint64_t PreviousStep);
    template<class T> bool BindSample(FPort Port, const TSample<T>& Sample, FSampleTime Time,
                                      FViewKey View = 0)
    {
        if (!Time.Accepts(Sample.Step)) return RejectTime();
        return Supply(Port, Sample.Version, View, typeid(T), Sample.Value, Sample.Step);
    }
    template<class T> bool BindDelivery(TResourceRef<T> Port, const TDelivery<T>& Delivery,
                                        std::optional<FSampleTime> Time = {}, FViewKey View = 0)
    {
        if (!Delivery.Source) return RejectTime();
        const auto& Key = Delivery.Identity();
        if (Time && (!Key.OldestStep() || !Key.NewestStep() || !Time->Accepts(*Key.OldestStep())
            || *Key.NewestStep() > Time->Step)) return RejectTime();
        return Supply(Port, Key.Revision(), View, typeid(T), Delivery.Value, Key.OldestStep(),
                      Delivery.Source, Delivery.Semantic, Delivery.Width);
    }
    bool Request(const FDemand& Demand);
    [[nodiscard]] bool Prepare();
    // Reject every selected device operation, including unrelated extra roots.
    [[nodiscard]] bool PrepareHost();
    [[nodiscard]] std::vector<FPlannedKernel> Plan() const;
    // A missing decision means the port was culled or the plan is not available.
    [[nodiscard]] std::optional<FDecision> Explain(FPort Port, FViewKey View = 0) const noexcept;
    [[nodiscard]] bool Execute();
    template<class T> [[nodiscard]] std::shared_ptr<const T> Get(FPort Port, FViewKey View = 0) const
    {
        return std::static_pointer_cast<const T>(Result(Port, View, typeid(T)));
    }
    [[nodiscard]] std::optional<std::uint64_t> ActualStep(FPort Port, FViewKey View = 0) const noexcept;
    [[nodiscard]] std::optional<FValueIdentity> Identity(FPort Port, FViewKey View = 0) const noexcept;
    template<class T> [[nodiscard]] std::optional<TDelivery<T>> Deliver(TResourceRef<T> Port, FViewKey View = 0) const
    {
        const auto Key = Identity(Port, View);
        const auto Desc = DeliverySource(Port);
        auto Value = Get<T>(Port, View);
        if (!Key || !Desc || !Value) return {};
        return TDelivery<T>(std::move(Value), *Key, Desc->Semantic, Desc->Width);
    }
    [[nodiscard]] bool Commit();
    void Cancel() noexcept;
    [[nodiscard]] const std::string& Error() const noexcept;
    [[nodiscard]] const FRunStats& Stats() const noexcept;
private:
    friend struct Detail::FTaskAdapter;
    template<class T> friend class TTimeline;
    void RequireConfirmation();
    bool Publish(bool Confirmed);
    bool IsEvolutionFor(const FInstance& Instance, FPort Output, const void* Prior, FRevision Version) const;
    bool RejectTime();
    std::optional<FKernelDesc> DeliverySource(FPort) const noexcept;
    bool Supply(FPort, FRevision, FViewKey, const std::type_info&, std::shared_ptr<const void>,
                std::optional<std::uint64_t> Step = {}, std::shared_ptr<const FValueIdentity> Source = {},
                std::string_view Semantic = {}, unsigned Width = 0);
    std::shared_ptr<const void> Result(FPort, FViewKey, const std::type_info&) const;
    std::unique_ptr<Detail::FExecution> Exec;
};
} // namespace Maho::Compute
