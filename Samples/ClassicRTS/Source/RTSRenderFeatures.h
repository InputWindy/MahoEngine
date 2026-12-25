// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief ClassicRTS pluggable `IRenderFeature` suite running on `FRTSRenderFramework`.
///
/// Demonstrates stage-free, blackboard-driven Graphics composition symmetric to `RTSGameplayFeatures.h`:
///   - `FRTSIsometricSceneFeature` (Order 100): creates/resizes `"SceneColor"`, publishes it into
///     `FRenderBlackboard`, compiles a lightweight colored-2D shader, and renders isometric terrain
///     diamonds, fog-of-war darkening, faction-tinted buildings/units/turrets, weapon tracers,
///     selection rings, health bars, and drag-selection marquee.
///   - `UIRenderFeature` (Order 900, engine plugin): automatically reads `"SceneColor"` from
///     `FRenderBlackboard` and composites the ClassicRTS sidebar HUD + MSDF text on top.
///   - `FRTSPresentFeature` (Order 1000): hands `"SceneColor"` to `IRDGBuilder::SetPresentSource`
///     when running with a presentation window (or leaves it off-screen for headless readback/CI).
#pragma once

#include "RTSTypes.h"

#include <RenderFramework/IRenderFeature.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ClassicRTS
{

namespace RenderDetail
{

constexpr std::string_view KCanvasVertGlsl = R"(#version 450
layout(location = 0) in vec2 inPos;
layout(location = 1) in vec4 inColor;

layout(push_constant) uniform PC {
    vec2 ViewportSize;
    vec2 Pad;
} pc;

layout(location = 0) out vec4 vColor;

void main()
{
    vec2 ndc = (inPos / max(pc.ViewportSize, vec2(1.0))) * 2.0 - 1.0;
    gl_Position = vec4(ndc.x, ndc.y, 0.0, 1.0);
    vColor = inColor;
}
)";

constexpr std::string_view KCanvasFragGlsl = R"(#version 450
layout(location = 0) in vec4 vColor;
layout(location = 0) out vec4 outColor;

void main()
{
    outColor = vColor;
}
)";

struct FColor2DVertex
{
    float Pos[2];
    float Color[4];
};
static_assert(sizeof(FColor2DVertex) == 24 && std::is_trivially_copyable_v<FColor2DVertex>);

struct FCanvasPushConstants
{
    float ViewportW = 1280.0f;
    float ViewportH = 720.0f;
    float Pad0      = 0.0f;
    float Pad1      = 0.0f;
};
static_assert(sizeof(FCanvasPushConstants) == 16);

struct FColor4
{
    float R = 1.0f;
    float G = 1.0f;
    float B = 1.0f;
    float A = 1.0f;
};

[[nodiscard]] inline FColor4 ScaleColor(FColor4 C, float Factor) noexcept
{
    return FColor4{ C.R * Factor, C.G * Factor, C.B * Factor, C.A };
}

class FCanvas2DBatch
{
public:
    static constexpr std::size_t KMaxVertices = 32768u;
    static constexpr std::size_t KMaxIndices  = 65536u;

    void Clear() noexcept
    {
        Vertices.clear();
        Indices.clear();
    }

    void AddQuad(float X0, float Y0, float X1, float Y1,
        float X2, float Y2, float X3, float Y3, FColor4 C)
    {
        if (Vertices.size() + 4u > KMaxVertices || Indices.size() + 6u > KMaxIndices) { return; }
        const std::uint32_t Base = static_cast<std::uint32_t>(Vertices.size());
        Vertices.push_back(FColor2DVertex{ { X0, Y0 }, { C.R, C.G, C.B, C.A } });
        Vertices.push_back(FColor2DVertex{ { X1, Y1 }, { C.R, C.G, C.B, C.A } });
        Vertices.push_back(FColor2DVertex{ { X2, Y2 }, { C.R, C.G, C.B, C.A } });
        Vertices.push_back(FColor2DVertex{ { X3, Y3 }, { C.R, C.G, C.B, C.A } });

        Indices.push_back(Base + 0u);
        Indices.push_back(Base + 1u);
        Indices.push_back(Base + 2u);
        Indices.push_back(Base + 0u);
        Indices.push_back(Base + 2u);
        Indices.push_back(Base + 3u);
    }

    void AddRect(float X, float Y, float W, float H, FColor4 C)
    {
        AddQuad(X, Y, X + W, Y, X + W, Y + H, X, Y + H, C);
    }

    void AddRectOutline(float X, float Y, float W, float H, float T, FColor4 C)
    {
        AddRect(X, Y, W, T, C);
        AddRect(X, Y + H - T, W, T, C);
        AddRect(X, Y, T, H, C);
        AddRect(X + W - T, Y, T, H, C);
    }

    void AddDiamond(float Cx, float Cy, float HalfW, float HalfH, FColor4 C)
    {
        AddQuad(Cx, Cy - HalfH, Cx + HalfW, Cy, Cx, Cy + HalfH, Cx - HalfW, Cy, C);
    }

    void AddLine(float X0, float Y0, float X1, float Y1, float Thickness, FColor4 C)
    {
        const float Dx  = X1 - X0;
        const float Dy  = Y1 - Y0;
        const float Len = std::sqrt(Dx * Dx + Dy * Dy);
        if (Len < 1e-3f) { return; }
        const float Nx = (-Dy / Len) * (Thickness * 0.5f);
        const float Ny = ( Dx / Len) * (Thickness * 0.5f);
        AddQuad(X0 + Nx, Y0 + Ny, X1 + Nx, Y1 + Ny, X1 - Nx, Y1 - Ny, X0 - Nx, Y0 - Ny, C);
    }

    std::vector<FColor2DVertex> Vertices;
    std::vector<std::uint32_t>  Indices;
};

} // namespace RenderDetail

// ── Render Feature 1: Isometric Terrain, Fog, Units, Projectiles & Overlays ──────────────────────

class FRTSIsometricSceneFeature final : public Maho::IRenderFeature
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.IsometricScene"; }
    [[nodiscard]] std::int32_t     GetOrder() const noexcept override { return 100; }
    [[nodiscard]] bool             IsRequired() const noexcept override { return true; }

    bool OnAttach(const Maho::FRenderContext& Ctx) override
    {
        if (Ctx.RHI == nullptr || Ctx.RDG == nullptr || Ctx.ShaderCompiler == nullptr || Ctx.Caps == nullptr)
        {
            return false;
        }

        std::string Err;
        std::vector<std::uint32_t> VertSpv;
        std::vector<std::uint32_t> FragSpv;
        if (!Ctx.ShaderCompiler->CompileGlslStageToSpirvWithDiagnostics(
                RenderDetail::KCanvasVertGlsl, Maho::EShaderStageType::Vertex, "RTSCanvas", VertSpv, Err)
            || !Ctx.ShaderCompiler->CompileGlslStageToSpirvWithDiagnostics(
                RenderDetail::KCanvasFragGlsl, Maho::EShaderStageType::Fragment, "RTSCanvas", FragSpv, Err))
        {
            return false;
        }

        const std::array<Maho::FRHIVertexBinding, 1> Bindings = {
            Maho::FRHIVertexBinding{ 0u, sizeof(RenderDetail::FColor2DVertex), false }
        };
        const std::array<Maho::FRHIVertexAttribute, 2> Attrs = {
            Maho::FRHIVertexAttribute{ 0u, 0u, Maho::ERHIVertexFormat::Float2,
                static_cast<std::uint32_t>(offsetof(RenderDetail::FColor2DVertex, Pos)) },
            Maho::FRHIVertexAttribute{ 1u, 0u, Maho::ERHIVertexFormat::Float4,
                static_cast<std::uint32_t>(offsetof(RenderDetail::FColor2DVertex, Color)) },
        };

        Maho::FRHIGraphicsPipelineDesc PsoDesc{};
        PsoDesc.VertexSpirv       = VertSpv;
        PsoDesc.FragmentSpirv     = FragSpv;
        PsoDesc.VertexBindings    = Bindings;
        PsoDesc.VertexAttributes  = Attrs;
        PsoDesc.ColorFormat       = Ctx.Caps->ColorFormat;
        PsoDesc.DepthFormat       = Maho::ERHIFormat::Unknown;
        PsoDesc.PushConstantBytes = sizeof(RenderDetail::FCanvasPushConstants);
        PsoDesc.BlendMode         = Maho::ERHIBlendModeType::AlphaBlend;
        PsoDesc.bAlphaBlend       = true;
        PsoDesc.bDepthTest        = false;
        PsoDesc.bDepthWrite       = false;
        PsoDesc.CullMode          = Maho::ERHICullMode::None;
        PsoDesc.DebugName         = "RTSCanvas2DPSO";
        Pipeline = Ctx.RDG->GetOrCreateGraphicsPipeline(PsoDesc);
        if (!Pipeline.IsValid()) { return false; }

        if (!CreateOrResizeSceneTarget(Ctx, Ctx.CurrentExtent)) { return false; }

        const std::size_t SlotCount = (std::max)(std::size_t{ 1 }, Ctx.RDG->GetFramesInFlight());
        SlotBuffers.resize(SlotCount);
        for (std::size_t S = 0; S < SlotCount; ++S)
        {
            Maho::FRHIBufferDesc VbDesc{};
            VbDesc.SizeBytes = RenderDetail::FCanvas2DBatch::KMaxVertices * sizeof(RenderDetail::FColor2DVertex);
            VbDesc.Usage     = Maho::ERHIBufferUsage::Vertex | Maho::ERHIBufferUsage::TransferDst;
            VbDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
            VbDesc.DebugName = "RTSCanvasVB";

            Maho::FRHIBufferDesc IbDesc{};
            IbDesc.SizeBytes = RenderDetail::FCanvas2DBatch::KMaxIndices * sizeof(std::uint32_t);
            IbDesc.Usage     = Maho::ERHIBufferUsage::Index | Maho::ERHIBufferUsage::TransferDst;
            IbDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
            IbDesc.DebugName = "RTSCanvasIB";

            SlotBuffers[S].VB = Ctx.RHI->CreateBuffer(VbDesc);
            SlotBuffers[S].IB = Ctx.RHI->CreateBuffer(IbDesc);
            if (!SlotBuffers[S].VB.IsValid() || !SlotBuffers[S].IB.IsValid())
            {
                OnDetach(Ctx);
                return false;
            }
        }
        return true;
    }

    void OnResize(const Maho::FRenderContext& Ctx, Maho::FRHIExtent2D NewExtent) override
    {
        (void)CreateOrResizeSceneTarget(Ctx, NewExtent);
    }

    void OnRecord(const Maho::FRenderFrameContext& Ctx) override
    {
        if (Ctx.Builder == nullptr || Ctx.RHI == nullptr || !Pipeline.IsValid() || SlotBuffers.empty())
        {
            return;
        }

        const Maho::FRDGTextureHandle SceneColor = Ctx.Builder->ImportRenderTarget("SceneColor");
        if (!SceneColor.IsValid()) { return; }

        if (Ctx.Blackboard != nullptr)
        {
            Ctx.Blackboard->SetTexture("SceneColor", SceneColor);
        }

        const Maho::FRHIExtent2D Ext = Ctx.Builder->GetTextureExtent(SceneColor);
        const auto* Packet = static_cast<const FRTSRenderPacket*>(Ctx.UserFrameData);

        Batch.Clear();
        if (Packet != nullptr)
        {
            BuildSceneGeometry(*Packet);
        }

        const std::size_t Slot = Ctx.Slot % SlotBuffers.size();
        const Maho::FRHIBufferHandle VB = SlotBuffers[Slot].VB;
        const Maho::FRHIBufferHandle IB = SlotBuffers[Slot].IB;
        const std::uint32_t IndexCount  = static_cast<std::uint32_t>(Batch.Indices.size());

        if (IndexCount > 0u)
        {
            (void)Ctx.RHI->UploadBuffer(VB, std::as_bytes(std::span<const RenderDetail::FColor2DVertex>(Batch.Vertices)));
            (void)Ctx.RHI->UploadBuffer(IB, std::as_bytes(std::span<const std::uint32_t>(Batch.Indices)));
        }

        const Maho::FRHIPipelineHandle PassPso = Pipeline;
        (void)Ctx.Builder->AddPass("RTS.IsometricScene",
            [SceneColor, Ext, PassPso, VB, IB, IndexCount](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
            {
                (void)Pass.WriteTexture(SceneColor, Maho::ERHITextureState::ColorAttachment);
                return [SceneColor, Ext, PassPso, VB, IB, IndexCount](const Maho::FRDGPassContext& PassCtx)
                {
                    Maho::FRHIRenderingColorAttachment Att{};
                    Att.Texture    = PassCtx.GetRHITexture(SceneColor);
                    Att.LoadOp     = Maho::ERHILoadOp::Clear;
                    Att.StoreOp    = Maho::ERHIStoreOp::Store;
                    Att.ClearValue = { 0.05f, 0.07f, 0.09f, 1.0f };

                    Maho::FRHIRenderingInfo Info{};
                    Info.RenderArea       = Ext;
                    Info.ColorAttachments = std::span(&Att, 1);

                    PassCtx.CommandList.BeginRendering(Info);
                    PassCtx.CommandList.SetViewport(0.0f, 0.0f, float(Ext.Width), float(Ext.Height));
                    PassCtx.CommandList.SetScissor(0, 0, Ext.Width, Ext.Height);

                    if (IndexCount > 0u)
                    {
                        PassCtx.CommandList.BindPipeline(PassPso);
                        PassCtx.CommandList.BindVertexBuffer(0u, VB, 0u);
                        PassCtx.CommandList.BindIndexBuffer(IB, 0u, true);
                        RenderDetail::FCanvasPushConstants Pc{ float(Ext.Width), float(Ext.Height), 0.0f, 0.0f };
                        PassCtx.CommandList.PushConstants(PassPso, 0u, sizeof(Pc), &Pc);
                        PassCtx.CommandList.DrawIndexed(IndexCount);
                    }

                    PassCtx.CommandList.EndRendering();
                };
            });
    }

    void OnDetach(const Maho::FRenderContext& Ctx) noexcept override
    {
        if (Ctx.RHI != nullptr && Ctx.RHI->IsInitialized())
        {
            for (const FSlotPair& P : SlotBuffers)
            {
                if (P.VB.IsValid()) { Ctx.RHI->DestroyBuffer(P.VB); }
                if (P.IB.IsValid()) { Ctx.RHI->DestroyBuffer(P.IB); }
            }
        }
        SlotBuffers.clear();
        if (Ctx.RDG != nullptr && Ctx.RDG->IsInitialized())
        {
            (void)Ctx.RDG->DestroyRenderTarget("SceneColor");
        }
        Pipeline = {};
    }

    [[nodiscard]] std::uint32_t GetLastIndexCount() const noexcept
    {
        return static_cast<std::uint32_t>(Batch.Indices.size());
    }

private:
    struct FSlotPair
    {
        Maho::FRHIBufferHandle VB{};
        Maho::FRHIBufferHandle IB{};
    };

    bool CreateOrResizeSceneTarget(const Maho::FRenderContext& Ctx, Maho::FRHIExtent2D Extent)
    {
        if (Ctx.RDG == nullptr || Ctx.Caps == nullptr || Extent.Width == 0u || Extent.Height == 0u)
        {
            return false;
        }
        Maho::FRHITextureDesc Desc{};
        Desc.Width     = Extent.Width;
        Desc.Height    = Extent.Height;
        Desc.Format    = Ctx.Caps->ColorFormat;
        Desc.Usage     = Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::TransferSrc;
        Desc.DebugName = "SceneColor";
        return Ctx.RDG->CreateOrResizeRenderTarget("SceneColor", Desc);
    }

    void BuildSceneGeometry(const FRTSRenderPacket& Packet)
    {
        const FRTSCameraState& Cam = Packet.Camera;
        const float HalfW = KTileHalfWidth * Cam.Zoom;
        const float HalfH = KTileHalfHeight * Cam.Zoom;

        // 1. Isometric terrain grid + fog of war shading.
        for (std::uint32_t Y = 0; Y < Packet.MapRows; ++Y)
        {
            for (std::uint32_t X = 0; X < Packet.MapCols; ++X)
            {
                const std::size_t Idx = static_cast<std::size_t>(Y) * Packet.MapCols + X;
                if (Idx >= Packet.Tiles.size()) { continue; }
                const std::uint8_t Fog = (Idx < Packet.FogMask.size()) ? Packet.FogMask[Idx] : 2u;
                if (Fog == 0u) { continue; } // Unexplored shroud stays black

                const FScreenPoint Center = Cam.GridToScreen(float(X) + 0.5f, float(Y) + 0.5f);
                if (Center.X + HalfW < 0.0f || Center.X - HalfW > Cam.PlayAreaWidth()
                    || Center.Y + HalfH < 0.0f || Center.Y - HalfH > Cam.ViewportH)
                {
                    continue;
                }

                RenderDetail::FColor4 Col{};
                const bool bChecker = ((X + Y) & 1u) != 0u;
                switch (Packet.Tiles[Idx])
                {
                case ERTSTileTerrain::Grass:
                    Col = bChecker ? RenderDetail::FColor4{ 0.17f, 0.31f, 0.15f, 1.0f }
                                   : RenderDetail::FColor4{ 0.19f, 0.34f, 0.17f, 1.0f };
                    break;
                case ERTSTileTerrain::Ore:
                    Col = bChecker ? RenderDetail::FColor4{ 0.68f, 0.56f, 0.16f, 1.0f }
                                   : RenderDetail::FColor4{ 0.76f, 0.63f, 0.20f, 1.0f };
                    break;
                case ERTSTileTerrain::Water:
                    Col = bChecker ? RenderDetail::FColor4{ 0.08f, 0.22f, 0.42f, 1.0f }
                                   : RenderDetail::FColor4{ 0.10f, 0.25f, 0.47f, 1.0f };
                    break;
                case ERTSTileTerrain::Road:
                    Col = bChecker ? RenderDetail::FColor4{ 0.34f, 0.33f, 0.30f, 1.0f }
                                   : RenderDetail::FColor4{ 0.38f, 0.37f, 0.34f, 1.0f };
                    break;
                }

                if (Fog == 1u)
                {
                    Col = RenderDetail::ScaleColor(Col, 0.48f); // Explored fog darkening
                }

                Batch.AddDiamond(Center.X, Center.Y, HalfW - 0.5f, HalfH - 0.5f, Col);
            }
        }

        // 2. Depth-sorted buildings and units with faction remap colors, turrets, selection rings, HP bars.
        for (const FRTSRenderEntityInstance& E : Packet.Entities)
        {
            const FScreenPoint Sp = Cam.GridToScreen(E.GridX, E.GridY);
            if (Sp.X < -64.0f || Sp.X > Cam.PlayAreaWidth() + 64.0f
                || Sp.Y < -64.0f || Sp.Y > Cam.ViewportH + 64.0f)
            {
                continue;
            }

            // Classic Allied Blue vs Soviet Red faction remap color
            const RenderDetail::FColor4 FactionColor = (E.FactionId == 0u)
                ? RenderDetail::FColor4{ 0.22f, 0.54f, 0.95f, 1.0f }
                : RenderDetail::FColor4{ 0.88f, 0.22f, 0.22f, 1.0f };

            if (E.bBuilding)
            {
                const float Bw = HalfW * 1.45f;
                const float Bh = HalfH * 1.45f;
                // Ground shadow
                Batch.AddDiamond(Sp.X + 4.0f, Sp.Y + 4.0f, Bw, Bh, { 0.0f, 0.0f, 0.0f, 0.35f });
                // Isometric extruded block
                const float WallH = (E.Kind == ERTSUnitKind::ConstructionYard) ? 26.0f * Cam.Zoom
                                  : (E.Kind == ERTSUnitKind::WarFactory)       ? 22.0f * Cam.Zoom
                                                                               : 18.0f * Cam.Zoom;
                const RenderDetail::FColor4 BaseCol{ 0.42f, 0.45f, 0.48f, 1.0f };
                // Left wall
                Batch.AddQuad(Sp.X - Bw, Sp.Y, Sp.X, Sp.Y + Bh,
                    Sp.X, Sp.Y + Bh - WallH, Sp.X - Bw, Sp.Y - WallH,
                    RenderDetail::ScaleColor(BaseCol, 0.72f));
                // Right wall
                Batch.AddQuad(Sp.X, Sp.Y + Bh, Sp.X + Bw, Sp.Y,
                    Sp.X + Bw, Sp.Y - WallH, Sp.X, Sp.Y + Bh - WallH,
                    RenderDetail::ScaleColor(BaseCol, 0.58f));
                // Roof + faction stripe
                Batch.AddDiamond(Sp.X, Sp.Y - WallH, Bw, Bh, BaseCol);
                Batch.AddDiamond(Sp.X, Sp.Y - WallH, Bw * 0.52f, Bh * 0.52f, FactionColor);
            }
            else
            {
                const float Size = (E.Kind == ERTSUnitKind::Infantry)  ? 7.5f * Cam.Zoom
                                 : (E.Kind == ERTSUnitKind::Harvester) ? 14.0f * Cam.Zoom
                                                                       : 12.0f * Cam.Zoom;
                // Selection diamond under feet
                if (E.bSelected)
                {
                    Batch.AddDiamond(Sp.X, Sp.Y + 2.0f, Size * 1.45f, Size * 0.85f,
                        { 0.15f, 0.95f, 0.35f, 0.55f });
                }
                // Chassis
                const RenderDetail::FColor4 HullCol = (E.Kind == ERTSUnitKind::Harvester)
                    ? RenderDetail::FColor4{ 0.82f, 0.68f, 0.24f, 1.0f }
                    : FactionColor;
                Batch.AddRect(Sp.X - Size, Sp.Y - Size * 0.7f, Size * 2.0f, Size * 1.4f, HullCol);

                // Turret barrel along independent turret facing direction
                if (E.bHasTurret || E.Kind == ERTSUnitKind::LightTank || E.Kind == ERTSUnitKind::RocketBuggy)
                {
                    const float TurretYaw = E.bHasTurret ? E.TurretFacing : E.Facing;
                    const float EndX = Sp.X + std::cos(TurretYaw) * Size * 1.45f;
                    const float EndY = Sp.Y + std::sin(TurretYaw) * Size * 0.85f;
                    Batch.AddLine(Sp.X, Sp.Y - 2.0f, EndX, EndY - 2.0f, 3.0f * Cam.Zoom,
                        { 0.92f, 0.94f, 0.98f, 1.0f });
                }
                // Veterancy rank chevrons (1 = silver Veteran, 2 = gold Elite)
                if (E.VetRank > 0u)
                {
                    const RenderDetail::FColor4 StarCol = (E.VetRank >= 2u)
                        ? RenderDetail::FColor4{ 1.0f, 0.86f, 0.18f, 1.0f }
                        : RenderDetail::FColor4{ 0.85f, 0.90f, 0.96f, 1.0f };
                    Batch.AddDiamond(Sp.X + Size * 0.9f, Sp.Y - Size * 0.9f, 3.5f * Cam.Zoom, 3.5f * Cam.Zoom, StarCol);
                }
            }

            // Health bar when selected or damaged
            if (E.bSelected || E.HpRatio < 0.99f)
            {
                const float BarW = (E.bBuilding ? 44.0f : 24.0f) * Cam.Zoom;
                const float BarH = 4.0f;
                const float BarX = Sp.X - BarW * 0.5f;
                const float BarY = Sp.Y - (E.bBuilding ? 36.0f : 18.0f) * Cam.Zoom;
                Batch.AddRect(BarX - 1.0f, BarY - 1.0f, BarW + 2.0f, BarH + 2.0f, { 0.0f, 0.0f, 0.0f, 0.85f });
                const RenderDetail::FColor4 HpCol = (E.HpRatio > 0.5f)
                    ? RenderDetail::FColor4{ 0.18f, 0.88f, 0.30f, 1.0f }
                    : (E.HpRatio > 0.25f)
                        ? RenderDetail::FColor4{ 0.95f, 0.78f, 0.18f, 1.0f }
                        : RenderDetail::FColor4{ 0.92f, 0.22f, 0.20f, 1.0f };
                Batch.AddRect(BarX, BarY, BarW * E.HpRatio, BarH, HpCol);
            }
        }

        // 3. Weapon tracers.
        for (const FRTSProjectileTrace& Tr : Packet.Traces)
        {
            const FScreenPoint A = Cam.GridToScreen(Tr.FromGridX, Tr.FromGridY);
            const FScreenPoint B = Cam.GridToScreen(Tr.ToGridX, Tr.ToGridY);
            const RenderDetail::FColor4 Col = (Tr.FactionId == 0u)
                ? RenderDetail::FColor4{ 0.45f, 0.85f, 1.0f, Tr.LifeRatio }
                : RenderDetail::FColor4{ 1.0f, 0.58f, 0.22f, Tr.LifeRatio };
            Batch.AddLine(A.X, A.Y, B.X, B.Y, 2.5f, Col);
        }

        // 4. Live drag box selection rectangle.
        if (Packet.BoxSelect.bActive)
        {
            const float MinX = (std::min)(Packet.BoxSelect.StartX, Packet.BoxSelect.EndX);
            const float MinY = (std::min)(Packet.BoxSelect.StartY, Packet.BoxSelect.EndY);
            const float MaxX = (std::max)(Packet.BoxSelect.StartX, Packet.BoxSelect.EndX);
            const float MaxY = (std::max)(Packet.BoxSelect.StartY, Packet.BoxSelect.EndY);
            Batch.AddRect(MinX, MinY, MaxX - MinX, MaxY - MinY, { 0.20f, 0.90f, 0.35f, 0.14f });
            Batch.AddRectOutline(MinX, MinY, MaxX - MinX, MaxY - MinY, 1.5f, { 0.30f, 1.0f, 0.45f, 0.95f });
        }
    }

    Maho::FRHIPipelineHandle      Pipeline{};
    std::vector<FSlotPair>        SlotBuffers;
    RenderDetail::FCanvas2DBatch  Batch;
};

// ── Render Feature 2: Swapchain Presentation Handoff ─────────────────────────────────────────────

class FRTSPresentFeature final : public Maho::IRenderFeature
{
public:
    [[nodiscard]] std::string_view GetName() const noexcept override { return "RTS.Present"; }
    [[nodiscard]] std::int32_t     GetOrder() const noexcept override { return 1000; }

    void OnRecord(const Maho::FRenderFrameContext& Ctx) override
    {
        if (Ctx.Builder == nullptr || Ctx.Blackboard == nullptr || Ctx.RHI == nullptr) { return; }
        if (!Ctx.RHI->HasPresentationSurface()) { return; }

        const Maho::FRDGTextureHandle SceneColor = Ctx.Blackboard->FindTexture("SceneColor");
        if (SceneColor.IsValid())
        {
            (void)Ctx.Builder->SetPresentSource(SceneColor);
        }
    }
};

} // namespace ClassicRTS
