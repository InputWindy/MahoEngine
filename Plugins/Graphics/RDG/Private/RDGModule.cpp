// Adapted from Maho2 Render (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief `MahoRDG` module entry: pure mechanism `IRDGService` implementation (graph
///        scheduling, named persistent render targets, content-hashed PSO cache, GPU timing).

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <RDG/IRDG.h>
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
	std::shared_ptr<void> Pin = std::make_shared<int>(0);
	FRHITextureDesc                                Desc{};
	ERDGTargetStorage Storage = ERDGTargetStorage::PerSlot;
	std::array<FRHITextureHandle, KMaxRenderSlots> Textures{};

	[[nodiscard]] FRHITextureHandle Get(std::size_t Slot) const noexcept
	{
		return Textures[Storage == ERDGTargetStorage::Shared ? 0 : Slot];
	}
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

	bool CreateOrResizeRenderTarget(std::string_view Name, const FRHITextureDesc& Desc,
		ERDGTargetStorage Storage) override;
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
	[[nodiscard]] bool LastSubmitSucceeded() const noexcept override
	{
		const auto Status = LastSubmit.load(std::memory_order_acquire);
		return Status && Status->load(std::memory_order_acquire) == ESubmitStatus::Accepted;
	}
	[[nodiscard]] bool WaitForSubmissions() noexcept override;
	[[nodiscard]] bool         IsInitialized() const noexcept override { return bInitialized; }
	[[nodiscard]] std::size_t  GetSlotCount() const noexcept override { return SlotCount; }
	[[nodiscard]] std::size_t  GetTransientTextureCreateCount() const noexcept override { return Builder.GetTransientCreateCount(); }
	[[nodiscard]] std::size_t  GetTransientTextureReuseCount() const noexcept override { return Builder.GetTransientReuseCount(); }
	[[nodiscard]] std::size_t  GetTransientBufferCreateCount() const noexcept override { return Builder.GetTransientBufferCreateCount(); }
	[[nodiscard]] std::size_t  GetTransientBufferReuseCount() const noexcept override { return Builder.GetTransientBufferReuseCount(); }

protected:
	std::shared_ptr<Detail::IRDGRecording> OpenGraph(FRDGGraphOptions Options) override;
	FRDGExecution ExecuteGraph(Detail::IRDGRecording& Graph, FTaskSystem& Tasks) noexcept override;

private:
	// A task wait can help run other tasks on the driver. No nested execution.
	struct FDriverScope
	{
		bool& Busy;
		~FDriverScope() { Busy = false; }
	};
	bool bDriving = false;
	bool bCompiling = false;
	std::mutex RecordingMutex;
	std::vector<std::weak_ptr<FGraphRecording>> Recordings;
	std::size_t NextSweep = 32;
	std::uint64_t LastId = 0;
	std::uint64_t LastOrder = 0;

	struct FSlotInFlightTask
	{
		FTaskSystem* System = nullptr;
		FTaskHandle  Handle{};
		FSubmitStatus Status;
		std::uint64_t Order = 0;
	};

	void RetireSubmission(FSlotInFlightTask& Task) noexcept;
	[[nodiscard]] bool DrainSubmissions() noexcept;
	static bool ResolveNamedTargetCallback(const void* UserData, std::size_t Slot, std::string_view Name,
		FRDGNamedTarget& OutTarget);
	[[nodiscard]] bool ResolveNamedTargetForSlot(std::size_t Slot, std::string_view Name,
		FRDGNamedTarget& OutTarget) const;
	void ReleasePipelineCache();
	void ReleaseNamedTargets();
	void ReleaseRetiredTextures();
	void RetireTarget(const FNamedRenderTarget& Target);
	[[nodiscard]] FTaskHandle AddTimingReadbackTask(FTaskSystem& System, std::size_t Slot,
		FTaskHandle Admission, std::uint64_t Source, std::uint64_t Order);

	const FServiceRegistry* Services = nullptr;
	// Lifetime-protected lease on IRHI held for the duration of Initialize..Shutdown.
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
	std::uint64_t                 LastTimingOrder = 0; // Protected by TimingMutex.
	bool                           bGpuTimingsEnabled = false; // Driver thread only.

	mutable std::mutex                                    TargetMutex;
	std::map<std::string, FNamedRenderTarget, std::less<>> RenderTargets;
	std::vector<FNamedRenderTarget>                        RetiredTargets;

	FGraphCompiler                                   Builder;
	std::array<FSlotInFlightTask, KMaxRenderSlots>   SlotInFlightTasks{};
	std::atomic<std::uint32_t>                       PendingAsyncTaskCount{ 0 };
	std::atomic<FSubmitStatus>                      LastSubmit;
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
	if (bDriving || PendingAsyncTaskCount.load(std::memory_order_acquire) != 0)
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
	Builder.ReleasePins(static_cast<std::size_t>(&Task - SlotInFlightTasks.data()));
	bRetiredFailure |= Task.Status->load(std::memory_order_acquire) != ESubmitStatus::Accepted;
	if (SubmitTail == &Task)
	{
		SubmitTail = nullptr;
		PresentationTail = nullptr;
	}
	if (PresentationTail == &Task) PresentationTail = nullptr;
	Task.System = nullptr;
	Task.Handle = {};
}

bool FRDGModule::WaitForSubmissions() noexcept
{
	if (std::exchange(bDriving, true)) return false;
	const FDriverScope Scope{bDriving};
	return DrainSubmissions();
}

bool FRDGModule::DrainSubmissions() noexcept
{
	for (auto& Task : SlotInFlightTasks) RetireSubmission(Task);
	ReleaseRetiredTextures();
	return !std::exchange(bRetiredFailure, false);
}

void FRDGModule::Shutdown()
{
	if (!RHILease && !bInitialized)
	{
		return;
	}

	if (std::exchange(bDriving, true))
	{
		if (bCompiling) Builder.RejectGraph();
		return;
	}
	const FDriverScope Scope{bDriving};
	std::vector<std::weak_ptr<FGraphRecording>> Outstanding;
	{
		const std::lock_guard Lock(RecordingMutex);
		bInitialized = false;
		Outstanding.swap(Recordings);
		NextSweep = 32;
	}
	for (auto& Weak : Outstanding)
	{
		if (auto Graph = Weak.lock()) Graph->Cancel();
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
		LastTimingOrder = 0;
		bGpuTimingsEnabled = false;
	}
	Builder.Shutdown();
	LastSubmit.store({}, std::memory_order_release);
	for (auto& Task : SlotInFlightTasks) Task = {};

	if (RHILease)
	{
		RHILease.Reset();
	}

	Pool         = nullptr;
	SlotCount    = 0;
	bInitialized = false;
}

// ── Named persistent render targets ───────────────────────────────────────────────────────

bool FRDGModule::CreateOrResizeRenderTarget(std::string_view Name, const FRHITextureDesc& Desc,
	ERDGTargetStorage Storage)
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
	if (It != RenderTargets.end() && It->second.Storage == Storage && SameTextureDesc(It->second.Desc, Desc))
		return true;

	FNamedRenderTarget Created{};
	Created.Storage = Storage;
	Created.Desc = Desc;
	Created.Desc.DebugName = {};
	try
	{
		const std::size_t Count = Storage == ERDGTargetStorage::Shared ? 1 : SlotCount;
		for (std::size_t Slot = 0; Slot < Count; ++Slot)
		{
			Created.Textures[Slot] = RHILease->CreateTexture(Desc);
			if (!Created.Textures[Slot].IsValid()) break;
		}
		if (Created.Textures[Count - 1].IsValid())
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
	RetiredTargets.push_back(Target);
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
	return It->second.Get(Slot);
}

std::size_t FRDGModule::GetRenderTargetCount() const noexcept
{
	const std::lock_guard Lock(TargetMutex);
	return RenderTargets.size();
}

void FRDGModule::ReleaseRetiredTextures()
{
	// Every declaring graph holds its own version pin. In-flight submissions
	// keep it through CPU recording, including out-of-order graph execution.
	const std::lock_guard Lock(TargetMutex);
	std::erase_if(RetiredTargets, [&](const FNamedRenderTarget& Target)
	{
		if (Target.Pin.use_count() != 1) return false;
		for (auto Texture : Target.Textures)
			if (Texture.IsValid()) RHILease->DestroyTexture(Texture);
		return true;
	});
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

bool FRDGModule::ResolveNamedTargetCallback(const void* UserData, std::size_t Slot, std::string_view Name,
	FRDGNamedTarget& OutTarget)
{
	return static_cast<const FRDGModule*>(UserData)->ResolveNamedTargetForSlot(Slot, Name, OutTarget);
}

bool FRDGModule::ResolveNamedTargetForSlot(std::size_t Slot, std::string_view Name,
	FRDGNamedTarget& OutTarget) const
{
	const std::lock_guard Lock(TargetMutex);
	const auto It = RenderTargets.find(Name);
	if (It == RenderTargets.end() || Slot >= SlotCount) return false;
	OutTarget.Texture = It->second.Get(Slot);
	OutTarget.Desc    = It->second.Desc;
	OutTarget.Pin     = It->second.Pin;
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
	FTaskHandle Admission, std::uint64_t Source, std::uint64_t Order)
{
	FScopedModuleAsyncCounter Counter(&PendingAsyncTaskCount);
	return System.AddTask("RDG.ReadGpuTimings",
		[this, Slot, Admission, Source, Order, Counter = std::move(Counter)](FTaskBuilder& TaskBuilder) mutable
		{
			TaskBuilder.DependsOn(Admission);
			return FTaskCallable{
				[this, Slot, Source, Order, Counter = std::move(Counter)]()
				{
					std::vector<FRDGPassGpuTiming> Timings;
					Builder.CollectGpuTimings(Slot, Source, Timings);
					// Different slots may finish out of order, including after a policy change.
					const std::lock_guard Lock(TimingMutex);
					if (Order > LastTimingOrder)
					{
						LastTimingOrder = Order;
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

std::shared_ptr<Detail::IRDGRecording> FRDGModule::OpenGraph(FRDGGraphOptions Options)
{
	auto Draft = std::make_shared<FGraphRecording>();
	{
		const std::lock_guard Lock(RecordingMutex);
		if (!bInitialized || !RHILease || !SlotCount || bStopping.load(std::memory_order_acquire)
			|| LastId == UINT64_MAX) return {};
		if (Recordings.size() >= NextSweep)
		{
			std::erase_if(Recordings, [](const auto& Weak) { return Weak.expired(); });
			NextSweep = 32 + Recordings.size() * 2;
		}
		Recordings.emplace_back(Draft);
		Draft->Slot = static_cast<std::size_t>(LastId % SlotCount);
		Draft->Data.GraphId = ++LastId;
	}
	Draft->Data.bActive = true;
	Draft->Options = Options;
	Draft->Data.bAllowAsyncCompute = Options.QueuePolicy == ERDGQueuePolicy::AllowAsyncCompute
		&& RHILease->GetCapabilities().bSupportsAsyncComputeBatches;
	Draft->Data.Output = RHILease->GetSwapchainInfo();
	Draft->NamedTargetUserData = this;
	Draft->NamedTargetResolver = &FRDGModule::ResolveNamedTargetCallback;
	return Draft;
}

FRDGExecution FRDGModule::ExecuteGraph(Detail::IRDGRecording& Graph, FTaskSystem& System) noexcept
{
	if (!bInitialized || !RHILease || bStopping.load(std::memory_order_acquire) || !System.Frame()
		|| LastOrder == UINT64_MAX || std::exchange(bDriving, true)) return {};
	const FDriverScope Scope{bDriving};

	auto& Draft = static_cast<FGraphRecording&>(Graph);
	const auto Slot = Draft.Slot;
	const auto Id = Draft.Data.GraphId;
	auto& SlotTask = SlotInFlightTasks[Slot];
	FTaskHandle Admission{}, TimingReadback{};
	try
	{
		if (!Draft.Finalize()) return {};
		// Task handles are local to one CPU scheduler. Only a change of
		// scheduler or physical slot reuse requires joining older CPU work.
		if (SubmitTail && SubmitTail->System != &System)
			for (auto& Task : SlotInFlightTasks) RetireSubmission(Task);
		RetireSubmission(SlotTask);
		ReleaseRetiredTextures();

		auto* Admitted = Builder.PrepareAdmission(Slot);
		FScopedModuleAsyncCounter Counter(&PendingAsyncTaskCount);
		Admission = System.AddTask("RDG.AdmitSlot",
			[Rhi = &*RHILease, Slot, Admitted, Counter = std::move(Counter)](FTaskBuilder&) mutable
			{
				return FTaskCallable{[Rhi, Slot, Admitted, Counter = std::move(Counter)]()
				{
					Admitted->store(Rhi->BeginFrameSlot(Slot), std::memory_order_release);
				}};
			});
		if (!Admission.IsValid()) return {};
		const auto PreviousOrder = SlotTask.Order;
		const auto Prior = std::move(SlotTask.Status);
		const bool bHadResults = Prior && Prior->load(std::memory_order_acquire) == ESubmitStatus::Accepted;
		const auto Order = ++LastOrder;
		const auto Source = Builder.BeginGraph(System, Draft, Admission, Order);
		bCompiling = true;
		auto Abort = [&]() -> FRDGExecution
		{
			Builder.DiscardGraph();
			System.Wait(Admission);
			if (TimingReadback.IsValid()) System.Wait(TimingReadback);
			bCompiling = false;
			return {};
		};

		const bool Timed = Draft.Options.bGpuTimings;
		bool bRead = Timed && bHadResults && Source;
		if (bRead || (bGpuTimingsEnabled && !Timed))
		{
			const std::lock_guard Lock(TimingMutex);
			if (!Timed)
			{
				LastTimingOrder = Order;
				LastGraphGpuTimings.clear();
			}
			else if (PreviousOrder <= LastTimingOrder) bRead = false;
		}
		bGpuTimingsEnabled = Timed;
		if (bRead) TimingReadback = AddTimingReadbackTask(System, Slot, Admission, Source, PreviousOrder);

		if (!Draft.Preparations.empty() || Builder.IsDirect())
		{
			System.Wait(Admission);
			if (!Admitted->load(std::memory_order_acquire)) return Abort();
			for (auto& Prepare : Draft.Preparations)
				if (!Prepare()) return Abort();
			if (!Builder.AcquireOutput(PresentationTail ? PresentationTail->Handle : KInvalidTaskHandle))
				return Abort();
		}

		auto Status = std::make_shared<std::atomic<ESubmitStatus>>(ESubmitStatus::Pending);
		FTaskHandle Submit{};
		if (!Builder.CompileAndDispatch(System, TimingReadback,
			SubmitTail ? SubmitTail->Handle : KInvalidTaskHandle, Status,
			&PendingAsyncTaskCount, Submit)) return Abort();
		SlotTask.System = &System;
		SlotTask.Handle = Submit;
		SlotTask.Order = Order;
		SubmitTail = &SlotTask;
		if (Builder.HasPresentation()) PresentationTail = &SlotTask;
		SlotTask.Status = Status;
		LastSubmit.store(Status, std::memory_order_release);
		Builder.EndGraph();
		bCompiling = false;
		return {Submit, Id, Slot, std::move(Status)};
	}
	catch (...)
	{
		if (bCompiling) Builder.DiscardGraph();
		if (Admission.IsValid()) System.Wait(Admission);
		if (TimingReadback.IsValid()) System.Wait(TimingReadback);
		bCompiling = false;
		return {};
	}
}

} // namespace

} // namespace Maho::RDG

static constexpr const char* KRDGDependencies[] = { "RHI", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::RDG::FRDGModule, "RDG", KRDGDependencies)
