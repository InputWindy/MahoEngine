// Copyright (c) 2026 Maho Engine contributors.
#pragma once

// Included after GPUDrivenDepthTests.h. Sample both D32 outputs in the
// same graph. A production pass never blocks on an inspection readback.
struct FQuantizedCapture final : IRenderFeature
{
    FView Camera{};
    FDepthTarget Target{};
    std::string_view GetName() const noexcept override { return "Test.QuantizedCapture"; }
    std::int32_t GetOrder() const noexcept override { return -1; }
    bool OnAttach(const FRenderContext&) override { return true; }
    void OnDetach(const FRenderContext&) noexcept override {}
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto* Main = Ctx.Blackboard->Find<FView>();
        if (!Main) return Ctx.RequestAbort();
        Target.Texture = Ctx.Builder.CreateTransientTexture({Side,Side,1,ERHIFormat::D32_SFloat,
            ERHITextureUsage::DepthStencilAttachment | ERHITextureUsage::Sampled,"Test.QuantizedDepth"});
        if (!Target.Texture.IsValid()) return Ctx.RequestAbort();
        Camera = *Main;
        Camera.Visibility = nullptr;
        Camera.DepthOnly = &Target;
        Ctx.Blackboard->Emplace<FCaptures>(FCaptures{{&Camera,1}});
    }
};

struct FQuantizedPixels final : IRenderFeature
{
    static constexpr unsigned Area = Side*Side;
    static constexpr unsigned Plane = Area*sizeof(float);
    FRHIBufferDesc Desc{2*Plane, ERHIBufferUsage::TransferDst, ERHIMemoryUsage::GpuToCpu, "Test.QuantizedPixels"};
    FRHIBufferHandle Readback{};
    TCompiledShader<FInspectDepthAtlas> Shader;
    std::string_view GetName() const noexcept override { return "Test.QuantizedPixels"; }
    std::int32_t GetOrder() const noexcept override { return 602; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        std::string Error;
        Shader=Ctx.ShaderCompiler->Compile<FInspectDepthAtlas>(Error);
        if (!Shader) return false;
        Readback=Ctx.RHI->CreateBuffer(Desc);
        return Readback.IsValid();
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        Ctx.RHI->DestroyBuffer(Readback);
        Readback={};
    }
    void OnDeviceFault() noexcept override { Readback={}; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto* Images=Ctx.Blackboard->Find<FRenderViews>();
        if (!Images || Images->Captures.size()!=1 || !Images->Captures.front().bDepthOnly
            || Images->Captures.front().SceneColor.Texture.IsValid()
            || Images->Captures.front().SceneDepth.Texture==Images->Main.SceneDepth.Texture) return Ctx.RequestAbort();
        auto& G=Ctx.Builder;
        const auto Program=Ctx.Pipelines.GetOrCreateComputePipeline(Shader);
        const auto Dst=G.ImportExternalBuffer(Desc.DebugName,Readback,Desc,ERHIBufferState::TransferDst);
        const std::array Sources{Images->Captures.front().SceneDepth.Texture, Images->Main.SceneDepth.Texture};
        std::array<FRDGBufferHandle,2> Copies{};
        for (unsigned I=0; I<2; ++I)
        {
            Copies[I]=G.CreateTransientBuffer({Plane, ERHIBufferUsage::Storage|ERHIBufferUsage::TransferSrc,
                ERHIMemoryUsage::GpuOnly,"Test.QuantizedPlane"});
            if (!G.AddPass("Test.InspectQuantized",Program,FInspectDepthAtlas::FParameters{Sources[I],Copies[I]},
                           Dispatch2D({Side,Side}))) return Ctx.RequestAbort();
        }
        if (!G.AddPass("Test.CopyQuantized",[=](IRDGPassBuilder& P)->FRDGExecuteFn
        {
            if (!P.ReadBuffer(Copies[0],ERHIBufferState::TransferSrc)
                || !P.ReadBuffer(Copies[1],ERHIBufferState::TransferSrc)
                || !P.WriteBuffer(Dst,ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                for (unsigned I=0;I<2;++I)
                    C.CommandList.CopyBuffer(C.GetRHIBuffer(Copies[I]),C.GetRHIBuffer(Dst),Plane,0,I*Plane);
            };
        },ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }

    // Independent analytic reference for the fan. Depth has a 4 cm
    // raised centre above a sloping plane, including non-endpoint codes.
    void Check(FRun& Run,bool Masked,bool Plain=false) const
    {
        std::vector<float> Depth(2*Area);
        EXPECT(Run.Assets.Device.ReadbackBuffer(Readback,std::as_writable_bytes(std::span(Depth))));
        unsigned Covered=0;
        for (unsigned Y=0;Y<Side;++Y)
        for (unsigned X=0;X<Side;++X)
        {
            const unsigned K=Y*Side+X;
            const bool First=X<Side/2;
            const float U=(2.f*float(X)+1.f)/Side-1.f-(First ? -.5f : .5f);
            const float V=(2.f*float(Y)+1.f)/Side-1.f;
            const float Weight=1.f-4.f*std::max(std::abs(U),std::abs(V));
            const bool Inside=Weight>0;
            // UV.x spans [-1,1]. The 2x1 point mask retains the right
            // quarter. Clamping UV before interpolation would keep half.
            const bool Visible=Inside && (!Masked || U>=.125f);
            const float Z=Inside ? .5f+.5f*U+.04f*Weight : 0.f;
            const float MainZ=Visible ? Z : 0.f;
            // A cyan normal map decodes to (-1,+1,+1). With tangent +Y,
            // changing handedness flips the red response to an X light.
            const bool Lit=First==(Run.View.Sun[0]>0);
            const FPixel Expected= !Visible ? Clear : Plain ? Green : FPixel{std::uint8_t(Lit?147:0),0,0,255};
            FPixel Color{};
            std::memcpy(Color.data(),Run.Pixels.data()+K*4,4);
            if (!(std::abs(Depth[K]-Z)<.00003f && std::abs(Depth[Area+K]-MainZ)<.00003f
                && (!Visible || std::abs(Depth[K]-Depth[Area+K])<.00003f) && Color==Expected))
            {
                std::fprintf(stderr,"quantized (%u,%u) depth %g/%g expected %g/%g RGBA %u,%u,%u,%u\n",
                    X,Y,Depth[K],Depth[Area+K],Z,MainZ,Color[0],Color[1],Color[2],Color[3]);
                EXPECT(false);
            }
            Covered+=Visible;
        }
        EXPECT(Covered==(Masked ? 512u : 2048u));
    }
};

void TestQuantizedMeshes(FRun& Run)
{
    auto& Renderer=Run.Assets.Renderer;
    auto& Device=Run.Assets.Device;
    FQuantizedCapture Producer;
    FQuantizedPixels Reader;
    FVisibility Visibility;
    struct FRestore
    {
        FRun& Host;
        FView Old;
        IRenderFeature* Capture=nullptr;
        IRenderFeature* Inspector=nullptr;
        ~FRestore()
        {
            Host.View=Old;
            auto& R=Host.Assets.Renderer;
            if ((Inspector && !R.DetachExternalFeature(Inspector))
                || (Capture && !R.DetachExternalFeature(Capture))) R.Shutdown();
        }
    } Guard{Run,Run.View};
    EXPECT(Renderer.AttachExternalFeature(&Producer));
    Guard.Capture=&Producer;
    EXPECT(Renderer.AttachExternalFeature(&Reader));
    Guard.Inspector=&Reader;
    const auto Backend=CreateBackend();
    EXPECT(Backend);
    std::array<FStaticMeshLodPayload,2> Geometry;
    std::array<FMeshAssetMeta,2> Meta;
    std::array<FMeshSource,2> Sources;
    std::array<FRenderProxy,2> Proxies;
    for (unsigned I=0;I<2;++I)
    {
        // Same on-screen size, 2^20 difference in mesh-local extent.
        // A scene-wide 16-bit grid would collapse the small mesh.
        const float S=I ? 2048.f : 1.f/512.f;
        const float X=I ? .5f : -.5f;
        const FAssetGuid Id{18,I+1u};
        auto& M=Meta[I];
        M.BoundsMin[0]=M.BoundsMin[1]=-.25f*S;
        M.BoundsMax[0]=M.BoundsMax[1]=.25f*S;
        M.BoundsMin[2]=-.125f*S;
        M.BoundsMax[2]=.125f*S;
        M.BoundingRadius=.375f*S;
        M.MaterialSlots={{"Normal",Left}};
        M.Lods={{0,5,12,0,1.f,{{0,12,0}}}};
        auto& Data=Geometry[I];
        for (const auto P : {FVec2{-1,-1},FVec2{1,-1},FVec2{1,1},FVec2{-1,1},FVec2{0,0}})
        {
            auto& V=Data.Vertices.emplace_back();
            V.Position[0]=P.X*.25f*S;
            V.Position[1]=P.Y*.25f*S;
            V.Position[2]=(P.X==0 ? .04f : P.X*.125f)*S;
            V.Normal[1]=0;
            V.Normal[2]=1;
            V.Tangent[0]=0;
            V.Tangent[1]=1;
            V.Tangent[3]=I ? 1.f : -1.f;
            V.UV0[0]=P.X;
            V.UV0[1]=P.Y-2.f;
        }
        Data.Indices={0,1,4, 1,2,4, 2,3,4, 3,0,4};
        Sources[I]={Id,0,&M,{&Data,1},{}};
        auto& Proxy=Proxies[I];
        Proxy.Object=I+1u;
        Proxy.Payload=FStaticMeshProxy{Id};
        Proxy.VisibilityMask=Static;
        Proxy.RelativePosition={X,0,.5f};
        Proxy.Scale={1.f/S,1.f/S,1.f/S};
        Proxy.RelativeWorldAabb={{X-.25f,-.25f,.375f},{X+.25f,.25f,.625f}};
    }
    const FSceneInput Input{Publish(Proxies),Sources,{},{},{},Materials};
    std::string Error;
    const auto Good=Backend->Build(Input,Error);
    EXPECT(Good && Good->Vertices.size()==10 && Good->Batches.size()==1 && Good->Candidates.size()==2);
    EXPECT(Good->QuantizationBounds.size()==2 && Good->VertexDomains.size()==Good->Vertices.size());
    EXPECT(Good->VertexDomains.front()!=Good->VertexDomains.back());
    Run.View={};
    Run.View.Scene=Good;
    Run.View.Sun={1,0,0,1};
    const auto Draw=[&](bool Resolve,bool Masked=false,bool Plain=false)
    {
        Run.View.Visibility=Resolve ? &Visibility : nullptr;
        Run.Draw(Static,{2});
        Reader.Check(Run,Masked,Plain);
    };
    Draw(false);
    const auto& Upload=*Run.Assets.Probe;
    const auto Cold=Upload.VertexUploadBytes;
    const auto Tables=Upload.VertexDecodeUploadBytes;
    EXPECT(Cold==Good->Vertices.size()*32 && Upload.TangentUploadBytes==Good->Vertices.size()*16);
    EXPECT(Tables>0 && Upload.QuantizedPoolBytes>=Cold+Tables);
    EXPECT(Upload.DeviceResidentBytes>=Upload.QuantizedPoolBytes+Good->Indices.size()*4);
    EXPECT(Upload.DeviceCopyBytes>=Cold+Tables && Upload.DeviceCopyRanges>0);
    const auto First=Run.Pixels;
    Draw(true);
    EXPECT(Run.Pixels==First && !Upload.DeviceCopyBytes && !Upload.DeviceCopyRanges);
    Run.View.Sun[0]=-1;
    Draw(false);
    const auto Opposite=Run.Pixels;
    Draw(true);
    EXPECT(Run.Pixels==Opposite && First!=Opposite);

    const std::array<std::uint8_t,2> Mask{0,255};
    FProgrammableMaterial Clip;
    Clip.Material=Left;
    Clip.AlphaClip=.5f;
    Clip.Width=2;
    Clip.Height=1;
    Clip.Mask=Mask;
    Visibility.Programs={&Clip,1};
    Visibility.bShadeBinning=true;
    Draw(true,true);
    const auto Clipped=Run.Pixels;
    const bool Software=Renderer.GetResolvedCaps().Raw.bShaderBufferInt64Atomics;
    if (Software)
    {
        Visibility.SoftwareExtent=64;
        Draw(true,true);
        EXPECT(Run.Pixels==Clipped);
    }
    Visibility={};

    // The half-precision overflow thresholds must not replace a good scene.
    for (const float Value : {-65520.f,65520.f})
    {
        Geometry[1].Vertices.back().UV0[1]=Value;
        EXPECT(!Backend->Build(Input,Error) && !Error.empty());
    }
    Geometry[1].Vertices.back().UV0[1]=-2.f;
    auto& Edge=Geometry[1].Vertices.back();
    const auto Before=Edge;
    Edge.Normal[0]=1.e-6f;
    Edge.Tangent[1]=0.f;
    Edge.Tangent[2]=1.f;
    EXPECT(!Backend->Build(Input,Error) && !Error.empty());
    Edge=Before;
    const auto Reject=[&](const std::shared_ptr<const FScene>& Bad)
    {
        Run.View.Scene=Bad;
        const auto Frame=Run.Tasks.Frame()+1;
        EXPECT(Run.Tasks.Advance(Frame).Frame==Frame);
        EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&Run.View}));
        Run.View.Scene=Good;
        Draw(false);
        EXPECT(Run.Pixels==Opposite);
    };
    auto Invalid=std::make_shared<FScene>(*Good);
    Invalid->VertexDomains.pop_back();
    Reject(Invalid);
    Invalid=std::make_shared<FScene>(*Good);
    Invalid->VertexDomains.back()=2;
    Reject(Invalid);
    Invalid=std::make_shared<FScene>(*Good);
    Invalid->QuantizationBounds.back().Extent[0]=-1.f;
    Reject(Invalid);

    // Keep the same registered materials. Removing only the normal-mapped
    // section references removes the optional tangent stream. Exercise the
    // largest finite negative half at both ends of the vertex allocation.
    for (auto& M : Meta) M.MaterialSlots.front().DefaultMaterial=Right;
    Geometry.front().Vertices.front().UV0[1]=-65504.f;
    Geometry.back().Vertices.back().UV0[1]=-65504.f;
    Run.View.Scene=Backend->Build(Input,Error);
    EXPECT(Run.View.Scene);
    Run.View.Sun={0,0,1,1};
    Draw(false,false,true);
    const auto Plain=Upload.VertexUploadBytes;
    EXPECT(Plain==Good->Vertices.size()*16 && !Upload.TangentUploadBytes);
    const auto PlainPixels=Run.Pixels;
    Draw(true,false,true);
    EXPECT(Run.Pixels==PlainPixels && !Upload.TangentUploadBytes);
    std::printf("GPUDriven quantized meshes=2 span_ratio=1048576 with_tangents=%llu plain=%llu decode=%llu "
                "pixels=%u uv_clip=512 software=%u\n",
        static_cast<unsigned long long>(Cold),static_cast<unsigned long long>(Plain),
        static_cast<unsigned long long>(Tables),Side*Side,unsigned(Software));
    // 32K vertices with tangents and 64K without have identical byte
    // capacity. Force independent slot residents, then alternate layouts.
    constexpr unsigned Wide=65536;
    const auto WideScene=[&](bool NormalMap)
    {
        auto S=std::make_shared<FScene>(NormalMap ? *Good : *Run.View.Scene);
        const auto Count=NormalMap ? Wide/2 : Wide;
        // Relocate the second mesh to the final five vertices of a large
        // prefix. Only those vertices should change on a sparse UV edit.
        S->Vertices.insert(S->Vertices.begin()+5,Count-10,S->Vertices.front());
        S->VertexDomains.insert(S->VertexDomains.begin()+5,Count-10,S->VertexDomains.front());
        for (auto& C:S->Candidates) if (C.Draw.VertexOffset) C.Draw.VertexOffset=Count-5;
        return S;
    };
    const auto PlainLarge=WideScene(false), MappedLarge=WideScene(true);
    for (unsigned Round=0;Round<3;++Round)
    {
        const bool Mapped=Round==1;
        Run.View.Sun=Mapped ? FShaderFloat4{-1,0,0,1} : FShaderFloat4{0,0,1,1};
        for (unsigned Slot=0;Slot<2;++Slot)
        {
            Run.View.Scene=std::make_shared<FScene>(Mapped ? *MappedLarge : *PlainLarge);
            Draw(Slot!=0,false,!Mapped);
            EXPECT(Run.Pixels==(Mapped ? Opposite : PlainPixels));
            EXPECT(Upload.QuantizedPoolBytes==Wide*16+64 && Upload.VertexDecodeUploadBytes==64);
            EXPECT(Upload.VertexUploadBytes==Wide*16 && Upload.TangentUploadBytes==(Mapped ? Wide*8 : 0u));
            if (Round) EXPECT(!Upload.ResidentBuffersCreated);
        }
    }
    auto Sparse=std::make_shared<FScene>(*PlainLarge);
    Sparse->Vertices.back().UV0[1]=-3.f;
    Run.View.Scene=Sparse;
    Draw(true,false,true);
    EXPECT(Upload.DeviceCopyBytes==4096 && Upload.DeviceCopyRanges==1);
    EXPECT(Upload.EncodedVertices==4096 && Upload.VertexUploadBytes==4096 && !Upload.IndexUploadBytes
        && !Upload.VertexDecodeUploadBytes && !Upload.ResidentBuffersCreated);
    Run.View.Scene=std::make_shared<FScene>(*PlainLarge);
    Draw(false,false,true);
    EXPECT(!Upload.EncodedVertices && !Upload.ResidentUploadBytes && !Upload.ResidentBuffersCreated
        && !Upload.DeviceCopyBytes && !Upload.DeviceCopyRanges);
    std::printf("GPUDriven equal-size layout switch bytes=%u sparse UV=4096 unchanged=0\n",Wide*16+64);
    // Compare the fixed-function inputs too. Skin must use the current
    // palette; terrain needs only its centre height. Require both covered
    // and clear pixels so two empty attachments cannot pass.
    Run.View={};
    Run.View.Scene=BuildScene(EScene::Fixed);
    Run.View.Heights={&Run.Assets.HeightImage,1};
    const auto CompareDepth=[&](std::uint32_t Mask,FCounts Expected)
    {
        Run.Draw(Mask,Expected);
        std::vector<float> Z(2*Reader.Area);
        EXPECT(Device.ReadbackBuffer(Reader.Readback,std::as_writable_bytes(std::span(Z))));
        unsigned Hit=0;
        for (unsigned I=0;I<Reader.Area;++I)
        {
            EXPECT(std::abs(Z[I]-Z[Reader.Area+I])<1.e-6f);
            Hit+=Z[I]>0;
        }
        EXPECT(Hit>128 && Hit<Reader.Area);
    };
    CompareDepth(Skin,{0,2,0,0});
    CompareDepth(Spline,{0,0,2,0});
    CompareDepth(Landscape,{0,0,0,1});
    CompareDepth(Skin|Spline|Landscape,{0,2,2,1});
    EXPECT(Device.GetCounters().ValidationErrors==0);
}
