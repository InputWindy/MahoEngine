// Adapted from Maho2 Render/ShaderCompiler (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Standalone GLSL -> SPIR-V shader compiler service (`IShaderCompiler`).
/// @note Zero third-party headers cross this boundary. `shaderc` is private inside the
///       default `MahoShaderCompiler` implementation and can be replaced or omitted at build time.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <RHI/ShaderParameters.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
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

/// Inline source or a path in the optional VFS service. All views are borrowed
/// for compilation only. The compiler never stores application objects.
struct FShaderStageSource
{
	std::string_view Source;
	bool FromFile = false;
};

struct FShaderProgramSource
{
	FShaderStageSource Compute{}, Vertex{}, Fragment{};
	FShaderGroupSize GroupSize{};
	bool UseBindless = false;
};

/// Only the compiler can pair a program with a shader type. No variant can
/// adopt a foreign program, mutate bindings or silently change its group size.
template<class S>
class TCompiledShader final
{
	friend class IShaderCompiler;
	FShaderProgram Program;
	explicit TCompiledShader(FShaderProgram&& In) noexcept : Program(std::move(In)) {}

public:
	TCompiledShader() = default;
	[[nodiscard]] const FShaderProgram& GetProgram() const & noexcept { return Program; }
	const FShaderProgram& GetProgram() const && = delete;

	[[nodiscard]] explicit operator bool() const noexcept
	{
		if constexpr (requires { S::GroupSize; }) return !Program.Compute.empty();
		else return !Program.Vertex.empty() && !Program.Fragment.empty();
	}
};

/// @brief Thread-safe shader compilation service.
///        Concurrent calls are independent, including during stop with a valid lease.
///        Failure clears the words and supplies a diagnostic. Allocation failures may propagate.
class IShaderCompiler
{
protected:
	virtual ~IShaderCompiler() = default;

	// Return an empty program and a diagnostic on failure. On success each
	// declaration has one binding in order, including inactive resources.
	[[nodiscard]] virtual FShaderProgram CompileProgram(const FShaderProgramSource& Sources,
		std::span<const FShaderField> Fields, std::string& Error) const = 0;

public:
	/// Persistent cache key component. Includes implementation, toolchain, target and options.
	/// The returned view is borrowed for the duration of the service lease.
	[[nodiscard]] virtual std::string_view GetCacheIdentity() const noexcept = 0;

	/// Prepare a complete program before graph construction. Each stage must
	/// include <Maho/Parameters.glsl> once. SourceFile variants use virtual
	/// paths and fail explicitly if VFS is not installed. No RHI device needed.
	template<class S>
	[[nodiscard]] TCompiledShader<S> Compile(std::string& Error) const
	{
		FShaderProgramSource Sources{};
		if constexpr (requires { S::GroupSize; })
		{
			static_assert((requires { S::Source; }) != (requires { S::SourceFile; }),
				"Provide one compute Source or SourceFile");
			Sources.GroupSize = S::GroupSize;
			if constexpr (requires { S::Source; }) Sources.Compute = {S::Source};
			else Sources.Compute = {S::SourceFile, true};
		}
		else
		{
			static_assert((requires { S::VertexSource; }) != (requires { S::VertexSourceFile; })
				&& (requires { S::FragmentSource; }) != (requires { S::FragmentSourceFile; }),
				"Provide one vertex and one fragment source");
			if constexpr (requires { S::VertexSource; }) Sources.Vertex = {S::VertexSource};
			else Sources.Vertex = {S::VertexSourceFile, true};
			if constexpr (requires { S::FragmentSource; }) Sources.Fragment = {S::FragmentSource};
			else Sources.Fragment = {S::FragmentSourceFile, true};
		}
		return TCompiledShader<S>(CompileProgram(Sources, GetShaderFields<typename S::FParameters>(), Error));
	}

	// Attachment-time compute variants share the fixed parameter layout and
	// workgroup size of their type, including generated vertex evaluation.
	template<class S> requires requires { S::GroupSize; }
	[[nodiscard]] TCompiledShader<S> CompileCompute(const typename S::FSourceInputs& Inputs,
		std::string& Error) const
	{
		const auto Compute = S::BuildSource(Inputs);
		FShaderProgramSource Sources{};
		if constexpr (requires { S::UsesBindless(Inputs); }) Sources.UseBindless = S::UsesBindless(Inputs);
		Sources.Compute = {Compute};
		Sources.GroupSize = S::GroupSize;
		return TCompiledShader<S>(CompileProgram(Sources, GetShaderFields<typename S::FParameters>(), Error));
	}

	/// Graphics variants with attachment-time library inputs. The shader type
	/// supplies both stages and the matching parameter layout, just as in Compile.
	template<class S> requires (!requires { S::GroupSize; })
	[[nodiscard]] TCompiledShader<S> CompileGraphics(const typename S::FSourceInputs& Inputs,
		std::string& Error) const
	{
		const auto Vertex = S::BuildVertex(Inputs);
		const auto Fragment = S::BuildFragment(Inputs);
		FShaderProgramSource Sources{};
		if constexpr (requires { S::UsesBindless(Inputs); }) Sources.UseBindless = S::UsesBindless(Inputs);
		Sources.Vertex = {Vertex};
		Sources.Fragment = {Fragment};
		return TCompiledShader<S>(CompileProgram(Sources, GetShaderFields<typename S::FParameters>(), Error));
	}

	/// @brief Compiles one GLSL stage to SPIR-V 1.3 for the Vulkan 1.1 environment.
	/// The caller is responsible for optional feature requirements of its shader.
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
