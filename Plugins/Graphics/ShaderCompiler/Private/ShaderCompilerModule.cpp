// Adapted from Maho2 Render/ShaderCompiler (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Standalone `MahoShaderCompiler` plugin: privately links `shaderc`.

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include "ShaderProgram.h"

#if defined(_MSC_VER)
#	pragma warning(push, 0)
#endif
#include <shaderc/shaderc.hpp>
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

#include <string>
#include <string_view>
#include <vector>

namespace Maho::ShaderCompiler
{

namespace
{

[[nodiscard]] shaderc_shader_kind ToShaderCStage(EShaderStageType Stage) noexcept
{
	switch (Stage)
	{
	case EShaderStageType::Vertex:   return shaderc_vertex_shader;
	case EShaderStageType::Fragment: return shaderc_fragment_shader;
	case EShaderStageType::Compute:  return shaderc_compute_shader;
	}
	return shaderc_glsl_infer_from_source;
}

[[nodiscard]] const char* ToStageSuffix(EShaderStageType Stage) noexcept
{
	switch (Stage)
	{
	case EShaderStageType::Vertex:   return ".vert";
	case EShaderStageType::Fragment: return ".frag";
	case EShaderStageType::Compute:  return ".comp";
	}
	return ".glsl";
}

[[nodiscard]] std::string MakeShaderName(std::string_view DebugName, EShaderStageType Stage)
{
	std::string Name;
	if (DebugName.empty())
	{
		Name = "MahoShader";
	}
	else
	{
		Name.assign(DebugName.data(), DebugName.size());
	}
	Name += ToStageSuffix(Stage);
	return Name;
}

[[nodiscard]] shaderc::SpvCompilationResult CompileForTarget(const shaderc::Compiler& Compiler,
	std::string_view Source, EShaderStageType Stage, const std::string& Name)
{
	shaderc::CompileOptions Options;
	Options.SetSourceLanguage(shaderc_source_language_glsl);
	Options.SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_1);
	Options.SetTargetSpirv(shaderc_spirv_version_1_3);
	Options.SetOptimizationLevel(shaderc_optimization_level_performance);
	return Compiler.CompileGlslToSpv(Source.data(), Source.size(), ToShaderCStage(Stage),
		Name.c_str(), Options);
}

class FShaderCompilerModule final : public IModule, public IShaderCompiler
{
public:
	bool Startup(FModuleContext& Context) override
	{
		Services = &Context.Services;
		return Compiler.IsValid() && Context.Services.Register<IShaderCompiler>(this);
	}

	void Shutdown(FModuleContext& Context) override
	{
		Context.Services.Unregister<IShaderCompiler>(this);
	}

	std::string_view GetCacheIdentity() const noexcept override
	{
		return "shaderc:" MAHO_SHADERC_BUILD_ID ":glsl/vulkan1.1/spv1.3/perf/v2";
	}

	bool CompileGlslStageToSpirv(std::string_view Source, EShaderStageType Stage,
		std::string_view DebugName, std::vector<std::uint32_t>& OutSpirv) const override
	{
		std::string Diagnostic;
		const bool Success = CompileGlslStageToSpirvWithDiagnostics(Source, Stage, DebugName, OutSpirv, Diagnostic);
#if MAHO_WITH_LOGGING
		if (!Success)
		{
			try
			{
				if (auto Log = GetLog(*Services))
					Log->LogRaw(ELogLevel::Error, "ShaderCompiler", MakeShaderName(DebugName, Stage) + ": " + Diagnostic);
			}
			catch (...) {}
		}
#endif
		return Success;
	}

	bool CompileGlslStageToSpirvWithDiagnostics(std::string_view Source, EShaderStageType Stage,
		std::string_view DebugName, std::vector<std::uint32_t>& OutSpirv,
		std::string& OutErrorMessage) const override
	{
		OutSpirv.clear();
		OutErrorMessage.clear();
		if (ToShaderCStage(Stage) == shaderc_glsl_infer_from_source)
		{
			OutErrorMessage = "unsupported shader stage";
			return false;
		}
		if (Source.empty())
		{
			OutErrorMessage = "the GLSL source is empty";
			return false;
		}

		const std::string Name = MakeShaderName(DebugName, Stage);

		auto Result = CompileForTarget(Compiler, Source, Stage, Name);

		if (Result.GetCompilationStatus() != shaderc_compilation_status_success)
		{
			OutErrorMessage = Result.GetErrorMessage();
			if (OutErrorMessage.empty())
			{
				OutErrorMessage = "the GLSL compiler failed without reporting a message";
			}
			return false;
		}

		OutSpirv.assign(Result.cbegin(), Result.cend());
		if (OutSpirv.empty())
		{
			OutErrorMessage = "the GLSL compiler produced no SPIR-V words";
			return false;
		}
		return true;
	}

private:
	FShaderProgram CompileProgram(const FShaderProgramSource& Sources, std::span<const FShaderField> Fields,
		std::string& Error) const override
	{
		return CompileParameters(*this, Compiler, *Services, Sources, Fields, Error);
	}

	// shaderc permits concurrent const compile calls on one compiler. Keep the compiler
	// initialized until every service lease is gone. Per-request options remain isolated.
	const FServiceRegistry* Services = nullptr;
	shaderc::Compiler Compiler;
};

} // namespace

} // namespace Maho::ShaderCompiler

static constexpr const char* KShaderCompilerDependencies[] = { "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::ShaderCompiler::FShaderCompilerModule, "ShaderCompiler",
	KShaderCompilerDependencies)
