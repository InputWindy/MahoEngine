// Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Command-list recording and the `PerSlot x PerWorker` pool manager.

#include "VulkanCommandList.h"

#include "VulkanContext.h"

#include <Core/Diagnostics/Fatal.h>
#include <Log/ILog.h>

#include <algorithm>
#include <array>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Maho::RHI
{

namespace
{

/// @brief `(slot, worker, local)` is bit-packed into the 32-bit handle index: 8 / 12 / 12 bits.
constexpr std::uint32_t KSlotShift   = 24;
constexpr std::uint32_t KWorkerShift = 12;
constexpr std::uint32_t KLocalMask   = 0xFFFu;

/// @brief Slot byte that marks a standalone ASYNC-COMPUTE handle (`Resolve` and `ResolveAsync` are disjoint).
///        Per-slot async handles use `KAsyncPerSlotBase + Slot` (`0x80..0x8F`), also disjoint from frame slots `0..15`.
constexpr std::uint32_t KAsyncSlotSentinel = 0xFFu;
constexpr std::uint32_t KAsyncPerSlotBase  = 0x80u;

constexpr std::uint32_t KDescriptorSetsPerPool      = 256;
constexpr std::uint32_t KUniformDescriptorsPerPool  = 1024;
constexpr std::uint32_t KSampledDescriptorsPerPool  = 1024;
constexpr std::uint32_t KStorageDescriptorsPerPool  = 1024;

} // namespace

FVulkanCommandList::FVulkanCommandList(FVulkanContext& InContext, FVulkanResourceManager& InResources,
	FWorkerCommandBucket& InBucket,
	VkCommandBuffer InCommandBuffer, FRHICommandListHandle InHandle, bool bInComputeOnlyQueue,
	std::atomic<bool>* InFailedStandalone)
	: Context(InContext)
	, Resources(InResources)
	, Bucket(InBucket)
	, CommandBuffer(InCommandBuffer)
	, Handle(InHandle)
	, FailedStandalone(InFailedStandalone)
	, bComputeOnlyQueue(bInComputeOnlyQueue)
{
}

bool FVulkanCommandList::ResolveTexture(FRHITextureHandle Texture, FVulkanTexture& Out) const
{
	if (!Resources.GetTexture(Texture, Out))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "recording referenced a stale texture handle ({}/{})",
			Texture.Index, Texture.Generation);
		return false;
	}
	return true;
}

void FVulkanCommandList::Begin()
{
	if (CommandBuffer == VK_NULL_HANDLE || bRecording || bEnded
		|| RecordingError != ERHIRecordingError::None)
	{
		return Fail(ERHIRecordingError::InvalidState);
	}

	VkCommandBufferBeginInfo BeginInfo{};
	BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

	// A per-slot pool reset is what normally puts a recycled buffer back into the initial state, and it
	// always runs after that slot's fence was waited. The ASYNC list (Wave 2C / W2C.3) is handed out from
	// a pool that is still live, so it is reset explicitly here: `vkResetCommandBuffer` on an already-
	// initial buffer is a no-op by specification, which makes `Begin()` legal in every reachable state
	// instead of relying on "somebody else reset the pool first".
	if (vkResetCommandBuffer(CommandBuffer, 0) != VK_SUCCESS) return Fail(ERHIRecordingError::BackendFailure);

	if (vkBeginCommandBuffer(CommandBuffer, &BeginInfo) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "vkBeginCommandBuffer failed");
		return Fail(ERHIRecordingError::BackendFailure);
	}

	bRecording        = true;
	bRendering        = false;
	bHasBoundPipeline = false;
	BoundPipeline     = FVulkanPipeline{};
	BoundBindPoint    = VK_PIPELINE_BIND_POINT_GRAPHICS;
	ResetPendingBindings();
}

void FVulkanCommandList::ResetPendingBindings() noexcept
{
	bDescriptorsDirty = false;
	for (FPendingUniform& Pending : PendingUniforms)
	{
		Pending = FPendingUniform{};
	}
	for (FPendingSampledTexture& Pending : PendingSampledTextures)
	{
		Pending = FPendingSampledTexture{};
	}
	for (FPendingStorageBuffer& Pending : PendingStorageBuffers)
	{
		Pending = FPendingStorageBuffer{};
	}
	for (FPendingStorageImage& Pending : PendingStorageImages)
	{
		Pending = FPendingStorageImage{};
	}
}

void FVulkanCommandList::End()
{
	if (!bRecording)
	{
		Fail(ERHIRecordingError::InvalidState);
		FinalizeFailure();
		return;
	}

	if (RecordingError != ERHIRecordingError::None)
	{
		bRecording = false;
		FinalizeFailure();
		return;
	}
	if (bRendering)
	{
		EndRendering();
	}
	if (vkEndCommandBuffer(CommandBuffer) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "vkEndCommandBuffer failed");
		Fail(ERHIRecordingError::BackendFailure);
	}
	bEnded = RecordingError == ERHIRecordingError::None;
	bRecording = false;
	if (!bEnded) { FinalizeFailure(); }
}

void FVulkanCommandList::TransitionTexture(FRHITextureHandle Texture, ERHITextureState OldState,
	ERHITextureState NewState)
{
	if (!CanRecord())
	{
		return;
	}

	FVulkanTexture Resolved;
	if (!ResolveTexture(Texture, Resolved))
	{
		return Fail();
	}

	if (bRendering || OldState > ERHITextureState::StorageWrite || NewState > ERHITextureState::StorageWrite
		|| NewState == ERHITextureState::Undefined) return Fail();
	RecordImageBarrier(CommandBuffer, Resolved.Image, Resolved.Aspect, OldState, NewState,
		0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS, bComputeOnlyQueue,
		&Context.DynamicFunctions(), Resolved.bExternalSwapchain && OldState == ERHITextureState::Undefined
			? VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT : 0);
}

void FVulkanCommandList::BeginRendering(const FRHIRenderingInfo& Info)
{
	if (!CanRecord() || bRendering || bComputeOnlyQueue)
	{
		return Fail(ERHIRecordingError::InvalidState);
	}

	std::uint32_t                                              ColorCount = 0;
	std::array<VkRenderingAttachmentInfo, KMaxColorAttachments> ColorAttachments{};
	std::array<VkFormat, KMaxColorAttachments>                 ColorFormats{};
	std::array<VkImageView, KMaxColorAttachments>              ColorViews{};
	std::array<VkImageView, KMaxColorAttachments>              ResolveViews{};
	VkSampleCountFlagBits                                      PassSamples = VK_SAMPLE_COUNT_1_BIT;
	bool                                                       bSamplesSet = false;

	if (!Info.RenderArea.Width || !Info.RenderArea.Height) return Fail();
	const auto FitsAttachment = [&Info](const FVulkanTexture& Texture, std::uint32_t Level,
		ERHITextureUsage Usage)
	{
		return Level < Texture.MipLevels && HasFlag(Texture.Usage, Usage)
			&& Info.RenderArea.Width <= (std::max)(1u, Texture.Width >> Level)
			&& Info.RenderArea.Height <= (std::max)(1u, Texture.Height >> Level);
	};

	for (const FRHIRenderingColorAttachment& Attachment : Info.ColorAttachments)
	{
		if (ColorCount >= KMaxColorAttachments || ColorCount >= Context.Capabilities().MaxColorAttachments)
		{
			MAHO_LOG_ERROR("RHI.CommandList", "BeginRendering exceeds {} color attachments",
				KMaxColorAttachments);
			return Fail();
		}

		FVulkanTexture Resolved;
		if (!ResolveTexture(Attachment.Texture, Resolved))
		{
			return Fail();
		}

		const VkImageView AttachView = Resolved.GetAttachmentView(Attachment.MipLevel, Attachment.ArrayLayer);
		if (!FitsAttachment(Resolved, Attachment.MipLevel, ERHITextureUsage::ColorAttachment)
			|| Attachment.LoadOp > ERHILoadOp::DontCare || Attachment.StoreOp > ERHIStoreOp::DontCare)
			return Fail();
		if (AttachView == VK_NULL_HANDLE)
		{
			MAHO_LOG_ERROR("RHI.CommandList",
				"BeginRendering color attachment invalid subresource (mip={}, layer={})",
				Attachment.MipLevel, Attachment.ArrayLayer);
			return Fail();
		}

		if (bSamplesSet && PassSamples != ToVkSampleCount(Resolved.SampleCount)) return Fail();
		if (!bSamplesSet)
		{
			PassSamples = ToVkSampleCount(Resolved.SampleCount);
			bSamplesSet = true;
		}
		ColorFormats[ColorCount] = Resolved.VkFormat;
		ColorViews[ColorCount]   = AttachView;

		VkRenderingAttachmentInfo& Out = ColorAttachments[ColorCount];
		Out.sType         = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
		Out.imageView     = AttachView;
		Out.imageLayout   = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		Out.loadOp        = ToVkLoadOp(Attachment.LoadOp);
		Out.storeOp       = ToVkStoreOp(Attachment.StoreOp);
		if (Attachment.ResolveTexture.IsValid())
		{
			FVulkanTexture ResolveResolved;
			if (!ResolveTexture(Attachment.ResolveTexture, ResolveResolved))
			{
				return Fail();
			}
			const VkImageView ResolveView = ResolveResolved.GetAttachmentView(
				Attachment.ResolveMipLevel, Attachment.ResolveArrayLayer);
			if (!FitsAttachment(ResolveResolved, Attachment.ResolveMipLevel, ERHITextureUsage::ColorAttachment)
				|| ResolveResolved.Format != Resolved.Format || ResolveResolved.SampleCount != ERHISampleCount::Count1
				|| Resolved.SampleCount == ERHISampleCount::Count1) return Fail();
			if (ResolveView == VK_NULL_HANDLE)
			{
				MAHO_LOG_ERROR("RHI.CommandList",
					"BeginRendering resolve attachment invalid subresource (mip={}, layer={})",
					Attachment.ResolveMipLevel, Attachment.ResolveArrayLayer);
				return Fail();
			}
			ResolveViews[ColorCount] = ResolveView;
			Out.resolveMode          = IsIntegerColorFormat(Resolved.Format)
				? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : VK_RESOLVE_MODE_AVERAGE_BIT;
			Out.resolveImageView     = ResolveView;
			Out.resolveImageLayout   = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		}
		if (IsIntegerColorFormat(Resolved.Format))
		{
			Out.clearValue.color.uint32[0] = static_cast<std::uint32_t>(Attachment.ClearValue.R);
			Out.clearValue.color.uint32[1] = static_cast<std::uint32_t>(Attachment.ClearValue.G);
			Out.clearValue.color.uint32[2] = static_cast<std::uint32_t>(Attachment.ClearValue.B);
			Out.clearValue.color.uint32[3] = static_cast<std::uint32_t>(Attachment.ClearValue.A);
		}
		else
		{
			Out.clearValue.color = VkClearColorValue{ { Attachment.ClearValue.R,
				Attachment.ClearValue.G, Attachment.ClearValue.B, Attachment.ClearValue.A } };
		}
		++ColorCount;
	}

	bool                      bHasDepth       = false;
	bool                      bHasStencil     = false;
	VkFormat                  DepthFormat     = VK_FORMAT_UNDEFINED;
	VkImageView               DepthAttachView = VK_NULL_HANDLE;
	bool                      bDepthReadOnly  = false;
	VkRenderingAttachmentInfo DepthAttachment{};
	VkRenderingAttachmentInfo StencilAttachment{};

	if (Info.DepthAttachment != nullptr)
	{
		FVulkanTexture Resolved;
		if (!ResolveTexture(Info.DepthAttachment->Texture, Resolved))
		{
			return Fail();
		}

		const VkImageView DepthView = Resolved.GetAttachmentView(
			Info.DepthAttachment->MipLevel, Info.DepthAttachment->ArrayLayer);
		if (!FitsAttachment(Resolved, Info.DepthAttachment->MipLevel, ERHITextureUsage::DepthStencilAttachment)
			|| Info.DepthAttachment->LoadOp > ERHILoadOp::DontCare || Info.DepthAttachment->StoreOp > ERHIStoreOp::DontCare
			|| Info.DepthAttachment->StencilLoadOp > ERHILoadOp::DontCare || Info.DepthAttachment->StencilStoreOp > ERHIStoreOp::DontCare)
			return Fail();
		if (DepthView == VK_NULL_HANDLE)
		{
			MAHO_LOG_ERROR("RHI.CommandList",
				"BeginRendering depth attachment invalid subresource (mip={}, layer={})",
				Info.DepthAttachment->MipLevel, Info.DepthAttachment->ArrayLayer);
			return Fail();
		}

		if (bSamplesSet && PassSamples != ToVkSampleCount(Resolved.SampleCount)) return Fail();
		if (!bSamplesSet)
		{
			PassSamples = ToVkSampleCount(Resolved.SampleCount);
			bSamplesSet = true;
		}
		DepthFormat     = Resolved.VkFormat;
		DepthAttachView = DepthView;
		bDepthReadOnly  = Info.DepthAttachment->bReadOnly;

		const VkImageLayout DepthLayout = bDepthReadOnly
			? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
			: VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

		DepthAttachment.sType         = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
		DepthAttachment.imageView     = DepthView;
		DepthAttachment.imageLayout   = DepthLayout;
		DepthAttachment.loadOp        = ToVkLoadOp(Info.DepthAttachment->LoadOp);
		DepthAttachment.storeOp       = bDepthReadOnly ? VK_ATTACHMENT_STORE_OP_NONE
			: ToVkStoreOp(Info.DepthAttachment->StoreOp);
		DepthAttachment.clearValue.depthStencil = VkClearDepthStencilValue{
			Info.DepthAttachment->ClearDepth, Info.DepthAttachment->ClearStencil };
		bHasDepth = true;

		if (HasStencilAspect(Resolved.Format))
		{
			StencilAttachment.sType         = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
			StencilAttachment.imageView     = DepthView;
			StencilAttachment.imageLayout   = DepthLayout;
			StencilAttachment.loadOp        = ToVkLoadOp(Info.DepthAttachment->StencilLoadOp);
			StencilAttachment.storeOp       = bDepthReadOnly ? VK_ATTACHMENT_STORE_OP_NONE
				: ToVkStoreOp(Info.DepthAttachment->StencilStoreOp);
			StencilAttachment.clearValue.depthStencil = VkClearDepthStencilValue{
				Info.DepthAttachment->ClearDepth, Info.DepthAttachment->ClearStencil };
			bHasStencil = true;
		}
	}

	const VkExtent2D Area{ Info.RenderArea.Width, Info.RenderArea.Height };
	const FVulkanDynamicFunctions& DynFns = Context.DynamicFunctions();

	if (DynFns.bUseDynamicRendering && DynFns.CmdBeginRendering != nullptr)
	{
		VkRenderingInfo Rendering{};
		Rendering.sType                = VK_STRUCTURE_TYPE_RENDERING_INFO;
		Rendering.renderArea           = VkRect2D{ VkOffset2D{ 0, 0 }, Area };
		Rendering.layerCount           = 1;
		Rendering.colorAttachmentCount = ColorCount;
		Rendering.pColorAttachments    = ColorCount > 0 ? ColorAttachments.data() : nullptr;
		Rendering.pDepthAttachment     = bHasDepth ? &DepthAttachment : nullptr;
		Rendering.pStencilAttachment   = bHasStencil ? &StencilAttachment : nullptr;

		DynFns.CmdBeginRendering(CommandBuffer, &Rendering);
		bRendering = true;
	}
	else
	{
		// Transparent Vulkan 1.1 fallback: cached VkRenderPass + VkFramebuffer.
		FVulkanRenderPassKey RPKey{};
		RPKey.ColorCount     = ColorCount;
		RPKey.DepthFormat    = bHasDepth ? DepthFormat : VK_FORMAT_UNDEFINED;
		RPKey.DepthLoadOp    = bHasDepth ? DepthAttachment.loadOp : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		RPKey.DepthStoreOp   = (bHasDepth && !bDepthReadOnly) ? ToVkStoreOp(Info.DepthAttachment->StoreOp)
			: VK_ATTACHMENT_STORE_OP_DONT_CARE;
		RPKey.StencilLoadOp  = bHasStencil ? StencilAttachment.loadOp : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		RPKey.StencilStoreOp = (bHasStencil && !bDepthReadOnly) ? ToVkStoreOp(Info.DepthAttachment->StencilStoreOp)
			: VK_ATTACHMENT_STORE_OP_DONT_CARE;
		RPKey.Samples        = PassSamples;
		RPKey.bDepthReadOnly = bDepthReadOnly;
		RPKey.bHasStencil    = bHasStencil;

		std::array<VkClearValue, KMaxColorAttachments * 2 + 1> ClearValues{};
		std::uint32_t                                          ClearCount = 0;

		FVulkanFramebufferKey FBKey{};
		FBKey.Width  = Area.width;
		FBKey.Height = Area.height;

		for (std::uint32_t I = 0; I < ColorCount; ++I)
		{
			RPKey.ColorFormats[I]    = ColorFormats[I];
			RPKey.ColorLoadOps[I]    = ColorAttachments[I].loadOp;
			RPKey.ColorStoreOps[I]   = ColorAttachments[I].storeOp;
			RPKey.ColorHasResolve[I] = (ResolveViews[I] != VK_NULL_HANDLE) ? 1u : 0u;
			FBKey.Views[FBKey.ViewCount++] = ColorViews[I];
			ClearValues[ClearCount++]      = ColorAttachments[I].clearValue;
		}
		for (std::uint32_t I = 0; I < ColorCount; ++I)
		{
			if (ResolveViews[I] != VK_NULL_HANDLE)
			{
				FBKey.Views[FBKey.ViewCount++] = ResolveViews[I];
				ClearValues[ClearCount++]      = VkClearValue{};
			}
		}
		if (bHasDepth)
		{
			FBKey.Views[FBKey.ViewCount++] = DepthAttachView;
			ClearValues[ClearCount++]      = DepthAttachment.clearValue;
		}

		const VkRenderPass RP = Resources.Owner.GetOrCreateRenderPass(RPKey);
		if (RP == VK_NULL_HANDLE)
		{
			MAHO_LOG_ERROR("RHI.CommandList", "BeginRendering fallback failed to obtain VkRenderPass");
			return Fail(ERHIRecordingError::BackendFailure);
		}
		FBKey.RenderPass = RP;
		const VkFramebuffer FB = Resources.Owner.GetOrCreateFramebuffer(FBKey);
		if (FB == VK_NULL_HANDLE)
		{
			MAHO_LOG_ERROR("RHI.CommandList", "BeginRendering fallback failed to obtain VkFramebuffer");
			return Fail(ERHIRecordingError::BackendFailure);
		}

		VkRenderPassBeginInfo RPBegin{};
		RPBegin.sType           = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
		RPBegin.renderPass      = RP;
		RPBegin.framebuffer     = FB;
		RPBegin.renderArea      = VkRect2D{ VkOffset2D{ 0, 0 }, Area };
		RPBegin.clearValueCount = ClearCount;
		RPBegin.pClearValues    = (ClearCount > 0) ? ClearValues.data() : nullptr;

		vkCmdBeginRenderPass(CommandBuffer, &RPBegin, VK_SUBPASS_CONTENTS_INLINE);
		bRendering = true;
	}

	if (Area.width > 0 && Area.height > 0)
	{
		// Dynamic viewport/scissor; seeding them from the render area means an upper layer that forgets
		// to set them still records a valid draw instead of undefined state.
		SetViewport(0.0f, 0.0f, static_cast<float>(Area.width), static_cast<float>(Area.height));
		SetScissor(0, 0, Area.width, Area.height);
	}
}

void FVulkanCommandList::EndRendering()
{
	if (!CanRecord() || !bRendering)
	{
		return Fail(ERHIRecordingError::InvalidState);
	}

	const FVulkanDynamicFunctions& DynFns = Context.DynamicFunctions();
	if (DynFns.bUseDynamicRendering && DynFns.CmdEndRendering != nullptr)
	{
		DynFns.CmdEndRendering(CommandBuffer);
	}
	else
	{
		vkCmdEndRenderPass(CommandBuffer);
	}
	bRendering = false;
}

void FVulkanCommandList::SetViewport(float X, float Y, float Width, float Height, float MinDepth,
	float MaxDepth)
{
	if (!CanRecord())
	{
		return;
	}
	if (bComputeOnlyQueue || !(Width > 0.0f) || Height == 0.0f
		|| !(MinDepth >= 0 && MinDepth <= 1 && MaxDepth >= 0 && MaxDepth <= 1)) return Fail();
	VkViewport Viewport{ X, Y, Width, Height, MinDepth, MaxDepth };
	vkCmdSetViewport(CommandBuffer, 0, 1, &Viewport);
}

void FVulkanCommandList::SetScissor(std::int32_t X, std::int32_t Y, std::uint32_t Width,
	std::uint32_t Height)
{
	if (!CanRecord())
	{
		return;
	}
	if (bComputeOnlyQueue || X < 0 || Y < 0 || Width > static_cast<std::uint32_t>(INT32_MAX - X)
		|| Height > static_cast<std::uint32_t>(INT32_MAX - Y)) return Fail();
	VkRect2D Scissor{ VkOffset2D{ X, Y }, VkExtent2D{ Width, Height } };
	vkCmdSetScissor(CommandBuffer, 0, 1, &Scissor);
}

void FVulkanCommandList::SetStencilReference(std::uint32_t Reference)
{
	if (!CanRecord())
	{
		return;
	}
	if (bComputeOnlyQueue) return Fail(ERHIRecordingError::InvalidState);
	vkCmdSetStencilReference(CommandBuffer, VK_STENCIL_FACE_FRONT_AND_BACK, Reference);
}

void FVulkanCommandList::BindPipeline(FRHIPipelineHandle Pipeline)
{
	if (!CanRecord())
	{
		return;
	}

	if (bComputeOnlyQueue) return Fail(ERHIRecordingError::InvalidState);
	FVulkanPipeline Resolved;
	if (!Resources.GetPipeline(Pipeline, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindPipeline referenced a stale pipeline handle ({}/{})",
			Pipeline.Index, Pipeline.Generation);
		return Fail();
	}

	BoundPipeline     = Resolved;
	bHasBoundPipeline = true;
	BoundBindPoint    = VK_PIPELINE_BIND_POINT_GRAPHICS;
	ResetPendingBindings();
	vkCmdBindPipeline(CommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, BoundPipeline.Pipeline);
	if (BoundPipeline.bUseBindlessSet1)
	{
		const VkDescriptorSet BindlessSet = Resources.Owner.GetBindlessDescriptorSet();
		if (BindlessSet == VK_NULL_HANDLE) return Fail(ERHIRecordingError::BackendFailure);
		vkCmdBindDescriptorSets(CommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
			BoundPipeline.Layout, 1, 1, &BindlessSet, 0, nullptr);
	}
}

void FVulkanCommandList::BindComputePipeline(FRHIComputePipelineHandle Pipeline)
{
	if (!CanRecord())
	{
		return;
	}

	FVulkanPipeline Resolved;
	if (!Resources.GetComputePipeline(Pipeline, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindComputePipeline referenced a stale compute handle ({}/{})", Pipeline.Index,
			Pipeline.Generation);
		return Fail();
	}

	BoundPipeline     = Resolved;
	bHasBoundPipeline = true;
	BoundBindPoint    = VK_PIPELINE_BIND_POINT_COMPUTE;
	ResetPendingBindings();
	vkCmdBindPipeline(CommandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, BoundPipeline.Pipeline);
	if (BoundPipeline.bUseBindlessSet1)
	{
		const VkDescriptorSet BindlessSet = Resources.Owner.GetBindlessDescriptorSet();
		if (BindlessSet == VK_NULL_HANDLE) return Fail(ERHIRecordingError::BackendFailure);
		vkCmdBindDescriptorSets(CommandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
			BoundPipeline.Layout, 1, 1, &BindlessSet, 0, nullptr);
	}
}

void FVulkanCommandList::BindVertexBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer,
	std::uint64_t Offset)
{
	if (!CanRecord())
	{
		return;
	}
	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(Buffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindVertexBuffer referenced a stale buffer handle");
		return Fail();
	}
	if (bComputeOnlyQueue || Binding >= Context.Support().Limits.maxVertexInputBindings
		|| !HasFlag(Resolved.Usage, ERHIBufferUsage::Vertex) || Offset >= Resolved.Size)
		return Fail();
	const VkDeviceSize VkOffset = Offset;
	vkCmdBindVertexBuffers(CommandBuffer, Binding, 1, &Resolved.Buffer, &VkOffset);
}

void FVulkanCommandList::BindIndexBuffer(FRHIBufferHandle Buffer, std::uint64_t Offset,
	bool bIndex32)
{
	if (!CanRecord())
	{
		return;
	}
	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(Buffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindIndexBuffer referenced a stale buffer handle");
		return Fail();
	}
	if (bComputeOnlyQueue || !HasFlag(Resolved.Usage, ERHIBufferUsage::Index)
		|| Offset >= Resolved.Size || Offset % (bIndex32 ? 4u : 2u)) return Fail();
	bIndexBound = true;
	vkCmdBindIndexBuffer(CommandBuffer, Resolved.Buffer, Offset,
		bIndex32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
}

void FVulkanCommandList::BindUniformBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer,
	std::uint64_t Offset, std::uint64_t Range)
{
	if (!CanRecord())
	{
		return;
	}
	if (Binding >= KMaxUniformBindings || !bHasBoundPipeline || Binding >= BoundPipeline.UniformBindingCount)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindUniformBuffer binding {} is outside the bound pipeline layout",
			Binding);
		return Fail();
	}

	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(Buffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindUniformBuffer referenced a stale buffer handle");
		return Fail();
	}

	const auto& Limits = Context.Support().Limits;
	if (!HasFlag(Resolved.Usage, ERHIBufferUsage::Uniform) || Offset >= Resolved.Size
		|| Offset % Limits.minUniformBufferOffsetAlignment != 0 || Range > Resolved.Size - Offset
		|| (Range ? Range : Resolved.Size - Offset) > Limits.maxUniformBufferRange) return Fail();
	PendingUniforms[Binding].Buffer = Resolved;
	PendingUniforms[Binding].Offset = Offset;
	PendingUniforms[Binding].Range  = Range;
	PendingUniforms[Binding].bBound = true;
	bDescriptorsDirty               = true;
}

void FVulkanCommandList::BindSampledTexture(std::uint32_t Binding, FRHITextureHandle Texture,
	ERHISamplerType Sampler)
{
	if (!CanRecord())
	{
		return;
	}
	if (Binding >= KMaxSampledTextureBindings || !bHasBoundPipeline || Binding >= BoundPipeline.SampledTextureBindingCount)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindSampledTexture slot {} is outside the bound pipeline layout", Binding);
		return Fail();
	}

	FVulkanTexture Resolved;
	if (!ResolveTexture(Texture, Resolved))
	{
		return Fail();
	}

	if (Resolved.View == VK_NULL_HANDLE || !HasFlag(Resolved.Usage, ERHITextureUsage::Sampled))
	{
		// A transfer-only texture has no image view, so it can never be sampled. Reporting it here is
		// what turns a silently-black draw into one actionable line of log output.
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindSampledTexture slot {} requires a texture created with ERHITextureUsage::Sampled",
			Binding);
		return Fail();
	}

	PendingSampledTextures[Binding].Texture = Resolved;
	PendingSampledTextures[Binding].Sampler = Resources.Owner.GetSampler(Sampler);
	if (PendingSampledTextures[Binding].Sampler == VK_NULL_HANDLE)
		return Fail(ERHIRecordingError::Unsupported);
	PendingSampledTextures[Binding].bBound  = true;
	bDescriptorsDirty                       = true;
}

void FVulkanCommandList::PushConstants(FRHIPipelineHandle Pipeline, std::uint32_t Offset,
	std::uint32_t SizeBytes, const void* Data)
{
	if (!CanRecord() || Data == nullptr || SizeBytes == 0)
	{
		return Fail();
	}

	FVulkanPipeline Resolved;
	if (!Resources.GetPipeline(Pipeline, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "PushConstants referenced a stale pipeline handle");
		return Fail();
	}

	if ((Offset | SizeBytes) % 4u != 0 || Offset > Resolved.PushConstantBytes
		|| SizeBytes > Resolved.PushConstantBytes - Offset) return Fail();
	vkCmdPushConstants(CommandBuffer, Resolved.Layout,
		VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, Offset, SizeBytes, Data);
}

bool FVulkanCommandList::EnsureDescriptorPool()
{
	if (Bucket.DescriptorPool != VK_NULL_HANDLE)
	{
		return true;
	}

	// ONE Set 0 carries all four descriptor types, so ONE pool serves them: a pool that only declares
	// UNIFORM_BUFFER makes `vkAllocateDescriptorSets` fail the moment a pipeline binds a sampled texture
	// OR an SSBO, and that failure is reported as an opaque `VK_ERROR_OUT_OF_POOL_MEMORY`.
	const std::array<VkDescriptorPoolSize, 4> PoolSizes = {
		VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, KUniformDescriptorsPerPool },
		VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, KSampledDescriptorsPerPool },
		VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, KStorageDescriptorsPerPool },
		VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, KStorageDescriptorsPerPool },
	};

	VkDescriptorPoolCreateInfo CreateInfo{};
	CreateInfo.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	CreateInfo.maxSets       = KDescriptorSetsPerPool;
	CreateInfo.poolSizeCount = static_cast<std::uint32_t>(PoolSizes.size());
	CreateInfo.pPoolSizes    = PoolSizes.data();

	const VkDevice Device = Context.GetDevice();
	return vkCreateDescriptorPool(Device, &CreateInfo, nullptr, &Bucket.DescriptorPool) == VK_SUCCESS;
}

bool FVulkanCommandList::PrepareDrawOrDispatch(VkPipelineBindPoint Point, bool bIndexed)
{
	if (!bHasBoundPipeline || BoundBindPoint != Point || (bIndexed && !bIndexBound)
		|| bRendering != (Point == VK_PIPELINE_BIND_POINT_GRAPHICS))
	{
		Fail(ERHIRecordingError::InvalidState);
		return false;
	}
	FlushPendingDescriptors();
	return RecordingError == ERHIRecordingError::None;
}

void FVulkanCommandList::FlushPendingDescriptors()
{
	if (!bHasBoundPipeline || !bDescriptorsDirty)
	{
		return;
	}

	const std::uint32_t UniformCount = BoundPipeline.UniformBindingCount;
	const std::uint32_t SampledCount = BoundPipeline.SampledTextureBindingCount;
	const std::uint32_t StorageCount = BoundPipeline.StorageBufferBindingCount;
	const std::uint32_t ImageCount   = BoundPipeline.StorageImageBindingCount;
	if (UniformCount == 0 && SampledCount == 0 && StorageCount == 0 && ImageCount == 0)
	{
		bDescriptorsDirty = false;
		return;
	}

	// The pipeline already carries the Set 0 layout it was created with, so the recording path never
	// touches the layout cache (and therefore never takes that lock).
	const VkDescriptorSetLayout SetLayout = BoundPipeline.SetLayout;
	if (SetLayout == VK_NULL_HANDLE)
	{
		bDescriptorsDirty = false;
		return Fail(ERHIRecordingError::BackendFailure);
	}

	const VkDevice Device = Context.GetDevice();

	VkDescriptorSet DescriptorSet = VK_NULL_HANDLE;
	bool            bAllocated    = false;
	for (std::uint32_t Attempt = 0; Attempt < 2 && !bAllocated; ++Attempt)
	{
		if (!EnsureDescriptorPool())
		{
			break;
		}

		VkDescriptorSetAllocateInfo AllocateInfo{};
		AllocateInfo.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		AllocateInfo.descriptorPool     = Bucket.DescriptorPool;
		AllocateInfo.descriptorSetCount = 1;
		AllocateInfo.pSetLayouts        = &SetLayout;

		const VkResult Result = vkAllocateDescriptorSets(Device, &AllocateInfo, &DescriptorSet);
		if (Result == VK_SUCCESS)
		{
			bAllocated = true;
			break;
		}
		if (Result != VK_ERROR_OUT_OF_POOL_MEMORY && Result != VK_ERROR_FRAGMENTED_POOL)
		{
			break;
		}

		// Pool exhausted: retire it (it is destroyed on the next slot reset) and open a fresh one.
		Bucket.RetiredPools.push_back(Bucket.DescriptorPool);
		Bucket.DescriptorPool = VK_NULL_HANDLE;
	}

	if (!bAllocated)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "transient descriptor pool allocation failed");
		bDescriptorsDirty = false;
		return Fail(ERHIRecordingError::BackendFailure);
	}

	constexpr std::uint32_t KMaxWrites = KMaxUniformBindings + KMaxSampledTextureBindings
		+ KMaxStorageBufferBindings + KMaxStorageImageBindings;
	std::array<VkDescriptorBufferInfo, KMaxUniformBindings + KMaxStorageBufferBindings> BufferInfos{};
	std::array<VkDescriptorImageInfo, KMaxSampledTextureBindings + KMaxStorageImageBindings> ImageInfos{};
	std::array<VkWriteDescriptorSet, KMaxWrites>                  Writes{};
	std::uint32_t                                                 WriteCount = 0;

	for (std::uint32_t Binding = 0; Binding < UniformCount && Binding < KMaxUniformBindings; ++Binding)
	{
		if (!PendingUniforms[Binding].bBound)
		{
			continue;
		}

		BufferInfos[Binding].buffer = PendingUniforms[Binding].Buffer.Buffer;
		BufferInfos[Binding].offset = PendingUniforms[Binding].Offset;
		BufferInfos[Binding].range  = PendingUniforms[Binding].Range == 0
			? VK_WHOLE_SIZE
			: PendingUniforms[Binding].Range;

		Writes[WriteCount].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		Writes[WriteCount].dstSet          = DescriptorSet;
		Writes[WriteCount].dstBinding      = Binding;
		Writes[WriteCount].dstArrayElement = 0;
		Writes[WriteCount].descriptorCount = 1;
		Writes[WriteCount].descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		Writes[WriteCount].pBufferInfo     = &BufferInfos[Binding];
		++WriteCount;
	}

	for (std::uint32_t Slot = 0; Slot < SampledCount && Slot < KMaxSampledTextureBindings; ++Slot)
	{
		const FPendingSampledTexture& Pending = PendingSampledTextures[Slot];
		const VkImageView SampleView = Pending.Texture.GetSampledView();
		if (!Pending.bBound || SampleView == VK_NULL_HANDLE)
		{
			continue;
		}

		ImageInfos[Slot].sampler     = Pending.Sampler;
		ImageInfos[Slot].imageView   = SampleView;
		// Depth textures sampled during a DepthReadOnly render pass stay in
		// DEPTH_STENCIL_READ_ONLY_OPTIMAL; regular sampled textures are in SHADER_READ_ONLY_OPTIMAL.
		ImageInfos[Slot].imageLayout = (bRendering && IsDepthFormat(Pending.Texture.Format))
			? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
			: VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

		Writes[WriteCount].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		Writes[WriteCount].dstSet          = DescriptorSet;
		Writes[WriteCount].dstBinding      = KMaxUniformBindings + Slot;
		Writes[WriteCount].dstArrayElement = 0;
		Writes[WriteCount].descriptorCount = 1;
		Writes[WriteCount].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		Writes[WriteCount].pImageInfo      = &ImageInfos[Slot];
		++WriteCount;
	}

	// Storage buffers (Set 0 slots 8..11). Same bind point, same set: a compute dispatch and a graphics
	// draw read the SSBO group out of ONE descriptor write, which is why the group lives in Set 0.
	for (std::uint32_t Slot = 0; Slot < StorageCount && Slot < KMaxStorageBufferBindings; ++Slot)
	{
		const FPendingStorageBuffer& Pending = PendingStorageBuffers[Slot];
		if (!Pending.bBound)
		{
			continue;
		}

		const std::uint32_t InfoIndex = KMaxUniformBindings + Slot;
		BufferInfos[InfoIndex].buffer = Pending.Buffer.Buffer;
		BufferInfos[InfoIndex].offset = Pending.Offset;
		BufferInfos[InfoIndex].range  = Pending.Range == 0 ? VK_WHOLE_SIZE : Pending.Range;

		Writes[WriteCount].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		Writes[WriteCount].dstSet          = DescriptorSet;
		Writes[WriteCount].dstBinding      = KStorageBufferBindingBase + Slot;
		Writes[WriteCount].dstArrayElement = 0;
		Writes[WriteCount].descriptorCount = 1;
		Writes[WriteCount].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		Writes[WriteCount].pBufferInfo     = &BufferInfos[InfoIndex];
		++WriteCount;
	}

	// Storage images (Set 0 slots 0..3 -> bindings 20..23, `KStorageImageBindingBase + i`), always declared in
	// GENERAL: that is the only
	// layout a shader may `imageStore` into, and the RDG/caller is responsible for having transitioned it
	// there. A multi-mip storage texture binds the SINGLE-LEVEL view of the requested mip, never the
	// full-mip view (`VK_DESCRIPTOR_TYPE_STORAGE_IMAGE` forbids `levelCount > 1`).
	for (std::uint32_t Slot = 0; Slot < ImageCount && Slot < KMaxStorageImageBindings; ++Slot)
	{
		const FPendingStorageImage& Pending = PendingStorageImages[Slot];
		const VkImageView           ImageView = Pending.bBound
			? Pending.Texture.GetStorageView(Pending.MipLevel)
			: VK_NULL_HANDLE;
		if (ImageView == VK_NULL_HANDLE)
		{
			continue;
		}

		const std::uint32_t InfoIndex = KMaxSampledTextureBindings + Slot;
		ImageInfos[InfoIndex].sampler     = VK_NULL_HANDLE;
		ImageInfos[InfoIndex].imageView   = ImageView;
		ImageInfos[InfoIndex].imageLayout = VK_IMAGE_LAYOUT_GENERAL;

		Writes[WriteCount].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		Writes[WriteCount].dstSet          = DescriptorSet;
		Writes[WriteCount].dstBinding      = KStorageImageBindingBase + Slot;
		Writes[WriteCount].dstArrayElement = 0;
		Writes[WriteCount].descriptorCount = 1;
		Writes[WriteCount].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		Writes[WriteCount].pImageInfo      = &ImageInfos[InfoIndex];
		++WriteCount;
	}

	if (WriteCount > 0)
	{
		vkUpdateDescriptorSets(Device, WriteCount, Writes.data(), 0, nullptr);
	}

	vkCmdBindDescriptorSets(CommandBuffer, BoundBindPoint, BoundPipeline.Layout,
		0, 1, &DescriptorSet, 0, nullptr);
	bDescriptorsDirty = false;
}

void FVulkanCommandList::BindStorageBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer,
	std::uint64_t Offset, std::uint64_t Range)
{
	if (!CanRecord())
	{
		return;
	}
	if (Binding >= KMaxStorageBufferBindings || !bHasBoundPipeline || Binding >= BoundPipeline.StorageBufferBindingCount)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindStorageBuffer slot {} is outside the bound pipeline layout", Binding);
		return Fail();
	}

	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(Buffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindStorageBuffer referenced a stale buffer handle");
		return Fail();
	}
	const auto& Limits = Context.Support().Limits;
	if (!HasFlag(Resolved.Usage, ERHIBufferUsage::Storage) || Offset >= Resolved.Size
		|| Offset % Limits.minStorageBufferOffsetAlignment != 0 || Range > Resolved.Size - Offset
		|| (Range ? Range : Resolved.Size - Offset) > Limits.maxStorageBufferRange) return Fail();

	PendingStorageBuffers[Binding].Buffer = Resolved;
	PendingStorageBuffers[Binding].Offset = Offset;
	PendingStorageBuffers[Binding].Range  = Range;
	PendingStorageBuffers[Binding].bBound = true;
	bDescriptorsDirty                     = true;
}

void FVulkanCommandList::BindStorageTexture(std::uint32_t Binding, FRHITextureHandle Texture)
{
	BindStorageTextureMip(Binding, Texture, 0);
}

void FVulkanCommandList::BindStorageTextureMip(std::uint32_t Binding, FRHITextureHandle Texture,
	std::uint32_t MipLevel)
{
	if (!CanRecord())
	{
		return;
	}
	if (Binding >= KMaxStorageImageBindings || !bHasBoundPipeline || Binding >= BoundPipeline.StorageImageBindingCount)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindStorageTexture slot {} is outside the bound pipeline layout",
			Binding);
		return Fail();
	}

	FVulkanTexture Resolved;
	if (!ResolveTexture(Texture, Resolved))
	{
		return Fail();
	}
	if (Resolved.View == VK_NULL_HANDLE || !HasFlag(Resolved.Usage, ERHITextureUsage::Storage))
	{
		// A storage image is bound as an image VIEW in GENERAL; without a view there is no descriptor.
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindStorageTexture slot {} requires a texture created with ERHITextureUsage::Storage",
			Binding);
		return Fail();
	}
	if (MipLevel >= Resolved.MipLevels)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindStorageTextureMip mip {} out of range (texture has {})",
			MipLevel, Resolved.MipLevels);
		return Fail();
	}
	// A storage descriptor may not reference a view with `levelCount > 1`. The per-level views exist for
	// exactly the `Storage && MipLevels > 1` textures, so a missing one here is a real creation failure
	// (reported by `CreateTexture`) rather than something to paper over with the full-mip view.
	if (Resolved.GetStorageView(MipLevel) == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindStorageTextureMip has no single-level view for mip {} of texture {}/{}", MipLevel,
			Texture.Index, Texture.Generation);
		return Fail();
	}

	PendingStorageImages[Binding].Texture  = Resolved;
	PendingStorageImages[Binding].MipLevel = MipLevel;
	PendingStorageImages[Binding].bBound   = true;
	bDescriptorsDirty                      = true;
}

void FVulkanCommandList::PushComputeConstants(FRHIComputePipelineHandle Pipeline,
	std::uint32_t Offset, std::uint32_t SizeBytes, const void* Data)
{
	if (!CanRecord() || Data == nullptr || SizeBytes == 0)
	{
		return Fail();
	}

	FVulkanPipeline Resolved;
	if (!Resources.GetComputePipeline(Pipeline, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "PushComputeConstants referenced a stale compute handle");
		return Fail();
	}

	if ((Offset | SizeBytes) % 4u != 0 || Offset > Resolved.PushConstantBytes
		|| SizeBytes > Resolved.PushConstantBytes - Offset) return Fail();
	vkCmdPushConstants(CommandBuffer, Resolved.Layout, VK_SHADER_STAGE_COMPUTE_BIT, Offset, SizeBytes,
		Data);
}

void FVulkanCommandList::Dispatch(std::uint32_t GroupCountX, std::uint32_t GroupCountY,
	std::uint32_t GroupCountZ)
{
	if (!CanRecord())
	{
		return;
	}
	if (GroupCountX == 0 || GroupCountY == 0 || GroupCountZ == 0)
	{
		return; // a zero-group dispatch is a no-op, not an error (Vulkan forbids issuing it)
	}
	if (!PrepareDrawOrDispatch(VK_PIPELINE_BIND_POINT_COMPUTE)) return;
	const auto& MaxGroups = Context.Support().Limits.maxComputeWorkGroupCount;
	if (GroupCountX > MaxGroups[0] || GroupCountY > MaxGroups[1] || GroupCountZ > MaxGroups[2]) return Fail();
	vkCmdDispatch(CommandBuffer, GroupCountX, GroupCountY, GroupCountZ);
}

void FVulkanCommandList::DispatchIndirect(FRHIBufferHandle ArgBuffer, std::uint64_t Offset)
{
	if (!CanRecord())
	{
		return;
	}

	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(ArgBuffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "DispatchIndirect referenced a stale buffer handle");
		return Fail();
	}
	// Vulkan requires the indirect offset to be 4-byte aligned AND the whole command struct to be in
	// range: both are checked here, so a bad caller is a logged rejection instead of a device fault.
	if ((Offset % 4u) != 0u || !HasFlag(Resolved.Usage, ERHIBufferUsage::Indirect)
		|| Offset > Resolved.Size || sizeof(FRHIDispatchIndirectCommand) > Resolved.Size - Offset)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DispatchIndirect offset {} is misaligned or exceeds buffer size {}", Offset, Resolved.Size);
		return Fail();
	}
	if (!PrepareDrawOrDispatch(VK_PIPELINE_BIND_POINT_COMPUTE)) return;
	vkCmdDispatchIndirect(CommandBuffer, Resolved.Buffer, Offset);
}

void FVulkanCommandList::MemoryAliasingBarrier()
{
	if (!CanRecord())
	{
		return;
	}
	if (bRendering)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "MemoryAliasingBarrier must be called outside a render pass");
		return Fail(ERHIRecordingError::InvalidState);
	}
	(void)RecordMemoryAliasingBarrier(CommandBuffer, bComputeOnlyQueue, &Context.DynamicFunctions());
}

void FVulkanCommandList::BufferBarrier(FRHIBufferHandle Buffer, ERHIBufferState OldState,
	ERHIBufferState NewState)
{
	if (!CanRecord())
	{
		return;
	}

	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(Buffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BufferBarrier referenced a stale buffer handle");
		return Fail();
	}

	if (bRendering || OldState > ERHIBufferState::IndirectRead || NewState > ERHIBufferState::IndirectRead
		|| NewState == ERHIBufferState::Undefined) return Fail();
	(void)RecordBufferBarrier(CommandBuffer, Resolved.Buffer, OldState, NewState, bComputeOnlyQueue,
		&Context.DynamicFunctions());
}

void FVulkanCommandList::CopyBuffer(FRHIBufferHandle Src, FRHIBufferHandle Dst,
	std::uint64_t SizeBytes, std::uint64_t SrcOffset, std::uint64_t DstOffset)
{
	if (!CanRecord() || SizeBytes == 0)
	{
		return;
	}

	FVulkanBuffer Source;
	FVulkanBuffer Destination;
	if (!Resources.GetBuffer(Src, Source) || !Resources.GetBuffer(Dst, Destination))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyBuffer referenced a stale buffer handle");
		return Fail();
	}
	if (bRendering || SrcOffset > Source.Size || SizeBytes > Source.Size - SrcOffset
		|| DstOffset > Destination.Size || SizeBytes > Destination.Size - DstOffset
		|| !HasFlag(Source.Usage, ERHIBufferUsage::TransferSrc)
		|| !HasFlag(Destination.Usage, ERHIBufferUsage::TransferDst))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyBuffer range overflow ({} bytes at {}/{})", SizeBytes,
			SrcOffset, DstOffset);
		return Fail();
	}

	VkBufferCopy Region{};
	Region.srcOffset = SrcOffset;
	Region.dstOffset = DstOffset;
	Region.size      = SizeBytes;
	vkCmdCopyBuffer(CommandBuffer, Source.Buffer, Destination.Buffer, 1, &Region);
}

void FVulkanCommandList::FillBuffer(FRHIBufferHandle Dst, std::uint64_t Offset,
	std::uint64_t SizeBytes, std::uint32_t Data)
{
	if (!CanRecord())
	{
		return;
	}
	if (bRendering)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "FillBuffer must be called outside a render pass");
		return Fail(ERHIRecordingError::InvalidState);
	}

	FVulkanBuffer Destination;
	if (!Resources.GetBuffer(Dst, Destination))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "FillBuffer referenced a stale buffer handle");
		return Fail();
	}
	// `vkCmdFillBuffer` requires BOTH the offset and a non-`VK_WHOLE_SIZE` size to be 4-byte aligned;
	// a misaligned fill is a validation error at record time and undefined behaviour on the device, so
	// the contract is enforced here instead of being left to the caller.
	if ((Offset % 4u) != 0u || (SizeBytes != 0 && (SizeBytes % 4u) != 0u))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"FillBuffer range ({} bytes at {}) must be 4-byte aligned", SizeBytes, Offset);
		return Fail();
	}
	const VkDeviceSize VkSize = (SizeBytes == 0) ? VK_WHOLE_SIZE : SizeBytes;
	if (Offset >= Destination.Size || SizeBytes > Destination.Size - Offset
		|| !HasFlag(Destination.Usage, ERHIBufferUsage::TransferDst))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "FillBuffer range overflow ({} bytes at {})", SizeBytes,
			Offset);
		return Fail();
	}
	vkCmdFillBuffer(CommandBuffer, Destination.Buffer, Offset, VkSize, Data);
}

void FVulkanCommandList::GenerateMipmaps(FRHITextureHandle Texture, ERHITextureState CurrentState,
	ERHITextureState FinalState)
{
	if (!CanRecord())
	{
		return;
	}

	FVulkanTexture Resolved;
	if (!ResolveTexture(Texture, Resolved))
	{
		return Fail();
	}
	if (Resolved.Image == VK_NULL_HANDLE)
	{
		return Fail();
	}
	if (!HasFlag(Resolved.Usage, ERHITextureUsage::TransferSrc)
		|| !HasFlag(Resolved.Usage, ERHITextureUsage::TransferDst))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"GenerateMipmaps requires ERHITextureUsage::TransferSrc | TransferDst on texture {}/{}",
			Texture.Index, Texture.Generation);
		return Fail();
	}

	// The ONE shared chain recorder (see `RecordMipmapChain`): per-level barriers and linear blits all
	// live there so the command-list path and the one-shot `IRHI::GenerateTextureMipmaps` path cannot
	// drift apart.
	(void)RecordMipmapChain(CommandBuffer, Resolved.Image, Resolved.Aspect, Resolved.Width,
		Resolved.Height, Resolved.MipLevels, CurrentState, FinalState, &Context.DynamicFunctions());
}

void FVulkanCommandList::BlitTexture(FRHITextureHandle Src, FRHITextureHandle Dst, bool bLinearFilter)
{
	if (!CanRecord())
	{
		return;
	}

	FVulkanTexture Source;
	FVulkanTexture Destination;
	if (!ResolveTexture(Src, Source) || !ResolveTexture(Dst, Destination))
	{
		return Fail();
	}
	if (bRendering || bComputeOnlyQueue || !HasFlag(Source.Usage, ERHITextureUsage::TransferSrc)
		|| !HasFlag(Destination.Usage, ERHITextureUsage::TransferDst)
		|| Source.SampleCount != ERHISampleCount::Count1 || Destination.SampleCount != ERHISampleCount::Count1)
		return Fail();
	if (Source.Image == VK_NULL_HANDLE || Destination.Image == VK_NULL_HANDLE)
	{
		return Fail();
	}

	// The caller owns the layouts: a blit asserts `TRANSFER_SRC_OPTIMAL` on the source and
	// `TRANSFER_DST_OPTIMAL` on the destination, and silently picking a different layout here would
	// contradict the barriers the upper layer just recorded.
	(void)RecordTextureBlit(CommandBuffer, Source.Image, Source.Aspect, Source.Width, Source.Height,
		Destination.Image, Destination.Aspect, Destination.Width, Destination.Height, bLinearFilter);
}

void FVulkanCommandList::CopyBufferToTexture(FRHIBufferHandle Src, FRHITextureHandle Dst,
	const FRHITextureCopyRegion& Region, std::uint64_t SrcBufferOffset)
{
	// This is the NON-BLOCKING half of the upload story: it only RECORDS a transfer command into the
	// frame's own command buffer. There is deliberately no submit, no fence and no
	// `BlockingUploadCounter` bump below — the streaming paths (VT tiles, Nanite pages) assert exactly
	// that counter stays put while they upload a tile per frame.
	if (!CanRecord())
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture requires a command list that is recording");
		return;
	}
	// `vkCmdCopyBufferToImage` is a transfer command: recording it inside a dynamic-rendering /
	// render-pass scope is illegal on both tiers.
	if (bRendering)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyBufferToTexture must be called outside a render pass");
		return Fail();
	}

	FVulkanBuffer Source;
	if (!Resources.GetBuffer(Src, Source))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture referenced a stale buffer handle ({}/{})", Src.Index, Src.Generation);
		return Fail();
	}
	FVulkanTexture Destination;
	if (!ResolveTexture(Dst, Destination))
	{
		return Fail();
	}
	if (Source.Buffer == VK_NULL_HANDLE || Destination.Image == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyBufferToTexture referenced an empty buffer / image");
		return Fail();
	}
	if (!HasFlag(Source.Usage, ERHIBufferUsage::TransferSrc) || Destination.SampleCount != ERHISampleCount::Count1)
		return Fail();
	if (!HasFlag(Destination.Usage, ERHITextureUsage::TransferDst))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture requires ERHITextureUsage::TransferDst on texture {}/{}",
			Dst.Index, Dst.Generation);
		return Fail();
	}

	if (Region.MipLevel >= Destination.MipLevels)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyBufferToTexture mip {} out of range (texture has {})",
			Region.MipLevel, Destination.MipLevels);
		return Fail();
	}
	// The DIMENSION decides which part of the region is meaningful:
	//   * 2D     -- exactly one array layer, `Extent.Depth == 1`;
	//   * 3D     -- one image whose `Extent.Depth` may be a SUB-BLOCK along Z, `DstOffset.Z` in range;
	//   * CUBE   -- `LayerCount` faces starting at `BaseArrayLayer`, each `Width x Height` of one depth.
	// Rejecting an out-of-range value here is what keeps the descriptor / copy ABI honest instead of
	// silently copying into layer 0 of an image the caller thinks is a cube.
	const bool b3D = Destination.Dimension == ERHITextureDimension::Texture3D;
	if (static_cast<std::uint64_t>(Region.BaseArrayLayer) + ((Region.LayerCount == 0) ? 1u : Region.LayerCount)
		> Destination.ArrayLayers)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture layers {}..{} exceed the texture's {} array layer(s)",
			Region.BaseArrayLayer, Region.BaseArrayLayer + Region.LayerCount, Destination.ArrayLayers);
		return Fail();
	}

	// `{0,0,0}` resolves to the WHOLE mip — the interface's hard requirement (the inherited `{1,1,1}`
	// default would silently upload ONE texel, the bug that once produced a grey screen with every draw
	// issued correctly and zero validation errors).
	const std::uint32_t MipWidth  = (std::max)(1u, Destination.Width >> Region.MipLevel);
	const std::uint32_t MipHeight = (std::max)(1u, Destination.Height >> Region.MipLevel);
	const std::uint32_t MipDepth  = (std::max)(1u, Destination.Depth >> Region.MipLevel);

	FRHITextureCopyRegion Resolved = Region;
	if (Resolved.Extent.Width == 0)
	{
		Resolved.Extent.Width = MipWidth;
	}
	if (Resolved.Extent.Height == 0)
	{
		Resolved.Extent.Height = MipHeight;
	}
	if (Resolved.Extent.Depth == 0)
	{
		Resolved.Extent.Depth = b3D ? MipDepth : 1u;
	}
	if (Resolved.LayerCount == 0)
	{
		Resolved.LayerCount = 1;
	}

	if (Resolved.Extent.Width == 0 || Resolved.Extent.Height == 0 || Resolved.Extent.Depth == 0)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyBufferToTexture rejected an empty extent {}x{}x{}",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth);
		return Fail();
	}
	if (!b3D && Resolved.Extent.Depth != 1)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture rejected extent {}x{}x{} (a 2D / cube copy is one layer deep)",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth);
		return Fail();
	}
	if (Resolved.DstOffset.X < 0 || Resolved.DstOffset.Y < 0 || Resolved.DstOffset.Z < 0
		|| (!b3D && Resolved.DstOffset.Z != 0)
		|| static_cast<std::uint64_t>(Resolved.DstOffset.X) + Resolved.Extent.Width > MipWidth
		|| static_cast<std::uint64_t>(Resolved.DstOffset.Y) + Resolved.Extent.Height > MipHeight
		|| static_cast<std::uint64_t>(Resolved.DstOffset.Z) + Resolved.Extent.Depth > MipDepth)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture region ({}x{}x{} at {},{},{}) exceeds mip {} ({}x{}x{})",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth, Resolved.DstOffset.X,
			Resolved.DstOffset.Y, Resolved.DstOffset.Z, Region.MipLevel, MipWidth, MipHeight, MipDepth);
		return Fail();
	}

	// The ONE size / alignment rule the blocking upload path uses too (Wave 2C / W2C.3): a BCn format has
	// no "bytes per pixel", so a compressed copy is sized in 4x4 TEXEL BLOCKS and its source offset must be
	// a multiple of the BLOCK size (8 for BC1, 16 for BC5 / BC7) -- a `% bytesPerPixel` check would divide
	// by zero, and a `W * H * bpp` size would transfer four times the bytes the image can hold.
	const std::uint32_t TexelBlockBytes = GetFormatTexelBlockBytes(Destination.Format);
	if (TexelBlockBytes == 0)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture rejected format {} (not a CPU-copyable colour format)",
			static_cast<int>(Destination.Format));
		return Fail();
	}
	// `VkBufferImageCopy::bufferOffset` must be a multiple of the texel-block size; a misaligned source
	// would be a record-time validation error.
	if ((SrcBufferOffset % TexelBlockBytes) != 0)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture source offset {} is not a multiple of the {} byte texel block",
			SrcBufferOffset, TexelBlockBytes);
		return Fail();
	}

	const std::uint64_t CopyBytes = GetFormatLinearSize(Destination.Format, Resolved.Extent.Width,
		Resolved.Extent.Height, Resolved.Extent.Depth, Resolved.LayerCount);
	if (SrcBufferOffset > Source.Size || CopyBytes > Source.Size - SrcBufferOffset)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture range overflow ({} bytes at {} > buffer size {})", CopyBytes,
			SrcBufferOffset, Source.Size);
		return Fail();
	}

	VkBufferImageCopy Copy{};
	Copy.bufferOffset                    = SrcBufferOffset;
	Copy.bufferRowLength                 = 0; // 0 == tightly packed rows of `extent.width`
	Copy.bufferImageHeight               = 0; // 0 == tightly packed `extent.height`
	Copy.imageSubresource.aspectMask     = Destination.Aspect;
	Copy.imageSubresource.mipLevel       = Resolved.MipLevel;
	Copy.imageSubresource.baseArrayLayer = Resolved.BaseArrayLayer;
	Copy.imageSubresource.layerCount     = Resolved.LayerCount;
	Copy.imageOffset                     = VkOffset3D{ Resolved.DstOffset.X, Resolved.DstOffset.Y,
		Resolved.DstOffset.Z };
	Copy.imageExtent                     = VkExtent3D{ Resolved.Extent.Width, Resolved.Extent.Height,
		Resolved.Extent.Depth };

	// The destination layout is named here, not transitioned: the caller records
	// `TransitionTexture(..., TransferDst)` before this call and the state it leaves the image in after
	// the copy, exactly like `BlitTexture` does.
	vkCmdCopyBufferToImage(CommandBuffer, Source.Buffer, Destination.Image,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Copy);
}

void FVulkanCommandList::CopyTextureToBuffer(FRHITextureHandle Src, FRHIBufferHandle Dst,
	const FRHITextureCopyRegion& Region, std::uint64_t DstBufferOffset)
{
	// The NON-BLOCKING half of the readback story: it only RECORDS a transfer command into the frame's own
	// command buffer. There is deliberately no submit, no fence and no `BlockingReadbackCounter` bump below
	// -- an async capture path asserts exactly that counter stays put while it pulls one view back per frame,
	// and the bytes only become meaningful once the frame's epoch is complete (`IRHI::IsFrameEpochComplete`).
	if (!CanRecord())
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer requires a command list that is recording");
		return;
	}
	// `vkCmdCopyImageToBuffer` is a transfer command: recording it inside a dynamic-rendering / render-pass
	// scope is illegal on both tiers.
	if (bRendering)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyTextureToBuffer must be called outside a render pass");
		return Fail();
	}

	FVulkanTexture Source;
	if (!ResolveTexture(Src, Source))
	{
		return Fail();
	}
	FVulkanBuffer Destination;
	if (!Resources.GetBuffer(Dst, Destination))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer referenced a stale buffer handle ({}/{})", Dst.Index, Dst.Generation);
		return Fail();
	}
	if (Source.Image == VK_NULL_HANDLE || Destination.Buffer == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyTextureToBuffer referenced an empty image / buffer");
		return Fail();
	}
	if (Source.SampleCount != ERHISampleCount::Count1) return Fail();
	if (!HasFlag(Source.Usage, ERHITextureUsage::TransferSrc))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer requires ERHITextureUsage::TransferSrc on texture {}/{}",
			Src.Index, Src.Generation);
		return Fail();
	}
	if (!HasFlag(Destination.Usage, ERHIBufferUsage::TransferDst))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer requires ERHIBufferUsage::TransferDst on buffer {}/{}",
			Dst.Index, Dst.Generation);
		return Fail();
	}

	if (Region.MipLevel >= Source.MipLevels)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyTextureToBuffer mip {} out of range (texture has {})",
			Region.MipLevel, Source.MipLevels);
		return Fail();
	}
	// The DIMENSION decides which part of the region is meaningful, exactly as in `CopyBufferToTexture`:
	//   * 2D     -- exactly one array layer, `Extent.Depth == 1`;
	//   * 3D     -- one image whose `Extent.Depth` may be a SUB-BLOCK along Z, `SrcOffset.Z` in range;
	//   * CUBE   -- `LayerCount` faces starting at `BaseArrayLayer`, each `Width x Height` of one depth.
	const bool b3D = Source.Dimension == ERHITextureDimension::Texture3D;
	if (static_cast<std::uint64_t>(Region.BaseArrayLayer) + ((Region.LayerCount == 0) ? 1u : Region.LayerCount)
		> Source.ArrayLayers)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer layers {}..{} exceed the texture's {} array layer(s)",
			Region.BaseArrayLayer, Region.BaseArrayLayer + Region.LayerCount, Source.ArrayLayers);
		return Fail();
	}

	// `{0,0,0}` resolves to the WHOLE mip -- the interface's hard requirement, in both directions.
	const std::uint32_t MipWidth  = (std::max)(1u, Source.Width >> Region.MipLevel);
	const std::uint32_t MipHeight = (std::max)(1u, Source.Height >> Region.MipLevel);
	const std::uint32_t MipDepth  = (std::max)(1u, Source.Depth >> Region.MipLevel);

	FRHITextureCopyRegion Resolved = Region;
	if (Resolved.Extent.Width == 0)
	{
		Resolved.Extent.Width = MipWidth;
	}
	if (Resolved.Extent.Height == 0)
	{
		Resolved.Extent.Height = MipHeight;
	}
	if (Resolved.Extent.Depth == 0)
	{
		Resolved.Extent.Depth = b3D ? MipDepth : 1u;
	}
	if (Resolved.LayerCount == 0)
	{
		Resolved.LayerCount = 1;
	}

	if (Resolved.Extent.Width == 0 || Resolved.Extent.Height == 0 || Resolved.Extent.Depth == 0)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyTextureToBuffer rejected an empty extent {}x{}x{}",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth);
		return Fail();
	}
	if (!b3D && Resolved.Extent.Depth != 1)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer rejected extent {}x{}x{} (a 2D / cube copy is one layer deep)",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth);
		return Fail();
	}
	// `DstOffset` is reused as the SOURCE image offset (X, Y, Z) inside the mip, exactly as the interface
	// documents: a readback of a sub-rectangle starts at a texel, not at the mip origin.
	if (Resolved.DstOffset.X < 0 || Resolved.DstOffset.Y < 0 || Resolved.DstOffset.Z < 0
		|| (!b3D && Resolved.DstOffset.Z != 0)
		|| static_cast<std::uint64_t>(Resolved.DstOffset.X) + Resolved.Extent.Width > MipWidth
		|| static_cast<std::uint64_t>(Resolved.DstOffset.Y) + Resolved.Extent.Height > MipHeight
		|| static_cast<std::uint64_t>(Resolved.DstOffset.Z) + Resolved.Extent.Depth > MipDepth)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer region ({}x{}x{} at {},{},{}) exceeds mip {} ({}x{}x{})",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth, Resolved.DstOffset.X,
			Resolved.DstOffset.Y, Resolved.DstOffset.Z, Region.MipLevel, MipWidth, MipHeight, MipDepth);
		return Fail();
	}

	// The ONE size / alignment rule the upload path uses too (Wave 2C / W2C.3): a BCn format has no "bytes
	// per pixel" at all, so the copy is sized in 4x4 TEXEL BLOCKS (`ceil(W/4) * ceil(H/4) * blockBytes`)
	// and the buffer offset must be a multiple of the block size. Re-deriving that here with a bytes-per-
	// pixel product is exactly how a compressed readback ends up a quarter of the bytes it needs.
	const std::uint32_t TexelBlockBytes = GetFormatTexelBlockBytes(Source.Format);
	if (TexelBlockBytes == 0)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer rejected format {} (not a CPU-copyable colour format)",
			static_cast<int>(Source.Format));
		return Fail();
	}
	// `VkBufferImageCopy::bufferOffset` must be a multiple of the texel-block size; a misaligned
	// destination would be a record-time validation error.
	if ((DstBufferOffset % TexelBlockBytes) != 0)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer destination offset {} is not a multiple of the {} byte texel block",
			DstBufferOffset, TexelBlockBytes);
		return Fail();
	}

	const std::uint64_t CopyBytes = GetFormatLinearSize(Source.Format, Resolved.Extent.Width,
		Resolved.Extent.Height, Resolved.Extent.Depth, Resolved.LayerCount);
	if (DstBufferOffset > Destination.Size || CopyBytes > Destination.Size - DstBufferOffset)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer range overflow ({} bytes at {} > buffer size {})", CopyBytes,
			DstBufferOffset, Destination.Size);
		return Fail();
	}

	VkBufferImageCopy Copy{};
	Copy.bufferOffset                    = DstBufferOffset;
	Copy.bufferRowLength                 = 0; // 0 == tightly packed rows of `extent.width`
	Copy.bufferImageHeight               = 0; // 0 == tightly packed `extent.height`
	Copy.imageSubresource.aspectMask     = Source.Aspect;
	Copy.imageSubresource.mipLevel       = Resolved.MipLevel;
	Copy.imageSubresource.baseArrayLayer = Resolved.BaseArrayLayer;
	Copy.imageSubresource.layerCount     = Resolved.LayerCount;
	Copy.imageOffset                     = VkOffset3D{ Resolved.DstOffset.X, Resolved.DstOffset.Y,
		Resolved.DstOffset.Z };
	Copy.imageExtent                     = VkExtent3D{ Resolved.Extent.Width, Resolved.Extent.Height,
		Resolved.Extent.Depth };

	// The source layout is named here, not transitioned: the caller records
	// `TransitionTexture(..., TransferSrc)` before this call and restores the state it needs afterwards,
	// exactly like `BlitTexture` / `CopyBufferToTexture` do.
	vkCmdCopyImageToBuffer(CommandBuffer, Source.Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		Destination.Buffer, 1, &Copy);
}

void FVulkanCommandList::ResetTimestampQueries(std::uint32_t First, std::uint32_t Count)
{
	if (!CanRecord() || Count == 0 || Bucket.TimestampQueryPool == VK_NULL_HANDLE)
	{
		return;
	}
	if (First + Count > KMaxTimestampQueriesPerSlot)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "ResetTimestampQueries range {}..{} exceeds the {} per-slot "
			"budget", First, First + Count, KMaxTimestampQueriesPerSlot);
		return Fail();
	}

	// The reset is recorded into the command stream so it stays ordered with the writes it protects,
	// inside the same submission, and needs no extra host-side synchronization.
	vkCmdResetQueryPool(CommandBuffer, Bucket.TimestampQueryPool, First, Count);
}

void FVulkanCommandList::WriteTimestamp(std::uint32_t QueryIndex, bool bBottomOfPipe)
{
	if (!CanRecord() || Bucket.TimestampQueryPool == VK_NULL_HANDLE)
	{
		return;
	}
	if (QueryIndex >= KMaxTimestampQueriesPerSlot)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "WriteTimestamp index {} exceeds the {} per-slot budget",
			QueryIndex, KMaxTimestampQueriesPerSlot);
		return Fail();
	}

	vkCmdWriteTimestamp(CommandBuffer,
		bBottomOfPipe ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		Bucket.TimestampQueryPool, QueryIndex);

	// Publish "how far this round reached" so the slot's readback never asks for a query that was never
	// reset (a fresh pool's queries are NOT readable until they have been reset).
	if (std::atomic<std::uint32_t>* HighWater = Bucket.TimestampHighWater)
	{
		const std::uint32_t Wanted  = QueryIndex + 1u;
		std::uint32_t       Current = HighWater->load(std::memory_order_relaxed);
		while (Wanted > Current
			&& !HighWater->compare_exchange_weak(Current, Wanted, std::memory_order_relaxed))
		{
		}
	}
}

void FVulkanCommandList::Draw(std::uint32_t VertexCount, std::uint32_t InstanceCount,
	std::uint32_t FirstVertex, std::uint32_t FirstInstance)
{
	if (!CanRecord())
	{
		return;
	}
	if (!PrepareDrawOrDispatch(VK_PIPELINE_BIND_POINT_GRAPHICS)) return;
	vkCmdDraw(CommandBuffer, VertexCount, InstanceCount, FirstVertex, FirstInstance);
}

void FVulkanCommandList::DrawIndexed(std::uint32_t IndexCount, std::uint32_t InstanceCount,
	std::uint32_t FirstIndex, std::int32_t VertexOffset, std::uint32_t FirstInstance)
{
	if (!CanRecord())
	{
		return;
	}
	if (!PrepareDrawOrDispatch(VK_PIPELINE_BIND_POINT_GRAPHICS, true)) return;
	vkCmdDrawIndexed(CommandBuffer, IndexCount, InstanceCount, FirstIndex, VertexOffset,
		FirstInstance);
}

void FVulkanCommandList::DrawIndexedIndirect(FRHIBufferHandle ArgBuffer, std::uint64_t Offset,
	std::uint32_t DrawCount, std::uint32_t Stride)
{
	if (!CanRecord() || DrawCount == 0)
	{
		return;
	}
	if ((DrawCount > 1 && !Context.Capabilities().bMultiDrawIndirect)
		|| DrawCount > Context.Capabilities().MaxIndirectDrawCount)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DrawIndexedIndirect(DrawCount={}) requires multiDrawIndirect", DrawCount);
		return Fail(ERHIRecordingError::Unsupported);
	}

	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(ArgBuffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "DrawIndexedIndirect referenced a stale buffer handle");
		return Fail();
	}
	const std::uint32_t EffectiveStride = (Stride == 0)
		? static_cast<std::uint32_t>(sizeof(FRHIDrawIndexedIndirectCommand))
		: Stride;
	// Vulkan: the stride must be a multiple of 4 and at least the command size, and EVERY entry the
	// draw may read has to be inside the buffer. A truncated argument list is a device fault, so both
	// are enforced here (`Offset % 4` too: the indirect offset is a 4-byte-aligned address).
	const std::uint64_t LastCommandEnd =
		static_cast<std::uint64_t>(DrawCount - 1u) * EffectiveStride
		+ sizeof(FRHIDrawIndexedIndirectCommand);
	if ((EffectiveStride % 4u) != 0u || EffectiveStride < sizeof(FRHIDrawIndexedIndirectCommand)
		|| (Offset % 4u) != 0u || !HasFlag(Resolved.Usage, ERHIBufferUsage::Indirect)
		|| Offset > Resolved.Size || LastCommandEnd > Resolved.Size - Offset)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DrawIndexedIndirect(Offset={}, DrawCount={}, Stride={}) does not fit the {} byte buffer",
			Offset, DrawCount, EffectiveStride, Resolved.Size);
		return Fail();
	}
	if (!PrepareDrawOrDispatch(VK_PIPELINE_BIND_POINT_GRAPHICS, true)) return;
	vkCmdDrawIndexedIndirect(CommandBuffer, Resolved.Buffer, Offset, DrawCount, EffectiveStride);
}

void FVulkanCommandList::DrawIndexedIndirectCount(FRHIBufferHandle ArgBuffer, std::uint64_t Offset,
	FRHIBufferHandle CountBuffer, std::uint64_t CountOffset, std::uint32_t MaxDrawCount,
	std::uint32_t Stride)
{
	if (!CanRecord() || MaxDrawCount == 0)
	{
		return;
	}
	if (!Context.Capabilities().bDrawIndirectCount
		|| (MaxDrawCount > 1 && !Context.Capabilities().bMultiDrawIndirect)
		|| MaxDrawCount > Context.Capabilities().MaxIndirectDrawCount)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DrawIndexedIndirectCount requires the Vulkan 1.2 drawIndirectCount feature");
		return Fail(ERHIRecordingError::Unsupported);
	}

	FVulkanBuffer ArgResolved;
	FVulkanBuffer CountResolved;
	if (!Resources.GetBuffer(ArgBuffer, ArgResolved)
		|| !Resources.GetBuffer(CountBuffer, CountResolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DrawIndexedIndirectCount referenced a stale buffer handle");
		return Fail();
	}
	const std::uint32_t EffectiveStride = (Stride == 0)
		? static_cast<std::uint32_t>(sizeof(FRHIDrawIndexedIndirectCommand))
		: Stride;
	// `MaxDrawCount` is the CEILING the device may read: the whole `MaxDrawCount * Stride` span has to
	// be in the argument buffer, the count itself is one 4-byte word in the count buffer, and the
	// stride must be a multiple of 4. The GPU's own count is clamped by the hardware, never by us.
	const std::uint64_t LastCommandEnd =
		static_cast<std::uint64_t>(MaxDrawCount - 1u) * EffectiveStride
		+ sizeof(FRHIDrawIndexedIndirectCommand);
	if ((EffectiveStride % 4u) != 0u || EffectiveStride < sizeof(FRHIDrawIndexedIndirectCommand)
		|| (Offset % 4u) != 0u || (CountOffset % 4u) != 0u
		|| !HasFlag(ArgResolved.Usage, ERHIBufferUsage::Indirect)
		|| !HasFlag(CountResolved.Usage, ERHIBufferUsage::Indirect)
		|| Offset > ArgResolved.Size || LastCommandEnd > ArgResolved.Size - Offset
		|| CountOffset > CountResolved.Size || sizeof(std::uint32_t) > CountResolved.Size - CountOffset)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DrawIndexedIndirectCount(Offset={}, MaxDrawCount={}, Stride={}, CountOffset={}) does not "
			"fit the {}/{} byte buffers",
			Offset, MaxDrawCount, EffectiveStride, CountOffset, ArgResolved.Size, CountResolved.Size);
		return Fail();
	}
	if (!PrepareDrawOrDispatch(VK_PIPELINE_BIND_POINT_GRAPHICS, true)) return;
	vkCmdDrawIndexedIndirectCount(CommandBuffer, ArgResolved.Buffer, Offset, CountResolved.Buffer,
		CountOffset, MaxDrawCount, EffectiveStride);
}

// ── Pool manager ───────────────────────────────────────────────────────────────────────────

FVulkanCommandListManager::~FVulkanCommandListManager()
{
	Shutdown();
}

void FVulkanCommandListManager::Initialize(FVulkanContext& InContext,
	FVulkanResourceManager& InResources, std::size_t InFramesInFlight,
	std::size_t InParallelWorkerSlots)
{
	Shutdown();

	Context         = &InContext;
	Resources       = &InResources;
	FramesInFlight  = (std::max)(std::size_t{ 1 }, InFramesInFlight);
	WorkerSlots     = (std::max)(std::size_t{ 1 }, InParallelWorkerSlots);

	Buckets.resize(FramesInFlight * WorkerSlots);
	SlotGenerations.assign(FramesInFlight, 0);

	const VkDevice Device = Context->GetDevice();

	for (std::size_t Slot = 0; Slot < FramesInFlight; ++Slot)
	{
		for (std::size_t Worker = 0; Worker < WorkerSlots; ++Worker)
		{
			FWorkerCommandBucket& Bucket = Buckets[Slot * WorkerSlots + Worker];

			VkCommandPoolCreateInfo PoolInfo{};
			PoolInfo.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
			PoolInfo.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
			PoolInfo.queueFamilyIndex = Context->GetGraphicsFamily();

			if (vkCreateCommandPool(Device, &PoolInfo, nullptr, &Bucket.CommandPool) != VK_SUCCESS)
			{
				MAHO_LOG_ERROR("RHI.CommandList", "vkCreateCommandPool failed for slot {} worker {}",
					Slot, Worker);
				Bucket.CommandPool = VK_NULL_HANDLE;
			}
		}
	}

	MAHO_LOG_INFO("RHI.CommandList", "recording buckets ready ({} slots x {} workers = {} pools)",
		FramesInFlight, WorkerSlots, Buckets.size());
}

void FVulkanCommandListManager::Shutdown()
{
	// The async bucket first: its pool and lists are host objects that reference the device, and a
	// manager torn down without `DestroyAsyncComputeObjects` must not leak them.
	ShutdownAsync();

	if (Context != nullptr && Context->GetDevice() != VK_NULL_HANDLE)
	{
		const VkDevice Device = Context->GetDevice();
		for (FWorkerCommandBucket& Bucket : Buckets)
		{
			Bucket.Lists.clear();
			for (VkDescriptorPool Pool : Bucket.RetiredPools)
			{
				if (Pool != VK_NULL_HANDLE)
				{
					vkDestroyDescriptorPool(Device, Pool, nullptr);
				}
			}
			Bucket.RetiredPools.clear();
			if (Bucket.DescriptorPool != VK_NULL_HANDLE)
			{
				vkDestroyDescriptorPool(Device, Bucket.DescriptorPool, nullptr);
			}
			Bucket.DescriptorPool = VK_NULL_HANDLE;
			if (Bucket.CommandPool != VK_NULL_HANDLE)
			{
				vkDestroyCommandPool(Device, Bucket.CommandPool, nullptr);
			}
			Bucket.CommandPool   = VK_NULL_HANDLE;
			Bucket.TimestampQueryPool = VK_NULL_HANDLE;
			Bucket.TimestampHighWater = nullptr;
			Bucket.NextFreeIndex = 0;
		}
	}

	Buckets.clear();
	SlotGenerations.clear();
	Context         = nullptr;
	Resources       = nullptr;
	FramesInFlight  = 0;
	WorkerSlots     = 0;
}

void FVulkanCommandListManager::ReleaseSlotReferences(std::size_t Slot) noexcept
{
	if (Slot >= FramesInFlight) { return; }
	const auto Release = [](FWorkerCommandBucket& Bucket)
	{
		for (std::size_t I = 0; I < Bucket.NextFreeIndex; ++I)
		{
			Bucket.Lists[I]->ReleaseReferences();
		}
	};
	for (std::size_t Worker = 0; Worker < WorkerSlots; ++Worker)
	{
		const auto Index = Slot * WorkerSlots + Worker;
		Release(Buckets[Index]);
		if (Index < AsyncSlotBuckets.size()) { Release(AsyncSlotBuckets[Index]); }
	}
}

VkResult FVulkanCommandListManager::BeginFrameSlot(std::size_t Slot)
{
	if (Context == nullptr || Slot >= FramesInFlight)
	{
		return VK_ERROR_INITIALIZATION_FAILED;
	}

	ReleaseSlotReferences(Slot);
	SlotGenerations[Slot] = NextGeneration();

	const VkDevice Device = Context->GetDevice();

	for (std::size_t Worker = 0; Worker < WorkerSlots; ++Worker)
	{
		FWorkerCommandBucket& Bucket = Buckets[Slot * WorkerSlots + Worker];
		if (Bucket.CommandPool != VK_NULL_HANDLE)
		{
			if (const VkResult Result = vkResetCommandPool(Device, Bucket.CommandPool, 0); Result != VK_SUCCESS)			{				return Result;			}
		}

		if (Bucket.DescriptorPool != VK_NULL_HANDLE)
		{
			if (const VkResult Result = vkResetDescriptorPool(Device, Bucket.DescriptorPool, 0); Result != VK_SUCCESS)			{				return Result;			}
		}
		for (VkDescriptorPool Pool : Bucket.RetiredPools)
		{
			if (Pool != VK_NULL_HANDLE)
			{
				vkDestroyDescriptorPool(Device, Pool, nullptr);
			}
		}
		Bucket.RetiredPools.clear();
		Bucket.NextFreeIndex = 0;
	}

	if (Slot < AsyncSlotGenerations.size())
	{
		AsyncSlotGenerations[Slot] = SlotGenerations[Slot];
		for (std::size_t Worker = 0; Worker < WorkerSlots; ++Worker)
		{
			FWorkerCommandBucket& AsyncSlot = AsyncSlotBuckets[Slot * WorkerSlots + Worker];
			if (AsyncSlot.CommandPool != VK_NULL_HANDLE)
			{
				if (const VkResult Result = vkResetCommandPool(Device, AsyncSlot.CommandPool, 0); Result != VK_SUCCESS)				{					return Result;				}
			}
			if (AsyncSlot.DescriptorPool != VK_NULL_HANDLE)
			{
				if (const VkResult Result = vkResetDescriptorPool(Device, AsyncSlot.DescriptorPool, 0); Result != VK_SUCCESS)				{					return Result;				}
			}
			for (VkDescriptorPool Pool : AsyncSlot.RetiredPools)
			{
				if (Pool != VK_NULL_HANDLE)
				{
					vkDestroyDescriptorPool(Device, Pool, nullptr);
				}
			}
			AsyncSlot.RetiredPools.clear();
			AsyncSlot.NextFreeIndex = 0;
		}
	}
	return VK_SUCCESS;
}

IRHICommandList* FVulkanCommandListManager::Acquire(std::size_t Slot,
	std::size_t ParallelWorkerSlot)
{
	if (Context == nullptr || Slot >= FramesInFlight || ParallelWorkerSlot >= WorkerSlots
		|| SlotGenerations[Slot] == 0)
	{
		return nullptr;
	}

	const std::size_t Worker = ParallelWorkerSlot;
	FWorkerCommandBucket& Bucket = Buckets[Slot * WorkerSlots + Worker];

	if (Bucket.NextFreeIndex >= Bucket.Lists.size())
	{
		const std::size_t LocalIndex = Bucket.Lists.size();
		if (LocalIndex > KLocalMask)
		{
			MAHO_LOG_ERROR("RHI.CommandList", "worker bucket exceeded {} command lists", KLocalMask);
			return nullptr;
		}
		if (Bucket.CommandPool == VK_NULL_HANDLE)
		{
			return nullptr;
		}

		VkCommandBufferAllocateInfo AllocateInfo{};
		AllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		AllocateInfo.commandPool        = Bucket.CommandPool;
		AllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		AllocateInfo.commandBufferCount = 1;

		VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
		if (vkAllocateCommandBuffers(Context->GetDevice(), &AllocateInfo, &CommandBuffer)
			!= VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.CommandList", "vkAllocateCommandBuffers failed");
			return nullptr;
		}

		const std::uint32_t EncodedIndex = (static_cast<std::uint32_t>(Slot) << KSlotShift)
			| (static_cast<std::uint32_t>(Worker) << KWorkerShift)
			| static_cast<std::uint32_t>(LocalIndex);
		const FRHICommandListHandle Handle{ EncodedIndex, SlotGenerations[Slot] };

		try
		{
			Bucket.Lists.push_back(std::make_unique<FVulkanCommandList>(*Context, *Resources,
				Bucket, CommandBuffer, Handle));
		}
		catch (...)
		{
			vkFreeCommandBuffers(Context->GetDevice(), Bucket.CommandPool, 1, &CommandBuffer);
			return nullptr;
		}
	}

	FVulkanCommandList& Acquired = *Bucket.Lists[Bucket.NextFreeIndex++];
	Acquired.RefreshGeneration(SlotGenerations[Slot]);
	return &Acquired;
}

void FVulkanCommandListManager::SetTimestampPools(std::span<const VkQueryPool> Pools)
{
	for (std::size_t Slot = 0; Slot < FramesInFlight && Slot < Pools.size(); ++Slot)
	{
		for (std::size_t Worker = 0; Worker < WorkerSlots; ++Worker)
		{
			Buckets[Slot * WorkerSlots + Worker].TimestampQueryPool = Pools[Slot];
		}
	}
}

void FVulkanCommandListManager::SetTimestampHighWater(
	std::span<std::atomic<std::uint32_t>*> Counters)
{
	for (std::size_t Slot = 0; Slot < FramesInFlight && Slot < Counters.size(); ++Slot)
	{
		for (std::size_t Worker = 0; Worker < WorkerSlots; ++Worker)
		{
			Buckets[Slot * WorkerSlots + Worker].TimestampHighWater = Counters[Slot];
		}
	}
}

VkCommandBuffer FCommandListSubmission::Reserve(FVulkanCommandList& List) noexcept
{
	if (!List.IsExecutable() || List.CommandBuffer == VK_NULL_HANDLE) return VK_NULL_HANDLE;
	List.bConsumed = true;
	List.NextReserved = Head;
	Head = &List;
	return List.CommandBuffer;
}

FCommandListSubmission::~FCommandListSubmission() noexcept
{
	while (Head)
	{
		auto* List = Head;
		Head = List->NextReserved;
		List->NextReserved = nullptr;
		List->bConsumed = bCommitted;
	}
}

bool FVulkanCommandListManager::Resolve(FRHICommandListHandle Handle, std::size_t Slot,
	VkCommandBuffer& OutCommandBuffer, FCommandListSubmission& Submission) const
{
	OutCommandBuffer = VK_NULL_HANDLE;
	if (Context == nullptr || Slot >= FramesInFlight || Handle.Generation == 0)
	{
		return false;
	}
	if (SlotGenerations[Slot] != Handle.Generation)
	{
		return false;
	}

	const std::uint32_t EncodedSlot   = (Handle.Index >> KSlotShift) & 0xFFu;
	const std::uint32_t EncodedWorker = (Handle.Index >> KWorkerShift) & 0xFFFu;
	const std::uint32_t LocalIndex    = Handle.Index & KLocalMask;
	if (EncodedSlot != Slot || EncodedWorker >= WorkerSlots)
	{
		return false;
	}

	const FWorkerCommandBucket& Bucket = Buckets[Slot * WorkerSlots + EncodedWorker];
	if (LocalIndex >= Bucket.NextFreeIndex)
	{
		return false;
	}

	OutCommandBuffer = Submission.Reserve(*Bucket.Lists[LocalIndex]);
	return OutCommandBuffer != VK_NULL_HANDLE;
}

// ── Async-compute recording bucket (Wave 2C / W2C.3) ──────────────────────────────────────

bool FVulkanCommandListManager::InitializeAsync()
{
	if (Context == nullptr)
	{
		return false;
	}
	if (!AsyncSlotBuckets.empty())
	{
		return true; // idempotent: the pool is created once for the device's lifetime
	}

	const VkDevice Device = Context->GetDevice();
	if (Device == VK_NULL_HANDLE)
	{
		return false;
	}

	// Standalone submission is independent of frame batch support.
	try { FreeStandalone.reserve(KLocalMask + 1u); }
	catch (...) { return false; }
	FailedStandalone.store(false, std::memory_order_relaxed);
	if (!Context->Capabilities().bSupportsAsyncComputeBatches) { return true; }

	VkCommandPoolCreateInfo PoolInfo{};
	PoolInfo.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	PoolInfo.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	PoolInfo.queueFamilyIndex = Context->GetComputeFamily();
	AsyncSlotBuckets.resize(FramesInFlight * WorkerSlots);
	AsyncSlotGenerations.assign(FramesInFlight, 0u);
	for (std::size_t Slot = 0; Slot < FramesInFlight; ++Slot)
	{
		for (std::size_t Worker = 0; Worker < WorkerSlots; ++Worker)
		{
			FWorkerCommandBucket& Bucket = AsyncSlotBuckets[Slot * WorkerSlots + Worker];
			if (vkCreateCommandPool(Device, &PoolInfo, nullptr, &Bucket.CommandPool) != VK_SUCCESS)
			{
				Bucket.CommandPool = VK_NULL_HANDLE;
				MAHO_LOG_ERROR("RHI.CommandList",
					"async-compute vkCreateCommandPool(slot {}, worker {}, family {}) failed", Slot, Worker,
					Context->GetComputeFamily());
				ShutdownAsync();
				return false;
			}
			Bucket.NextFreeIndex = 0;
		}
	}

	MAHO_LOG_INFO("RHI.CommandList",
		"async-compute recording pools ready ({} slots x {} workers, queue family {})",
		FramesInFlight, WorkerSlots, Context->GetComputeFamily());
	return true;
}

void FVulkanCommandListManager::ShutdownAsync()
{
	if (Context != nullptr && Context->GetDevice() != VK_NULL_HANDLE)
	{
		const VkDevice Device = Context->GetDevice();
		const auto DestroyBucket = [Device](FWorkerCommandBucket& Bucket)
		{
			Bucket.Lists.clear();
			for (VkDescriptorPool Pool : Bucket.RetiredPools)
			{
				if (Pool != VK_NULL_HANDLE)
				{
					vkDestroyDescriptorPool(Device, Pool, nullptr);
				}
			}
			Bucket.RetiredPools.clear();
			if (Bucket.DescriptorPool != VK_NULL_HANDLE)
			{
				vkDestroyDescriptorPool(Device, Bucket.DescriptorPool, nullptr);
			}
			Bucket.DescriptorPool = VK_NULL_HANDLE;
			if (Bucket.CommandPool != VK_NULL_HANDLE)
			{
				vkDestroyCommandPool(Device, Bucket.CommandPool, nullptr);
			}
			Bucket.CommandPool = VK_NULL_HANDLE;
			Bucket.NextFreeIndex = 0;
		};
		for (FWorkerCommandBucket& Bucket : AsyncSlotBuckets)
		{
			DestroyBucket(Bucket);
		}
		for (auto& Bucket : Standalone) { DestroyBucket(*Bucket); }
	}
	AsyncSlotBuckets.clear();
	AsyncSlotGenerations.clear();
	Standalone.clear();
	FreeStandalone.clear();
}

bool FVulkanCommandListManager::DiscardAsync(FRHICommandListHandle Handle) noexcept
{
	const auto Index = Handle.Index & KLocalMask;
	if (Index >= Standalone.size()) { return false; }
	const auto& Bucket = *Standalone[Index];
	const auto& List = *Bucket.Lists.front();
	// The full handle comparison includes the standalone tag, worker and generation.
	// Reserve marks a list consumed even while submission preflight is in progress.
	if (!Bucket.NextFreeIndex || List.GetHandle() != Handle || List.bConsumed) { return false; }
	CompleteAsync(Handle);
	return true;
}

void FVulkanCommandListManager::CompleteAsync(FRHICommandListHandle Handle) noexcept
{
	const auto Index = Handle.Index & KLocalMask;
	if (Index >= Standalone.size()) { return; }
	auto& Bucket = *Standalone[Index];
	auto& List = *Bucket.Lists.front();
	if (!Bucket.NextFreeIndex || List.GetHandle() != Handle) { return; }

	// Reset the native pool at the next acquisition. A discarded recording has
	// never been submitted, so no fence, End or device wait is needed here.
	List.ReleaseReferences();
	List.bFailedStandalone.store(false, std::memory_order_relaxed);
	List.bConsumed = true;
	List.bRecording = List.bRendering = List.bEnded = false;
	Bucket.NextFreeIndex = 0;
	FreeStandalone.push_back(Index); // reserved through the full encoded limit
}

IRHICommandList* FVulkanCommandListManager::AcquireAsync()
{
	if (!Context || !Resources) { return nullptr; }
	if (FailedStandalone.exchange(false, std::memory_order_acquire))
	{
		// Only failed recording needs a search. Normal completion is O(1).
		for (auto& Bucket : Standalone)
		{
			auto& Cmd = *Bucket->Lists.front();
			if (Cmd.bFailedStandalone.exchange(false, std::memory_order_acquire))
			{
				CompleteAsync(Cmd.GetHandle());
			}
		}
	}

	const auto Device = Context->GetDevice();
	const bool Reuse = !FreeStandalone.empty();
	const auto Index = Reuse ? FreeStandalone.back() : static_cast<std::uint32_t>(Standalone.size());
	if (Index > KLocalMask) { return nullptr; }
	const FRHICommandListHandle Handle{(KAsyncSlotSentinel << KSlotShift) | Index, NextGeneration()};
	if (!Reuse)
	{
		std::unique_ptr<FWorkerCommandBucket> Bucket;
		try { Bucket = std::make_unique<FWorkerCommandBucket>(); }
		catch (...) { return nullptr; }
		VkCommandPoolCreateInfo Pool{};
		Pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		Pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		Pool.queueFamilyIndex = Context->GetComputeFamily();
		if (vkCreateCommandPool(Device, &Pool, nullptr, &Bucket->CommandPool) != VK_SUCCESS) { return nullptr; }
		VkCommandBufferAllocateInfo Info{};
		Info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		Info.commandPool = Bucket->CommandPool;
		Info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		Info.commandBufferCount = 1;
		VkCommandBuffer Native{};
		if (vkAllocateCommandBuffers(Device, &Info, &Native) != VK_SUCCESS)
		{
			vkDestroyCommandPool(Device, Bucket->CommandPool, nullptr);
			return nullptr;
		}
		try
		{
			Bucket->Lists.push_back(std::make_unique<FVulkanCommandList>(*Context, *Resources,
				*Bucket, Native, Handle, Context->HasDedicatedComputeQueue(), &FailedStandalone));
			Standalone.push_back(std::move(Bucket));
		}
		catch (...)
		{
			vkDestroyCommandPool(Device, Info.commandPool, nullptr);
			return nullptr;
		}
	}
	else
	{
		auto& Bucket = *Standalone[Index];
		if (!Context->CheckExecution(vkResetCommandPool(Device, Bucket.CommandPool, 0))) { return nullptr; }
		if (Bucket.DescriptorPool &&
			!Context->CheckExecution(vkResetDescriptorPool(Device, Bucket.DescriptorPool, 0))) { return nullptr; }
		for (auto Pool : Bucket.RetiredPools) { vkDestroyDescriptorPool(Device, Pool, nullptr); }
		Bucket.RetiredPools.clear();
		FreeStandalone.pop_back();
	}
	auto& Bucket = *Standalone[Index];
	Bucket.NextFreeIndex = 1;
	auto& List = *Bucket.Lists.front();
	List.RefreshGeneration(Handle.Generation);
	return &List;
}

IRHICommandList* FVulkanCommandListManager::AcquireAsyncForWorker(std::size_t Slot,
	std::size_t ParallelWorkerSlot)
{
	if (Context == nullptr || Slot >= FramesInFlight || Slot >= AsyncSlotGenerations.size()
		|| ParallelWorkerSlot >= WorkerSlots)
	{
		return nullptr;
	}

	const std::size_t Worker = ParallelWorkerSlot;
	FWorkerCommandBucket& Bucket = AsyncSlotBuckets[Slot * WorkerSlots + Worker];
	const std::uint32_t   Gen    = AsyncSlotGenerations[Slot];
	if (Bucket.CommandPool == VK_NULL_HANDLE || Gen == 0)
	{
		return nullptr;
	}

	if (Bucket.NextFreeIndex >= Bucket.Lists.size())
	{
		const std::size_t LocalIndex = Bucket.Lists.size();
		if (LocalIndex > KLocalMask)
		{
			MAHO_LOG_ERROR("RHI.CommandList", "async worker bucket exceeded {} command lists", KLocalMask);
			return nullptr;
		}

		VkCommandBufferAllocateInfo AllocateInfo{};
		AllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		AllocateInfo.commandPool        = Bucket.CommandPool;
		AllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		AllocateInfo.commandBufferCount = 1;

		VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
		if (vkAllocateCommandBuffers(Context->GetDevice(), &AllocateInfo, &CommandBuffer) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.CommandList", "async worker vkAllocateCommandBuffers failed");
			return nullptr;
		}

		const std::uint32_t SlotByte = static_cast<std::uint32_t>(KAsyncPerSlotBase + Slot);
		const std::uint32_t EncodedIndex = (SlotByte << KSlotShift)
			| (static_cast<std::uint32_t>(Worker) << KWorkerShift)
			| static_cast<std::uint32_t>(LocalIndex);
		const FRHICommandListHandle Handle{ EncodedIndex, Gen };

		try
		{
			Bucket.Lists.push_back(std::make_unique<FVulkanCommandList>(*Context, *Resources,
				Bucket, CommandBuffer, Handle, Context->HasDedicatedComputeQueue()));
		}
		catch (...)
		{
			vkFreeCommandBuffers(Context->GetDevice(), Bucket.CommandPool, 1, &CommandBuffer);
			return nullptr;
		}
	}

	FVulkanCommandList& Acquired = *Bucket.Lists[Bucket.NextFreeIndex++];
	Acquired.RefreshGeneration(Gen);
	return &Acquired;
}

bool FVulkanCommandListManager::ResolveAsync(FRHICommandListHandle Handle,
	VkCommandBuffer& OutCommandBuffer, FCommandListSubmission& Submission, std::size_t ExpectedSlot) const
{
	OutCommandBuffer = VK_NULL_HANDLE;
	if (Context == nullptr || Handle.Generation == 0)
	{
		return false;
	}

	const std::uint32_t EncodedSlot   = (Handle.Index >> KSlotShift) & 0xFFu;
	const std::uint32_t EncodedWorker = (Handle.Index >> KWorkerShift) & 0xFFFu;
	const std::uint32_t LocalIndex    = Handle.Index & KLocalMask;

	if (EncodedSlot == KAsyncSlotSentinel)
	{
		if (ExpectedSlot != SIZE_MAX || EncodedWorker != 0 || LocalIndex >= Standalone.size()) { return false; }
		const auto& Bucket = *Standalone[LocalIndex];
		if (!Bucket.NextFreeIndex || Bucket.Lists.front()->GetHandle() != Handle) { return false; }
		OutCommandBuffer = Submission.Reserve(*Bucket.Lists.front());
		return OutCommandBuffer != VK_NULL_HANDLE;
	}

	if (EncodedSlot >= KAsyncPerSlotBase)
	{
		const std::size_t Slot = static_cast<std::size_t>(EncodedSlot - KAsyncPerSlotBase);
		if (Slot != ExpectedSlot || Slot >= FramesInFlight || Slot >= AsyncSlotGenerations.size()
			|| EncodedWorker >= WorkerSlots
			|| AsyncSlotGenerations[Slot] == 0 || Handle.Generation != AsyncSlotGenerations[Slot])
		{
			return false;
		}
		const FWorkerCommandBucket& Bucket = AsyncSlotBuckets[Slot * WorkerSlots + EncodedWorker];
		if (LocalIndex >= Bucket.NextFreeIndex)
		{
			return false;
		}
		OutCommandBuffer = Submission.Reserve(*Bucket.Lists[LocalIndex]);
		return OutCommandBuffer != VK_NULL_HANDLE;
	}

	return false;
}

} // namespace Maho::RHI
