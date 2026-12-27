// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <cstddef>
#include <tuple>
#include <type_traits>

namespace Maho::Detail
{
// Private graph interfaces can be wired statically. Optional or external
// per-view images still require validation on the graph that owns them.
template<class T, class = void> struct TProduces { using Type = std::tuple<>; };
template<class T> struct TProduces<T, std::void_t<typename T::FProduces>> { using Type = typename T::FProduces; };
template<class T, class = void> struct TConsumes { using Type = std::tuple<>; };
template<class T> struct TConsumes<T, std::void_t<typename T::FConsumes>> { using Type = typename T::FConsumes; };

template<class T, class = void> struct TCompletion { using Type = std::tuple<>; };
template<class T> struct TCompletion<T, std::void_t<typename T::FCompletion>> { using Type = typename T::FCompletion; };

template<class Pin, class... T>
consteval std::size_t CountPin(std::tuple<T...>*)
{
    return (std::size_t{0} + ... + std::size_t(std::is_same_v<Pin, T>));
}

// Shared layouts (for example a shadow sampling set) may have multiple
// producers for disjoint views. A producer may constrain its peers without
// teaching this framework about the particular data type.
template<class Source, class... Peers>
consteval bool AcceptsPeers()
{
    if constexpr (requires { Source::template CanComposeWith<Peers...>(); })
        return Source::template CanComposeWith<Peers...>();
    else return true;
}

template<class... T>
struct TRenderWiring
{
    template<class Pin, class Producer>
    static constexpr std::size_t Count = CountPin<Pin>(static_cast<typename TProduces<Producer>::Type*>(nullptr));

    template<class Pin>
    static constexpr bool Unique = (Count<Pin, T> + ... + 0) == 1;

    template<class Consumer, class Pin>
    static constexpr bool Wired = Unique<Pin> &&
        ((Count<Pin, T> && T::Order < Consumer::Order && T::Required) || ...);

    // Some operations are split around a depth producer. In a selected
    // feedback path the downstream completion is mandatory, even if no
    // later pass in this recipe reads its diagnostic output.
    template<class Source, class Pin>
    static constexpr bool Completed = Unique<Pin> &&
        ((Count<Pin, T> && T::Order > Source::Order && T::Required) || ...);

    template<class Consumer, class... Input, class... Output, class... Tail>
    static consteval bool Check(std::tuple<Input...>*, std::tuple<Output...>*, std::tuple<Tail...>*)
    {
        return (Wired<Consumer, Input> && ...) && (Unique<Output> && ...)
            && (Completed<Consumer, Tail> && ...);
    }

    static constexpr bool Valid = sizeof...(T) > 0 &&
        (Check<T>(static_cast<typename TConsumes<T>::Type*>(nullptr),
                  static_cast<typename TProduces<T>::Type*>(nullptr),
                  static_cast<typename TCompletion<T>::Type*>(nullptr)) && ...);
};
} // namespace Maho::Detail
