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
    bool Omit{}, WrongEncoding{}, OmitExtra{}, MissingExtra{}, Standalone{};

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        if (Omit) return;
        constexpr auto SRGB = ERHIFormat::R8G8B8A8_SRGB, Linear = ERHIFormat::R8G8B8A8_UNorm;
        if (Standalone)
        {
            auto& Images = Ctx.Blackboard->Emplace<Forward::FMaterialTextures>().Images;
            Images[0] = Texture(Ctx.Builder,Linear,{128,0,0,255},{0,255,0,255},{0,0,255,255},"Test.SingleExtra");
            return;
        }
        auto& A = Ctx.Blackboard->Emplace<Forward::FMaterialAtlas>();
        A.Albedo = Texture(Ctx.Builder,SRGB,{128,0,0,128},{0,255,0,255},{0,0,255,128},"Test.AtlasBase");
        A.ORM = Texture(Ctx.Builder,WrongEncoding ? SRGB : Linear,
            {128,64,0,255},{255,255,128,255},{128,64,0,255},"Test.AtlasORM");
        A.Normal = Texture(Ctx.Builder,Linear,
            {128,255,128,255},{128,128,255,255},{128,255,128,255},"Test.AtlasNormal");
        A.Emission = Texture(Ctx.Builder,SRGB,{},{0,0,128,255},{},"Test.AtlasEmission");
        A.Regions = Regions;
        if (OmitExtra) return;
        auto& Extras = Ctx.Blackboard->Emplace<Forward::FMaterialTextures>();
        Extras.Images[0] = Texture(Ctx.Builder,SRGB,{128,0,0,255},{255,0,0,255},{0,0,255,255},"Test.Extra0");
        if (!MissingExtra)
            Extras.Images[1] = Texture(Ctx.Builder,Linear,{0,128,0,255},{0,0,0,255},{0,0,0,255},"Test.Extra1");
    }
};

struct FAtlasPrograms : Forward::FDefaultSurfaces
{
    static constexpr bool bVertexChannels = true;
    static constexpr bool bMasked = true;
    static constexpr unsigned TextureCount = 2;
    static inline const std::array<FMaterialSurfaceProgram,7> Programs{{
        {"surf.Emissive=surf.Normal*0.5+0.5; surf.BaseColor=vec3(0);"},
        {"surf.Emissive=vec3(ao,surf.Roughness,surf.Metallic); surf.BaseColor=vec3(0);"},
        {"surf.Emissive=custom0.rgb*surf.BaseColor + custom1.rgb*surf.Emissive; surf.BaseColor=vec3(0);"},
        {"surf=MahoDefaultSurface(); surf.BaseColor=vec3(0); surf.Emissive=vec3(1,0,0);"},
        {R"glsl(
            vec4 red = SampleMaterial0(mp.UV1,mp.UV1Dx,mp.UV1Dy);
            vec4 green = SampleMaterial1(uv,dx,dy);
            surf.Emissive=vec3(red.r,green.g,mp.VertexColor.b*mp.UV1.x);
            surf.BaseColor=vec3(0);
        )glsl",{},2},
        {"surf.Emissive=vec3(1.0,mp.Time,0.0); surf.BaseColor=vec3(0);",
            {"offset.x = -time;", "alpha=0.5*step(time,uv0.x);", 1.f}},
        {"surf.Emissive=SampleMaterial0(mp.UV1,mp.UV1Dx*256.0,mp.UV1Dy*256.0).rgb; surf.BaseColor=vec3(0);",{},1}
    }};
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
        CHECK(PackVertexChannels({V.UV[0]+.25f,V.UV[1]},{1,1,.5f,1},Mesh.Channels.emplace_back()));
    }
    FAtlasSource Atlas;
    typename FPath::FVisibility Visibility(std::move(Mesh));
    typename FPath::FLightCulling Lights;
    typename FPath::FLighting Lighting;
    typename FPath::FTranslucency Alpha;
    const auto Silhouettes = Forward::MakeSilhouettes<FAtlasPrograms>();
    CHECK(Silhouettes.IsValid() && Silhouettes.Programs.size()==1
        && Silhouettes.Find(FAtlasPrograms::Programs[5].Silhouette)==1);
    FShadows::TProducer<FCascades> Shadows(Silhouettes);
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

    Atlas.Regions[0].UVScaleOffset[0] = 1;
    Left.Program = Right.Program = 5;
    // Different UV sets, constant blue vertex tint and independently decoded
    // sRGB / linear images. Sampling the edge must not escape the selected tile.
    const auto Extra = Read();
    Expect(Extra,80,90,{45,85,70,255});
    Expect(Extra,240,90,{128,0,70,255});
    CHECK(Pixel(Extra,151,90)[0]==Pixel(Extra,80,90)[0]);
    Left.Program = 7;
    Expect(Read(),80,90,{0,0,128,255});

    // A quad centred at x=1.5, radius .283, starts completely outside
    // the frustum. WPO moves it into view. Coverage then keeps its right quarter.
    Left.Program = 6;
    Left.AlphaCutoff = .5f;
    Left.PositionScale = {1.5f,0,.4f,.2f};
    Right.PositionScale[0] = -3;
    Expect(Read(),240,90,{0,0,0,255});
    In.Time = .75f;
    Expect(Read(),306,90,{128,109,0,255});
    Expect(Read(),270,90,{0,0,0,255});
    Left.AlphaCutoff = .5001f;
    Expect(Read(),306,90,{0,0,0,255});
    Left.AlphaCutoff = -1;
    CHECK(!Submit()); // coverage may not silently vanish on opaque objects
    Left.AlphaCutoff = .5f;
    Left.AlphaBlend = true;
    CHECK(!Submit());
    Left.AlphaCutoff = -1;
    Expect(Read(),306,90,{85,70,0,255});
    Left.AlphaBlend = false;
    // A programmed mask may restore coverage to an initially invisible row.
    // Verify both the alpha and depth-writing visibility paths.
    Left.AlbedoOpacity[3] = 0;
    Expect(Read(),306,90,{85,70,0,255});
    Left.AlphaCutoff = .5f;
    Expect(Read(),306,90,{128,109,0,255});
    Left.AlbedoOpacity[3] = 1;
    Left.PositionScale = {0,0,.9f,1};
    In.Time = .5f;
    const auto Silhouette = Read();
    Expect(Silhouette,160,90,{128,85,0,255});
    // Replay a fully covering green quad behind the caster in the read-only
    // depth pass. It must fill every hole and fail every covered depth test.
    const auto SavedRight = Right;
    Right.PositionScale = {0,0,.4f,1};
    Right.Program = 0;
    Right.AlphaBlend = true;
    const auto Behind = Read();
    Right = SavedRight;
    for (std::uint32_t Y=0; Y<Size.Height; ++Y)
    for (std::uint32_t X=0; X<Size.Width; ++X)
    {
        const bool Covered = X>=Size.Width/4 && X<3*Size.Width/4;
        const auto Before = Pixel(Silhouette,X,Y);
        const auto After = Pixel(Behind,X,Y);
        if (Covered) CHECK(Before[0]>120 && Before==After);
        else CHECK(Before[0]==0 && Before[1]==0 && After[0]==0 && After[1]>70);
    }
    // Consume CSM from the very same program. The translated, clipped
    // silhouette covers the centre of the receiver, but neither outer edge.
    Left.Program = 0;
    Left.PositionScale[2] = .4f;
    Left.AlphaCutoff = -1;
    Left.Metallic = 0;
    Left.AtlasRegion = 1; // front-facing normal, green albedo
    In.AnimatedCaster = &Silhouettes;
    In.Sun = {6,6,6};
    In.Time = 0;
    const auto FullShadow = Read();
    In.Time = .5f;
    const auto ClippedShadow = Read();
    // Exclude the cascade's outer 3% guard and the PCF footprint around
    // the two vertical edges. Compare all remaining pixels against the mask.
    constexpr std::uint32_t Guard = 8;
    for (std::uint32_t Y=Guard; Y<Size.Height-Guard; ++Y)
    for (std::uint32_t X=Guard; X<Size.Width-Guard; ++X)
    {
        if ((X>=Size.Width/4-Guard && X<Size.Width/4+Guard)
            || (X>=3*Size.Width/4-Guard && X<3*Size.Width/4+Guard)) continue;
        const auto FullGreen = Pixel(FullShadow,X,Y)[1];
        const auto LitGreen = Pixel(ClippedShadow,X,Y)[1];
        if (Pixel(Silhouette,X,Y)[0] > 0) CHECK(std::abs(LitGreen-FullGreen)<=2);
        else CHECK(LitGreen > FullGreen+10);
    }
    In.AnimatedCaster = nullptr;
    In.Sun = {};
    Left.Metallic = 1;
    Left.AtlasRegion = 0;
    Left.Program = Right.Program = 0;
    Left.PositionScale = {-.5f,0,.4f,.5f};
    Right.PositionScale[0] = .5f;
    In.Time = std::numeric_limits<float>::quiet_NaN();
    CHECK(!Submit());
    In.Time = 0;
    Atlas.OmitExtra = true;
    CHECK(!Submit());
    Atlas.OmitExtra = false;
    Atlas.MissingExtra = true;
    CHECK(!Submit());
    Atlas.MissingExtra = false;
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
    Measure<Desktop,true,true>(Renderer,Tasks,In);
    CHECK(!Renderer.GetRHI()->GetCounters().ValidationErrors && !Renderer.GetRHI()->GetCounters().ValidationWarnings);
    Renderer.Shutdown();
}

struct FSingleProgram : Forward::FDefaultSurfaces
{
    static constexpr bool bVertexChannels = true;
    static constexpr unsigned TextureCount = 1;
    static inline const std::array<FMaterialSurfaceProgram,1> Programs{{
        {"surf.BaseColor=vec3(0); surf.Emissive=SampleMaterial0(mp.UV1,mp.UV1Dx,mp.UV1Dy).rgb"
         " * mp.VertexColor.rgb;",{},1}}};
};

// No tangent stream or stock maps, one extra sample. Exercise the sparse
// vertex bindings and enforce that culling and lighting share a profile.
void RunSingleTexture(const FWorkerPool& Pool, FTaskSystem& Tasks)
{
    using FPath = Forward::TForwardPipeline<Forward::TMobileTraits<Forward::FCPUVisibility,
        Forward::FSimpleLights,Forward::FBakedGI,FSingleProgram>, FShadows>;
    static_assert(!FBasic::SupportsPipeline<FMobile::FVisibility,FPath::FLightCulling,FPath::FLighting>());
    auto Mesh = Quad();
    for (const auto& V : Mesh.Vertices)
        CHECK(PackVertexChannels({.5f+.5f*V.Position[0],.5f},{1,.25f,1,1},Mesh.Channels.emplace_back()));
    FAtlasSource Source;
    Source.Standalone = true;
    FPath::FVisibility Visibility(std::move(Mesh));
    FPath::FLightCulling Lights;
    FPath::FLighting Lighting;
    FShadows::TProducer<FCascades> Shadows;
    TPostProcessRenderFeature<FMobilePostProcessTraits> Post(FMobilePostProcessConfig{});
    TOutputRenderFeature<FOutputTraits> Output;
    FBasic Renderer;
    FRenderFrameworkDesc Desc;
    Desc.InitialExtent = Size;
    Desc.DebugName = "Forward.Single";
    CHECK(Renderer.AssemblePipeline(Source,Visibility,Lights,Lighting,Shadows,Post,Output));
    CHECK(Renderer.Initialize(Pool,std::move(Desc)));
    FInput In;
    auto& Object = In.Objects.emplace_back();
    Object.PositionScale[2] = .4f;
    Object.Program = 1;
    Object.AlphaCutoff = .5f;
    Tasks.Advance(Tasks.Frame()+1);
    CHECK(!Renderer.RenderFrame(Tasks,{.UserFrameData=&In}));
    Object.AlphaCutoff = -1;
    const auto Work = Renderer.RenderFrame(Tasks,{.UserFrameData=&In});
    CHECK(Work && Renderer.WaitForSubmissions() && Work.GetStatus()==ERDGSubmitStatus::Accepted);
    FImage Image;
    std::uint32_t W{}, H{};
    CHECK(Renderer.GetRDG()->ReadbackRenderTarget("Output.Color",Work.Slot,W,H,Image));
    CHECK(W==Size.Width && H==Size.Height);
    Expect(Image,80,90,{85,0,0,255});
    Expect(Image,240,90,{0,51,0,255});
    CHECK(!Renderer.GetRHI()->GetCounters().ValidationErrors && !Renderer.GetRHI()->GetCounters().ValidationWarnings);
    Renderer.Shutdown();
}
