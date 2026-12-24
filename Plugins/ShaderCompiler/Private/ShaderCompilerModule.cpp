// Adapted from Maho2 Render/ShaderCompiler (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Standalone `MahoShaderCompiler` plugin: statically isolates `shaderc`.

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <ShaderCompiler/IShaderCompiler.h>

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
	return shaderc_vertex_shader;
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

[[nodiscard]] bool NeedsVulkan12Target(std::string_view Source) noexcept
{
	return Source.find("GL_EXT_nonuniform_qualifier") != std::string_view::npos
		|| Source.find("nonuniformEXT") != std::string_view::npos
		|| Source.find("GL_EXT_descriptor_indexing") != std::string_view::npos
		|| Source.find("GL_EXT_buffer_reference") != std::string_view::npos
		|| Source.find("GL_KHR_shader_subgroup") != std::string_view::npos;
}

[[nodiscard]] shaderc::SpvCompilationResult CompileForTarget(shaderc::Compiler& Compiler,
	std::string_view Source, EShaderStageType Stage, const std::string& Name,
	shaderc_env_version Target)
{
	shaderc::CompileOptions Options;
	Options.SetSourceLanguage(shaderc_source_language_glsl);
	Options.SetTargetEnvironment(shaderc_target_env_vulkan, Target);
	Options.SetOptimizationLevel(shaderc_optimization_level_performance);
	return Compiler.CompileGlslToSpv(Source.data(), Source.size(), ToShaderCStage(Stage),
		Name.c_str(), Options);
}

class FShaderCompilerModule final : public IModule, public IShaderCompiler
{
public:
	bool Startup(FModuleContext& Context) override
	{
		return Context.Services.Register<IShaderCompiler>(this);
	}

	void Shutdown(FModuleContext& Context) override
	{
		Context.Services.Unregister<IShaderCompiler>(this);
	}

	bool CompileGlslStageToSpirv(std::string_view Source, EShaderStageType Stage,
		std::string_view DebugName, std::vector<std::uint32_t>& OutSpirv) const override
	{
		std::string Diagnostic;
		return CompileGlslStageToSpirvWithDiagnostics(Source, Stage, DebugName, OutSpirv, Diagnostic);
	}

	bool CompileGlslStageToSpirvWithDiagnostics(std::string_view Source, EShaderStageType Stage,
		std::string_view DebugName, std::vector<std::uint32_t>& OutSpirv,
		std::string& OutErrorMessage) const override
	{
		OutSpirv.clear();
		OutErrorMessage.clear();
		if (Source.empty())
		{
			MAHO_LOG_ERROR("ShaderCompiler", "CompileGlslStageToSpirv rejected empty GLSL source");
			OutErrorMessage = "the GLSL source is empty";
			return false;
		}

		const std::string Name = MakeShaderName(DebugName, Stage);

		shaderc::Compiler Compiler;
		shaderc::SpvCompilationResult Result =
			CompileForTarget(Compiler, Source, Stage, Name, shaderc_env_version_vulkan_1_1);

		if (Result.GetCompilationStatus() != shaderc_compilation_status_success
			&& NeedsVulkan12Target(Source))
		{
			MAHO_LOG_INFO("ShaderCompiler",
				"{} needs descriptor indexing / BDA / subgroup ops; retrying at Vulkan 1.2 target",
				Name);
			Result = CompileForTarget(Compiler, Source, Stage, Name, shaderc_env_version_vulkan_1_2);
		}

		if (Result.GetCompilationStatus() != shaderc_compilation_status_success)
		{
			OutErrorMessage.assign(Result.GetErrorMessage().data(), Result.GetErrorMessage().size());
			if (OutErrorMessage.empty())
			{
				OutErrorMessage = "the GLSL compiler failed without reporting a message";
			}
			MAHO_LOG_ERROR("ShaderCompiler", "GLSL compile failed ({}): {}", Name, OutErrorMessage);
			return false;
		}

		OutSpirv.assign(Result.cbegin(), Result.cend());
		if (OutSpirv.empty())
		{
			MAHO_LOG_ERROR("ShaderCompiler", "GLSL compile produced no SPIR-V words ({})", Name);
			OutErrorMessage = "the GLSL compiler produced no SPIR-V words";
			return false;
		}
		return true;
	}
};

} // namespace

} // namespace Maho::ShaderCompiler

static constexpr const char* KShaderCompilerDependencies[] = { "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::ShaderCompiler::FShaderCompilerModule, "ShaderCompiler",
	KShaderCompilerDependencies)
