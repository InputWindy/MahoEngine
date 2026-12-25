// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Zero-macro C++20 fluent query builder for `IECSRegistry`, integrated with `Runtime/Async`.
#pragma once

#include <ECS/IECS.h>
#include <Runtime/Async/TaskSystem.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho
{
namespace Detail
{

template <typename Fn>
struct TCallableTraits : TCallableTraits<decltype(&Fn::operator())> {};

template <typename R, typename... A>
struct TCallableTraits<R (*)(A...)>
{
    using FArgs = std::tuple<A...>;
    static constexpr bool bIsConstCallable = true;
};

template <typename R, typename... A>
struct TCallableTraits<R(A...)>
{
    using FArgs = std::tuple<A...>;
    static constexpr bool bIsConstCallable = true;
};

template <typename C, typename R, typename... A>
struct TCallableTraits<R (C::*)(A...)>
{
    using FArgs = std::tuple<A...>;
    static constexpr bool bIsConstCallable = false;
};

template <typename C, typename R, typename... A>
struct TCallableTraits<R (C::*)(A...) const>
{
    using FArgs = std::tuple<A...>;
    static constexpr bool bIsConstCallable = true;
};

template <typename C, typename R, typename... A>
struct TCallableTraits<R (C::*)(A...) noexcept>
{
    using FArgs = std::tuple<A...>;
    static constexpr bool bIsConstCallable = false;
};

template <typename C, typename R, typename... A>
struct TCallableTraits<R (C::*)(A...) const noexcept>
{
    using FArgs = std::tuple<A...>;
    static constexpr bool bIsConstCallable = true;
};

template <typename TArg>
struct TArgResolver
{
    using FValue = std::remove_cvref_t<TArg>;

    static constexpr bool bIsEntity = std::is_same_v<FValue, FEntity>;
    static constexpr bool bIsWrite  = !bIsEntity && std::is_lvalue_reference_v<TArg>
        && !std::is_const_v<std::remove_reference_t<TArg>>;

    static_assert(bIsEntity || std::is_lvalue_reference_v<TArg>,
        "Query lambda component parameter must be `const T&` (read) or `T&` (write)");
    static_assert(bIsEntity || CComponent<FValue>,
        "Query lambda component parameter must satisfy CComponent");
    static_assert(!(bIsEntity && bIsWrite),
        "FEntity is read-only: pass by value or `const FEntity&`");
    static_assert(bIsEntity || !std::is_empty_v<FValue>,
        "Tag component has no column: filter with WithAll<Tag>() / WithNone<Tag>()");

    using FColumn = std::conditional_t<bIsEntity,
        const FEntity*,
        std::conditional_t<bIsWrite, FValue*, const FValue*>>;

    [[nodiscard]] static FColumn ResolveColumn(const FEntityChunkView& Chunk) noexcept
    {
        if constexpr (bIsEntity) { return Chunk.Entities; }
        else
        {
            void* Address = (Chunk.GetColumnDataFn != nullptr)
                ? Chunk.GetColumnDataFn(Chunk.ChunkHandle, TypeToken<FValue>())
                : nullptr;
            return static_cast<FColumn>(Address);
        }
    }

    [[nodiscard]] static decltype(auto) At(FColumn Column, std::size_t Row) noexcept
    {
        return (Column[Row]);
    }
};

template <typename Fn, typename... TArgs, std::size_t... I>
void InvokeChunkRowsTyped(Fn& Callable, const FEntityChunkView& Chunk, std::tuple<TArgs...>*,
    std::index_sequence<I...>)
{
    const std::tuple<typename TArgResolver<TArgs>::FColumn...> Columns{
        TArgResolver<TArgs>::ResolveColumn(Chunk)...
    };
    const std::size_t Count = Chunk.EntityCount;
    for (std::size_t Row = 0; Row < Count; ++Row)
    {
        Callable(TArgResolver<TArgs>::At(std::get<I>(Columns), Row)...);
    }
}

template <typename Fn>
void InvokeChunkRows(Fn& Callable, const FEntityChunkView& Chunk)
{
    using FArgs = typename TCallableTraits<std::remove_cvref_t<Fn>>::FArgs;
    InvokeChunkRowsTyped(Callable, Chunk, static_cast<FArgs*>(nullptr),
        std::make_index_sequence<std::tuple_size_v<FArgs>>{});
}

inline void PushUnique(std::vector<const void*>& Types, const void* TypeId)
{
    if (std::find(Types.begin(), Types.end(), TypeId) == Types.end())
    {
        Types.push_back(TypeId);
    }
}

template <typename TArg>
void AppendReflectedAccess(std::vector<const void*>& InOutAll, std::vector<const void*>& InOutWrite)
{
    using FValue = std::remove_cvref_t<TArg>;
    if constexpr (!std::is_same_v<FValue, FEntity>)
    {
        (void)sizeof(TArgResolver<TArg>);
        PushUnique(InOutAll, TypeToken<FValue>());
        if constexpr (TArgResolver<TArg>::bIsWrite)
        {
            PushUnique(InOutWrite, TypeToken<FValue>());
        }
    }
}

template <typename... TArgs>
void AppendReflectedSignature(std::tuple<TArgs...>*, std::vector<const void*>& InOutAll,
    std::vector<const void*>& InOutWrite)
{
    (AppendReflectedAccess<TArgs>(InOutAll, InOutWrite), ...);
}

template <typename TAccess>
struct TAccessResolver;

template <typename T>
struct TAccessResolver<TRead<T>>
{
    [[nodiscard]] static TReadSpan<T> MakeSpan(const FEntityChunkView& Chunk) noexcept
    {
        return Chunk.template ReadColumn<T>();
    }
    static void Append(std::vector<const void*>& InOutAll, std::vector<const void*>&)
    {
        PushUnique(InOutAll, TypeToken<T>());
    }
};

template <typename T>
struct TAccessResolver<TWrite<T>>
{
    [[nodiscard]] static TWriteSpan<T> MakeSpan(const FEntityChunkView& Chunk) noexcept
    {
        return Chunk.template WriteColumn<T>();
    }
    static void Append(std::vector<const void*>& InOutAll, std::vector<const void*>& InOutWrite)
    {
        PushUnique(InOutAll, TypeToken<T>());
        PushUnique(InOutWrite, TypeToken<T>());
    }
};

template <typename Fn, typename... TAccesses>
void InvokeChunkWithSpans(const Fn& Callable, const FEntityChunkView& Chunk)
{
    Callable(Chunk, TAccessResolver<TAccesses>::MakeSpan(Chunk)...);
}

inline void DeclareComponentClaims(FTaskBuilder& Builder, IECSRegistry& Registry,
    const std::vector<const void*>& AllTypes, const std::vector<const void*>& WriteTypes)
{
    for (const void* TypeId : AllTypes)
    {
        std::uint8_t* Token = Registry.GetOrCreateComponentLedgerTokenRaw(TypeId);
        if (Token == nullptr) { continue; }
        const bool bWritten = std::find(WriteTypes.begin(), WriteTypes.end(), TypeId) != WriteTypes.end();
        if (bWritten) { (void)Builder.Write(*Token); }
        else          { (void)Builder.Read(*Token); }
    }
}

} // namespace Detail

class FEntityQueryBuilder
{
public:
    explicit FEntityQueryBuilder(IECSRegistry& InRegistry) noexcept
        : Registry(&InRegistry), ConstRegistry(&InRegistry) {}

    explicit FEntityQueryBuilder(const IECSRegistry& InRegistry) noexcept
        : Registry(nullptr), ConstRegistry(&InRegistry) {}

    template <CComponent... Ts>
    FEntityQueryBuilder& WithAll()
    {
        (Detail::PushUnique(WithAllTypes, TypeToken<Ts>()), ...);
        return *this;
    }

    template <CComponent... Ts>
    FEntityQueryBuilder& WithNone()
    {
        (Detail::PushUnique(WithNoneTypes, TypeToken<Ts>()), ...);
        return *this;
    }

    template <CComponent... Ts>
    FEntityQueryBuilder& WithAny()
    {
        (Detail::PushUnique(WithAnyTypes, TypeToken<Ts>()), ...);
        return *this;
    }

    template <CComponent T>
    FEntityQueryBuilder& WithChanged(std::uint64_t SinceFrame)
    {
        ChangedFilters.push_back(FChangeFilterDesc{ TypeToken<T>(), SinceFrame, false });
        return *this;
    }

    /// @brief Filters chunks whose component column `T` was mutated after `SinceWriteVersion`
    ///        (monotonic `IECSRegistry::GetWriteVersion()`). Unlike frame-based `WithChanged`,
    ///        this accurately catches mutations occurring between `BeginFrame()` calls or multiple
    ///        sync passes inside the same frame.
    template <CComponent T>
    FEntityQueryBuilder& WithChangedSinceVersion(std::uint64_t SinceWriteVersion)
    {
        ChangedFilters.push_back(FChangeFilterDesc{ TypeToken<T>(), SinceWriteVersion, true });
        return *this;
    }

    FEntityQueryBuilder& WithPartitionGroup(FChunkGroupId Group) noexcept
    {
        bFilterPartitionGroup = true;
        PartitionGroup        = Group;
        return *this;
    }

    FEntityQueryBuilder& WithInactive(bool bInclude = true) noexcept
    {
        bIncludeInactive = bInclude;
        return *this;
    }

    void CollectChunks(std::vector<FEntityChunkView>& OutChunks) const
    {
        std::vector<const void*> AllTypes     = WithAllTypes;
        std::vector<const void*> WrittenTypes = WriteTypes;
        CollectChunks(AllTypes, WrittenTypes, OutChunks);
    }

    [[nodiscard]] std::size_t Count() const
    {
        std::vector<FEntityChunkView> Chunks;
        CollectChunks(Chunks);
        std::size_t Total = 0;
        for (const FEntityChunkView& Chunk : Chunks) { Total += Chunk.EntityCount; }
        return Total;
    }

    [[nodiscard]] std::size_t ChunkCount() const
    {
        std::vector<FEntityChunkView> Chunks;
        CollectChunks(Chunks);
        return Chunks.size();
    }

    template <typename Fn>
    void ForEach(Fn&& Body) const
    {
        using FArgs = typename Detail::TCallableTraits<std::remove_cvref_t<Fn>>::FArgs;
        std::vector<const void*> AllTypes     = WithAllTypes;
        std::vector<const void*> WrittenTypes = WriteTypes;
        Detail::AppendReflectedSignature(static_cast<FArgs*>(nullptr), AllTypes, WrittenTypes);
        if (Registry == nullptr && !WrittenTypes.empty()) { return; }

        std::vector<FEntityChunkView> Chunks;
        CollectChunks(AllTypes, WrittenTypes, Chunks);
        auto Callable = std::forward<Fn>(Body);
        for (const FEntityChunkView& Chunk : Chunks)
        {
            Detail::InvokeChunkRows(Callable, Chunk);
        }
    }

    template <typename Fn>
    FTaskHandle ScheduleParallel(FTaskSystem& Tasks, std::string_view Name, Fn&& Body) const
    {
        using FDecayFn = std::remove_cvref_t<Fn>;
        using FTraits  = Detail::TCallableTraits<FDecayFn>;
        static_assert(FTraits::bIsConstCallable,
            "ScheduleParallel requires a const-invocable functor (do not use `mutable` lambdas across worker threads)");
        if (Registry == nullptr) { return KInvalidTaskHandle; }

        std::vector<const void*> AllTypes     = WithAllTypes;
        std::vector<const void*> WrittenTypes = WriteTypes;
        Detail::AppendReflectedSignature(static_cast<typename FTraits::FArgs*>(nullptr), AllTypes, WrittenTypes);

        auto Chunks = std::make_shared<std::vector<FEntityChunkView>>();
        CollectChunks(AllTypes, WrittenTypes, *Chunks);
        if (Chunks->empty()) { return KInvalidTaskHandle; }

        auto SharedBody = std::make_shared<const FDecayFn>(std::forward<Fn>(Body));
        IECSRegistry* const RegistryPtr = Registry;

        return Tasks.ParallelFor(Name, Chunks->size(), 1,
            [Chunks, SharedBody, RegistryPtr, AllTypes, WrittenTypes](FTaskBuilder& Builder)
            {
                Detail::DeclareComponentClaims(Builder, *RegistryPtr, AllTypes, WrittenTypes);
                return [Chunks, SharedBody](std::size_t Begin, std::size_t End)
                {
                    for (std::size_t Index = Begin; Index < End; ++Index)
                    {
                        Detail::InvokeChunkRows(*SharedBody, (*Chunks)[Index]);
                    }
                };
            });
    }

    template <typename... TAccesses, typename Fn>
    FTaskHandle ScheduleChunk(FTaskSystem& Tasks, std::string_view Name, Fn&& Body) const
    {
        static_assert(sizeof...(TAccesses) > 0, "ScheduleChunk<TAccesses...> needs at least one TRead/TWrite");
        using FDecayFn = std::remove_cvref_t<Fn>;
        static_assert(Detail::TCallableTraits<FDecayFn>::bIsConstCallable,
            "ScheduleChunk requires a const-invocable functor");
        if (Registry == nullptr) { return KInvalidTaskHandle; }

        std::vector<const void*> AllTypes     = WithAllTypes;
        std::vector<const void*> WrittenTypes = WriteTypes;
        (Detail::TAccessResolver<TAccesses>::Append(AllTypes, WrittenTypes), ...);

        auto Chunks = std::make_shared<std::vector<FEntityChunkView>>();
        CollectChunks(AllTypes, WrittenTypes, *Chunks);
        if (Chunks->empty()) { return KInvalidTaskHandle; }

        auto SharedBody = std::make_shared<const FDecayFn>(std::forward<Fn>(Body));
        IECSRegistry* const RegistryPtr = Registry;

        return Tasks.ParallelFor(Name, Chunks->size(), 1,
            [Chunks, SharedBody, RegistryPtr, AllTypes, WrittenTypes](FTaskBuilder& Builder)
            {
                Detail::DeclareComponentClaims(Builder, *RegistryPtr, AllTypes, WrittenTypes);
                return [Chunks, SharedBody](std::size_t Begin, std::size_t End)
                {
                    for (std::size_t Index = Begin; Index < End; ++Index)
                    {
                        Detail::InvokeChunkWithSpans<FDecayFn, TAccesses...>(*SharedBody, (*Chunks)[Index]);
                    }
                };
            });
    }

private:
    void CollectChunks(std::vector<const void*>& AllTypes, std::vector<const void*>& WrittenTypes,
        std::vector<FEntityChunkView>& OutChunks) const
    {
        FEntityQueryDesc Desc{};
        Desc.WithAll               = AllTypes;
        Desc.WithNone              = WithNoneTypes;
        Desc.WithAny               = WithAnyTypes;
        Desc.ChangedFilters        = ChangedFilters;
        Desc.WriteTypes            = WrittenTypes;
        Desc.bFilterPartitionGroup = bFilterPartitionGroup;
        Desc.PartitionGroup        = PartitionGroup;
        Desc.bIncludeInactive      = bIncludeInactive;

        if (Registry != nullptr)            { Registry->QueryChunksRaw(Desc, OutChunks); }
        else if (ConstRegistry != nullptr)  { ConstRegistry->QueryChunksConstRaw(Desc, OutChunks); }
    }

    IECSRegistry*                  Registry      = nullptr;
    const IECSRegistry*            ConstRegistry = nullptr;
    std::vector<const void*>       WithAllTypes;
    std::vector<const void*>       WithNoneTypes;
    std::vector<const void*>       WithAnyTypes;
    std::vector<const void*>       WriteTypes;
    std::vector<FChangeFilterDesc> ChangedFilters;
    bool                           bFilterPartitionGroup = false;
    FChunkGroupId                  PartitionGroup        = KGlobalChunkGroup;
    bool                           bIncludeInactive      = false;
};

inline FEntityQueryBuilder IECSRegistry::Query() { return FEntityQueryBuilder(*this); }
inline FEntityQueryBuilder IECSRegistry::Query() const { return FEntityQueryBuilder(*this); }

} // namespace Maho
