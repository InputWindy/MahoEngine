// Copyright (c) 2026 Maho Engine contributors.
#include "ShaderProgram.h"

#include <ShaderCompiler/GlslParameters.h>
#include <VFS/IVFS.h>

#if defined(_MSC_VER)
#	pragma warning(push, 0)
#endif
#include <shaderc/shaderc.hpp>
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

#include <memory>

namespace Maho::ShaderCompiler
{
namespace
{
using namespace GlslParameters;
using Words = std::vector<std::uint32_t>;

constexpr std::string_view IncludeName = "Maho/Parameters.glsl";
constexpr std::string_view Marker = "MAHO_PARAMETER_DECLARATIONS";
constexpr std::string_view IncludeFailure = "only one <Maho/Parameters.glsl> include is supported";

// shaderc owns this includer for a single preprocessing request. Never allocate,
// access a file or allow an exception to cross either C callback boundary.
class FParameterInclude final : public shaderc::CompileOptions::IncluderInterface
{
public:
	shaderc_include_result* GetInclude(const char* Name, shaderc_include_type Type,
		const char*, std::size_t) noexcept override
	{
		if (Included || !Name || Type != shaderc_include_type_standard || Name != IncludeName) return &Failure;
		Included = true;
		return &Result;
	}

	void ReleaseInclude(shaderc_include_result*) noexcept override {}
	bool Included = false;
private:
	shaderc_include_result Result{IncludeName.data(), IncludeName.size(), Marker.data(), Marker.size(), nullptr};
	shaderc_include_result Failure{"", 0, IncludeFailure.data(), IncludeFailure.size(), nullptr};
};

// The compiler preprocessor expands defines, removes comments and resolves
// #if before this check. Only the generated block may declare resources.
// Substitute after preprocessing so macros cannot change its ABI.
bool InsertParameters(std::string& Source, const std::string& Header)
{
	std::size_t At = std::string::npos;
	const std::string_view Text(Source);
	for (std::size_t I = 0; I < Text.size();)
	{
		if (Text[I] == '"') // #line source names
		{
			const auto End = Text.find('"', I + 1);
			if (End == std::string_view::npos) return false;
			I = End + 1;
			continue;
		}
		if (!IdentifierStart(Text[I]))
		{
			++I;
			continue;
		}
		const auto Begin = I++;
		while (I < Text.size() && IdentifierChar(Text[I])) ++I;
		const auto Token = Text.substr(Begin, I - Begin);
		if (Token == Marker)
		{
			if (At != std::string::npos) return false;
			At = Begin;
		}
		if (Token == "uniform" || Token == "buffer" || Token == "push_constant"
			|| Token == "local_size_x" || Token == "local_size_y" || Token == "local_size_z"
			|| Token == "local_size_x_id" || Token == "local_size_y_id" || Token == "local_size_z_id") return false;
	}
	if (At == std::string::npos) return false;
	Source.replace(At, Marker.size(), Header);
	return true;
}

// Optimized stages share one active descriptor set. Assign compact logical slots
// to their union, then rewrite direct decorations without a second compilation.
bool ResolveSlots(std::span<const FShaderField> Fields, FShaderProgram& Program, std::string& Error)
{
	const auto ForEachStage = [&](auto Visit)
	{
		const auto Resource = [&Visit, &Program](std::uint32_t Set, std::uint32_t& Index)
		{
			if (Set == SpirVBindings::BindlessSet)
				return Program.Layout.bUseBindless && Index == SpirVBindings::BindlessTexture;
			return Set == SpirVBindings::ResourceSet && Visit(Index);
		};
		return SpirVBindings::VisitBindings(Program.Compute, Resource)
			&& SpirVBindings::VisitBindings(Program.Vertex, Resource)
			&& SpirVBindings::VisitBindings(Program.Fragment, Resource);
	};
	if (!ForEachStage([&](std::uint32_t Index)
	{
		if (Index >= Fields.size() || GetShaderValueLayout(Fields[Index].Kind).Size) return false;
		Program.Bindings[Index].Active = true;
		return true;
	}))
	{
		Error = "generated SPIR-V contains an unexpected resource binding";
		return false;
	}

	auto& Layout = Program.Layout;
	std::vector<std::uint32_t> Physical(Fields.size());
	for (std::size_t I = 0; I < Fields.size(); ++I)
	{
		auto& B = Program.Bindings[I];
		const auto Kind = Fields[I].Kind;
		if (!B.Active || GetShaderValueLayout(Kind).Size) continue;
		if (Program.Compute.empty() && (Kind == EShaderField::WriteBuffer || Kind == EShaderField::ReadWriteBuffer
			|| Kind == EShaderField::WriteBufferU64 || Kind == EShaderField::ReadWriteBufferU64
			|| Kind == EShaderField::ReadTexture || Kind == EShaderField::WriteTexture || Kind == EShaderField::ReadWriteTexture))
		{
			Error = "graphics shaders cannot use storage images or writable buffers: " + std::string(Fields[I].Name);
			return false;
		}
		if (!AssignResource(Fields[I], Layout, B, Physical[I], Error)) return false;
	}
	return ForEachStage([&](std::uint32_t& Index)
	{
		Index = Physical[Index];
		return true;
	});
}
}

FShaderProgram CompileParameters(const IShaderCompiler& Owner, const shaderc::Compiler& Compiler,
	const FServiceRegistry& Services, const FShaderProgramSource& Sources,
	std::span<const FShaderField> Fields, std::string& Error)
{
	Error.clear();
	FShaderProgram Program;
	std::string Header;
	if (!Sources.Compute.Source.empty())
	{
		const auto [X, Y, Z] = Sources.GroupSize;
		if (X == 0 || Y == 0 || Z == 0)
		{
			Error = "invalid compute group size";
			return {};
		}
		Header += "layout(local_size_x=" + std::to_string(X) + ",local_size_y="
			+ std::to_string(Y) + ",local_size_z=" + std::to_string(Z) + ") in;\n";
	}
	if (!Emit(Fields, ESlots::Deferred, Program.Layout, Program.Bindings, Header, Error)) return {};

	if (Sources.UseBindless)
	{
		// Global sampled images occupy their own set. Never remap them into
		// the compact per-pass table. Their graph reads are supplied separately.
		Program.Layout.bUseBindless = true;
		Header = "#extension GL_EXT_nonuniform_qualifier : require\nlayout(set="
			+ std::to_string(SpirVBindings::BindlessSet) + ",binding="
			+ std::to_string(SpirVBindings::BindlessTexture)
			+ ") uniform sampler2D uMahoBindlessTextures[];\n" + Header;
	}

	const auto CompileStage = [&](FShaderStageSource Source, EShaderStageType Stage, shaderc_shader_kind Kind,
		Words& Target)
	{
		std::string Loaded;
		const auto Name = Source.FromFile ? std::string(Source.Source) : std::string(ToString(Stage));
		if (Source.FromFile)
		{
			const auto Vfs = GetVFS(Services);
			if (!Vfs || !Vfs->ReadTextFile(Source.Source, Loaded))
			{
				Error = "cannot read shader via VFS: " + Name;
				return false;
			}
			Source.Source = Loaded;
		}
		if (Source.Source.empty() || Source.Source.find('\0') != std::string_view::npos)
		{
			Error = "empty shader source or embedded NUL: " + Name;
			return false;
		}
		shaderc::CompileOptions Options;
		Options.SetSourceLanguage(shaderc_source_language_glsl);
		Options.SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_1);
		Options.SetTargetSpirv(shaderc_spirv_version_1_3);
		auto Include = std::make_unique<FParameterInclude>();
		const auto* State = Include.get();
		Options.SetIncluder(std::move(Include));
		const auto Result = Compiler.PreprocessGlsl(Source.Source.data(), Source.Source.size(), Kind, Name.c_str(), Options);
		if (Result.GetCompilationStatus() != shaderc_compilation_status_success)
		{
			Error = Result.GetErrorMessage();
			if (Error.empty()) Error = "shader preprocessing failed: " + Name;
			return false;
		}
		std::string Expanded(Result.cbegin(), Result.cend());
		if (!State->Included || !InsertParameters(Expanded, Header))
		{
			Error = Name + " requires one <Maho/Parameters.glsl> include and no manual resource or workgroup declarations";
			return false;
		}
		return Owner.CompileGlslStageToSpirvWithDiagnostics(Expanded, Stage, Name, Target, Error);
	};
	if (!Sources.Compute.Source.empty())
	{
		if (!CompileStage(Sources.Compute, EShaderStageType::Compute, shaderc_compute_shader, Program.Compute)) return {};
	}
	else
	{
		if (!CompileStage(Sources.Vertex, EShaderStageType::Vertex, shaderc_vertex_shader, Program.Vertex)
			|| !CompileStage(Sources.Fragment, EShaderStageType::Fragment, shaderc_fragment_shader, Program.Fragment)) return {};
	}
	if (!ResolveSlots(Fields, Program, Error)) return {};
	Program.Format = ERHIShaderFormat::SpirV;
	return Program;
}
} // namespace Maho::ShaderCompiler
