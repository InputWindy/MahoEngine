// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief `MahoMaterial` plugin entry & `IMaterialService` default implementation.
///
/// Key runtime guarantees:
///   - Works identically with or without `IRHI`, `IShaderCompiler`, `IVirtualFileSystem`,
///     `IReflectRegistry`, `IArchiveService`, or `IAsyncRuntime`.
///   - Async SPIR-V compilation runs through a module-owned `FThreadedServer("MaterialCompile")`
///     managed by `Runtime/Async` so `RequestStop` / `PollStop` drain cleanly without leaking tasks.
///   - Hot-reload (`UpdateMaterial`) keeps the previous ready `JobIndex` serving valid PSOs until
///     the newly compiled permutation reaches `Ready` and swaps cleanly at a frame boundary, retiring
///     the old pipelines through `FRHIDeferredDestroyQueue`.

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Material/IMaterial.h>
#include <RHI/IRHI.h>
#include <RHI/RHIDeferredDestroy.h>
#include <Runtime/Async/Async.h>
#include <ShaderCompiler/IShaderCompiler.h>

#include "MaterialCodec.h"
#include "MaterialDDC.h"
#include "MaterialGlslEmitter.h"
#include "MaterialParamBuffer.h"
#include "MaterialShaderMap.h"
#include "MaterialStaticAnalyzer.h"
#include "MaterialTemplate.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Maho::MaterialDetail
{

namespace
{

inline constexpr std::size_t KInvalidJobIndex = std::numeric_limits<std::size_t>::max();

[[nodiscard]] std::string MakeStageSuffix(EShaderStageType Stage)
{
	switch (Stage)
	{
	case EShaderStageType::Vertex:   return ".vert";
	case EShaderStageType::Fragment: return ".frag";
	case EShaderStageType::Compute:  return ".comp";
	}
	return ".glsl";
}

[[nodiscard]] std::uint64_t HashTargetAndMasterSubKey(
	const FMaterialAsset& Master,
	const FMaterialPipelineTargetDesc& Target,
	const FMaterialPassBindingLayout& Bindings,
	const FVertexInputLayout& VertexLayout,
	bool bBindless) noexcept
{
	std::uint64_t Hash = 14695981039346656037ull;
	const auto    Mix  = [&Hash](std::uint64_t V) noexcept
	{
		Hash ^= V;
		Hash *= 1099511628211ull;
	};
	const auto MixFloat = [&Mix](float V) noexcept
	{
		Mix(std::bit_cast<std::uint32_t>(V == 0.0f ? 0.0f : V));
	};
	const auto MixStencil = [&Mix](const FRHIStencilFaceState& S) noexcept
	{
		Mix(static_cast<std::uint64_t>(S.FailOp));
		Mix(static_cast<std::uint64_t>(S.PassOp));
		Mix(static_cast<std::uint64_t>(S.DepthFailOp));
		Mix(static_cast<std::uint64_t>(S.CompareOp));
		Mix(S.CompareMask);
		Mix(S.WriteMask);
		Mix(S.Reference);
	};

	Mix(static_cast<std::uint64_t>(Target.ColorFormat));
	Mix(Target.ColorAttachmentCount);
	for (std::uint32_t I = 0; I < Target.ColorAttachmentCount && I < KMaxRHIColorAttachments; ++I)
	{
		Mix(static_cast<std::uint64_t>(Target.ColorFormats[I]));
		Mix(static_cast<std::uint64_t>(Target.ColorBlendModes[I]));
	}
	Mix(Target.bUsePerAttachmentBlend ? 1u : 0u);
	Mix(static_cast<std::uint64_t>(Target.DepthFormat));
	Mix(Target.bOverrideDepth ? 1u : 0u);
	Mix((Target.bOverrideDepth ? Target.bDepthTest : Master.bDepthTest) ? 1u : 0u);
	Mix((Target.bOverrideDepth ? Target.bDepthWrite : (Master.bDepthWrite && !Master.IsTranslucent())) ? 1u : 0u);
	Mix(static_cast<std::uint64_t>(Target.DepthCompareOp));
	Mix(Target.bStencilTest ? 1u : 0u);
	if (Target.bStencilTest)
	{
		MixStencil(Target.StencilFront);
		MixStencil(Target.StencilBack);
	}
	const ERHICullMode EffectiveCull = Target.bOverrideCull
		? Target.CullMode
		: (Master.bTwoSided ? ERHICullMode::None : static_cast<ERHICullMode>(Master.CullMode));
	const ERHIBlendModeType EffectiveBlend = Target.bOverrideBlend
		? Target.BlendMode
		: ToRHIBlendMode(Master.BlendMode);
	Mix(static_cast<std::uint64_t>(EffectiveCull));
	Mix(static_cast<std::uint64_t>(Target.FrontFace));
	Mix(static_cast<std::uint64_t>(EffectiveBlend));
	Mix(static_cast<std::uint64_t>(Target.Topology));
	Mix(static_cast<std::uint64_t>(Target.PolygonMode));
	Mix(Target.bDepthClamp ? 1u : 0u);
	Mix(Target.bDepthBias ? 1u : 0u);
	MixFloat(Target.DepthBiasConstant);
	MixFloat(Target.DepthBiasSlope);
	Mix(static_cast<std::uint64_t>(Target.SampleCount));

	const std::uint32_t PushBytes = Target.PushConstantBytes != 0 ? Target.PushConstantBytes : Bindings.PushConstantBytes;
	const std::uint32_t UboCount  = Target.UniformBindingCount != 0 ? Target.UniformBindingCount : Bindings.UniformBindingCount;
	const std::uint32_t TexCount  = Target.SampledTextureBindingCount != 0 ? Target.SampledTextureBindingCount : Bindings.SampledTextureBindingCount;
	const std::uint32_t SsboCount = Target.StorageBufferBindingCount != 0 ? Target.StorageBufferBindingCount : Bindings.StorageBufferBindingCount;
	const std::uint32_t ImgCount  = Target.StorageImageBindingCount != 0 ? Target.StorageImageBindingCount : Bindings.StorageImageBindingCount;
	Mix(PushBytes);
	Mix(UboCount);
	Mix(TexCount);
	Mix(SsboCount);
	Mix(ImgCount);
	Mix(bBindless ? 1u : 0u);

	for (const FRHIVertexBinding& B : VertexLayout.Bindings)
	{
		Mix(B.Binding);
		Mix(B.Stride);
		Mix(B.bPerInstance ? 1u : 0u);
	}
	for (const FRHIVertexAttribute& A : VertexLayout.Attributes)
	{
		Mix(A.Location);
		Mix(A.Binding);
		Mix(static_cast<std::uint64_t>(A.Format));
		Mix(A.Offset);
	}
	return Hash;
}

struct FAsyncCompileResult
{
	std::size_t                JobIndex = KInvalidJobIndex;
	std::uint64_t              SessionGeneration = 0;
	bool                       bSuccess = false;
	std::vector<std::uint32_t> VertexSpirv;
	std::vector<std::uint32_t> FragmentSpirv;
	std::vector<std::uint32_t> ComputeSpirv;
	FMaterialCompileDiagnostic Diagnostic{};
};

struct FMaterialHash128Hasher
{
	std::size_t operator()(const FMaterialHash128& K) const noexcept
	{
		const std::uint64_t M = (K.High * 0x9E3779B97F4A7C15ull) ^ (K.Low + (K.High << 6u));
		return static_cast<std::size_t>(M ^ (M >> 32u));
	}
};

struct FPsoBuildKey
{
	std::size_t   JobIndex = KInvalidJobIndex;
	std::uint64_t SubKey   = 0;
	bool          bCompute = false;

	[[nodiscard]] constexpr bool operator==(const FPsoBuildKey&) const noexcept = default;
};

struct FPsoBuildKeyHasher
{
	std::size_t operator()(const FPsoBuildKey& K) const noexcept
	{
		std::uint64_t H = static_cast<std::uint64_t>(K.JobIndex) * 0x9E3779B97F4A7C15ull;
		H ^= K.SubKey + (H << 6u) + (H >> 2u);
		H ^= K.bCompute ? 0x517CC1B727220A95ull : 0ull;
		return static_cast<std::size_t>(H ^ (H >> 32u));
	}
};

struct FAsyncPsoBuildRequest
{
	std::size_t                JobIndex          = KInvalidJobIndex;
	std::uint64_t              SubKey            = 0;
	std::uint64_t              SessionGeneration = 0;
	bool                       bCompute          = false;
	bool                       bFromPrewarm      = false;

	// Owned copies so async worker never touches MaterialModule state.
	std::vector<std::uint32_t>       VertexSpirv;
	std::vector<std::uint32_t>       FragmentSpirv;
	std::vector<std::uint32_t>       ComputeSpirv;
	std::vector<FRHIVertexBinding>   VertexBindings;
	std::vector<FRHIVertexAttribute> VertexAttributes;
	std::string                      DebugName;

	FRHIGraphicsPipelineDesc         GraphicsDesc{};
	FRHIComputePipelineDesc          ComputeDesc{};
};

struct FAsyncPsoBuildResult
{
	std::size_t               JobIndex          = KInvalidJobIndex;
	std::uint64_t             SubKey            = 0;
	std::uint64_t             SessionGeneration = 0;
	bool                      bCompute          = false;
	bool                      bFromPrewarm      = false;
	FRHIPipelineHandle        GraphicsHandle{};
	FRHIComputePipelineHandle ComputeHandle{};
};

enum class EPrewarmEntryState : std::uint8_t
{
	WaitingForShader = 0, ///< Waiting for ShaderJob to become Ready/Failed
	WaitingForPso    = 1, ///< Async RHI PSO build in flight
	Done             = 2,
};

struct FPrewarmEntry
{
	std::size_t                 JobIndex   = KInvalidJobIndex;
	std::uint64_t               SubKey     = 0;
	std::uint32_t               MaterialSlot = 0;
	std::uint32_t               MaterialGen  = 0;
	std::string                 VertexFactoryName;
	std::string                 PassName;
	bool                        bCompute   = false;
	FMaterialPipelineTargetDesc TargetDesc{};
	EPrewarmEntryState          State      = EPrewarmEntryState::WaitingForShader;
};

[[nodiscard]] std::uint64_t ComputeComputeSubKey(const FMaterialPassBindingLayout& Bindings,
	bool bBindless) noexcept
{
	return (static_cast<std::uint64_t>(Bindings.PushConstantBytes) << 32u)
		| (static_cast<std::uint64_t>(Bindings.UniformBindingCount) << 24u)
		| (static_cast<std::uint64_t>(Bindings.SampledTextureBindingCount) << 16u)
		| (static_cast<std::uint64_t>(Bindings.StorageBufferBindingCount) << 8u)
		| (static_cast<std::uint64_t>(Bindings.StorageImageBindingCount))
		| (bBindless ? (1ull << 63u) : 0ull);
}

struct FMaterialRecord
{
	bool                          bAlive     = false;
	std::uint32_t                 Generation = 1;
	FMaterialAsset                Asset{};
	FMaterialStaticAnalysisResult Analysis{};
	FMaterialParamLayout          Layout{};
	FMaterialHash128              IrHash{};
	std::uint32_t                 ShadingBinId = 0;

	/// @brief Active job index per `(VFName + '\0' + PassName)`.
	std::unordered_map<std::string, std::size_t> ActiveJobs;
	/// @brief Hot-reload fallback job (previous good compiled job) kept until `ActiveJobs[key]` is Ready.
	std::unordered_map<std::string, std::size_t> PreviousReadyJobs;
};

struct FInstanceRecord
{
	bool                    bAlive             = false;
	std::uint32_t           Generation         = 1;
	FMaterialHandle         ParentMaterial{};
	FMaterialInstanceHandle ParentInstance{};
	FMaterialInstanceAsset  Desc{};

	std::uint32_t           GpuInstanceIndex   = KMaterialInvalidSlot;
	std::uint32_t           ParamSliceOffset   = 0;
	std::uint32_t           ParamSliceCount    = 0;
	std::uint32_t           TextureSliceOffset = 0;
	std::uint32_t           TextureSliceCount  = 0;

	/// @brief Resolved StaticSwitch values for this instance (sorted by name; Bool as 0/1, Int as value).
	std::vector<std::pair<std::string, std::int32_t>> ResolvedStaticSwitches;
	FMaterialHash128                          StaticSwitchHash{};
	/// @brief Optional per-instance jobs when `StaticSwitchHash` differs from Master's defaults.
	std::unordered_map<std::string, std::size_t> OverrideJobs;
};

[[nodiscard]] std::string MakePermKey(std::string_view VfName, std::string_view PassName)
{
	std::string Key;
	Key.reserve(VfName.size() + 1u + PassName.size());
	Key.append(VfName.data(), VfName.size());
	Key.push_back('\0');
	Key.append(PassName.data(), PassName.size());
	return Key;
}

class FMaterialModule final : public IModule, public IMaterialService
{
public:
	// ── IModule lifecycle ──────────────────────────────────────────────────────────────────

	bool Startup(FModuleContext& InContext) override
	{
		Services = &InContext.Services;
		bStopping.store(false, std::memory_order_release);

		// Optional reflection registration (no-op if Reflect plugin is not loaded).
		(void)Codec.RegisterReflectionTypes(*Services);

		// Do NOT hold a permanent `IAsyncRuntime` lease during Startup/Run — acquire/check it
		// only while submitting or stopping, and release in `RequestStop` so module teardown
		// never blocks the engine's HostServices lease counter.
		if (!Services->Register<IMaterialService>(this))
		{
			Codec.UnregisterReflectionTypes(*Services);
			Services = nullptr;
			return false;
		}
		return true;
	}

	void RequestStop(FModuleContext&) noexcept override
	{
		bStopping.store(true, std::memory_order_release);
		if (const std::unique_lock Lock(Mutex, std::try_to_lock); Lock.owns_lock())
		{
			ShutdownLocked();
		}
	}

	EModuleStopStatus PollStop(FModuleContext&) noexcept override
	{
		if (bCompileServerStarted && !CompileServer.IsIdle())
		{
			return EModuleStopStatus::Pending;
		}
		{
			const std::lock_guard Lock(Mutex);
			ShutdownLocked();
		}
		return EModuleStopStatus::Ready;
	}

	void Shutdown(FModuleContext& InContext) override
	{
		bStopping.store(true, std::memory_order_release);
		Shutdown();
		InContext.Services.Unregister<IMaterialService>();
		Codec.UnregisterReflectionTypes(InContext.Services);
		if (bCompileServerStarted)
		{
			CompileServer.Shutdown();
			bCompileServerStarted = false;
		}
		Services = nullptr;
	}

	~FMaterialModule() override
	{
		if (bCompileServerStarted)
		{
			CompileServer.Shutdown();
			bCompileServerStarted = false;
		}
	}

	// ── IMaterialService: 1. Lifecycle ─────────────────────────────────────────────────────

	bool Initialize(const FMaterialServiceConfig& InConfig) override
	{
		const std::lock_guard Lock(Mutex);
		if (bStopping.load(std::memory_order_acquire))
		{
			return false;
		}
		if (bInitialized)
		{
			ShutdownLocked();
		}

		// Re-attempt reflection registration in case Reflect started after Material in the install batch.
		if (Services != nullptr)
		{
			(void)Codec.RegisterReflectionTypes(*Services);
		}

		Config = InConfig;
		++SessionGeneration;

		// Acquire optional RHI on demand for init only (never retain a persistent lease on an undeclared
		// optional dependency, so reverse-order module teardown can never deadlock).
		auto  InitRhi = AcquireLiveRhi();
		IRHI* RhiPtr  = InitRhi ? &*InitRhi : nullptr;
		bGpuReady            = (RhiPtr != nullptr);
		bBindless            = bGpuReady && RhiPtr->GetCapabilities().bBindless;
		ShaderCapabilityMask = 0u;
		if (bGpuReady)
		{
			const FRHICapabilities& Caps = RhiPtr->GetCapabilities();
			if (Caps.bBindless)                  ShaderCapabilityMask |= (1u << 0);
			if (Caps.bBufferDeviceAddress)       ShaderCapabilityMask |= (1u << 1);
			if (Caps.bShaderBufferInt64Atomics)  ShaderCapabilityMask |= (1u << 2);
			if (Caps.bShaderImageInt64Atomics)   ShaderCapabilityMask |= (1u << 3);
		}
		EnvHash              = ComputeEnvironmentHash(ShaderCapabilityMask);

		const std::size_t Frames = bGpuReady ? RhiPtr->GetFramesInFlight() : 1u;

		if (!ParamBuffer.Initialize(RhiPtr, Frames,
				Config.InitialMaxInstances, Config.InitialMaxParamVec4,
				Config.InitialMaxTextureRefs, bGpuReady))
		{
			bGpuReady = false;
			return false;
		}

		DeferredDestroy.SetDelayFrames(static_cast<std::uint64_t>(Frames) + 1ull);
		Ddc.Initialize(Services, Config.DdcVirtualDirectory);

		// Spin up module-owned compile server via Runtime/Async if requested and available.
		if ((Config.bEnableAsyncCompile || Config.bEnableAsyncPsoCreate) && !bCompileServerStarted)
		{
			bCompileServerStarted = CompileServer.Initialize();
		}

		bRecordPsoRecipes   = Config.bRecordPsoRecipes;
		bEnableAsyncPso     = Config.bEnableAsyncPsoCreate;
		AsyncPsoBuildsCount = 0;

		if (Config.bRegisterDefaultPresets)
		{
			ShadingModels[std::string(BuiltInUnlit.GetName())] = &BuiltInUnlit;
		}

		bInitialized = true;
		return true;
	}

	void Shutdown() override
	{
		// Drain async compile server outside mutex to avoid deadlocks with completions.
		if (bCompileServerStarted)
		{
			CompileServer.Flush();
		}
		const std::lock_guard Lock(Mutex);
		ShutdownLocked();
	}

	bool IsInitialized() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		return bInitialized;
	}

	bool IsGpuReady() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		if (!bInitialized || !bGpuReady) return false;
		return static_cast<bool>(AcquireLiveRhi());
	}

	// ── IMaterialService: 2. Three-axis template registration ──────────────────────────────

	bool RegisterVertexFactory(const IMaterialVertexFactory* Factory) override
	{
		if (Factory == nullptr || Factory->GetName().empty())
		{
			return false;
		}
		const std::lock_guard Lock(Mutex);
		const std::string     Name(Factory->GetName());
		if (VertexFactories.contains(Name))
		{
			return false;
		}
		VertexFactories.emplace(Name, Factory);
		EnqueueMissingPermutationsLocked();
		return true;
	}

	bool UnregisterVertexFactory(std::string_view Name) override
	{
		const std::lock_guard Lock(Mutex);
		return VertexFactories.erase(std::string(Name)) > 0u;
	}

	const IMaterialVertexFactory* FindVertexFactory(std::string_view Name) const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		const auto            It = VertexFactories.find(std::string(Name));
		return (It != VertexFactories.end()) ? It->second : nullptr;
	}

	const IMaterialVertexFactory* FindVertexFactoryByRdgType(const void* RdgTypeId) const noexcept override
	{
		if (RdgTypeId == nullptr)
		{
			return nullptr;
		}
		const std::lock_guard Lock(Mutex);
		for (const auto& Pair : VertexFactories)
		{
			if (Pair.second->GetRdgTypeId() == RdgTypeId)
			{
				return Pair.second;
			}
		}
		return nullptr;
	}

	bool RegisterShadingModel(const IMaterialShadingModel* Model) override
	{
		if (Model == nullptr || Model->GetName().empty())
		{
			return false;
		}
		const std::lock_guard Lock(Mutex);
		const std::string     Name(Model->GetName());
		if (ShadingModels.contains(Name))
		{
			return false;
		}
		ShadingModels.emplace(Name, Model);
		EnqueueMissingPermutationsLocked();
		return true;
	}

	bool UnregisterShadingModel(std::string_view Name) override
	{
		const std::lock_guard Lock(Mutex);
		return ShadingModels.erase(std::string(Name)) > 0u;
	}

	const IMaterialShadingModel* FindShadingModel(std::string_view Name) const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		const auto            It = ShadingModels.find(std::string(Name));
		return (It != ShadingModels.end()) ? It->second : nullptr;
	}

	bool RegisterPassTemplate(const IMaterialPassTemplate* PassTemplate) override
	{
		if (PassTemplate == nullptr || PassTemplate->GetName().empty())
		{
			return false;
		}
		const std::lock_guard Lock(Mutex);
		const std::string     Name(PassTemplate->GetName());
		if (PassTemplates.contains(Name))
		{
			return false;
		}
		PassTemplates.emplace(Name, PassTemplate);
		EnqueueMissingPermutationsLocked();
		return true;
	}

	bool UnregisterPassTemplate(std::string_view Name) override
	{
		const std::lock_guard Lock(Mutex);
		return PassTemplates.erase(std::string(Name)) > 0u;
	}

	const IMaterialPassTemplate* FindPassTemplate(std::string_view Name) const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		const auto            It = PassTemplates.find(std::string(Name));
		return (It != PassTemplates.end()) ? It->second : nullptr;
	}

	// ── IMaterialService: 3. L0 Master Materials ───────────────────────────────────────────

	FMaterialHandle RegisterMaterial(const FMaterialAsset& Master,
		FMaterialCompileDiagnostic* OutDiag) override
	{
		FAnalysisOutput Analyzed{};
		if (!AnalyzeMaterialAsset(Master, Analyzed))
		{
			if (OutDiag != nullptr)
			{
				*OutDiag = Analyzed.Diagnostic;
			}
			return {};
		}

		const std::lock_guard Lock(Mutex);
		if (!bInitialized || bStopping.load(std::memory_order_acquire))
		{
			return {};
		}

		std::uint32_t SlotIdx = 0;
		if (!FreeMaterialSlots.empty())
		{
			SlotIdx = FreeMaterialSlots.back();
			FreeMaterialSlots.pop_back();
		}
		else
		{
			SlotIdx = static_cast<std::uint32_t>(Materials.size());
			Materials.emplace_back();
		}

		FMaterialRecord& Rec = Materials[SlotIdx];
		Rec.bAlive           = true;
		if (Rec.Generation == 0u)
		{
			Rec.Generation = 1u;
		}
		Rec.Asset        = Master;
		Rec.Analysis     = Analyzed.Analysis;
		Rec.Layout       = std::move(Analyzed.Layout);
		Rec.IrHash       = ComputeMaterialIrHash(Rec.Asset, Rec.Analysis, Rec.Layout);
		Rec.ShadingBinId = NextShadingBinId++;
		Rec.ActiveJobs.clear();
		Rec.PreviousReadyJobs.clear();

		EnqueueMaterialPermutationsLocked(Rec);

		if (OutDiag != nullptr)
		{
			*OutDiag = Analyzed.Diagnostic;
		}
		return FMaterialHandle{ SlotIdx, Rec.Generation };
	}

	bool UpdateMaterial(FMaterialHandle Handle, const FMaterialAsset& Master,
		FMaterialCompileDiagnostic* OutDiag) override
	{
		FAnalysisOutput Analyzed{};
		if (!AnalyzeMaterialAsset(Master, Analyzed))
		{
			if (OutDiag != nullptr)
			{
				*OutDiag = Analyzed.Diagnostic;
			}
			return false;
		}

		const std::lock_guard Lock(Mutex);
		FMaterialRecord*      Rec = FindMaterialLocked(Handle);
		if (Rec == nullptr)
		{
			return false;
		}

		const FMaterialHash128 NewIrHash   = ComputeMaterialIrHash(Master, Analyzed.Analysis, Analyzed.Layout);
		const bool             bLayoutSame = (Rec->Layout.LayoutHash == Analyzed.Layout.LayoutHash);

		// Preserve currently-ready jobs as seamless hot-reload fallbacks!
		for (const auto& Pair : Rec->ActiveJobs)
		{
			const FMaterialShaderJob* Job = ShaderMap.FindJob(Pair.second);
			if (Job != nullptr && Job->State == EMaterialShaderJobState::Ready)
			{
				Rec->PreviousReadyJobs[Pair.first] = Pair.second;
			}
		}

		Rec->Asset    = Master;
		Rec->Analysis = Analyzed.Analysis;
		Rec->Layout   = std::move(Analyzed.Layout);
		Rec->IrHash   = NewIrHash;
		Rec->ActiveJobs.clear();

		EnqueueMaterialPermutationsLocked(*Rec);

		// Re-sync existing instances of this Master (re-allocate slices if schema changed).
		auto  RhiLeaseLocal = bGpuReady ? AcquireLiveRhi() : TServiceLease<IRHI>{};
		IRHI* RhiPtr        = RhiLeaseLocal ? &*RhiLeaseLocal : nullptr;
		for (std::uint32_t I = 0; I < static_cast<std::uint32_t>(Instances.size()); ++I)
		{
			FInstanceRecord& Inst = Instances[I];
			if (!Inst.bAlive || Inst.ParentMaterial != Handle)
			{
				continue;
			}
			if (!bLayoutSame)
			{
				ParamBuffer.ReleaseParamSlice(Inst.ParamSliceOffset, Inst.ParamSliceCount);
				ParamBuffer.ReleaseTextureSlice(Inst.TextureSliceOffset, Inst.TextureSliceCount);
				Inst.ParamSliceCount    = Rec->Layout.ParamVec4Count;
				Inst.TextureSliceCount  = Rec->Layout.TextureParamCount;
				Inst.ParamSliceOffset   = ParamBuffer.AllocateParamSlice(Inst.ParamSliceCount, RhiPtr, &DeferredDestroy);
				Inst.TextureSliceOffset = ParamBuffer.AllocateTextureSlice(Inst.TextureSliceCount, RhiPtr, &DeferredDestroy);
			}
			Inst.OverrideJobs.clear();
			SyncInstanceToGpuLocked(Inst, *Rec);
		}

		if (OutDiag != nullptr)
		{
			*OutDiag = Analyzed.Diagnostic;
		}
		return true;
	}

	bool UnregisterMaterial(FMaterialHandle Handle) override
	{
		const std::lock_guard Lock(Mutex);
		FMaterialRecord*      Rec = FindMaterialLocked(Handle);
		if (Rec == nullptr)
		{
			return false;
		}

		// Refuse unregister while live instances still reference this Master.
		for (const FInstanceRecord& Inst : Instances)
		{
			if (Inst.bAlive && Inst.ParentMaterial == Handle)
			{
				return false;
			}
		}

		Rec->bAlive = false;
		++Rec->Generation;
		if (Rec->Generation == 0u)
		{
			Rec->Generation = 1u;
		}
		Rec->ActiveJobs.clear();
		Rec->PreviousReadyJobs.clear();
		FreeMaterialSlots.push_back(Handle.Index);
		return true;
	}

	bool GetMaterial(FMaterialHandle Handle, FMaterialAsset& OutMaster) const override
	{
		const std::lock_guard Lock(Mutex);
		const FMaterialRecord* Rec = FindMaterialLocked(Handle);
		if (Rec == nullptr)
		{
			return false;
		}
		OutMaster = Rec->Asset;
		return true;
	}

	// ── IMaterialService: 4. L2 Material Instances & L3 CustomData ─────────────────────────

	FMaterialInstanceHandle CreateInstance(const FMaterialInstanceAsset& InstanceDesc) override
	{
		const std::lock_guard Lock(Mutex);
		if (!bInitialized || bStopping.load(std::memory_order_acquire))
		{
			return {};
		}

		FMaterialHandle ResolvedMaster = InstanceDesc.ParentMaterial;
		if (InstanceDesc.ParentInstance.IsValid())
		{
			const FInstanceRecord* ParentInst = FindInstanceLocked(InstanceDesc.ParentInstance);
			if (ParentInst == nullptr)
			{
				return {};
			}
			// Check inheritance depth ceiling.
			std::uint32_t          Depth = 1u;
			FMaterialInstanceHandle Cur   = ParentInst->ParentInstance;
			while (Cur.IsValid())
			{
				if (++Depth >= KMaterialMaxInstanceDepth)
				{
					return {};
				}
				const FInstanceRecord* Next = FindInstanceLocked(Cur);
				if (Next == nullptr)
				{
					return {};
				}
				Cur = Next->ParentInstance;
			}
			ResolvedMaster = ParentInst->ParentMaterial;
		}

		FMaterialRecord* MasterRec = FindMaterialLocked(ResolvedMaster);
		if (MasterRec == nullptr)
		{
			return {};
		}

		auto                RhiLeaseLocal = bGpuReady ? AcquireLiveRhi() : TServiceLease<IRHI>{};
		IRHI*               RhiPtr        = RhiLeaseLocal ? &*RhiLeaseLocal : nullptr;
		const std::uint32_t GpuIdx        = ParamBuffer.AllocateInstance(RhiPtr, &DeferredDestroy);
		if (GpuIdx == KMaterialInvalidSlot)
		{
			return {};
		}
		const std::uint32_t ParamOff = ParamBuffer.AllocateParamSlice(
			MasterRec->Layout.ParamVec4Count, RhiPtr, &DeferredDestroy);
		if (ParamOff == KMaterialInvalidSlot)
		{
			ParamBuffer.ReleaseInstance(GpuIdx);
			return {};
		}
		const std::uint32_t TexOff = ParamBuffer.AllocateTextureSlice(
			MasterRec->Layout.TextureParamCount, RhiPtr, &DeferredDestroy);
		if (TexOff == KMaterialInvalidSlot)
		{
			ParamBuffer.ReleaseParamSlice(ParamOff, MasterRec->Layout.ParamVec4Count);
			ParamBuffer.ReleaseInstance(GpuIdx);
			return {};
		}

		std::uint32_t SlotIdx = 0;
		if (!FreeInstanceSlots.empty())
		{
			SlotIdx = FreeInstanceSlots.back();
			FreeInstanceSlots.pop_back();
		}
		else
		{
			SlotIdx = static_cast<std::uint32_t>(Instances.size());
			Instances.emplace_back();
		}

		FInstanceRecord& Inst = Instances[SlotIdx];
		Inst.bAlive           = true;
		if (Inst.Generation == 0u)
		{
			Inst.Generation = 1u;
		}
		Inst.ParentMaterial     = ResolvedMaster;
		Inst.ParentInstance     = InstanceDesc.ParentInstance;
		Inst.Desc               = InstanceDesc;
		Inst.Desc.ParentMaterial = ResolvedMaster;
		Inst.GpuInstanceIndex   = GpuIdx;
		Inst.ParamSliceOffset   = ParamOff;
		Inst.ParamSliceCount    = MasterRec->Layout.ParamVec4Count;
		Inst.TextureSliceOffset = TexOff;
		Inst.TextureSliceCount  = MasterRec->Layout.TextureParamCount;
		Inst.OverrideJobs.clear();

		SyncInstanceToGpuLocked(Inst, *MasterRec);
		return FMaterialInstanceHandle{ SlotIdx, Inst.Generation };
	}

	bool UpdateInstance(FMaterialInstanceHandle Handle, const FMaterialInstanceAsset& InstanceDesc) override
	{
		const std::lock_guard Lock(Mutex);
		FInstanceRecord*      Inst = FindInstanceLocked(Handle);
		if (Inst == nullptr)
		{
			return false;
		}
		FMaterialRecord* MasterRec = FindMaterialLocked(Inst->ParentMaterial);
		if (MasterRec == nullptr)
		{
			return false;
		}

		// Cycle check if parent instance changed.
		if (InstanceDesc.ParentInstance.IsValid())
		{
			FMaterialInstanceHandle Cur   = InstanceDesc.ParentInstance;
			std::uint32_t           Depth = 0;
			while (Cur.IsValid())
			{
				if (Cur == Handle || ++Depth >= KMaterialMaxInstanceDepth)
				{
					return false;
				}
				const FInstanceRecord* P = FindInstanceLocked(Cur);
				if (P == nullptr || P->ParentMaterial != Inst->ParentMaterial)
				{
					return false;
				}
				Cur = P->ParentInstance;
			}
			Inst->ParentInstance = InstanceDesc.ParentInstance;
		}

		Inst->Desc                = InstanceDesc;
		Inst->Desc.ParentMaterial = Inst->ParentMaterial;
		Inst->Desc.ParentInstance = Inst->ParentInstance;
		SyncInstanceToGpuLocked(*Inst, *MasterRec);
		PropagateChildrenSyncLocked(Handle);
		return true;
	}

	bool DestroyInstance(FMaterialInstanceHandle Handle) override
	{
		const std::lock_guard Lock(Mutex);
		FInstanceRecord*      Inst = FindInstanceLocked(Handle);
		if (Inst == nullptr)
		{
			return false;
		}
		ParamBuffer.ReleaseParamSlice(Inst->ParamSliceOffset, Inst->ParamSliceCount);
		ParamBuffer.ReleaseTextureSlice(Inst->TextureSliceOffset, Inst->TextureSliceCount);
		ParamBuffer.ReleaseInstance(Inst->GpuInstanceIndex);

		Inst->bAlive = false;
		++Inst->Generation;
		if (Inst->Generation == 0u)
		{
			Inst->Generation = 1u;
		}
		Inst->GpuInstanceIndex = KMaterialInvalidSlot;
		Inst->OverrideJobs.clear();
		FreeInstanceSlots.push_back(Handle.Index);
		return true;
	}

	bool SetInstanceScalar(FMaterialInstanceHandle Handle, std::string_view Name, float Value) override
	{
		const std::lock_guard Lock(Mutex);
		FInstanceRecord*      Inst = FindInstanceLocked(Handle);
		if (Inst == nullptr) return false;
		FMaterialRecord* Master = FindMaterialLocked(Inst->ParentMaterial);
		if (Master == nullptr) return false;
		const FMaterialParamSlot* Slot = Master->Layout.FindSlot(Name);
		if (Slot == nullptr || Slot->Type != EMaterialParamType::Float
			|| Slot->SpaceType != EMaterialParamSpaceType::Uniform)
		{
			return false;
		}
		UpsertOverride(Inst->Desc.Scalars, Name, Value);
		SyncInstanceToGpuLocked(*Inst, *Master);
		PropagateChildrenSyncLocked(Handle);
		return true;
	}

	bool SetInstanceVector(FMaterialInstanceHandle Handle, std::string_view Name, const FVec4& Value) override
	{
		const std::lock_guard Lock(Mutex);
		FInstanceRecord*      Inst = FindInstanceLocked(Handle);
		if (Inst == nullptr) return false;
		FMaterialRecord* Master = FindMaterialLocked(Inst->ParentMaterial);
		if (Master == nullptr) return false;
		const FMaterialParamSlot* Slot = Master->Layout.FindSlot(Name);
		if (Slot == nullptr || Slot->SpaceType != EMaterialParamSpaceType::Uniform
			|| (Slot->Type != EMaterialParamType::Float2 && Slot->Type != EMaterialParamType::Float3
				&& Slot->Type != EMaterialParamType::Float4))
		{
			return false;
		}
		UpsertOverride(Inst->Desc.Vectors, Name, Value);
		SyncInstanceToGpuLocked(*Inst, *Master);
		PropagateChildrenSyncLocked(Handle);
		return true;
	}

	bool SetInstanceInt(FMaterialInstanceHandle Handle, std::string_view Name, std::int32_t Value) override
	{
		const std::lock_guard Lock(Mutex);
		FInstanceRecord*      Inst = FindInstanceLocked(Handle);
		if (Inst == nullptr) return false;
		FMaterialRecord* Master = FindMaterialLocked(Inst->ParentMaterial);
		if (Master == nullptr) return false;
		const FMaterialParamSlot* Slot = Master->Layout.FindSlot(Name);
		if (Slot == nullptr || Slot->Type != EMaterialParamType::Int
			|| (Slot->SpaceType != EMaterialParamSpaceType::Uniform
				&& Slot->SpaceType != EMaterialParamSpaceType::StaticSwitch))
		{
			return false;
		}
		UpsertOverride(Inst->Desc.Ints, Name, Value);
		SyncInstanceToGpuLocked(*Inst, *Master);
		PropagateChildrenSyncLocked(Handle);
		return true;
	}

	bool SetInstanceBool(FMaterialInstanceHandle Handle, std::string_view Name, bool Value) override
	{
		const std::lock_guard Lock(Mutex);
		FInstanceRecord*      Inst = FindInstanceLocked(Handle);
		if (Inst == nullptr) return false;
		FMaterialRecord* Master = FindMaterialLocked(Inst->ParentMaterial);
		if (Master == nullptr) return false;
		const FMaterialParamSlot* Slot = Master->Layout.FindSlot(Name);
		if (Slot == nullptr || Slot->Type != EMaterialParamType::Bool
			|| (Slot->SpaceType != EMaterialParamSpaceType::Uniform
				&& Slot->SpaceType != EMaterialParamSpaceType::StaticSwitch))
		{
			return false;
		}
		UpsertOverride(Inst->Desc.Bools, Name, Value);
		SyncInstanceToGpuLocked(*Inst, *Master);
		PropagateChildrenSyncLocked(Handle);
		return true;
	}

	bool SetInstanceTexture(FMaterialInstanceHandle Handle, std::string_view Name,
		FMaterialTextureRef Ref) override
	{
		const std::lock_guard Lock(Mutex);
		FInstanceRecord*      Inst = FindInstanceLocked(Handle);
		if (Inst == nullptr) return false;
		FMaterialRecord* Master = FindMaterialLocked(Inst->ParentMaterial);
		if (Master == nullptr) return false;
		const FMaterialParamSlot* Slot = Master->Layout.FindSlot(Name);
		if (Slot == nullptr || !Slot->IsTexture() || Slot->SpaceType != EMaterialParamSpaceType::Uniform)
		{
			return false;
		}
		bool bFound = false;
		for (FMaterialTextureOverride& O : Inst->Desc.Textures)
		{
			if (O.Name == Name)
			{
				O.PackedRef = Ref.Packed;
				bFound      = true;
				break;
			}
		}
		if (!bFound)
		{
			Inst->Desc.Textures.push_back(FMaterialTextureOverride{ std::string(Name), {}, Ref.Packed });
		}
		SyncInstanceToGpuLocked(*Inst, *Master);
		PropagateChildrenSyncLocked(Handle);
		return true;
	}

	bool SetInstanceMatrix(FMaterialInstanceHandle Handle, std::string_view Name,
		const FMat4& Value) override
	{
		const std::lock_guard Lock(Mutex);
		FInstanceRecord*      Inst = FindInstanceLocked(Handle);
		if (Inst == nullptr) return false;
		FMaterialRecord* Master = FindMaterialLocked(Inst->ParentMaterial);
		if (Master == nullptr) return false;
		const FMaterialParamSlot* Slot = Master->Layout.FindSlot(Name);
		if (Slot == nullptr || Slot->Type != EMaterialParamType::Mat4
			|| Slot->SpaceType != EMaterialParamSpaceType::Uniform)
		{
			return false;
		}
		const FMaterialMatrixOverride Entry = FMaterialMatrixOverride::FromMat4(std::string(Name), Value);
		bool bFound = false;
		for (FMaterialMatrixOverride& O : Inst->Desc.Matrices)
		{
			if (O.Name == Name)
			{
				O      = Entry;
				bFound = true;
				break;
			}
		}
		if (!bFound)
		{
			Inst->Desc.Matrices.push_back(Entry);
		}
		SyncInstanceToGpuLocked(*Inst, *Master);
		PropagateChildrenSyncLocked(Handle);
		return true;
	}

	bool SetInstanceCustomData(FMaterialInstanceHandle Handle, const FVec4& CustomData0,
		const FVec4& CustomData1, const FVec4& CustomData2, const FVec4& CustomData3) override
	{
		const std::lock_guard Lock(Mutex);
		FInstanceRecord*      Inst = FindInstanceLocked(Handle);
		if (Inst == nullptr) return false;
		Inst->Desc.CustomData0 = CustomData0;
		Inst->Desc.CustomData1 = CustomData1;
		Inst->Desc.CustomData2 = CustomData2;
		Inst->Desc.CustomData3 = CustomData3;
		const FVec4 Data[4]    = { CustomData0, CustomData1, CustomData2, CustomData3 };
		ParamBuffer.WriteCustomData(Inst->GpuInstanceIndex, std::span<const FVec4>(Data, 4u));
		return true;
	}

	bool GetInstanceParent(FMaterialInstanceHandle Handle, FMaterialHandle& OutParent) const override
	{
		const std::lock_guard  Lock(Mutex);
		const FInstanceRecord* Inst = FindInstanceLocked(Handle);
		if (Inst == nullptr) return false;
		OutParent = Inst->ParentMaterial;
		return true;
	}

	// ── IMaterialService: 5. Pure-CPU Analysis, Hashing & Diagnostics ──────────────────────

	bool AnalyzeMaterial(const FMaterialAsset& Master,
		FMaterialStaticAnalysisResult& OutAnalysis,
		FMaterialParamLayout& OutLayout,
		FMaterialCompileDiagnostic& OutDiag) const override
	{
		FAnalysisOutput Analyzed{};
		const bool      bOk = AnalyzeMaterialAsset(Master, Analyzed);
		OutAnalysis         = Analyzed.Analysis;
		OutLayout           = std::move(Analyzed.Layout);
		OutDiag             = std::move(Analyzed.Diagnostic);
		return bOk;
	}

	bool CompileCheck(const FMaterialAsset& Master,
		std::string_view VertexFactoryName, std::string_view PassName,
		FMaterialCompileDiagnostic& OutDiag,
		std::string* OutGeneratedVertexGlsl,
		std::string* OutGeneratedFragmentGlsl,
		std::string* OutGeneratedComputeGlsl,
		bool bInvokeShaderCompiler) const override
	{
		OutDiag = FMaterialCompileDiagnostic{};
		if (OutGeneratedVertexGlsl) OutGeneratedVertexGlsl->clear();
		if (OutGeneratedFragmentGlsl) OutGeneratedFragmentGlsl->clear();
		if (OutGeneratedComputeGlsl) OutGeneratedComputeGlsl->clear();

		FAnalysisOutput Analyzed{};
		if (!AnalyzeMaterialAsset(Master, Analyzed))
		{
			OutDiag = std::move(Analyzed.Diagnostic);
			return false;
		}

		const IMaterialVertexFactory* VF    = nullptr;
		const IMaterialShadingModel*  Model = nullptr;
		const IMaterialPassTemplate*  Pass  = nullptr;
		bool                          bLocalBindless = false;
		TServiceLease<IShaderCompiler> LocalCompiler;
		{
			const std::lock_guard Lock(Mutex);
			const auto            VfIt   = VertexFactories.find(std::string(VertexFactoryName));
			const auto            ModIt  = ShadingModels.find(Master.ShadingModel);
			const auto            PassIt = PassTemplates.find(std::string(PassName));
			VF                           = (VfIt != VertexFactories.end()) ? VfIt->second : nullptr;
			Model                        = (ModIt != ShadingModels.end()) ? ModIt->second : nullptr;
			Pass                         = (PassIt != PassTemplates.end()) ? PassIt->second : nullptr;
			bLocalBindless               = bBindless;
			if (bInvokeShaderCompiler && Services != nullptr)
			{
				LocalCompiler = Services->Acquire<IShaderCompiler>();
			}
		}

		if (VF == nullptr)
		{
			OutDiag.Section = "Template";
			OutDiag.Message = "unknown VertexFactory: " + std::string(VertexFactoryName);
			return false;
		}
		if (Model == nullptr)
		{
			OutDiag.Section = "Template";
			OutDiag.Message = "unknown ShadingModel: " + Master.ShadingModel;
			return false;
		}
		if (Pass == nullptr)
		{
			OutDiag.Section = "Template";
			OutDiag.Message = "unknown PassTemplate: " + std::string(PassName);
			return false;
		}

		if (!Pass->ShouldCompile(Master, Analyzed.Analysis, *VF))
		{
			OutDiag.bSuccess = true;
			OutDiag.Message  = "permutation pruned by pass template";
			return true;
		}

		const auto Switches     = CollectMasterDefaultStaticSwitches(Master);
		const auto Stages       = Pass->GetRequiredStages(Master, Analyzed.Analysis);
		const auto Anchors      = BuildCodeBlockAnchors(Master);
		const auto PassBindings = Pass->GetBindingLayout(Master, bLocalBindless);

		for (const EShaderStageType Stage : Stages)
		{
			FMaterialEmitContext Ctx{};
			BuildMaterialEmitContext(Master, Analyzed.Analysis, Analyzed.Layout,
				*VF, *Model, PassBindings, Switches, bLocalBindless, Stage, Ctx);

			std::string Source;
			std::string EmitError;
			if (!Pass->EmitStageGlsl(Stage, Ctx, Source, EmitError))
			{
				OutDiag.bSuccess = false;
				OutDiag.Section  = "Template";
				OutDiag.Message  = EmitError.empty() ? "pass template GLSL emission failed" : std::move(EmitError);
				return false;
			}

			if (Stage == EShaderStageType::Vertex && OutGeneratedVertexGlsl) *OutGeneratedVertexGlsl = Source;
			if (Stage == EShaderStageType::Fragment && OutGeneratedFragmentGlsl) *OutGeneratedFragmentGlsl = Source;
			if (Stage == EShaderStageType::Compute && OutGeneratedComputeGlsl) *OutGeneratedComputeGlsl = Source;

			if (bInvokeShaderCompiler && LocalCompiler)
			{
				const std::string          BaseName   = Master.Name.empty() ? std::string("Material") : Master.Name;
				const std::string          ShaderName = BaseName + MakeStageSuffix(Stage);
				std::vector<std::uint32_t> Spirv;
				std::string                CompilerLog;
				if (!LocalCompiler->CompileGlslStageToSpirvWithDiagnostics(
						Source, Stage, BaseName, Spirv, CompilerLog))
				{
					(void)MapCompilerDiagnostics(Anchors, CompilerLog, ShaderName, OutDiag);
					return false;
				}
			}
		}

		OutDiag.bSuccess = true;
		return true;
	}

	bool MapCompilerDiagnostic(const FMaterialAsset& Master, std::string_view RawCompilerLog,
		std::string_view ShaderName, FMaterialCompileDiagnostic& OutDiag) const override
	{
		const auto Anchors = BuildCodeBlockAnchors(Master);
		return MapCompilerDiagnostics(Anchors, RawCompilerLog, ShaderName, OutDiag);
	}

	bool GetMaterialParamLayout(FMaterialHandle Handle, FMaterialParamLayout& OutLayout) const override
	{
		const std::lock_guard  Lock(Mutex);
		const FMaterialRecord* Rec = FindMaterialLocked(Handle);
		if (Rec == nullptr) return false;
		OutLayout = Rec->Layout;
		return true;
	}

	bool GetMaterialAnalysis(FMaterialHandle Handle, FMaterialStaticAnalysisResult& OutAnalysis) const override
	{
		const std::lock_guard  Lock(Mutex);
		const FMaterialRecord* Rec = FindMaterialLocked(Handle);
		if (Rec == nullptr) return false;
		OutAnalysis = Rec->Analysis;
		return true;
	}

	FMaterialHash128 ComputeMaterialContentHash(const FMaterialAsset& Master) const override
	{
		FAnalysisOutput Analyzed{};
		if (!AnalyzeMaterialAsset(Master, Analyzed))
		{
			return {};
		}
		return ComputeMaterialIrHash(Master, Analyzed.Analysis, Analyzed.Layout);
	}

	// ── IMaterialService: 6. Per-Frame Runtime & Pipeline Retrieval ────────────────────────

	void PumpAsyncCompilations() override
	{
		// 1. Harvest finished async SPIR-V compile results & async PSO creation results first.
		std::vector<FAsyncCompileResult>  Completed;
		std::vector<FAsyncPsoBuildResult> CompletedPsos;
		{
			const std::lock_guard CGuard(CompletedMutex);
			Completed.swap(CompletedResults);
			CompletedPsos.swap(CompletedPsoResults);
		}

		// 2. Apply completed results, flush deferred GPU destructions, and collect new jobs to launch.
		struct FPendingLaunch
		{
			std::size_t                   JobIndex = KInvalidJobIndex;
			std::uint64_t                 Gen      = 0;
			FMaterialShaderKey            Key{};
			std::vector<EShaderStageType> Stages;
			std::string                   DebugName;
			std::vector<FCodeBlockLineAnchor> Anchors;
			std::vector<std::pair<EShaderStageType, std::string>> Sources;
			bool                          bEmitFailed = false;
			FMaterialCompileDiagnostic    EmitDiag{};
		};
		std::vector<FPendingLaunch>      Launches;
		std::vector<FAsyncPsoBuildRequest> PsoLaunches;

		{
			const std::lock_guard Lock(Mutex);
			if (!bInitialized || bStopping.load(std::memory_order_acquire))
			{
				return;
			}

			auto  RhiLeaseLocal = bGpuReady ? AcquireLiveRhi() : TServiceLease<IRHI>{};
			IRHI* RhiPtr        = RhiLeaseLocal ? &*RhiLeaseLocal : nullptr;
			if (RhiPtr != nullptr)
			{
				(void)DeferredDestroy.Flush(*RhiPtr);
			}

			for (FAsyncCompileResult& Res : Completed)
			{
				if (Res.SessionGeneration != SessionGeneration)
				{
					continue;
				}
				ApplyCompileResultLocked(Res);
			}

			for (FAsyncPsoBuildResult& PsoRes : CompletedPsos)
			{
				ApplyPsoBuildResultLocked(PsoRes, RhiPtr);
			}

			const std::uint32_t Budget = (Config.MaxCompilesPerPump == 0u)
				? std::numeric_limits<std::uint32_t>::max()
				: Config.MaxCompilesPerPump;
			std::uint32_t Dispatched = 0;

			auto& Jobs = ShaderMap.Jobs();
			for (std::size_t JobIdx = 0; JobIdx < Jobs.size() && Dispatched < Budget; ++JobIdx)
			{
				FMaterialShaderJob& Job = Jobs[JobIdx];
				if (Job.State != EMaterialShaderJobState::Pending)
				{
					continue;
				}

				// Fast path: check DDC for all required stages before touching GLSL emission/shaderc!
				bool                       bAllDdcHit = !Job.RequiredStages.empty();
				std::vector<std::uint32_t> VSpirv, FSpirv, CSpirv;
				for (const EShaderStageType Stage : Job.RequiredStages)
				{
					const FMaterialHash128 StageKey = Job.Key.ComputeStageDdcKey(static_cast<std::uint8_t>(Stage));
					std::vector<std::uint32_t> Loaded;
					if (!Ddc.Load(StageKey, Loaded))
					{
						bAllDdcHit = false;
						break;
					}
					if (Stage == EShaderStageType::Vertex) VSpirv = std::move(Loaded);
					else if (Stage == EShaderStageType::Fragment) FSpirv = std::move(Loaded);
					else if (Stage == EShaderStageType::Compute) CSpirv = std::move(Loaded);
				}

				if (bAllDdcHit)
				{
					Job.VertexSpirv         = std::move(VSpirv);
					Job.FragmentSpirv       = std::move(FSpirv);
					Job.ComputeSpirv        = std::move(CSpirv);
					Job.Diagnostic.bSuccess = true;
					Job.State               = EMaterialShaderJobState::Ready;
					RetireSupersededFallbackJobsLocked(JobIdx);
					++Dispatched;
					continue;
				}

				// Emit GLSL on the driving thread while template pointers are locked.
				FPendingLaunch Launch{};
				Launch.JobIndex  = JobIdx;
				Launch.Gen       = SessionGeneration;
				Launch.Key       = Job.Key;
				Launch.Stages    = Job.RequiredStages;
				Launch.DebugName = Job.DebugName;

				if (!EmitJobSourcesLocked(JobIdx, Launch.Sources, Launch.Anchors, Launch.EmitDiag))
				{
					Job.State      = EMaterialShaderJobState::Failed;
					Job.Diagnostic = std::move(Launch.EmitDiag);
					++Dispatched;
					continue;
				}

				Job.State = EMaterialShaderJobState::Compiling;
				ShaderMap.RecordCompileAttempt();
				Launches.push_back(std::move(Launch));
				++Dispatched;
			}

			// Collect staged Prewarm & pending Async PSO builds up to `MaxPsoCreatesPerPump`.
			CollectPsoBuildLaunchesLocked(RhiPtr, PsoLaunches);
		}

		// 3. Execute SPIR-V compilation asynchronously on `CompileServer` or inline.
		for (FPendingLaunch& Launch : Launches)
		{
			auto RunCompile = [this, L = std::move(Launch)]() mutable
			{
				FAsyncCompileResult Res{};
				Res.JobIndex          = L.JobIndex;
				Res.SessionGeneration = L.Gen;
				Res.bSuccess          = true;

				auto Compiler = (Services != nullptr) ? Services->Acquire<IShaderCompiler>() : TServiceLease<IShaderCompiler>{};
				if (!Compiler)
				{
					Res.bSuccess            = false;
					Res.Diagnostic.bSuccess = false;
					Res.Diagnostic.Section  = "Template";
					Res.Diagnostic.Message  = "IShaderCompiler service is not installed";
				}
				else
				{
					for (const auto& Pair : L.Sources)
					{
						const EShaderStageType Stage      = Pair.first;
						const std::string&     Source     = Pair.second;
						const std::string      ShaderName = L.DebugName + MakeStageSuffix(Stage);
						std::vector<std::uint32_t> Spirv;
						std::string                ErrorLog;
						if (!Compiler->CompileGlslStageToSpirvWithDiagnostics(
								Source, Stage, L.DebugName, Spirv, ErrorLog))
						{
							Res.bSuccess = false;
							(void)MapCompilerDiagnostics(L.Anchors, ErrorLog, ShaderName, Res.Diagnostic);
							break;
						}
						const FMaterialHash128 StageKey = L.Key.ComputeStageDdcKey(static_cast<std::uint8_t>(Stage));
						Ddc.Store(StageKey, std::span<const std::uint32_t>(Spirv));

						if (Stage == EShaderStageType::Vertex) Res.VertexSpirv = std::move(Spirv);
						else if (Stage == EShaderStageType::Fragment) Res.FragmentSpirv = std::move(Spirv);
						else if (Stage == EShaderStageType::Compute) Res.ComputeSpirv = std::move(Spirv);
					}
					if (Res.bSuccess)
					{
						Res.Diagnostic.bSuccess = true;
					}
				}

				const std::lock_guard CGuard(CompletedMutex);
				CompletedResults.push_back(std::move(Res));
			};

			if (bCompileServerStarted && Config.bEnableAsyncCompile && !bStopping.load(std::memory_order_acquire))
			{
				if (!CompileServer.TryPost(std::move(RunCompile)))
				{
					// Server rejected (stopping): drop cleanly.
				}
			}
			else
			{
				RunCompile();
				// Apply immediately for synchronous mode so caller sees Ready right after Pump.
				std::vector<FAsyncCompileResult> SyncDone;
				{
					const std::lock_guard CGuard(CompletedMutex);
					SyncDone.swap(CompletedResults);
				}
				const std::lock_guard Lock(Mutex);
				for (FAsyncCompileResult& R : SyncDone)
				{
					if (R.SessionGeneration == SessionGeneration)
					{
						ApplyCompileResultLocked(R);
					}
				}
			}
		}

		// 4. Execute PSO creation requests asynchronously on `CompileServer` or inline.
		for (FAsyncPsoBuildRequest& Req : PsoLaunches)
		{
			auto RunPsoBuild = [this, R = std::move(Req)]() mutable
			{
				FAsyncPsoBuildResult Res{};
				Res.JobIndex          = R.JobIndex;
				Res.SubKey            = R.SubKey;
				Res.SessionGeneration = R.SessionGeneration;
				Res.bCompute          = R.bCompute;
				Res.bFromPrewarm      = R.bFromPrewarm;

				auto LocalRhi = AcquireLiveRhi();
				if (LocalRhi && !bStopping.load(std::memory_order_acquire))
				{
					if (R.bCompute)
					{
						R.ComputeDesc.ComputeShader = FRHIShaderBytecode::FromSpirV(R.ComputeSpirv);
						R.ComputeDesc.DebugName    = R.DebugName;
						Res.ComputeHandle          = LocalRhi->CreateComputePipeline(R.ComputeDesc);
					}
					else
					{
						R.GraphicsDesc.VertexShader     = FRHIShaderBytecode::FromSpirV(R.VertexSpirv);
						R.GraphicsDesc.FragmentShader   = R.FragmentSpirv.empty() ? FRHIShaderBytecode{} : FRHIShaderBytecode::FromSpirV(R.FragmentSpirv);
						R.GraphicsDesc.VertexBindings   = R.VertexBindings;
						R.GraphicsDesc.VertexAttributes = R.VertexAttributes;
						R.GraphicsDesc.DebugName        = R.DebugName;
						Res.GraphicsHandle              = LocalRhi->CreateGraphicsPipeline(R.GraphicsDesc);
					}
				}

				const std::lock_guard CGuard(CompletedMutex);
				CompletedPsoResults.push_back(std::move(Res));
			};

			const bool bUseAsyncWorker = bCompileServerStarted
				&& (Config.bEnableAsyncCompile || bEnableAsyncPso)
				&& !bStopping.load(std::memory_order_acquire);

			if (bUseAsyncWorker)
			{
				if (!CompileServer.TryPost(std::move(RunPsoBuild)))
				{
					// Stopping: drop cleanly.
				}
			}
			else
			{
				RunPsoBuild();
				std::vector<FAsyncPsoBuildResult> SyncPsos;
				{
					const std::lock_guard CGuard(CompletedMutex);
					SyncPsos.swap(CompletedPsoResults);
				}
				const std::lock_guard Lock(Mutex);
				auto  LocalRhi = bGpuReady ? AcquireLiveRhi() : TServiceLease<IRHI>{};
				IRHI* RhiPtr   = LocalRhi ? &*LocalRhi : nullptr;
				for (FAsyncPsoBuildResult& P : SyncPsos)
				{
					ApplyPsoBuildResultLocked(P, RhiPtr);
				}
			}
		}
	}

	EMaterialFlushResult TryFlushDirtyParameters(std::size_t FrameSlot) override
	{
		const std::lock_guard Lock(Mutex);
		if (!bInitialized || !ParamBuffer.HasSlot(FrameSlot)) return EMaterialFlushResult::Failed;
		if (!bGpuReady || !ParamBuffer.IsDirty(FrameSlot)) return EMaterialFlushResult::Ready;

		auto Rhi = AcquireLiveRhi();
		if (!Rhi) return EMaterialFlushResult::Failed;
		if (!Rhi->IsSlotComplete(FrameSlot)) return EMaterialFlushResult::SlotBusy;
		return ParamBuffer.FlushDirty(*Rhi, FrameSlot)
			? EMaterialFlushResult::Ready : EMaterialFlushResult::Failed;
	}

	FRHIPipelineHandle GetOrFallbackGraphicsPipeline(
		FMaterialInstanceHandle Instance,
		std::string_view VertexFactoryName,
		std::string_view PassName,
		const FMaterialPipelineTargetDesc& TargetDesc) override
	{
		const std::lock_guard Lock(Mutex);
		auto                  RhiLeaseLocal = bGpuReady ? AcquireLiveRhi() : TServiceLease<IRHI>{};
		IRHI*                 RhiPtr        = RhiLeaseLocal ? &*RhiLeaseLocal : nullptr;
		if (!bInitialized || RhiPtr == nullptr)
		{
			return {};
		}

		const FInstanceRecord* Inst = FindInstanceLocked(Instance);
		if (Inst == nullptr) return {};
		FMaterialRecord* Master = FindMaterialLocked(Inst->ParentMaterial);
		if (Master == nullptr) return {};

		const auto VfIt   = VertexFactories.find(std::string(VertexFactoryName));
		const auto ModIt  = ShadingModels.find(Master->Asset.ShadingModel);
		const auto PassIt = PassTemplates.find(std::string(PassName));
		if (VfIt == VertexFactories.end() || ModIt == ShadingModels.end() || PassIt == PassTemplates.end())
		{
			return {};
		}
		const IMaterialVertexFactory& VF   = *VfIt->second;
		const IMaterialShadingModel&  Model = *ModIt->second;
		const IMaterialPassTemplate&  Pass = *PassIt->second;

		if (!Pass.ShouldCompile(Master->Asset, Master->Analysis, VF))
		{
			return {};
		}

		const std::string PermKey = MakePermKey(VertexFactoryName, PassName);
		std::size_t       JobIdx  = ResolveJobForInstanceLocked(*Inst, *Master, PermKey);

		// Lazy-register if templates were registered or switches changed.
		if (JobIdx == KInvalidJobIndex)
		{
			JobIdx = EnqueueSinglePermutationLocked(*Master, VF, Model, Pass,
				Inst->ResolvedStaticSwitches, Inst->StaticSwitchHash,
				(Inst->StaticSwitchHash == ComputeStaticSwitchHash(CollectMasterDefaultStaticSwitches(Master->Asset)))
					? &Master->ActiveJobs
					: const_cast<std::unordered_map<std::string, std::size_t>*>(&Inst->OverrideJobs));
		}

		const FMaterialPassBindingLayout Bindings = Pass.GetBindingLayout(Master->Asset, bBindless);
		FVertexInputLayout               VertexLayout{};
		VF.GetVertexInputLayout(VertexLayout);
		const std::uint64_t SubKey = HashTargetAndMasterSubKey(
			Master->Asset, TargetDesc, Bindings, VertexLayout, bBindless);

		if (bRecordPsoRecipes)
		{
			RecordPsoRecipeLocked(*Master, Inst->ResolvedStaticSwitches, VertexFactoryName, PassName,
				false, &TargetDesc);
		}

		auto TryBuildFromJob = [&](std::size_t CandidateIdx, bool bAllowAsyncDefer) -> FRHIPipelineHandle
		{
			FMaterialShaderJob* Job = ShaderMap.FindJob(CandidateIdx);
			if (Job == nullptr || Job->State != EMaterialShaderJobState::Ready || Job->VertexSpirv.empty())
			{
				return {};
			}
			if (FRHIPipelineHandle Cached = ShaderMap.FindGraphicsPipeline(CandidateIdx, SubKey); Cached.IsValid())
			{
				return Cached;
			}

			if (bAllowAsyncDefer && bEnableAsyncPso && bCompileServerStarted)
			{
				EnqueueAsyncGraphicsPsoLocked(CandidateIdx, SubKey, *Master, Pass, TargetDesc,
					Bindings, VertexLayout, *Job, false);
				return {};
			}

			FRHIGraphicsPipelineDesc Desc = BuildGraphicsPipelineDesc(
				*Master, Pass, TargetDesc, Bindings, VertexLayout, *Job, bBindless);

			FRHIPipelineHandle Created = RhiPtr->CreateGraphicsPipeline(Desc);
			if (Created.IsValid())
			{
				ShaderMap.StoreGraphicsPipeline(CandidateIdx, SubKey, Created);
			}
			return Created;
		};

		// 1. Active permutation Ready -> return cached PSO (or enqueue async build / build sync).
		if (FRHIPipelineHandle Active = TryBuildFromJob(JobIdx, true); Active.IsValid())
		{
			return Active;
		}

		// 2. Hot-reload grace: keep serving previous good Ready permutation while new one compiles or builds PSO!
		const auto PrevIt = Master->PreviousReadyJobs.find(PermKey);
		if (PrevIt != Master->PreviousReadyJobs.end())
		{
			if (FRHIPipelineHandle Prev = TryBuildFromJob(PrevIt->second, false); Prev.IsValid())
			{
				return Prev;
			}
		}

		// 3. First-time compile / async PSO build fallback PSO (checkerboard / template-supplied fallback).
		return GetOrCreateFallbackGraphicsPipelineLocked(*RhiPtr, *Master, VF, Model, Pass,
			TargetDesc, Bindings, VertexLayout, SubKey);
	}

	FRHIComputePipelineHandle GetOrFallbackComputePipeline(
		FMaterialInstanceHandle Instance,
		std::string_view VertexFactoryName,
		std::string_view PassName) override
	{
		const std::lock_guard Lock(Mutex);
		auto                  RhiLeaseLocal = bGpuReady ? AcquireLiveRhi() : TServiceLease<IRHI>{};
		IRHI*                 RhiPtr        = RhiLeaseLocal ? &*RhiLeaseLocal : nullptr;
		if (!bInitialized || RhiPtr == nullptr)
		{
			return {};
		}

		const FInstanceRecord* Inst = FindInstanceLocked(Instance);
		if (Inst == nullptr) return {};
		FMaterialRecord* Master = FindMaterialLocked(Inst->ParentMaterial);
		if (Master == nullptr) return {};

		const auto VfIt   = VertexFactories.find(std::string(VertexFactoryName));
		const auto ModIt  = ShadingModels.find(Master->Asset.ShadingModel);
		const auto PassIt = PassTemplates.find(std::string(PassName));
		if (VfIt == VertexFactories.end() || ModIt == ShadingModels.end() || PassIt == PassTemplates.end())
		{
			return {};
		}
		const IMaterialVertexFactory& VF    = *VfIt->second;
		const IMaterialShadingModel&  Model = *ModIt->second;
		const IMaterialPassTemplate&  Pass  = *PassIt->second;
		if (!Pass.ShouldCompile(Master->Asset, Master->Analysis, VF))
		{
			return {};
		}

		const std::string PermKey = MakePermKey(VertexFactoryName, PassName);
		std::size_t       JobIdx  = ResolveJobForInstanceLocked(*Inst, *Master, PermKey);
		if (JobIdx == KInvalidJobIndex)
		{
			JobIdx = EnqueueSinglePermutationLocked(*Master, VF, Model, Pass,
				Inst->ResolvedStaticSwitches, Inst->StaticSwitchHash,
				(Inst->StaticSwitchHash == ComputeStaticSwitchHash(CollectMasterDefaultStaticSwitches(Master->Asset)))
					? &Master->ActiveJobs
					: const_cast<std::unordered_map<std::string, std::size_t>*>(&Inst->OverrideJobs));
		}

		const FMaterialPassBindingLayout Bindings = Pass.GetBindingLayout(Master->Asset, bBindless);
		const std::uint64_t              SubKey   = ComputeComputeSubKey(Bindings, bBindless);

		if (bRecordPsoRecipes)
		{
			RecordPsoRecipeLocked(*Master, Inst->ResolvedStaticSwitches, VertexFactoryName, PassName,
				true, nullptr);
		}

		auto TryBuildCompute = [&](std::size_t CandidateIdx, bool bAllowAsyncDefer) -> FRHIComputePipelineHandle
		{
			FMaterialShaderJob* Job = ShaderMap.FindJob(CandidateIdx);
			if (Job == nullptr || Job->State != EMaterialShaderJobState::Ready || Job->ComputeSpirv.empty())
			{
				return {};
			}
			if (FRHIComputePipelineHandle Cached = ShaderMap.FindComputePipeline(CandidateIdx, SubKey); Cached.IsValid())
			{
				return Cached;
			}
			if (bAllowAsyncDefer && bEnableAsyncPso && bCompileServerStarted)
			{
				EnqueueAsyncComputePsoLocked(CandidateIdx, SubKey, Bindings, *Job, false);
				return {};
			}
			FRHIComputePipelineDesc Desc = BuildComputePipelineDesc(Bindings, *Job, bBindless);

			FRHIComputePipelineHandle Created = RhiPtr->CreateComputePipeline(Desc);
			if (Created.IsValid())
			{
				ShaderMap.StoreComputePipeline(CandidateIdx, SubKey, Created);
			}
			return Created;
		};

		if (FRHIComputePipelineHandle Active = TryBuildCompute(JobIdx, true); Active.IsValid())
		{
			return Active;
		}
		const auto PrevIt = Master->PreviousReadyJobs.find(PermKey);
		if (PrevIt != Master->PreviousReadyJobs.end())
		{
			if (FRHIComputePipelineHandle Prev = TryBuildCompute(PrevIt->second, false); Prev.IsValid())
			{
				return Prev;
			}
		}
		return {};
	}

	bool IsPermutationReady(FMaterialInstanceHandle Instance,
		std::string_view VertexFactoryName, std::string_view PassName) const override
	{
		const std::lock_guard  Lock(Mutex);
		const FInstanceRecord* Inst = FindInstanceLocked(Instance);
		if (Inst == nullptr) return false;
		const FMaterialRecord* Master = FindMaterialLocked(Inst->ParentMaterial);
		if (Master == nullptr) return false;

		const std::string PermKey = MakePermKey(VertexFactoryName, PassName);
		const std::size_t JobIdx  = ResolveJobForInstanceLocked(*Inst, *Master, PermKey);
		const FMaterialShaderJob* Job = ShaderMap.FindJob(JobIdx);
		return Job != nullptr && Job->State == EMaterialShaderJobState::Ready;
	}

	FRHIBufferHandle GetMaterialParamSSBO(std::size_t FrameSlot) const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		return ParamBuffer.GetBuffer(FrameSlot);
	}

	FMaterialGlobalConstants GetGlobalConstants() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		return ParamBuffer.MakeGlobalConstants();
	}

	std::uint32_t GetInstanceIndex(FMaterialInstanceHandle Instance) const noexcept override
	{
		const std::lock_guard  Lock(Mutex);
		const FInstanceRecord* Inst = FindInstanceLocked(Instance);
		return (Inst != nullptr) ? Inst->GpuInstanceIndex : KMaterialInvalidSlot;
	}

	std::uint32_t GetShadingBinId(FMaterialInstanceHandle Instance) const noexcept override
	{
		const std::lock_guard  Lock(Mutex);
		const FInstanceRecord* Inst = FindInstanceLocked(Instance);
		if (Inst == nullptr) return 0u;
		const FMaterialRecord* Master = FindMaterialLocked(Inst->ParentMaterial);
		return (Master != nullptr) ? Master->ShadingBinId : 0u;
	}

	FMaterialServiceStats GetStats() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		FMaterialServiceStats S{};
		for (const FMaterialRecord& M : Materials)
		{
			if (M.bAlive) ++S.MaterialCount;
		}
		S.InstanceCount         = ParamBuffer.GetLiveInstanceCount();
		S.InstanceCapacity      = ParamBuffer.GetInstanceCapacity();
		S.ParamVec4Capacity     = ParamBuffer.GetParamVec4Capacity();
		S.TextureRefCapacity    = ParamBuffer.GetTextureRefCapacity();
		S.VertexFactoryCount    = static_cast<std::uint32_t>(VertexFactories.size());
		S.ShadingModelCount     = static_cast<std::uint32_t>(ShadingModels.size());
		S.PassTemplateCount     = static_cast<std::uint32_t>(PassTemplates.size());
		S.ShaderCompileCount    = ShaderMap.GetCompileAttempts();
		S.ShaderCacheHits       = ShaderMap.GetPipelineCacheHits();
		const auto DdcC         = Ddc.GetCounters();
		S.DdcHits               = static_cast<std::uint32_t>(DdcC.Hits);
		S.DdcMisses             = static_cast<std::uint32_t>(DdcC.Misses);
		S.DdcDiskWrites         = static_cast<std::uint32_t>(DdcC.DiskWrites);
		S.GraphicsPipelineCount  = static_cast<std::uint32_t>(ShaderMap.GetGraphicsPipelineCount());
		S.ComputePipelineCount   = static_cast<std::uint32_t>(ShaderMap.GetComputePipelineCount());
		S.PendingCompiles        = ShaderMap.CountPendingOrCompiling();
		S.PendingPsoCreates      = static_cast<std::uint32_t>(PendingAsyncPsoRequests.size() + InFlightPsoBuilds.size());
		S.AsyncPsoBuilds         = AsyncPsoBuildsCount;
		S.RecordedPsoRecipeCount = static_cast<std::uint32_t>(RecordedPsoRecipes.size());
		S.SsboResizeCount        = ParamBuffer.GetResizeCount();
		return S;
	}

	// ── IMaterialService: 7. Reserved 1x1 Default Textures ─────────────────────────────────

	FRHITextureHandle GetDefaultWhiteTexture() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		return ParamBuffer.GetDefaultTexture(FMaterialTextureRef::KDefaultWhiteSlot);
	}
	FRHITextureHandle GetDefaultBlackTexture() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		return ParamBuffer.GetDefaultTexture(FMaterialTextureRef::KDefaultBlackSlot);
	}
	FRHITextureHandle GetDefaultNormalTexture() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		return ParamBuffer.GetDefaultTexture(FMaterialTextureRef::KDefaultNormalSlot);
	}
	FRHITextureHandle GetDefaultOrmTexture() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		return ParamBuffer.GetDefaultTexture(FMaterialTextureRef::KDefaultOrmSlot);
	}
	FMaterialTextureRef GetDefaultTextureRef(std::uint32_t DefaultSlotIndex) const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		const std::uint32_t   Clamped = (DefaultSlotIndex < 4u) ? DefaultSlotIndex : 0u;
		if (bBindless)
		{
			const std::uint32_t BindlessSlot = ParamBuffer.GetDefaultBindlessSlot(Clamped);
			if (BindlessSlot != KInvalidBindlessIndex)
			{
				return FMaterialTextureRef::Make(BindlessSlot, EMaterialTextureSourceType::Bindless2D);
			}
		}
		return FMaterialTextureRef::Make(Clamped, EMaterialTextureSourceType::Bindless2D);
	}

	// ── IMaterialService: 8. Serialization & DDC ───────────────────────────────────────────

	bool SerializeMaterialAsset(const FMaterialAsset& Asset, EMaterialCodecFormat Format,
		std::vector<std::byte>& OutBytes) const override
	{
		return (Services != nullptr) && Codec.SerializeMaterial(*Services, Asset, Format, OutBytes);
	}

	bool DeserializeMaterialAsset(FMaterialAsset& OutAsset, EMaterialCodecFormat Format,
		std::span<const std::byte> Bytes) const override
	{
		return (Services != nullptr) && Codec.DeserializeMaterial(*Services, OutAsset, Format, Bytes);
	}

	bool SerializeInstanceAsset(const FMaterialInstanceAsset& Asset, EMaterialCodecFormat Format,
		std::vector<std::byte>& OutBytes) const override
	{
		return (Services != nullptr) && Codec.SerializeInstance(*Services, Asset, Format, OutBytes);
	}

	bool DeserializeInstanceAsset(FMaterialInstanceAsset& OutAsset, EMaterialCodecFormat Format,
		std::span<const std::byte> Bytes) const override
	{
		return (Services != nullptr) && Codec.DeserializeInstance(*Services, OutAsset, Format, Bytes);
	}

	std::uint64_t GetDdcHitCount() const noexcept override { return Ddc.GetCounters().Hits; }
	std::uint64_t GetDdcMissCount() const noexcept override { return Ddc.GetCounters().Misses; }
	std::size_t   ClearDdcMemoryCache() override { return Ddc.ClearMemory(); }

	// ── IMaterialService: 9. PSO Baking, Offline Cook Enumeration, Prewarm & Async PSO ────

	void SetPsoRecordingEnabled(bool bEnabled) override
	{
		const std::lock_guard Lock(Mutex);
		bRecordPsoRecipes = bEnabled;
	}

	bool IsPsoRecordingEnabled() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		return bRecordPsoRecipes;
	}

	void ExportRecordedPsoCollection(FMaterialPsoCollection& OutCollection,
		std::string_view CollectionName) const override
	{
		const std::lock_guard Lock(Mutex);
		OutCollection.Version = KMaterialPsoCollectionVersion;
		OutCollection.Name    = std::string(CollectionName);
		OutCollection.Recipes = RecordedPsoRecipes;
	}

	void ClearRecordedPsoCollection() override
	{
		const std::lock_guard Lock(Mutex);
		RecordedPsoRecipes.clear();
		RecordedPsoIds.clear();
	}

	std::size_t CollectCookPsoRecipes(
		std::span<const FMaterialCookPassTarget> PassTargets,
		FMaterialPsoCollection& OutCollection) const override
	{
		const std::lock_guard Lock(Mutex);
		OutCollection.Version = KMaterialPsoCollectionVersion;

		std::unordered_set<FMaterialHash128, FMaterialHash128Hasher> SeenIds;
		SeenIds.reserve(OutCollection.Recipes.size() + 32u);
		for (const FMaterialPsoRecipe& Existing : OutCollection.Recipes)
		{
			SeenIds.insert(Existing.ComputeRecipeId());
		}

		std::size_t Added = 0;
		for (std::uint32_t MatSlot = 0; MatSlot < static_cast<std::uint32_t>(Materials.size()); ++MatSlot)
		{
			const FMaterialRecord& M = Materials[MatSlot];
			if (!M.bAlive) continue;
			if (!ShadingModels.contains(M.Asset.ShadingModel)) continue;

			// Collect unique static-switch sets: Master default + every live Instance of this Master.
			std::vector<std::vector<std::pair<std::string, std::int32_t>>> SwitchSets;
			std::unordered_set<FMaterialHash128, FMaterialHash128Hasher>   SeenSw;
			{
				auto DefSw = CollectMasterDefaultStaticSwitches(M.Asset);
				SeenSw.insert(ComputeStaticSwitchHash(DefSw));
				SwitchSets.push_back(std::move(DefSw));
			}
			const FMaterialHandle MatHandle{ MatSlot, M.Generation };
			for (const FInstanceRecord& Inst : Instances)
			{
				if (!Inst.bAlive || Inst.ParentMaterial != MatHandle) continue;
				if (SeenSw.insert(Inst.StaticSwitchHash).second)
				{
					SwitchSets.push_back(Inst.ResolvedStaticSwitches);
				}
			}

			for (const auto& VfPair : VertexFactories)
			{
				const IMaterialVertexFactory& VF = *VfPair.second;
				for (const FMaterialCookPassTarget& PT : PassTargets)
				{
					const auto PassIt = PassTemplates.find(PT.PassName);
					if (PassIt == PassTemplates.end()) continue;
					const IMaterialPassTemplate& Pass = *PassIt->second;
					if (!Pass.ShouldCompile(M.Asset, M.Analysis, VF)) continue;

					for (const auto& Switches : SwitchSets)
					{
						FMaterialPsoRecipe Recipe = MakePsoRecipe(
							M, Switches, VF.GetName(), Pass.GetName(), PT.bCompute,
							PT.bCompute ? nullptr : &PT.TargetDesc);
						const FMaterialHash128 Id = Recipe.ComputeRecipeId();
						if (SeenIds.insert(Id).second)
						{
							OutCollection.Recipes.push_back(std::move(Recipe));
							++Added;
						}
					}
				}
			}
		}
		return Added;
	}

	bool SerializePsoCollection(const FMaterialPsoCollection& Collection,
		EMaterialCodecFormat Format, std::vector<std::byte>& OutBytes) const override
	{
		return (Services != nullptr) && Codec.SerializePsoCollection(*Services, Collection, Format, OutBytes);
	}

	bool DeserializePsoCollection(FMaterialPsoCollection& OutCollection,
		EMaterialCodecFormat Format, std::span<const std::byte> Bytes) const override
	{
		return (Services != nullptr) && Codec.DeserializePsoCollection(*Services, OutCollection, Format, Bytes);
	}

	std::uint32_t PrewarmPsoCollection(const FMaterialPsoCollection& Collection) override
	{
		const std::lock_guard Lock(Mutex);
		if (!bInitialized || bStopping.load(std::memory_order_acquire))
		{
			return 0u;
		}

		// Reset prewarm tracking for this new batch.
		PrewarmEntries.clear();
		PrewarmProgress       = FMaterialPsoPrewarmProgress{};
		PrewarmProgress.Total = static_cast<std::uint32_t>(Collection.Recipes.size());

		if (Collection.Recipes.empty())
		{
			return 0u;
		}

		// Ensure CompileServer is available if async compile/PSO is desired.
		if ((Config.bEnableAsyncCompile || bEnableAsyncPso) && !bCompileServerStarted)
		{
			bCompileServerStarted = CompileServer.Initialize();
		}

		std::unordered_set<FMaterialHash128, FMaterialHash128Hasher> BatchSeen;
		BatchSeen.reserve(Collection.Recipes.size());
		std::uint32_t Enqueued = 0;

		for (const FMaterialPsoRecipe& Recipe : Collection.Recipes)
		{
			if (!BatchSeen.insert(Recipe.ComputeRecipeId()).second)
			{
				++PrewarmProgress.Skipped;
				++PrewarmProgress.Completed;
				continue;
			}

			// Locate matching registered Master Material (by GUID first, then IR hash, then Name).
			std::uint32_t    FoundSlot = std::numeric_limits<std::uint32_t>::max();
			FMaterialRecord* Master    = FindMaterialByRecipeLocked(Recipe, FoundSlot);
			if (Master == nullptr)
			{
				++PrewarmProgress.Skipped;
				++PrewarmProgress.Completed;
				continue;
			}

			const auto VfIt   = VertexFactories.find(Recipe.VertexFactoryName);
			const auto ModIt  = ShadingModels.find(Master->Asset.ShadingModel);
			const auto PassIt = PassTemplates.find(Recipe.PassName);
			if (VfIt == VertexFactories.end() || ModIt == ShadingModels.end() || PassIt == PassTemplates.end())
			{
				++PrewarmProgress.Skipped;
				++PrewarmProgress.Completed;
				continue;
			}

			const IMaterialVertexFactory& VF    = *VfIt->second;
			const IMaterialShadingModel&  Model = *ModIt->second;
			const IMaterialPassTemplate&  Pass  = *PassIt->second;
			if (!Pass.ShouldCompile(Master->Asset, Master->Analysis, VF))
			{
				++PrewarmProgress.Skipped;
				++PrewarmProgress.Completed;
				continue;
			}

			// Canonicalize recipe static switches against Master defaults.
			std::vector<std::pair<std::string, std::int32_t>> Switches =
				CollectMasterDefaultStaticSwitches(Master->Asset);
			for (const FMaterialIntOverride& Sw : Recipe.StaticSwitches)
			{
				for (auto& Pair : Switches)
				{
					if (Pair.first == Sw.Name)
					{
						Pair.second = Sw.Value;
						break;
					}
				}
			}
			const FMaterialHash128 SwHash = ComputeStaticSwitchHash(Switches);
			const FMaterialHash128 DefaultSwHash =
				ComputeStaticSwitchHash(CollectMasterDefaultStaticSwitches(Master->Asset));

			const std::size_t JobIdx = EnqueueSinglePermutationLocked(
				*Master, VF, Model, Pass, Switches, SwHash,
				(SwHash == DefaultSwHash) ? &Master->ActiveJobs : nullptr);

			const FMaterialPassBindingLayout Bindings = Pass.GetBindingLayout(Master->Asset, bBindless);
			const FMaterialPipelineTargetDesc TargetDesc = Recipe.bCompute
				? FMaterialPipelineTargetDesc{}
				: Recipe.TargetDesc.ToTargetDesc();

			std::uint64_t SubKey = 0;
			if (Recipe.bCompute)
			{
				SubKey = ComputeComputeSubKey(Bindings, bBindless);
				if (ShaderMap.HasComputePipeline(JobIdx, SubKey))
				{
					++PrewarmProgress.CacheHits;
					++PrewarmProgress.Completed;
					continue;
				}
			}
			else
			{
				FVertexInputLayout VertexLayout{};
				VF.GetVertexInputLayout(VertexLayout);
				SubKey = HashTargetAndMasterSubKey(Master->Asset, TargetDesc, Bindings, VertexLayout, bBindless);
				if (ShaderMap.HasGraphicsPipeline(JobIdx, SubKey))
				{
					++PrewarmProgress.CacheHits;
					++PrewarmProgress.Completed;
					continue;
				}
			}

			// In CPU-only mode we still warm SPIR-V DDC, then mark Completed once Job is Ready.
			FPrewarmEntry Entry{};
			Entry.JobIndex          = JobIdx;
			Entry.SubKey            = SubKey;
			Entry.MaterialSlot      = FoundSlot;
			Entry.MaterialGen       = Master->Generation;
			Entry.VertexFactoryName = Recipe.VertexFactoryName;
			Entry.PassName          = Recipe.PassName;
			Entry.bCompute          = Recipe.bCompute;
			Entry.TargetDesc        = TargetDesc;
			Entry.State             = EPrewarmEntryState::WaitingForShader;
			PrewarmEntries.push_back(std::move(Entry));
			++Enqueued;
		}

		PrewarmProgress.bActive = (PrewarmProgress.Completed < PrewarmProgress.Total);
		return Enqueued;
	}

	FMaterialPsoPrewarmProgress GetPrewarmProgress() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		return PrewarmProgress;
	}

	void SetAsyncPsoCreationEnabled(bool bEnabled) override
	{
		const std::lock_guard Lock(Mutex);
		bEnableAsyncPso = bEnabled;
		if (bEnabled && bInitialized && !bCompileServerStarted && !bStopping.load(std::memory_order_acquire))
		{
			bCompileServerStarted = CompileServer.Initialize();
		}
	}

	bool IsAsyncPsoCreationEnabled() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		return bEnableAsyncPso;
	}

	bool IsGraphicsPipelineReady(
		FMaterialInstanceHandle Instance,
		std::string_view VertexFactoryName,
		std::string_view PassName,
		const FMaterialPipelineTargetDesc& TargetDesc) const override
	{
		const std::lock_guard  Lock(Mutex);
		const FInstanceRecord* Inst = FindInstanceLocked(Instance);
		if (Inst == nullptr) return false;
		const FMaterialRecord* Master = FindMaterialLocked(Inst->ParentMaterial);
		if (Master == nullptr) return false;

		const auto VfIt   = VertexFactories.find(std::string(VertexFactoryName));
		const auto PassIt = PassTemplates.find(std::string(PassName));
		if (VfIt == VertexFactories.end() || PassIt == PassTemplates.end()) return false;

		const std::string PermKey = MakePermKey(VertexFactoryName, PassName);
		std::size_t       JobIdx  = ResolveJobForInstanceLocked(*Inst, *Master, PermKey);
		if (JobIdx == KInvalidJobIndex)
		{
			JobIdx = FindExistingJobForInstanceLocked(*Inst, *Master, VertexFactoryName, PassName);
		}
		const FMaterialShaderJob* Job = ShaderMap.FindJob(JobIdx);
		if (Job == nullptr || Job->State != EMaterialShaderJobState::Ready) return false;

		const FMaterialPassBindingLayout Bindings = PassIt->second->GetBindingLayout(Master->Asset, bBindless);
		FVertexInputLayout               VertexLayout{};
		VfIt->second->GetVertexInputLayout(VertexLayout);
		const std::uint64_t SubKey = HashTargetAndMasterSubKey(
			Master->Asset, TargetDesc, Bindings, VertexLayout, bBindless);
		return ShaderMap.HasGraphicsPipeline(JobIdx, SubKey);
	}

	bool IsComputePipelineReady(
		FMaterialInstanceHandle Instance,
		std::string_view VertexFactoryName,
		std::string_view PassName) const override
	{
		const std::lock_guard  Lock(Mutex);
		const FInstanceRecord* Inst = FindInstanceLocked(Instance);
		if (Inst == nullptr) return false;
		const FMaterialRecord* Master = FindMaterialLocked(Inst->ParentMaterial);
		if (Master == nullptr) return false;

		const auto PassIt = PassTemplates.find(std::string(PassName));
		if (PassIt == PassTemplates.end()) return false;

		const std::string PermKey = MakePermKey(VertexFactoryName, PassName);
		std::size_t       JobIdx  = ResolveJobForInstanceLocked(*Inst, *Master, PermKey);
		if (JobIdx == KInvalidJobIndex)
		{
			JobIdx = FindExistingJobForInstanceLocked(*Inst, *Master, VertexFactoryName, PassName);
		}
		const FMaterialShaderJob* Job = ShaderMap.FindJob(JobIdx);
		if (Job == nullptr || Job->State != EMaterialShaderJobState::Ready) return false;

		const FMaterialPassBindingLayout Bindings = PassIt->second->GetBindingLayout(Master->Asset, bBindless);
		const std::uint64_t              SubKey   = ComputeComputeSubKey(Bindings, bBindless);
		return ShaderMap.HasComputePipeline(JobIdx, SubKey);
	}

	void GetInspectSnapshot(FMaterialServiceInspectSnapshot& OutSnapshot) const override
	{
		OutSnapshot = FMaterialServiceInspectSnapshot{};
		const std::lock_guard Lock(Mutex);
		for (const FMaterialRecord& M : Materials)
		{
			if (M.bAlive) { ++OutSnapshot.LiveMasterCount; }
		}
		for (const FInstanceRecord& I : Instances)
		{
			if (I.bAlive) { ++OutSnapshot.LiveInstanceCount; }
		}
		OutSnapshot.VertexFactoryCount = VertexFactories.size();
		OutSnapshot.ShadingModelCount  = ShadingModels.size();
		OutSnapshot.PassTemplateCount  = PassTemplates.size();
		OutSnapshot.GraphicsPsoCount   = ShaderMap.GetGraphicsPipelineCount();
		OutSnapshot.ComputePsoCount    = ShaderMap.GetComputePipelineCount();
		const auto DdcCounters         = Ddc.GetCounters();
		OutSnapshot.DdcHitCount        = DdcCounters.Hits;
		OutSnapshot.DdcMissCount       = DdcCounters.Misses;

		const auto& Jobs = ShaderMap.Jobs();
		OutSnapshot.Jobs.reserve(Jobs.size());
		for (const FMaterialShaderJob& J : Jobs)
		{
			if (J.State == EMaterialShaderJobState::Ready) { ++OutSnapshot.ReadyJobCount; }
			else if (J.State == EMaterialShaderJobState::Failed) { ++OutSnapshot.FailedJobCount; }
			else { ++OutSnapshot.PendingJobCount; }

			FMaterialShaderJobInspectInfo Info{};
			Info.DebugName         = J.DebugName;
			Info.VertexFactoryName = J.VertexFactoryName;
			Info.PassName          = J.PassName;
			Info.StateCode         = static_cast<std::uint8_t>(J.State);
			Info.Diagnostic        = J.Diagnostic;
			OutSnapshot.Jobs.push_back(std::move(Info));
		}
	}

private:
	// ── Internal helpers (all called under `Mutex`) ────────────────────────────────────────

	[[nodiscard]] TServiceLease<IRHI> AcquireLiveRhi() const noexcept
	{
		if (Services == nullptr) return {};
		auto Lease = Services->Acquire<IRHI>();
		if (Lease && Lease->IsInitialized())
		{
			return Lease;
		}
		return {};
	}

	void ShutdownLocked()
	{
		if (!bInitialized)
		{
			return;
		}
		++SessionGeneration;
		std::vector<FAsyncPsoBuildResult> OrphanedPsos;
		{
			const std::lock_guard CGuard(CompletedMutex);
			CompletedResults.clear();
			OrphanedPsos.swap(CompletedPsoResults);
		}

		auto  TeardownRhi = bGpuReady ? AcquireLiveRhi() : TServiceLease<IRHI>{};
		IRHI* RhiPtr      = TeardownRhi ? &*TeardownRhi : nullptr;
		if (RhiPtr && !RhiPtr->WaitIdle())
		{
			MAHO_LOG_ERROR("Material", "GPU drain failed, deferring remaining resources to device teardown");
			RhiPtr = nullptr;
		}
		if (RhiPtr != nullptr)
		{
			for (const FAsyncPsoBuildResult& P : OrphanedPsos)
			{
				if (P.bCompute)
				{
					if (P.ComputeHandle.IsValid()) RhiPtr->DestroyComputePipeline(P.ComputeHandle);
				}
				else
				{
					if (P.GraphicsHandle.IsValid()) RhiPtr->DestroyPipeline(P.GraphicsHandle);
				}
			}
			ShaderMap.ReleaseAllPipelines(RhiPtr);
			(void)DeferredDestroy.FlushAllAfterWaitIdle(*RhiPtr);
		}
		ParamBuffer.Shutdown(RhiPtr);
		ShaderMap.Reset();
		Ddc.Reset();

		Materials.clear();
		FreeMaterialSlots.clear();
		Instances.clear();
		FreeInstanceSlots.clear();
		VertexFactories.clear();
		ShadingModels.clear();
		PassTemplates.clear();
		RecordedPsoRecipes.clear();
		RecordedPsoIds.clear();
		PrewarmEntries.clear();
		PrewarmProgress = FMaterialPsoPrewarmProgress{};
		PendingAsyncPsoRequests.clear();
		InFlightPsoBuilds.clear();
		AsyncPsoBuildsCount = 0;

		TeardownRhi.Reset();
		bGpuReady         = false;
		bBindless         = false;
		bRecordPsoRecipes = false;
		bEnableAsyncPso   = false;
		bInitialized      = false;
	}

	[[nodiscard]] FMaterialRecord* FindMaterialLocked(FMaterialHandle H) noexcept
	{
		if (!H.IsValid() || H.Index >= Materials.size()) return nullptr;
		FMaterialRecord& R = Materials[H.Index];
		return (R.bAlive && R.Generation == H.Generation) ? &R : nullptr;
	}
	[[nodiscard]] const FMaterialRecord* FindMaterialLocked(FMaterialHandle H) const noexcept
	{
		if (!H.IsValid() || H.Index >= Materials.size()) return nullptr;
		const FMaterialRecord& R = Materials[H.Index];
		return (R.bAlive && R.Generation == H.Generation) ? &R : nullptr;
	}

	[[nodiscard]] FInstanceRecord* FindInstanceLocked(FMaterialInstanceHandle H) noexcept
	{
		if (!H.IsValid() || H.Index >= Instances.size()) return nullptr;
		FInstanceRecord& R = Instances[H.Index];
		return (R.bAlive && R.Generation == H.Generation) ? &R : nullptr;
	}
	[[nodiscard]] const FInstanceRecord* FindInstanceLocked(FMaterialInstanceHandle H) const noexcept
	{
		if (!H.IsValid() || H.Index >= Instances.size()) return nullptr;
		const FInstanceRecord& R = Instances[H.Index];
		return (R.bAlive && R.Generation == H.Generation) ? &R : nullptr;
	}

	template <typename TList, typename TVal>
	static void UpsertOverride(TList& List, std::string_view Name, const TVal& Val)
	{
		for (auto& Item : List)
		{
			if (Item.Name == Name)
			{
				Item.Value = Val;
				return;
			}
		}
		List.push_back({ std::string(Name), Val });
	}

	[[nodiscard]] static std::vector<std::pair<std::string, std::int32_t>> CollectMasterDefaultStaticSwitches(
		const FMaterialAsset& Master)
	{
		std::vector<std::pair<std::string, std::int32_t>> Out;
		for (const FMaterialParamDesc& P : Master.Params)
		{
			if (!P.bDeprecated && P.SpaceType == EMaterialParamSpaceType::StaticSwitch)
			{
				const std::int32_t Val = (P.Type == EMaterialParamType::Int)
					? P.DefaultInt
					: (P.DefaultBool ? 1 : 0);
				Out.emplace_back(P.Name, Val);
			}
		}
		std::sort(Out.begin(), Out.end(),
			[](const auto& A, const auto& B) { return A.first < B.first; });
		return Out;
	}

	void ResolveInstanceOverridesLocked(const FInstanceRecord& Inst, const FMaterialRecord& Master,
		std::unordered_map<std::string, float>& OutScalars,
		std::unordered_map<std::string, FVec4>& OutVectors,
		std::unordered_map<std::string, std::int32_t>& OutInts,
		std::unordered_map<std::string, bool>& OutBools,
		std::unordered_map<std::string, std::uint32_t>& OutTextures,
		std::unordered_map<std::string, FMat4>& OutMatrices) const
	{
		// Build inheritance chain root-first (Master defaults -> root parent instance -> ... -> Inst).
		std::vector<const FInstanceRecord*> Chain;
		const FInstanceRecord*              Cur = &Inst;
		for (std::uint32_t Depth = 0; Cur != nullptr && Depth < KMaterialMaxInstanceDepth; ++Depth)
		{
			Chain.push_back(Cur);
			Cur = Cur->ParentInstance.IsValid() ? FindInstanceLocked(Cur->ParentInstance) : nullptr;
		}

		// Seed from Master defaults.
		for (const FMaterialParamDesc& P : Master.Asset.Params)
		{
			if (P.bDeprecated) continue;
			if (P.SpaceType == EMaterialParamSpaceType::StaticSwitch)
			{
				if (P.Type == EMaterialParamType::Int)
				{
					OutInts[P.Name] = P.DefaultInt;
				}
				else
				{
					OutBools[P.Name] = P.DefaultBool;
				}
				continue;
			}
			if (P.SpaceType != EMaterialParamSpaceType::Uniform) continue;

			switch (P.Type)
			{
			case EMaterialParamType::Float: OutScalars[P.Name] = P.DefaultFloat4.X; break;
			case EMaterialParamType::Float2:
			case EMaterialParamType::Float3:
			case EMaterialParamType::Float4: OutVectors[P.Name] = P.DefaultFloat4; break;
			case EMaterialParamType::Int:   OutInts[P.Name] = P.DefaultInt; break;
			case EMaterialParamType::Bool:  OutBools[P.Name] = P.DefaultBool; break;
			case EMaterialParamType::Mat4:  OutMatrices[P.Name] = P.GetDefaultMatrix(); break;
			case EMaterialParamType::Texture2D:
			case EMaterialParamType::TextureCube:
			case EMaterialParamType::Texture2DArray:
			case EMaterialParamType::VirtualTexture:
			{
				const std::uint32_t Clamped = (P.DefaultTextureSlot < 4u) ? P.DefaultTextureSlot : 0u;
				std::uint32_t       Slot    = Clamped;
				if (bBindless)
				{
					const std::uint32_t B = ParamBuffer.GetDefaultBindlessSlot(Clamped);
					if (B != KInvalidBindlessIndex) Slot = B;
				}
				OutTextures[P.Name] = FMaterialTextureRef::Make(Slot).Packed;
				break;
			}
			default: break;
			}
		}

		// Apply overrides root-to-leaf.
		for (auto It = Chain.rbegin(); It != Chain.rend(); ++It)
		{
			const FMaterialInstanceAsset& D = (*It)->Desc;
			for (const auto& O : D.Scalars)  OutScalars[O.Name]  = O.Value;
			for (const auto& O : D.Vectors)  OutVectors[O.Name]  = O.Value;
			for (const auto& O : D.Ints)     OutInts[O.Name]     = O.Value;
			for (const auto& O : D.Bools)    OutBools[O.Name]    = O.Value;
			for (const auto& O : D.Textures) OutTextures[O.Name] = O.PackedRef;
			for (const auto& O : D.Matrices) OutMatrices[O.Name] = O.ToMat4();
		}
	}

	void SyncInstanceToGpuLocked(FInstanceRecord& Inst, FMaterialRecord& Master)
	{
		std::unordered_map<std::string, float>         Scalars;
		std::unordered_map<std::string, FVec4>         Vectors;
		std::unordered_map<std::string, std::int32_t>  Ints;
		std::unordered_map<std::string, bool>          Bools;
		std::unordered_map<std::string, std::uint32_t> Textures;
		std::unordered_map<std::string, FMat4>         Matrices;
		ResolveInstanceOverridesLocked(Inst, Master, Scalars, Vectors, Ints, Bools, Textures, Matrices);

		// Pack Uniform numeric values into a tightly packed vec4 vector.
		std::vector<FVec4> ParamVec4s(Master.Layout.ParamVec4Count, FVec4{ 0.0f, 0.0f, 0.0f, 0.0f });
		auto SetComp = [&](std::uint32_t LinearIdx, float V)
		{
			const std::uint32_t Row = LinearIdx / 4u;
			const std::uint32_t Col = LinearIdx % 4u;
			if (Row >= ParamVec4s.size()) return;
			switch (Col)
			{
			case 0: ParamVec4s[Row].X = V; break;
			case 1: ParamVec4s[Row].Y = V; break;
			case 2: ParamVec4s[Row].Z = V; break;
			case 3: ParamVec4s[Row].W = V; break;
			}
		};

		std::uint32_t                                     BoolBits = 0;
		std::vector<std::pair<std::string, std::int32_t>> ResolvedSwitches;

		for (const FMaterialParamSlot& Slot : Master.Layout.Slots)
		{
			if (Slot.SpaceType == EMaterialParamSpaceType::StaticSwitch)
			{
				if (Slot.Type == EMaterialParamType::Int)
				{
					const auto It = Ints.find(Slot.Name);
					ResolvedSwitches.emplace_back(Slot.Name, (It != Ints.end()) ? It->second : 0);
				}
				else
				{
					const auto It = Bools.find(Slot.Name);
					ResolvedSwitches.emplace_back(Slot.Name, (It != Bools.end() && It->second) ? 1 : 0);
				}
				continue;
			}
			if (Slot.SpaceType != EMaterialParamSpaceType::Uniform)
			{
				continue;
			}
			if (Slot.IsTexture())
			{
				const auto          It  = Textures.find(Slot.Name);
				FMaterialTextureRef Ref{};
				Ref.Packed = (It != Textures.end()) ? It->second : 0u;
				ParamBuffer.WriteTextureRef(Inst.TextureSliceOffset + Slot.TextureSlotIndex, Ref);
				continue;
			}
			if (Slot.Type == EMaterialParamType::Bool)
			{
				const auto It = Bools.find(Slot.Name);
				if (It != Bools.end() && It->second && Slot.BoolBitIndex < KMaterialMaxBoolParams)
				{
					BoolBits |= (1u << Slot.BoolBitIndex);
				}
				continue;
			}

			const std::uint32_t Base = Slot.Vec4Offset * 4u + Slot.ComponentOffset;
			if (Slot.Type == EMaterialParamType::Float)
			{
				const auto It = Scalars.find(Slot.Name);
				SetComp(Base, (It != Scalars.end()) ? It->second : 0.0f);
			}
			else if (Slot.Type == EMaterialParamType::Int)
			{
				const auto         It   = Ints.find(Slot.Name);
				const std::int32_t IVal = (It != Ints.end()) ? It->second : 0;
				SetComp(Base, std::bit_cast<float>(IVal));
			}
			else if (Slot.Type == EMaterialParamType::Float2
				|| Slot.Type == EMaterialParamType::Float3
				|| Slot.Type == EMaterialParamType::Float4)
			{
				const auto  It = Vectors.find(Slot.Name);
				const FVec4 V  = (It != Vectors.end()) ? It->second : FVec4{ 0.0f, 0.0f, 0.0f, 1.0f };
				SetComp(Base + 0u, V.X);
				SetComp(Base + 1u, V.Y);
				if (Slot.Type != EMaterialParamType::Float2) SetComp(Base + 2u, V.Z);
				if (Slot.Type == EMaterialParamType::Float4) SetComp(Base + 3u, V.W);
			}
			else if (Slot.Type == EMaterialParamType::Mat4)
			{
				const auto  It = Matrices.find(Slot.Name);
				const FMat4 M  = (It != Matrices.end()) ? It->second : FMat4::Identity();
				for (std::uint32_t C = 0; C < 16u; ++C)
				{
					SetComp(Base + C, M.M[C]);
				}
			}
		}

		if (!ParamVec4s.empty())
		{
			ParamBuffer.WriteParams(Inst.ParamSliceOffset, ParamVec4s);
		}

		FMaterialGpuHeader Header{};
		Header.ParamVec4Offset  = Inst.ParamSliceOffset;
		Header.ParamVec4Count   = Inst.ParamSliceCount;
		Header.TextureRefOffset = Inst.TextureSliceOffset;
		Header.TextureRefCount  = Inst.TextureSliceCount;
		Header.CustomDataOffset = Inst.GpuInstanceIndex * KMaterialCustomDataVec4Count;
		Header.BoolBits         = BoolBits;
		Header.Flags            = (Master.Analysis.bIsMasked ? 1u : 0u)
			| (Master.Analysis.bIsTranslucent ? 2u : 0u)
			| (Master.Asset.bTwoSided ? 4u : 0u);
		Header.ShadingBinId     = Master.ShadingBinId;
		Header.AlphaClipValue   = Master.Asset.AlphaClipValue;
		Header.MaterialId       = Inst.ParentMaterial.Index;
		Header.Generation       = Inst.Generation;
		ParamBuffer.WriteHeader(Inst.GpuInstanceIndex, Header);

		const FVec4 Custom[4] = {
			Inst.Desc.CustomData0, Inst.Desc.CustomData1, Inst.Desc.CustomData2, Inst.Desc.CustomData3 };
		ParamBuffer.WriteCustomData(Inst.GpuInstanceIndex, std::span<const FVec4>(Custom, 4u));

		// Check whether StaticSwitch values changed; only StaticSwitch changes enqueue new shader keys.
		std::sort(ResolvedSwitches.begin(), ResolvedSwitches.end(),
			[](const auto& A, const auto& B) { return A.first < B.first; });
		const FMaterialHash128 NewSwHash = ComputeStaticSwitchHash(ResolvedSwitches);
		const FMaterialHash128 DefaultSwHash = ComputeStaticSwitchHash(CollectMasterDefaultStaticSwitches(Master.Asset));

		if (NewSwHash != Inst.StaticSwitchHash)
		{
			Inst.ResolvedStaticSwitches = std::move(ResolvedSwitches);
			Inst.StaticSwitchHash       = NewSwHash;
			Inst.OverrideJobs.clear();
			if (NewSwHash != DefaultSwHash)
			{
				const auto ModIt = ShadingModels.find(Master.Asset.ShadingModel);
				if (ModIt != ShadingModels.end())
				{
					for (const auto& VfPair : VertexFactories)
					{
						for (const auto& PassPair : PassTemplates)
						{
							if (PassPair.second->ShouldCompile(Master.Asset, Master.Analysis, *VfPair.second))
							{
								(void)EnqueueSinglePermutationLocked(Master, *VfPair.second, *ModIt->second,
									*PassPair.second, Inst.ResolvedStaticSwitches, Inst.StaticSwitchHash,
									&Inst.OverrideJobs);
							}
						}
					}
				}
			}
		}
	}

	void PropagateChildrenSyncLocked(FMaterialInstanceHandle ParentHandle)
	{
		for (std::uint32_t I = 0; I < static_cast<std::uint32_t>(Instances.size()); ++I)
		{
			FInstanceRecord& Child = Instances[I];
			if (Child.bAlive && Child.ParentInstance == ParentHandle)
			{
				if (FMaterialRecord* M = FindMaterialLocked(Child.ParentMaterial))
				{
					SyncInstanceToGpuLocked(Child, *M);
					PropagateChildrenSyncLocked(FMaterialInstanceHandle{ I, Child.Generation });
				}
			}
		}
	}

	[[nodiscard]] std::size_t ResolveJobForInstanceLocked(const FInstanceRecord& Inst,
		const FMaterialRecord& Master, const std::string& PermKey) const noexcept
	{
		const auto OvIt = Inst.OverrideJobs.find(PermKey);
		if (OvIt != Inst.OverrideJobs.end())
		{
			return OvIt->second;
		}
		const auto MIt = Master.ActiveJobs.find(PermKey);
		return (MIt != Master.ActiveJobs.end()) ? MIt->second : KInvalidJobIndex;
	}

	[[nodiscard]] std::size_t FindExistingJobForInstanceLocked(const FInstanceRecord& Inst,
		const FMaterialRecord& Master, std::string_view VertexFactoryName,
		std::string_view PassName) const noexcept
	{
		const auto VfIt   = VertexFactories.find(std::string(VertexFactoryName));
		const auto ModIt  = ShadingModels.find(Master.Asset.ShadingModel);
		const auto PassIt = PassTemplates.find(std::string(PassName));
		if (VfIt == VertexFactories.end() || ModIt == ShadingModels.end() || PassIt == PassTemplates.end())
		{
			return KInvalidJobIndex;
		}
		const FMaterialPassBindingLayout Bindings = PassIt->second->GetBindingLayout(Master.Asset, bBindless);
		FMaterialHasher PassHashMix;
		PassHashMix.AppendHash(PassIt->second->GetCodeHash());
		PassHashMix.AppendU32(Bindings.MaterialGlobalsUboSlot);
		PassHashMix.AppendU32(Bindings.MaterialParamSsboSlot);
		PassHashMix.AppendU32(Bindings.MaterialTextureBaseSlot);
		PassHashMix.AppendU32(Bindings.MaterialTextureSlotCount);
		PassHashMix.AppendU32(Bindings.MaterialCubeTextureSlot);
		PassHashMix.AppendU32(Bindings.MaterialArray2DTextureSlot);

		FMaterialShaderKey Key{};
		Key.MaterialIrHash    = Master.IrHash;
		Key.StaticSwitchHash  = Inst.StaticSwitchHash;
		Key.VertexFactoryHash = VfIt->second->GetCodeHash();
		Key.ShadingModelHash  = ModIt->second->GetCodeHash();
		Key.PassTemplateHash  = PassHashMix.Finalize128();
		Key.EnvironmentHash   = EnvHash;
		return ShaderMap.FindJobIndexByIdentity(Key.ComputeIdentity());
	}

	std::size_t EnqueueSinglePermutationLocked(
		const FMaterialRecord& Master,
		const IMaterialVertexFactory& VF,
		const IMaterialShadingModel& Model,
		const IMaterialPassTemplate& Pass,
		const std::vector<std::pair<std::string, std::int32_t>>& StaticSwitches,
		const FMaterialHash128& StaticSwitchHash,
		std::unordered_map<std::string, std::size_t>* OutTargetMap)
	{
		const FMaterialPassBindingLayout Bindings = Pass.GetBindingLayout(Master.Asset, bBindless);
		FMaterialHasher PassHashMix;
		PassHashMix.AppendHash(Pass.GetCodeHash());
		PassHashMix.AppendU32(Bindings.MaterialGlobalsUboSlot);
		PassHashMix.AppendU32(Bindings.MaterialParamSsboSlot);
		PassHashMix.AppendU32(Bindings.MaterialTextureBaseSlot);
		PassHashMix.AppendU32(Bindings.MaterialTextureSlotCount);
		PassHashMix.AppendU32(Bindings.MaterialCubeTextureSlot);
		PassHashMix.AppendU32(Bindings.MaterialArray2DTextureSlot);

		FMaterialShaderKey Key{};
		Key.MaterialIrHash    = Master.IrHash;
		Key.StaticSwitchHash  = StaticSwitchHash;
		Key.VertexFactoryHash = VF.GetCodeHash();
		Key.ShadingModelHash  = Model.GetCodeHash();
		Key.PassTemplateHash  = PassHashMix.Finalize128();
		Key.EnvironmentHash   = EnvHash;

		auto Stages = Pass.GetRequiredStages(Master.Asset, Master.Analysis);
		std::string DebugName = (Master.Asset.Name.empty() ? std::string("Material") : Master.Asset.Name)
			+ "." + std::string(VF.GetName()) + "." + std::string(Pass.GetName());

		const std::size_t JobIdx = ShaderMap.RegisterOrFindJob(
			Key, std::string(VF.GetName()), std::string(Pass.GetName()),
			bBindless, std::move(Stages), StaticSwitches, std::move(DebugName));
		if (OutTargetMap != nullptr)
		{
			(*OutTargetMap)[MakePermKey(VF.GetName(), Pass.GetName())] = JobIdx;
		}
		return JobIdx;
	}

	void EnqueueMaterialPermutationsLocked(FMaterialRecord& Master)
	{
		const auto ModIt = ShadingModels.find(Master.Asset.ShadingModel);
		if (ModIt == ShadingModels.end())
		{
			return;
		}
		const auto             DefaultSwitches = CollectMasterDefaultStaticSwitches(Master.Asset);
		const FMaterialHash128 DefaultSwHash   = ComputeStaticSwitchHash(DefaultSwitches);

		for (const auto& VfPair : VertexFactories)
		{
			for (const auto& PassPair : PassTemplates)
			{
				if (PassPair.second->ShouldCompile(Master.Asset, Master.Analysis, *VfPair.second))
				{
					(void)EnqueueSinglePermutationLocked(Master, *VfPair.second, *ModIt->second,
						*PassPair.second, DefaultSwitches, DefaultSwHash, &Master.ActiveJobs);
				}
			}
		}
	}

	void EnqueueMissingPermutationsLocked()
	{
		if (!bInitialized) return;
		for (FMaterialRecord& M : Materials)
		{
			if (M.bAlive)
			{
				EnqueueMaterialPermutationsLocked(M);
			}
		}
	}

	bool EmitJobSourcesLocked(std::size_t JobIndex,
		std::vector<std::pair<EShaderStageType, std::string>>& OutSources,
		std::vector<FCodeBlockLineAnchor>& OutAnchors,
		FMaterialCompileDiagnostic& OutDiag)
	{
		const FMaterialShaderJob* Job = ShaderMap.FindJob(JobIndex);
		if (Job == nullptr) return false;

		// Locate the owning Master (static-switch values are stored directly on `Job`).
		const FMaterialRecord* OwnerMaster = nullptr;
		for (const FMaterialRecord& M : Materials)
		{
			if (!M.bAlive || M.IrHash != Job->Key.MaterialIrHash) continue;
			OwnerMaster = &M;
			break;
		}
		if (OwnerMaster == nullptr)
		{
			OutDiag.Section = "Template";
			OutDiag.Message = "material unregistered before shader compilation";
			return false;
		}
		const std::vector<std::pair<std::string, std::int32_t>>& Switches = Job->StaticSwitches;

		const auto VfIt   = VertexFactories.find(Job->VertexFactoryName);
		const auto ModIt  = ShadingModels.find(OwnerMaster->Asset.ShadingModel);
		const auto PassIt = PassTemplates.find(Job->PassName);
		if (VfIt == VertexFactories.end() || ModIt == ShadingModels.end() || PassIt == PassTemplates.end())
		{
			OutDiag.Section = "Template";
			OutDiag.Message = "template unregistered before shader compilation";
			return false;
		}

		const FMaterialPassBindingLayout PassBindings = PassIt->second->GetBindingLayout(
			OwnerMaster->Asset, Job->bBindless);
		OutAnchors = BuildCodeBlockAnchors(OwnerMaster->Asset);
		OutSources.clear();
		for (const EShaderStageType Stage : Job->RequiredStages)
		{
			FMaterialEmitContext Ctx{};
			BuildMaterialEmitContext(OwnerMaster->Asset, OwnerMaster->Analysis, OwnerMaster->Layout,
				*VfIt->second, *ModIt->second, PassBindings, Switches, Job->bBindless, Stage, Ctx);

			std::string Source;
			std::string Err;
			if (!PassIt->second->EmitStageGlsl(Stage, Ctx, Source, Err))
			{
				OutDiag.bSuccess = false;
				OutDiag.Section  = "Template";
				OutDiag.Message  = Err.empty() ? "pass template GLSL emission failed" : std::move(Err);
				return false;
			}
			OutSources.emplace_back(Stage, std::move(Source));
		}
		return true;
	}

	void ApplyCompileResultLocked(FAsyncCompileResult& Res)
	{
		FMaterialShaderJob* Job = ShaderMap.FindJob(Res.JobIndex);
		if (Job == nullptr) return;

		if (Res.bSuccess)
		{
			Job->VertexSpirv   = std::move(Res.VertexSpirv);
			Job->FragmentSpirv = std::move(Res.FragmentSpirv);
			Job->ComputeSpirv  = std::move(Res.ComputeSpirv);
			Job->Diagnostic    = std::move(Res.Diagnostic);
			Job->State         = EMaterialShaderJobState::Ready;
			RetireSupersededFallbackJobsLocked(Res.JobIndex);
		}
		else
		{
			Job->Diagnostic = std::move(Res.Diagnostic);
			Job->State      = EMaterialShaderJobState::Failed;
			MAHO_LOG_ERROR("Material", "shader compile failed for '{}' ({}:{}): {}",
				Job->DebugName, Job->Diagnostic.Section, Job->Diagnostic.Line, Job->Diagnostic.Message);
		}
	}

	void RetireSupersededFallbackJobsLocked(std::size_t NewlyReadyJobIndex)
	{
		auto  RhiLeaseLocal = bGpuReady ? AcquireLiveRhi() : TServiceLease<IRHI>{};
		IRHI* RhiPtr        = RhiLeaseLocal ? &*RhiLeaseLocal : nullptr;
		for (FMaterialRecord& M : Materials)
		{
			if (!M.bAlive) continue;
			for (const auto& ActivePair : M.ActiveJobs)
			{
				if (ActivePair.second != NewlyReadyJobIndex) continue;
				const auto PrevIt = M.PreviousReadyJobs.find(ActivePair.first);
				if (PrevIt != M.PreviousReadyJobs.end())
				{
					const std::size_t OldJobIdx = PrevIt->second;
					M.PreviousReadyJobs.erase(PrevIt);
					if (OldJobIdx != NewlyReadyJobIndex)
					{
						ShaderMap.RetireJobPipelines(OldJobIdx, RhiPtr, &DeferredDestroy);
					}
				}
			}
		}
	}

	FRHIPipelineHandle GetOrCreateFallbackGraphicsPipelineLocked(
		IRHI& Rhi,
		const FMaterialRecord& Master,
		const IMaterialVertexFactory& VF,
		const IMaterialShadingModel& Model,
		const IMaterialPassTemplate& Pass,
		const FMaterialPipelineTargetDesc& TargetDesc,
		const FMaterialPassBindingLayout& Bindings,
		const FVertexInputLayout& VertexLayout,
		std::uint64_t SubKey)
	{
		if (FRHIPipelineHandle Cached = ShaderMap.FindFallbackPipeline(SubKey); Cached.IsValid())
		{
			return Cached;
		}
		auto LocalCompiler = (Services != nullptr) ? Services->Acquire<IShaderCompiler>() : TServiceLease<IShaderCompiler>{};
		if (!LocalCompiler)
		{
			return {};
		}

		const auto DefaultSw = CollectMasterDefaultStaticSwitches(Master.Asset);
		std::string VertSrc;
		std::string FragSrc;

		FMaterialEmitContext VertCtx{};
		BuildMaterialEmitContext(Master.Asset, Master.Analysis, Master.Layout,
			VF, Model, Bindings, DefaultSw, bBindless, EShaderStageType::Vertex, VertCtx);
		if (!Pass.EmitFallbackStageGlsl(EShaderStageType::Vertex, VertCtx, VertSrc))
		{
			VertSrc = "#version 460\nvoid main() { gl_Position = vec4(0.0, 0.0, 0.0, 1.0); }\n";
		}

		FMaterialEmitContext FragCtx{};
		BuildMaterialEmitContext(Master.Asset, Master.Analysis, Master.Layout,
			VF, Model, Bindings, DefaultSw, bBindless, EShaderStageType::Fragment, FragCtx);
		const std::uint32_t RtCount = TargetDesc.ColorAttachmentCount > 0 ? TargetDesc.ColorAttachmentCount : 1u;
		if (!Pass.EmitFallbackStageGlsl(EShaderStageType::Fragment, FragCtx, FragSrc))
		{
			FragSrc = "#version 460\n";
			for (std::uint32_t I = 0; I < RtCount; ++I)
			{
				FragSrc += "layout(location = " + std::to_string(I) + ") out vec4 oFallbackColor" + std::to_string(I) + ";\n";
			}
			FragSrc += "void main() {\n"
					   "    ivec2 cell = ivec2(gl_FragCoord.xy) >> 4;\n"
					   "    float checker = float((cell.x ^ cell.y) & 1);\n"
					   "    vec4 col = vec4(mix(vec3(0.35), vec3(0.70), checker), 1.0);\n";
			for (std::uint32_t I = 0; I < RtCount; ++I)
			{
				FragSrc += "    oFallbackColor" + std::to_string(I) + " = col;\n";
			}
			FragSrc += "}\n";
		}

		std::vector<std::uint32_t> VertSpirv;
		std::vector<std::uint32_t> FragSpirv;
		if (!LocalCompiler->CompileGlslStageToSpirv(VertSrc, EShaderStageType::Vertex, "Material.Fallback.vert", VertSpirv))
		{
			return {};
		}
		const bool bNeedsFrag = (TargetDesc.ColorAttachmentCount > 0 || TargetDesc.ColorFormat != ERHIFormat::Unknown);
		if (bNeedsFrag && !LocalCompiler->CompileGlslStageToSpirv(FragSrc, EShaderStageType::Fragment, "Material.Fallback.frag", FragSpirv))
		{
			return {};
		}

		FRHIGraphicsPipelineDesc Desc{};
		Desc.VertexShader               = FRHIShaderBytecode::FromSpirV(VertSpirv);
		Desc.FragmentShader             = FragSpirv.empty() ? FRHIShaderBytecode{} : FRHIShaderBytecode::FromSpirV(FragSpirv);
		Desc.VertexBindings             = VertexLayout.Bindings;
		Desc.VertexAttributes           = VertexLayout.Attributes;
		Desc.ColorFormat                = TargetDesc.ColorFormat;
		Desc.ColorFormats               = TargetDesc.ColorFormats;
		Desc.ColorAttachmentCount       = TargetDesc.ColorAttachmentCount;
		Desc.ColorBlendModes            = TargetDesc.ColorBlendModes;
		Desc.bUsePerAttachmentBlend     = TargetDesc.bUsePerAttachmentBlend;
		Desc.DepthFormat                = TargetDesc.DepthFormat;
		Desc.PushConstantBytes          = TargetDesc.PushConstantBytes != 0 ? TargetDesc.PushConstantBytes : Bindings.PushConstantBytes;
		Desc.UniformBindingCount        = TargetDesc.UniformBindingCount != 0 ? TargetDesc.UniformBindingCount : Bindings.UniformBindingCount;
		Desc.SampledTextureBindingCount = TargetDesc.SampledTextureBindingCount != 0 ? TargetDesc.SampledTextureBindingCount : Bindings.SampledTextureBindingCount;
		Desc.StorageBufferBindingCount  = TargetDesc.StorageBufferBindingCount != 0 ? TargetDesc.StorageBufferBindingCount : Bindings.StorageBufferBindingCount;
		Desc.StorageImageBindingCount   = TargetDesc.StorageImageBindingCount != 0 ? TargetDesc.StorageImageBindingCount : Bindings.StorageImageBindingCount;
		Desc.BlendMode                  = TargetDesc.bOverrideBlend ? TargetDesc.BlendMode : ToRHIBlendMode(Master.Asset.BlendMode);
		Desc.bAlphaBlend                = (Desc.BlendMode != ERHIBlendModeType::Opaque);
		Desc.bDepthTest                 = TargetDesc.bOverrideDepth ? TargetDesc.bDepthTest : Master.Asset.bDepthTest;
		Desc.bDepthWrite                = TargetDesc.bOverrideDepth
			? TargetDesc.bDepthWrite
			: (Master.Asset.bDepthWrite && !Master.Asset.IsTranslucent());
		Desc.DepthCompareOp             = TargetDesc.DepthCompareOp;
		Desc.bStencilTest               = TargetDesc.bStencilTest;
		Desc.StencilFront               = TargetDesc.StencilFront;
		Desc.StencilBack                = TargetDesc.StencilBack;
		Desc.Topology                   = TargetDesc.Topology;
		Desc.PolygonMode                = TargetDesc.PolygonMode;
		Desc.CullMode                   = TargetDesc.bOverrideCull
			? TargetDesc.CullMode
			: (Master.Asset.bTwoSided ? ERHICullMode::None : static_cast<ERHICullMode>(Master.Asset.CullMode));
		Desc.FrontFace                  = TargetDesc.FrontFace;
		Desc.bDepthClamp                = TargetDesc.bDepthClamp;
		Desc.SampleCount                = TargetDesc.SampleCount;
		Desc.bUseBindlessSet1           = bBindless;
		Desc.DebugName                  = "Material.Fallback";

		Pass.CustomizeGraphicsPipelineDesc(Master.Asset, TargetDesc, Desc);

		FRHIPipelineHandle Fallback = Rhi.CreateGraphicsPipeline(Desc);
		if (Fallback.IsValid())
		{
			ShaderMap.StoreFallbackPipeline(SubKey, Fallback);
		}
		return Fallback;
	}

	// ── PSO Descriptor, Recording, Prewarm & Async PSO helpers (called under `Mutex`) ──────

	[[nodiscard]] static FRHIGraphicsPipelineDesc BuildGraphicsPipelineDesc(
		const FMaterialRecord& Master,
		const IMaterialPassTemplate& Pass,
		const FMaterialPipelineTargetDesc& TargetDesc,
		const FMaterialPassBindingLayout& Bindings,
		const FVertexInputLayout& VertexLayout,
		const FMaterialShaderJob& Job,
		bool bUseBindless)
	{
		FRHIGraphicsPipelineDesc Desc{};
		Desc.VertexShader               = FRHIShaderBytecode::FromSpirV(Job.VertexSpirv);
		Desc.FragmentShader             = Job.FragmentSpirv.empty() ? FRHIShaderBytecode{} : FRHIShaderBytecode::FromSpirV(Job.FragmentSpirv);
		Desc.VertexBindings             = VertexLayout.Bindings;
		Desc.VertexAttributes           = VertexLayout.Attributes;
		Desc.ColorFormat                = TargetDesc.ColorFormat;
		Desc.ColorFormats               = TargetDesc.ColorFormats;
		Desc.ColorAttachmentCount       = TargetDesc.ColorAttachmentCount;
		Desc.ColorBlendModes            = TargetDesc.ColorBlendModes;
		Desc.bUsePerAttachmentBlend     = TargetDesc.bUsePerAttachmentBlend;
		Desc.DepthFormat                = TargetDesc.DepthFormat;
		Desc.PushConstantBytes          = TargetDesc.PushConstantBytes != 0 ? TargetDesc.PushConstantBytes : Bindings.PushConstantBytes;
		Desc.UniformBindingCount        = TargetDesc.UniformBindingCount != 0 ? TargetDesc.UniformBindingCount : Bindings.UniformBindingCount;
		Desc.SampledTextureBindingCount = TargetDesc.SampledTextureBindingCount != 0 ? TargetDesc.SampledTextureBindingCount : Bindings.SampledTextureBindingCount;
		Desc.StorageBufferBindingCount  = TargetDesc.StorageBufferBindingCount != 0 ? TargetDesc.StorageBufferBindingCount : Bindings.StorageBufferBindingCount;
		Desc.StorageImageBindingCount   = TargetDesc.StorageImageBindingCount != 0 ? TargetDesc.StorageImageBindingCount : Bindings.StorageImageBindingCount;
		Desc.BlendMode                  = TargetDesc.bOverrideBlend ? TargetDesc.BlendMode : ToRHIBlendMode(Master.Asset.BlendMode);
		Desc.bAlphaBlend                = (Desc.BlendMode != ERHIBlendModeType::Opaque);
		Desc.bDepthTest                 = TargetDesc.bOverrideDepth ? TargetDesc.bDepthTest : Master.Asset.bDepthTest;
		Desc.bDepthWrite                = TargetDesc.bOverrideDepth
			? TargetDesc.bDepthWrite
			: (Master.Asset.bDepthWrite && !Master.Asset.IsTranslucent());
		Desc.DepthCompareOp             = TargetDesc.DepthCompareOp;
		Desc.bStencilTest               = TargetDesc.bStencilTest;
		Desc.StencilFront               = TargetDesc.StencilFront;
		Desc.StencilBack                = TargetDesc.StencilBack;
		Desc.Topology                   = TargetDesc.Topology;
		Desc.PolygonMode                = TargetDesc.PolygonMode;
		Desc.CullMode                   = TargetDesc.bOverrideCull
			? TargetDesc.CullMode
			: (Master.Asset.bTwoSided ? ERHICullMode::None : static_cast<ERHICullMode>(Master.Asset.CullMode));
		Desc.FrontFace                  = TargetDesc.FrontFace;
		Desc.bDepthClamp                = TargetDesc.bDepthClamp;
		Desc.bDepthBias                 = TargetDesc.bDepthBias;
		Desc.DepthBiasConstant          = TargetDesc.DepthBiasConstant;
		Desc.DepthBiasSlope             = TargetDesc.DepthBiasSlope;
		Desc.SampleCount                = TargetDesc.SampleCount;
		Desc.bUseBindlessSet1           = bUseBindless;
		Desc.DebugName                  = Job.DebugName;

		Pass.CustomizeGraphicsPipelineDesc(Master.Asset, TargetDesc, Desc);
		return Desc;
	}

	[[nodiscard]] static FRHIComputePipelineDesc BuildComputePipelineDesc(
		const FMaterialPassBindingLayout& Bindings,
		const FMaterialShaderJob& Job,
		bool bUseBindless) noexcept
	{
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeShader              = FRHIShaderBytecode::FromSpirV(Job.ComputeSpirv);
		Desc.PushConstantBytes          = Bindings.PushConstantBytes;
		Desc.UniformBindingCount        = Bindings.UniformBindingCount;
		Desc.SampledTextureBindingCount = Bindings.SampledTextureBindingCount;
		Desc.StorageBufferBindingCount  = Bindings.StorageBufferBindingCount;
		Desc.StorageImageBindingCount   = Bindings.StorageImageBindingCount;
		Desc.bUseBindlessSet1           = bUseBindless;
		Desc.DebugName                  = Job.DebugName;
		return Desc;
	}

	[[nodiscard]] static FMaterialPsoRecipe MakePsoRecipe(
		const FMaterialRecord& Master,
		const std::vector<std::pair<std::string, std::int32_t>>& Switches,
		std::string_view VertexFactoryName,
		std::string_view PassName,
		bool bCompute,
		const FMaterialPipelineTargetDesc* TargetDesc)
	{
		FMaterialPsoRecipe Recipe{};
		Recipe.MaterialGuid      = Master.Asset.Guid;
		Recipe.MaterialIrHash    = Master.IrHash;
		Recipe.MaterialName      = Master.Asset.Name;
		Recipe.VertexFactoryName = std::string(VertexFactoryName);
		Recipe.PassName          = std::string(PassName);
		Recipe.StaticSwitches.reserve(Switches.size());
		for (const auto& Pair : Switches)
		{
			Recipe.StaticSwitches.push_back(FMaterialIntOverride{ Pair.first, Pair.second });
		}
		Recipe.bCompute = bCompute;
		if (!bCompute && TargetDesc != nullptr)
		{
			Recipe.TargetDesc = FMaterialPsoTargetDesc::FromTargetDesc(*TargetDesc);
		}
		return Recipe;
	}

	void RecordPsoRecipeLocked(
		const FMaterialRecord& Master,
		const std::vector<std::pair<std::string, std::int32_t>>& Switches,
		std::string_view VertexFactoryName,
		std::string_view PassName,
		bool bCompute,
		const FMaterialPipelineTargetDesc* TargetDesc)
	{
		FMaterialPsoRecipe Recipe = MakePsoRecipe(
			Master, Switches, VertexFactoryName, PassName, bCompute, TargetDesc);
		const FMaterialHash128 Id = Recipe.ComputeRecipeId();
		if (RecordedPsoIds.insert(Id).second)
		{
			RecordedPsoRecipes.push_back(std::move(Recipe));
		}
	}

	[[nodiscard]] FMaterialRecord* FindMaterialByRecipeLocked(
		const FMaterialPsoRecipe& Recipe, std::uint32_t& OutSlot) noexcept
	{
		if (Recipe.MaterialGuid.IsValid())
		{
			for (std::uint32_t I = 0; I < static_cast<std::uint32_t>(Materials.size()); ++I)
			{
				if (Materials[I].bAlive && Materials[I].Asset.Guid == Recipe.MaterialGuid)
				{
					OutSlot = I;
					return &Materials[I];
				}
			}
		}
		if (Recipe.MaterialIrHash.IsValid())
		{
			for (std::uint32_t I = 0; I < static_cast<std::uint32_t>(Materials.size()); ++I)
			{
				if (Materials[I].bAlive && Materials[I].IrHash == Recipe.MaterialIrHash)
				{
					OutSlot = I;
					return &Materials[I];
				}
			}
		}
		if (!Recipe.MaterialName.empty())
		{
			for (std::uint32_t I = 0; I < static_cast<std::uint32_t>(Materials.size()); ++I)
			{
				if (Materials[I].bAlive && Materials[I].Asset.Name == Recipe.MaterialName)
				{
					OutSlot = I;
					return &Materials[I];
				}
			}
		}
		return nullptr;
	}

	void EnqueueAsyncGraphicsPsoLocked(
		std::size_t JobIndex,
		std::uint64_t SubKey,
		const FMaterialRecord& Master,
		const IMaterialPassTemplate& Pass,
		const FMaterialPipelineTargetDesc& TargetDesc,
		const FMaterialPassBindingLayout& Bindings,
		const FVertexInputLayout& VertexLayout,
		const FMaterialShaderJob& Job,
		bool bFromPrewarm)
	{
		const FPsoBuildKey BuildKey{ JobIndex, SubKey, false };
		if (InFlightPsoBuilds.contains(BuildKey) || ShaderMap.HasGraphicsPipeline(JobIndex, SubKey))
		{
			return;
		}
		for (const FAsyncPsoBuildRequest& Pending : PendingAsyncPsoRequests)
		{
			if (!Pending.bCompute && Pending.JobIndex == JobIndex && Pending.SubKey == SubKey)
			{
				return;
			}
		}

		FAsyncPsoBuildRequest Req{};
		Req.JobIndex          = JobIndex;
		Req.SubKey            = SubKey;
		Req.SessionGeneration = SessionGeneration;
		Req.bCompute          = false;
		Req.bFromPrewarm      = bFromPrewarm;
		Req.VertexSpirv       = Job.VertexSpirv;
		Req.FragmentSpirv     = Job.FragmentSpirv;
		Req.VertexBindings    = VertexLayout.Bindings;
		Req.VertexAttributes  = VertexLayout.Attributes;
		Req.DebugName         = Job.DebugName;
		Req.GraphicsDesc      = BuildGraphicsPipelineDesc(
			Master, Pass, TargetDesc, Bindings, VertexLayout, Job, bBindless);
		PendingAsyncPsoRequests.push_back(std::move(Req));
	}

	void EnqueueAsyncComputePsoLocked(
		std::size_t JobIndex,
		std::uint64_t SubKey,
		const FMaterialPassBindingLayout& Bindings,
		const FMaterialShaderJob& Job,
		bool bFromPrewarm)
	{
		const FPsoBuildKey BuildKey{ JobIndex, SubKey, true };
		if (InFlightPsoBuilds.contains(BuildKey) || ShaderMap.HasComputePipeline(JobIndex, SubKey))
		{
			return;
		}
		for (const FAsyncPsoBuildRequest& Pending : PendingAsyncPsoRequests)
		{
			if (Pending.bCompute && Pending.JobIndex == JobIndex && Pending.SubKey == SubKey)
			{
				return;
			}
		}

		FAsyncPsoBuildRequest Req{};
		Req.JobIndex          = JobIndex;
		Req.SubKey            = SubKey;
		Req.SessionGeneration = SessionGeneration;
		Req.bCompute          = true;
		Req.bFromPrewarm      = bFromPrewarm;
		Req.ComputeSpirv      = Job.ComputeSpirv;
		Req.DebugName         = Job.DebugName;
		Req.ComputeDesc       = BuildComputePipelineDesc(Bindings, Job, bBindless);
		PendingAsyncPsoRequests.push_back(std::move(Req));
	}

	void CollectPsoBuildLaunchesLocked(IRHI* RhiPtr, std::vector<FAsyncPsoBuildRequest>& OutLaunches)
	{
		const std::uint32_t PsoBudget = (Config.MaxPsoCreatesPerPump == 0u)
			? std::numeric_limits<std::uint32_t>::max()
			: Config.MaxPsoCreatesPerPump;
		std::uint32_t Dispatched = 0;

		// 1. Drain any runtime async PSO build requests queued by `GetOrFallback*Pipeline`.
		while (!PendingAsyncPsoRequests.empty() && Dispatched < PsoBudget)
		{
			FAsyncPsoBuildRequest Req = std::move(PendingAsyncPsoRequests.front());
			PendingAsyncPsoRequests.erase(PendingAsyncPsoRequests.begin());
			if (RhiPtr == nullptr)
			{
				continue;
			}
			const FPsoBuildKey BuildKey{ Req.JobIndex, Req.SubKey, Req.bCompute };
			if (InFlightPsoBuilds.contains(BuildKey))
			{
				continue;
			}
			if (Req.bCompute ? ShaderMap.HasComputePipeline(Req.JobIndex, Req.SubKey)
				             : ShaderMap.HasGraphicsPipeline(Req.JobIndex, Req.SubKey))
			{
				continue;
			}
			InFlightPsoBuilds.insert(BuildKey);
			OutLaunches.push_back(std::move(Req));
			++Dispatched;
		}

		// 2. Advance staged Prewarm entries once their shader jobs reach Ready or Failed.
		for (FPrewarmEntry& Entry : PrewarmEntries)
		{
			if (Entry.State != EPrewarmEntryState::WaitingForShader)
			{
				continue;
			}

			const FMaterialShaderJob* Job = ShaderMap.FindJob(Entry.JobIndex);
			if (Job == nullptr || Job->State == EMaterialShaderJobState::Failed)
			{
				Entry.State = EPrewarmEntryState::Done;
				++PrewarmProgress.Failed;
				++PrewarmProgress.Completed;
				continue;
			}
			if (Job->State != EMaterialShaderJobState::Ready)
			{
				continue;
			}

			// In pure-CPU mode (no GPU), warming SPIR-V DDC completes this recipe.
			if (RhiPtr == nullptr)
			{
				Entry.State = EPrewarmEntryState::Done;
				++PrewarmProgress.Built;
				++PrewarmProgress.Completed;
				continue;
			}

			// Already built by another entry or draw call?
			if (Entry.bCompute ? ShaderMap.HasComputePipeline(Entry.JobIndex, Entry.SubKey)
				               : ShaderMap.HasGraphicsPipeline(Entry.JobIndex, Entry.SubKey))
			{
				Entry.State = EPrewarmEntryState::Done;
				++PrewarmProgress.CacheHits;
				++PrewarmProgress.Completed;
				continue;
			}

			const FPsoBuildKey BuildKey{ Entry.JobIndex, Entry.SubKey, Entry.bCompute };
			if (InFlightPsoBuilds.contains(BuildKey))
			{
				Entry.State = EPrewarmEntryState::WaitingForPso;
				continue;
			}

			if (Dispatched >= PsoBudget)
			{
				break;
			}

			const FMaterialRecord* Master = FindMaterialLocked(
				FMaterialHandle{ Entry.MaterialSlot, Entry.MaterialGen });
			const auto VfIt   = VertexFactories.find(Entry.VertexFactoryName);
			const auto PassIt = PassTemplates.find(Entry.PassName);
			if (Master == nullptr || VfIt == VertexFactories.end() || PassIt == PassTemplates.end())
			{
				Entry.State = EPrewarmEntryState::Done;
				++PrewarmProgress.Skipped;
				++PrewarmProgress.Completed;
				continue;
			}

			const FMaterialPassBindingLayout Bindings =
				PassIt->second->GetBindingLayout(Master->Asset, bBindless);

			FAsyncPsoBuildRequest Req{};
			Req.JobIndex          = Entry.JobIndex;
			Req.SubKey            = Entry.SubKey;
			Req.SessionGeneration = SessionGeneration;
			Req.bCompute          = Entry.bCompute;
			Req.bFromPrewarm      = true;
			Req.DebugName         = Job->DebugName;

			if (Entry.bCompute)
			{
				if (Job->ComputeSpirv.empty())
				{
					Entry.State = EPrewarmEntryState::Done;
					++PrewarmProgress.Failed;
					++PrewarmProgress.Completed;
					continue;
				}
				Req.ComputeSpirv = Job->ComputeSpirv;
				Req.ComputeDesc  = BuildComputePipelineDesc(Bindings, *Job, bBindless);
			}
			else
			{
				if (Job->VertexSpirv.empty())
				{
					Entry.State = EPrewarmEntryState::Done;
					++PrewarmProgress.Failed;
					++PrewarmProgress.Completed;
					continue;
				}
				FVertexInputLayout VertexLayout{};
				VfIt->second->GetVertexInputLayout(VertexLayout);
				Req.VertexSpirv      = Job->VertexSpirv;
				Req.FragmentSpirv    = Job->FragmentSpirv;
				Req.VertexBindings   = VertexLayout.Bindings;
				Req.VertexAttributes = VertexLayout.Attributes;
				Req.GraphicsDesc     = BuildGraphicsPipelineDesc(
					*Master, *PassIt->second, Entry.TargetDesc, Bindings, VertexLayout, *Job, bBindless);
			}

			Entry.State = EPrewarmEntryState::WaitingForPso;
			InFlightPsoBuilds.insert(BuildKey);
			OutLaunches.push_back(std::move(Req));
			++Dispatched;
		}

		PrewarmProgress.bActive = (PrewarmProgress.Completed < PrewarmProgress.Total);
	}

	void ApplyPsoBuildResultLocked(FAsyncPsoBuildResult& Res, IRHI* RhiPtr)
	{
		const FPsoBuildKey BuildKey{ Res.JobIndex, Res.SubKey, Res.bCompute };
		InFlightPsoBuilds.erase(BuildKey);

		const bool bValid = Res.bCompute ? Res.ComputeHandle.IsValid() : Res.GraphicsHandle.IsValid();

		// Stale session or duplicate build: retire cleanly via DeferredDestroy so nothing leaks.
		if (Res.SessionGeneration != SessionGeneration)
		{
			if (bValid && RhiPtr != nullptr)
			{
				const std::uint64_t Epoch = RhiPtr->GetCurrentFrameEpoch();
				if (Res.bCompute) DeferredDestroy.EnqueueComputePipeline(Res.ComputeHandle, Epoch, *RhiPtr);
				else              DeferredDestroy.EnqueuePipeline(Res.GraphicsHandle, Epoch, *RhiPtr);
			}
			return;
		}

		bool bStored = false;
		if (bValid)
		{
			const bool bAlreadyCached = Res.bCompute
				? ShaderMap.HasComputePipeline(Res.JobIndex, Res.SubKey)
				: ShaderMap.HasGraphicsPipeline(Res.JobIndex, Res.SubKey);
			if (bAlreadyCached)
			{
				if (RhiPtr != nullptr)
				{
					const std::uint64_t Epoch = RhiPtr->GetCurrentFrameEpoch();
					if (Res.bCompute) DeferredDestroy.EnqueueComputePipeline(Res.ComputeHandle, Epoch, *RhiPtr);
					else              DeferredDestroy.EnqueuePipeline(Res.GraphicsHandle, Epoch, *RhiPtr);
				}
				bStored = true;
			}
			else
			{
				if (Res.bCompute) ShaderMap.StoreComputePipeline(Res.JobIndex, Res.SubKey, Res.ComputeHandle);
				else              ShaderMap.StoreGraphicsPipeline(Res.JobIndex, Res.SubKey, Res.GraphicsHandle);
				++AsyncPsoBuildsCount;
				bStored = true;
			}
		}

		// Settle any Prewarm entries waiting on this `(JobIndex, SubKey, bCompute)`.
		for (FPrewarmEntry& Entry : PrewarmEntries)
		{
			if (Entry.State == EPrewarmEntryState::WaitingForPso
				&& Entry.JobIndex == Res.JobIndex
				&& Entry.SubKey == Res.SubKey
				&& Entry.bCompute == Res.bCompute)
			{
				Entry.State = EPrewarmEntryState::Done;
				if (bStored) ++PrewarmProgress.Built;
				else         ++PrewarmProgress.Failed;
				++PrewarmProgress.Completed;
			}
		}
		PrewarmProgress.bActive = (PrewarmProgress.Completed < PrewarmProgress.Total);
	}

	// ── State ──────────────────────────────────────────────────────────────────────────────

	FServiceRegistry*             Services = nullptr;
	std::atomic<bool>             bStopping{ false };
	mutable std::mutex            Mutex;
	bool                          bInitialized      = false;
	bool                          bGpuReady         = false;
	bool                          bBindless         = false;
	bool                          bRecordPsoRecipes = false;
	bool                          bEnableAsyncPso      = false;
	std::uint32_t                 ShaderCapabilityMask = 0;
	std::uint64_t                 SessionGeneration = 0;
	std::uint32_t                 NextShadingBinId  = 1;
	std::uint32_t                 AsyncPsoBuildsCount = 0;
	FMaterialHash128              EnvHash{};
	FMaterialServiceConfig        Config{};

	FThreadedServer CompileServer{ "MaterialCompile" };
	bool            bCompileServerStarted = false;

	mutable std::mutex                CompletedMutex;
	std::vector<FAsyncCompileResult>  CompletedResults;
	std::vector<FAsyncPsoBuildResult> CompletedPsoResults;

	FMaterialCodec             Codec;
	FMaterialParamBuffer       ParamBuffer;
	FMaterialDdc               Ddc;
	FMaterialShaderMapRegistry ShaderMap;
	FRHIDeferredDestroyQueue   DeferredDestroy;
	FBuiltInUnlitShadingModel  BuiltInUnlit;

	std::unordered_map<std::string, const IMaterialVertexFactory*> VertexFactories;
	std::unordered_map<std::string, const IMaterialShadingModel*>  ShadingModels;
	std::unordered_map<std::string, const IMaterialPassTemplate*>  PassTemplates;

	std::vector<FMaterialRecord> Materials;
	std::vector<std::uint32_t>   FreeMaterialSlots;
	std::vector<FInstanceRecord> Instances;
	std::vector<std::uint32_t>   FreeInstanceSlots;

	// PSO baking / prewarm / async PSO creation state
	std::vector<FMaterialPsoRecipe>                             RecordedPsoRecipes;
	std::unordered_set<FMaterialHash128, FMaterialHash128Hasher> RecordedPsoIds;
	std::vector<FPrewarmEntry>                                  PrewarmEntries;
	FMaterialPsoPrewarmProgress                                 PrewarmProgress{};
	std::vector<FAsyncPsoBuildRequest>                          PendingAsyncPsoRequests;
	std::unordered_set<FPsoBuildKey, FPsoBuildKeyHasher>        InFlightPsoBuilds;
};

} // namespace

} // namespace Maho::MaterialDetail

// Material declares only Log as a hard runtime dependency; RHI, ShaderCompiler, VFS, Reflect, Archive
// are optional and acquired at runtime via TServiceLease so CPU-only cooks / tests need zero GPU plugins.
static constexpr const char* KMaterialDependencies[] = { "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::MaterialDetail::FMaterialModule, "Material", KMaterialDependencies)
