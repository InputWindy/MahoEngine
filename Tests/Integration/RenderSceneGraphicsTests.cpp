// Copyright (c) 2026 Maho Engine contributors.
// Build the same graphics consumer with isolated and gameplay-produced inputs.
#include <RenderScene/RenderSceneGraphics.h>
#include <Asset/AssetFormat.h>
#include <EntryPoint.h>
#include <RenderFramework/RenderFramework.h>
#include <Runtime/EngineBase.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <memory>
#include <span>
#include <variant>
#include <vector>

#if defined(MAHO_TEST_RENDER_SCENE_GAMEPLAY)
#include <GameplayFramework/GameplayFramework.h>
#include <RenderFeature/RenderFeature.h>
#include <SceneFeature/SceneFeature.h>
#elif __has_include(<ECS/IECS.h>) || __has_include(<GameplayFramework/GameplayFramework.h>) \
    || __has_include(<RenderFeature/RenderFeature.h>) || __has_include(<RenderScene/IRenderScene.h>)
#error A render-only consumer must be independent of gameplay and its backend.
#endif

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using FBridge = FRenderSceneGraphics;

constexpr FRHIExtent2D Extent{8, 8};
constexpr FAssetGuid Image{1, 2};
constexpr auto Bytes = Extent.Width * Extent.Height * 4;
constexpr FAssetGuid Building{5, 1}, Actor{5, 2};
constexpr FAssetGuid Brick{6, 1}, Glass{6, 2}, Metal{6, 3}, Cloth{6, 4};
constexpr std::array Materials{Brick, Glass, Metal, Cloth};

template<ESpaceDimType Dimension>
FRenderSceneSnapshot MakeScene(std::uint32_t Frame)
{
#if defined(MAHO_TEST_RENDER_SCENE_GAMEPLAY)
    // Release both worlds before the renderer starts consuming either packet.
    TGameplayFramework<Dimension> World;
    auto* Scene = World.template AddFeature<TSceneFeature<Dimension>>();
    auto* Render = World.template AddFeature<TRenderFeature<Dimension>>();
    if (!Scene || !Render || !World.Initialize()) { return {}; }
    FSpriteComponent Sprite{};
    Sprite.Proxy.Texture = Image;
    Sprite.Proxy.Frame = Frame;
    auto Entity = Scene->SpawnNode({}, {});
    if (!Entity.IsValid() || !World.GetRegistry().AddComponent(Entity, Sprite)
        || World.Tick({}) != EGameplayTickResult::Success) { return {}; }
    return Render->Snapshot();
#else
    FSpriteProxy Sprite{};
    Sprite.Texture = Image;
    Sprite.Frame = Frame;
    auto Page = std::make_shared<FRenderProxyPage>();
    auto& Proxy = Page->Proxies.emplace_back();
    Proxy.Object = 1;
    Proxy.Payload = Sprite;
    auto Scene = std::make_shared<FRenderScenePacket>();
    Scene->Dimension = Dimension;
    Scene->Revision = 1; // Different scenes may have matching revisions.
    Scene->Pages.push_back(std::move(Page));
    return Scene;
#endif
}

// One entity with two mesh instances. The project picks a different LOD for
// each graph, without resubmitting or changing the original snapshot.
FRenderSceneSnapshot MakeMeshScene()
{
#if defined(MAHO_TEST_RENDER_SCENE_GAMEPLAY)
    constexpr auto Dim = ESpaceDimType::Space3D;
    TGameplayFramework<Dim> World;
    auto* Scene = World.AddFeature<TSceneFeature<Dim>>();
    auto* Render = World.AddFeature<TRenderFeature<Dim>>();
    if (!Scene || !Render || !World.Initialize()) { return {}; }
    const auto Entity = Scene->SpawnNode({}, {});
    FStaticMeshComponent Static{};
    FSkeletalMeshComponent Skin{};
    Static.Mesh = Building;
    Skin.Mesh = Actor;
    if (!Entity.IsValid() || !World.GetRegistry().AddComponent(Entity, Static)
        || !World.GetRegistry().AddComponent(Entity, Skin)
        || !Render->SetMaterial<FStaticMeshComponent>(Entity, 1, Glass)
        || !Render->SetMaterial<FSkeletalMeshComponent>(Entity, 1, Cloth)
        || World.Tick({}) != EGameplayTickResult::Success) { return {}; }
    return Render->Snapshot();
#else
    FStaticMeshProxy Static{};
    FSkeletalMeshProxy Skin{};
    Static.Mesh = Building;
    Skin.Mesh = Actor;
    if (!Static.OverrideMaterials.SetMaterial(1, Glass) || !Skin.OverrideMaterials.SetMaterial(1, Cloth)) { return {}; }
    auto Page = std::make_shared<FRenderProxyPage>();
    Page->Proxies.resize(2);
    Page->Proxies[0].Object = Page->Proxies[1].Object = 2;
    Page->Proxies[0].Payload = Skin;
    Page->Proxies[1].Payload = Static;
    auto Scene = std::make_shared<FRenderScenePacket>();
    Scene->Revision = 1;
    Scene->Pages.push_back(std::move(Page));
    return Scene;
#endif
}

FMeshAssetMeta MeshMeta(bool Skinned)
{
    FMeshAssetMeta Meta{};
    Meta.bIsSkinned = Skinned;
    if (Skinned) { Meta.SkeletonGuid = {7, 1}; }
    Meta.MaterialSlots = {{"Base", Skinned ? Metal : Brick}, {"Trim", Skinned ? Brick : Metal}};
    // The fine LOD splits trim across two sections. The coarse LOD draws
    // the base first, leaving the logical slot numbers unchanged.
    Meta.Lods = {
        {0, 12, 12, 4, 1.0f, {{0, 3, 1, 0, 1}, {3, 6, 0, 1, 2}, {9, 3, 1, 3, 1}}},
        {1, 6, 6, 2, 0.5f, {{0, 3, 0, 0, 1}, {3, 3, 1, 1, 1}}}
    };
    return Meta;
}

struct FInput
{
    FRenderSceneSnapshot Scene;
    std::byte Pattern;
    bool SkipUpload = false;
    const FMeshAssetMeta* Static = nullptr;
    const FMeshAssetMeta* Skinned = nullptr;
    float ScreenSize = 1.0f;
};

struct FOffscreen : FEmptyRenderPolicy
{
    static constexpr bool bUseWindowSurface = false;
    static constexpr bool bUseMaterial = false;
    static constexpr bool bHasInlineFrameHooks = true;
    static constexpr ERHIFormat DepthFormat = ERHIFormat::Unknown;

    static void OnBeforeRecordInline(FRenderFrameContext& Ctx)
    {
        const auto& Input = *static_cast<const FInput*>(Ctx.UserFrameData);
        if (FBridge::FindScene(Ctx) || FBridge::Publish(Ctx, {}) ||
            !FBridge::Publish(Ctx, Input.Scene) || FBridge::Publish(Ctx, Input.Scene) ||
            FBridge::FindScene(Ctx) != Input.Scene) return Ctx.RequestAbort();

        // Bind either a distinct test pattern per material or both sprite frames.
        const auto Target = Ctx.Builder.ImportRenderTarget("Image");
        if (FBridge::BindTexture(Ctx, {}, Target) || !FBridge::BindTexture(Ctx, {Image}, Target) ||
            FBridge::BindTexture(Ctx, {Image}, Target) || FBridge::FindTexture(Ctx, {Image, 1}).IsValid())
            return Ctx.RequestAbort();
        if (Input.Static)
        {
            for (const auto Id : Materials)
            {
                if (Input.SkipUpload && Id == Cloth) { continue; }
                std::array<std::byte, Bytes> Data;
                Data.fill(static_cast<std::byte>(Id.Low) ^ Input.Pattern);
                const auto Upload = Ctx.Builder.CreateTransientBuffer(
                    {Bytes, ERHIBufferUsage::TransferSrc, ERHIMemoryUsage::CpuToGpu, "Material"},
                    std::as_bytes(std::span(Data)));
                if (!FBridge::BindBuffer(Ctx, {Id}, Upload)) return Ctx.RequestAbort();
            }
            return;
        }
        if (Input.SkipUpload) return;
        for (std::uint32_t Frame = 1; Frame <= 2; ++Frame)
        {
            std::array<std::byte, Bytes> Data;
            Data.fill(Frame == 1 ? Input.Pattern : ~Input.Pattern);
            const auto Upload = Ctx.Builder.CreateTransientBuffer(
                {Bytes, ERHIBufferUsage::TransferSrc, ERHIMemoryUsage::CpuToGpu, "Upload"},
                std::as_bytes(std::span(Data)));
            if (!FBridge::BindBuffer(Ctx, {Image, Frame}, Upload)
                || FBridge::BindBuffer(Ctx, {Image, Frame}, Upload)) return Ctx.RequestAbort();
        }
    }
};

class FUpload final : public IRenderFeature
{
public:
    std::size_t Slot = 0;
    bool MissingUpload = false;
    bool MissingMaterial = false;
    FRDGTextureHandle OldTexture{};
    FRDGBufferHandle OldBuffer{};

    std::string_view GetName() const noexcept override { return "Test.SceneUpload"; }
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        MissingUpload = MissingMaterial = false;
        // Use a fresh key so duplicate detection cannot hide a stale handle.
        if (FBridge::BindTexture(Ctx, {Image, 7}, OldTexture)
            || FBridge::BindBuffer(Ctx, {Image, 7}, OldBuffer)) return Ctx.RequestAbort();
        const auto Scene = FBridge::FindScene(Ctx);
        const auto& Input = *static_cast<const FInput*>(Ctx.UserFrameData);
        if (Input.Static)
        {
            if (!Scene || !Input.Skinned || !RecordMesh(Ctx, *Scene, Input)) Ctx.RequestAbort();
            return;
        }
        if (!Scene || Scene->Size() != 1) return Ctx.RequestAbort();
        const auto& Sprite = std::get<FSpriteProxy>((*Scene)[0].Payload);
        const auto ImageHandle = FBridge::FindTexture(Ctx, {Sprite.Texture});
        const auto Pixels = FBridge::FindBuffer(Ctx, {Sprite.Texture, Sprite.Frame});
        MissingUpload = !Pixels.IsValid();
        if (MissingUpload || !ImageHandle.IsValid()) return Ctx.RequestAbort();
        OldTexture = ImageHandle;
        OldBuffer = Pixels;
        Slot = Ctx.Builder.GetSlot();
        if (!Ctx.Builder.AddPass("Upload", [=](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Pixels, ERHIBufferState::TransferSrc)
                || !Pass.WriteTexture(ImageHandle, ERHITextureState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                C.CommandList.CopyBufferToTexture(C.GetRHIBuffer(Pixels), C.GetRHITexture(ImageHandle));
            };
        })) Ctx.RequestAbort();
    }

private:
    bool RecordMesh(const FRenderFrameContext& Ctx, const FRenderScenePacket& Scene, const FInput& Input)
    {
        if (Scene.Size() != 2 || Scene[0].Object != Scene[1].Object) { return false; }
        const auto Target = FBridge::FindTexture(Ctx, {Image});
        if (!Target.IsValid()) { return false; }
        // Each mesh receives half of the image. Map the section's index range
        // to rows, then select the source pixels by the resolved material GUID.
        std::array<FRDGBufferHandle, Extent.Height> Rows{};
        std::vector<FResolvedMeshSection> Sections;
        for (std::size_t I = 0; I < Scene.Size(); ++I)
        {
            const auto* Static = std::get_if<FStaticMeshProxy>(&Scene[I].Payload);
            const auto* Skin = std::get_if<FSkeletalMeshProxy>(&Scene[I].Payload);
            if ((!Static && !Skin) || (Static && Static->Mesh != Building) || (Skin && Skin->Mesh != Actor)) return false;
            const auto& Meta = Static ? *Input.Static : *Input.Skinned;
            const auto Level = FBridge::SelectMeshLod(Static ? Static->Lod : Skin->Lod, Meta, Input.ScreenSize);
            if (!Level) { return false; }
            Sections.resize(1); // Even failed resolution must clear prior output.
            const bool Resolved = Static ? FBridge::ResolveSections(*Static, Meta, *Level, Sections)
                                         : FBridge::ResolveSections(*Skin, Meta, *Level, Sections);
            if (!Resolved)
            {
                MissingMaterial = Sections.empty();
                return false;
            }
            const auto& Lod = Meta.Lods.at(*Level);
            if (Sections.size() != Lod.Submeshes.size()) { return false; }
            constexpr auto Half = Extent.Height / 2;
            for (std::size_t J = 0; J < Sections.size(); ++J)
            {
                const auto& S = Sections[J];
                const auto& Sub = Lod.Submeshes[J];
                if (S.IndexOffset != Sub.IndexOffset || S.IndexCount != Sub.IndexCount
                    || S.MaterialSlot != Sub.MaterialSlot || S.MeshletOffset != Sub.MeshletOffset
                    || S.MeshletCount != Sub.MeshletCount) { return false; }
                const auto Source = FBridge::FindBuffer(Ctx, {S.Material});
                if (!Source.IsValid()) { MissingUpload = true; return false; }
                const auto First = (Static ? 0u : Half) + Half * S.IndexOffset / Lod.IndexCount;
                const auto Count = Half * S.IndexCount / Lod.IndexCount;
                std::fill_n(Rows.begin() + First, Count, Source);
            }
        }
        OldTexture = Target;
        OldBuffer = Rows.front();
        Slot = Ctx.Builder.GetSlot();
        return Ctx.Builder.AddPass("MeshSections", [Rows, Target](IRDGPassBuilder& Pass) -> FRDGExecuteFn
        {
            for (auto It = Rows.begin(); It != Rows.end(); ++It)
            {
                if (!It->IsValid()) { return {}; }
                if (std::find(Rows.begin(), It, *It) == It && !Pass.ReadBuffer(*It, ERHIBufferState::TransferSrc))
                    return {};
            }
            if (!Pass.WriteTexture(Target, ERHITextureState::TransferDst)) { return {}; }
            return [Rows, Target](const FRDGPassContext& C)
            {
                FRHITextureCopyRegion Region{};
                Region.Extent = {Extent.Width, 1, 1};
                for (const auto Source : Rows)
                {
                    C.CommandList.CopyBufferToTexture(C.GetRHIBuffer(Source), C.GetRHITexture(Target), Region);
                    ++Region.TextureOffset.Y;
                }
            };
        });
    }
};

bool CheckLodSelection()
{
    auto Meta = MeshMeta(false);
    Meta.Lods.push_back({2, 3, 3, 1, 0.2f, {{0, 3, 0, 0, 1}}});
    FRenderLod Lod{};
    const auto Select = [&](float ScreenSize) { return FBridge::SelectMeshLod(Lod, Meta, ScreenSize); };
    if (Select(1.5f) != 0u || Select(0.501f) != 0u || Select(0.5f) != 1u
        || Select(0.201f) != 1u || Select(0.2f) != 2u || Select(0) != 2u) return false;
    if (Select(-0.1f) || Select(std::numeric_limits<float>::infinity())
        || Select(std::numeric_limits<float>::quiet_NaN())) return false;
    Lod.Bias = 1;
    if (Select(1) != 1u || Select(0) != 2u) return false;
    Lod.Bias = -1;
    if (Select(0) != 1u || Select(1) != 0u) return false;
    Lod.Bias = 0;
    Lod.Min = Lod.Max = 1;
    if (Select(1) != 1u || Select(0) != 1u) return false;
    Lod.Min = 2;
    if (Select(0)) return false;
    Lod = {};
    Lod.Min = 3;
    if (Select(1)) return false;
    Lod = {};
    for (float Bad : {0.0f, 0.5f, 0.6f, std::numeric_limits<float>::quiet_NaN()})
    {
        Meta.Lods.back().ScreenSizeHint = Bad;
        if (Select(1)) return false; // Even a bad threshold after the selected level invalidates the table.
    }
    Meta.Lods.clear();
    return !Select(0);
}

bool CheckMeshLodRanges()
{
    const auto Static = MeshMeta(false);
    const auto Check = [](auto Proxy, const FMeshAssetMeta& Meta)
    {
        Proxy.Lod.Min = Proxy.Lod.Max = 1;
        std::vector<FResolvedMeshSection> Draws;
        return Proxy.OverrideMaterials.SetMaterial(1, Glass)
            && FBridge::ResolveSections(Proxy, Meta, 1, Draws) && Draws.size() == 2
            && Draws[0].Material == Meta.MaterialSlots[0].DefaultMaterial && Draws[1].Material == Glass
            && !FBridge::ResolveSections(Proxy, Meta, 0, Draws) && Draws.empty();
    };
    FFoliageProxy Leaves{};
    Leaves.Mesh = Building;
    Leaves.Instances = {{8, 1}, 12, 16, 3};
    FInstancedStaticMeshProxy Batch{};
    Batch.Mesh = Building;
    Batch.Instances = Leaves.Instances;
    FSplineMeshProxy Spline{};
    Spline.Mesh = Building;
    FHLODProxy Cluster{};
    Cluster.Mesh = Building;
    Cluster.Cluster = 42;
    Cluster.Layer = 1;
    return Check(FStaticMeshProxy{Building}, Static) && Check(FSkeletalMeshProxy{Actor}, MeshMeta(true))
        && Check(Leaves, Static) && Check(Cluster, Static) && Check(Batch, Static) && Check(Spline, Static);
}

bool CheckDynamicGeometry()
{
    const auto Meta = MeshMeta(false);
    FDynamicMeshProxy Dynamic{};
    Dynamic.Mesh = {9, 1};
    Dynamic.GeometryRevision = 4;
    Dynamic.Lod.Min = 1;
    if (!Dynamic.OverrideMaterials.SetMaterial(1, Cloth)) return false;
    std::vector<FResolvedMeshSection> Draws;
    const auto Resolve = [&](FAssetGuid Mesh, decltype(Dynamic.GeometryRevision) Revision, std::uint32_t Level)
    {
        Draws.resize(1);
        return FBridge::ResolveSections(Dynamic, FDynamicMeshView{Mesh, Revision, Meta}, Level, Draws);
    };
    return Resolve(Dynamic.Mesh, Dynamic.GeometryRevision, 1) && Draws.size() == 2
        && Draws[0].Material == Brick && Draws[1].Material == Cloth
        && !Resolve(Building, Dynamic.GeometryRevision, 1) && Draws.empty()
        && !Resolve(Dynamic.Mesh, Dynamic.GeometryRevision - 1, 1) && Draws.empty()
        && !Resolve(Dynamic.Mesh, Dynamic.GeometryRevision, 0) && Draws.empty();
}

bool CheckInstanceOverrides()
{
    const auto Meta = MeshMeta(false);
    std::array<FMeshInstance, 4> Items{};
    // Only records 1 and 2 belong to this batch. Record 3 is present but outside it.
    Items[1].Intent.Set(ERenderParticipation::CastShadow, false);
    Items[2].VisibilityMask = 0; // A hidden instance still has a stable material binding.
    Items[3].Intent.Mask = 0x80000000u;
    if (!Items[1].OverrideMaterials.SetMaterial(1, Cloth)
        || !Items[2].OverrideMaterials.SetMaterial(0, Metal)) return false;
    const auto Check = [&](auto Proxy)
    {
        Proxy.Mesh = Building;
        Proxy.Instances = {{8, 2}, 1, 2, 3};
        if (!Proxy.OverrideMaterials.SetMaterial(1, Glass)) return false;
        const auto& Range = Proxy.Instances;
        const FMeshInstanceStreamView Stream{Range.Stream, Range.Revision, Items};
        std::vector<FResolvedMeshSection> Draws;
        const auto Resolve = [&](const FMeshInstanceStreamView& View, std::uint32_t Local)
        {
            Draws.resize(1);
            return FBridge::ResolveInstanceSections(Proxy, Meta, 1, View, Local, Draws);
        };
        auto InvalidItems = Items;
        const FMeshInstanceStreamView Invalid{Range.Stream, Range.Revision, InvalidItems};
        InvalidItems[1].Intent = {0x40u, 0};
        InvalidItems[2].Intent = {0, 1};
        if (Resolve(Invalid, 0) || !Draws.empty() || Resolve(Invalid, 1) || !Draws.empty()) return false;
        InvalidItems = Items;
        InvalidItems[1].LocalTransform.Rotation = {0, 0, 0, 0};
        if (!InvalidItems[2].OverrideMaterials.SetMaterial(2, Glass)) return false;
        return Resolve(Stream, 0) && Draws.size() == 2 && Draws[0].Material == Brick && Draws[1].Material == Cloth
            && Resolve(Stream, 1) && Draws.size() == 2 && Draws[0].Material == Metal && Draws[1].Material == Glass
            && !Resolve(Invalid, 0) && Draws.empty()
            && !Resolve(Invalid, 1) && Draws.empty()
            && !Resolve(Stream, Range.Count) && Draws.empty()
            && !Resolve({Range.Stream, Range.Revision - 1, Items}, 0) && Draws.empty()
            && !Resolve({Actor, Range.Revision, Items}, 0) && Draws.empty()
            && !Resolve({Range.Stream, Range.Revision, std::span(Items).first(2)}, 0) && Draws.empty();
    };
    return Check(FInstancedStaticMeshProxy{}) && Check(FFoliageProxy{});
}

bool CheckSlotErrors()
{
    auto Meta = MeshMeta(false);
    FStaticMeshProxy Proxy{Building};
    std::vector<FResolvedMeshSection> Draws;
    if (!FBridge::ResolveSections(Proxy, Meta, 0, Draws) || Draws.size() != 3
        || Draws[0].Material != Metal || Draws[1].Material != Brick || Draws[2].Material != Metal) return false;
    if (FBridge::ResolveSections(Proxy, Meta, 2, Draws) || !Draws.empty()
        || FBridge::ResolveSections(Proxy, MeshMeta(true), 0, Draws)) return false;
    // The asset might stream in after overrides were authored. A never-used
    // slot must also be checked before resolving a particular LOD.
    if (!Proxy.OverrideMaterials.SetMaterial(2, Glass) || FBridge::ResolveSections(Proxy, Meta, 0, Draws)
        || !Draws.empty() || !Proxy.OverrideMaterials.ClearMaterial(2)) return false;
    Meta.MaterialSlots[0].DefaultMaterial = {};
    if (FBridge::ResolveSections(Proxy, Meta, 0, Draws) || !Draws.empty()
        || !Proxy.OverrideMaterials.SetMaterial(0, Cloth)
        || !FBridge::ResolveSections(Proxy, Meta, 0, Draws) || Draws.size() != 3
        || Draws[1].Material != Cloth) return false;
    Meta.Lods[0].Submeshes.back().IndexOffset = 1;
    return !FBridge::ResolveSections(Proxy, Meta, 0, Draws) && Draws.empty();
}

class FRenderOnlyApp final : public FEngineBase
{
    int OnRun() override
    {
        if (!CheckSlotErrors()) return 15;
        if (!CheckLodSelection()) return 16;
        if (!CheckMeshLodRanges()) return 17;
        if (!CheckDynamicGeometry()) return 18;
        if (!CheckInstanceOverrides()) return 19;
        const auto A = MakeScene<ESpaceDimType::Space2D>(1);
        const auto B = MakeScene<ESpaceDimType::Space3D>(2);
        const auto Meshes = MakeMeshScene();
        const auto Static = MeshMeta(false);
        const auto Skin = MeshMeta(true);
        if (!Meshes || !IsValidMeshMeta(Static) || !IsValidMeshMeta(Skin)) return 9;
        if (!A || !B || A->Dimension != ESpaceDimType::Space2D || B->Dimension != ESpaceDimType::Space3D) return 8;
        TRenderFrameworkWithPolicy<FOffscreen> Renderer;
        auto* Upload = Renderer.AddFeature<FUpload>();
        if (!Upload || !Renderer.Initialize(WorkerPool(), {.InitialExtent = Extent})) return 1;
        auto& RDG = *Renderer.GetRDG();
        FRHITextureDesc Desc{};
        Desc.Width = Extent.Width;
        Desc.Height = Extent.Height;
        Desc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst | ERHITextureUsage::TransferSrc;
        if (!RDG.CreateOrResizeRenderTarget("Image", Desc)) return 2;
        const auto Render = [&](const FInput& Input)
        {
            return Renderer.RenderFrame(TaskSystem(), {.UserFrameData = &Input});
        };
        TaskSystem().Advance(1);
        const auto Count = 4 * RDG.GetSlotCount();
        if (!Count) return 3;
        for (std::size_t I = 0; I < Count; ++I)
        {
            if (I == 2 && (Render({A, {}, true}) || !Upload->MissingUpload)) return 4;
            const auto Pattern = static_cast<std::byte>(I + 1);
            if (!Render({I % 2 ? A : B, Pattern}) || !Renderer.WaitForSubmissions()
                || Renderer.GetLastCompileStats().ExecutedPassCount != 1) return 5;
            std::vector<std::byte> Pixels;
            std::uint32_t W{}, H{};
            if (!RDG.ReadbackRenderTarget("Image", Upload->Slot, W, H, Pixels)
                || W != Extent.Width || H != Extent.Height || Pixels.size() != Bytes
                || !std::ranges::all_of(Pixels, [=](std::byte V) { return V == (I % 2 ? Pattern : ~Pattern); }))
                return 6;
        }
        // Expected source ids per row are independent of the section resolver.
        constexpr unsigned Expected[2][Extent.Height]{{2, 1, 1, 2, 4, 3, 3, 4}, {1, 1, 2, 2, 3, 3, 4, 4}};
        auto Missing = Skin;
        Missing.MaterialSlots[0].DefaultMaterial = {};
        for (std::size_t I = 0; I < Count; ++I)
        {
            const auto Lod = static_cast<std::uint32_t>(I % 2);
            const float ScreenSize = Lod ? 0.25f : 0.75f;
            const auto Pattern = static_cast<std::byte>(I + 11);
            if (I == 2 && (Render({Meshes, Pattern, false, &Static, &Missing, ScreenSize}) || !Upload->MissingMaterial)) return 10;
            if (I == 3 && (Render({Meshes, Pattern, true, &Static, &Skin, ScreenSize}) || !Upload->MissingUpload)) return 11;
            if (!Render({Meshes, Pattern, false, &Static, &Skin, ScreenSize}) || !Renderer.WaitForSubmissions()
                || Renderer.GetLastCompileStats().ExecutedPassCount != 1) return 12;
            std::vector<std::byte> Pixels;
            std::uint32_t W{}, H{};
            if (!RDG.ReadbackRenderTarget("Image", Upload->Slot, W, H, Pixels)
                || W != Extent.Width || H != Extent.Height || Pixels.size() != Bytes) return 13;
            for (std::size_t J = 0; J < Bytes; ++J)
            {
                if (Pixels[J] != (static_cast<std::byte>(Expected[Lod][J / (Extent.Width * 4)]) ^ Pattern)) return 14;
            }
        }
        if (Renderer.GetRHI()->GetCounters().ValidationErrors) return 7;
        std::printf("Scene bridge: %zu sprite and %zu mesh GPU readbacks, three aborted graphs\n", Count, Count);
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FRenderOnlyApp)
