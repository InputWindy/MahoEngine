// Adapted from Maho2 Render/ShaderCompiler (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Standalone GLSL -> SPIR-V shader compiler service (`IShaderCompiler`).
/// @note Zero third-party headers cross this boundary. `shaderc` is statically isolated inside the
///       default `MahoShaderCompiler` implementation and can be replaced or omitted at build time.
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

enum class EShaderStageType : std::uint8_t
{
	Vertex   = 0,
	Fragment = 1,
	Compute  = 2,
};

[[nodiscard]] constexpr const char* ToString(EShaderStageType Stage) noexcept
{
	switch (Stage)
	{
	case EShaderStageType::Vertex:   return "Vertex";
	case EShaderStageType::Fragment: return "Fragment";
	case EShaderStageType::Compute:  return "Compute";
	}
	return "Unknown";
}

/// @brief Thread-safe shader compilation service.
///        Every call uses an isolated compiler instance so worker threads may compile concurrently.
class IShaderCompiler
{
protected:
	virtual ~IShaderCompiler() = default;

public:
	/// @brief Compiles one GLSL stage (`Vertex` / `Fragment` / `Compute`) to SPIR-V words.
	///        Targets Vulkan 1.1 (SPIR-V 1.3) first and retries Vulkan 1.2 (SPIR-V 1.5) when the
	///        source uses descriptor indexing, buffer device address, or subgroup extensions.
	[[nodiscard]] virtual bool CompileGlslStageToSpirv(std::string_view Source, EShaderStageType Stage,
		std::string_view DebugName, std::vector<std::uint32_t>& OutSpirv) const = 0;

	/// @brief Compiles one GLSL stage and returns the full unparsed compiler diagnostic text on failure.
	[[nodiscard]] virtual bool CompileGlslStageToSpirvWithDiagnostics(std::string_view Source,
		EShaderStageType Stage, std::string_view DebugName,
		std::vector<std::uint32_t>& OutSpirv, std::string& OutErrorMessage) const = 0;

	/// @brief Convenience overload for vertex (`bIsFragment == false`) / fragment (`true`).
	[[nodiscard]] bool CompileGlslToSpirv(std::string_view Source, bool bIsFragment,
		std::vector<std::uint32_t>& OutSpirv, std::string_view DebugName = {}) const
	{
		return CompileGlslStageToSpirv(Source,
			bIsFragment ? EShaderStageType::Fragment : EShaderStageType::Vertex, DebugName, OutSpirv);
	}
};

/// @brief Acquires a lifetime-protected lease on the shader compiler service.
[[nodiscard]] inline TServiceLease<IShaderCompiler> GetShaderCompiler(
	const FServiceRegistry& Services = GetServiceRegistry())
{
	return Services.Acquire<IShaderCompiler>();
}

} // namespace Maho
