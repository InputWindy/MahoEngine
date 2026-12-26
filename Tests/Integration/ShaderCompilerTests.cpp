#include <EntryPoint.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <VFS/IVFS.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>

namespace
{
using namespace Maho;
using Field = EShaderField;

struct FMetadata
{
	static constexpr auto ShaderFields()
	{
		return Fields; // By-value metadata must not dangle after GetShaderFields().
	}

	static constexpr std::array Fields{
		FShaderField{"ExposureEV", Field::Float},
		FShaderField{"Unused", Field::SampledTexture},
		FShaderField{"Direction", Field::Float3},
		FShaderField{"Input", Field::SampledTexture},
		FShaderField{"Bias", Field::Float},
		FShaderField{"Output", Field::WriteTexture, ERHIFormat::R8G8B8A8_UNorm},
		FShaderField{"OutBuffer", Field::WriteBuffer},
		FShaderField{"ReadData", Field::ReadBuffer},
		FShaderField{"UniformData", Field::UniformBuffer},
		FShaderField{"RW", Field::ReadWriteBuffer},
		FShaderField{"Transform", Field::Matrix4},
	};
};

static_assert(GetShaderFields<FMetadata>().front().Name == "ExposureEV");

struct FTestCS
{
	using FParameters = FMetadata;
	static constexpr FShaderGroupSize GroupSize{8, 8, 1};
	static constexpr auto Source = R"(
#version 450
#include <Maho/Parameters.glsl>
// The words uniform and buffer in comments are legal.
#if 0
layout(set=4, binding=5) uniform sampler2D Ignored;
#endif
void main()
{
	ivec2 local_size_offset = ivec2(0);
	ivec2 p = ivec2(gl_GlobalInvocationID.xy) + local_size_offset;
	if (any(greaterThanEqual(p, imageSize(Output)))) return;
	vec4 c = texelFetch(Input, p, 0);
	imageStore(Output, p, c * exp2(Params.ExposureEV));
	RW[p.x] += UniformData[0].x;
	OutBuffer[p.x] = ReadData[p.x] + RW[p.x];
}
)";
};

struct FTestFileCS
{
	using FParameters = FMetadata;
	static constexpr auto GroupSize = FTestCS::GroupSize;
	static constexpr auto SourceFile = "/ShaderTest/Exposure.comp.glsl";
};

struct FTestGraphics
{
	using FParameters = FMetadata;
	static constexpr auto VertexSource = R"(
#version 450
#include <Maho/Parameters.glsl>
void main() { gl_Position = Params.Transform * textureLod(Input, vec2(0), 0); }
)";
	static constexpr auto FragmentSource = R"(
#version 450
#include <Maho/Parameters.glsl>
layout(location=0) out vec4 Color;
void main() { Color = texture(Unused, vec2(0)); }
)";
};

struct FBadGraphicsBuffer : FTestGraphics
{
	static constexpr auto VertexSource = R"(
#version 450
#include <Maho/Parameters.glsl>
void main() { OutBuffer[0] = 42; gl_Position = vec4(1); }
)";
};

struct FBadGraphicsImage : FTestGraphics
{
	static constexpr auto FragmentSource = R"(
#version 450
#include <Maho/Parameters.glsl>
void main() { imageStore(Output, ivec2(0), vec4(1)); }
)";
};

struct FBadInclude : FTestCS
{
	static constexpr auto Source = "#version 450\nvoid main() {}";
};

struct FBadManualLayout : FTestCS
{
	static constexpr auto Source = R"(
#version 450
#include <Maho/Parameters.glsl>
#define MY_RESOURCE uniform sampler2D
layout(binding = 0) MY_RESOURCE X;
void main() { imageStore(Output, ivec2(0), texture(X, vec2(0))); }
)";
};

struct FFullUniforms : FTestCS
{
	struct FParameters
	{
		static constexpr std::array Fields{
			FShaderField{"Unused", Field::UniformBuffer},
			FShaderField{"A", Field::UniformBuffer},
			FShaderField{"B", Field::UniformBuffer},
			FShaderField{"C", Field::UniformBuffer},
			FShaderField{"D", Field::UniformBuffer},
			FShaderField{"Output", Field::WriteBuffer},
		};
		static constexpr auto ShaderFields() { return std::span<const FShaderField>(Fields); }
	};
	static constexpr auto Source = R"(
#version 450
#include <Maho/Parameters.glsl>
void main() { Output[0] = A[0].x + B[0].x + C[0].x + D[0].x; }
)";
};

struct FTooManyUniforms : FFullUniforms
{
	static constexpr auto Source = R"(
#version 450
#include <Maho/Parameters.glsl>
void main() { Output[0] = Unused[0].x + A[0].x + B[0].x + C[0].x + D[0].x; }
)";
};

struct FBadSize : FTestCS
{
	static constexpr FShaderGroupSize GroupSize{8, 0, 1};
};

struct FBadField : FTestCS
{
	struct FParameters
	{
		static constexpr std::array Fields{ FShaderField{"X", Field::Float}, FShaderField{"X", Field::UInt} };
		static constexpr auto ShaderFields() { return std::span<const FShaderField>(Fields); }
	};
};

struct FBadFormat : FTestCS
{
	struct FParameters
	{
		static constexpr std::array Fields{ FShaderField{"Output", Field::WriteTexture, ERHIFormat::D32_SFloat} };
		static constexpr auto ShaderFields() { return std::span<const FShaderField>(Fields); }
	};
};

bool CheckProgram(const IShaderCompiler& Compiler, FTaskSystem& Tasks)
{
	std::string Error;
	const auto CS = Compiler.Compile<FTestCS>(Error);
	if (!CS || !Error.empty())
	{
		std::fprintf(stderr, "typed compute: %s\n", Error.c_str());
		return false;
	}
	const auto& P = CS.GetProgram();
	const auto& B = P.Bindings;
	if (P.Format != ERHIShaderFormat::SpirV || B.size() != FMetadata::Fields.size() || !P.Vertex.empty() || !P.Fragment.empty()
		|| P.Layout != FShaderLayout{96, 1, 1, 3, 1, false}
		|| B[0].Offset != 0 || B[2].Offset != 16 || B[4].Offset != 28 || B[10].Offset != 32
		|| B[1].Active || !B[3].Active || B[3].Slot != 0 || !B[5].Active || B[5].Slot != 0
		|| B[6].Slot != 0 || B[7].Slot != 1 || B[8].Slot != 0 || B[9].Slot != 2) return false;

	const auto Graphics = Compiler.Compile<FTestGraphics>(Error);
	if (!Graphics || !Error.empty() || Graphics.GetProgram().Bindings.size() != B.size()
		|| Graphics.GetProgram().Layout != FShaderLayout{96, 0, 2, 0, 0, false}
		|| !Graphics.GetProgram().Bindings[1].Active || !Graphics.GetProgram().Bindings[3].Active
		|| Graphics.GetProgram().Bindings[5].Active || Graphics.GetProgram().Bindings[6].Active || Graphics.GetProgram().Bindings[9].Active
		|| Graphics.GetProgram().Bindings[1].Slot != 0 || Graphics.GetProgram().Bindings[3].Slot != 1)
	{
		std::fprintf(stderr, "typed graphics: %s\n", Error.c_str());
		return false;
	}
	const auto Full = Compiler.Compile<FFullUniforms>(Error);
	if (!Full || !Error.empty() || Full.GetProgram().Layout.UniformBindingCount != KMaxUniformBindings
		|| Full.GetProgram().Bindings.size() != FFullUniforms::FParameters::Fields.size()
		|| Full.GetProgram().Bindings[0].Active || Full.GetProgram().Bindings[4].Slot != KMaxUniformBindings - 1) return false;
	const auto Reject = [&]<class S>(S)
	{
		Error.clear();
		const auto Bad = Compiler.Compile<S>(Error);
		return !Bad && !Error.empty() && Bad.GetProgram().Bindings.empty() && Bad.GetProgram().Layout == FShaderLayout{};
	};
	if (!Reject(FBadInclude{}) || !Reject(FBadManualLayout{}) || !Reject(FBadSize{})
		|| !Reject(FTooManyUniforms{}) || !Reject(FBadField{}) || !Reject(FBadFormat{}) || !Reject(FTestFileCS{})) return false;

	if (!Reject(FBadGraphicsBuffer{}) || Error.find("OutBuffer") == std::string::npos
		|| !Reject(FBadGraphicsImage{}) || Error.find("Output") == std::string::npos) return false;

	const auto Vfs = GetVFS();
	if (!Vfs) return false;
	const auto Mount = Vfs->MountMemory("/ShaderTest");
	const std::string_view Text = FTestCS::Source;
	if (!Mount.IsValid() || !Vfs->WriteFile(FTestFileCS::SourceFile, std::as_bytes(std::span(Text)))) return false;
	const auto File = Compiler.Compile<FTestFileCS>(Error);
	if (!Vfs->Unmount(Mount) || !File || File.GetProgram().Compute != P.Compute || !Error.empty()) return false;

	std::atomic<unsigned> Errors{0};
	const auto Start = std::chrono::steady_clock::now();
	auto Job = Tasks.ParallelFor("Compile.Typed", 48, 2, [&](FTaskBuilder&)
	{
		return [&](std::size_t First, std::size_t End)
		{
			for (auto I = First; I < End; ++I)
			{
				std::string Message;
				if (I % 3 == 0)
				{
					if (Compiler.Compile<FBadManualLayout>(Message) || Message.empty()) ++Errors;
				}
				else
				{
					const auto Concurrent = Compiler.Compile<FTestCS>(Message);
					if (Concurrent.GetProgram().Compute != P.Compute || !Message.empty()) ++Errors;
				}
			}
		};
	});
	if (!Job.IsValid()) return false;
	Tasks.Wait(Job);
	const auto Ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - Start).count();
	std::printf("typed shaders requests=48 elapsed_ms=%.3f errors=%u\n", Ms, Errors.load());
	return Errors == 0;
}

class FShaderTest final : public FEngineBase
{
	int OnRun() override
	{
		using Stage = EShaderStageType;
		using Words = std::vector<std::uint32_t>;
		const auto Compiler = GetShaderCompiler();
		if (!Compiler || Compiler->GetCacheIdentity().empty()) return 1;
		constexpr auto Vertex = "#version 450\nvoid main(){gl_Position=vec4(1);}";
		std::string Diagnostic;
		Words Out;
		for (const auto Invalid : {3, 255})
		{
			Out = {42};
			if (Compiler->CompileGlslStageToSpirvWithDiagnostics(Vertex, static_cast<Stage>(Invalid),
				"Unknown", Out, Diagnostic) || !Out.empty() || Diagnostic.empty()) return 2;
			Out = {42};
			if (Compiler->CompileGlslStageToSpirv(Vertex, static_cast<Stage>(Invalid), "Unknown", Out)
				|| !Out.empty()) return 3;
		}
		if (!Compiler->CompileGlslStageToSpirvWithDiagnostics(Vertex, Stage::Vertex, "Vertex", Out, Diagnostic)
			|| !Diagnostic.empty() || Out.size()<5 || Out[1]!=0x00010300) return 4;
		Words Copy;
		if (!Compiler->CompileGlslStageToSpirv(std::string(Vertex)+" // nonuniformEXT", Stage::Vertex,
			"Vertex", Copy) || Copy!=Out) return 5;

		auto& Tasks = TaskSystem();
		Tasks.Advance(1);
		if (!CheckProgram(*Compiler, Tasks)) return 9;
		std::array<std::string,24> Sources;
		std::array<Words,24> Reference;
		for (std::size_t I=0; I<Sources.size(); ++I)
			Sources[I] = "#version 450\nlayout(local_size_x=32) in; layout(set=0,binding=0) buffer B"
				"{uint v[];} outBuf;void main(){outBuf.v[gl_GlobalInvocationID.x]=" + std::to_string(I+10) + "u;}";
		for (unsigned Chunks : {0u, 1u, 2u, 4u, 8u, 4u, 2u, 0u})
		{
			std::atomic<unsigned> Errors{0};
			const auto Body = [&](std::size_t First, std::size_t End)
			{
				for (auto I=First; I<End; ++I)
				{
					Words Result;
					if (!Compiler->CompileGlslStageToSpirv(Sources[I], Stage::Compute, "Test", Result)
						|| Result.empty() || (!Reference[I].empty() && Reference[I]!=Result)) ++Errors;
					if (Reference[I].empty()) Reference[I] = std::move(Result);
				}
			};
			const auto Start = std::chrono::steady_clock::now();
			if (!Chunks) Body(0, Sources.size());
			else
			{
				auto Job = Tasks.ParallelFor("Compile", Sources.size(), Sources.size()/Chunks,
					[&](FTaskBuilder&){ return Body; });
				if (!Job.IsValid()) return 6;
				Tasks.Wait(Job);
			}
			auto Ms = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-Start).count();
			std::printf("24 shaders chunks=%u elapsed_ms=%.3f errors=%u\n",Chunks,Ms,Errors.load());
			if (Errors) return 7;
		}
		for (std::size_t I=0; I<Sources.size(); ++I)
			for (std::size_t J=0; J<I; ++J)
				if (Reference[I]==Reference[J]) return 8;
		return 0;
	}
};
}
MAHO_IMPLEMENT_ENGINE(FShaderTest)
