// Adapted from Maho2 Render (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Flat RDG builder: fixed address-stable resource ledger per ring slot, serial setup-time
///        barrier derivation with strict fault tracking, and lock-free worker command recording.
#pragma once

#include <RDG/IRDG.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::RDG
{

inline constexpr std::size_t KMaxRDGFrameSlots              = 16;
inline constexpr std::size_t KMaxRDGNamedTexturesPerSlot    = 32;
inline constexpr std::size_t KMaxRDGTransientTexturesPerSlot = 32;
inline constexpr std::size_t KMaxRDGExternalTexturesPerSlot = 16;
inline constexpr std::size_t KMaxRDGExternalTextureBase =
	KMaxRDGNamedTexturesPerSlot + KMaxRDGTransientTexturesPerSlot;
inline constexpr std::size_t KMaxRDGTexturesPerSlot =
	KMaxRDGExternalTextureBase + KMaxRDGExternalTexturesPerSlot;

inline constexpr std::size_t KMaxRDGPassesPerFrame        = 64;
inline constexpr std::size_t KMaxRDGBarriersPerPass       = 24;
inline constexpr std::size_t KMaxRDGTransientBuffersPerSlot = 32;
inline constexpr std::size_t KMaxRDGExternalBuffersPerSlot = 32;
inline constexpr std::size_t KMaxRDGExternalBufferBase    = KMaxRDGTransientBuffersPerSlot;
inline constexpr std::size_t KMaxRDGBuffersPerSlot =
	KMaxRDGExternalBufferBase + KMaxRDGExternalBuffersPerSlot;
inline constexpr std::size_t KMaxRDGBufferBarriersPerPass = 24;

struct FRDGNamedTarget
{
	std::string       Name;
	FRHITextureHandle Texture{};
	FRHITextureDesc   Desc{};
};

using FRDGNamedTargetResolver = bool (*)(const void* UserData, std::string_view Name,
	FRDGNamedTarget& OutTarget);

struct FRDGFrameDesc
{
	FRHIExtent2D                     SwapchainExtent{};
	std::span<const FRDGNamedTarget> NamedTargets;
	const void*                      NamedTargetUserData = nullptr;
	FRDGNamedTargetResolver          ResolveNamedTarget  = nullptr;
};

struct FRDGSlotResource
{
	std::uint8_t      LedgerToken  = 0;
	FRHITextureHandle RHIHandle{};
	FRHITextureDesc   Desc{};
	std::uint32_t     Generation   = 1;
	ERHITextureState  TrackedState = ERHITextureState::Undefined;
	bool              bLastWasWrite = false;
	bool              bPersistent  = false;
	bool              bActive      = false;
};

struct FRDGImageBarrier
{
	FRHITextureHandle Texture{};
	ERHITextureState  OldState = ERHITextureState::Undefined;
	ERHITextureState  NewState = ERHITextureState::Undefined;
};

struct FRDGPassBarrierList
{
	std::array<FRDGImageBarrier, KMaxRDGBarriersPerPass> Items{};
	std::uint32_t                                        Count = 0;
};

struct FRDGSlotBuffer
{
	std::uint8_t     LedgerToken  = 0;
	FRHIBufferHandle RHIHandle{};
	FRHIBufferDesc   Desc{};
	std::uint32_t    Generation   = 1;
	ERHIBufferState  TrackedState = ERHIBufferState::Undefined;
	bool             bLastWasWrite = false;
	bool             bExternal    = false;
	bool             bActive      = false;
};

struct FRDGBufferBarrier
{
	FRHIBufferHandle Buffer{};
	ERHIBufferState  OldState = ERHIBufferState::Undefined;
	ERHIBufferState  NewState = ERHIBufferState::Undefined;
};

struct FRDGPassBufferBarrierList
{
	std::array<FRDGBufferBarrier, KMaxRDGBufferBarriersPerPass> Items{};
	std::uint32_t                                              Count = 0;
};

struct FRDGSlotState
{
	std::array<FRDGSlotResource, KMaxRDGTexturesPerSlot>     Resources{};
	std::array<FRDGSlotBuffer, KMaxRDGBuffersPerSlot>        Buffers{};
	std::array<FRDGNamedTarget, KMaxRDGNamedTexturesPerSlot> NamedTargets{};
	std::array<FRHICommandListHandle, KMaxRDGPassesPerFrame> PassCommandHandles{};
	std::array<FTaskHandle, KMaxRDGPassesPerFrame>           PassTaskHandles{};
	std::array<std::string, KMaxRDGPassesPerFrame>           PassNames{};
	std::array<std::string, KMaxRDGPassesPerFrame>           LastPassNames{};
	std::uint32_t                                            LastPassCount        = 0;
	std::uint32_t                                            NamedTargetCount     = 0;
	std::uint32_t                                            ExternalCount        = 0;
	std::uint32_t                                            TransientBufferCount = 0;
	std::uint32_t                                            ExternalBufferCount  = 0;
	std::uint32_t                                            ResourceCount        = 0;
	std::uint32_t                                            PassCount            = 0;
	FRHIExtent2D                                             Extent{};
	std::uint64_t                                            FrameNumber          = 0;
	FTaskHandle                                              AdmissionHandle{};
	bool                                                     bActive              = false;
	bool                                                     bBuildError          = false;
	std::atomic<bool>                                        bRecordFailed{ false };
	FRDGTextureHandle                                        PresentSource{};

	[[nodiscard]] FRDGSlotResource* Resolve(FRDGTextureHandle Handle) noexcept
	{
		if (Handle.Index >= KMaxRDGTexturesPerSlot)
		{
			return nullptr;
		}
		FRDGSlotResource& Resource = Resources[Handle.Index];
		if (!Resource.bActive || Resource.Generation != Handle.Generation || !Resource.RHIHandle.IsValid())
		{
			return nullptr;
		}
		return &Resource;
	}

	[[nodiscard]] const FRDGSlotResource* Resolve(FRDGTextureHandle Handle) const noexcept
	{
		return const_cast<FRDGSlotState*>(this)->Resolve(Handle);
	}

	[[nodiscard]] FRDGSlotBuffer* Resolve(FRDGBufferHandle Handle) noexcept
	{
		if (Handle.Index >= KMaxRDGBuffersPerSlot)
		{
			return nullptr;
		}
		FRDGSlotBuffer& Buffer = Buffers[Handle.Index];
		if (!Buffer.bActive || Buffer.Generation != Handle.Generation || !Buffer.RHIHandle.IsValid())
		{
			return nullptr;
		}
		return &Buffer;
	}

	[[nodiscard]] const FRDGSlotBuffer* Resolve(FRDGBufferHandle Handle) const noexcept
	{
		return const_cast<FRDGSlotState*>(this)->Resolve(Handle);
	}
};

[[nodiscard]] constexpr bool IsDepthTextureFormat(ERHIFormat Format) noexcept
{
	return Format == ERHIFormat::D32_SFloat || Format == ERHIFormat::D24_UNorm_S8_UInt;
}

class FRDGBuilder final : public IRDGBuilder
{
public:
	FRDGBuilder()           = default;
	~FRDGBuilder() override = default;

	FRDGBuilder(const FRDGBuilder&)            = delete;
	FRDGBuilder& operator=(const FRDGBuilder&) = delete;

	bool Initialize(IRHI& InRHI, const FWorkerPool& InPool, std::size_t FramesInFlight);
	void Shutdown();

	void BeginFrame(FTaskSystem& System, std::size_t Slot, const FRDGFrameDesc& FrameDesc,
		FTaskHandle AdmissionHandle, std::uint64_t FrameNumber);
	void EndFrame();

	// ── IRDGBuilder ────────────────────────────────────────────────────────────────────────

	FTaskHandle AddPass(std::string_view Name,
		TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn) override;
	FRDGTextureHandle CreateTransientTexture(const FRHITextureDesc& Desc) override;

	[[nodiscard]] FRDGTextureHandle ImportRenderTarget(std::string_view Name) override;
	[[nodiscard]] FRDGTextureHandle ImportExternalTexture(std::string_view Name,
		FRHITextureHandle Texture, const FRHITextureDesc& Desc,
		ERHITextureState InitialState = ERHITextureState::ShaderRead) override;
	[[nodiscard]] FRHIExtent2D GetTextureExtent(FRDGTextureHandle Handle) const noexcept override;
	[[nodiscard]] ERHIFormat   GetTextureFormat(FRDGTextureHandle Handle) const noexcept override;

	FRDGBufferHandle CreateTransientBuffer(const FRHIBufferDesc& Desc) override;
	[[nodiscard]] FRDGBufferHandle ImportExternalBuffer(std::string_view Name,
		FRHIBufferHandle Buffer, const FRHIBufferDesc& Desc,
		ERHIBufferState InitialState = ERHIBufferState::ShaderRead) override;
	[[nodiscard]] std::uint64_t GetBufferSize(FRDGBufferHandle Handle) const noexcept override;

	bool                            SetPresentSource(FRDGTextureHandle Handle) noexcept override;
	[[nodiscard]] FRDGTextureHandle GetPresentSource() const noexcept override;
	[[nodiscard]] FRHIExtent2D      GetSwapchainExtent() const noexcept override;
	[[nodiscard]] bool              HasBuildError() const noexcept override { return Active().bBuildError; }

	// ── Internal accessors ─────────────────────────────────────────────────────────────────

	[[nodiscard]] std::span<const FRHICommandListHandle> GetPassCommandHandles() const noexcept;
	[[nodiscard]] std::uint32_t                          GetPassCount() const noexcept;
	[[nodiscard]] std::string_view                       GetPassName(std::uint32_t PassIndex) const noexcept;
	[[nodiscard]] FTaskHandle                            GetPassTaskHandle(std::uint32_t PassIndex) const noexcept;
	[[nodiscard]] std::size_t                            GetTransientTextureCount() const noexcept;
	[[nodiscard]] std::size_t                            GetTransientCreateCount() const noexcept { return TransientCreates; }
	[[nodiscard]] std::size_t                            GetTransientReuseCount() const noexcept { return TransientReuses; }
	[[nodiscard]] std::size_t                            GetTransientBufferCreateCount() const noexcept { return TransientBufferCreates; }
	[[nodiscard]] std::size_t                            GetTransientBufferReuseCount() const noexcept { return TransientBufferReuses; }
	[[nodiscard]] std::atomic<bool>*                     GetActiveRecordFailedFlag() noexcept { return &Active().bRecordFailed; }

	static FRHITextureHandle ResolveTexture(const void* UserData, FRDGTextureHandle Handle) noexcept;
	static FRHIBufferHandle  ResolveBuffer(const void* UserData, FRDGBufferHandle Handle) noexcept;

	[[nodiscard]] FRHITextureHandle ResolveActiveTexture(FRDGTextureHandle Handle) const noexcept;
	[[nodiscard]] FRHIBufferHandle  ResolveActiveBuffer(FRDGBufferHandle Handle) const noexcept;

	[[nodiscard]] bool          IsGpuTimingEnabled() const noexcept { return bTimestampsEnabled; }
	[[nodiscard]] std::uint32_t GetTimestampPassCapacity() const noexcept { return TimestampPassCapacity; }
	bool                        CollectGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings);

private:
	class FPassSetup final : public IRDGPassBuilder
	{
	public:
		FPassSetup(FRDGSlotState& InState, FTaskBuilder& InTaskBuilder)
			: State(InState)
			, TaskBuilderRef(InTaskBuilder)
		{
		}

		bool ReadTexture(FRDGTextureHandle Handle, ERHITextureState DesiredState) override;
		bool WriteTexture(FRDGTextureHandle Handle, ERHITextureState DesiredState) override;
		bool ReadBuffer(FRDGBufferHandle Handle, ERHIBufferState DesiredState) override;
		bool WriteBuffer(FRDGBufferHandle Handle, ERHIBufferState DesiredState) override;

		[[nodiscard]] FTaskBuilder& GetTaskBuilder() noexcept override { return TaskBuilderRef; }
		[[nodiscard]] bool          HasError() const noexcept override { return bError; }

		[[nodiscard]] const FRDGPassBarrierList&       GetBarriers() const noexcept { return Barriers; }
		[[nodiscard]] const FRDGPassBufferBarrierList& GetBufferBarriers() const noexcept { return BufferBarriers; }

	private:
		bool AddBarrier(FRDGSlotResource& Resource, ERHITextureState DesiredState, bool bIsWrite);
		bool AddBufferBarrier(FRDGSlotBuffer& Resource, ERHIBufferState DesiredState, bool bIsWrite);

		FRDGSlotState&            State;
		FTaskBuilder&             TaskBuilderRef;
		FRDGPassBarrierList       Barriers{};
		FRDGPassBufferBarrierList BufferBarriers{};
		bool                      bError = false;
	};

	[[nodiscard]] static bool SameTextureDesc(const FRHITextureDesc& Lhs, const FRHITextureDesc& Rhs) noexcept;
	[[nodiscard]] static bool SameBufferDesc(const FRHIBufferDesc& Lhs, const FRHIBufferDesc& Rhs) noexcept;

	[[nodiscard]] FRDGSlotState&       Active();
	[[nodiscard]] const FRDGSlotState& Active() const;

	IRHI*                   RHI                    = nullptr;
	const FWorkerPool*      Pool                   = nullptr;
	FTaskSystem*            TaskSystem             = nullptr;
	const void*             NamedTargetUserData    = nullptr;
	FRDGNamedTargetResolver NamedTargetResolver    = nullptr;
	std::size_t             FrameSlotCount         = 0;
	std::size_t             ActiveSlot             = 0;
	std::size_t             TransientCreates       = 0;
	std::size_t             TransientReuses        = 0;
	std::size_t             TransientBufferCreates = 0;
	std::size_t             TransientBufferReuses  = 0;
	std::uint32_t           TimestampQueryCapacity = 0;
	std::uint32_t           TimestampPassCapacity  = 0;
	bool                    bTimestampsEnabled     = false;

	std::array<FRDGSlotState, KMaxRDGFrameSlots> Slots{};
};

} // namespace Maho::RDG
