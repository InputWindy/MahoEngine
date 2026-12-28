// Copyright (c) 2026 Maho Engine contributors.
#pragma once

struct FAtlasSourceTraits
{
    static constexpr std::string_view Name = "Test.MaterialAtlas";
    static constexpr std::int32_t Order = -5;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{};
};

class FAtlasSource final : public TRenderFeatureBase<FAtlasSourceTraits>
{
    using FTexel = std::array<std::uint8_t,4>;
    // Two adjacent tiles, two mips. Give the low mip a distinct color to
    // detect selection from clamped atlas UVs instead of local gradients.
    static FRDGTextureHandle Texture(FRDGGraphView& Graph, ERHIFormat Format,
        FTexel Left, FTexel Right, FTexel Coarse, const char* Name)
    {
        std::array<FTexel,40> Bytes{};
        for (unsigned I=0; I<32; ++I) Bytes[I] = I%8 < 4 ? Left : Right;
        for (unsigned I=32; I<40; ++I) Bytes[I] = I%4 < 2 ? Coarse : Right;
        const auto Src = Graph.CreateTransientBuffer({sizeof(Bytes),ERHIBufferUsage::TransferSrc,
            ERHIMemoryUsage::CpuToGpu,"Test.AtlasPixels"}, std::as_bytes(std::span(Bytes)));
        const auto Dst = Graph.CreateTransientTexture({8,4,2,Format,
            ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst,Name});
        CHECK(Graph.AddPass(Name,[=](IRDGPassBuilder& P)->FRDGExecuteFn
        {
            if (!P.ReadBuffer(Src,ERHIBufferState::TransferSrc)
                || !P.WriteTexture(Dst,ERHITextureState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                const auto Data=C.GetRHIBuffer(Src);
                const auto Image=C.GetRHITexture(Dst);
                C.CommandList.CopyBufferToTexture(Data,Image,{.Extent={8,4,1}});
                C.CommandList.CopyBufferToTexture(Data,Image,{.MipLevel=1,.Extent={4,2,1}},128);
            };
        }));
        return Dst;
    }
public:
    std::array<Forward::FAtlasRegion,2> Regions{{{0,0,4,4},{4,0,4,4}}};
    bool Omit{}, WrongEncoding{};

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        if (Omit) return;
        constexpr auto SRGB = ERHIFormat::R8G8B8A8_SRGB, Linear = ERHIFormat::R8G8B8A8_UNorm;
        auto& A = Ctx.Blackboard->Emplace<Forward::FMaterialAtlas>();
        A.Albedo = Texture(Ctx.Builder,SRGB,{128,0,0,128},{0,255,0,255},{0,0,255,128},"Test.AtlasBase");
        A.ORM = Texture(Ctx.Builder,WrongEncoding ? SRGB : Linear,
            {128,64,0,255},{255,255,128,255},{128,64,0,255},"Test.AtlasORM");
        A.Normal = Texture(Ctx.Builder,Linear,
            {128,255,128,255},{128,128,255,255},{128,255,128,255},"Test.AtlasNormal");
        A.Emission = Texture(Ctx.Builder,SRGB,{},{0,0,128,255},{},"Test.AtlasEmission");
        A.Regions = Regions;
    }
};

struct FAtlasPrograms
{
    static constexpr std::array<std::string_view,4> Programs{
        "surf.Emissive=surf.Normal*0.5+0.5; surf.BaseColor=vec3(0);",
        "surf.Emissive=vec3(ao,surf.Roughness,surf.Metallic); surf.BaseColor=vec3(0);",
        "surf.Emissive=custom0.rgb*surf.BaseColor + custom1.rgb*surf.Emissive; surf.BaseColor=vec3(0);",
        "surf=MahoDefaultSurface(); surf.BaseColor=vec3(0); surf.Emissive=vec3(1,0,0);"};
};

template<bool Desktop>
void RunAtlas(const FWorkerPool& Pool, FTaskSystem& Tasks)
{
    using FProfile = Forward::TMobileTraits<
        std::conditional_t<Desktop,Forward::FGPUVisibility,Forward::FCPUVisibility>,
        std::conditional_t<Desktop,Forward::FClusteredLights,Forward::FSimpleLights>,
        Forward::FBakedGI,FAtlasPrograms,Forward::FAtlasMaps>;
    using FPath = Forward::TForwardPipeline<FProfile,FShadows>;
    using FPost = std::conditional_t<Desktop,FDesktopPostProcessTraits,FMobilePostProcessTraits>;
    using FRenderer = TRenderFrameworkWithPolicy<TPolicy<Desktop>>;
    auto Mesh = Quad();
    for (auto& V : Mesh.Vertices)
    {
        V.Baked = {1,1,1};
        V.UV = {.5f*V.Position[0]+.5f,.5f*V.Position[1]+.5f};
        Mesh.Tangents.push_back({1,0,0,-1});
    }
    FAtlasSource Atlas;
    typename FPath::FVisibility Visibility(std::move(Mesh));
    typename FPath::FLightCulling Lights;
    typename FPath::FLighting Lighting;
    typename FPath::FTranslucency Alpha;
    FShadows::TProducer<FCascades> Shadows;
    typename FPost::FConfig Settings;
    if constexpr (Desktop) Settings.ToneMapping = EToneMapping::Reinhard;
    TPostProcessRenderFeature<FPost> Post(Settings);
    TOutputRenderFeature<FOutputTraits> Output;
    FRenderer Renderer;
    CHECK(Renderer.AssemblePipeline(Atlas,Visibility,Lights,Lighting,Shadows,Alpha,Post,Output));
    FRenderFrameworkDesc Desc;
    Desc.InitialExtent = Size;
    Desc.DebugName = Desktop ? "AtlasForwardPlus" : "AtlasMobile";
    if (!Renderer.Initialize(Pool,std::move(Desc)))
        throw std::runtime_error(std::string(Renderer.GetLastError())+" / "+std::string(Lighting.GetAttachError()));
    CHECK(!Renderer.GetResolvedCaps().bBindlessActive && !Renderer.GetMaterial());
    FInput In;
    In.Objects.resize(2);
    auto& Left = In.Objects[0];
    auto& Right = In.Objects[1];
    Left.PositionScale = {-.5f,0,.4f,.5f};
    Right.PositionScale = {.5f,0,.4f,.5f};
    Right.AtlasRegion = 1;
    Right.Emission = {1,1,1};
    Left.Roughness = Right.Roughness = 1;
    Left.Metallic = Right.Metallic = 1;
    Tasks.Advance(Tasks.Frame()+1);
    const auto Submit = [&]{return Renderer.RenderFrame(Tasks,{.UserFrameData=&In});};
    const auto Read = [&]
    {
        auto Work = Submit();
        if (!Work) throw std::runtime_error(std::string(Renderer.GetLastError()));
        CHECK(Renderer.WaitForSubmissions() && Work.GetStatus()==ERDGSubmitStatus::Accepted);
        CHECK(!Renderer.GetBlackboard().template Contains<Forward::FMaterialAtlas>());
        FImage Image;
        std::uint32_t W{},H{};
        CHECK(Renderer.GetRDG()->ReadbackRenderTarget("Output.Color",Work.Slot,W,H,Image));
        CHECK(W==Size.Width && H==Size.Height);
        return Image;
    };
    const auto First = Read();
    // sRGB(128) decoded to .216, times .502 AO, through Reinhard = code 25.
    Expect(First,80,90,{25,0,0,255});
    Expect(First,240,90,{0,85,45,255});
    Left.Program = 1;
    Right.Program = 2;
    const auto Channels = Read();
    Expect(Channels,80,90,{85,0,85,255});
    Expect(Channels,240,90,{128,128,85,255});
    Left.Rotation = {0,0,.70710678f,.70710678f};
    Right.Program = 3;
    Right.Custom0 = {0,.25f,0,0};
    Right.Custom1 = {0,0,.5f,0};
    const auto Custom = Read();
    Expect(Custom,80,90,{128,85,85,255});
    Expect(Custom,240,90,{0,51,25,255});
    Left.Rotation = {0,0,0,1};
    Left.Program = Right.Program = 0;
    Left.AlphaBlend = true;
    Expect(Read(),80,90,{13,0,0,255});
    // Replacing the full surface cannot replace tint * texture coverage.
    // .5 * 128/255 yields about .251 red before the Reinhard transform.
    Left.Program = 4;
    Left.AlbedoOpacity[3] = .5f;
    Expect(Read(),80,90,{51,0,0,255});
    Left.Program = 0;
    Left.AlbedoOpacity[3] = 1;
    Left.AlphaBlend = false;
    Atlas.Regions[0].UVScaleOffset[0] = 10;
    Expect(Read(),80,90,{25,0,0,255});
    Atlas.Regions[0].UVScaleOffset[0] = 256;
    Expect(Read(),80,90,{0,0,85,255});

    const auto Valid = Atlas.Regions;
    Atlas.Regions[0].Width = 3;
    CHECK(!Submit()); // not aligned to the second mip
    Atlas.Regions[0].Width = UINT32_MAX;
    CHECK(!Submit());
    Atlas.Regions = Valid;
    Atlas.Regions[0].UVScaleOffset[0] = std::numeric_limits<float>::infinity();
    CHECK(!Submit());
    Atlas.Regions[0].UVScaleOffset[0] = 1;
    Right.AtlasRegion = 2;
    CHECK(!Submit());
    Right.AtlasRegion = 1;
    Atlas.Omit = true;
    CHECK(!Submit());
    Atlas.Omit = false;
    Atlas.WrongEncoding = true;
    CHECK(!Submit());
    Atlas.WrongEncoding = false;
    CHECK(Read() == First);
    Measure<Desktop,true>(Renderer,Tasks,In);
    CHECK(!Renderer.GetRHI()->GetCounters().ValidationErrors && !Renderer.GetRHI()->GetCounters().ValidationWarnings);
    Renderer.Shutdown();
}
