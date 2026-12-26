// Adapted from Maho2 Render (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief `MahoRDG` module entry: pure mechanism `IRDGService` implementation (graph
///        scheduling, named persistent render targets, content-hashed PSO cache, GPU timing).

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <RDG/IRDG.h>
#include <Runtime/Async/Owner.h>
#include <RHI/IRHI.h>

#include "RDGBuilder.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Maho::RDG
{

namespace
{

inline constexpr std::size_t   KMaxRenderSlots       = KMaxRDGSlots;

// Only cache misses take a copy. The lookup key includes the binary language even if
// two stages have identical bytes, and never assumes alignment or a word-sized payload.
struct FCachedShader
{
	ERHIShaderFormat Format = ERHIShaderFormat::Unknown;
	std::vector<std::byte> Bytes;

	void Assign(FRHIShaderBytecode Shader)
	{
		Format = Shader.Format;
		Bytes.assign(Shader.Bytes.begin(), Shader.Bytes.end());
	}

	[[nodiscard]] bool Matches(FRHIShaderBytecode Shader) const noexcept
	{
		return Format == Shader.Format && Bytes.size() == Shader.Bytes.size()
			&& std::equal(Bytes.begin(), Bytes.end(), Shader.Bytes.begin());
	}
};

void MixShader(FRHIShaderBytecode Shader, const auto& Mix) noexcept
{
	Mix(static_cast<std::uint64_t>(Shader.Format));
	Mix(Shader.Bytes.size());
	auto Remaining = Shader.Bytes;
	while (!Remaining.empty())
	{
		std::uint64_t Part = 0;
		const auto Count = (std::min)(Remaining.size(), sizeof(Part));
		std::memcpy(&Part, Remaining.data(), Count);
		Mix(Part);
		Remaining = Remaining.subspan(Count);
	}
}

struct FPipelineCacheEntry
{
	std::uint64_t                                          Hash                       = 0;
	FCachedShader VertexShader;
	FCachedShader FragmentShader;
	std::vector<FRHIVertexBinding>                         VertexBindings;
	std::vector<FRHIVertexAttribute>                       VertexAttributes;
	std::array<ERHIFormat, KMaxRHIColorAttachments>        ColorFormats{};
	std::uint32_t                                          ColorAttachmentCount       = 0;
	std::array<ERHIBlendModeType, KMaxRHIColorAttachments> ColorBlendModes{};
	ERHIFormat                                             DepthFormat                = ERHIFormat::Unknown;
	std::uint32_t                                          PushConstantBytes          = 0;
	std::uint32_t                                          UniformBindingCount        = 0;
	std::uint32_t                                          SampledTextureBindingCount = 0;
	std::uint32_t                                          StorageBufferBindingCount  = 0;
	std::uint32_t                                          StorageImageBindingCount   = 0;
	bool                                                   bUseBindless               = false;
	bool                                                   bDepthTest                 = true;
	bool                                                   bDepthWrite                = true;
	ERHICompareOp                                          DepthCompareOp             = ERHICompareOp::Greater;
	bool                                                   bStencilTest               = false;
	FRHIStencilFaceState                                   StencilFront{};
	FRHIStencilFaceState                                   StencilBack{};
	ERHIPrimitiveTopology                                  Topology                   = ERHIPrimitiveTopology::TriangleList;
	ERHIPolygonMode                                        PolygonMode                = ERHIPolygonMode::Fill;
	ERHICullMode                                           CullMode                   = ERHICullMode::Back;
	ERHIFrontFace                                          FrontFace                  = ERHIFrontFace::CounterClockwise;
	bool                                                   bDepthClamp                = false;
	bool                                                   bDepthBias                 = false;
	float                                                  DepthBiasConstant          = 0.0f;
	float                                                  DepthBiasSlope             = 0.0f;
	ERHISampleCount                                        SampleCount                = ERHISampleCount::Count1;
	FRHIPipelineHandle                                     Handle{};
};

[[nodiscard]] bool SameVertexBindings(const std::vector<FRHIVertexBinding>& A,
	std::span<const FRHIVertexBinding> B) noexcept
{
	if (A.size() != B.size())
	{
		return false;
	}
	for (std::size_t I = 0; I < A.size(); ++I)
	{
		if (A[I].Binding != B[I].Binding || A[I].Stride != B[I].Stride
			|| A[I].bPerInstance != B[I].bPerInstance)
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] bool SameVertexAttributes(const std::vector<FRHIVertexAttribute>& A,
	std::span<const FRHIVertexAttribute> B) noexcept
{
	if (A.size() != B.size())
	{
		return false;
	}
	for (std::size_t I = 0; I < A.size(); ++I)
	{
		if (A[I].Location != B[I].Location || A[I].Binding != B[I].Binding
			|| A[I].Format != B[I].Format || A[I].Offset != B[I].Offset)
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] bool SameStencilFace(const FRHIStencilFaceState& A, const FRHIStencilFaceState& B) noexcept
{
	return A.FailOp == B.FailOp && A.PassOp == B.PassOp && A.DepthFailOp == B.DepthFailOp
		&& A.CompareOp == B.CompareOp && A.CompareMask == B.CompareMask
		&& A.WriteMask == B.WriteMask && A.Reference == B.Reference;
}

[[nodiscard]] bool MatchesGraphicsPipeline(const FPipelineCacheEntry& Entry,
	const FRHIGraphicsPipelineDesc& Desc, std::uint64_t Hash) noexcept
{
	return Entry.Hash == Hash && Entry.Handle.IsValid()
		&& Entry.ColorAttachmentCount == Desc.ColorAttachmentCount
		&& Entry.ColorFormats == Desc.ColorFormats
		&& Entry.ColorBlendModes == Desc.ColorBlendModes
		&& Entry.DepthFormat == Desc.DepthFormat
		&& Entry.PushConstantBytes == Desc.PushConstantBytes
		&& Entry.UniformBindingCount == Desc.UniformBindingCount
		&& Entry.SampledTextureBindingCount == Desc.SampledTextureBindingCount
		&& Entry.StorageBufferBindingCount == Desc.StorageBufferBindingCount
		&& Entry.StorageImageBindingCount == Desc.StorageImageBindingCount
		&& Entry.bUseBindless == Desc.bUseBindless
		&& Entry.bDepthTest == Desc.bDepthTest && Entry.bDepthWrite == Desc.bDepthWrite
		&& Entry.DepthCompareOp == Desc.DepthCompareOp
		&& Entry.bStencilTest == Desc.bStencilTest
		&& SameStencilFace(Entry.StencilFront, Desc.StencilFront)
		&& SameStencilFace(Entry.StencilBack, Desc.StencilBack)
		&& Entry.Topology == Desc.Topology && Entry.PolygonMode == Desc.PolygonMode
		&& Entry.CullMode == Desc.CullMode
		&& Entry.FrontFace == Desc.FrontFace && Entry.bDepthClamp == Desc.bDepthClamp
		&& Entry.bDepthBias == Desc.bDepthBias
		&& Entry.DepthBiasConstant == Desc.DepthBiasConstant
		&& Entry.DepthBiasSlope == Desc.DepthBiasSlope
		&& Entry.SampleCount == Desc.SampleCount
		&& SameVertexBindings(Entry.VertexBindings, Desc.VertexBindings)
		&& SameVertexAttributes(Entry.VertexAttributes, Desc.VertexAttributes)
		&& Entry.VertexShader.Matches(Desc.VertexShader)
		&& Entry.FragmentShader.Matches(Desc.FragmentShader);
}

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
		Mix(std::bit_cast<std::uint32_t>(Value == 0.0f ? 0.0f : Value));
	};
	const auto MixStencil = [&Mix](const FRHIStencilFaceState& Face) noexcept
	{
		Mix(static_cast<std::uint64_t>(Face.FailOp));
		Mix(static_cast<std::uint64_t>(Face.PassOp));
		Mix(static_cast<std::uint64_t>(Face.DepthFailOp));
		Mix(static_cast<std::uint64_t>(Face.CompareOp));
		Mix(Face.CompareMask);
		Mix(Face.WriteMask);
		Mix(Face.Reference);
	};

	MixShader(Desc.VertexShader, Mix);
	Mix(0x9E3779B97F4A7C15ull);
	MixShader(Desc.FragmentShader, Mix);
	Mix(0x517CC1B727220A95ull);
	Mix(Desc.VertexBindings.size());
	for (const FRHIVertexBinding& Binding : Desc.VertexBindings)
	{
		Mix(Binding.Binding);
		Mix(Binding.Stride);
		Mix(Binding.bPerInstance ? 1u : 0u);
	}
	Mix(0x94D049BB133111EBull);
	Mix(Desc.VertexAttributes.size());
	for (const FRHIVertexAttribute& Attribute : Desc.VertexAttributes)
	{
		Mix(Attribute.Location);
		Mix(Attribute.Binding);
		Mix(static_cast<std::uint64_t>(Attribute.Format));
		Mix(Attribute.Offset);
	}
	Mix(Desc.ColorAttachmentCount);
	for (std::uint32_t Index = 0; Index < Desc.ColorAttachmentCount; ++Index)
	{
		Mix(static_cast<std::uint64_t>(Desc.ColorFormats[Index]));
		Mix(static_cast<std::uint64_t>(Desc.ColorBlendModes[Index]));
	}
	Mix(static_cast<std::uint64_t>(Desc.DepthFormat));
	Mix(Desc.PushConstantBytes);
	Mix(Desc.UniformBindingCount);
	Mix(Desc.SampledTextureBindingCount);
	Mix(Desc.StorageBufferBindingCount);
	Mix(Desc.StorageImageBindingCount);
	Mix(Desc.bUseBindless ? 1u : 0u);
	Mix(Desc.bDepthTest ? 1u : 0u);
	Mix(Desc.bDepthWrite ? 1u : 0u);
	Mix(static_cast<std::uint64_t>(Desc.DepthCompareOp));
	Mix(Desc.bStencilTest ? 1u : 0u);
	if (Desc.bStencilTest)
	{
		MixStencil(Desc.StencilFront);
		MixStencil(Desc.StencilBack);
	}
	Mix(static_cast<std::uint64_t>(Desc.Topology));
	Mix(static_cast<std::uint64_t>(Desc.PolygonMode));
	Mix(static_cast<std::uint64_t>(Desc.CullMode));
	Mix(static_cast<std::uint64_t>(Desc.FrontFace));
	Mix(Desc.bDepthClamp ? 1u : 0u);
	Mix(Desc.bDepthBias ? 1u : 0u);
	MixFloat(Desc.DepthBiasConstant);
	MixFloat(Desc.DepthBiasSlope);
	Mix(static_cast<std::uint64_t>(Desc.SampleCount));
	return Hash;
}

struct FComputePipelineCacheEntry
{
	std::uint64_t              Hash                       = 0;
	FCachedShader ComputeShader;
	std::uint32_t              PushConstantBytes          = 0;
	std::uint32_t              UniformBindingCount        = 0;
	std::uint32_t              SampledTextureBindingCount = 0;
	std::uint32_t              StorageBufferBindingCount  = 0;
	std::uint32_t              StorageImageBindingCount   = 0;
	bool                       bUseBindless               = false;
	FRHIComputePipelineHandle  Handle{};
};

[[nodiscard]] bool MatchesComputePipeline(const FComputePipelineCacheEntry& Entry,
	const FRHIComputePipelineDesc& Desc, std::uint64_t Hash) noexcept
{
	return Entry.Hash == Hash && Entry.Handle.IsValid()
		&& Entry.PushConstantBytes == Desc.PushConstantBytes
		&& Entry.UniformBindingCount == Desc.UniformBindingCount
		&& Entry.SampledTextureBindingCount == Desc.SampledTextureBindingCount
		&& Entry.StorageBufferBindingCount == Desc.StorageBufferBindingCount
		&& Entry.StorageImageBindingCount == Desc.StorageImageBindingCount
		&& Entry.bUseBindless == Desc.bUseBindless
		&& Entry.ComputeShader.Matches(Desc.ComputeShader);
}

[[nodiscard]] std::uint64_t HashComputePipelineDesc(const FRHIComputePipelineDesc& Desc) noexcept
{
	std::uint64_t Hash = 1469598103934665603ull;
	const auto    Mix  = [&Hash](std::uint64_t Value) noexcept
	{
		Hash ^= Value;
		Hash *= 1099511628211ull;
	};

	MixShader(Desc.ComputeShader, Mix);
	Mix(0x9E3779B97F4A7C15ull);
	Mix(Desc.PushConstantBytes);
	Mix(Desc.UniformBindingCount);
	Mix(Desc.SampledTextureBindingCount);
	Mix(Desc.StorageBufferBindingCount);
	Mix(Desc.StorageImageBindingCount);
	Mix(Desc.bUseBindless ? 1u : 0u);
	return Hash;
}

struct FScopedModuleAsyncCounter
{
	std::atomic<std::uint32_t>* Counter = nullptr;

	FScopedModuleAsyncCounter() noexcept = default;
	explicit FScopedModuleAsyncCounter(std::atomic<std::uint32_t>* InCounter) noexcept
		: Counter(InCounter)
	{
		if (Counter != nullptr)
		{
			Counter->fetch_add(1, std::memory_order_acq_rel);
		}
	}
	FScopedModuleAsyncCounter(const FScopedModuleAsyncCounter&) = delete;
	FScopedModuleAsyncCounter& operator=(const FScopedModuleAsyncCounter&) = delete;
	FScopedModuleAsyncCounter(FScopedModuleAsyncCounter&& Other) noexcept
		: Counter(Other.Counter)
	{
		Other.Counter = nullptr;
	}
	FScopedModuleAsyncCounter& operator=(FScopedModuleAsyncCounter&& Other) noexcept
	{
		if (this != &Other)
		{
			Release();
			Counter       = Other.Counter;
			Other.Counter = nullptr;
		}
		return *this;
	}
	~FScopedModuleAsyncCounter() noexcept { Release(); }

	void Release() noexcept
	{
		if (Counter != nullptr)
		{
			Counter->fetch_sub(1, std::memory_order_acq_rel);
			Counter = nullptr;
		}
	}
};

struct FNamedRenderTarget
{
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

	bool Initialize(const FWorkerPool& InPool) override;
	void Shutdown() override;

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
	[[nodiscard]] std::size_t GetCachedPipelineCount() const noexcept override
	{
		const std::lock_guard Lock(PipelineMutex);
		return PipelineCache.size();
	}
	[[nodiscard]] std::size_t GetCachedComputePipelineCount() const noexcept override
	{
		const std::lock_guard Lock(PipelineMutex);
		return ComputePipelineCache.size();
	}

	// ── IRDGService: timings & state ───────────────────────────────────────────────────────

	bool GetLastGraphGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings) const override;
	[[nodiscard]] FRDGCompileStats GetLastCompileStats() const noexcept override { return Builder.GetLastCompileStats(); }
	bool GetLastCompiledGraphSnapshot(FRDGGraphInspectSnapshot& OutSnapshot) const override
	{
		return Builder.GetLastCompiledGraphSnapshot(OutSnapshot);
	}
	void EnumerateRenderTargets(std::vector<FRDGNamedTargetInspectInfo>& OutTargets) const override
	{
		const std::lock_guard Lock(TargetMutex);
		OutTargets.clear();
		OutTargets.reserve(RenderTargets.size());
		for (const auto& [Name, Target] : RenderTargets)
		{
			OutTargets.push_back(FRDGNamedTargetInspectInfo{
				Name, Target.Desc.Width, Target.Desc.Height, Target.Desc.Format });
		}
	}
	[[nodiscard]] FTaskHandle      GetLastSubmitTaskHandle() const noexcept override { return LastSubmitTaskHandle; }
	[[nodiscard]] bool LastSubmitSucceeded() const noexcept override
	{
		const auto Slot = LastSubmitSlot.load(std::memory_order_acquire);
		return Slot < KMaxRenderSlots && SlotInFlightTasks[Slot].Succeeded.load(std::memory_order_acquire);
	}
	[[nodiscard]] bool WaitForSubmissions() noexcept override;
	[[nodiscard]] bool         IsInitialized() const noexcept override { return bInitialized; }
	[[nodiscard]] std::size_t  GetSlotCount() const noexcept override { return SlotCount; }
	[[nodiscard]] std::size_t  GetTransientTextureCreateCount() const noexcept override { return Builder.GetTransientCreateCount(); }
	[[nodiscard]] std::size_t  GetTransientTextureReuseCount() const noexcept override { return Builder.GetTransientReuseCount(); }
	[[nodiscard]] std::size_t  GetTransientBufferCreateCount() const noexcept override { return Builder.GetTransientBufferCreateCount(); }
	[[nodiscard]] std::size_t  GetTransientBufferReuseCount() const noexcept override { return Builder.GetTransientBufferReuseCount(); }

protected:
	::Maho::Detail::IRDGRecording* OpenGraph(FTaskSystem* External, FRDGGraphOptions Options) override;
	bool ExecuteGraph() noexcept override;
	void AbortGraph() noexcept override;

private:
	struct FNamedTargetResolveContext
	{
		const FRDGModule* Module = nullptr;
		std::size_t       Slot   = 0;
	};

	// A task wait may run callbacks on the driver. Reserve the service before
	// entering Async, including the interval before a recording exists.
	struct FDriverScope
	{
		bool& Busy;
		~FDriverScope() { Busy = false; }
	};
	bool bDriving = false;

	struct FOpenGraphState
	{
		[[nodiscard]] bool IsOpen() const noexcept { return System != nullptr; }
		bool                       bClosing = false;
		FTaskSystem*               System = nullptr;
		std::size_t                Slot = 0;
		std::uint64_t              TaskEpoch = 0;
		bool                       bExternalTasks = false;
		FTaskHandle                Admission{};
		FTaskHandle                TimingReadback{};
		FNamedTargetResolveContext ResolveContext{};
	};

	struct FSlotInFlightTask
	{
		FTaskSystem* System = nullptr;
		FTaskHandle  Handle{};
		std::atomic<bool> Succeeded{ false };
		std::vector<FRHITextureHandle> Retired;
	};

	void RetireSubmission(FSlotInFlightTask& Task) noexcept;
	[[nodiscard]] bool DrainSubmissions() noexcept;
	void DrainAndCloseGraph() noexcept;
	static bool ResolveNamedTargetCallback(const void* UserData, std::string_view Name,
		FRDGNamedTarget& OutTarget);
	[[nodiscard]] bool ResolveNamedTargetForSlot(std::size_t Slot, std::string_view Name,
		FRDGNamedTarget& OutTarget) const;
	void ReleasePipelineCache();
	void ReleaseNamedTargets();
	void ReleaseRetiredTextures();
	void RetireTarget(const FNamedRenderTarget& Target);
	[[nodiscard]] FTaskHandle AddTimingReadbackTask(FTaskSystem& System, std::size_t Slot,
		FTaskHandle Admission, std::uint64_t Source);

	const FServiceRegistry* Services = nullptr;
	// Lifetime-protected lease on IRHI held for the duration of Initialize..Shutdown.
	TServiceLease<IAsyncRuntime> AsyncLease;
	TServiceLease<IRHI>          RHILease;
	const FWorkerPool*           Pool = nullptr;
	std::size_t                  SlotCount = 0;

	mutable std::mutex                                              PipelineMutex;
	std::vector<FPipelineCacheEntry>                                PipelineCache;
	std::unordered_multimap<std::uint64_t, std::size_t>             PipelineHashIndex;
	std::vector<FComputePipelineCacheEntry>                         ComputePipelineCache;
	std::unordered_multimap<std::uint64_t, std::size_t>             ComputePipelineHashIndex;

	mutable std::mutex             TimingMutex;
	std::vector<FRDGPassGpuTiming> LastGraphGpuTimings;
	std::uint64_t                 LastTimingGraphId = 0; // Protected by TimingMutex.
	bool                           bGpuTimingsEnabled = false; // Driver thread only.

	mutable std::mutex                                    TargetMutex;
	std::map<std::string, FNamedRenderTarget, std::less<>> RenderTargets;
	std::vector<FRHITextureHandle>                        RetiredTextures;

	FGraphCompiler                                   Builder;
	FOpenGraphState                                  CurrentGraph{};
	std::array<FSlotInFlightTask, KMaxRenderSlots>   SlotInFlightTasks{};
	FTaskHandle                                      LastSubmitTaskHandle{};
	std::atomic<std::uint32_t>                       PendingAsyncTaskCount{ 0 };
	std::atomic<std::size_t>                         LastSubmitSlot{ KMaxRenderSlots };
	FSlotInFlightTask*                               SubmitTail = nullptr;
	FSlotInFlightTask*                               PresentationTail = nullptr;
	bool                                             bRetiredFailure = false;
	std::atomic<bool>                                bStopping{ false };
	bool                                             bInitialized = false;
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
	if (bDriving || CurrentGraph.IsOpen() || PendingAsyncTaskCount.load(std::memory_order_acquire) != 0)
	{
		return EModuleStopStatus::Pending;
	}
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

bool FRDGModule::Initialize(const FWorkerPool& InPool)
{
	if (bDriving || bStopping.load(std::memory_order_acquire)) return false;
	if (bInitialized) return Pool == &InPool && RHILease->IsInitialized()
		&& SlotCount == RHILease->GetFramesInFlight();

	const FServiceRegistry& Registry = Services ? *Services : GetServiceRegistry();
	auto AcquiredRHI = GetRHI(Registry);
	if (!AcquiredRHI || !AcquiredRHI->IsInitialized())
	{
		MAHO_LOG_ERROR("RDG", "Initialize requires an initialized IRHI service");
		return false;
	}

	const auto InSlotCount = AcquiredRHI->GetFramesInFlight();
	if (!Builder.Initialize(*AcquiredRHI, InPool, InSlotCount)) return false;
	RHILease       = std::move(AcquiredRHI);
	Pool           = &InPool;
	SlotCount = InSlotCount;
	bInitialized = true;

	MAHO_LOG_INFO("RDG", "initialized: {} ring slots", SlotCount);
	return true;
}

void FRDGModule::RetireSubmission(FSlotInFlightTask& Task) noexcept
{
	if (Task.System == nullptr) return;
	Task.System->Wait(Task.Handle);
	// The submit task joins previous submits, including all their record tasks.
	// RHI owns GPU-side deferred destruction from this point on.
	for (auto Texture : Task.Retired) RHILease->DestroyTexture(Texture);
	Task.Retired.clear();
	bRetiredFailure |= !Task.Succeeded.load(std::memory_order_acquire);
	if (SubmitTail == &Task) SubmitTail = nullptr;
	if (PresentationTail == &Task) PresentationTail = nullptr;
	Task.System = nullptr;
	Task.Handle = {};
}

bool FRDGModule::WaitForSubmissions() noexcept
{
	if (CurrentGraph.bClosing || Builder.IsInSetup() || std::exchange(bDriving, true)) return false;
	const FDriverScope Scope{bDriving};
	return DrainSubmissions();
}

bool FRDGModule::DrainSubmissions() noexcept
{
	for (auto& Task : SlotInFlightTasks) RetireSubmission(Task);
	if (!CurrentGraph.IsOpen()) ReleaseRetiredTextures();
	return !std::exchange(bRetiredFailure, false);
}

void FRDGModule::Shutdown()
{
	if (!RHILease && !bInitialized)
	{
		return;
	}

	if (CurrentGraph.bClosing)
	{
		// CPU claim callbacks must not tear down the arrays captured by recording tasks.
		Builder.RejectGraph();
		return;
	}
	if (std::exchange(bDriving, true)) return;
	const FDriverScope Scope{bDriving};
	InvalidateGraph();
	if (CurrentGraph.IsOpen())
	{
		MAHO_LOG_WARN("RDG", "Shutdown called with an open graph, aborting and draining slot");
		DrainAndCloseGraph();
	}

	// Ensure every submitted recording/timing/submit task across all ring slots has finished
	// before tearing down pipelines, render targets, or `Builder` slot states.
	if (!DrainSubmissions())
	{
		MAHO_LOG_ERROR("RDG", "asynchronous graph failure during shutdown");
	}
	if (RHILease && !RHILease->WaitIdle())
	{
		MAHO_LOG_ERROR("RDG", "device drain failed, pending GPU objects remain owned by the device");
	}

	ReleasePipelineCache();
	ReleaseNamedTargets();

	{
		const std::lock_guard Lock(TimingMutex);
		LastGraphGpuTimings.clear();
		LastTimingGraphId = 0;
		bGpuTimingsEnabled = false;
	}
	Builder.Shutdown();
	LastSubmitTaskHandle = {};
	LastSubmitSlot.store(KMaxRenderSlots, std::memory_order_release);
	for (auto& Task : SlotInFlightTasks) Task.Succeeded.store(false, std::memory_order_release);

	if (RHILease)
	{
		RHILease.Reset();
	}

	AsyncLease.Reset();
	Pool         = nullptr;
	SlotCount    = 0;
	bInitialized = false;
}

// ── Named persistent render targets ───────────────────────────────────────────────────────

bool FRDGModule::CreateOrResizeRenderTarget(std::string_view Name, const FRHITextureDesc& Desc)
{
	if (!RHILease || !bInitialized || SlotCount == 0 || Name.empty()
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

	auto It = RenderTargets.find(Name);
	if (It != RenderTargets.end() && SameTextureDesc(It->second.Desc, Desc)) return true;

	FNamedRenderTarget Created{};
	Created.Desc = Desc;
	Created.Desc.DebugName = {};
	try
	{
		for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
		{
			Created.Textures[Slot] = RHILease->CreateTexture(Desc);
			if (!Created.Textures[Slot].IsValid()) break;
		}
		if (Created.Textures[SlotCount - 1].IsValid())
		{
			if (It == RenderTargets.end())
			{
				RenderTargets.emplace(std::string(Name), Created);
			}
			else
			{
				RetireTarget(It->second);
				It->second = Created;
			}
			return true;
		}
	}
	catch (...)
	{
		// Keep the old definition intact if staging its replacement failed.
	}
	for (auto Texture : Created.Textures)
	{
		if (Texture.IsValid()) RHILease->DestroyTexture(Texture);
	}
	return false;
}

void FRDGModule::RetireTarget(const FNamedRenderTarget& Target)
{
	// Called under TargetMutex. Keep the entire ring alive through CPU recording, even
	// when another task system takes over or the caller skips arbitrary graph numbers.
	RetiredTextures.insert(RetiredTextures.end(), Target.Textures.begin(),
		Target.Textures.begin() + SlotCount);
}

bool FRDGModule::DestroyRenderTarget(std::string_view Name)
{
	const std::lock_guard Lock(TargetMutex);
	const auto It = RenderTargets.find(Name);
	if (It == RenderTargets.end()) return false;
	RetireTarget(It->second);
	RenderTargets.erase(It);
	return true;
}

bool FRDGModule::HasRenderTarget(std::string_view Name) const noexcept
{
	const std::lock_guard Lock(TargetMutex);
	return RenderTargets.contains(Name);
}

FRHIExtent2D FRDGModule::GetRenderTargetExtent(std::string_view Name) const noexcept
{
	const std::lock_guard Lock(TargetMutex);
	const auto It = RenderTargets.find(Name);
	if (It == RenderTargets.end()) return {};
	return { It->second.Desc.Width, It->second.Desc.Height };
}

ERHIFormat FRDGModule::GetRenderTargetFormat(std::string_view Name) const noexcept
{
	const std::lock_guard Lock(TargetMutex);
	const auto It = RenderTargets.find(Name);
	return It == RenderTargets.end() ? ERHIFormat::Unknown : It->second.Desc.Format;
}

FRHITextureHandle FRDGModule::GetRenderTargetTexture(std::string_view Name,
	std::size_t Slot) const noexcept
{
	const std::lock_guard Lock(TargetMutex);
	const auto It = RenderTargets.find(Name);
	if (It == RenderTargets.end() || Slot >= SlotCount) return {};
	return It->second.Textures[Slot];
}

std::size_t FRDGModule::GetRenderTargetCount() const noexcept
{
	const std::lock_guard Lock(TargetMutex);
	return RenderTargets.size();
}

void FRDGModule::ReleaseRetiredTextures()
{
	std::vector<FRHITextureHandle> Ready;
	{
		const std::lock_guard Lock(TargetMutex);
		Ready.swap(RetiredTextures);
	}
	for (auto Texture : Ready) RHILease->DestroyTexture(Texture);
}

void FRDGModule::ReleaseNamedTargets()
{
	const std::lock_guard Lock(TargetMutex);
	for (auto& Item : RenderTargets)
	{
		for (auto Texture : Item.second.Textures)
		{
			if (Texture.IsValid()) RHILease->DestroyTexture(Texture);
		}
	}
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
	const auto It = RenderTargets.find(Name);
	if (It == RenderTargets.end() || Slot >= SlotCount) return false;
	OutTarget.Texture = It->second.Textures[Slot];
	OutTarget.Desc    = It->second.Desc;
	return true;
}

// ── PSO cache ──────────────────────────────────────────────────────────────────────────────

FRHIPipelineHandle FRDGModule::GetOrCreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Request)
{
	if (!RHILease || bStopping.load(std::memory_order_acquire))
	{
		return {};
	}

	if (!Request.VertexShader.HasValidStorage()
		|| (!Request.FragmentShader.IsOmitted() && !Request.FragmentShader.HasValidStorage())
		|| Request.ColorAttachmentCount > KMaxRHIColorAttachments
		|| Request.DepthCompareOp > ERHICompareOp::Never)
	{
		return {};
	}

	// Normalize once before hashing, comparison and creation. Never retain caller
	// storage, and never fold an invalid active state into a valid cached PSO.
	auto Desc = Request;
	for (auto I = Desc.ColorAttachmentCount; I < KMaxRHIColorAttachments; ++I)
	{
		Desc.ColorFormats[I] = ERHIFormat::Unknown;
		Desc.ColorBlendModes[I] = ERHIBlendModeType::Opaque;
	}
	if (Desc.DepthFormat == ERHIFormat::Unknown)
	{
		Desc.bDepthTest = Desc.bDepthWrite = Desc.bDepthBias = false;
	}
	if (!Desc.bDepthTest)
	{
		Desc.DepthCompareOp = ERHICompareOp::Always;
	}
	if (!Desc.bDepthBias)
	{
		Desc.DepthBiasConstant = Desc.DepthBiasSlope = 0.0f;
	}
	if (!Desc.bStencilTest)
	{
		Desc.StencilFront = Desc.StencilBack = {};
	}
	const std::uint64_t Hash = HashPipelineDesc(Desc);
	{
		const std::lock_guard Lock(PipelineMutex);
		const auto [Begin, End] = PipelineHashIndex.equal_range(Hash);
		for (auto It = Begin; It != End; ++It)
		{
			if (MatchesGraphicsPipeline(PipelineCache[It->second], Desc, Hash))
			{
				return PipelineCache[It->second].Handle;
			}
		}
	}

	const FRHIPipelineHandle Created = RHILease->CreateGraphicsPipeline(Desc);
	if (!Created.IsValid())
	{
		MAHO_LOG_ERROR("RDG", "graphics pipeline creation failed ('{}')", Desc.DebugName);
		return {};
	}

	FRHIPipelineHandle ExistingHandle{};
	{
		const std::lock_guard Lock(PipelineMutex);
		const auto [Begin, End] = PipelineHashIndex.equal_range(Hash);
		for (auto It = Begin; It != End; ++It)
		{
			if (MatchesGraphicsPipeline(PipelineCache[It->second], Desc, Hash))
			{
				ExistingHandle = PipelineCache[It->second].Handle;
				break;
			}
		}

		if (!ExistingHandle.IsValid())
		{
			FPipelineCacheEntry Entry{};
			Entry.Hash = Hash;
			Entry.VertexShader.Assign(Desc.VertexShader);
			Entry.FragmentShader.Assign(Desc.FragmentShader);
			Entry.VertexBindings.assign(Desc.VertexBindings.begin(), Desc.VertexBindings.end());
			Entry.VertexAttributes.assign(Desc.VertexAttributes.begin(), Desc.VertexAttributes.end());
			Entry.ColorAttachmentCount       = Desc.ColorAttachmentCount;
			Entry.ColorFormats               = Desc.ColorFormats;
			Entry.ColorBlendModes            = Desc.ColorBlendModes;
			Entry.DepthFormat                = Desc.DepthFormat;
			Entry.PushConstantBytes          = Desc.PushConstantBytes;
			Entry.UniformBindingCount        = Desc.UniformBindingCount;
			Entry.SampledTextureBindingCount = Desc.SampledTextureBindingCount;
			Entry.StorageBufferBindingCount  = Desc.StorageBufferBindingCount;
			Entry.StorageImageBindingCount   = Desc.StorageImageBindingCount;
			Entry.bUseBindless               = Desc.bUseBindless;
			Entry.bDepthTest                 = Desc.bDepthTest;
			Entry.bDepthWrite                = Desc.bDepthWrite;
			Entry.DepthCompareOp             = Desc.DepthCompareOp;
			Entry.bStencilTest               = Desc.bStencilTest;
			Entry.StencilFront               = Desc.StencilFront;
			Entry.StencilBack                = Desc.StencilBack;
			Entry.Topology                   = Desc.Topology;
			Entry.PolygonMode                = Desc.PolygonMode;
			Entry.CullMode                   = Desc.CullMode;
			Entry.FrontFace                  = Desc.FrontFace;
			Entry.bDepthClamp                = Desc.bDepthClamp;
			Entry.bDepthBias                 = Desc.bDepthBias;
			Entry.DepthBiasConstant          = Desc.DepthBiasConstant;
			Entry.DepthBiasSlope             = Desc.DepthBiasSlope;
			Entry.SampleCount                = Desc.SampleCount;
			Entry.Handle                     = Created;
			const std::size_t EntryIdx       = PipelineCache.size();
			PipelineCache.push_back(std::move(Entry));
			PipelineHashIndex.emplace(Hash, EntryIdx);
			return Created;
		}
	}

	// Another worker thread beat us to inserting the identical PSO; release our duplicate cleanly.
	RHILease->DestroyPipeline(Created);
	return ExistingHandle;
}

FRHIComputePipelineHandle FRDGModule::GetOrCreateComputePipeline(const FRHIComputePipelineDesc& Desc)
{
	if (!RHILease || bStopping.load(std::memory_order_acquire))
	{
		return {};
	}

	if (!Desc.ComputeShader.HasValidStorage()) return {};
	const std::uint64_t Hash = HashComputePipelineDesc(Desc);
	{
		const std::lock_guard Lock(PipelineMutex);
		const auto [Begin, End] = ComputePipelineHashIndex.equal_range(Hash);
		for (auto It = Begin; It != End; ++It)
		{
			if (MatchesComputePipeline(ComputePipelineCache[It->second], Desc, Hash))
			{
				return ComputePipelineCache[It->second].Handle;
			}
		}
	}

	const FRHIComputePipelineHandle Created = RHILease->CreateComputePipeline(Desc);
	if (!Created.IsValid())
	{
		MAHO_LOG_ERROR("RDG", "compute pipeline creation failed ('{}')", Desc.DebugName);
		return {};
	}

	FRHIComputePipelineHandle ExistingHandle{};
	{
		const std::lock_guard Lock(PipelineMutex);
		const auto [Begin, End] = ComputePipelineHashIndex.equal_range(Hash);
		for (auto It = Begin; It != End; ++It)
		{
			if (MatchesComputePipeline(ComputePipelineCache[It->second], Desc, Hash))
			{
				ExistingHandle = ComputePipelineCache[It->second].Handle;
				break;
			}
		}

		if (!ExistingHandle.IsValid())
		{
			FComputePipelineCacheEntry Entry{};
			Entry.Hash = Hash;
			Entry.ComputeShader.Assign(Desc.ComputeShader);
			Entry.PushConstantBytes          = Desc.PushConstantBytes;
			Entry.UniformBindingCount        = Desc.UniformBindingCount;
			Entry.SampledTextureBindingCount = Desc.SampledTextureBindingCount;
			Entry.StorageBufferBindingCount  = Desc.StorageBufferBindingCount;
			Entry.StorageImageBindingCount   = Desc.StorageImageBindingCount;
			Entry.bUseBindless               = Desc.bUseBindless;
			Entry.Handle                     = Created;
			const std::size_t EntryIdx       = ComputePipelineCache.size();
			ComputePipelineCache.push_back(std::move(Entry));
			ComputePipelineHashIndex.emplace(Hash, EntryIdx);
			return Created;
		}
	}

	RHILease->DestroyComputePipeline(Created);
	return ExistingHandle;
}

void FRDGModule::ReleasePipelineCache()
{
	std::vector<FPipelineCacheEntry>        OldGraphics;
	std::vector<FComputePipelineCacheEntry> OldCompute;
	{
		const std::lock_guard Lock(PipelineMutex);
		OldGraphics = std::move(PipelineCache);
		OldCompute  = std::move(ComputePipelineCache);
		PipelineCache.clear();
		PipelineHashIndex.clear();
		ComputePipelineCache.clear();
		ComputePipelineHashIndex.clear();
	}
	if (RHILease)
	{
		for (FPipelineCacheEntry& Entry : OldGraphics)
		{
			if (Entry.Handle.IsValid())
			{
				RHILease->DestroyPipeline(Entry.Handle);
			}
		}
		for (FComputePipelineCacheEntry& Entry : OldCompute)
		{
			if (Entry.Handle.IsValid())
			{
				RHILease->DestroyComputePipeline(Entry.Handle);
			}
		}
	}
}

// ── GPU timings ────────────────────────────────────────────────────────────────────────────

FTaskHandle FRDGModule::AddTimingReadbackTask(FTaskSystem& System, std::size_t Slot,
	FTaskHandle Admission, std::uint64_t Source)
{
	FScopedModuleAsyncCounter Counter(&PendingAsyncTaskCount);
	return System.AddTask("RDG.ReadGpuTimings",
		[this, Slot, Admission, Source, Counter = std::move(Counter)](FTaskBuilder& TaskBuilder) mutable
		{
			TaskBuilder.DependsOn(Admission);
			return FTaskCallable{
				[this, Slot, Source, Counter = std::move(Counter)]()
				{
					std::vector<FRDGPassGpuTiming> Timings;
					Builder.CollectGpuTimings(Slot, Source, Timings);
					// Different slots may finish out of order, including after a policy change.
					const std::lock_guard Lock(TimingMutex);
					if (Source > LastTimingGraphId)
					{
						LastTimingGraphId = Source;
						LastGraphGpuTimings = std::move(Timings);
					}
				} };
		});
}

bool FRDGModule::GetLastGraphGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings) const
{
	const std::lock_guard Lock(TimingMutex);
	OutTimings = LastGraphGpuTimings;
	return !OutTimings.empty();
}

// ── Graph construction ─────────────────────────────────────────────────────────────────────

::Maho::Detail::IRDGRecording* FRDGModule::OpenGraph(FTaskSystem* External, FRDGGraphOptions Options)
{
	if (!bInitialized || !RHILease || SlotCount == 0
		|| bStopping.load(std::memory_order_acquire))
	{
		return {};
	}
	if (CurrentGraph.IsOpen() || Builder.IsInSetup() || Builder.GetGraphId() == UINT64_MAX
		|| std::exchange(bDriving, true)) return {};
	const FDriverScope Scope{bDriving};

	FTaskSystem* Tasks = External;
	if (!Tasks)
	{
		// Advance only the module's own ledger. The application's clock and CPU
		// dependencies are untouched, including in off-screen tools.
		if (!AsyncLease) AsyncLease = Services->Acquire<IAsyncRuntime>();
		auto* Owner = AsyncLease ? AsyncLease->ForModule(MAHO_LOGICAL_MODULE_NAME) : nullptr;
		if (!Owner || !Owner->IsAccepting()) return {};
		Tasks = &Owner->TaskSystem();
		const auto Epoch = Tasks->Frame();
		if (Epoch == UINT64_MAX || !Tasks->Advance(Epoch + 1).Frame) return {};
	}
	FTaskSystem& System = *Tasks;
	if (!System.Frame() || bStopping.load(std::memory_order_acquire)) return {};

	// The next graph owns the next device slot regardless of CPU task epochs.
	// Join only this slot's CPU work before reusing its state. Task handles
	// cannot cross task systems, so a change of owner drains the previous chain.
	const auto Slot = static_cast<std::size_t>(Builder.GetGraphId() % SlotCount);
	if (SubmitTail && SubmitTail->System != &System)
	{
		for (auto& Task : SlotInFlightTasks) RetireSubmission(Task);
	}
	RetireSubmission(SlotInFlightTasks[Slot]);
	if (!SubmitTail) ReleaseRetiredTextures();

	IRHI* const               Rhi = &*RHILease;
	auto* const Admitted = Builder.PrepareAdmission(Slot);
	FScopedModuleAsyncCounter AdmissionCounter(&PendingAsyncTaskCount);
	const FTaskHandle         Admission = System.AddTask("RDG.AdmitSlot",
		[Rhi, Slot, Admitted, AdmissionCounter = std::move(AdmissionCounter)](FTaskBuilder&) mutable
		{
			return FTaskCallable{
				[Rhi, Slot, Admitted, AdmissionCounter = std::move(AdmissionCounter)]()
				{
					Admitted->store(Rhi->BeginFrameSlot(Slot), std::memory_order_release);
				} };
		});

	if (!Admission.IsValid()) return {};

	LastSubmitSlot.store(KMaxRenderSlots, std::memory_order_release);
	LastSubmitTaskHandle = KInvalidTaskHandle;
	// An aborted or failed graph never submitted its timestamp queries.
	const bool bHasGpuResults = SlotInFlightTasks[Slot].Succeeded.exchange(false, std::memory_order_acq_rel);
	CurrentGraph.System         = &System;
	CurrentGraph.Slot           = Slot;
	CurrentGraph.TaskEpoch      = System.Frame();
	CurrentGraph.bExternalTasks = External != nullptr;
	CurrentGraph.Admission      = Admission;
	CurrentGraph.ResolveContext = FNamedTargetResolveContext{ this, Slot };

	FGraphDesc GraphDesc{};
	GraphDesc.Options             = Options;
	GraphDesc.bExternalTasks      = CurrentGraph.bExternalTasks;
	GraphDesc.PreviousOutput      = PresentationTail ? PresentationTail->Handle : KInvalidTaskHandle;
	GraphDesc.SwapchainExtent     = RHILease->GetSwapchainExtent();
	GraphDesc.NamedTargetUserData = &CurrentGraph.ResolveContext;
	GraphDesc.ResolveNamedTarget  = &FRDGModule::ResolveNamedTargetCallback;

	try
	{
		const auto Source = Builder.BeginGraph(System, Slot, GraphDesc, Admission);
		bool bRead = Options.bGpuTimings && bHasGpuResults && Source != 0;
		if (bRead || (bGpuTimingsEnabled && !Options.bGpuTimings))
		{
			const std::lock_guard Lock(TimingMutex);
			if (!Options.bGpuTimings)
			{
				LastTimingGraphId = Builder.GetGraphId();
				LastGraphGpuTimings.clear();
			}
			else if (Source <= LastTimingGraphId)
			{
				bRead = false;
			}
		}
		bGpuTimingsEnabled = Options.bGpuTimings;
		if (bRead) CurrentGraph.TimingReadback = AddTimingReadbackTask(System, Slot, Admission, Source);
		return &Builder;
	}
	catch (...)
	{
		DrainAndCloseGraph();
		return {};
	}
}

void FRDGModule::DrainAndCloseGraph() noexcept
{
	if (!CurrentGraph.IsOpen())
	{
		return;
	}

	FTaskSystem* const System         = CurrentGraph.System;
	const FTaskHandle  Admission      = CurrentGraph.Admission;
	const FTaskHandle  TimingReadback = CurrentGraph.TimingReadback;

	CurrentGraph.bClosing = true;
	Builder.DiscardGraph();

	if (Admission.IsValid()) System->Wait(Admission);
	if (TimingReadback.IsValid()) System->Wait(TimingReadback);
	CurrentGraph = {};
}

bool FRDGModule::ExecuteGraph() noexcept
{
	if (!CurrentGraph.IsOpen())
	{
		return false;
	}

	if (!bInitialized || !RHILease || bStopping.load(std::memory_order_acquire))
	{
		DrainAndCloseGraph();
		return false;
	}

	CurrentGraph.bClosing = true;
	if (Builder.IsInSetup() || Builder.HasBuildError() || CurrentGraph.System->Frame() != CurrentGraph.TaskEpoch)
	{
		MAHO_LOG_ERROR("RDG", "aborting graph {} due to a declaration error or a changed task epoch",
			Builder.GetGraphId());
		DrainAndCloseGraph();
		return false;
	}

	try
	{
		FTaskSystem&      System         = *CurrentGraph.System;
		const std::size_t Slot           = CurrentGraph.Slot;
		const FTaskHandle TimingReadback = CurrentGraph.TimingReadback;
		FTaskHandle       SubmitHandle   = KInvalidTaskHandle;
		auto& SlotTask = SlotInFlightTasks[Slot];
		const bool bCompiled = Builder.CompileAndDispatch(System, TimingReadback,
			SubmitTail ? SubmitTail->Handle : KInvalidTaskHandle, &SlotTask.Succeeded, &PendingAsyncTaskCount, SubmitHandle);
		if (!bCompiled || !SubmitHandle.IsValid() || Builder.HasBuildError())
		{
			DrainAndCloseGraph();
			return false;
		}
		LastSubmitTaskHandle = CurrentGraph.bExternalTasks ? SubmitHandle : KInvalidTaskHandle;
		SlotTask.System = &System;
		SlotTask.Handle = SubmitHandle;
		SubmitTail = &SlotTask;
		if (Builder.HasPresentation()) PresentationTail = &SlotTask;
		{
			const std::lock_guard Lock(TargetMutex);
			SlotTask.Retired.swap(RetiredTextures);
		}
		LastSubmitSlot.store(Slot, std::memory_order_release);
		Builder.EndGraph();
		CurrentGraph = {};
		return true;
	}
	catch (...)
	{
		DrainAndCloseGraph();
		return false;
	}
}

void FRDGModule::AbortGraph() noexcept
{
	DrainAndCloseGraph();
}

} // namespace

} // namespace Maho::RDG

static constexpr const char* KRDGDependencies[] = { "RHI", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::RDG::FRDGModule, "RDG", KRDGDependencies)
