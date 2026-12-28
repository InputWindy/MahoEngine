// Copyright (c) 2026 Maho Engine contributors.
#pragma once

// Depth images are sampled by a test-only shader. The RHI texture-to-buffer
// transfer contract is colour-only. Check the atlas after all captures and
// the primary receiver, including the clear values outside every viewport.
struct FInspectDepthAtlas
{
    static constexpr FShaderGroupSize GroupSize{8,8,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_TEXTURE_2D(Atlas, NearestClamp)
        MAHO_WRITE_BUFFER(Samples)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    ivec2 p=ivec2(gl_GlobalInvocationID.xy);
    ivec2 extent=textureSize(Atlas,0);
    if (any(greaterThanEqual(p,extent))) return;
    Samples[p.y*extent.x+p.x]=floatBitsToUint(texelFetch(Atlas,p,0).r);
}
)glsl";
};

struct FDepthViews final : IRenderFeature
{
    enum class ECase { Atlas, Whole, Outside, Overflow, MissingHeight, WithLighting, Reclear, MixedZ, MainReclear };
    ECase Mode=ECase::Atlas;
    unsigned Receiver=0;
    bool LightMain=true, FlipTime=false;
    bool Shadow=true, Indirect=false;
    std::array<FDepthTarget,4> Targets{};
    std::array<FView,4> Views{};
    FLighting Lighting;
    Sh::FCSMRequest Request;
    std::array<FShaderMatrix4,4> Projections{};
    std::string_view GetName() const noexcept override { return "Test.DepthViews"; }
    std::int32_t GetOrder() const noexcept override { return -1; }
    bool OnAttach(const FRenderContext&) override { return true; }
    void OnDetach(const FRenderContext&) noexcept override {}
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto* Main=Ctx.Blackboard->Find<FView>();
        if (!Main) return Ctx.RequestAbort();
        const auto Texture=Ctx.Builder.CreateTransientTexture({Side,Side,1,ERHIFormat::D32_SFloat,
            ERHITextureUsage::DepthStencilAttachment|ERHITextureUsage::Sampled,"Test.DepthAtlas"});
        if (!Texture.IsValid()) return Ctx.RequestAbort();
        const bool Whole=Mode==ECase::Whole;
        const unsigned Count=Whole?1u:4u;
        constexpr auto Tile=Side/2;
        for (unsigned I=0;I<Count;++I)
        {
            Targets[I]=Whole ? FDepthTarget{Texture}
                : FDepthTarget{Texture,(I%2)*Tile,(I/2)*Tile,Tile,Tile,false,I==0};
            auto& V=Views[I];
            V=*Main;
            V.DepthOnly=&Targets[I];
            Targets[I].Shadow=Shadow;
            V.IndirectCapture=Indirect;
            V.Visibility=nullptr;
            if (FlipTime) V.MaterialTime=-V.MaterialTime;
            V.Lighting=nullptr;
            // Four distinct exact forward depths, in row-major order.
            if (!Whole) V.ViewProjection[14]=float(I)*.25f-.375f;
            // The synthetic receiver samples one selected quadrant at
            // depth .5, between the two nearer and two farther casters.
            Projections[I]=FVertexObjectData::Identity;
            if (I<Receiver) Projections[I][12]=3;
        }
        if (Mode==ECase::Outside) ++Targets[3].X;
        if (Mode==ECase::Overflow) Targets[3].Width=UINT32_MAX;
        if (Mode==ECase::MissingHeight) Targets[3].Height=0;
        if (Mode==ECase::WithLighting) Views[3].Lighting=&Lighting;
        auto& Cascades=Request.Cascades;
        Cascades.Atlas.GraphTexture=Texture;
        Cascades.WorldToClip=Projections;
        Cascades.NormalOffset=Cascades.OffsetPerLevel=0;
        Lighting.Camera={.18f,0,1.5f};
        Lighting.SunRadiance.fill(.5f);
        Lighting.bRequireShadows=!Whole;
        if (!Whole)
            Ctx.Blackboard->Emplace<Sh::TShadowRequests<FCSMPolicy>>().Main=&Request;
        if (Mode==ECase::Reclear) Targets[2].Clear=true;
        if (Mode==ECase::MixedZ) Targets[1].ReverseZ=true;
        if (Mode==ECase::MainReclear) Main->DepthOnly=&Targets[0];
        else if (LightMain) Main->Lighting=&Lighting;
        Ctx.Blackboard->Emplace<FCaptures>(FCaptures{std::span(Views).first(Count)});
    }
};

struct FReadDepthAtlas final : IRenderFeature
{
    FRHIBufferDesc Desc{Side*Side*sizeof(float),ERHIBufferUsage::TransferDst,
        ERHIMemoryUsage::GpuToCpu,"Test.DepthSamples"};
    FRHIBufferHandle Buffer{};
    TCompiledShader<FInspectDepthAtlas> Shader;
    bool Visited=false;
    std::string_view GetName() const noexcept override { return "Test.ReadDepthAtlas"; }
    std::int32_t GetOrder() const noexcept override { return 602; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        std::string Error;
        Shader=Ctx.ShaderCompiler->Compile<FInspectDepthAtlas>(Error);
        if (!Shader)
        {
            std::fprintf(stderr,"Depth inspection shader failed: %s\n",Error.c_str());
            return false;
        }
        Buffer=Ctx.RHI->CreateBuffer(Desc);
        return Buffer.IsValid();
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        Ctx.RHI->DestroyBuffer(Buffer);
        Buffer={};
    }
    void OnDeviceFault() noexcept override { Buffer={}; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        Visited=true;
        const auto* Main=Ctx.Blackboard->Find<FOutput>();
        const auto* Outputs=Ctx.Blackboard->Find<FCaptureOutputs>();
        const auto* Inputs=Ctx.Blackboard->Find<FCaptures>();
        if (!Main || !Outputs || !Inputs || Inputs->Views.empty()
            || Outputs->Views.size()!=Inputs->Views.size()) return Ctx.RequestAbort();
        const auto* Images=Ctx.Blackboard->Find<FRenderViews>();
        if (!Images || Images->Captures.size()!=Outputs->Views.size()) return Ctx.RequestAbort();
        const auto Atlas=Images->Captures.front().SceneDepth.Texture;
        if (!Atlas.IsValid() || Atlas==Images->Main.SceneDepth.Texture) return Ctx.RequestAbort();
        for (std::size_t I=0; I<Images->Captures.size(); ++I)
        {
            const auto& V=Images->Captures[I];
            const auto& Out=Outputs->Views[I];
            if (!V.bDepthOnly || V.SceneDepth.Texture!=Atlas || V.SceneColor.Texture.IsValid() || Out.Lighting.Counters.IsValid()
                || V.GBuffer.NormalRoughness.IsValid() || V.GBuffer.SurfaceData.IsValid()
                || !Out.Counts.IsValid() || Out.BatchCount!=Main->BatchCount) return Ctx.RequestAbort();
        }
        auto& G=Ctx.Builder;
        const auto Samples=G.CreateTransientBuffer({Desc.SizeBytes,ERHIBufferUsage::Storage|ERHIBufferUsage::TransferSrc,
            ERHIMemoryUsage::GpuOnly,"Test.SampledDepth"});
        const auto Dst=G.ImportExternalBuffer(Desc.DebugName,Buffer,Desc,ERHIBufferState::TransferDst);
        const auto Program=Ctx.Pipelines.GetOrCreateComputePipeline(Shader);
        if (!G.AddPass("Test.SampleDepth",Program,FInspectDepthAtlas::FParameters{Atlas,Samples},
                       Dispatch2D({Side,Side}))) return Ctx.RequestAbort();
        if (!G.AddPass("Test.ReadDepth",[=](IRDGPassBuilder& P)->FRDGExecuteFn
        {
            if (!P.ReadBuffer(Samples,ERHIBufferState::TransferSrc)
                || !P.WriteBuffer(Dst,ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                C.CommandList.CopyBuffer(C.GetRHIBuffer(Samples),C.GetRHIBuffer(Dst),Side*Side*sizeof(float));
            };
        },ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }

    void Check(IRHI& Device,bool Whole,bool Casts=true) const
    {
        std::vector<float> Pixels(Side*Side);
        EXPECT(Device.ReadbackBuffer(Buffer,std::as_writable_bytes(std::span(Pixels))));
        const auto Tile=Whole?Side:Side/2;
        for (unsigned Y=0;Y<Side;++Y)
        for (unsigned X=0;X<Side;++X)
        {
            const float U=(2.f*float(X%Tile)+1.f)/float(Tile)-1.f;
            const float V=(2.f*float(Y%Tile)+1.f)/float(Tile)-1.f;
            const unsigned I=X/Tile+2*(Y/Tile);
            const bool Covered=Casts && std::abs(U)<.36f && std::abs(V)<.4f;
            const float Expected=Whole ? (Covered ? .5f : 0.f) : (Covered ? .125f+.25f*float(I) : 1.f);
            const auto Actual=Pixels[Y*Side+X];
            if (!(std::abs(Actual-Expected)<1.e-5f))
            {
                std::fprintf(stderr,"Depth atlas (%u,%u) expected %.4f got %.4f\n",X,Y,Expected,Actual);
                EXPECT(false);
            }
        }
    }
};

void TestDepthCaptures(FRun& Run, std::span<const FSurface> Surfaces = {})
{
    auto& Renderer=Run.Assets.Renderer;
    auto& Device=Run.Assets.Device;
    FDepthViews Producer;
    FReadDepthAtlas Reader;
    struct FGuard
    {
        FRun& Host;
        FView Saved;
        IRenderFeature* Producer=nullptr;
        IRenderFeature* Reader=nullptr;
        ~FGuard()
        {
            Host.View=Saved;
            auto& Owner=Host.Assets.Renderer;
            if ((Reader && !Owner.DetachExternalFeature(Reader))
                || (Producer && !Owner.DetachExternalFeature(Producer))) Owner.Shutdown();
        }
    } Guard{Run,Run.View};
    Run.View={};
    Run.View.Scene=BuildScene(EScene::All);
    Run.View.Heights={&Run.Assets.HeightImage,1};
    Run.View.Sun={0,0,1,1};
    EXPECT(Renderer.AttachExternalFeature(&Producer));
    Guard.Producer=&Producer;
    EXPECT(Renderer.AttachExternalFeature(&Reader));
    Guard.Reader=&Reader;
    using ECase=FDepthViews::ECase;
    if (!Surfaces.empty())
    {
        Producer.Mode = ECase::Whole;
        const auto Source = Run.View.Scene;
        // Rows 5/6/7 are below cutoff, translucent and exactly at cutoff.
        for (const auto Row : {5u, 6u, 7u})
        {
            auto Scene = std::make_shared<FScene>(*Source);
            for (std::size_t I = Materials.size(); I < Surfaces.size(); ++I)
                Scene->Materials.push_back(Surfaces[I].Material);
            for (auto& Item : Scene->Candidates)
                if (Item.VisibilityMask == Static) Item.Draw.MaterialIndex = Row;
            Run.View.Scene = Scene;
            Reader.Visited = false;
            const auto G = Run.Enqueue(Static,1,0);
            EXPECT(Reader.Visited && Renderer.WaitForSubmissions() && G.GetStatus()==ERDGSubmitStatus::Accepted);
            Run.Read(G.Slot);
            Reader.Check(Device, true, Row==7);
            if (Row==6)
            {
                // The visible sorted-alpha layer contributes colour only.
                // Removing main eligibility must drop its ordered run even
                // though every candidate still participates in shadow views.
                const auto GreenByte=std::to_integer<unsigned>(Run.Pixels[(Side/2*Side+Side/2+4)*4+1]);
                EXPECT(GreenByte>=127 && GreenByte<=128);
                auto Hidden=std::make_shared<FScene>(*Scene);
                for (auto& C:Hidden->Candidates)
                    if (C.VisibilityMask==Static) C.Intent.Set(ERenderParticipation::MainView,false);
                Run.View.Scene=Hidden;
                const auto H=Run.Enqueue(Static,1,0);
                EXPECT(Renderer.WaitForSubmissions() && H.GetStatus()==ERDGSubmitStatus::Accepted);
                Run.Read(H.Slot);
                EXPECT(std::ranges::all_of(Run.Pixels,[](auto B){return B==std::byte{};}));
                Reader.Check(Device,true,false);
            }
        }
        return;
    }
    const auto Measure=[&](ECase Mode,unsigned Receiver,bool Casts=true)
    {
        Producer.Mode=Mode;
        Producer.Receiver=Receiver;
        Reader.Visited=false;
        const auto Result=Run.Enqueue(Static,1,0);
        EXPECT(Reader.Visited && Renderer.WaitForSubmissions() && Result.GetStatus()==ERDGSubmitStatus::Accepted);
        Run.Read(Result.Slot);
        Reader.Check(Device,Mode==ECase::Whole,Casts);
        Run.Pixel(.9f,Clear);
        constexpr auto X=static_cast<unsigned>(.59f*Side);
        return std::to_integer<int>(Run.Pixels[(Side/2*Side+X)*4+1]);
    };
    const auto Lit=Measure(ECase::Whole,0);
    EXPECT(Lit>4);
    // The depth-only capture has the same matrix and layer in every case.
    // Only the selected participation bit may affect its complete depth map.
    const auto Original=Run.View.Scene;
    Producer.LightMain=false;
    using E=ERenderParticipation;
    for (const auto Purpose:{E::MainView,E::Capture,E::CastShadow,E::ContributeGI})
    {
        auto Only=std::make_shared<FScene>(*Original);
        for (auto& C:Only->Candidates)
            if (C.VisibilityMask==Static) C.Intent.Flags=static_cast<std::uint32_t>(Purpose);
        Run.View.Scene=Only;
        for (const auto DepthPurpose:{E::CastShadow,E::Capture,E::ContributeGI})
        {
            Producer.Shadow=DepthPurpose==E::CastShadow;
            Producer.Indirect=DepthPurpose!=E::Capture; // Shadow has precedence over GI.
            Measure(ECase::Whole,0,DepthPurpose==Purpose);
            Run.Pixel(.18f,Purpose==E::MainView ? Green : Clear);
        }
    }
    Run.View.Scene=Original;
    Producer.LightMain=true;
    Producer.Shadow=true;
    Producer.Indirect=false;
    for (const auto Bad : {ECase::Outside,ECase::Overflow,ECase::MissingHeight,ECase::WithLighting,
                           ECase::Reclear,ECase::MixedZ,ECase::MainReclear})
    {
        Reader.Visited=false;
        Producer.Mode=Bad;
        const auto Frame=Run.Tasks.Frame()+1;
        EXPECT(Run.Tasks.Advance(Frame).Frame==Frame);
        EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&Run.View}));
        EXPECT(!Reader.Visited);
    }
    for (unsigned Level=0;Level<4;++Level)
        EXPECT(Measure(ECase::Atlas,Level)==(Level<2?0:Lit));
    // Same projection matrix, opposite depth conventions. The main reverse
    // view sees the front of a +Z face. The forward atlas sees its back.
    FVirtualTree Tree;
    FVirtualGeometry Geometry;
    std::string Error;
    const auto Source = Run.View.Scene;
    EXPECT(BuildVirtualTree(*Source, Tree, Error));
    for (auto& C : Tree.Clusters)
        if (Source->Candidates[C.Candidate].VisibilityMask == Static) C.Cone = {0, 0, 1, 0};
    std::vector<std::uint32_t> Pages;
    for (std::uint32_t I = 0; I < Tree.Parents.size(); ++I) Pages.push_back(I);
    EXPECT(PrepareVirtualGeometry(*Source, Tree, Pages, 1, Geometry, Error));
    Run.View.VirtualGeometry = &Geometry;
    Run.View.Scene = Geometry.Scene;
    EXPECT(Measure(ECase::Whole,0)==Lit);
    EXPECT(Measure(ECase::Atlas,0,false)==Lit);
    EXPECT(Device.GetCounters().ValidationErrors==0);
    std::printf("GPUDriven depth atlas=4 reverse=1 csm=0,0,%d,%d pixels=%u\n",Lit,Lit,Side*Side);
}
