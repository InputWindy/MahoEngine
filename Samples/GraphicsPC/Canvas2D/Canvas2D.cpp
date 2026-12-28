// Copyright (c) 2026 Maho Engine contributors.
#include "Canvas2D.h"

namespace Maho::PCCanvas
{
void FTraits::OnBeforeRecordInline(const FRenderFrameContext& Ctx)
{
    if (!Ctx.UserFrameData || !Ctx.Blackboard) return Ctx.RequestAbort();
    Ctx.Blackboard->Emplace<FFrame>(*static_cast<const FFrame*>(Ctx.UserFrameData));
}

bool FCanvasTraits::Bind(const FRenderFrameContext& Ctx, const FFrame& Request,
                         FRDGRenderTargetBinding& Target, FOutput& Out)
{
    if (Request.Space == ECanvasSpace::SceneLinear)
        return Sprite::TCanvasTraits<FSceneColor>::Bind(Ctx,
            {Request.Sprites, Request.Clear, Request.VisibilityMask, Request.bCapture}, Target, Out.SceneColor);
    if (Request.Space == ECanvasSpace::DisplayLinear)
        return Sprite::TCanvasTraits<FDisplayColor>::Bind(Ctx,
            {Request.Sprites, Request.Clear, Request.VisibilityMask, Request.bCapture}, Target, Out.DisplayColor);
    return false;
}

void FCanvasTraits::Publish(const FRenderFrameContext& Ctx, const FOutput& Out)
{
    Ctx.Blackboard->Emplace<FRenderViews>().Main = Out;
}
} // namespace Maho::PCCanvas
