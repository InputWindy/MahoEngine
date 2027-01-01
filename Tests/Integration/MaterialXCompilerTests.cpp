// Copyright (c) 2026 Maho Engine contributors.
#include "MaterialXRegression.h"
#include "ComputeSurface/Fixture.h"
#include <Material/SurfaceDependencies.h>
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

bool NativeOutputs()
{
    using E = ESurfaceOutput;
    using T = EMaterialInput;
    FMaterialSource S;
    S.Name = "Projection";
    S.Inputs = {{"height",T::Float}, {"mask",T::Float}, {"pressure",T::Float},
                {"water",T::GraphTexture2D}, {"dormant",T::GraphBuffer}};
    S.WorldPositionOffset = "offset.z += GetValue(height);";
    S.MaxDisplacement = 2.f;
    S.Coverage = "alpha *= GetValue(mask);";
    S.Varyings = {{"wet",T::Float,"GetValue(pressure)"}, {"dead",T::Float,"GetValue(height)"}};
    S.Surface = "surf.BaseColor = vec3(GetVarying(wet)); surf.Emissive=SampleGraph(water,mp.ScreenUV,0.0).rgb;";
    FMaterialSourceError Error;
    for (unsigned Mask=1; Mask<8; ++Mask)
    {
        const bool Height = Mask&1, Cutout = Mask&2, Paint = Mask&4;
        const auto Outputs = static_cast<E>((Mask&3) | (Paint ? unsigned(E::BaseColor) : 0u));
        const auto P = CompileMaterialSurfaceOutputs(S, Outputs, Error);
        CHECK(P && P->IsValid() && P->Bindings.size()==std::size_t(Height+Cutout+2*Paint));
        CHECK(P->Supports(Outputs) && !P->Supports(E::All) && !P->Supports(E{}));
        CHECK(!GetMaterialSurfaceDependencies(*P,E::Emissive));
        CHECK(bool(P->Find("height"))==Height && bool(P->Find("mask"))==Cutout);
        CHECK(P->Silhouette.MaxDisplacement==(Height ? 2.f : 0.f));
        CHECK(P->Inputs().GraphResources==unsigned(Paint) && !P->Find("dormant"));
        CHECK(P->Varyings.size()==std::size_t(Paint) && bool(P->Find("pressure"))==Paint);
        if (Cutout) CHECK(P->Find("mask")->Index==unsigned(Height) && !P->Find("mask")->IsEditable());
        if (Paint)
        {
            // The opaque native body still reads its emission texture, even
            // if the only requested surface field was BaseColor.
            CHECK(P->Find("pressure")->Vertex && P->Find("water") && P->Find("water")->Surface);
            auto Broken = *P;
            Broken.Bindings.back().Vertex = false;
            CHECK(!Broken.IsValid());
        }
    }
    CHECK(!CompileMaterialSurfaceOutputs(S, E{}, Error) && !Error.Reason.empty());
    S.Coverage = "alpha *= ReadBuffer(water,0);";
    CHECK(!CompileMaterialSurfaceOutputs(S,E::Coverage,Error) && Error.Stage=="Coverage" && Error.Field=="water");
    S.Coverage = "alpha *= ReadBuffer(dormant,0);";
    CHECK(!CompileMaterialSurfaceOutputs(S,E::Coverage,Error) && Error.Field=="dormant");
    CHECK(CompileMaterialSurfaceOutputs(S,E::Position,Error));

    for (const auto* Internal : {"MAHO_SAMPLE_LEVEL(3u,uv,0.0)", "MAHO_SAMPLE_GRAD(3u,uv,dx,dy)"})
    {
        FMaterialSource Direct;
        Direct.Name = "Undeclared";
        Direct.Surface = "surf.BaseColor="s + Internal + ".rgb;";
        CHECK(!CompileMaterialSurface(Direct,Error) && Error.Stage=="Surface" && Error.Field.starts_with("MAHO_SAMPLE_"));
        Direct.Coverage = "alpha *= "s + Internal + ".a;";
        CHECK(!CompileMaterialSurfaceOutputs(Direct,E::Coverage,Error) && Error.Stage=="Coverage");
        FMaterialSurfaceProgram Raw;
        Raw.Body = Direct.Surface;
        CHECK(!Raw.IsValid() && !GetMaterialSurfaceDependencies(Raw,E::Surface));
        CHECK(!FMaterialSurfaceProgram::IsPortable(Direct.Surface));
        Direct.Coverage.clear();
        Direct.Surface = "/* "s + Internal + " */ surf.BaseColor=vec3(0.0);";
        CHECK(CompileMaterialSurface(Direct,Error));
    }

    // A query on a resident program preserves its original slots. Old
    // positional programs may have named values but unnamed UVs and textures.
    FMaterialSurfaceProgram Existing;
    Existing.Name = "Sparse";
    Existing.TextureCount = 6;
    Existing.Silhouette.WorldPositionOffset = "offset.z=GetValue(0).x*time*uv0.x;";
    Existing.Silhouette.MaxDisplacement = 1.f;
    Existing.Silhouette.Coverage = "alpha=OrderedCoverage(GetValue(2).x); // mp.Time";
    Existing.Body = "surf.BaseColor=SampleGrad(5,GetUV(3),dx,dy).rgb;";
    Existing.Bindings = {{"h",T::Float4,0,true}, {"a",T::Float4,2,false,true}};
    const auto Position = GetMaterialSurfaceDependencies(Existing,E::Position);
    CHECK(Position && Position->Time && Position->BaseUV && !Position->View && Position->Bindings.size()==1
        && Position->Inputs.Values==1 && !Position->Inputs.Textures);
    const auto Coverage = GetMaterialSurfaceDependencies(Existing,E::Coverage);
    CHECK(Coverage && !Coverage->Time && !Coverage->BaseUV && Coverage->View && Coverage->OrderedCoverage
        && Coverage->Bindings.size()==1 && Coverage->Bindings.front().Index==2
        && Coverage->Inputs.Values==3 && !Coverage->Gradients);
    CHECK(Coverage->Values==std::vector<bool>({false,false,true}) && Coverage->Textures.empty());
    const auto Cast=GetMaterialSilhouetteDependencies(Existing.Silhouette,E::Coverage);
    CHECK(Cast && Cast->Values==Coverage->Values && Cast->Textures.empty() && Cast->OrderedCoverage);
    CHECK(!GetMaterialSilhouetteDependencies(Existing.Silhouette,E::All));
    auto Sparse=Existing.Silhouette;
    Sparse.WorldPositionOffset="offset.z=SampleLevel(3,uv0,0.).x;";
    const auto Moved=GetMaterialSilhouetteDependencies(Sparse,E::Position);
    CHECK(Moved && Moved->Values.empty() && Moved->Textures==std::vector<bool>({false,false,false,true}));
    const auto Color = GetMaterialSurfaceDependencies(Existing,E::BaseColor);
    CHECK(Color && Color->Gradients && Color->BaseUV && Color->Bindings.empty()
        && Color->Inputs.Textures==6 && Color->Inputs.UVs==4);
    CHECK(Color->Textures==std::vector<bool>({false,false,false,false,false,true}) && Color->Values.empty());
    Existing.Body = "surf.Roughness = mp /* field */ . Time;";
    Existing.TextureCount = 0;
    const auto Timed = GetMaterialSurfaceDependencies(Existing,E::Surface);
    CHECK(Timed && Timed->Time && !Timed->View && !Timed->BaseUV);
    for (auto UV : {"uv", "mp /* member */ . UV0", "GetUV(0)"})
    {
        Existing.Body = "surf.Roughness = "s + UV + ".x;";
        const auto Args = GetMaterialSurfaceDependencies(Existing,E::Surface);
        CHECK(Args && Args->BaseUV && !Args->Time && !Args->View);
    }
    Existing.Body = "FMaterialPixelParams copy = mp;";
    const auto Opaque = GetMaterialSurfaceDependencies(Existing,E::Surface);
    CHECK(Opaque && Opaque->Time && Opaque->View && Opaque->BaseUV);
    Existing.Bindings.front().Index = 1;
    CHECK(!GetMaterialSurfaceDependencies(Existing,E::All));
    return true;
}

bool MaterialXOutputs()
{
    using E = ESurfaceOutput;
    using SurfaceTests::TwoImages;
    FSurfaceDocument Out;
    std::string Error;
    for (bool Dynamic : {false,true})
    {
        const auto Input = TwoImages(Dynamic);
        for (unsigned Mask = 4; Mask<=unsigned(E::Surface); Mask+=4)
        {
            const auto Demand = static_cast<E>(Mask);
            if (!CompileMaterialXOutputs(Input, {}, Demand, Out, Error))
            {
                std::fprintf(stderr,"Mask %u: %s\n",Mask,Error.c_str());
                return false;
            }
            const bool Base = Mask&unsigned(E::BaseColor), Glow = Dynamic && (Mask&unsigned(E::Emissive));
            const bool Finish = Mask&unsigned(E::BaseColor|E::Metallic|E::Roughness);
            const bool Normal = Mask&unsigned(E::Normal), Optical = Mask&unsigned(E::OpticalOpacity);
            CHECK(Out.Program.IsValid() && Out.Program.Inputs().OpticalOpacity==Optical);
            CHECK(Out.Textures.size()==std::size_t(Base+Glow) && Out.Program.Inputs().UVs==unsigned(Base||Glow));
            CHECK(std::ranges::count(Out.Textures,"base.png",&FSurfaceTexture::Path)==int(Base));
            CHECK(std::ranges::count(Out.Textures,"glow.png",&FSurfaceTexture::Path)==int(Glow));
            CHECK(Out.Parameters.size()==std::size_t(Glow+Finish+Normal));
            CHECK(std::ranges::count(Out.Parameters,"finish",&FSurfaceParameter::Property)==int(Finish));
            CHECK(std::ranges::count(Out.Parameters,"direction",&FSurfaceParameter::Property)==int(Normal));
            const auto Gain = std::ranges::find(Out.Parameters,"power",&FSurfaceParameter::Property);
            CHECK((Gain!=Out.Parameters.end())==Glow);
            if (Glow) CHECK(Gain->Value[0]==0.f && !Gain->Required);
            CHECK((Out.Source.Name=="A")==(Demand==E::Surface));
            for (const auto& B : Out.Program.Bindings)
                CHECK(B.Name.starts_with("mxout"+std::to_string(Mask)+"_")== (Demand!=E::Surface));
            CHECK(Out.Program.Bindings.size()==Out.Parameters.size()+Out.Textures.size()+unsigned(Base||Glow));
            const auto Used = GetMaterialSurfaceDependencies(Out.Program, Demand);
            CHECK(Used && Used->Inputs==Out.Program.Inputs() && Used->Gradients==(Base||Glow) && Used->BaseUV==(Base||Glow)
                && Used->Bindings.size()==Out.Program.Bindings.size() && !Used->Time);
            CHECK(Out.Program.Outputs==(Demand | E::Silhouette) && Out.Source.Outputs==Out.Program.Outputs);
            CHECK(GetMaterialSurfaceDependencies(Out.Program,E::Silhouette));
            for (auto Bit : {E::BaseColor,E::Emissive,E::Metallic,E::Roughness,E::Normal,E::OpticalOpacity})
            {
                const bool Present=UsesAnySurfaceOutput(Demand,Bit);
                CHECK(Out.Program.Supports(Bit)==Present);
                CHECK(bool(GetMaterialSurfaceDependencies(Out.Program,Demand|Bit))==Present);
            }
            FMaterialSourceError Why;
            CHECK(bool(CompileMaterialSurfaceOutputs(Out.Source,E::Surface,Why))==(Demand==E::Surface));
        }
    }
    // The two lit models name their color weights differently. The program
    // must keep an explicit black result even when the texture becomes dead.
    for (bool Open : {false, true})
    {
        const auto Model = Open ? "open_pbr_surface"s : "standard_surface"s;
        const auto Weight = Open ? "base_weight"s : "base"s;
        const auto Strength = Open ? "emission_luminance"s : "emission"s;
        const auto Lit = [&](bool Override, bool Shared)
        {
            return Doc(R"(<image name="T" type="color3"><input name="file" type="filename" value="base.png"/></image>
              <geompropvalue name="amount" type="float">
                <input name="geomprop" type="string" value="gain"/><input name="default" type="float" value="0"/>
              </geompropvalue><)"s + Model + R"( name="s" type="surfaceshader">
                <input name="base_color" type="color3" nodename="T"/>
                <input name=")" + Weight + R"(" type="float" )"
                + (Override ? R"(nodename="amount"/>)" : R"(value="0"/>)")
                + (Shared ? R"(<input name="emission_color" type="color3" nodename="T"/><input name=")" + Strength
                    + R"(" type="float" value="1"/>)" : ""s)
                + "</" + Model + ">");
        };
        for (bool Override : {false, true})
        {
            const auto Input = Lit(Override, false);
            for (const auto Selection : {E::BaseColor, E::Surface})
            {
                CHECK(Selection == E::Surface ? Translate(Input, Out)
                    : CompileMaterialXOutputs(Input, {}, Selection, Out, Error));
                const auto Used = GetMaterialSurfaceDependencies(Out.Program, Selection);
                CHECK(Used && Used->BaseUV == Override && Used->Gradients == Override && Used->Inputs.UVs == unsigned(Override));
                CHECK(Used->Inputs.Textures == unsigned(Override) && Out.Textures.size() == std::size_t(Override));
                CHECK(Out.Parameters.size() == std::size_t(Override));
                if (Override)
                {
                    CHECK(Out.Textures[0].Path == "base.png" && Out.Parameters[0].Property == "gain");
                    CHECK(!Out.Parameters[0].Required && Out.Parameters[0].Value[0] == 0.f);
                }
                else CHECK(Out.Program.Body.find("surf.BaseColor=vec3(0.0)") != std::string::npos);
            }
        }
        // The image remains live when another requested output consumes it.
        CHECK(CompileMaterialXOutputs(Lit(false, true), {}, E::BaseColor | E::Emissive, Out, Error));
        CHECK(Out.Textures.size() == 1 && Out.Textures[0].Path == "base.png" && Out.Program.Inputs().UVs == 1);
    }
    const auto Before = Out.Program.Body;
    const auto Reject = [&](const std::string& Xml,E Outputs)
    {
        return !CompileMaterialXOutputs(Xml, {}, Outputs, Out, Error) && !Error.empty() && Out.Program.Body==Before;
    };
    CHECK(Reject(TwoImages(true),E{}) && Reject(TwoImages(true),E::Coverage|E::BaseColor));
    CHECK(Reject(Doc(R"(<surface_unlit name="s" type="surfaceshader"/>)"), E::Metallic));
    CHECK(Reject(Doc(R"(<open_pbr_surface name="s" type="surfaceshader">
        <input name="coat_weight" type="float" value="0.3"/></open_pbr_surface>)"),E::BaseColor));
    CHECK(Reject(Doc(R"(<open_pbr_surface name="s" type="surfaceshader">
        <input name="specular_ior" type="float" value="1.47"/></open_pbr_surface>)"),E::BaseColor));
    std::puts("Material outputs: 7 native stage sets, 126 MaterialX output sets, 10 base-weight cases");
    return true;
}

bool StandardOpacity()
{
    // DCCs expose the packed image as a filename on the graph and expand
    // its alpha to match the color3 input of Standard Surface.
    const auto Graph = [](const std::string& Expansion)
    {
        return Doc(R"(<nodegraph name="Coating">
          <input name="imageFile" type="filename" value="albedo.png" colorspace="srgb_texture"/>
          <input name="weight" type="float" value="0"/>
          <image name="packed" type="color4">
            <input name="file" type="filename" interfacename="imageFile"/>
          </image>
          <convert name="rgb" type="color3"><input name="in" type="color4" nodename="packed"/></convert>
          <extract name="mask" type="float"><input name="in" type="color4" nodename="packed"/>
            <input name="index" type="integer" value="3"/></extract>
          <multiply name="fade" type="float"><input name="in1" type="float" nodename="mask"/>
            <input name="in2" type="float" interfacename="weight"/></multiply>)"s + Expansion + R"(
          <output name="opacity" type="color3" nodename="expanded"/>
          <output name="color" type="color3" nodename="rgb"/>
        </nodegraph>
        <standard_surface name="s" type="surfaceshader">
          <input name="base_color" type="color3" nodegraph="Coating" output="color"/>
          <input name="opacity" type="color3" nodegraph="Coating" output="opacity"/>
        </standard_surface>)");
    };
    const auto Expand = R"(<convert name="expanded" type="color3"><input name="in" type="float" nodename="fade"/></convert>)"s;
    const auto Combine = R"(<combine3 name="expanded" type="color3">
        <input name="in1" type="float" nodename="fade"/><input name="in2" type="float" nodename="fade"/>
        <input name="in3" type="float" nodename="fade" output="out"/></combine3>)"s;
    FSurfaceDocument Out;
    std::string Error;
    using E=ESurfaceOutput;
    for (const auto& Operation : {Expand, Combine})
    {
        const auto Xml = Graph(Operation);
        for (const auto Demand : {E::BaseColor, E::OpticalOpacity, E::Surface})
        {
            if (!CompileMaterialXOutputs(Xml, {}, Demand, Out, Error))
            {
                std::fprintf(stderr, "%s\n", Error.c_str());
                return false;
            }
            const bool Blended = Demand != E::BaseColor;
            CHECK((Out.Blend==EDocumentBlend::Translucent)==Blended && Out.Model==EDocumentModel::Lit);
            CHECK(Out.Textures.size()==1 && Out.Textures[0].Path=="albedo.png" && Out.Textures[0].SRGB);
            CHECK(Out.Parameters.size()==unsigned(Blended));
            if (Blended) CHECK(Out.Parameters[0].Property=="Coating/weight" && Out.Parameters[0].Value[0]==0.f);
            const auto Deps = GetMaterialSurfaceDependencies(Out.Program, Demand);
            CHECK(Deps && Deps->Gradients && Deps->Inputs.OpticalOpacity==Blended && Deps->Inputs.Textures==1);
            const auto& Code = Out.Source.Surface;
            CHECK(Code.find("SampleGrad(")!=Code.npos && Code.find("SampleGrad(")==Code.rfind("SampleGrad("));
        }
    }
    CHECK(Translate(Graph(R"(<luminance name="expanded" type="color3">
        <input name="in" type="color3" nodename="rgb"/></luminance>)"),Out));
    CHECK(Out.Blend==EDocumentBlend::Translucent && Out.Parameters.empty() && Out.Textures.size()==1);
    const auto Before = Out.Program;
    const auto Invalid = [&](std::string Xml, std::string_view Old, std::string_view New, std::string_view Where)
    {
        Xml.replace(Xml.find(Old), Old.size(), New);
        return !CompileMaterialX(Xml,{},Out,Error) && Error.find(Where)!=Error.npos && Out.Program==Before;
    };
    // Equal defaults do not make independently editable channels scalar.
    CHECK(Invalid(Graph(Combine),R"(nodename="fade" output="out")",R"(nodename="mask")","s/opacity"));
    CHECK(Invalid(Graph(Expand),Expand,R"(<input name="tint" type="color3" value=".5,.5,.5"/>
        <constant name="expanded" type="color3"><input name="value" type="color3" interfacename="tint"/></constant>)","s/opacity"));
    CHECK(Invalid(Graph(Expand),R"(nodename="expanded")",R"(nodename="rgb")","s/opacity"));
    CHECK(Invalid(Graph(Expand),R"(interfacename="imageFile")",R"(interfacename="weight")","packed/file"));
    CHECK(Invalid(Graph(Expand),R"(interfacename="imageFile")",R"(interfacename="missing")","packed/file"));
    CHECK(Invalid(Graph(Expand),R"(interfacename="imageFile")",R"(interfacename="imageFile" colorspace="raw")","packed/file"));
    CHECK(Invalid(Graph(Expand),R"(value="albedo.png")",R"(nodename="computed")","Coating/imageFile"));
    CHECK(Invalid(Graph(Expand),R"(value="albedo.png")",R"(value="albedo.png" fileprefix="other/")","Coating/imageFile"));
    return true;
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
    int OnRun() override
    {
        return Stress(TaskSystem()) && Contract() && MaterialXRegression() && NativeOutputs() && MaterialXOutputs()
            && StandardOpacity() ? 0 : 1;
    }
};
} // namespace
MAHO_IMPLEMENT_ENGINE(FMaterialXCompilerTests)
