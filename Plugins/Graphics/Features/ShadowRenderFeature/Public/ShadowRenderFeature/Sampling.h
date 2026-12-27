// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RDG/IRDG.h>
#include <RenderFramework/RenderRequirements.h>

#include <concepts>
#include <cstdint>
#include <type_traits>
#include <utility>
#include <variant>

namespace Maho::Shadow
{
enum class ELocal { Point, Spot };

// One policy is both a bound output and the description of how to consume it.
// Source() implements SampleDirectionalShadow(world, normal, pixel) and
// SampleLocalShadow(projection, world, pixel). Both return visibility in [0,1].
template<class T>
concept CSamplingPolicy = std::copyable<T> && std::default_initializable<T> &&
    requires(const T& Value, const FRDGGraphView& Graph, const FShaderFloat3& Position)
{
    { T::Requirements } -> std::convertible_to<FRenderRequirements>;
    { T::Source() } -> std::convertible_to<const char*>;
    { Value.GetParameters() } -> std::same_as<const typename T::FParameters&>;
    { Value.IsEnabled() } noexcept -> std::same_as<bool>;
    { Value.IsValidFor(Graph) } noexcept -> std::same_as<bool>;
    { Value.MatchesLocalLight(1u, ELocal::Point, Position, 1.f) } noexcept -> std::same_as<bool>;
};

struct FNoShadow final
{
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr FRenderRequirements Requirements{};
    [[nodiscard]] static constexpr const char* Source() noexcept
    {
        return R"glsl(
float SampleDirectionalShadow(vec3 world, vec3 normal, vec2 pixel) { return 1.0; }
float SampleLocalShadow(uint projection, vec3 world, vec2 pixel) { return 1.0; }
)glsl";
    }
    [[nodiscard]] const FParameters& GetParameters() const noexcept { return Empty; }
    [[nodiscard]] bool IsEnabled() const noexcept { return false; }
    [[nodiscard]] bool IsValidFor(const FRDGGraphView& Graph) const noexcept { return Graph.GetGraphId() != 0; }
    [[nodiscard]] bool MatchesLocalLight(std::uint32_t, ELocal, const FShaderFloat3&, float) const noexcept
    {
        return false;
    }
private:
    FParameters Empty{};
};

namespace Detail
{
template<class T, class... Ts>
inline constexpr bool Unique = (std::size_t{0} + ... + std::size_t(std::same_as<T, Ts>)) == 1;

// The alternatives are supplied by the project. No backend names, indices
// or layout-specific resources belong in this shared interface.
template<CSamplingPolicy... Policies>
class TSampling final
{
    std::variant<FNoShadow, Policies...> Output;
public:
    template<class T>
        requires (std::same_as<std::remove_cvref_t<T>, Policies> || ...)
    [[nodiscard]] bool Set(T&& Value, const FRDGGraphView& Graph)
    {
        if (IsEnabled() || !Value.IsEnabled() || !Value.IsValidFor(Graph)) return false;
        Output.template emplace<std::remove_cvref_t<T>>(std::forward<T>(Value));
        return true;
    }

    template<class T>
        requires (std::same_as<T, FNoShadow> || (std::same_as<T, Policies> || ...))
    [[nodiscard]] const T* Get() const noexcept { return std::get_if<T>(&Output); }

    template<class Fn>
    decltype(auto) Visit(Fn&& Function) const { return std::visit(std::forward<Fn>(Function), Output); }

    [[nodiscard]] bool IsEnabled() const noexcept { return !std::holds_alternative<FNoShadow>(Output); }
    [[nodiscard]] bool IsValidFor(const FRDGGraphView& Graph) const noexcept
    {
        return !Output.valueless_by_exception() && Visit([&](const auto& Packet) { return Packet.IsValidFor(Graph); });
    }
};
} // namespace Detail
} // namespace Maho::Shadow
