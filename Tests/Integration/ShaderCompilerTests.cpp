#include <EntryPoint.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>

namespace
{
using namespace Maho;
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
