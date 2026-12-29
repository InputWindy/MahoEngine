// Copyright (c) 2026 Maho Engine contributors.
#include "MaterialXRegression.h"
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <atomic>
#include <chrono>

namespace
{
using namespace Maho;
using namespace Maho::AssetCompiler;
using namespace std::string_literals;
#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr, "MaterialX test %d: %s\n", \
    __LINE__, #__VA_ARGS__); return false; } } while(false)

const std::string Root = R"(<surfacematerial name="A" type="material">
        <input name="surfaceshader" type="surfaceshader" nodename="s"/>
    </surfacematerial>)";
std::string Doc(const std::string& Graph)
{
    return "<materialx version=\"1.39\">" + Graph + Root + "</materialx>";
}

// The authored graph has N + 1 nodes but naive textual expansion has 2^N leaves.
std::string Diamond(unsigned Count)
{
    auto G = R"(<constant name="v0" type="color3">
        <input name="value" type="color3" value="0.25, 0.4, 0.6"/>
    </constant>)"s;
    for (unsigned I=1; I<=Count; ++I)
    {
        const auto In = "v"+std::to_string(I-1);
        G += "<mix name=\"v" + std::to_string(I) + "\" type=\"color3\">"
             "<input name=\"fg\" type=\"color3\" nodename=\"" + In + "\"/>"
             "<input name=\"bg\" type=\"color3\" nodename=\"" + In + "\"/>"
             "<input name=\"mix\" type=\"float\" value=\"0.7\"/></mix>";
    }
    return Doc(G+"<surface_unlit name=\"s\" type=\"surfaceshader\">"
        "<input name=\"emission_color\" type=\"color3\" nodename=\"v"+std::to_string(Count)+"\"/></surface_unlit>");
}

bool Translate(std::string_view Text, FSurfaceDocument& Out, FMaterialXOptions Options = {})
{
    std::string Error;
    if (CompileMaterialX(Text,Options,Out,Error)) return Error.empty() && Out.Program.IsValid();
    std::fprintf(stderr,"%s\n",Error.c_str());
    return false;
}

bool Contract()
{
    FMaterialSurfaceProgram Local;
    Local.Body = "float SetOpticalOpacity=.5; surf.BaseColor=vec3(SetOpticalOpacity);";
    if (!Local.IsValid() || Local.Inputs().OpticalOpacity) return false;
    Local.Body = "SetOpticalOpacity /* alpha */ (1.0);";
    if (!Local.IsValid() || !Local.Inputs().OpticalOpacity) return false;
    FSurfaceDocument Out;
    std::string Why;
    const auto Shader = R"(<standard_surface name="s" type="surfaceshader"/>)"s;
    const auto Simple = Doc(Shader);
    CHECK(Translate(Simple,Out));
    CHECK(Out.Model==EDocumentModel::Lit && Out.Blend==EDocumentBlend::Opaque);
    const auto Double = Doc(Shader + R"(<surfacematerial name="B" type="material">
        <input name="surfaceshader" type="surfaceshader" nodename="s"/></surfacematerial>)");
    CHECK(!CompileMaterialX(Double,{},Out,Why) && !Why.empty() && Out.Source.Name=="A");
    CHECK(Translate(Double,Out,{"B"}) && Out.Source.Name=="B");

    const auto Ior = Doc(R"(<open_pbr_surface name="s" type="surfaceshader">
        <input name="specular_ior" type="float" value="1.47"/></open_pbr_surface>)");
    CHECK(!CompileMaterialX(Ior,{},Out,Why) && Why.find("specular_ior")!=Why.npos);
    CHECK(Translate(Ior,Out,{.AllowDefaultLitIOR=true}));
    CHECK(Translate(Doc(R"(<open_pbr_surface name="s" type="surfaceshader">
        <input name="coat_weight" type="float" value="0"/><input name="coat_color" type="color3" value="1,0,0"/>
        <input name="emission_luminance" type="float" value="3"/></open_pbr_surface>)"),Out));
    // Inputs on an unreachable node must not create texture dependencies.
    CHECK(Translate(Doc(Shader + R"(<image name="unused" type="color4"/>)"),Out));
    CHECK(Out.Textures.empty() && Out.Parameters.empty());
    const auto Before = Out.Source.Surface;
    const auto Invalid = [&](const std::string& Bad, std::string_view Cause)
    {
        Why.clear();
        auto Ok = !CompileMaterialX(Bad,{},Out,Why) && Why.find(Cause)!=Why.npos
            && !Why.empty() && Out.Source.Surface==Before;
        if (!Ok) std::fprintf(stderr,"expected error '%s', got '%s'\n",std::string(Cause).c_str(),Why.c_str());
        return Ok;
    };
    CHECK(Invalid(Doc(Shader+Shader),"duplicate"));
    CHECK(Invalid(Doc("<xi:include href=\"other.mtlx\"/>"+Shader),""));
    CHECK(Invalid(Doc("<!DOCTYPE x>"+Shader),""));
    CHECK(Invalid(Simple+std::string(1,'\0'),""));
    CHECK(Invalid(Simple+Simple,""));
    CHECK(Invalid(std::string(4194305,' '),"4 MiB"));
    CHECK(Invalid(Doc(R"(<open_pbr_surface name="s" type="surfaceshader">
        <input name="coat_weight" type="float" value="0.3"/></open_pbr_surface>)"),"coat_weight"));
    CHECK(Invalid(Doc(R"(<surface_unlit name="s" type="surfaceshader">
        <input name="emission" type="float" nodename="lost"/></surface_unlit>)"),"lost"));
    CHECK(Invalid(Doc(R"(<add name="a" type="float"><input name="in1" type="float" nodename="b"/></add>
        <add name="b" type="float"><input name="in2" type="float" nodename="a"/></add>
        <surface_unlit name="s" type="surfaceshader"><input name="emission" type="float" nodename="a"/></surface_unlit>)"),"cycle"));
    CHECK(Invalid(Doc(R"(<nodegraph name="G">
        <output name="loop" type="float" nodegraph="G" output="loop"/></nodegraph>
        <surface_unlit name="s" type="surfaceshader"><input name="emission" type="float" nodegraph="G" output="loop"/></surface_unlit>)"),"cycle"));
    CHECK(Invalid(Diamond(120),"depth"));
    CHECK(Translate(Diamond(32),Out) && Out.Program.Body.size()<4096);
    return true;
}

bool Stress(FTaskSystem& Tasks)
{
    using Clock = std::chrono::steady_clock;
    const auto Input = Diamond(32);
    const auto Start = Clock::now();
    FSurfaceDocument Ref;
    CHECK(Translate(Input,Ref));
    const auto First = std::chrono::duration<double,std::milli>(Clock::now()-Start).count();
    std::atomic<bool> Good{true};
    Tasks.Advance(1);
    const auto Batch = Tasks.ParallelFor("MaterialX.IndependentDocuments",512,16,[&](FTaskBuilder&)
    {
        return [&](std::size_t Begin,std::size_t End)
        {
            for (auto I=Begin; I<End; ++I)
            {
                FSurfaceDocument Result;
                std::string Error;
                if (CompileMaterialX("<materialx/>",{},Result,Error) || Error.empty()
                    || !Translate(Input,Result) || Result.Program.Body!=Ref.Program.Body) Good = false;
            }
        };
    });
    CHECK(Batch.IsValid());
    Tasks.Wait(Batch);
    CHECK(Good.load());
    std::array<double,257> Samples{};
    for (auto& Us : Samples)
    {
        const auto Now = Clock::now();
        FSurfaceDocument Next;
        CHECK(Translate(Input,Next));
        Us = std::chrono::duration<double,std::micro>(Clock::now()-Now).count();
        CHECK(Next.Program.Body==Ref.Program.Body);
    }
    std::ranges::sort(Samples);
    std::printf("MaterialX diamond 32, %zu bytes in, %zu shader bytes, cold %.3f ms, warm P50 %.3f P95 %.3f us, 512 concurrent inputs matched\n",
        Input.size(),Ref.Program.Body.size(),First,Samples[128],Samples[244]);
    return true;
}

class FMaterialXCompilerTests final : public FEngineBase
{
    int OnRun() override { return Stress(TaskSystem()) && Contract() && MaterialXRegression() ? 0 : 1; }
};
} // namespace
MAHO_IMPLEMENT_ENGINE(FMaterialXCompilerTests)
