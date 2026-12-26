// Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Command-list recording and the `PerSlot x PerWorker` pool manager.

#include "VulkanCommandList.h"

#include "VulkanContext.h"

#include <Core/Diagnostics/Fatal.h>
#include "VulkanLog.h"

#include <algorithm>
#include <array>
#include <cmath>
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

bool SupportsState(const FVulkanTexture& Texture, ERHITextureState State) noexcept
{
	using T = ERHITextureState;
	using U = ERHITextureUsage;
	switch (State)
	{
	case T::ColorAttachment:       return HasFlag(Texture.Usage, U::ColorAttachment);
	case T::DepthStencilAttachment:
	case T::DepthReadOnly:         return HasFlag(Texture.Usage, U::DepthStencilAttachment);
	case T::ShaderRead:            return HasFlag(Texture.Usage, U::Sampled);
	case T::TransferSrc:           return HasFlag(Texture.Usage, U::TransferSrc);
	case T::TransferDst:           return HasFlag(Texture.Usage, U::TransferDst);
	case T::StorageWrite:          return HasFlag(Texture.Usage, U::Storage);
	case T::Present:               return Texture.bExternalSwapchain;
	default:                       return false;
	}
}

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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "recording referenced a stale texture handle ("
			<< Texture.Index << "/" << Texture.Generation << ")");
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

	// Reuse is guarded by the owner pool's slot fence or independent completion.
	// The pool was reset before this list was handed out.
	if (vkBeginCommandBuffer(CommandBuffer, &BeginInfo) != VK_SUCCESS)
	{
		MAHO_RHI_LOG(Error, "RHI.CommandList", "vkBeginCommandBuffer failed");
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
	if (bRendering || bIntervalOpen)
	{
		Fail(ERHIRecordingError::InvalidState);
		bRecording = false;
		FinalizeFailure();
		return;
	}
	if (vkEndCommandBuffer(CommandBuffer) != VK_SUCCESS)
	{
		MAHO_RHI_LOG(Error, "RHI.CommandList", "vkEndCommandBuffer failed");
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

	if (bRendering || (OldState != ERHITextureState::Undefined && !SupportsState(Resolved, OldState))
		|| !SupportsState(Resolved, NewState)) return Fail();
	if (bComputeOnlyQueue && !CanUseOnCompute(Resolved.Usage))
		return Fail(ERHIRecordingError::InvalidState);
	RecordImageBarrier(CommandBuffer, Resolved.Image, Resolved.Aspect, OldState, NewState,
		0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS, bComputeOnlyQueue,
		&Context.DynamicFunctions(), Resolved.bExternalSwapchain && OldState == ERHITextureState::Undefined
			? VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT : 0, Resolved.Usage);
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

	const auto& Limits = Context.Support().Limits;
	if (!Info.RenderArea.Width || !Info.RenderArea.Height
		|| Info.RenderArea.Width > Limits.maxFramebufferWidth || Info.RenderArea.Height > Limits.maxFramebufferHeight)
		return Fail();
	ActiveDepth = VK_NULL_HANDLE;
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
			MAHO_RHI_LOG(Error, "RHI.CommandList", "BeginRendering exceeds "
				<< KMaxColorAttachments << " color attachments");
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
			MAHO_RHI_LOG(Error, "RHI.CommandList",
				"BeginRendering color attachment invalid subresource (mip="
				<< Attachment.MipLevel << ", layer=" << Attachment.ArrayLayer << ")");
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
				MAHO_RHI_LOG(Error, "RHI.CommandList",
					"BeginRendering resolve attachment invalid subresource (mip="
					<< Attachment.ResolveMipLevel << ", layer="
					<< Attachment.ResolveArrayLayer << ")");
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
			MAHO_RHI_LOG(Error, "RHI.CommandList",
				"BeginRendering depth attachment invalid subresource (mip="
				<< Info.DepthAttachment->MipLevel << ", layer="
				<< Info.DepthAttachment->ArrayLayer << ")");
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
		ActiveDepth = Resolved.Image;
		const auto& Depth = *Info.DepthAttachment;
		if (Depth.LoadOp == ERHILoadOp::Clear && !(Depth.ClearDepth >= 0.0f && Depth.ClearDepth <= 1.0f))
			return Fail();
		if (bDepthReadOnly)
		{
			if (Depth.LoadOp == ERHILoadOp::Clear
				|| (HasStencilAspect(Resolved.Format) && Depth.StencilLoadOp == ERHILoadOp::Clear))
				return Fail();
			// Neither STORE (writes) nor DONT_CARE (discards) preserves read-only
			// semantics. Dynamic rendering provides STORE_OP_NONE, as does core 1.3.
			if (!Context.DynamicFunctions().bUseDynamicRendering && Context.GetApiVersion() < VK_API_VERSION_1_3)
				return Fail(ERHIRecordingError::Unsupported);
		}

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

	ActiveAttachments = { ColorFormats, DepthFormat, PassSamples };
	bReadOnlyDepth = bDepthReadOnly;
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
		RPKey.DepthStoreOp   = bHasDepth ? DepthAttachment.storeOp : VK_ATTACHMENT_STORE_OP_DONT_CARE;
		RPKey.StencilLoadOp  = bHasStencil ? StencilAttachment.loadOp : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		RPKey.StencilStoreOp = bHasStencil ? StencilAttachment.storeOp : VK_ATTACHMENT_STORE_OP_DONT_CARE;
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
			MAHO_RHI_LOG(Error, "RHI.CommandList", "BeginRendering fallback failed to obtain VkRenderPass");
			return Fail(ERHIRecordingError::BackendFailure);
		}
		FBKey.RenderPass = RP;
		const VkFramebuffer FB = Resources.Owner.GetOrCreateFramebuffer(FBKey);
		if (FB == VK_NULL_HANDLE)
		{
			MAHO_RHI_LOG(Error, "RHI.CommandList", "BeginRendering fallback failed to obtain VkFramebuffer");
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
	const auto& Limits = Context.Support().Limits;
	const auto InBounds = [&](float Value)
	{
		return std::isfinite(Value) && Value >= Limits.viewportBoundsRange[0]
			&& Value <= Limits.viewportBoundsRange[1];
	};
	if (bComputeOnlyQueue || !(Width > 0.0f) || Height == 0.0f
		|| Width > static_cast<float>(Limits.maxViewportDimensions[0])
		|| std::abs(Height) > static_cast<float>(Limits.maxViewportDimensions[1])
		|| !InBounds(X) || !InBounds(X + Width) || !InBounds(Y) || !InBounds(Y + Height)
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "BindPipeline referenced a stale pipeline handle ("
			<< Pipeline.Index << "/" << Pipeline.Generation << ")");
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "BindComputePipeline referenced a stale compute handle ("
			<< Pipeline.Index << "/" << Pipeline.Generation << ")");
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "BindVertexBuffer referenced a stale buffer handle");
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "BindIndexBuffer referenced a stale buffer handle");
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "BindUniformBuffer binding "
			<< Binding << " is outside the bound pipeline layout");
		return Fail();
	}

	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(Buffer, Resolved))
	{
		MAHO_RHI_LOG(Error, "RHI.CommandList", "BindUniformBuffer referenced a stale buffer handle");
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "BindSampledTexture slot "
			<< Binding << " is outside the bound pipeline layout");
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "BindSampledTexture slot "
			<< Binding << " requires a texture created with ERHITextureUsage::Sampled");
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "PushConstants referenced a stale pipeline handle");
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
	if (bRendering)
	{
		if (ActiveAttachments != BoundPipeline.Attachments || (bReadOnlyDepth && BoundPipeline.bWritesDepthStencil))
		{
			Fail(ERHIRecordingError::InvalidState);
			return false;
		}
		if (ActiveDepth && !bReadOnlyDepth)
		{
			for (std::uint32_t I = 0; I < BoundPipeline.SampledTextureBindingCount; ++I)
			{
				if (PendingSampledTextures[I].Texture.Image == ActiveDepth)
				{
					Fail(ERHIRecordingError::InvalidState);
					return false;
				}
			}
		}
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "transient descriptor pool allocation failed");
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
		ImageInfos[Slot].imageLayout = SampledLayout(Pending.Texture.Usage);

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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "BindStorageBuffer slot "
			<< Binding << " is outside the bound pipeline layout");
		return Fail();
	}

	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(Buffer, Resolved))
	{
		MAHO_RHI_LOG(Error, "RHI.CommandList", "BindStorageBuffer referenced a stale buffer handle");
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "BindStorageTexture slot "
			<< Binding << " is outside the bound pipeline layout");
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "BindStorageTexture slot "
			<< Binding << " requires a texture created with ERHITextureUsage::Storage");
		return Fail();
	}
	if (MipLevel >= Resolved.MipLevels)
	{
		MAHO_RHI_LOG(Error, "RHI.CommandList", "BindStorageTextureMip mip "
			<< MipLevel << " out of range (texture has " << Resolved.MipLevels << ")");
		return Fail();
	}
	// A storage descriptor may not reference a view with `levelCount > 1`. The per-level views exist for
	// exactly the `Storage && MipLevels > 1` textures, so a missing one here is a real creation failure
	// (reported by `CreateTexture`) rather than something to paper over with the full-mip view.
	if (Resolved.GetStorageView(MipLevel) == VK_NULL_HANDLE)
	{
		MAHO_RHI_LOG(Error, "RHI.CommandList", "BindStorageTextureMip has no single-level view for mip "
			<< MipLevel << " of texture " << Texture.Index << "/" << Texture.Generation);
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "PushComputeConstants referenced a stale compute handle");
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "DispatchIndirect referenced a stale buffer handle");
		return Fail();
	}
	// Vulkan requires the indirect offset to be 4-byte aligned AND the whole command struct to be in
	// range: both are checked here, so a bad caller is a logged rejection instead of a device fault.
	if ((Offset % 4u) != 0u || !HasFlag(Resolved.Usage, ERHIBufferUsage::Indirect)
		|| Offset > Resolved.Size || sizeof(FRHIDispatchIndirectCommand) > Resolved.Size - Offset)
	{
		MAHO_RHI_LOG(Error, "RHI.CommandList", "DispatchIndirect offset "
			<< Offset << " is misaligned or exceeds buffer size " << Resolved.Size);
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "MemoryAliasingBarrier must be called outside a render pass");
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "BufferBarrier referenced a stale buffer handle");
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "CopyBuffer referenced a stale buffer handle");
		return Fail();
	}
	if (bRendering || SrcOffset > Source.Size || SizeBytes > Source.Size - SrcOffset
		|| DstOffset > Destination.Size || SizeBytes > Destination.Size - DstOffset
		|| !HasFlag(Source.Usage, ERHIBufferUsage::TransferSrc)
		|| !HasFlag(Destination.Usage, ERHIBufferUsage::TransferDst))
	{
		MAHO_RHI_LOG(Error, "RHI.CommandList", "CopyBuffer range overflow (" << SizeBytes << " bytes at "
			<< SrcOffset << "/" << DstOffset << ")");
		return Fail();
	}

	if (Source.Buffer == Destination.Buffer
		|| (Source.HeapLifetime && Source.HeapLifetime == Destination.HeapLifetime))
	{
		const auto A = Source.HeapOffset + SrcOffset;
		const auto B = Destination.HeapOffset + DstOffset;
		if ((A > B ? A - B : B - A) < SizeBytes) return Fail();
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
	if (!CanRecord() || SizeBytes == 0) return;
	if (bRendering)
	{
		MAHO_RHI_LOG(Error, "RHI.CommandList", "FillBuffer must be called outside a render pass");
		return Fail(ERHIRecordingError::InvalidState);
	}

	FVulkanBuffer Destination;
	if (!Resources.GetBuffer(Dst, Destination))
	{
		MAHO_RHI_LOG(Error, "RHI.CommandList", "FillBuffer referenced a stale buffer handle");
		return Fail();
	}
	// `vkCmdFillBuffer` requires BOTH the offset and a non-`VK_WHOLE_SIZE` size to be 4-byte aligned;
	// a misaligned fill is a validation error at record time and undefined behaviour on the device, so
	// the contract is enforced here instead of being left to the caller.
	if ((Offset % 4u) != 0u || (SizeBytes % 4u) != 0u)
	{
		MAHO_RHI_LOG(Error, "RHI.CommandList", "FillBuffer range (" << SizeBytes << " bytes at "
			<< Offset << ") must be 4-byte aligned");
		return Fail();
	}
	if (Offset >= Destination.Size || SizeBytes > Destination.Size - Offset
		|| !HasFlag(Destination.Usage, ERHIBufferUsage::TransferDst))
	{
		MAHO_RHI_LOG(Error, "RHI.CommandList", "FillBuffer range overflow (" << SizeBytes << " bytes at "
			<< Offset << ")");
		return Fail();
	}
	vkCmdFillBuffer(CommandBuffer, Destination.Buffer, Offset, SizeBytes, Data);
}

void FVulkanCommandList::GenerateMipmaps(FRHITextureHandle Texture, ERHITextureState CurrentState,
	ERHITextureState FinalState)
{
	if (!CanRecord()) return;
	// A logical compute list stays compute-only even on a shared graphics queue.
	if (bRendering || bComputeOnlyQueue)
		return Fail(ERHIRecordingError::InvalidState);

	FVulkanTexture Resolved;
	if (!ResolveTexture(Texture, Resolved) || Resolved.Image == VK_NULL_HANDLE
		|| Resolved.Dimension != ERHITextureDimension::Texture2D || Resolved.ArrayLayers != 1
		|| Resolved.MipLevels < 2 || Resolved.SampleCount != ERHISampleCount::Count1
		|| Resolved.Aspect != VK_IMAGE_ASPECT_COLOR_BIT
		|| !HasFlag(Resolved.Usage, ERHITextureUsage::TransferSrc | ERHITextureUsage::TransferDst))
		return Fail();

	if (!SupportsState(Resolved, CurrentState) || !SupportsState(Resolved, FinalState)) return Fail();
	VkFormatProperties Props{};
	vkGetPhysicalDeviceFormatProperties(Context.GetPhysicalDevice(), Resolved.VkFormat, &Props);
	constexpr VkFormatFeatureFlags Required = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT
		| VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
	if (IsIntegerColorFormat(Resolved.Format) || IsBlockCompressedFormat(Resolved.Format)
		|| (Props.optimalTilingFeatures & Required) != Required)
		return Fail(ERHIRecordingError::Unsupported);

	const auto Barrier = [&](ERHITextureState Before, ERHITextureState After,
		std::uint32_t BaseMip, std::uint32_t Count)
	{
		(void)RecordImageBarrier(CommandBuffer, Resolved.Image, Resolved.Aspect, Before, After,
			BaseMip, Count, 0, 1, false, &Context.DynamicFunctions());
	};
	// Sequence previous uses of the lower levels in one range. Only the previous
	// level becomes a source at each step, including level zero on regeneration.
	const auto Last = Resolved.MipLevels - 1u;
	Barrier(CurrentState, ERHITextureState::TransferDst, 1, Last);
	std::uint32_t Width = Resolved.Width, Height = Resolved.Height;
	for (std::uint32_t Mip = 1; Mip <= Last; ++Mip)
	{
		Barrier(Mip == 1 ? CurrentState : ERHITextureState::TransferDst,
			ERHITextureState::TransferSrc, Mip - 1u, 1);
		VkImageBlit Blit{};
		Blit.srcSubresource = { Resolved.Aspect, Mip - 1u, 0, 1 };
		Blit.srcOffsets[1] = { static_cast<std::int32_t>(Width), static_cast<std::int32_t>(Height), 1 };
		Width = (std::max)(1u, Width / 2u);
		Height = (std::max)(1u, Height / 2u);
		Blit.dstSubresource = { Resolved.Aspect, Mip, 0, 1 };
		Blit.dstOffsets[1] = { static_cast<std::int32_t>(Width), static_cast<std::int32_t>(Height), 1 };
		vkCmdBlitImage(CommandBuffer, Resolved.Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			Resolved.Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Blit, VK_FILTER_LINEAR);
	}

	if (FinalState != ERHITextureState::TransferSrc)
		Barrier(ERHITextureState::TransferSrc, FinalState, 0, Last);
	Barrier(ERHITextureState::TransferDst, FinalState, Last, 1);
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
	if (!Source.Image || !Destination.Image || Source.Image == Destination.Image
		|| Source.Dimension != ERHITextureDimension::Texture2D || Destination.Dimension != ERHITextureDimension::Texture2D
		|| Source.Aspect != Destination.Aspect || IsIntegerColorFormat(Source.Format) != IsIntegerColorFormat(Destination.Format)
		|| (IsDepthFormat(Source.Format) && Source.Format != Destination.Format)
		|| (bLinearFilter && (IsDepthFormat(Source.Format) || IsIntegerColorFormat(Source.Format))))
		return Fail();
	VkFormatProperties SrcProps{}, DstProps{};
	vkGetPhysicalDeviceFormatProperties(Context.GetPhysicalDevice(), Source.VkFormat, &SrcProps);
	vkGetPhysicalDeviceFormatProperties(Context.GetPhysicalDevice(), Destination.VkFormat, &DstProps);
	if (!(SrcProps.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)
		|| !(DstProps.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)
		|| (bLinearFilter && !(SrcProps.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)))
		return Fail(ERHIRecordingError::Unsupported);

	// The caller owns the layouts: a blit asserts `TRANSFER_SRC_OPTIMAL` on the source and
	// `TRANSFER_DST_OPTIMAL` on the destination, and silently picking a different layout here would
	// contradict the barriers the upper layer just recorded.
	(void)RecordTextureBlit(CommandBuffer, Source.Image, Source.Aspect, Source.Width, Source.Height,
		Destination.Image, Destination.Aspect, Destination.Width, Destination.Height, bLinearFilter);
}

namespace
{

[[nodiscard]] bool MakeBufferImageCopy(const FVulkanTexture& Texture, const FVulkanBuffer& Buffer,
	const FRHITextureCopyRegion& Region, std::uint64_t BufferOffset, VkBufferImageCopy& Copy) noexcept
{
	if (!Texture.Image || !Buffer.Buffer || Texture.SampleCount != ERHISampleCount::Count1
		|| Texture.Aspect != VK_IMAGE_ASPECT_COLOR_BIT || Region.MipLevel >= Texture.MipLevels
		|| Region.LayerCount == 0 || Region.BaseArrayLayer >= Texture.ArrayLayers
		|| Region.LayerCount > Texture.ArrayLayers - Region.BaseArrayLayer)
		return false;

	const FRHIExtent3D Mip{
		(std::max)(1u, Texture.Width >> Region.MipLevel),
		(std::max)(1u, Texture.Height >> Region.MipLevel),
		(std::max)(1u, Texture.Depth >> Region.MipLevel)
	};
	const auto& Offset = Region.TextureOffset;
	auto Extent = Region.Extent;
	if (Extent.Width == 0 && Extent.Height == 0 && Extent.Depth == 0) Extent = Mip;

	const auto Fits = [](std::int32_t Start, std::uint32_t Count, std::uint32_t Limit, std::uint32_t Block)
	{
		if (Start < 0 || Count == 0 || Count > Limit) return false;
		const auto First = static_cast<std::uint32_t>(Start);
		return First <= Limit - Count && First % Block == 0 && (Count % Block == 0 || First == Limit - Count);
	};
	const auto Edge = GetFormatBlockEdge(Texture.Format);
	const auto BlockBytes = GetFormatTexelBlockBytes(Texture.Format);
	if (!Fits(Offset.X, Extent.Width, Mip.Width, Edge) || !Fits(Offset.Y, Extent.Height, Mip.Height, Edge)
		|| !Fits(Offset.Z, Extent.Depth, Mip.Depth, 1) || !BlockBytes || BufferOffset % BlockBytes != 0)
		return false;

	const auto Bytes = GetFormatLinearSize(Texture.Format, Extent.Width, Extent.Height, Extent.Depth, Region.LayerCount);
	if (!Bytes || BufferOffset > Buffer.Size || Bytes > Buffer.Size - BufferOffset) return false;

	Copy.bufferOffset = BufferOffset;
	Copy.imageSubresource = { Texture.Aspect, Region.MipLevel, Region.BaseArrayLayer, Region.LayerCount };
	Copy.imageOffset = { Offset.X, Offset.Y, Offset.Z };
	Copy.imageExtent = { Extent.Width, Extent.Height, Extent.Depth };
	return true;
}

} // namespace

void FVulkanCommandList::CopyBufferToTexture(FRHIBufferHandle Src, FRHITextureHandle Dst,
	const FRHITextureCopyRegion& Region, std::uint64_t SrcBufferOffset)
{
	if (!CanRecord()) return;
	if (bRendering) return Fail(ERHIRecordingError::InvalidState);

	FVulkanBuffer Source;
	FVulkanTexture Destination;
	VkBufferImageCopy Copy{};
	if (!Resources.GetBuffer(Src, Source) || !ResolveTexture(Dst, Destination)
		|| !HasFlag(Source.Usage, ERHIBufferUsage::TransferSrc)
		|| !HasFlag(Destination.Usage, ERHITextureUsage::TransferDst)
		|| !MakeBufferImageCopy(Destination, Source, Region, SrcBufferOffset, Copy))
		return Fail();

	vkCmdCopyBufferToImage(CommandBuffer, Source.Buffer, Destination.Image,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Copy);
}

void FVulkanCommandList::CopyTextureToBuffer(FRHITextureHandle Src, FRHIBufferHandle Dst,
	const FRHITextureCopyRegion& Region, std::uint64_t DstBufferOffset)
{
	if (!CanRecord()) return;
	if (bRendering) return Fail(ERHIRecordingError::InvalidState);

	FVulkanTexture Source;
	FVulkanBuffer Destination;
	VkBufferImageCopy Copy{};
	if (!ResolveTexture(Src, Source) || !Resources.GetBuffer(Dst, Destination)
		|| !HasFlag(Source.Usage, ERHITextureUsage::TransferSrc)
		|| !HasFlag(Destination.Usage, ERHIBufferUsage::TransferDst)
		|| !MakeBufferImageCopy(Source, Destination, Region, DstBufferOffset, Copy))
		return Fail();

	vkCmdCopyImageToBuffer(CommandBuffer, Source.Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		Destination.Buffer, 1, &Copy);
}

void FVulkanCommandList::ResetGpuIntervals(std::uint32_t Count)
{
	if (!CanRecord()) return;
	if (!Bucket.TimestampQueryPool || bComputeOnlyQueue || bRendering || bIntervalOpen
		|| ResetIntervals || WrittenIntervals || !Count || Count > KMaxTimestampQueriesPerSlot / 2u)
	{
		return Fail();
	}
	ResetIntervals = Count;
	vkCmdResetQueryPool(CommandBuffer, Bucket.TimestampQueryPool, 0, Count * 2u);
}

void FVulkanCommandList::WriteGpuTimestamp(std::uint32_t Interval, ERHITimestampPoint Point)
{
	if (!CanRecord()) return;
	const bool bEnd = Point == ERHITimestampPoint::End;
	if (!Bucket.TimestampQueryPool || bComputeOnlyQueue || bRendering || bEnd != bIntervalOpen
		|| (!bEnd && Point != ERHITimestampPoint::Begin) || Interval >= KMaxTimestampQueriesPerSlot / 2u)
	{
		return Fail();
	}
	if (!bEnd && !WrittenIntervals) FirstInterval = Interval;
	if (Interval != FirstInterval + WrittenIntervals) return Fail();
	vkCmdWriteTimestamp(CommandBuffer, bEnd ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		Bucket.TimestampQueryPool, 2u * Interval + (bEnd ? 1u : 0u));
	bIntervalOpen = !bEnd;
	if (bEnd) ++WrittenIntervals;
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "DrawIndexedIndirect(DrawCount="
			<< DrawCount << ") requires multiDrawIndirect");
		return Fail(ERHIRecordingError::Unsupported);
	}

	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(ArgBuffer, Resolved))
	{
		MAHO_RHI_LOG(Error, "RHI.CommandList", "DrawIndexedIndirect referenced a stale buffer handle");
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "DrawIndexedIndirect(Offset=" << Offset << ", DrawCount="
			<< DrawCount << ", Stride=" << EffectiveStride << ") does not fit the "
			<< Resolved.Size << " byte buffer");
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
		MAHO_RHI_LOG(Error, "RHI.CommandList",
			"DrawIndexedIndirectCount requires the Vulkan 1.2 drawIndirectCount feature");
		return Fail(ERHIRecordingError::Unsupported);
	}

	FVulkanBuffer ArgResolved;
	FVulkanBuffer CountResolved;
	if (!Resources.GetBuffer(ArgBuffer, ArgResolved)
		|| !Resources.GetBuffer(CountBuffer, CountResolved))
	{
		MAHO_RHI_LOG(Error, "RHI.CommandList",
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
		MAHO_RHI_LOG(Error, "RHI.CommandList", "DrawIndexedIndirectCount(Offset="
			<< Offset << ", MaxDrawCount=" << MaxDrawCount << ", Stride="
			<< EffectiveStride << ", CountOffset=" << CountOffset << ") does not fit the "
			<< ArgResolved.Size << "/" << CountResolved.Size << " byte buffers");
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

	// Native command pools are allocated on first use by the owning worker.
	// Empty slots and optional compute queues cost no native pool resets.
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
	for (auto* Group : { &Buckets, &AsyncSlotBuckets })
	{
		if (Group->empty()) continue;
		for (std::size_t Worker = 0; Worker < WorkerSlots; ++Worker)
		{
			auto& Bucket = (*Group)[Slot * WorkerSlots + Worker];
			if (!Bucket.NextFreeIndex) continue;
			auto Result = vkResetCommandPool(Device, Bucket.CommandPool, 0);
			if (Result != VK_SUCCESS) return Result;
			if (Bucket.DescriptorPool)
			{
				Result = vkResetDescriptorPool(Device, Bucket.DescriptorPool, 0);
				if (Result != VK_SUCCESS) return Result;
			}
			for (auto Pool : Bucket.RetiredPools) vkDestroyDescriptorPool(Device, Pool, nullptr);
			Bucket.RetiredPools.clear();
			Bucket.NextFreeIndex = 0;
		}
	}
	return VK_SUCCESS;
}

IRHICommandList* FVulkanCommandListManager::Acquire(std::size_t Slot, std::size_t Worker, ERHIQueueType Queue)
{
	const bool bCompute = Queue == ERHIQueueType::AsyncCompute;
	if (!Context || Slot >= FramesInFlight || Worker >= WorkerSlots || !SlotGenerations[Slot]
		|| (bCompute ? AsyncSlotBuckets.empty() : Queue != ERHIQueueType::Graphics)) return nullptr;
	auto& Bucket = (bCompute ? AsyncSlotBuckets : Buckets)[Slot * WorkerSlots + Worker];
	if (!Bucket.CommandPool)
	{
		VkCommandPoolCreateInfo Pool{};
		Pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		Pool.queueFamilyIndex = bCompute ? Context->GetComputeFamily() : Context->GetGraphicsFamily();
		VkCommandPool Created = VK_NULL_HANDLE;
		if (vkCreateCommandPool(Context->GetDevice(), &Pool, nullptr, &Created) != VK_SUCCESS) return nullptr;
		Bucket.CommandPool = Created;
	}

	if (Bucket.NextFreeIndex >= Bucket.Lists.size())
	{
		const std::size_t LocalIndex = Bucket.Lists.size();
		if (LocalIndex > KLocalMask)
		{
			MAHO_RHI_LOG(Error, "RHI.CommandList", "worker bucket exceeded "
				<< KLocalMask << " command lists");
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
			MAHO_RHI_LOG(Error, "RHI.CommandList", "vkAllocateCommandBuffers failed");
			return nullptr;
		}

		const std::uint32_t EncodedIndex = (static_cast<std::uint32_t>(bCompute ? KAsyncPerSlotBase + Slot : Slot) << KSlotShift)
			| (static_cast<std::uint32_t>(Worker) << KWorkerShift)
			| static_cast<std::uint32_t>(LocalIndex);
		const FRHICommandListHandle Handle{ EncodedIndex, SlotGenerations[Slot] };

		try
		{
			Bucket.Lists.push_back(std::make_unique<FVulkanCommandList>(*Context, *Resources,
				Bucket, CommandBuffer, Handle, bCompute));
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

VkCommandBuffer FCommandListSubmission::Reserve(FVulkanCommandList& List) noexcept
{
	if (!List.IsExecutable() || List.CommandBuffer == VK_NULL_HANDLE) return VK_NULL_HANDLE;
	if (List.ResetIntervals)
	{
		if (Reserved) return VK_NULL_HANDLE;
		Reserved = List.ResetIntervals;
	}
	if (List.WrittenIntervals)
	{
		if (List.FirstInterval != Written || List.WrittenIntervals > Reserved - Written) return VK_NULL_HANDLE;
		Written += List.WrittenIntervals;
	}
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

	try { AsyncSlotBuckets.resize(FramesInFlight * WorkerSlots); }
	catch (...) { return false; }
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
				*Bucket, Native, Handle, true, &FailedStandalone));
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
		if (Slot != ExpectedSlot || Slot >= FramesInFlight || AsyncSlotBuckets.empty()
			|| EncodedWorker >= WorkerSlots
			|| SlotGenerations[Slot] == 0 || Handle.Generation != SlotGenerations[Slot])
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
