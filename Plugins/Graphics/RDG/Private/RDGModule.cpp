// Adapted from Maho2 Render (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief `MahoRDG` module entry: pure mechanism `IRDGService` implementation (flat RDG RAII frame
///        scheduling, named persistent render targets, multi-stream geometry pool, vertex-factory
///        registry, content-hashed PSO cache, GPU timing).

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
#include <unordered_map>
#include <utility>
#include <vector>

namespace Maho::RDG
{

namespace
{

inline constexpr std::size_t   KMaxRenderSlots       = KMaxRDGFrameSlots;
inline constexpr std::uint32_t KFallbackTargetWidth  = 960;
inline constexpr std::uint32_t KFallbackTargetHeight = 540;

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
	ERHIFormat                                             ColorFormat                = ERHIFormat::Unknown;
	std::array<ERHIFormat, KMaxRHIColorAttachments>        ColorFormats{};
	std::uint32_t                                          ColorAttachmentCount       = 0;
	std::array<ERHIBlendModeType, KMaxRHIColorAttachments> ColorBlendModes{};
	bool                                                   bUsePerAttachmentBlend     = false;
	ERHIFormat                                             DepthFormat                = ERHIFormat::Unknown;
	std::uint32_t                                          PushConstantBytes          = 0;
	std::uint32_t                                          UniformBindingCount        = 0;
	std::uint32_t                                          SampledTextureBindingCount = 0;
	std::uint32_t                                          StorageBufferBindingCount  = 0;
	std::uint32_t                                          StorageImageBindingCount   = 0;
	bool                                                   bAlphaBlend                = false;
	ERHIBlendModeType                                      BlendMode                  = ERHIBlendModeType::Opaque;
	bool                                                   bUseBindlessSet1           = false;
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
		&& Entry.ColorFormat == Desc.ColorFormat
		&& Entry.ColorAttachmentCount == Desc.ColorAttachmentCount
		&& Entry.ColorFormats == Desc.ColorFormats
		&& Entry.bUsePerAttachmentBlend == Desc.bUsePerAttachmentBlend
		&& Entry.ColorBlendModes == Desc.ColorBlendModes
		&& Entry.DepthFormat == Desc.DepthFormat
		&& Entry.PushConstantBytes == Desc.PushConstantBytes
		&& Entry.UniformBindingCount == Desc.UniformBindingCount
		&& Entry.SampledTextureBindingCount == Desc.SampledTextureBindingCount
		&& Entry.StorageBufferBindingCount == Desc.StorageBufferBindingCount
		&& Entry.StorageImageBindingCount == Desc.StorageImageBindingCount
		&& Entry.bAlphaBlend == Desc.bAlphaBlend && Entry.BlendMode == Desc.BlendMode
		&& Entry.bUseBindlessSet1 == Desc.bUseBindlessSet1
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
		std::uint32_t Bits = 0;
		std::memcpy(&Bits, &Value, sizeof(Bits));
		Mix(Bits);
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
	Mix(static_cast<std::uint64_t>(Desc.ColorFormat));
	Mix(Desc.ColorAttachmentCount);
	for (std::uint32_t Index = 0; Index < Desc.ColorAttachmentCount && Index < KMaxRHIColorAttachments; ++Index)
	{
		Mix(static_cast<std::uint64_t>(Desc.ColorFormats[Index]));
		if (Desc.bUsePerAttachmentBlend)
		{
			Mix(static_cast<std::uint64_t>(Desc.ColorBlendModes[Index]));
		}
	}
	Mix(Desc.bUsePerAttachmentBlend ? 1u : 0u);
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
	bool                       bUseBindlessSet1           = false;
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
		&& Entry.bUseBindlessSet1 == Desc.bUseBindlessSet1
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
	Mix(Desc.bUseBindlessSet1 ? 1u : 0u);
	return Hash;
}

[[nodiscard]] bool SameTextureDesc(const FRHITextureDesc& Lhs, const FRHITextureDesc& Rhs) noexcept
{
	return Lhs.Width == Rhs.Width && Lhs.Height == Rhs.Height && Lhs.Depth == Rhs.Depth
		&& Lhs.ArrayLayers == Rhs.ArrayLayers && Lhs.MipLevels == Rhs.MipLevels
		&& Lhs.Format == Rhs.Format && Lhs.Usage == Rhs.Usage
		&& Lhs.Dimension == Rhs.Dimension && Lhs.SampleCount == Rhs.SampleCount;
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

	[[nodiscard]] FRDGFrame BeginFrame(FTaskSystem& System, const FFrameAdvance& Adv) override;

	// ── IRDGService: geometry pool ─────────────────────────────────────────────────────────

	std::uint32_t UploadMeshGeometry(const FMeshGeometryUploadDesc& Desc) override;
	bool          DestroyMeshGeometry(std::uint32_t MeshId) override;
	[[nodiscard]] FMeshGeometry GetMeshGeometry(std::uint32_t MeshId) const noexcept override;
	[[nodiscard]] std::size_t   GetLiveMeshGeometryCount() const noexcept override
	{
		const std::lock_guard Lock(MeshMutex);
		return LiveMeshCount;
	}

	// ── IRDGService: vertex factories ──────────────────────────────────────────────────────

	bool RegisterVertexFactory(IVertexFactory* Factory) override;
	bool UnregisterVertexFactory(IVertexFactory* Factory) override;
	[[nodiscard]] const IVertexFactory* FindVertexFactory(const void* TypeId) const noexcept override;
	[[nodiscard]] std::size_t GetVertexFactoryCount() const noexcept override
	{
		const std::lock_guard Lock(VertexFactoryMutex);
		return VertexFactories.size();
	}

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

	bool GetLastFrameGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings) const override;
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
		for (const FNamedRenderTarget& Target : RenderTargets)
		{
			OutTargets.push_back(FRDGNamedTargetInspectInfo{
				Target.Name, Target.Desc.Width, Target.Desc.Height, Target.Desc.Format });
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
	[[nodiscard]] std::size_t  GetFramesInFlight() const noexcept override { return FrameSlotCount; }
	[[nodiscard]] FRHIExtent2D GetSwapchainExtent() const noexcept override { return FrameExtent; }
	[[nodiscard]] std::size_t  GetTransientTextureCreateCount() const noexcept override { return Builder.GetTransientCreateCount(); }
	[[nodiscard]] std::size_t  GetTransientTextureReuseCount() const noexcept override { return Builder.GetTransientReuseCount(); }
	[[nodiscard]] std::size_t  GetTransientBufferCreateCount() const noexcept override { return Builder.GetTransientBufferCreateCount(); }
	[[nodiscard]] std::size_t  GetTransientBufferReuseCount() const noexcept override { return Builder.GetTransientBufferReuseCount(); }

protected:
	bool SubmitOpenFrame() noexcept override;
	void AbortOpenFrame() noexcept override;

private:
	struct FNamedTargetResolveContext
	{
		const FRDGModule* Module = nullptr;
		std::size_t       Slot   = 0;
	};

	struct FOpenFrameState
	{
		bool                       bOpen = false;
		FTaskSystem*               System = nullptr;
		std::size_t                Slot = 0;
		std::uint64_t              Frame = 0;
		FTaskHandle                Admission{};
		FTaskHandle                TimingReadback{};
		FNamedTargetResolveContext ResolveContext{};
	};

	struct FSlotInFlightTask
	{
		FTaskSystem* System = nullptr;
		FTaskHandle  Handle{};
		std::atomic<bool> Succeeded{ false };
	};

	void RetireSubmission(FSlotInFlightTask& Task) noexcept;
	void DrainAndCloseOpenFrame() noexcept;
	[[nodiscard]] FRHIExtent2D ResolveSwapchainExtent();
	[[nodiscard]] std::vector<FRDGNamedTarget> SnapshotNamedTargets(std::size_t Slot) const;
	static bool ResolveNamedTargetCallback(const void* UserData, std::string_view Name,
		FRDGNamedTarget& OutTarget);
	[[nodiscard]] bool ResolveNamedTargetForSlot(std::size_t Slot, std::string_view Name,
		FRDGNamedTarget& OutTarget) const;
	void ReleasePipelineCache();
	void ReleaseNamedTargets();
	void ReapRetiredTextures(std::uint64_t CurrentFrame);
	[[nodiscard]] FTaskHandle AddTimingReadbackTask(FTaskSystem& System, std::size_t Slot,
		FTaskHandle Admission);
	void PublishGpuTimings(std::vector<FRDGPassGpuTiming>&& Timings);

	const FServiceRegistry* Services = nullptr;
	// Lifetime-protected lease on IRHI held for the duration of Initialize..Shutdown.
	TServiceLease<IRHI>     RHILease;
	const FWorkerPool*      Pool           = nullptr;
	std::size_t             FramesInFlight = 0;
	std::size_t             FrameSlotCount = 0;
	FRHIExtent2D            LastSwapchainExtent{};
	FRHIExtent2D            FrameExtent{};
	std::uint64_t           FrameNumber = 0;

	mutable std::mutex                                              MeshMutex;
	std::vector<FMeshGeometry>                                      Meshes;
	std::vector<std::uint32_t>                                      FreeMeshIds;
	std::size_t                                                     LiveMeshCount = 0;

	mutable std::mutex                                              PipelineMutex;
	std::vector<FPipelineCacheEntry>                                PipelineCache;
	std::unordered_multimap<std::uint64_t, std::size_t>             PipelineHashIndex;
	std::vector<FComputePipelineCacheEntry>                         ComputePipelineCache;
	std::unordered_multimap<std::uint64_t, std::size_t>             ComputePipelineHashIndex;

	mutable std::mutex                                              VertexFactoryMutex;
	std::vector<IVertexFactory*>                                    VertexFactories;

	mutable std::mutex             TimingMutex;
	std::vector<FRDGPassGpuTiming> LastFrameGpuTimings;

	mutable std::mutex                                       TargetMutex;
	std::vector<FNamedRenderTarget>                          RenderTargets;
	std::vector<std::pair<FRHITextureHandle, std::uint64_t>> RetiredTextures;

	FRDGBuilder                                      Builder;
	FOpenFrameState                                  OpenFrame{};
	std::array<FSlotInFlightTask, KMaxRenderSlots>   SlotInFlightTasks{};
	FTaskHandle                                      LastSubmitTaskHandle{};
	std::atomic<std::uint32_t>                       PendingAsyncTaskCount{ 0 };
	std::atomic<std::size_t>                         LastSubmitSlot{ KMaxRenderSlots };
	FSlotInFlightTask*                               SubmitTail = nullptr;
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
	if (OpenFrame.bOpen || PendingAsyncTaskCount.load(std::memory_order_acquire) != 0)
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

	MAHO_LOG_INFO("RDG", "initialized: {} ring slots", FrameSlotCount);
	return true;
}

void FRDGModule::RetireSubmission(FSlotInFlightTask& Task) noexcept
{
	if (Task.System == nullptr) return;
	Task.System->Wait(Task.Handle);
	bRetiredFailure |= !Task.Succeeded.load(std::memory_order_acquire);
	if (SubmitTail == &Task) SubmitTail = nullptr;
	Task.System = nullptr;
	Task.Handle = {};
}

bool FRDGModule::WaitForSubmissions() noexcept
{
	for (auto& Task : SlotInFlightTasks) RetireSubmission(Task);
	return !std::exchange(bRetiredFailure, false);
}

void FRDGModule::Shutdown()
{
	if (!RHILease && !bInitialized)
	{
		return;
	}

	if (OpenFrame.bOpen)
	{
		MAHO_LOG_WARN("RDG", "Shutdown called with an open frame; aborting and draining slot");
		DrainAndCloseOpenFrame();
	}

	// Ensure every submitted recording/timing/submit task across all ring slots has finished
	// before tearing down pipelines, render targets, meshes, or `Builder` slot states.
	if (!WaitForSubmissions())
	{
		MAHO_LOG_ERROR("RDG", "asynchronous frame failure during shutdown");
	}
	if (RHILease && !RHILease->WaitIdle())
	{
		MAHO_LOG_ERROR("RDG", "device drain failed, pending GPU objects remain owned by the device");
	}

	ReleasePipelineCache();
	ReleaseNamedTargets();

	{
		const std::lock_guard Lock(MeshMutex);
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
	}
	{
		const std::lock_guard Lock(VertexFactoryMutex);
		VertexFactories.clear();
	}
	{
		const std::lock_guard Lock(TimingMutex);
		LastFrameGpuTimings.clear();
	}
	Builder.Shutdown();
	LastSubmitTaskHandle = {};
	LastSubmitSlot.store(KMaxRenderSlots, std::memory_order_release);
	for (auto& Task : SlotInFlightTasks) Task.Succeeded.store(false, std::memory_order_release);

	if (RHILease)
	{
		RHILease.Reset();
	}

	Pool                = nullptr;
	FramesInFlight      = 0;
	FrameSlotCount      = 0;
	LastSwapchainExtent = FRHIExtent2D{};
	FrameExtent         = FRHIExtent2D{};
	bInitialized        = false;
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
					RetiredTextures.emplace_back(Texture, FrameNumber);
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
	if (Slot >= FrameSlotCount || Slot >= KMaxRenderSlots)
	{
		return {};
	}
	for (const FNamedRenderTarget& Target : RenderTargets)
	{
		if (Target.Name == Name)
		{
			return Target.Textures[Slot];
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
	const std::uint64_t DelayFrames = (std::max)(std::uint64_t{ 1 },
		static_cast<std::uint64_t>(FrameSlotCount));
	for (auto It = RetiredTextures.begin(); It != RetiredTextures.end();)
	{
		if (CurrentFrame >= It->second + DelayFrames)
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
	{
		const std::lock_guard Lock(MeshMutex);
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
	}
	return MeshId;
}

bool FRDGModule::DestroyMeshGeometry(std::uint32_t MeshId)
{
	FMeshGeometry Removed{};
	{
		const std::lock_guard Lock(MeshMutex);
		if (MeshId >= Meshes.size() || !Meshes[MeshId].IsValid())
		{
			return false;
		}
		Removed        = Meshes[MeshId];
		Meshes[MeshId] = FMeshGeometry{};
		FreeMeshIds.push_back(MeshId);
		--LiveMeshCount;
	}

	if (RHILease)
	{
		for (std::uint32_t Index = 0;
			Index < Removed.StreamCount && Index < FMeshGeometry::KMaxStreams; ++Index)
		{
			if (Removed.Streams[Index].Buffer.IsValid())
			{
				RHILease->DestroyBuffer(Removed.Streams[Index].Buffer);
			}
		}
		if (Removed.IndexBuffer.IsValid())
		{
			RHILease->DestroyBuffer(Removed.IndexBuffer);
		}
	}
	return true;
}

FMeshGeometry FRDGModule::GetMeshGeometry(std::uint32_t MeshId) const noexcept
{
	const std::lock_guard Lock(MeshMutex);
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
	const std::lock_guard Lock(VertexFactoryMutex);
	if (std::find(VertexFactories.begin(), VertexFactories.end(), Factory) != VertexFactories.end())
	{
		return false;
	}
	VertexFactories.push_back(Factory);
	return true;
}

bool FRDGModule::UnregisterVertexFactory(IVertexFactory* Factory)
{
	const std::lock_guard Lock(VertexFactoryMutex);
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
	const std::lock_guard Lock(VertexFactoryMutex);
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

	if (!Desc.VertexShader.HasValidStorage()
		|| (!Desc.FragmentShader.IsOmitted() && !Desc.FragmentShader.HasValidStorage())) return {};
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
			Entry.ColorFormat                = Desc.ColorFormat;
			Entry.ColorAttachmentCount       = Desc.ColorAttachmentCount;
			Entry.ColorFormats               = Desc.ColorFormats;
			Entry.bUsePerAttachmentBlend     = Desc.bUsePerAttachmentBlend;
			Entry.ColorBlendModes            = Desc.ColorBlendModes;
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
			Entry.bUseBindlessSet1           = Desc.bUseBindlessSet1;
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
	FTaskHandle Admission)
{
	if (!Builder.IsGpuTimingEnabled())
	{
		return KInvalidTaskHandle;
	}

	FRDGBuilder*               BuilderPtr = &Builder;
	FRDGModule*                Self       = this;
	FScopedModuleAsyncCounter  Counter(&PendingAsyncTaskCount);

	return System.AddTask("RDG.ReadGpuTimings",
		[BuilderPtr, Self, Slot, Admission, Counter = std::move(Counter)](FTaskBuilder& TaskBuilder) mutable
		{
			TaskBuilder.DependsOn(Admission);
			return FTaskCallable{
				[BuilderPtr, Self, Slot, Counter = std::move(Counter)]()
				{
					std::vector<FRDGPassGpuTiming> Timings;
					(void)BuilderPtr->CollectGpuTimings(Slot, Timings);
					Self->PublishGpuTimings(std::move(Timings));
				} };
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

FRDGFrame FRDGModule::BeginFrame(FTaskSystem& System, const FFrameAdvance& Adv)
{
	if (!bInitialized || !RHILease || FrameSlotCount == 0
		|| bStopping.load(std::memory_order_acquire))
	{
		return {};
	}
	if (OpenFrame.bOpen)
	{
		MAHO_LOG_ERROR("RDG", "BeginFrame rejected: another frame is already open on slot {}",
			OpenFrame.Slot);
		return {};
	}

	LastSubmitSlot.store(KMaxRenderSlots, std::memory_order_release);
	LastSubmitTaskHandle = KInvalidTaskHandle;

	const std::size_t Slot = Adv.Slot % FrameSlotCount;

	// Guarantee the previous round on this ring slot has finished its CPU submit/timing tasks
	// before `Builder.BeginFrame` mutates `Slots[Slot]` (even if `System.FramesInFlight()` differs
	// from `FrameSlotCount` or the caller alternated `FTaskSystem` instances).
	if (SubmitTail && SubmitTail->System != &System)
	{
		// Task handles are local to a graph. Join instead of forwarding
		// dependencies when the driving graph changes.
		for (auto& Task : SlotInFlightTasks) RetireSubmission(Task);
	}
	RetireSubmission(SlotInFlightTasks[Slot]);
	// An aborted or failed frame never submitted its timestamp queries.
	const bool bHasGpuResults = SlotInFlightTasks[Slot].Succeeded.exchange(false, std::memory_order_acq_rel);

	FrameNumber = Adv.Frame;
	FrameExtent = ResolveSwapchainExtent();

	ReapRetiredTextures(FrameNumber);

	IRHI* const               Rhi = &*RHILease;
	auto* const Admitted = Builder.PrepareAdmission(Slot);
	FScopedModuleAsyncCounter AdmissionCounter(&PendingAsyncTaskCount);
	const FTaskHandle         Admission = System.AddTask("RDG.BeginFrameSlot",
		[Rhi, Slot, Admitted, AdmissionCounter = std::move(AdmissionCounter)](FTaskBuilder&) mutable
		{
			return FTaskCallable{
				[Rhi, Slot, Admitted, AdmissionCounter = std::move(AdmissionCounter)]()
				{
					Admitted->store(Rhi->BeginFrameSlot(Slot), std::memory_order_release);
				} };
		});

	if (!Admission.IsValid()) return {};
	std::vector<FRDGNamedTarget> NamedTargets = SnapshotNamedTargets(Slot);

	OpenFrame.bOpen          = true;
	OpenFrame.System         = &System;
	OpenFrame.Slot           = Slot;
	OpenFrame.Frame          = Adv.Frame;
	OpenFrame.Admission      = Admission;
	OpenFrame.ResolveContext = FNamedTargetResolveContext{ this, Slot };

	FRDGFrameDesc FrameDesc{};
	FrameDesc.SwapchainExtent     = FrameExtent;
	FrameDesc.NamedTargets        = NamedTargets;
	FrameDesc.NamedTargetUserData = &OpenFrame.ResolveContext;
	FrameDesc.ResolveNamedTarget  = &FRDGModule::ResolveNamedTargetCallback;

	Builder.BeginFrame(System, Slot, FrameDesc, Admission, Adv.Frame);
	OpenFrame.TimingReadback = bHasGpuResults ? AddTimingReadbackTask(System, Slot, Admission) : KInvalidTaskHandle;

	return MakeFrame(this, &Builder);
}

void FRDGModule::DrainAndCloseOpenFrame() noexcept
{
	if (!OpenFrame.bOpen)
	{
		return;
	}

	FTaskSystem* const System         = OpenFrame.System;
	const FTaskHandle  Admission      = OpenFrame.Admission;
	const FTaskHandle  TimingReadback = OpenFrame.TimingReadback;

	Builder.DiscardOpenFrame();
	OpenFrame = FOpenFrameState{};

	if (System != nullptr)
	{
		if (Admission.IsValid())
		{
			System->Wait(Admission);
		}
		if (TimingReadback.IsValid())
		{
			System->Wait(TimingReadback);
		}
	}
}

bool FRDGModule::SubmitOpenFrame() noexcept
{
	if (!OpenFrame.bOpen)
	{
		return false;
	}

	if (!bInitialized || !RHILease || bStopping.load(std::memory_order_acquire))
	{
		DrainAndCloseOpenFrame();
		return false;
	}

	if (Builder.HasBuildError())
	{
		MAHO_LOG_ERROR("RDG", "aborting frame {} submit: build errors occurred during pass setup",
			OpenFrame.Frame);
		DrainAndCloseOpenFrame();
		return false;
	}

	try
	{
		FTaskSystem&      System         = *OpenFrame.System;
		const std::size_t Slot           = OpenFrame.Slot;
		const FTaskHandle TimingReadback = OpenFrame.TimingReadback;
		FTaskHandle       SubmitHandle   = KInvalidTaskHandle;
		auto& SlotTask = SlotInFlightTasks[Slot];
		const bool bCompiled = Builder.CompileAndDispatch(System, TimingReadback,
			SubmitTail ? SubmitTail->Handle : KInvalidTaskHandle, &SlotTask.Succeeded, &PendingAsyncTaskCount, SubmitHandle);
		if (!bCompiled || !SubmitHandle.IsValid() || Builder.HasBuildError())
		{
			DrainAndCloseOpenFrame();
			return false;
		}
		LastSubmitTaskHandle = SubmitHandle;
		SlotTask.System = &System;
		SlotTask.Handle = SubmitHandle;
		SubmitTail = &SlotTask;
		LastSubmitSlot.store(Slot, std::memory_order_release);
		Builder.EndFrame();
		OpenFrame = FOpenFrameState{};
		return true;
	}
	catch (...)
	{
		DrainAndCloseOpenFrame();
		return false;
	}
}

void FRDGModule::AbortOpenFrame() noexcept
{
	DrainAndCloseOpenFrame();
}

} // namespace

} // namespace Maho::RDG

static constexpr const char* KRDGDependencies[] = { "RHI", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::RDG::FRDGModule, "RDG", KRDGDependencies)
