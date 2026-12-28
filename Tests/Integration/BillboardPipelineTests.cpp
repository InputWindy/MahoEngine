// Copyright (c) 2026 Maho Engine contributors.
#include <BillboardRenderFeature/BillboardRenderFeature.h>
#include <EntryPoint.h>
#include <GameplayFramework/GameplayFramework.h>
#include <OutputRenderFeature/OutputRenderFeature.h>
#include <PostProcessRenderFeature/PostProcessRenderFeature.h>
#include <RenderComponent/RenderComponents.h>
#include <RenderFeature/RenderFeature.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>
#include <SceneComponent/SceneComponents.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using namespace Maho::Billboard;
using FClock = std::chrono::steady_clock;
constexpr FRHIExtent2D Size{32, 32};
constexpr FAssetGuid White{1, 2}, Split{3, 4};
constexpr auto Dim = ESpaceDimType::Space3D;
#define REQUIRE(...) do { if (!(__VA_ARGS__)) throw std::runtime_error( \
    std::string("Billboard line ") + std::to_string(__LINE__) + " failed " #__VA_ARGS__); } while (false)

struct FPacket
{
    FRequest Input{};
    float Depth = 0;
    bool ShowCapture = false, WrongDepth = false, Duplicate = false, Stale = false;
    bool MissingFirstCapture = false;
    std::size_t ReadCapture = 0;
};

struct FBackgroundTraits
{
    static constexpr std::string_view Name = "Test.Background";
    static constexpr int Order = 0;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{};
    using FProduces = std::tuple<FSceneColor, FSceneDepth>;
};

// Resource lifetime ends only after the framework has retired prior submissions.
struct FBackground final : TRenderFeatureBase<FBackgroundTraits>
{
    FRHITextureDesc Desc{2, 1, 1, ERHIFormat::R8G8B8A8_UNorm,
        ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst, "Test.Billboard"};
    std::array<FRHITextureHandle, 2> Textures{};
    std::array<FAtlas, 2> Bindings{};
    FRDGTextureHandle Old{};

    bool OnAttach(const FRenderContext& Ctx) override
    {
        constexpr std::uint8_t Pixels[2][8]{{255,255,255,255, 255,255,255,255}, {255,0,0,255, 0,255,0,255}};
        for (auto I = 0u; I < Textures.size(); ++I)
        {
            auto& T = Textures[I];
            T = Ctx.RHI->CreateTexture(Desc);
            if (!T.IsValid() || !Ctx.RHI->UploadTextureBlocking(T, std::as_bytes(std::span(Pixels[I]))))
            {
                OnDetach(Ctx);
                return false;
            }
        }
        return true;
    }
    void OnDeviceFault() noexcept override { Textures = {}; Bindings = {}; Old = {}; }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        for (auto T : Textures) if (T.IsValid()) Ctx.RHI->DestroyTexture(T);
        OnDeviceFault();
    }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        if (!Ctx.UserFrameData) return Ctx.RequestAbort();
        const auto& Packet = *static_cast<const FPacket*>(Ctx.UserFrameData);
        auto& G = Ctx.Builder;
        auto& In = Ctx.Blackboard->Emplace<FRequest>(Packet.Input);
        Bindings[0] = {White, Packet.Stale ? Old : G.ImportExternalTexture("White", Textures[0], Desc)};
        Bindings[1] = {Packet.Duplicate ? White : Split, G.ImportExternalTexture("Split", Textures[1], Desc)};
        Old = Bindings[0].Texture;
        In.Textures = Bindings;
        auto& Views = Ctx.Blackboard->Emplace<FRenderViews>();
        auto Clear = [&](FRenderViewResources& View)
        {
            const auto Color = G.CreateTransientTexture({Size.Width, Size.Height, 1, ERHIFormat::R16G16B16A16_SFloat,
                ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled, "Test.Color"});
            const auto Depth = G.CreateTransientTexture({Size.Width, Size.Height, 1, ERHIFormat::D32_SFloat,
                ERHITextureUsage::DepthStencilAttachment, "Test.Depth"});
            FRDGRenderTargetBindingSlots Targets{};
            Targets[0] = {Color, ERHILoadOp::Clear, ERHIStoreOp::Store, {0, 0, 0, 0}};
            Targets.DepthStencil = {Depth, ERHILoadOp::Clear, ERHIStoreOp::Store, Packet.Depth};
            if (!G.AddPass("Test.Clear", Targets, [](IRDGPassBuilder&, const FRHIRenderTargetLayout&) -> FRDGExecuteFn
                { return [](const FRDGPassContext&) {}; })) return Ctx.RequestAbort();
            View.SceneColor = {Color, ERenderAlpha::Premultiplied};
            View.SceneDepth = {Depth, !Packet.WrongDepth};
        };
        Clear(Views.Main);
        for (std::size_t I=0; I<In.Captures.size(); ++I)
        {
            auto& Capture = Views.Captures.emplace_back();
            if (I || !Packet.MissingFirstCapture) Clear(Capture);
        }
    }
};

struct FSelectTraits
{
    static constexpr std::string_view Name = "Test.SelectReadback";
    static constexpr int Order = 600;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{};
    using FConsumes = std::tuple<FSceneColor>;
};

struct FSelect final : TRenderFeatureBase<FSelectTraits>
{
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        const auto& Packet = *static_cast<const FPacket*>(Ctx.UserFrameData);
        if (Packet.ShowCapture)
        {
            auto* V = Ctx.Blackboard->Find<FRenderViews>();
            if (!V || Packet.ReadCapture >= V->Captures.size()) return Ctx.RequestAbort();
            std::swap(V->Main, V->Captures[Packet.ReadCapture]);
        }
    }
};

using FPolicy = TExtendRenderPolicy<TRenderTraits<ERenderProfile::MobileForward3D>,
    RenderPolicyMixins::THeadlessSurface, RenderPolicyMixins::TPruneMaterial, RenderPolicyMixins::TEnableShaderCompiler>;
using FRenderer = TRenderFrameworkWithPolicy<FPolicy>;
using FPost = TPostProcessRenderFeature<FLightweightPostProcessTraits>;
using FOutput = TOutputRenderFeature<FOutputTraits>;
static_assert(FRenderer::SupportsPipeline<FBackground, FBillboardRenderFeature, FSelect, FPost, FOutput>());
static_assert(!FRenderer::SupportsPipeline<FBillboardRenderFeature, FPost, FOutput>());

FView Front()
{
    FView V{};
    V.Eye = {0, 0, 1};
    V.ViewProjection.M[5] = -1;
    return V;
}

FView Side()
{
    FView V{};
    V.Eye = {1, 0, .5f};
    V.Forward = {-1, 0, 0};
    V.ViewProjection = {{0,0,1,0, 0,-1,0,0, -1,0,0,0, .5f,0,.5f,1}};
    return V;
}

FRenderProxy Marker(FVec3 Position = {0,0,.5f}, FAssetGuid Id = White)
{
    FRenderProxy P{};
    P.RelativePosition = Position;
    P.Payload = FBillboardProxy{Id};
    return P;
}
FBillboardProxy& BillboardOf(FRenderProxy& P) { return std::get<FBillboardProxy>(P.Payload); }

// The stress path builds standalone immutable pages to exclude ECS mutation
// from timing. The end-to-end test below uses an actual world and RenderScene.
FRenderSceneSnapshot Publish(std::span<const FRenderProxy> Inputs)
{
    auto Scene = std::make_shared<FRenderScenePacket>();
    while (!Inputs.empty())
    {
        auto Page = std::make_shared<FRenderProxyPage>();
        auto N = (std::min)(FRenderProxyPage::Capacity, Inputs.size());
        Page->Proxies.assign(Inputs.begin(), Inputs.begin() + N);
        Scene->Pages.push_back(std::move(Page));
        Inputs = Inputs.subspan(N);
    }
    return Scene;
}

using FPixel = std::array<int,4>;
constexpr FPixel Clear{}, Red{255,0,0,255}, Green{0,255,0,255}, Solid{255,255,255,255};

struct FRun
{
    FRenderer& Renderer;
    FTaskSystem& Tasks;
    FBillboardRenderFeature& Feature;
    FPacket Packet{};
    std::vector<std::byte> Pixels;

    void Scene(std::initializer_list<FRenderProxy> Proxies)
    {
        std::vector<FRenderProxy> Rows(Proxies);
        for (std::size_t I=0; I<Rows.size(); ++I) Rows[I].Object = I+1;
        Packet = {};
        Packet.Input.Scene = Publish(Rows);
        Packet.Input.Main = Front();
    }
    void Frame(bool Read = true)
    {
        Tasks.Advance(Tasks.Frame() + 1);
        const auto Result = Renderer.RenderFrame(Tasks, {.UserFrameData = &Packet});
        REQUIRE(Result);
        Tasks.Wait(Result.Task);
        REQUIRE(Result.GetStatus() == ERDGSubmitStatus::Accepted);
        if (Read)
        {
            std::uint32_t W = 0, H = 0;
            REQUIRE(Renderer.GetRDG()->ReadbackRenderTarget("Output.Color", Result.Slot, W, H, Pixels));
            REQUIRE(W == Size.Width && H == Size.Height && Pixels.size() == W * H * 4);
        }
    }
    void Reject()
    {
        Tasks.Advance(Tasks.Frame() + 1);
        REQUIRE(!Renderer.RenderFrame(Tasks, {.UserFrameData = &Packet}));
        REQUIRE(!Feature.GetStats().Draws);
    }
    void Pixel(unsigned X, unsigned Y, FPixel Expected)
    {
        for (std::size_t I=0; I<4; ++I)
        {
            const auto Actual = std::to_integer<int>(Pixels[(Y * Size.Width + X)*4 + I]);
            if (std::abs(Actual - Expected[I]) > 2)
            {
                std::fprintf(stderr,"Billboard (%u,%u) channel=%zu received %d expected %d\n", X,Y,I,Actual,Expected[I]);
                throw std::runtime_error("GPU readback mismatch");
            }
        }
    }

    void GameplayViews()
    {
        TGameplayFramework<Dim> Game;
        auto* Feature3D = Game.AddFeature<TRenderFeature<Dim>>();
        REQUIRE(Feature3D && Game.Initialize());
        auto& ECS = Game.GetRegistry();
        FWorldTransform3DComponent Transform{};
        Transform.RelativePosition = {.25f,0,.5f};
        FBillboardComponent Component{FBillboardProxy{Split}};
        Component.VisibilityMask = 2;
        Component.Proxy.Size = {.5f,.5f};
        const auto E = ECS.CreateEntity(Transform, Component, FSpriteComponent{FSpriteProxy{White}});
        REQUIRE(E.IsValid() && Game.Tick({}) == EGameplayTickResult::Success);
        auto Old = Feature3D->Snapshot();
        REQUIRE(Old && Old->Size() == 2);
        std::array Captures{Side()};
        auto& Input = Packet.Input;
        Input = {Old, {}, Front(), Captures};
        Frame();
        REQUIRE(Feature.GetStats().Scanned == 2 && Feature.GetStats().Draws == 2);
        Pixel(15,16,Clear);
        Pixel(16,16,Red);
        Pixel(23,16,Green);
        Packet.ShowCapture = true;
        Frame();
        REQUIRE(!Feature.GetStats().Scanned && Feature.GetStats().Visible == 2);
        Pixel(11,16,Clear);
        Pixel(12,16,Red);
        Pixel(19,16,Green);
        Pixel(20,16,Clear);
        Captures[0].VisibilityMask = 1;
        Frame();
        Pixel(16,16,Clear);
        REQUIRE(Feature.GetStats().Culled == 1 && Feature.GetStats().Visible == 1);
        Captures[0] = Side();
        Component.Intent.Set(ERenderParticipation::Capture, false);
        Component.Proxy.UV = {1,0,0,1};
        *ECS.GetComponent<FBillboardComponent>(E) = Component;
        REQUIRE(Game.Tick({}) == EGameplayTickResult::Success);
        Input.Scene = Feature3D->Snapshot();
        REQUIRE(Input.Scene != Old);
        Frame();
        Pixel(16,16,Clear);
        REQUIRE(Feature.GetStats().Scanned == 2 && Feature.GetStats().Visible == 1);
        Packet.ShowCapture = false;
        Frame();
        Pixel(16,16,Green);
        Pixel(23,16,Red);
        REQUIRE(ECS.RemoveComponent<FBillboardComponent>(E));
        REQUIRE(Game.Tick({}) == EGameplayTickResult::Success);
        Input.Scene = Feature3D->Snapshot();
        REQUIRE(Input.Scene->Size() == 1);
        Frame();
        Pixel(16,16,Clear);
        REQUIRE(!Feature.GetStats().Draws && !Feature.GetStats().UploadBytes);
        Game.Shutdown();
        Input.Scene = Old;
        Frame();
        Pixel(16,16,Red);
        Packet = {};
    }

    void ExcludedCapture()
    {
        Scene({Marker({.25f,0,.5f}, Split)});
        std::array Captures{Front(), Side()};
        Captures[0].VisibilityMask = 0; // Slot reserved for indirect light.
        Packet.Input.Captures = Captures;
        Packet.ShowCapture = true;
        Frame();
        Pixel(16,16,Clear);
        REQUIRE(Feature.GetStats().Draws == 2 && Feature.GetStats().Visible == 2);
        // No camera or compatible attachments are needed for the GI slot.
        // The ordinary capture at index one keeps its own camera and targets.
        Captures[0].Forward = {};
        Packet.MissingFirstCapture = true;
        Packet.ReadCapture = 1;
        Frame();
        Pixel(16,16,Green);
        REQUIRE(Feature.GetStats().Draws == 2 && !Feature.GetStats().Culled);
        Captures[0] = Front();
        Reject(); // An ordinary capture still requires color and depth.
        Packet.MissingFirstCapture = false;
        Packet.ReadCapture = 0;
        Frame();
        Pixel(16,16,Red);
        REQUIRE(Feature.GetStats().Draws == 3);
        Packet = {};
    }

    void Projection()
    {
        auto P = Marker();
        auto& B = BillboardOf(P);
        B.Pivot = {0,1};
        B.Size = {6,4};
        B.Units = EBillboardSize::Pixels;
        Scene({P});
        Frame();
        Pixel(16,12,Solid);
        Pixel(21,15,Solid);
        Pixel(22,15,Clear);
        Pixel(16,16,Clear);
        // Perspective, z_clip = .1, w = distance to the eye. Changing w
        // preserves a pixel extent and changes a world extent.
        const FMat4 Perspective{{1,0,0,0, 0,-1,0,0, 0,0,0,-1, 0,0,.1f,1}};
        Packet.Input.Main.ViewProjection = Perspective;
        Frame();
        Pixel(21,15,Solid);
        Pixel(22,15,Clear);
        B.Units = EBillboardSize::World;
        B.Size = {.25f,.25f};
        B.Pivot = {.5f,.5f};
        B.Facing = EBillboardFacing::Camera;
        Scene({P});
        Packet.Input.Main.ViewProjection = Perspective;
        Frame();
        Pixel(12,12,Solid);
        Pixel(11,12,Clear);
        P.RelativePosition.Z = 0;
        Scene({P});
        Packet.Input.Main.ViewProjection = Perspective;
        Frame();
        Pixel(12,12,Clear);
        Pixel(14,14,Solid);
        // An off-centre point-facing plane is narrower than a screen-aligned
        // one. Only its right edge is closer to the eye than z=.5.
        B.Size = {1,1};
        P.RelativePosition = {.5f,0,.5f};
        Scene({P});
        Frame();
        Pixel(17,16,Clear);
        Pixel(20,16,Solid);
        Pixel(28,16,Solid);
        Packet.Depth = .5f;
        Frame();
        Pixel(20,16,Clear);
        Pixel(28,16,Solid);
        // Eye coincident with the marker, then an axis parallel to sight.
        P.RelativePosition = {0,0,1};
        Scene({P});
        Frame();
        Pixel(16,16,Solid);
        B.Facing = EBillboardFacing::LockedAxis;
        B.Axis = {0,0,1};
        P.RelativePosition.Z = .5f;
        Scene({P});
        Frame();
        Pixel(16,16,Clear);
        // Only the upper part of the slanted plane passes reverse-Z.
        B.Axis = {0,1,1};
        B.Size = {1,1};
        Scene({P});
        Packet.Depth = .5f;
        Frame();
        Pixel(16,12,Solid);
        Pixel(16,19,Clear);
        P.RelativePosition.Z = .8f;
        Scene({P});
        Packet.Input.Main.ViewProjection = Perspective;
        Frame();
        Pixel(16,16,Solid);
        P.RelativePosition.Z = .5f;
        B.Axis = {1,0,0};
        B.Size = {.25f,1};
        Scene({P});
        Frame();
        Pixel(9,16,Solid);
        Pixel(16,12,Clear);
        // A partially offscreen marker survives conservative clip tests.
        B.Facing = EBillboardFacing::ViewPlane;
        B.Size = {1,1};
        P.RelativePosition = {1.25f,0,.5f};
        auto Behind = Marker({0,0,1.25f});
        auto Off = Marker({-3,0,.5f});
        Scene({P, Behind, Off});
        Frame();
        REQUIRE(Feature.GetStats().Visible == 1 && Feature.GetStats().Culled == 2);
        Pixel(31,16,Solid);
        Pixel(26,16,Clear);
    }

    void Alpha()
    {
        auto Near = Marker({0,0,.75f}), Middle = Marker({0,0,.5f}, Split), Far = Marker({0,0,.25f});
        BillboardOf(Near).Tint = {0,0,1,.5f};
        BillboardOf(Middle).UV = {.5f,0,1,1};
        BillboardOf(Middle).Tint.W = .5f;
        BillboardOf(Far).Tint = {1,0,0,.5f};
        Scene({Near,Far,Middle});
        Frame();
        Pixel(16,16,{32,64,128,223});
        REQUIRE(Feature.GetStats().Draws == 3);
        // Override depth sorting. The farther red quad still contributes
        // after the near blue one, proving no transparent depth writes.
        Far.OrderInLayer = 1;
        Scene({Near,Far,Middle});
        Frame();
        Pixel(16,16,{128,32,64,223});
        REQUIRE(Feature.GetStats().Draws == 2);
        Packet.Depth = .6f;
        Frame();
        Pixel(16,16,{0,0,128,128});
        Near.RelativePosition = Far.RelativePosition;
        Far.OrderInLayer = 0;
        Scene({Near,Far});
        Frame();
        Pixel(16,16,{128,0,64,191});
        REQUIRE(Feature.GetStats().Draws == 1);
    }

    void Failures()
    {
        Scene({Marker()});
        Frame();
        Packet.Stale = true;
        Reject();
        Packet.Stale = false;
        Packet.Duplicate = true;
        Reject();
        Packet.Duplicate = false;
        Packet.WrongDepth = true;
        Reject();
        Packet.WrongDepth = false;
        Packet.Input.Main.Up = Packet.Input.Main.Forward;
        Reject();
        Packet.Input.Main = Front();
        Packet.Input.Main.ViewProjection.M[4] = std::numeric_limits<float>::quiet_NaN();
        Reject();
        auto P = Marker();
        BillboardOf(P).Facing = EBillboardFacing::LockedAxis;
        BillboardOf(P).Axis = {};
        Scene({P});
        Reject();
        BillboardOf(P).Axis = {0,1,0};
        BillboardOf(P).Units = EBillboardSize::Pixels;
        Scene({P});
        Reject();
        Scene({Marker({0,0,.5f},{7,7})});
        Reject();
        Scene({Marker()});
        std::array Grants{FRenderAllocation{.Feature=&Feature, .WorkItems=1, .Bytes=1}};
        REQUIRE(!Renderer.RenderFrame(Tasks, {.UserFrameData=&Packet,.Budget={.Allocations=Grants}}));
        REQUIRE(Grants[0].Usage.Rejected);
        Frame();
        Pixel(16,16,Solid);
    }

    void InvalidUpdates()
    {
        auto Sprite = Marker();
        Sprite.Payload = FSpriteProxy{White};
        Scene({Sprite, Marker()});
        const auto A = Packet.Input.Scene;
        Frame();
        Pixel(16,16,Solid);
        const auto TryBad = [&](std::shared_ptr<FRenderScenePacket> B, bool DeclareEdit = false)
        {
            std::vector<FRenderProxyChange> Changes;
            if (DeclareEdit) Changes.push_back({(*A)[1].Key(),1,1});
            FRenderScenePacket::SetChanges(A,B,std::move(Changes));
            Packet.Input.Scene = B;
            Reject();
            Packet.Input.Scene = A;
            Frame();
            REQUIRE(!Feature.GetStats().Scanned && Feature.GetStats().Visible == 1);
            Pixel(16,16,Solid);
        };
        TryBad(std::make_shared<FRenderScenePacket>());
        auto Null = std::make_shared<FRenderScenePacket>();
        Null->Pages.push_back(nullptr);
        TryBad(Null);
        const auto WithPage = [](std::vector<FRenderProxy> Rows)
        {
            auto Result = std::make_shared<FRenderScenePacket>();
            Result->Pages.push_back(std::make_shared<FRenderProxyPage>(FRenderProxyPage{std::move(Rows)}));
            return Result;
        };
        TryBad(WithPage({}));
        TryBad(WithPage({(*A)[0]}), true);
        TryBad(WithPage(std::vector<FRenderProxy>(FRenderProxyPage::Capacity+1, Marker())));
        // Keep the old billboard and silently introduce another one in a
        // previously filtered row. Checking only cached offsets misses it.
        auto Added = (*A)[0];
        Added.Payload = FBillboardProxy{Split};
        TryBad(WithPage({Added, (*A)[1]}));
        TryBad(WithPage({(*A)[1], (*A)[0]}), true);

        auto Changed = WithPage({Added, (*A)[1]});
        constexpr auto Missing = FRenderProxyChange::Missing;
        FRenderScenePacket::SetChanges(A,Changed,{{(*A)[0].Key(),0,Missing},{Added.Key(),Missing,0}});
        Packet.Input.Scene = Changed;
        Frame();
        REQUIRE(Feature.GetStats().Scanned == 2 && Feature.GetStats().Visible == 2);
        auto Empty = std::make_shared<FRenderScenePacket>();
        FRenderScenePacket::SetChanges(Changed,Empty,{{Added.Key(),0,Missing},{(*A)[1].Key(),1,Missing}});
        Packet.Input.Scene = Empty;
        Frame();
        Pixel(16,16,Clear);
        REQUIRE(!Feature.GetStats().Visible && !Feature.GetStats().Draws);
    }

    void Sparse()
    {
        constexpr std::size_t N = 10000, Row = 5763, Capacity = FRenderProxyPage::Capacity;
        std::vector<FRenderProxy> Rows(N, Marker());
        for (std::size_t I = 0; I < N; ++I)
        {
            Rows[I].Object = I+1;
            if (I != Row) Rows[I].Payload = FSpriteProxy{White};
        }
        Packet.Input.Scene = Publish(Rows);
        Frame();
        REQUIRE(Feature.GetStats().Scanned == N && Feature.GetStats().Visible == 1);
        Pixel(16,16,Solid);
        std::array<double,20> Ms{};
        for (std::size_t I = 0; I < Ms.size(); ++I)
        {
            const auto A = Packet.Input.Scene;
            auto B = std::make_shared<FRenderScenePacket>();
            B->Pages = A->Pages;
            auto Page = std::make_shared<FRenderProxyPage>(*A->Pages[Row / Capacity]);
            auto& P = Page->Proxies[Row % Capacity];
            BillboardOf(P).Tint = I%2 ? FVec4{1,0,0,1} : FVec4{0,1,0,1};
            B->Pages[Row / Capacity] = Page;
            FRenderScenePacket::SetChanges(A,B,{{P.Key(),Row,Row}});
            Packet.Input.Scene = B;
            auto Before = FClock::now();
            Frame(false);
            Ms[I] = std::chrono::duration<double, std::milli>(FClock::now()-Before).count();
            auto Stats = Feature.GetStats();
            REQUIRE(Stats.Scanned == Capacity && Stats.Visible == 1 && Stats.Draws == 1 && Stats.UploadBytes == 80);
        }
        std::sort(Ms.begin(), Ms.end());
        std::printf("Billboard sparse N=%zu scanned=%zu CPU frame to accepted P50=%.3f ms P95=%.3f ms\n",
                    N, Capacity, Ms[9], Ms[18]);
        Frame();
        REQUIRE(!Feature.GetStats().Scanned);
        Pixel(16,16,Red);
        // A late malformed page cannot partially replace the earlier indexed
        // pages. Retry the original packet without retaining a failed edit.
        const auto A = Packet.Input.Scene;
        auto Bad = std::make_shared<FRenderScenePacket>();
        Bad->Pages = A->Pages;
        Bad->Pages[Row / Capacity] = std::make_shared<FRenderProxyPage>(*A->Pages[Row / Capacity]);
        Bad->Pages.back().reset();
        FRenderScenePacket::SetChanges(A,Bad,{});
        Packet.Input.Scene = Bad;
        Reject();
        Packet.Input.Scene = A;
        Frame();
        REQUIRE(!Feature.GetStats().Scanned && Feature.GetStats().Visible == 1);
        Pixel(16,16,Red);
    }

    void Stress()
    {
        for (const auto N : {1000u,10000u})
        {
            std::vector<FRenderProxy> Rows(N, Marker());
            for (unsigned I=0; I<N; ++I)
            {
                Rows[I].Object = I+1;
                Rows[I].RelativePosition = {(float(I%32)+.5f)/16-1, (float((I/32)%32)+.5f)/16-1, .5f};
                BillboardOf(Rows[I]).Size = {1.f/16,1.f/16};
            }
            Packet.Input.Scene = Publish(Rows);
            Frame();
            Pixel(0,0,Solid);
            REQUIRE(Feature.GetStats().Scanned == N);
            std::array<double,20> Ms{};
            for (auto& T : Ms)
            {
                auto Before = FClock::now();
                Frame(false);
                T = std::chrono::duration<double, std::milli>(FClock::now()-Before).count();
                const auto Stats = Feature.GetStats();
                REQUIRE(!Stats.Scanned && Stats.Visible == N && Stats.Draws == 1 && Stats.UploadBytes == N*80);
            }
            std::sort(Ms.begin(), Ms.end());
            std::printf("Billboard N=%u draws=1 uploaded=%zu B CPU frame to accepted P50=%.3f ms P95=%.3f ms\n",
                        N, Feature.GetStats().UploadBytes, Ms[9], Ms[18]);
            Packet.Input.Main.VisibilityMask = 0;
            Frame();
            REQUIRE(!Feature.GetStats().Draws && !Feature.GetStats().UploadBytes && Feature.GetStats().Culled == N);
            Pixel(0,0,Clear);
            Packet.Input.Main = Front();
        }
        // Preserve 64 separate runs with identical depths. Every marker
        // covers one pixel. An incorrect FirstInstance repeats the left edge.
        std::vector<FRenderProxy> Alternate(64, Marker());
        for (unsigned I=0; I<Alternate.size(); ++I)
        {
            auto& P = Alternate[I];
            P.Object = I + 1;
            P.RelativePosition = {(float(I%32)+.5f)/16-1, 1-(float(I/32)+.5f)/16, .5f};
            auto& B = BillboardOf(P);
            B.Texture = I%2 ? Split : White;
            B.UV = {0,0,.5f,1};
            B.Size = {1.f/16,1.f/16};
        }
        std::reverse(Alternate.begin(), Alternate.end());
        Packet.Input.Scene = Publish(Alternate);
        Frame();
        REQUIRE(Feature.GetStats().Draws == Alternate.size());
        for (unsigned I=0; I<Alternate.size(); ++I) Pixel(I%32,I/32,I%2 ? Red : Solid);
    }
};

class FBillboardTests final : public FEngineBase
{
    int OnRun() override try
    {
        FBackground Background;
        FBillboardRenderFeature Billboards;
        FSelect Select;
        FPost Post;
        FOutput Output;
        FRenderer Renderer;
        REQUIRE(Renderer.AssemblePipeline(Background, Billboards, Select, Post, Output));
        if (!Renderer.Initialize(WorkerPool(), {.InitialExtent=Size}))
            throw std::runtime_error(std::string(Renderer.GetLastError()) + " " + std::string(Billboards.GetAttachError()));
        FRun Run{Renderer, TaskSystem(), Billboards};
        Run.GameplayViews();
        Run.ExcludedCapture();
        Run.Projection();
        Run.Alpha();
        Run.Failures();
        Run.InvalidUpdates();
        Run.Sparse();
        Run.Stress();
        REQUIRE(!Renderer.GetRHI()->GetCounters().ValidationErrors);
        Renderer.Shutdown();
        return 0;
    }
    catch (const std::exception& Ex)
    {
        std::fprintf(stderr, "BillboardPipeline failed: %s\n", Ex.what());
        return 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FBillboardTests)
