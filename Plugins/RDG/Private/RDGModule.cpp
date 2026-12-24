// Adapted from Maho2 Render (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief `MahoRDG` module entry: pure mechanism `IRDGService` implementation (flat RDG frame
///        scheduling, priority-ordered features, named persistent render targets, multi-stream
///        geometry pool, vertex-factory registry, content-hashed PSO cache, GPU timing).

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <RDG/IRDG.h>
#include <RHI/IRHI.h>

#include "RDGBuilder.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::RDG
{

namespace
{

inline constexpr std::size_t   KMaxRenderSlots       = KMaxRDGFrameSlots;
inline constexpr std::uint32_t KFallbackTargetWidth  = 960;
inline constexpr std::uint32_t KFallbackTargetHeight = 540;

struct FPipelineCacheEntry
{
	std::uint64_t      Hash                       = 0;
	ERHIFormat         ColorFormat                = ERHIFormat::Unknown;
	ERHIFormat         DepthFormat                = ERHIFormat::Unknown;
	std::uint32_t      PushConstantBytes          = 0;
	std::uint32_t      UniformBindingCount        = 0;
	std::uint32_t      SampledTextureBindingCount = 0;
	std::uint32_t      StorageBufferBindingCount  = 0;
	std::uint32_t      StorageImageBindingCount   = 0;
	bool               bAlphaBlend                = false;
	ERHIBlendModeType  BlendMode                  = ERHIBlendModeType::Opaque;
	bool               bUseBindlessSet1           = false;
	bool               bDepthTest                 = true;
	bool               bDepthWrite                = true;
	ERHICompareOp      DepthCompareOp             = ERHICompareOp::Greater;
	ERHICullMode       CullMode                   = ERHICullMode::Back;
	ERHIFrontFace      FrontFace                  = ERHIFrontFace::CounterClockwise;
	bool               bDepthBias                 = false;
	float              DepthBiasConstant          = 0.0f;
	float              DepthBiasSlope             = 0.0f;
	FRHIPipelineHandle Handle{};
};

[[nodiscard]] std::uint64_t HashPipelineDesc(const FRHIGraphicsPipelineDesc& Desc) noexcept
{
	std::uint64_t Hash = 1469598103934665603ull;
	const auto    Mix  = [&Hash](std::uint64_t Value) noexcept
	{
		Hash ^= Value;
		Hash *= 1099511628211ull;
	};
	const auto MixFloat = [&Mix](float Value) noexcept
	{
		std::uint32_t Bits = 0;
		std::memcpy(&Bits, &Value, sizeof(Bits));
		Mix(Bits);
	};

	for (const std::uint32_t Word : Desc.VertexSpirv)
	{
		Mix(Word);
	}
	Mix(0x9E3779B97F4A7C15ull);
	for (const std::uint32_t Word : Desc.FragmentSpirv)
	{
		Mix(Word);
	}
	for (const FRHIVertexBinding& Binding : Desc.VertexBindings)
	{
		Mix(Binding.Binding);
		Mix(Binding.Stride);
		Mix(Binding.bPerInstance ? 1u : 0u);
	}
	for (const FRHIVertexAttribute& Attribute : Desc.VertexAttributes)
	{
		Mix(Attribute.Location);
		Mix(Attribute.Binding);
		Mix(static_cast<std::uint64_t>(Attribute.Format));
		Mix(Attribute.Offset);
	}
	Mix(static_cast<std::uint64_t>(Desc.ColorFormat));
	Mix(static_cast<std::uint64_t>(Desc.DepthFormat));
	Mix(Desc.PushConstantBytes);
	Mix(Desc.UniformBindingCount);
	Mix(Desc.SampledTextureBindingCount);
	Mix(Desc.StorageBufferBindingCount);
	Mix(Desc.StorageImageBindingCount);
	Mix(Desc.bAlphaBlend ? 1u : 0u);
	Mix(static_cast<std::uint64_t>(Desc.BlendMode));
	Mix(Desc.bUseBindlessSet1 ? 1u : 0u);
	Mix(Desc.bDepthTest ? 1u : 0u);
	Mix(Desc.bDepthWrite ? 1u : 0u);
	Mix(static_cast<std::uint64_t>(Desc.DepthCompareOp));
	Mix(static_cast<std::uint64_t>(Desc.CullMode));
	Mix(static_cast<std::uint64_t>(Desc.FrontFace));
	Mix(Desc.bDepthBias ? 1u : 0u);
	MixFloat(Desc.DepthBiasConstant);
	MixFloat(Desc.DepthBiasSlope);
	return Hash;
}

struct FComputePipelineCacheEntry
{
	std::uint64_t             Hash                       = 0;
	std::uint32_t             PushConstantBytes          = 0;
	std::uint32_t             UniformBindingCount        = 0;
	std::uint32_t             SampledTextureBindingCount = 0;
	std::uint32_t             StorageBufferBindingCount  = 0;
	std::uint32_t             StorageImageBindingCount   = 0;
	bool                      bUseBindlessSet1           = false;
	FRHIComputePipelineHandle Handle{};
};

[[nodiscard]] std::uint64_t HashComputePipelineDesc(const FRHIComputePipelineDesc& Desc) noexcept
{
	std::uint64_t Hash = 1469598103934665603ull;
	const auto    Mix  = [&Hash](std::uint64_t Value) noexcept
	{
		Hash ^= Value;
		Hash *= 1099511628211ull;
	};

	for (const std::uint32_t Word : Desc.ComputeSpirv)
	{
		Mix(Word);
	}
	Mix(0x9E3779B97F4A7C15ull);
	Mix(Desc.PushConstantBytes);
	Mix(Desc.UniformBindingCount);
	Mix(Desc.SampledTextureBindingCount);
	Mix(Desc.StorageBufferBindingCount);
	Mix(Desc.StorageImageBindingCount);
	Mix(Desc.bUseBindlessSet1 ? 1u : 0u);
	return Hash;
}

[[nodiscard]] bool SameTextureDesc(const FRHITextureDesc& Lhs, const FRHITextureDesc& Rhs) noexcept
{
	return Lhs.Width == Rhs.Width && Lhs.Height == Rhs.Height && Lhs.Depth == Rhs.Depth
		&& Lhs.MipLevels == Rhs.MipLevels && Lhs.Format == Rhs.Format && Lhs.Usage == Rhs.Usage
		&& Lhs.Dimension == Rhs.Dimension;
}

struct FNamedRenderTarget
{
	std::string                                    Name;
	FRHITextureDesc                                Desc{};
	std::array<FRHITextureHandle, KMaxRenderSlots> Textures{};
};

class FRDGModule final : public IModule, public IRDGService
{
public:
	FRDGModule()           = default;
	~FRDGModule() override = default;

	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool              Startup(FModuleContext& ModuleContext) override;
	void              RequestStop(FModuleContext& ModuleContext) noexcept override;
	EModuleStopStatus PollStop(FModuleContext& ModuleContext) noexcept override;
	void              Shutdown(FModuleContext& ModuleContext) override;

	// ── IRDGService: lifetime ──────────────────────────────────────────────────────────────

	bool Initialize(const FWorkerPool& InPool, std::size_t InFramesInFlight) override;
	void Shutdown() override;

	bool RegisterFeature(IRDGFeature* Feature) override;
	bool UnregisterFeature(IRDGFeature* Feature) override;

	bool BuildFrame(FTaskSystem& System, const FFrameAdvance& Adv) override;
	bool ExecuteFrame(FTaskSystem& System, const FFrameAdvance& Adv,
		FRDGFrameSetupFn SetupFn, bool bIncludeRegisteredFeatures) override;

	// ── IRDGService: geometry pool ─────────────────────────────────────────────────────────

	std::uint32_t UploadMeshGeometry(const FMeshGeometryUploadDesc& Desc) override;
	bool          DestroyMeshGeometry(std::uint32_t MeshId) override;
	[[nodiscard]] FMeshGeometry GetMeshGeometry(std::uint32_t MeshId) const noexcept override;
	[[nodiscard]] std::size_t   GetLiveMeshGeometryCount() const noexcept override { return LiveMeshCount; }

	// ── IRDGService: vertex factories ──────────────────────────────────────────────────────

	bool RegisterVertexFactory(IVertexFactory* Factory) override;
	bool UnregisterVertexFactory(IVertexFactory* Factory) override;
	[[nodiscard]] const IVertexFactory* FindVertexFactory(const void* TypeId) const noexcept override;
	[[nodiscard]] std::size_t GetVertexFactoryCount() const noexcept override { return VertexFactories.size(); }

	// ── IRDGService: named persistent render targets ───────────────────────────────────────

	bool CreateOrResizeRenderTarget(std::string_view Name, const FRHITextureDesc& Desc) override;
	bool DestroyRenderTarget(std::string_view Name) override;
	[[nodiscard]] bool HasRenderTarget(std::string_view Name) const noexcept override;
	[[nodiscard]] FRHIExtent2D GetRenderTargetExtent(std::string_view Name) const noexcept override;
	[[nodiscard]] ERHIFormat   GetRenderTargetFormat(std::string_view Name) const noexcept override;
	[[nodiscard]] FRHITextureHandle GetRenderTargetTexture(std::string_view Name,
		std::size_t Slot) const noexcept override;
	[[nodiscard]] std::size_t GetRenderTargetCount() const noexcept override;

	// ── IRDGService: PSO cache ─────────────────────────────────────────────────────────────

	[[nodiscard]] FRHIPipelineHandle GetOrCreateGraphicsPipeline(
		const FRHIGraphicsPipelineDesc& Desc) override;
	[[nodiscard]] FRHIComputePipelineHandle GetOrCreateComputePipeline(
		const FRHIComputePipelineDesc& Desc) override;
	[[nodiscard]] std::size_t GetCachedPipelineCount() const noexcept override { return PipelineCache.size(); }
	[[nodiscard]] std::size_t GetCachedComputePipelineCount() const noexcept override { return ComputePipelineCache.size(); }

	// ── IRDGService: timings & state ───────────────────────────────────────────────────────

	bool GetLastFrameGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings) const override;
	[[nodiscard]] FTaskHandle  GetLastSubmitTaskHandle() const noexcept override { return LastSubmitTaskHandle; }
	[[nodiscard]] bool         LastSubmitSucceeded() const noexcept override { return bLastSubmitSucceeded.load(std::memory_order_acquire); }
	[[nodiscard]] bool         IsInitialized() const noexcept override { return bInitialized; }
	[[nodiscard]] std::size_t  GetFramesInFlight() const noexcept override { return FrameSlotCount; }
	[[nodiscard]] std::size_t  GetFeatureCount() const noexcept override { return Features.size(); }
	[[nodiscard]] FRHIExtent2D GetSwapchainExtent() const noexcept override { return FrameExtent; }
	[[nodiscard]] std::size_t  GetTransientTextureCreateCount() const noexcept override { return Builder.GetTransientCreateCount(); }
	[[nodiscard]] std::size_t  GetTransientTextureReuseCount() const noexcept override { return Builder.GetTransientReuseCount(); }
	[[nodiscard]] std::size_t  GetTransientBufferCreateCount() const noexcept override { return Builder.GetTransientBufferCreateCount(); }
	[[nodiscard]] std::size_t  GetTransientBufferReuseCount() const noexcept override { return Builder.GetTransientBufferReuseCount(); }

private:
	struct FNamedTargetResolveContext
	{
		const FRDGModule* Module = nullptr;
		std::size_t       Slot   = 0;
	};

	[[nodiscard]] bool RunFrameInternal(FTaskSystem& System, const FFrameAdvance& Adv,
		bool bRunFeatures, FRDGFrameSetupFn* CustomSetup);
	[[nodiscard]] FRHIExtent2D ResolveSwapchainExtent();
	[[nodiscard]] std::vector<FRDGNamedTarget> SnapshotNamedTargets(std::size_t Slot) const;
	static bool ResolveNamedTargetCallback(const void* UserData, std::string_view Name,
		FRDGNamedTarget& OutTarget);
	[[nodiscard]] bool ResolveNamedTargetForSlot(std::size_t Slot, std::string_view Name,
		FRDGNamedTarget& OutTarget) const;
	void ReleasePipelineCache();
	void ReleaseNamedTargets();
	void ReapRetiredTextures(std::uint64_t CurrentFrame);
	[[nodiscard]] FTaskHandle AddTimingReadbackTask(FTaskSystem& System, FTaskHandle Admission);
	void PublishGpuTimings(std::vector<FRDGPassGpuTiming>&& Timings);
	[[nodiscard]] FTaskHandle AddPresentAndSubmitPasses(FTaskSystem& System, std::size_t Slot,
		FTaskHandle TimingReadback);

	const FServiceRegistry* Services = nullptr;
	// Lifetime-protected lease on IRHI held for the duration of Initialize..Shutdown.
	TServiceLease<IRHI>     RHILease;
	const FWorkerPool*      Pool           = nullptr;
	std::size_t             FramesInFlight = 0;
	std::size_t             FrameSlotCount = 0;
	FRHIExtent2D            LastSwapchainExtent{};
	FRHIExtent2D            FrameExtent{};
	std::uint64_t           FrameNumber = 0;

	std::vector<FMeshGeometry>              Meshes;
	std::vector<std::uint32_t>              FreeMeshIds;
	std::size_t                             LiveMeshCount = 0;
	std::vector<IRDGFeature*>               Features;
	std::vector<FPipelineCacheEntry>        PipelineCache;
	std::vector<FComputePipelineCacheEntry> ComputePipelineCache;
	std::vector<IVertexFactory*>            VertexFactories;

	mutable std::mutex             TimingMutex;
	std::vector<FRDGPassGpuTiming> LastFrameGpuTimings;

	mutable std::mutex                                       TargetMutex;
	std::vector<FNamedRenderTarget>                          RenderTargets;
	std::vector<std::pair<FRHITextureHandle, std::uint64_t>> RetiredTextures;

	FRDGBuilder       Builder;
	FTaskHandle       LastSubmitTaskHandle{};
	std::atomic<bool> bLastSubmitSucceeded{ false };
	std::atomic<bool> bStopping{ false };
	bool              bInitialized = false;
};

// ── Module lifecycle ───────────────────────────────────────────────────────────────────────

bool FRDGModule::Startup(FModuleContext& ModuleContext)
{
	Services = &ModuleContext.Services;
	bStopping.store(false, std::memory_order_release);
	if (!ModuleContext.Services.Register<IRDGService>(static_cast<IRDGService*>(this)))
	{
		MAHO_LOG_ERROR("RDG", "IRDGService registration failed");
		return false;
	}
	MAHO_LOG_INFO("RDG", "flat RDG plugin ready");
	return true;
}

void FRDGModule::RequestStop(FModuleContext&) noexcept
{
	bStopping.store(true, std::memory_order_release);
}

EModuleStopStatus FRDGModule::PollStop(FModuleContext&) noexcept
{
	return EModuleStopStatus::Ready;
}

void FRDGModule::Shutdown(FModuleContext& ModuleContext)
{
	Shutdown();
	ModuleContext.Services.Unregister<IRDGService>(static_cast<IRDGService*>(this));
	Services = nullptr;
	MAHO_LOG_INFO("RDG", "flat RDG plugin shut down");
}

// ── Service lifetime ───────────────────────────────────────────────────────────────────────

bool FRDGModule::Initialize(const FWorkerPool& InPool, std::size_t InFramesInFlight)
{
	if (bInitialized)
	{
		return true;
	}
	if (bStopping.load(std::memory_order_acquire))
	{
		return false;
	}

	const FServiceRegistry& Registry = Services ? *Services : GetServiceRegistry();
	auto AcquiredRHI = GetRHI(Registry);
	if (!AcquiredRHI || !AcquiredRHI->IsInitialized())
	{
		MAHO_LOG_ERROR("RDG", "Initialize requires an initialized IRHI service");
		return false;
	}

	RHILease       = std::move(AcquiredRHI);
	Pool           = &InPool;
	FramesInFlight = (InFramesInFlight == 0) ? 1 : InFramesInFlight;
	FrameSlotCount = (FramesInFlight > KMaxRenderSlots) ? KMaxRenderSlots : FramesInFlight;

	(void)Builder.Initialize(*RHILease, InPool, FrameSlotCount);
	bInitialized = true;

	for (IRDGFeature* Feature : Features)
	{
		if (Feature != nullptr && !Feature->InitializeResources(*this, *RHILease))
		{
			MAHO_LOG_ERROR("RDG", "feature '{}' failed to initialize its resources", Feature->GetName());
		}
	}

	MAHO_LOG_INFO("RDG", "initialized: {} ring slots, features={}", FrameSlotCount, Features.size());
	return true;
}

void FRDGModule::Shutdown()
{
	if (!RHILease && !bInitialized)
	{
		return;
	}

	if (RHILease)
	{
		for (std::size_t Index = Features.size(); Index > 0; --Index)
		{
			IRDGFeature* Feature = Features[Index - 1];
			if (Feature != nullptr)
			{
				Feature->ReleaseResources(*RHILease);
			}
		}
	}
	Features.clear();

	ReleasePipelineCache();
	ReleaseNamedTargets();

	if (RHILease)
	{
		for (FMeshGeometry& Mesh : Meshes)
		{
			for (std::uint32_t Index = 0;
				Index < Mesh.StreamCount && Index < FMeshGeometry::KMaxStreams; ++Index)
			{
				if (Mesh.Streams[Index].Buffer.IsValid())
				{
					RHILease->DestroyBuffer(Mesh.Streams[Index].Buffer);
					Mesh.Streams[Index].Buffer = {};
				}
			}
			if (Mesh.IndexBuffer.IsValid())
			{
				RHILease->DestroyBuffer(Mesh.IndexBuffer);
				Mesh.IndexBuffer = {};
			}
		}
	}
	Meshes.clear();
	FreeMeshIds.clear();
	LiveMeshCount = 0;
	VertexFactories.clear();
	{
		const std::lock_guard Lock(TimingMutex);
		LastFrameGpuTimings.clear();
	}
	Builder.Shutdown();
	LastSubmitTaskHandle = {};
	bLastSubmitSucceeded.store(false, std::memory_order_release);

	if (RHILease)
	{
		RHILease->WaitIdle();
		RHILease.Reset();
	}

	Pool                = nullptr;
	FramesInFlight      = 0;
	FrameSlotCount      = 0;
	LastSwapchainExtent = FRHIExtent2D{};
	FrameExtent         = FRHIExtent2D{};
	bInitialized        = false;
}

// ── Features ───────────────────────────────────────────────────────────────────────────────

bool FRDGModule::RegisterFeature(IRDGFeature* Feature)
{
	if (Feature == nullptr || bStopping.load(std::memory_order_acquire))
	{
		return false;
	}
	if (std::find(Features.begin(), Features.end(), Feature) != Features.end())
	{
		return false;
	}

	Features.push_back(Feature);
	if (bInitialized && RHILease)
	{
		if (!Feature->InitializeResources(*this, *RHILease))
		{
			Features.pop_back();
			MAHO_LOG_ERROR("RDG", "feature '{}' failed to initialize on registration", Feature->GetName());
			return false;
		}
	}
	return true;
}

bool FRDGModule::UnregisterFeature(IRDGFeature* Feature)
{
	const auto It = std::find(Features.begin(), Features.end(), Feature);
	if (It == Features.end())
	{
		return false;
	}
	if (bInitialized && RHILease)
	{
		Feature->ReleaseResources(*RHILease);
	}
	Features.erase(It);
	return true;
}

// ── Named persistent render targets ───────────────────────────────────────────────────────

bool FRDGModule::CreateOrResizeRenderTarget(std::string_view Name, const FRHITextureDesc& Desc)
{
	if (!RHILease || !bInitialized || FrameSlotCount == 0 || Name.empty()
		|| bStopping.load(std::memory_order_acquire))
	{
		return false;
	}
	if (Desc.Width == 0 || Desc.Height == 0)
	{
		MAHO_LOG_ERROR("RDG", "CreateOrResizeRenderTarget('{}') rejected a zero extent", Name);
		return false;
	}

	const std::lock_guard Lock(TargetMutex);

	FNamedRenderTarget* Existing = nullptr;
	for (FNamedRenderTarget& Target : RenderTargets)
	{
		if (Target.Name == Name)
		{
			Existing = &Target;
			break;
		}
	}

	if (Existing != nullptr && SameTextureDesc(Existing->Desc, Desc))
	{
		bool bAllValid = true;
		for (std::size_t Slot = 0; Slot < FrameSlotCount; ++Slot)
		{
			bAllValid = bAllValid && Existing->Textures[Slot].IsValid();
		}
		if (bAllValid)
		{
			return true;
		}
	}

	std::array<FRHITextureHandle, KMaxRenderSlots> NewTextures{};
	for (std::size_t Slot = 0; Slot < FrameSlotCount; ++Slot)
	{
		NewTextures[Slot] = RHILease->CreateTexture(Desc);
		if (!NewTextures[Slot].IsValid())
		{
			for (std::size_t Rollback = 0; Rollback <= Slot; ++Rollback)
			{
				if (NewTextures[Rollback].IsValid())
				{
					RHILease->DestroyTexture(NewTextures[Rollback]);
				}
			}
			MAHO_LOG_ERROR("RDG", "render target '{}' creation failed ({}x{})", Name, Desc.Width,
				Desc.Height);
			return false;
		}
	}

	FNamedRenderTarget Created{};
	Created.Name           = std::string(Name);
	Created.Desc           = Desc;
	Created.Desc.DebugName = {};
	Created.Textures       = NewTextures;

	if (Existing != nullptr)
	{
		for (std::size_t Slot = 0; Slot < KMaxRenderSlots; ++Slot)
		{
			if (Existing->Textures[Slot].IsValid())
			{
				RetiredTextures.emplace_back(Existing->Textures[Slot], FrameNumber);
			}
		}
		*Existing = std::move(Created);
		return true;
	}

	RenderTargets.push_back(std::move(Created));
	return true;
}

bool FRDGModule::DestroyRenderTarget(std::string_view Name)
{
	const std::lock_guard Lock(TargetMutex);
	for (auto It = RenderTargets.begin(); It != RenderTargets.end(); ++It)
	{
		if (It->Name != Name)
		{
			continue;
		}
		if (RHILease)
		{
			for (FRHITextureHandle& Texture : It->Textures)
			{
				if (Texture.IsValid())
				{
					RHILease->DestroyTexture(Texture);
					Texture = {};
				}
			}
		}
		RenderTargets.erase(It);
		return true;
	}
	return false;
}

bool FRDGModule::HasRenderTarget(std::string_view Name) const noexcept
{
	const std::lock_guard Lock(TargetMutex);
	for (const FNamedRenderTarget& Target : RenderTargets)
	{
		if (Target.Name == Name)
		{
			return true;
		}
	}
	return false;
}

FRHIExtent2D FRDGModule::GetRenderTargetExtent(std::string_view Name) const noexcept
{
	const std::lock_guard Lock(TargetMutex);
	for (const FNamedRenderTarget& Target : RenderTargets)
	{
		if (Target.Name == Name)
		{
			return FRHIExtent2D{ Target.Desc.Width, Target.Desc.Height };
		}
	}
	return FRHIExtent2D{};
}

ERHIFormat FRDGModule::GetRenderTargetFormat(std::string_view Name) const noexcept
{
	const std::lock_guard Lock(TargetMutex);
	for (const FNamedRenderTarget& Target : RenderTargets)
	{
		if (Target.Name == Name)
		{
			return Target.Desc.Format;
		}
	}
	return ERHIFormat::Unknown;
}

FRHITextureHandle FRDGModule::GetRenderTargetTexture(std::string_view Name,
	std::size_t Slot) const noexcept
{
	const std::lock_guard Lock(TargetMutex);
	const std::size_t     Index = (Slot < KMaxRenderSlots) ? Slot : 0;
	for (const FNamedRenderTarget& Target : RenderTargets)
	{
		if (Target.Name == Name)
		{
			return Target.Textures[Index];
		}
	}
	return {};
}

std::size_t FRDGModule::GetRenderTargetCount() const noexcept
{
	const std::lock_guard Lock(TargetMutex);
	return RenderTargets.size();
}

void FRDGModule::ReapRetiredTextures(std::uint64_t CurrentFrame)
{
	const std::lock_guard Lock(TargetMutex);
	if (!RHILease)
	{
		RetiredTextures.clear();
		return;
	}
	for (auto It = RetiredTextures.begin(); It != RetiredTextures.end();)
	{
		if (It->second < CurrentFrame)
		{
			if (It->first.IsValid())
			{
				RHILease->DestroyTexture(It->first);
			}
			It = RetiredTextures.erase(It);
		}
		else
		{
			++It;
		}
	}
}

void FRDGModule::ReleaseNamedTargets()
{
	const std::lock_guard Lock(TargetMutex);
	if (RHILease)
	{
		for (FNamedRenderTarget& Target : RenderTargets)
		{
			for (FRHITextureHandle& Texture : Target.Textures)
			{
				if (Texture.IsValid())
				{
					RHILease->DestroyTexture(Texture);
					Texture = {};
				}
			}
		}
		for (const auto& Retired : RetiredTextures)
		{
			if (Retired.first.IsValid())
			{
				RHILease->DestroyTexture(Retired.first);
			}
		}
	}
	RetiredTextures.clear();
	RenderTargets.clear();
}

bool FRDGModule::ResolveNamedTargetCallback(const void* UserData, std::string_view Name,
	FRDGNamedTarget& OutTarget)
{
	const auto* Context = static_cast<const FNamedTargetResolveContext*>(UserData);
	if (Context == nullptr || Context->Module == nullptr)
	{
		return false;
	}
	return Context->Module->ResolveNamedTargetForSlot(Context->Slot, Name, OutTarget);
}

bool FRDGModule::ResolveNamedTargetForSlot(std::size_t Slot, std::string_view Name,
	FRDGNamedTarget& OutTarget) const
{
	const std::lock_guard Lock(TargetMutex);
	const std::size_t     Index = (Slot < KMaxRenderSlots) ? Slot : 0;
	for (const FNamedRenderTarget& Target : RenderTargets)
	{
		if (Target.Name != Name || !Target.Textures[Index].IsValid())
		{
			continue;
		}
		OutTarget.Name    = Target.Name;
		OutTarget.Texture = Target.Textures[Index];
		OutTarget.Desc    = Target.Desc;
		return true;
	}
	return false;
}

std::vector<FRDGNamedTarget> FRDGModule::SnapshotNamedTargets(std::size_t Slot) const
{
	const std::lock_guard        Lock(TargetMutex);
	const std::size_t            Index = (Slot < KMaxRenderSlots) ? Slot : 0;
	std::vector<FRDGNamedTarget> Snapshot;
	Snapshot.reserve(RenderTargets.size());
	for (const FNamedRenderTarget& Target : RenderTargets)
	{
		FRDGNamedTarget Entry{};
		Entry.Name    = Target.Name;
		Entry.Texture = Target.Textures[Index];
		Entry.Desc    = Target.Desc;
		Snapshot.push_back(std::move(Entry));
	}
	return Snapshot;
}

// ── Mesh geometry pool ─────────────────────────────────────────────────────────────────────

std::uint32_t FRDGModule::UploadMeshGeometry(const FMeshGeometryUploadDesc& Desc)
{
	if (!RHILease || Desc.Streams.empty() || Desc.Elements.empty() || Desc.Indices.empty()
		|| Desc.VertexCount == 0 || bStopping.load(std::memory_order_acquire))
	{
		MAHO_LOG_ERROR("RDG", "UploadMeshGeometry rejected an empty mesh ('{}')", Desc.DebugName);
		return KInvalidMeshId;
	}
	if (Desc.Streams.size() > FMeshGeometry::KMaxStreams
		|| Desc.Elements.size() > FMeshGeometry::KMaxElements)
	{
		MAHO_LOG_ERROR("RDG", "UploadMeshGeometry rejected '{}': exceeds stream/element limits",
			Desc.DebugName);
		return KInvalidMeshId;
	}
	for (const FVertexStreamElement& Element : Desc.Elements)
	{
		if (Element.StreamIndex >= Desc.Streams.size())
		{
			MAHO_LOG_ERROR("RDG", "UploadMeshGeometry rejected '{}': element stream index out of range",
				Desc.DebugName);
			return KInvalidMeshId;
		}
	}

	std::array<FRHIBufferHandle, FMeshGeometry::KMaxStreams> StreamBuffers{};
	FRHIBufferHandle                                         IndexBuffer{};
	const auto ReleaseCreated = [this, &StreamBuffers, &IndexBuffer]()
	{
		for (FRHIBufferHandle& Buffer : StreamBuffers)
		{
			if (Buffer.IsValid())
			{
				RHILease->DestroyBuffer(Buffer);
				Buffer = {};
			}
		}
		if (IndexBuffer.IsValid())
		{
			RHILease->DestroyBuffer(IndexBuffer);
			IndexBuffer = {};
		}
	};

	for (std::size_t Index = 0; Index < Desc.Streams.size(); ++Index)
	{
		const FVertexStreamUploadDesc& Stream = Desc.Streams[Index];
		if (Stream.Stride == 0 || Stream.Data.empty()
			|| Stream.Data.size() != static_cast<std::size_t>(Desc.VertexCount) * Stream.Stride)
		{
			ReleaseCreated();
			return KInvalidMeshId;
		}

		FRHIBufferDesc StreamDesc{};
		StreamDesc.SizeBytes = static_cast<std::uint64_t>(Stream.Data.size());
		StreamDesc.Usage     = ERHIBufferUsage::Vertex | ERHIBufferUsage::TransferDst;
		StreamDesc.Memory    = ERHIMemoryUsage::GpuOnly;
		StreamDesc.DebugName = Desc.DebugName;
		StreamBuffers[Index] = RHILease->CreateBuffer(StreamDesc);
		if (!StreamBuffers[Index].IsValid() || !RHILease->UploadBuffer(StreamBuffers[Index], Stream.Data))
		{
			ReleaseCreated();
			return KInvalidMeshId;
		}
	}

	FRHIBufferDesc IndexDesc{};
	IndexDesc.SizeBytes = static_cast<std::uint64_t>(Desc.Indices.size()) * sizeof(std::uint32_t);
	IndexDesc.Usage     = ERHIBufferUsage::Index | ERHIBufferUsage::TransferDst;
	IndexDesc.Memory    = ERHIMemoryUsage::GpuOnly;
	IndexDesc.DebugName = Desc.DebugName;
	IndexBuffer         = RHILease->CreateBuffer(IndexDesc);
	if (!IndexBuffer.IsValid() || !RHILease->UploadBuffer(IndexBuffer, std::as_bytes(Desc.Indices)))
	{
		ReleaseCreated();
		return KInvalidMeshId;
	}

	FMeshGeometry Geometry{};
	Geometry.StreamCount = static_cast<std::uint32_t>(Desc.Streams.size());
	for (std::size_t Index = 0; Index < Desc.Streams.size(); ++Index)
	{
		Geometry.Streams[Index] = FVertexStream{ StreamBuffers[Index], 0, Desc.Streams[Index].Stride,
			Desc.Streams[Index].bPerInstance };
	}
	Geometry.ElementCount = static_cast<std::uint32_t>(Desc.Elements.size());
	for (std::size_t Index = 0; Index < Desc.Elements.size(); ++Index)
	{
		Geometry.Elements[Index] = Desc.Elements[Index];
	}
	Geometry.IndexBuffer = IndexBuffer;
	Geometry.IndexCount  = static_cast<std::uint32_t>(Desc.Indices.size());
	Geometry.VertexCount = Desc.VertexCount;
	Geometry.bIndex32    = true;

	std::uint32_t MeshId = 0;
	if (!FreeMeshIds.empty())
	{
		MeshId = FreeMeshIds.back();
		FreeMeshIds.pop_back();
		Meshes[MeshId] = Geometry;
	}
	else
	{
		Meshes.push_back(Geometry);
		MeshId = static_cast<std::uint32_t>(Meshes.size() - 1u);
	}
	++LiveMeshCount;
	return MeshId;
}

bool FRDGModule::DestroyMeshGeometry(std::uint32_t MeshId)
{
	if (MeshId >= Meshes.size() || !Meshes[MeshId].IsValid())
	{
		return false;
	}

	if (RHILease)
	{
		FMeshGeometry& Mesh = Meshes[MeshId];
		for (std::uint32_t Index = 0;
			Index < Mesh.StreamCount && Index < FMeshGeometry::KMaxStreams; ++Index)
		{
			if (Mesh.Streams[Index].Buffer.IsValid())
			{
				RHILease->DestroyBuffer(Mesh.Streams[Index].Buffer);
			}
		}
		if (Mesh.IndexBuffer.IsValid())
		{
			RHILease->DestroyBuffer(Mesh.IndexBuffer);
		}
	}

	Meshes[MeshId] = FMeshGeometry{};
	FreeMeshIds.push_back(MeshId);
	--LiveMeshCount;
	return true;
}

FMeshGeometry FRDGModule::GetMeshGeometry(std::uint32_t MeshId) const noexcept
{
	if (MeshId >= Meshes.size() || !Meshes[MeshId].IsValid())
	{
		return FMeshGeometry{};
	}
	return Meshes[MeshId];
}

// ── Vertex factories ───────────────────────────────────────────────────────────────────────

bool FRDGModule::RegisterVertexFactory(IVertexFactory* Factory)
{
	if (Factory == nullptr || Factory->GetTypeId() == nullptr)
	{
		return false;
	}
	if (std::find(VertexFactories.begin(), VertexFactories.end(), Factory) != VertexFactories.end())
	{
		return false;
	}
	VertexFactories.push_back(Factory);
	return true;
}

bool FRDGModule::UnregisterVertexFactory(IVertexFactory* Factory)
{
	const auto It = std::find(VertexFactories.begin(), VertexFactories.end(), Factory);
	if (It == VertexFactories.end())
	{
		return false;
	}
	VertexFactories.erase(It);
	return true;
}

const IVertexFactory* FRDGModule::FindVertexFactory(const void* TypeId) const noexcept
{
	if (TypeId == nullptr)
	{
		return nullptr;
	}
	for (const IVertexFactory* Factory : VertexFactories)
	{
		if (Factory != nullptr && Factory->GetTypeId() == TypeId)
		{
			return Factory;
		}
	}
	return nullptr;
}

// ── PSO cache ──────────────────────────────────────────────────────────────────────────────

FRHIPipelineHandle FRDGModule::GetOrCreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc)
{
	if (!RHILease || bStopping.load(std::memory_order_acquire))
	{
		return {};
	}

	const std::uint64_t Hash = HashPipelineDesc(Desc);
	for (const FPipelineCacheEntry& Entry : PipelineCache)
	{
		if (Entry.Hash == Hash && Entry.ColorFormat == Desc.ColorFormat
			&& Entry.DepthFormat == Desc.DepthFormat
			&& Entry.PushConstantBytes == Desc.PushConstantBytes
			&& Entry.UniformBindingCount == Desc.UniformBindingCount
			&& Entry.SampledTextureBindingCount == Desc.SampledTextureBindingCount
			&& Entry.StorageBufferBindingCount == Desc.StorageBufferBindingCount
			&& Entry.StorageImageBindingCount == Desc.StorageImageBindingCount
			&& Entry.bAlphaBlend == Desc.bAlphaBlend && Entry.BlendMode == Desc.BlendMode
			&& Entry.bUseBindlessSet1 == Desc.bUseBindlessSet1
			&& Entry.bDepthTest == Desc.bDepthTest && Entry.bDepthWrite == Desc.bDepthWrite
			&& Entry.DepthCompareOp == Desc.DepthCompareOp && Entry.CullMode == Desc.CullMode
			&& Entry.FrontFace == Desc.FrontFace && Entry.bDepthBias == Desc.bDepthBias
			&& Entry.DepthBiasConstant == Desc.DepthBiasConstant
			&& Entry.DepthBiasSlope == Desc.DepthBiasSlope && Entry.Handle.IsValid())
		{
			return Entry.Handle;
		}
	}

	const FRHIPipelineHandle Created = RHILease->CreateGraphicsPipeline(Desc);
	if (!Created.IsValid())
	{
		MAHO_LOG_ERROR("RDG", "graphics pipeline creation failed ('{}')", Desc.DebugName);
		return {};
	}

	FPipelineCacheEntry Entry{};
	Entry.Hash                       = Hash;
	Entry.ColorFormat                = Desc.ColorFormat;
	Entry.DepthFormat                = Desc.DepthFormat;
	Entry.PushConstantBytes          = Desc.PushConstantBytes;
	Entry.UniformBindingCount        = Desc.UniformBindingCount;
	Entry.SampledTextureBindingCount = Desc.SampledTextureBindingCount;
	Entry.StorageBufferBindingCount  = Desc.StorageBufferBindingCount;
	Entry.StorageImageBindingCount   = Desc.StorageImageBindingCount;
	Entry.bAlphaBlend                = Desc.bAlphaBlend;
	Entry.BlendMode                  = Desc.BlendMode;
	Entry.bUseBindlessSet1           = Desc.bUseBindlessSet1;
	Entry.bDepthTest                 = Desc.bDepthTest;
	Entry.bDepthWrite                = Desc.bDepthWrite;
	Entry.DepthCompareOp             = Desc.DepthCompareOp;
	Entry.CullMode                   = Desc.CullMode;
	Entry.FrontFace                  = Desc.FrontFace;
	Entry.bDepthBias                 = Desc.bDepthBias;
	Entry.DepthBiasConstant          = Desc.DepthBiasConstant;
	Entry.DepthBiasSlope             = Desc.DepthBiasSlope;
	Entry.Handle                     = Created;
	PipelineCache.push_back(Entry);
	return Created;
}

FRHIComputePipelineHandle FRDGModule::GetOrCreateComputePipeline(const FRHIComputePipelineDesc& Desc)
{
	if (!RHILease || bStopping.load(std::memory_order_acquire))
	{
		return {};
	}

	const std::uint64_t Hash = HashComputePipelineDesc(Desc);
	for (const FComputePipelineCacheEntry& Entry : ComputePipelineCache)
	{
		if (Entry.Hash == Hash && Entry.PushConstantBytes == Desc.PushConstantBytes
			&& Entry.UniformBindingCount == Desc.UniformBindingCount
			&& Entry.SampledTextureBindingCount == Desc.SampledTextureBindingCount
			&& Entry.StorageBufferBindingCount == Desc.StorageBufferBindingCount
			&& Entry.StorageImageBindingCount == Desc.StorageImageBindingCount
			&& Entry.bUseBindlessSet1 == Desc.bUseBindlessSet1 && Entry.Handle.IsValid())
		{
			return Entry.Handle;
		}
	}

	const FRHIComputePipelineHandle Created = RHILease->CreateComputePipeline(Desc);
	if (!Created.IsValid())
	{
		MAHO_LOG_ERROR("RDG", "compute pipeline creation failed ('{}')", Desc.DebugName);
		return {};
	}

	FComputePipelineCacheEntry Entry{};
	Entry.Hash                       = Hash;
	Entry.PushConstantBytes          = Desc.PushConstantBytes;
	Entry.UniformBindingCount        = Desc.UniformBindingCount;
	Entry.SampledTextureBindingCount = Desc.SampledTextureBindingCount;
	Entry.StorageBufferBindingCount  = Desc.StorageBufferBindingCount;
	Entry.StorageImageBindingCount   = Desc.StorageImageBindingCount;
	Entry.bUseBindlessSet1           = Desc.bUseBindlessSet1;
	Entry.Handle                     = Created;
	ComputePipelineCache.push_back(Entry);
	return Created;
}

void FRDGModule::ReleasePipelineCache()
{
	if (RHILease)
	{
		for (FPipelineCacheEntry& Entry : PipelineCache)
		{
			if (Entry.Handle.IsValid())
			{
				RHILease->DestroyPipeline(Entry.Handle);
			}
		}
		for (FComputePipelineCacheEntry& Entry : ComputePipelineCache)
		{
			if (Entry.Handle.IsValid())
			{
				RHILease->DestroyComputePipeline(Entry.Handle);
			}
		}
	}
	PipelineCache.clear();
	ComputePipelineCache.clear();
}

// ── GPU timings ────────────────────────────────────────────────────────────────────────────

FTaskHandle FRDGModule::AddTimingReadbackTask(FTaskSystem& System, FTaskHandle Admission)
{
	if (!Builder.IsGpuTimingEnabled())
	{
		return KInvalidTaskHandle;
	}

	FRDGBuilder* BuilderPtr = &Builder;
	FRDGModule*  Self       = this;

	return System.AddTask("RDG.ReadGpuTimings",
		[BuilderPtr, Self, Admission](FTaskBuilder& TaskBuilder)
		{
			TaskBuilder.DependsOn(Admission);
			return [BuilderPtr, Self]()
			{
				std::vector<FRDGPassGpuTiming> Timings;
				(void)BuilderPtr->CollectGpuTimings(Timings);
				Self->PublishGpuTimings(std::move(Timings));
			};
		});
}

bool FRDGModule::GetLastFrameGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings) const
{
	const std::lock_guard Lock(TimingMutex);
	OutTimings = LastFrameGpuTimings;
	return !OutTimings.empty();
}

void FRDGModule::PublishGpuTimings(std::vector<FRDGPassGpuTiming>&& Timings)
{
	const std::lock_guard Lock(TimingMutex);
	LastFrameGpuTimings = std::move(Timings);
}

// ── Frame construction ─────────────────────────────────────────────────────────────────────

FRHIExtent2D FRDGModule::ResolveSwapchainExtent()
{
	const FRHIExtent2D Fallback{ KFallbackTargetWidth, KFallbackTargetHeight };
	if (!RHILease)
	{
		return Fallback;
	}

	const FRHIExtent2D SwapchainExtent = RHILease->GetSwapchainExtent();
	if (SwapchainExtent.Width > 0 && SwapchainExtent.Height > 0)
	{
		LastSwapchainExtent = SwapchainExtent;
		return SwapchainExtent;
	}

	if (LastSwapchainExtent.Width > 0 && LastSwapchainExtent.Height > 0)
	{
		return LastSwapchainExtent;
	}
	LastSwapchainExtent = Fallback;
	return LastSwapchainExtent;
}

FTaskHandle FRDGModule::AddPresentAndSubmitPasses(FTaskSystem& System, std::size_t Slot,
	FTaskHandle TimingReadback)
{
	IRHI* const             Rhi                 = &*RHILease;
	std::atomic<bool>*      RecordFailed        = Builder.GetActiveRecordFailedFlag();
	std::atomic<bool>*      SubmitSucceededFlag = &bLastSubmitSucceeded;
	const FRDGTextureHandle PresentSourceHandle = Builder.GetPresentSource();
	const FRHITextureHandle PresentSrcTexture   = Builder.ResolveActiveTexture(PresentSourceHandle);
	const std::uint32_t     RecordedPassCount   = Builder.GetPassCount();
	const std::span<const FRHICommandListHandle> RecordedHandles = Builder.GetPassCommandHandles();

	FTaskHandle PresentHandle{};
	if (PresentSourceHandle.IsValid())
	{
		PresentHandle = Builder.AddPass("RDG.PresentPass",
			[this, PresentSourceHandle, RecordedPassCount,
				RecordedHandles](IRDGPassBuilder& Pass) -> FRDGExecuteFn
			{
				if (!Pass.ReadTexture(PresentSourceHandle, ERHITextureState::TransferSrc))
				{
					return {};
				}

				FTaskBuilder& TaskBuilder = Pass.GetTaskBuilder();
				for (std::uint32_t Index = 0; Index < RecordedPassCount; ++Index)
				{
					TaskBuilder.DependsOn(Builder.GetPassTaskHandle(Index));
				}
				(void)TaskBuilder.ReadSpan(RecordedHandles);

				return [](const FRDGPassContext&) {};
			});

		if (Builder.HasBuildError())
		{
			return KInvalidTaskHandle;
		}
	}

	const std::span<const FRHICommandListHandle> AllHandles = Builder.GetPassCommandHandles();
	LastSubmitTaskHandle = System.AddTask("RDG.SubmitFrame",
		[Rhi, Slot, PresentSrcTexture, AllHandles, PresentHandle, TimingReadback,
			RecordFailed, SubmitSucceededFlag](FTaskBuilder& TaskBuilder)
		{
			auto CommandHandles = TaskBuilder.ReadSpan(AllHandles);
			if (PresentHandle.IsValid())
			{
				TaskBuilder.DependsOn(PresentHandle);
			}
			if (TimingReadback.IsValid())
			{
				TaskBuilder.DependsOn(TimingReadback);
			}
			return [Rhi, Slot, PresentSrcTexture, CommandHandles, RecordFailed,
				SubmitSucceededFlag]()
			{
				if (RecordFailed != nullptr && RecordFailed->load(std::memory_order_acquire))
				{
					MAHO_LOG_ERROR("RDG",
						"aborting SubmitFrameAndPresent on slot {}: a pass failed to acquire a command list",
						Slot);
					SubmitSucceededFlag->store(false, std::memory_order_release);
					return;
				}

				std::vector<FRHICommandListHandle> Submit;
				Submit.reserve(CommandHandles.size());
				for (std::size_t Index = 0; Index < CommandHandles.size(); ++Index)
				{
					const FRHICommandListHandle Handle = CommandHandles[Index];
					if (Handle.IsValid())
					{
						Submit.push_back(Handle);
					}
				}

				const bool bOk = Rhi->SubmitFrameAndPresent(Slot, Submit, PresentSrcTexture);
				SubmitSucceededFlag->store(bOk, std::memory_order_release);
				if (!bOk)
				{
					MAHO_LOG_ERROR("RDG", "SubmitFrameAndPresent failed (slot={}, lists={})", Slot,
						Submit.size());
				}
			};
		});

	return LastSubmitTaskHandle;
}

bool FRDGModule::BuildFrame(FTaskSystem& System, const FFrameAdvance& Adv)
{
	return RunFrameInternal(System, Adv, true, nullptr);
}

bool FRDGModule::ExecuteFrame(FTaskSystem& System, const FFrameAdvance& Adv,
	FRDGFrameSetupFn SetupFn, bool bIncludeRegisteredFeatures)
{
	return RunFrameInternal(System, Adv, bIncludeRegisteredFeatures, &SetupFn);
}

bool FRDGModule::RunFrameInternal(FTaskSystem& System, const FFrameAdvance& Adv,
	bool bRunFeatures, FRDGFrameSetupFn* CustomSetup)
{
	bLastSubmitSucceeded.store(false, std::memory_order_release);
	LastSubmitTaskHandle = KInvalidTaskHandle;

	if (!bInitialized || !RHILease || FrameSlotCount == 0
		|| bStopping.load(std::memory_order_acquire))
	{
		return false;
	}

	const std::size_t Slot = Adv.Slot % FrameSlotCount;
	FrameNumber            = Adv.Frame;
	FrameExtent            = ResolveSwapchainExtent();

	ReapRetiredTextures(FrameNumber);

	IRHI* const       Rhi       = &*RHILease;
	const FTaskHandle Admission = System.AddTask("RDG.BeginFrameSlot",
		[Rhi, Slot](FTaskBuilder&)
		{
			return [Rhi, Slot]() { Rhi->BeginFrameSlot(Slot); };
		});

	std::vector<FRDGNamedTarget> NamedTargets = SnapshotNamedTargets(Slot);
	FNamedTargetResolveContext   ResolveContext{ this, Slot };

	FRDGFrameDesc FrameDesc{};
	FrameDesc.SwapchainExtent     = FrameExtent;
	FrameDesc.NamedTargets        = NamedTargets;
	FrameDesc.NamedTargetUserData = &ResolveContext;
	FrameDesc.ResolveNamedTarget  = &FRDGModule::ResolveNamedTargetCallback;

	Builder.BeginFrame(System, Slot, FrameDesc, Admission, Adv.Frame);
	const FTaskHandle TimingReadback = AddTimingReadbackTask(System, Admission);

	if (bRunFeatures && !Features.empty())
	{
		// Deterministic priority order (ascending); registration order breaks ties.
		std::vector<IRDGFeature*> Ordered = Features;
		std::stable_sort(Ordered.begin(), Ordered.end(),
			[](const IRDGFeature* Lhs, const IRDGFeature* Rhs) noexcept
			{
				const std::int32_t P0 = (Lhs != nullptr) ? Lhs->GetPriority() : 0;
				const std::int32_t P1 = (Rhs != nullptr) ? Rhs->GetPriority() : 0;
				return P0 < P1;
			});

		for (IRDGFeature* Feature : Ordered)
		{
			if (Feature != nullptr)
			{
				Feature->SetupPasses(Builder, Adv);
			}
		}
	}

	if (CustomSetup != nullptr && *CustomSetup)
	{
		(*CustomSetup)(Builder, Adv);
	}

	if (Builder.HasBuildError())
	{
		MAHO_LOG_ERROR("RDG", "aborting frame {} submit: build errors occurred during pass setup",
			Adv.Frame);
		// Wait out already-enqueued tasks in this slot before returning false so no partial frame
		// is ever submitted and the slot stays clean for the next frame.
		const std::uint32_t Count = Builder.GetPassCount();
		std::vector<FTaskHandle> Pending;
		Pending.reserve(Count + 2);
		Pending.push_back(Admission);
		if (TimingReadback.IsValid())
		{
			Pending.push_back(TimingReadback);
		}
		for (std::uint32_t Index = 0; Index < Count; ++Index)
		{
			const FTaskHandle PassTask = Builder.GetPassTaskHandle(Index);
			if (PassTask.IsValid())
			{
				Pending.push_back(PassTask);
			}
		}
		Builder.EndFrame();
		for (const FTaskHandle Task : Pending)
		{
			if (Task.IsValid())
			{
				System.Wait(Task);
			}
		}
		return false;
	}

	const FTaskHandle SubmitHandle = AddPresentAndSubmitPasses(System, Slot, TimingReadback);
	const bool        bOk          = SubmitHandle.IsValid() && !Builder.HasBuildError();
	Builder.EndFrame();
	return bOk;
}

} // namespace

} // namespace Maho::RDG

static constexpr const char* KRDGDependencies[] = { "RHI", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::RDG::FRDGModule, "RDG", KRDGDependencies)
