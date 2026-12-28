// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief `MahoMaterial` plugin entry & `IMaterialService` default implementation.
///
/// Template access and version changes are serialized. Runtime/Async owns the source compiler
/// and PSO server. Each receives only owned inputs and publishes to a preallocated result node.
/// A hot reload pins the previous exact PSO per instance and target until its replacement is
/// requested. Last-owner releases are deferred through the device's frame epoch.

#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Material/IMaterial.h>
#include <RHI/IRHI.h>
#include <RHI/RHIDeferredDestroy.h>
#include <Reflect/IReflect.h>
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
#include <deque>
#include <list>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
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

// Called only after pass customization so the cache matches the final RHI state.
[[nodiscard]] std::uint64_t GraphicsSubKey(const FRHIGraphicsPipelineDesc& Desc) noexcept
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
	};

	const FRHIRenderTargetLayout& Targets = Desc.Targets;
	Mix(Targets.ColorAttachmentCount);
	for (std::uint32_t I = 0; I < Targets.ColorAttachmentCount; ++I)
	{
		Mix(static_cast<std::uint64_t>(Targets.ColorFormats[I]));
		Mix(static_cast<std::uint64_t>(Desc.ColorBlendModes[I]));
	}
	Mix(static_cast<std::uint64_t>(Targets.DepthFormat));
	Mix(static_cast<std::uint64_t>(Targets.SampleCount));
	Mix(Desc.bDepthTest);
	Mix(Desc.bDepthWrite);
	Mix(static_cast<std::uint64_t>(Desc.DepthCompareOp));
	Mix(Desc.bStencilTest ? 1u : 0u);
	if (Desc.bStencilTest)
	{
		MixStencil(Desc.StencilFront);
		MixStencil(Desc.StencilBack);
	}
	Mix(static_cast<std::uint64_t>(Desc.CullMode));
	Mix(static_cast<std::uint64_t>(Desc.FrontFace));
	Mix(static_cast<std::uint64_t>(Desc.Topology));
	Mix(static_cast<std::uint64_t>(Desc.PolygonMode));
	Mix(Desc.bDepthClamp ? 1u : 0u);
	Mix(Desc.bDepthBias ? 1u : 0u);
	MixFloat(Desc.DepthBiasConstant);
	MixFloat(Desc.DepthBiasSlope);

	Mix(Desc.Layout.PushConstantBytes);
	Mix(Desc.Layout.UniformBindingCount);
	Mix(Desc.Layout.SampledTextureBindingCount);
	Mix(Desc.Layout.StorageBufferBindingCount);
	Mix(Desc.Layout.StorageImageBindingCount);
	Mix(Desc.Layout.bUseBindless);
	Mix(Desc.VertexBindings.size());
	for (const FRHIVertexBinding& B : Desc.VertexBindings)
	{
		Mix(B.Binding);
		Mix(B.Stride);
		Mix(B.bPerInstance ? 1u : 0u);
	}
	Mix(Desc.VertexAttributes.size());
	for (const FRHIVertexAttribute& A : Desc.VertexAttributes)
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
	std::atomic<bool> bComplete{ false };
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
	std::atomic<bool> bComplete{ false };
	std::size_t               JobIndex          = KInvalidJobIndex;
	std::uint64_t             SubKey            = 0;
	std::uint64_t             SessionGeneration = 0;
	bool                      bCompute          = false;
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

[[nodiscard]] std::uint64_t ComputeSubKey(const FShaderLayout& Layout) noexcept
{
	return (static_cast<std::uint64_t>(Layout.PushConstantBytes) << 32u)
		| (static_cast<std::uint64_t>(Layout.UniformBindingCount) << 24u)
		| (static_cast<std::uint64_t>(Layout.SampledTextureBindingCount) << 16u)
		| (static_cast<std::uint64_t>(Layout.StorageBufferBindingCount) << 8u)
		| (static_cast<std::uint64_t>(Layout.StorageImageBindingCount))
		| (Layout.bUseBindless ? (1ull << 63u) : 0ull);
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
	FMaterialHash128 DefaultSwitchHash{};
	std::unordered_set<std::size_t> PrewarmedJobs;
	std::unordered_set<std::uint32_t> InstanceSlots;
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
	// Keep the last *returned* exact pipeline per (VF, pass, target), across multiple reloads.
	std::vector<FPsoBuildKey> LastGood;
	std::unordered_set<std::uint32_t> Children;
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

		auto Reflect = GetReflectRegistry(*Services);
		Modules = &InContext.Modules;
		ModuleThread = std::this_thread::get_id();
		bReflectDiscovered = static_cast<bool>(Reflect);
		try
		{
			if (Reflect && !Modules->IsInstalled("Reflect")) HostReflect = std::move(Reflect);
			auto& Original = HostReflect ? HostReflect : Reflect;
			if ((!Original || Codec.RegisterReflectionTypes(*Original))
				&& Services->Register<IMaterialService>(this))
				return true;
		}
		catch (...) {} // Service publication can throw after the last descriptor.

		// Failed instances receive no Shutdown. Revoke synchronously while the
		// original registry is leased, before entering the nonblocking stop path.
		auto& Original = HostReflect ? HostReflect : Reflect;
		bReflectionRollbackFailed = Original && !Codec.UnregisterReflectionTypes(*Original);
		return false;
	}

	void RequestStop(FModuleContext&) noexcept override
	{
		// Never wait for template callbacks, RHI work or an in-flight compiler here.
		bStopping.store(true, std::memory_order_release);
	}

	EModuleStopStatus PollStop(FModuleContext&) noexcept override
	{
		if (bReflectionRollbackFailed) return EModuleStopStatus::Failed;

		// Pump and all template calls are serialized by Mutex. Once the gate is
		// closed no new worker can be posted, including from an existing lease.
		const std::unique_lock Lock(Mutex, std::try_to_lock);
		if (!Lock || !CompileServer.IsIdle() || !PsoServer.IsIdle())
			return EModuleStopStatus::Pending;

		// Only value results remain. The manager fences existing leases before
		// invoking Shutdown, where synchronous GPU cleanup is safe.
		return EModuleStopStatus::Ready;
	}

	void Shutdown(FModuleContext& InContext) noexcept override
	{
		bStopping.store(true, std::memory_order_release);
		try
		{
			const std::lock_guard Lock(Mutex);
			ShutdownLocked();
		}
		catch (...)
		{
			if (CompileServer.IsRunning() || PsoServer.IsRunning())
				ReportFatal("Cannot unload Material with a live server thread");
			// Server closures have drained and both threads have joined. CPU
			// containers are instance-owned and will be destroyed by Core. Leave
			// remaining GPU handles to device teardown and still revoke callbacks.
			ReportError("Material synchronous resource cleanup failed");
		}
		// Old Material leases can still be serializing during PollStop. Only
		// here have they drained, and it is safe to take Reflect's write lock.
		bool bRevoked = false;
		try
		{
			auto Reflect = HostReflect ? std::move(HostReflect)
				: GetReflectRegistry(InContext.Services);
			// An optional Reflect installed later can already have been torn
			// down, in which case its registry and all entries are gone.
			if (Reflect)
			{
				bRevoked = Codec.UnregisterReflectionTypes(*Reflect);
				if (!bRevoked) // Retry transient failures, only for unresolved entries.
					bRevoked = Codec.UnregisterReflectionTypes(*Reflect);
			}
			else bRevoked = !InContext.Modules.IsInstalled("Reflect");
		}
		catch (...) {}
		if (!bRevoked)
		{
			if (Codec.HasRegisteredArrayOps())
				ReportFatal("Cannot unload Material while Reflect may retain its array accessors");
			ReportError("Could not remove Material reflection metadata");
		}
		// Core clears our service registration immediately after Shutdown.
		Services = nullptr;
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

		// Resolve a late optional provider only on the module driver. Never pin
		// an optional plugin during reverse teardown. A host-owned registry may
		// revoke its public service key early, so keep that original lease.
		if (auto Reflect = GetReflectRegistry(*Services))
		{
			if (!bReflectDiscovered)
			{
				if (std::this_thread::get_id() != ModuleThread) return false;
				if (!Modules->IsInstalled("Reflect")) HostReflect = std::move(Reflect);
				bReflectDiscovered = true;
			}
			if (HostReflect && Reflect && &*HostReflect != &*Reflect) return false;
			if (!Codec.RegisterReflectionTypes(HostReflect ? *HostReflect : *Reflect)) return false;
		}

		Config = InConfig;
		++SessionGeneration;

		// Acquire optional RHI on demand for init only (never retain a persistent lease on an undeclared
		// optional dependency, so reverse-order module teardown can never deadlock).
		auto  InitRhi = AcquireLiveRhi();
		IRHI* RhiPtr  = InitRhi ? &*InitRhi : nullptr;
		if (RhiPtr && RhiPtr->GetCapabilities().ShaderFormat != ERHIShaderFormat::SpirV)
		{
			LogError("The GLSL material compiler requires an RHI accepting SPIR-V");
			return false;
		}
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
		auto Compiler = Services->Acquire<IShaderCompiler>();
		CompilerIdentity = Compiler ? std::string(Compiler->GetCacheIdentity()) : std::string{};
		EnvHash = ComputeEnvironmentHash(ShaderCapabilityMask, CompilerIdentity);

		const std::size_t Frames = bGpuReady ? RhiPtr->GetFramesInFlight() : 1u;

		auto Rollback = [&]
		{
			// Nothing has been published to a caller or scheduled to run yet.
			PsoServer.Shutdown();
			CompileServer.Shutdown();
			ParamBuffer.Shutdown(RhiPtr);
			Ddc.Reset();
			DeferredDestroy.reset();
			ShadingModels.clear();
			bGpuReady = bBindless = false;
			bRecordPsoRecipes = bEnableAsyncPso = false;
			return false;
		};
		try
		{
			// Explicit async requests must never silently turn into work on the driver.
			if ((Config.bEnableAsyncCompile && !StartServer(CompileServer))
				|| (Config.bEnableAsyncPsoCreate && !StartServer(PsoServer))) return Rollback();
			if (!ParamBuffer.Initialize(RhiPtr, Frames,
					Config.InitialMaxInstances, Config.InitialMaxParamVec4,
					Config.InitialMaxTextureRefs, bGpuReady)) return Rollback();

			DeferredDestroy.emplace(static_cast<std::uint64_t>(Frames) + 1ull);
			Ddc.Initialize(Services, Config.DdcVirtualDirectory);

			bRecordPsoRecipes   = Config.bRecordPsoRecipes;
			bEnableAsyncPso     = Config.bEnableAsyncPsoCreate;
			AsyncPsoBuildsCount = 0;

			if (Config.bRegisterDefaultPresets)
			{
				ShadingModels[std::string(BuiltInUnlit.GetName())] = &BuiltInUnlit;
			}
		}
		catch (...)
		{
			return Rollback();
		}
		if (bStopping) return Rollback();

		bInitialized = true;
		return true;
	}

	void Shutdown() override
	{
		const std::lock_guard Lock(Mutex);
		if (bStopping) return;
		ShutdownLocked();
	}

	bool IsInitialized() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		return !bStopping && bInitialized;
	}

	bool IsGpuReady() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		if (bStopping || !bInitialized || !bGpuReady) return false;
		return static_cast<bool>(AcquireLiveRhi());
	}

	// ── IMaterialService: 2. Three-axis template registration ──────────────────────────────

	bool RegisterVertexFactory(const IMaterialVertexFactory* Factory) override
	{
		const std::lock_guard Lock(Mutex);
		return RegisterTemplateLocked(VertexFactories, Factory);
	}

	bool UnregisterVertexFactory(std::string_view Name) override
	{
		const std::lock_guard Lock(Mutex);
		return UnregisterTemplateLocked(VertexFactories, Name);
	}

	const IMaterialVertexFactory* FindVertexFactory(std::string_view Name) const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		if (bStopping) return nullptr;
		for (const auto& [RegisteredName, Value] : VertexFactories)
			if (RegisteredName == Name) return Value;
		return nullptr;
	}

	bool RegisterShadingModel(const IMaterialShadingModel* Model) override
	{
		const std::lock_guard Lock(Mutex);
		return RegisterTemplateLocked(ShadingModels, Model);
	}

	bool UnregisterShadingModel(std::string_view Name) override
	{
		const std::lock_guard Lock(Mutex);
		return UnregisterTemplateLocked(ShadingModels, Name);
	}

	const IMaterialShadingModel* FindShadingModel(std::string_view Name) const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		if (bStopping) return nullptr;
		for (const auto& [RegisteredName, Value] : ShadingModels)
			if (RegisteredName == Name) return Value;
		return nullptr;
	}

	bool RegisterPassTemplate(const IMaterialPassTemplate* PassTemplate) override
	{
		const std::lock_guard Lock(Mutex);
		return RegisterTemplateLocked(PassTemplates, PassTemplate);
	}

	bool UnregisterPassTemplate(std::string_view Name) override
	{
		const std::lock_guard Lock(Mutex);
		return UnregisterTemplateLocked(PassTemplates, Name);
	}

	const IMaterialPassTemplate* FindPassTemplate(std::string_view Name) const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		if (bStopping) return nullptr;
		for (const auto& [RegisteredName, Value] : PassTemplates)
			if (RegisteredName == Name) return Value;
		return nullptr;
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
				*OutDiag = std::move(Analyzed.Diagnostic);
			}
			return {};
		}

		const std::lock_guard Lock(Mutex);
		if (!bInitialized || bStopping.load(std::memory_order_acquire))
		{
			return {};
		}

		// Keep a recycled slot on the free list until commit. No rollback needs
		// to allocate a free-list entry or reconstruct an empty record.
		const bool bAppend = FreeMaterialSlots.empty();
		const auto SlotIdx = bAppend ? static_cast<std::uint32_t>(Materials.size()) : FreeMaterialSlots.back();
		auto& Rec = bAppend ? Materials.emplace_back() : Materials[SlotIdx];
		try
		{
			Rec.Asset = Master;
			Rec.Analysis = Analyzed.Analysis;
			Rec.Layout = std::move(Analyzed.Layout);
			Rec.IrHash = ComputeMaterialIrHash(Rec.Asset, Rec.Analysis, Rec.Layout);
			Rec.DefaultSwitchHash = ComputeStaticSwitchHash(CollectMasterDefaultStaticSwitches(Master));
			EnqueueMaterialPermutationsLocked(Rec);
		}
		catch (...)
		{
			ReleaseBindingsLocked(Rec.ActiveJobs);
			if (bAppend) Materials.pop_back();
			throw;
		}

		if (!bAppend) FreeMaterialSlots.pop_back();
		Rec.Generation = AllocateGenerationLocked();
		Rec.ShadingBinId = NextShadingBinId++;
		Rec.bAlive = true;
		if (OutDiag) *OutDiag = std::move(Analyzed.Diagnostic);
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
				*OutDiag = std::move(Analyzed.Diagnostic);
			}
			return false;
		}

		const std::lock_guard Lock(Mutex);
		FMaterialRecord*      Rec = FindMaterialLocked(Handle);
		if (Rec == nullptr)
		{
			return false;
		}

		FMaterialRecord Next;
		Next.Asset = Master;
		Next.Analysis = Analyzed.Analysis;
		Next.Layout = std::move(Analyzed.Layout);
		Next.IrHash = ComputeMaterialIrHash(Next.Asset, Next.Analysis, Next.Layout);
		Next.DefaultSwitchHash = ComputeStaticSwitchHash(CollectMasterDefaultStaticSwitches(Master));
		Next.ShadingBinId = Rec->ShadingBinId;

		const bool SameLayout = Rec->Layout.LayoutHash == Next.Layout.LayoutHash;
		const bool WriteValues = !SameLayout || !SamePackedDefaults(*Rec, Next);
		auto Rhi = bGpuReady ? AcquireLiveRhi() : TServiceLease<IRHI>{};
		if (bGpuReady && !Rhi) return false;
		IRHI* Device = Rhi ? &*Rhi : nullptr;

		// Stage the complete replacement. A code-only edit normally needs only
		// the new master jobs, not thousands of identical CPU parameter tables.
		std::deque<FPackedInstance> Pending;
		struct FSlices { std::uint32_t Params, Textures; };
		std::vector<FSlices> Replacements;
		auto Rollback = [&]
		{
			for (auto& Item : Pending) DiscardBindingsLocked(Item);
			ReleaseBindingsLocked(Next.ActiveJobs);
			for (const auto& Slice : Replacements)
			{
				if (Slice.Params != KMaterialInvalidSlot)
					ParamBuffer.ReleaseParamSlice(Slice.Params, Next.Layout.ParamVec4Count);
				if (Slice.Textures != KMaterialInvalidSlot)
					ParamBuffer.ReleaseTextureSlice(Slice.Textures, Next.Layout.TextureParamCount);
			}
		};
		try
		{
			EnqueueMaterialPermutationsLocked(Next, false);
			if (!SameLayout) Replacements.reserve(Rec->InstanceSlots.size());
			for (const auto Index : Rec->InstanceSlots)
			{
				auto& Inst = Instances[Index];
				if (!WriteValues && Inst.StaticSwitchHash == Next.DefaultSwitchHash && Inst.OverrideJobs.empty())
					continue;
				auto& Item = Pending.emplace_back();
				if (WriteValues)
					PackInstanceLocked(Item, Inst, Next);
				else
				{
					Item.Instance = &Inst;
					Item.Switches = Inst.ResolvedStaticSwitches;
					Item.Hash = Inst.StaticSwitchHash;
				}
				PrepareBindingsLocked(Item, Next);
				if (SameLayout) continue;
				auto& Slice = Replacements.emplace_back(FSlices{KMaterialInvalidSlot, KMaterialInvalidSlot});
				Slice.Params = ParamBuffer.AllocateParamSlice(Next.Layout.ParamVec4Count, Device, &*DeferredDestroy);
				if (Slice.Params != KMaterialInvalidSlot)
					Slice.Textures = ParamBuffer.AllocateTextureSlice(Next.Layout.TextureParamCount, Device, &*DeferredDestroy);
				if (Slice.Textures == KMaterialInvalidSlot)
				{
					Rollback();
					return false;
				}
				Item.Header.ParamVec4Offset = Slice.Params;
				Item.Header.ParamVec4Count = Next.Layout.ParamVec4Count;
				Item.Header.TextureRefOffset = Slice.Textures;
				Item.Header.TextureRefCount = Next.Layout.TextureParamCount;
			}
			ShaderMap.ReserveRetirements(*DeferredDestroy);
		}
		catch (...)
		{
			Rollback();
			throw;
		}

		CancelPrewarmLocked(Handle);
		Rec->Asset = std::move(Next.Asset);
		Rec->Analysis = Next.Analysis;
		Rec->Layout = std::move(Next.Layout);
		Rec->IrHash = Next.IrHash;
		Rec->DefaultSwitchHash = Next.DefaultSwitchHash;
		Rec->ActiveJobs.swap(Next.ActiveJobs);
		RetryFailedBindingsLocked(Rec->ActiveJobs);
		ReleaseBindingsLocked(Next.ActiveJobs);
		for (auto& Item : Pending)
		{
			if (!SameLayout)
			{
				auto& Inst = *Item.Instance;
				ParamBuffer.ReleaseParamSlice(Inst.ParamSliceOffset, Inst.ParamSliceCount);
				ParamBuffer.ReleaseTextureSlice(Inst.TextureSliceOffset, Inst.TextureSliceCount);
				Inst.ParamSliceCount = Item.Header.ParamVec4Count;
				Inst.TextureSliceCount = Item.Header.TextureRefCount;
				Inst.ParamSliceOffset = Item.Header.ParamVec4Offset;
				Inst.TextureSliceOffset = Item.Header.TextureRefOffset;
				ReleaseLastGoodLocked(Inst);
			}
			CommitInstanceLocked(Item, WriteValues);
		}
		for (const auto Index : Rec->InstanceSlots)
		{
			auto& Inst = Instances[Index];
			std::erase_if(Inst.LastGood, [&](const auto& Previous)
			{
				const auto* Old = ShaderMap.FindJob(Previous.JobIndex);
				if (!Old) return true;
				const auto& Jobs = Inst.StaticSwitchHash == Rec->DefaultSwitchHash ? Rec->ActiveJobs : Inst.OverrideJobs;
				const FMaterialShaderJob* New = nullptr;
				for (const auto& Pair : Jobs)
				{
					const auto* Job = ShaderMap.FindJob(Pair.second);
					if (Job && Job->VertexFactoryName == Old->VertexFactoryName && Job->PassName == Old->PassName)
					{
						New = Job;
						break;
					}
				}
				if (New && New->Key.PassTemplateHash == Old->Key.PassTemplateHash
					&& New->Key.ShadingModelHash == Old->Key.ShadingModelHash) return false;
				ReleaseJobLocked(Previous.JobIndex);
				return true;
			});
		}

		if (OutDiag != nullptr)
		{
			*OutDiag = std::move(Analyzed.Diagnostic);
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

		if (!Rec->InstanceSlots.empty()) return false;
		ShaderMap.ReserveRetirements(*DeferredDestroy);
		ReserveFreeSlot(FreeMaterialSlots);
		CancelPrewarmLocked(Handle);
		ReleaseBindingsLocked(Rec->ActiveJobs);
		Rec->bAlive = false;
		Rec->Asset = {};
		Rec->Layout = {};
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
			if (ResolvedMaster.IsValid() && ResolvedMaster != ParentInst->ParentMaterial) return {};
			ResolvedMaster = ParentInst->ParentMaterial;
		}

		FMaterialRecord* MasterRec = FindMaterialLocked(ResolvedMaster);
		if (MasterRec == nullptr)
		{
			return {};
		}

		auto                RhiLeaseLocal = bGpuReady ? AcquireLiveRhi() : TServiceLease<IRHI>{};
		IRHI*               RhiPtr        = RhiLeaseLocal ? &*RhiLeaseLocal : nullptr;
		const bool bAppend = FreeInstanceSlots.empty();
		const auto SlotIdx = bAppend ? static_cast<std::uint32_t>(Instances.size()) : FreeInstanceSlots.back();
		auto& Inst = bAppend ? Instances.emplace_back() : Instances[SlotIdx];
		Inst.ParentMaterial = ResolvedMaster;
		Inst.ParentInstance = InstanceDesc.ParentInstance;
		Inst.ParamSliceCount = MasterRec->Layout.ParamVec4Count;
		Inst.TextureSliceCount = MasterRec->Layout.TextureParamCount;
		Inst.GpuInstanceIndex = Inst.ParamSliceOffset = Inst.TextureSliceOffset = KMaterialInvalidSlot;

		// Nothing can observe the links until the service lock is released. Remove
		// both even if only the first insert succeeded. Buffer returns do not grow.
		auto Rollback = [&]
		{
			ReleaseBindingsLocked(Inst.OverrideJobs);
			if (Inst.ParentInstance.IsValid()) Instances[Inst.ParentInstance.Index].Children.erase(SlotIdx);
			MasterRec->InstanceSlots.erase(SlotIdx);
			if (Inst.TextureSliceOffset != KMaterialInvalidSlot)
				ParamBuffer.ReleaseTextureSlice(Inst.TextureSliceOffset, Inst.TextureSliceCount);
			if (Inst.ParamSliceOffset != KMaterialInvalidSlot)
				ParamBuffer.ReleaseParamSlice(Inst.ParamSliceOffset, Inst.ParamSliceCount);
			if (Inst.GpuInstanceIndex != KMaterialInvalidSlot) ParamBuffer.ReleaseInstance(Inst.GpuInstanceIndex);
			if (bAppend) Instances.pop_back();
		};
		try
		{
			Inst.Desc = InstanceDesc;
			Inst.Desc.ParentMaterial = ResolvedMaster;
			MasterRec->InstanceSlots.insert(SlotIdx);
			if (Inst.ParentInstance.IsValid()) Instances[Inst.ParentInstance.Index].Children.insert(SlotIdx);

			Inst.GpuInstanceIndex = ParamBuffer.AllocateInstance(RhiPtr, &*DeferredDestroy);
			if (Inst.GpuInstanceIndex != KMaterialInvalidSlot)
				Inst.ParamSliceOffset = ParamBuffer.AllocateParamSlice(Inst.ParamSliceCount, RhiPtr, &*DeferredDestroy);
			if (Inst.ParamSliceOffset != KMaterialInvalidSlot)
				Inst.TextureSliceOffset = ParamBuffer.AllocateTextureSlice(Inst.TextureSliceCount, RhiPtr, &*DeferredDestroy);
			if (Inst.TextureSliceOffset == KMaterialInvalidSlot)
			{
				Rollback();
				return {};
			}

			Inst.Generation = AllocateGenerationLocked();
			// A previous failed attempt may have computed the same switch hash in this slot.
			InitializeInstanceLocked(Inst, *MasterRec);
		}
		catch (...)
		{
			Rollback();
			throw;
		}
		if (!bAppend) FreeInstanceSlots.pop_back();
		Inst.bAlive = true;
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

		if (InstanceDesc.ParentMaterial.IsValid() && InstanceDesc.ParentMaterial != Inst->ParentMaterial)
			return false;

		if (InstanceDesc.ParentInstance != Inst->ParentInstance)
		{
			auto Cur = InstanceDesc.ParentInstance;
			std::uint32_t Depth = 0;
			while (Cur.IsValid())
			{
				if (Cur == Handle || ++Depth >= KMaterialMaxInstanceDepth) return false;
				const auto* P = FindInstanceLocked(Cur);
				if (!P || P->ParentMaterial != Inst->ParentMaterial) return false;
				Cur = P->ParentInstance;
			}
			if (Depth + SubtreeDepthLocked(*Inst) > KMaterialMaxInstanceDepth) return false;
		}
		ReplaceInstanceLocked(Handle, *MasterRec, InstanceDesc);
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
		auto& Master = Materials[Inst->ParentMaterial.Index];
		ReserveFreeSlot(FreeInstanceSlots);
		if (!Inst->Children.empty() || !Inst->OverrideJobs.empty() || !Inst->LastGood.empty())
			ShaderMap.ReserveRetirements(*DeferredDestroy);
		if (!Inst->Children.empty())
		{
			// Stage the entire new inheritance tree before returning any live slice.
			std::deque<FPackedInstance> Orphans;
			try
			{
				for (const auto Index : Inst->Children)
				{
					auto& Child = Instances[Index];
					Child.ParentInstance = {};
					PrepareSubtreeLocked(Orphans, Child, Master);
				}
			}
			catch (...)
			{
				for (const auto Index : Inst->Children) Instances[Index].ParentInstance = Handle;
				for (auto& Item : Orphans) DiscardBindingsLocked(Item);
				throw;
			}
			for (const auto Index : Inst->Children) Instances[Index].Desc.ParentInstance = {};
			for (auto& Item : Orphans) CommitInstanceLocked(Item);
		}

		Master.InstanceSlots.erase(Handle.Index);
		if (Inst->ParentInstance.IsValid()) Instances[Inst->ParentInstance.Index].Children.erase(Handle.Index);
		ParamBuffer.ReleaseParamSlice(Inst->ParamSliceOffset, Inst->ParamSliceCount);
		ParamBuffer.ReleaseTextureSlice(Inst->TextureSliceOffset, Inst->TextureSliceCount);
		ParamBuffer.ReleaseInstance(Inst->GpuInstanceIndex);
		ReleaseBindingsLocked(Inst->OverrideJobs);
		ReleaseLastGoodLocked(*Inst);
		Inst->bAlive = false;
		Inst->Children.clear();
		Inst->ResolvedStaticSwitches.clear();
		Inst->Desc = {};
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
		WriteUniformLocked(*Inst, &FMaterialInstanceAsset::Scalars, Name, [&](const FInstanceRecord& Target)
		{
			ParamBuffer.WriteComponents(Target.ParamSliceOffset + Slot->Vec4Offset, Slot->ComponentOffset, std::span(&Value, 1));
		});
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
		const float Values[] = {Value.X, Value.Y, Value.Z, Value.W};
		const unsigned Count = Slot->Type == EMaterialParamType::Float2 ? 2u
			: (Slot->Type == EMaterialParamType::Float3 ? 3u : 4u);
		WriteUniformLocked(*Inst, &FMaterialInstanceAsset::Vectors, Name, [&](const FInstanceRecord& Target)
		{
			ParamBuffer.WriteComponents(Target.ParamSliceOffset + Slot->Vec4Offset, Slot->ComponentOffset, std::span(Values, Count));
		});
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
		if (Slot->SpaceType == EMaterialParamSpaceType::StaticSwitch)
		{
			auto Next = Inst->Desc;
			UpsertOverride(Next.Ints, Name, Value);
			ReplaceInstanceLocked(Handle, *Master, std::move(Next));
			return true;
		}
		UpsertOverride(Inst->Desc.Ints, Name, Value);
		const float Number = std::bit_cast<float>(Value);
		WriteUniformLocked(*Inst, &FMaterialInstanceAsset::Ints, Name, [&](const FInstanceRecord& Target)
		{
			ParamBuffer.WriteComponents(Target.ParamSliceOffset + Slot->Vec4Offset, Slot->ComponentOffset, std::span(&Number, 1));
		});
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
		if (Slot->SpaceType == EMaterialParamSpaceType::StaticSwitch)
		{
			auto Next = Inst->Desc;
			UpsertOverride(Next.Bools, Name, Value);
			ReplaceInstanceLocked(Handle, *Master, std::move(Next));
			return true;
		}
		UpsertOverride(Inst->Desc.Bools, Name, Value);
		WriteUniformLocked(*Inst, &FMaterialInstanceAsset::Bools, Name, [&](const FInstanceRecord& Target)
		{
			ParamBuffer.WriteBool(Target.GpuInstanceIndex, Slot->BoolBitIndex, Value);
		});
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
		for (auto It = Inst->Desc.Textures.rbegin(); It != Inst->Desc.Textures.rend(); ++It)
		{
			auto& O = *It;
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
		WriteUniformLocked(*Inst, &FMaterialInstanceAsset::Textures, Name, [&](const FInstanceRecord& Target)
		{
			ParamBuffer.WriteTextureRef(Target.TextureSliceOffset + Slot->TextureSlotIndex, Ref);
		});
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
		auto Entry = FMaterialMatrixOverride::FromMat4({}, Value);
		bool bFound = false;
		for (auto It = Inst->Desc.Matrices.rbegin(); It != Inst->Desc.Matrices.rend(); ++It)
		{
			auto& O = *It;
			if (O.Name == Name)
			{
				Entry.Name = std::move(O.Name);
				O      = std::move(Entry);
				bFound = true;
				break;
			}
		}
		if (!bFound)
		{
			Entry.Name = Name;
			Inst->Desc.Matrices.push_back(std::move(Entry));
		}
		WriteUniformLocked(*Inst, &FMaterialInstanceAsset::Matrices, Name, [&](const FInstanceRecord& Target)
		{
			ParamBuffer.WriteComponents(Target.ParamSliceOffset + Slot->Vec4Offset, Slot->ComponentOffset, Value.M);
		});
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
		const std::lock_guard Lock(Mutex);
		if (bStopping) return false;
		{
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
		if (!ValidStages(Stages))
		{
			OutDiag.Section = "Template";
			OutDiag.Message = "invalid material shader stage combination";
			return false;
		}
		const auto Anchors      = BuildCodeBlockAnchors(Master);
		const auto PassBindings = Pass->GetBindingLayout(Master, *VF, bLocalBindless);
		if (!PassBindings.IsValid(bLocalBindless) || !PassBindings.Matches(*VF))
		{
			OutDiag.Section = "Template";
			OutDiag.Message = PassBindings.GetError().empty() ? "invalid material parameter layout" : PassBindings.GetError();
			return false;
		}

		for (const EShaderStageType Stage : Stages)
		{
			FMaterialEmitContext Ctx{};
			BuildMaterialEmitContext(Master, Analyzed.Analysis, Analyzed.Layout,
				*VF, *Model, PassBindings, Switches, Stage, Ctx);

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
		const std::lock_guard Lock(Mutex);
		if (!bInitialized || bStopping) return;

		auto Rhi = bGpuReady ? AcquireLiveRhi() : TServiceLease<IRHI>{};
		IRHI* RhiPtr = Rhi ? &*Rhi : nullptr;
		if (RhiPtr) (void)DeferredDestroy->Flush(*RhiPtr);
		HarvestResultsLocked(RhiPtr);

		// Submit PSOs before spending this pump's separate source-emission budget.
		DispatchPsoBuildsLocked(RhiPtr);

		std::uint32_t Remaining = Config.MaxCompilesPerPump == 0
			? std::numeric_limits<std::uint32_t>::max() : Config.MaxCompilesPerPump;
		for (auto& [Index, Job] : ShaderMap.Jobs())
		{
			if (!Remaining || bStopping) break;
			if (Job.State != EMaterialShaderJobState::Pending) continue;
			--Remaining;
			try
			{
				if (!ValidStages(Job.RequiredStages) || !Job.Bindings.IsValid(bBindless))
				{
					Job.State = EMaterialShaderJobState::Failed;
					Job.Diagnostic.bSuccess = false;
					Job.Diagnostic.Section = "Template";
					Job.Diagnostic.Message = Job.Bindings.GetError().empty()
						? "invalid material shader stage combination or parameter layout" : Job.Bindings.GetError();
				}
				else if (!LoadCachedStagesLocked(Job)) DispatchCompileLocked(Index, Job);
			}
			catch (...)
			{
				Job.State = EMaterialShaderJobState::Failed;
				Job.Diagnostic.bSuccess = false;
				Job.Diagnostic.Section = "Template";
				Job.Diagnostic.Message = "exception preparing material shader";
			}
		}
		HarvestResultsLocked(RhiPtr);
	}

	bool HasDirtyParameters(std::size_t FrameSlot) const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		return !bStopping && bInitialized && bGpuReady && ParamBuffer.IsDirty(FrameSlot);
	}

	FMaterialParameterSnapshot GetParameterSnapshot(std::size_t FrameSlot) const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		if (bStopping || !bInitialized || !bGpuReady || !ParamBuffer.HasSlot(FrameSlot)) return {};
		return { ParamBuffer.MakeGlobalConstants(), ParamBuffer.GetBuffer(FrameSlot),
			ParameterRevisionLocked(), ParamBuffer.GetBufferDesc() };
	}

	EMaterialFlushResult TryFlushDirtyParameters(std::size_t FrameSlot, std::uint64_t ExpectedRevision) override
	{
		const std::lock_guard Lock(Mutex);
		if (bStopping || !bInitialized || !ParamBuffer.HasSlot(FrameSlot)) return EMaterialFlushResult::Failed;
		if (ExpectedRevision != 0 && ExpectedRevision != ParameterRevisionLocked())
			return EMaterialFlushResult::StaleSnapshot;
		if (!bGpuReady || !ParamBuffer.IsDirty(FrameSlot)) return EMaterialFlushResult::Ready;

		auto Rhi = AcquireLiveRhi();
		if (!Rhi) return EMaterialFlushResult::Failed;
		if (!Rhi->IsSlotComplete(FrameSlot)) return EMaterialFlushResult::SlotBusy;
		return ParamBuffer.FlushDirty(*Rhi, FrameSlot)
			? EMaterialFlushResult::Ready : EMaterialFlushResult::Failed;
	}

	FRHIPipelineHandle GetGraphicsPipeline(
		FMaterialInstanceHandle Instance,
		std::string_view VertexFactoryName,
		std::string_view PassName,
		const FMaterialPipelineTargetDesc& TargetDesc,
		EMaterialPipelinePolicy Policy) override
	{
		if (Policy != EMaterialPipelinePolicy::Exact && Policy != EMaterialPipelinePolicy::AllowFallback) return {};
		if (!TargetDesc.Targets.IsValid()) return {};
		const std::lock_guard Lock(Mutex);
		auto                  RhiLeaseLocal = bGpuReady ? AcquireLiveRhi() : TServiceLease<IRHI>{};
		IRHI*                 RhiPtr        = RhiLeaseLocal ? &*RhiLeaseLocal : nullptr;
		if (bStopping || !bInitialized || RhiPtr == nullptr)
		{
			return {};
		}

		FInstanceRecord* Inst = FindInstanceLocked(Instance);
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
		const auto JobIdx = ResolveJobForInstanceLocked(*Inst, *Master, PermKey);
		if (JobIdx == KInvalidJobIndex) return {};

		FVertexInputLayout               VertexLayout{};
		VF.GetVertexInputLayout(VertexLayout);
		const auto* Job = ShaderMap.FindJob(JobIdx);
		if (!Job || !Job->Bindings.IsValid(bBindless)
			|| !StagesMatchPipeline(Job->RequiredStages, false, TargetDesc)) return {};
		const auto Desc = BuildGraphicsPipelineDesc(*Master, Pass, TargetDesc, VertexLayout, *Job);
		if (Desc.DepthCompareOp > ERHICompareOp::Never) return {};
		const auto SubKey = GraphicsSubKey(Desc);

		if (bRecordPsoRecipes)
		{
			RecordPsoRecipeLocked(*Master, Inst->ResolvedStaticSwitches, VertexFactoryName, PassName,
				false, &TargetDesc);
		}

		auto TryBuildFromJob = [&]() -> FRHIPipelineHandle
		{
			if (Job->State != EMaterialShaderJobState::Ready || Job->VertexSpirv.empty())
			{
				return {};
			}
			if (FRHIPipelineHandle Cached = ShaderMap.FindGraphicsPipeline(JobIdx, SubKey); Cached.IsValid())
			{
				return Cached;
			}

			if (bEnableAsyncPso)
			{
				EnqueueAsyncGraphicsPsoLocked(JobIdx, SubKey, Desc, *Job);
				return {};
			}

			return CreateGraphicsPsoLocked(*RhiPtr, JobIdx, SubKey, Desc);
		};

		const FPsoBuildKey Key{ JobIdx, SubKey, false };
		if (auto Active = TryBuildFromJob(); Active.IsValid())
		{
			(void)LastGoodJobLocked(*Inst, Key, true);
			return Active;
		}
		if (Policy == EMaterialPipelinePolicy::Exact) return {};
		const auto Previous = LastGoodJobLocked(*Inst, Key, false);
		if (auto Prev = ShaderMap.FindGraphicsPipeline(Previous, SubKey); Prev.IsValid()) return Prev;

		// First-time compile / async PSO build fallback PSO (checkerboard / template-supplied fallback).
		return GetOrCreateFallbackGraphicsPipelineLocked(*RhiPtr, JobIdx, *Master, VF, Model, Pass,
			TargetDesc, VertexLayout, SubKey);
	}

	FRHIComputePipelineHandle GetComputePipeline(
		FMaterialInstanceHandle Instance,
		std::string_view VertexFactoryName,
		std::string_view PassName,
		EMaterialPipelinePolicy Policy) override
	{
		if (Policy != EMaterialPipelinePolicy::Exact && Policy != EMaterialPipelinePolicy::AllowFallback) return {};
		const std::lock_guard Lock(Mutex);
		auto                  RhiLeaseLocal = bGpuReady ? AcquireLiveRhi() : TServiceLease<IRHI>{};
		IRHI*                 RhiPtr        = RhiLeaseLocal ? &*RhiLeaseLocal : nullptr;
		if (bStopping || !bInitialized || RhiPtr == nullptr)
		{
			return {};
		}

		FInstanceRecord* Inst = FindInstanceLocked(Instance);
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
		const IMaterialPassTemplate&  Pass  = *PassIt->second;
		if (!Pass.ShouldCompile(Master->Asset, Master->Analysis, VF))
		{
			return {};
		}

		const std::string PermKey = MakePermKey(VertexFactoryName, PassName);
		const auto JobIdx = ResolveJobForInstanceLocked(*Inst, *Master, PermKey);
		if (JobIdx == KInvalidJobIndex) return {};

		const auto* Job = ShaderMap.FindJob(JobIdx);
		if (!Job || !Job->Bindings.IsValid(bBindless) || Job->RequiredStages.size() != 1 || Job->RequiredStages.front() != EShaderStageType::Compute)
			return {};
		const std::uint64_t              SubKey   = ComputeSubKey(Job->Bindings.Layout);

		if (bRecordPsoRecipes)
		{
			RecordPsoRecipeLocked(*Master, Inst->ResolvedStaticSwitches, VertexFactoryName, PassName,
				true, nullptr);
		}

		auto TryBuildCompute = [&]() -> FRHIComputePipelineHandle
		{
			if (Job->State != EMaterialShaderJobState::Ready || Job->ComputeSpirv.empty())
			{
				return {};
			}
			if (FRHIComputePipelineHandle Cached = ShaderMap.FindComputePipeline(JobIdx, SubKey); Cached.IsValid())
			{
				return Cached;
			}
			if (bEnableAsyncPso)
			{
				EnqueueAsyncComputePsoLocked(JobIdx, SubKey, *Job);
				return {};
			}
			FRHIComputePipelineDesc Desc = BuildComputePipelineDesc(*Job);

			FRHIComputePipelineHandle Created = RhiPtr->CreateComputePipeline(Desc);
			if (Created.IsValid())
			{
				try { ShaderMap.StoreComputePipeline(JobIdx, SubKey, Created); }
				catch (...)
				{
					RhiPtr->DestroyComputePipeline(Created);
					throw;
				}
			}
			return Created;
		};

		const FPsoBuildKey Key{ JobIdx, SubKey, true };
		if (auto Active = TryBuildCompute(); Active.IsValid())
		{
			(void)LastGoodJobLocked(*Inst, Key, true);
			return Active;
		}
		if (Policy == EMaterialPipelinePolicy::Exact) return {};
		return ShaderMap.FindComputePipeline(LastGoodJobLocked(*Inst, Key, false), SubKey);
	}

	EMaterialPermutationState GetPermutationState(FMaterialInstanceHandle Instance,
		std::string_view VertexFactoryName, std::string_view PassName,
		FMaterialCompileDiagnostic* Diagnostic) const override
	{
		if (Diagnostic) *Diagnostic = {};
		const std::lock_guard  Lock(Mutex);
		const FInstanceRecord* Inst = FindInstanceLocked(Instance);
		if (Inst == nullptr) return EMaterialPermutationState::Unavailable;
		const FMaterialRecord* Master = FindMaterialLocked(Inst->ParentMaterial);
		if (Master == nullptr) return EMaterialPermutationState::Unavailable;

		const std::string PermKey = MakePermKey(VertexFactoryName, PassName);
		const std::size_t JobIdx  = ResolveJobForInstanceLocked(*Inst, *Master, PermKey);
		const FMaterialShaderJob* Job = ShaderMap.FindJob(JobIdx);
		if (!Job) return EMaterialPermutationState::Unavailable;
		if (Job->State == EMaterialShaderJobState::Ready) return EMaterialPermutationState::Ready;
		if (Job->State != EMaterialShaderJobState::Failed) return EMaterialPermutationState::Pending;
		if (Diagnostic) *Diagnostic = Job->Diagnostic;
		return EMaterialPermutationState::Failed;
	}

	std::uint32_t GetInstanceIndex(FMaterialInstanceHandle Instance,
		FMaterialHandle ExpectedMaster) const noexcept override
	{
		const std::lock_guard  Lock(Mutex);
		const FInstanceRecord* Inst = FindInstanceLocked(Instance);
		return Inst && !bStopping && (!ExpectedMaster.IsValid() || Inst->ParentMaterial == ExpectedMaster)
			? Inst->GpuInstanceIndex : KMaterialInvalidSlot;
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
		return bStopping ? FRHITextureHandle{} : ParamBuffer.GetDefaultTexture(FMaterialTextureRef::KDefaultWhiteSlot);
	}
	FRHITextureHandle GetDefaultBlackTexture() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		return bStopping ? FRHITextureHandle{} : ParamBuffer.GetDefaultTexture(FMaterialTextureRef::KDefaultBlackSlot);
	}
	FRHITextureHandle GetDefaultNormalTexture() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		return bStopping ? FRHITextureHandle{} : ParamBuffer.GetDefaultTexture(FMaterialTextureRef::KDefaultNormalSlot);
	}
	FRHITextureHandle GetDefaultOrmTexture() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		return bStopping ? FRHITextureHandle{} : ParamBuffer.GetDefaultTexture(FMaterialTextureRef::KDefaultOrmSlot);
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
		if (!bStopping) bRecordPsoRecipes = bEnabled;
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
		if (bStopping || OutCollection.Version != KMaterialPsoCollectionVersion) return 0;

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
			for (const auto Index : M.InstanceSlots)
			{
				const auto& Inst = Instances[Index];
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
					if (!PT.bCompute && !PT.TargetDesc.Targets.IsValid()) continue;
					const auto PassIt = PassTemplates.find(PT.PassName);
					if (PassIt == PassTemplates.end()) continue;
					const IMaterialPassTemplate& Pass = *PassIt->second;
					if (!Pass.ShouldCompile(M.Asset, M.Analysis, VF)) continue;
					if (!StagesMatchPipeline(Pass.GetRequiredStages(M.Asset, M.Analysis), PT.bCompute, PT.TargetDesc))
						continue;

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
		if (!bInitialized || bStopping.load(std::memory_order_acquire)
			|| Collection.Version != KMaterialPsoCollectionVersion
			|| Collection.Recipes.size() > std::numeric_limits<std::uint32_t>::max())
		{
			return 0u;
		}

		// Reset prewarm tracking for this new batch.
		PrewarmEntries.clear();
		PrewarmProgress       = FMaterialPsoPrewarmProgress{};
		PrewarmProgress.Total = static_cast<std::uint32_t>(Collection.Recipes.size());

		if (Collection.Recipes.empty()) return 0u;
		try { return PreparePrewarmLocked(Collection); }
		catch (...)
		{
			// No PSO is dispatched until a subsequent pump. Discard all
			// partial entries and settle the failed batch before rethrowing.
			PrewarmEntries.clear();
			PrewarmProgress.Failed += PrewarmProgress.Total - PrewarmProgress.Completed;
			PrewarmProgress.Completed = PrewarmProgress.Total;
			PrewarmProgress.bActive = false;
			throw;
		}
	}

private:
	std::uint32_t PreparePrewarmLocked(const FMaterialPsoCollection& Collection)
	{

		if (bGpuReady && (Config.bEnableAsyncCompile || bEnableAsyncPso) && !StartServer(PsoServer))
		{
			PrewarmProgress.Failed = PrewarmProgress.Completed = PrewarmProgress.Total;
			return 0u;
		}

		std::unordered_set<FMaterialHash128, FMaterialHash128Hasher> BatchSeen;
		BatchSeen.reserve(Collection.Recipes.size());
		std::uint32_t Enqueued = 0;

		for (const FMaterialPsoRecipe& Recipe : Collection.Recipes)
		{
			const FMaterialPipelineTargetDesc TargetDesc = Recipe.bCompute
				? FMaterialPipelineTargetDesc{}
				: Recipe.TargetDesc.ToTargetDesc();
			if (!Recipe.bCompute && !TargetDesc.Targets.IsValid())
			{
				++PrewarmProgress.Failed;
				++PrewarmProgress.Completed;
				continue;
			}

			if (!BatchSeen.insert(Recipe.ComputeRecipeId()).second)
			{
				++PrewarmProgress.Skipped;
				++PrewarmProgress.Completed;
				continue;
			}

			// A shader IR can be shared by different fixed-function states.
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

			if (!StagesMatchPipeline(Pass.GetRequiredStages(Master->Asset, Master->Analysis), Recipe.bCompute, TargetDesc))
			{
				++PrewarmProgress.Failed;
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
			const std::size_t JobIdx = EnqueueSinglePermutationLocked(
				*Master, VF, Model, Pass, Switches, SwHash, nullptr);
			ShaderMap.Retain(JobIdx);
			try
			{
				if (!Master->PrewarmedJobs.insert(JobIdx).second) ReleaseJobLocked(JobIdx);
			}
			catch (...)
			{
				ReleaseJobLocked(JobIdx);
				throw;
			}
			RetryFailedJobLocked(JobIdx);
			const auto* Job = ShaderMap.FindJob(JobIdx);

			std::uint64_t SubKey = 0;
			if (Recipe.bCompute)
			{
				SubKey = ComputeSubKey(Job->Bindings.Layout);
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
				const auto Desc = BuildGraphicsPipelineDesc(*Master, Pass, TargetDesc, VertexLayout, *Job);
				if (Desc.DepthCompareOp > ERHICompareOp::Never)
				{
					++PrewarmProgress.Failed;
					++PrewarmProgress.Completed;
					continue;
				}
				SubKey = GraphicsSubKey(Desc);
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

public:
	FMaterialPsoPrewarmProgress GetPrewarmProgress() const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		return PrewarmProgress;
	}

	void SetAsyncPsoCreationEnabled(bool bEnabled) override
	{
		const std::lock_guard Lock(Mutex);
		if (bStopping) return;
		bEnableAsyncPso = bEnabled && bInitialized && StartServer(PsoServer);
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
		if (!TargetDesc.Targets.IsValid()) return false;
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
		if (JobIdx == KInvalidJobIndex) return false;
		const FMaterialShaderJob* Job = ShaderMap.FindJob(JobIdx);
		if (Job == nullptr || Job->State != EMaterialShaderJobState::Ready
			|| !StagesMatchPipeline(Job->RequiredStages, false, TargetDesc)) return false;

		FVertexInputLayout               VertexLayout{};
		VfIt->second->GetVertexInputLayout(VertexLayout);
		const auto Desc = BuildGraphicsPipelineDesc(*Master, *PassIt->second, TargetDesc, VertexLayout, *Job);
		return Desc.DepthCompareOp <= ERHICompareOp::Never && ShaderMap.HasGraphicsPipeline(JobIdx, GraphicsSubKey(Desc));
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
		if (JobIdx == KInvalidJobIndex) return false;
		const FMaterialShaderJob* Job = ShaderMap.FindJob(JobIdx);
		if (Job == nullptr || Job->State != EMaterialShaderJobState::Ready) return false;

		const std::uint64_t              SubKey   = ComputeSubKey(Job->Bindings.Layout);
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
		for (const auto& [Index, J] : Jobs)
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

	void LogError(std::string_view Message) const noexcept
	{
#if MAHO_WITH_LOGGING
		try
		{
			if (auto Log = GetLog(*Services)) Log->LogRaw(ELogLevel::Error, "Material", Message);
		}
		catch (...) {} // Logging must not interrupt rollback or cleanup.
#else
		(void)Message;
#endif
	}

	bool StartServer(FThreadedServer& Server) noexcept
	{
		try
		{
			if (!bStopping && Server.Initialize()) return true;
		}
		catch (...) {}
		LogError("requested material async server unavailable");
		return false;
	}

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

	[[nodiscard]] std::uint64_t ParameterRevisionLocked() const noexcept
	{
		return (SessionGeneration << 32u) | ParamBuffer.GetResizeCount();
	}

	void ShutdownLocked()
	{
		// A partial Initialize may have started a server without reaching
		// bInitialized. Workers publish only to their owned result nodes.
		CompileServer.Shutdown();
		PsoServer.Shutdown();
		if (!bInitialized)
		{
			return;
		}
		++SessionGeneration;

		auto  TeardownRhi = bGpuReady ? AcquireLiveRhi() : TServiceLease<IRHI>{};
		IRHI* RhiPtr      = TeardownRhi ? &*TeardownRhi : nullptr;
		if (RhiPtr && !RhiPtr->WaitIdle())
		{
			LogError("GPU drain failed, deferring remaining resources to device teardown");
			RhiPtr = nullptr;
		}
		if (RhiPtr != nullptr)
		{
			for (const FAsyncPsoBuildResult& P : CompletedPsoResults)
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
			(void)DeferredDestroy->FlushAllAfterWaitIdle(*RhiPtr);
		}
		// Following device failure the backend owns outstanding handles. Never replay
		// a previous device's deferred retirements against a replacement device.
		DeferredDestroy.reset();
		CompletedPsoResults.clear();
		CompletedResults.clear();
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

	std::uint32_t AllocateGenerationLocked() noexcept
	{
		const auto Value = NextHandleGeneration++;
		if (!NextHandleGeneration) ++NextHandleGeneration;
		return Value;
	}

	[[nodiscard]] FMaterialRecord* FindMaterialLocked(FMaterialHandle H) noexcept
	{
		if (bStopping || !H.IsValid() || H.Index >= Materials.size()) return nullptr;
		FMaterialRecord& R = Materials[H.Index];
		return (R.bAlive && R.Generation == H.Generation) ? &R : nullptr;
	}
	[[nodiscard]] const FMaterialRecord* FindMaterialLocked(FMaterialHandle H) const noexcept
	{
		if (bStopping || !H.IsValid() || H.Index >= Materials.size()) return nullptr;
		const FMaterialRecord& R = Materials[H.Index];
		return (R.bAlive && R.Generation == H.Generation) ? &R : nullptr;
	}

	[[nodiscard]] FInstanceRecord* FindInstanceLocked(FMaterialInstanceHandle H) noexcept
	{
		if (bStopping || !H.IsValid() || H.Index >= Instances.size()) return nullptr;
		FInstanceRecord& R = Instances[H.Index];
		return (R.bAlive && R.Generation == H.Generation) ? &R : nullptr;
	}
	[[nodiscard]] const FInstanceRecord* FindInstanceLocked(FMaterialInstanceHandle H) const noexcept
	{
		if (bStopping || !H.IsValid() || H.Index >= Instances.size()) return nullptr;
		const FInstanceRecord& R = Instances[H.Index];
		return (R.bAlive && R.Generation == H.Generation) ? &R : nullptr;
	}

	// Each packed field is independent of static switches and GPU instance
	// indices. Stop at an overriding child. Its entire subtree inherits the
	// child's value instead. The same depth bound as full resolution applies.
	template <typename TList, typename TWrite>
	void WriteUniformLocked(const FInstanceRecord& Instance, TList FMaterialInstanceAsset::* Overrides,
		std::string_view Name, const TWrite& Write)
	{
		Write(Instance);
		for (const auto Index : Instance.Children)
		{
			const auto& Child = Instances[Index];
			const auto& Local = Child.Desc.*Overrides;
			if (std::none_of(Local.begin(), Local.end(), [Name](const auto& Item) { return Item.Name == Name; }))
				WriteUniformLocked(Child, Overrides, Name, Write);
		}
	}

	template <typename TList, typename TVal>
	static void UpsertOverride(TList& List, std::string_view Name, const TVal& Val)
	{
		for (auto It = List.rbegin(); It != List.rend(); ++It)
		{
			auto& Item = *It;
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

	static void ReserveFreeSlot(std::vector<std::uint32_t>& Slots)
	{
		if (Slots.size() == Slots.capacity()) Slots.reserve(Slots.size() * 2 + 1);
	}

	static bool SamePackedDefaults(const FMaterialRecord& A, const FMaterialRecord& B)
	{
		if (A.DefaultSwitchHash != B.DefaultSwitchHash || A.Analysis.bIsMasked != B.Analysis.bIsMasked
			|| A.Analysis.bIsTranslucent != B.Analysis.bIsTranslucent || A.Asset.bTwoSided != B.Asset.bTwoSided
			|| std::bit_cast<std::uint32_t>(A.Asset.AlphaClipValue) != std::bit_cast<std::uint32_t>(B.Asset.AlphaClipValue))
			return false;
		const auto Same = [](const FMaterialParamDesc& X, const FMaterialParamDesc& Y)
		{
			// Preserve signed zero and the exact bits of integer-backed values.
			const auto Equal = [](const FVec4& L, const FVec4& R) { return std::memcmp(&L, &R, sizeof(L)) == 0; };
			return X.Name == Y.Name && X.Type == Y.Type && X.SpaceType == Y.SpaceType && X.bDeprecated == Y.bDeprecated
				&& X.DefaultInt == Y.DefaultInt && X.DefaultBool == Y.DefaultBool && X.DefaultTextureSlot == Y.DefaultTextureSlot
				&& Equal(X.DefaultFloat4, Y.DefaultFloat4) && Equal(X.DefaultMatCol0, Y.DefaultMatCol0)
				&& Equal(X.DefaultMatCol1, Y.DefaultMatCol1) && Equal(X.DefaultMatCol2, Y.DefaultMatCol2)
				&& Equal(X.DefaultMatCol3, Y.DefaultMatCol3);
		};
		return std::equal(A.Asset.Params.begin(), A.Asset.Params.end(), B.Asset.Params.begin(), B.Asset.Params.end(), Same);
	}

	struct FPackedInstance
	{
		FMaterialGpuHeader Header{};
		FInstanceRecord* Instance = nullptr;
		bool bRebind = false;
		std::vector<FVec4> Values;
		std::vector<FMaterialTextureRef> Textures;
		decltype(FInstanceRecord::ResolvedStaticSwitches) Switches;
		FMaterialHash128 Hash{};
		std::optional<decltype(FInstanceRecord::OverrideJobs)> Jobs;
	};

	// Resolve without writing the shadow or changing the live job bindings.
	// The caller owns all provisional job references until commit or rollback.
	void PackInstanceLocked(FPackedInstance& Out, FInstanceRecord& Inst, const FMaterialRecord& Master)
	{
		Out.Instance = &Inst;
		std::unordered_map<std::string, float>         Scalars;
		std::unordered_map<std::string, FVec4>         Vectors;
		std::unordered_map<std::string, std::int32_t>  Ints;
		std::unordered_map<std::string, bool>          Bools;
		std::unordered_map<std::string, std::uint32_t> Textures;
		std::unordered_map<std::string, FMat4>         Matrices;
		ResolveInstanceOverridesLocked(Inst, Master, Scalars, Vectors, Ints, Bools, Textures, Matrices);

		// Pack Uniform numeric values into a tightly packed vec4 vector.
		auto& ParamVec4s = Out.Values;
		ParamVec4s.resize(Master.Layout.ParamVec4Count, FVec4{});
		Out.Textures.resize(Master.Layout.TextureParamCount);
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
		auto& ResolvedSwitches = Out.Switches;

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
				Out.Textures[Slot.TextureSlotIndex] = Ref;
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

		auto& Header = Out.Header;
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
		std::sort(ResolvedSwitches.begin(), ResolvedSwitches.end(),
			[](const auto& A, const auto& B) { return A.first < B.first; });
		Out.Hash = ComputeStaticSwitchHash(ResolvedSwitches);
	}

	void PrepareBindingsLocked(FPackedInstance& Next, const FMaterialRecord& Master)
	{
		Next.bRebind = true;
		if (Next.Hash == Master.DefaultSwitchHash) return;
		EnqueueInstanceOverridesLocked(Next.Hash, Next.Switches, Next.Jobs.emplace(), Master);
	}

	void DiscardBindingsLocked(FPackedInstance& Next)
	{
		if (Next.Jobs) ReleaseBindingsLocked(*Next.Jobs);
	}

	void CommitInstanceLocked(FPackedInstance& Next, bool bWriteValues = true)
	{
		auto& Inst = *Next.Instance;
		if (bWriteValues)
		{
			const auto& Header = Next.Header;
			ParamBuffer.WriteHeader(Inst.GpuInstanceIndex, Header);
			if (!Next.Values.empty()) ParamBuffer.WriteParams(Header.ParamVec4Offset, Next.Values);
			for (std::uint32_t I = 0; I < Next.Textures.size(); ++I)
				ParamBuffer.WriteTextureRef(Header.TextureRefOffset + I, Next.Textures[I]);
			const FVec4 Custom[] = {
				Inst.Desc.CustomData0, Inst.Desc.CustomData1, Inst.Desc.CustomData2, Inst.Desc.CustomData3 };
			ParamBuffer.WriteCustomData(Inst.GpuInstanceIndex, Custom);
		}
		if (!Next.bRebind) return;
		if (Inst.StaticSwitchHash != Next.Hash) ReleaseLastGoodLocked(Inst);
		ReleaseBindingsLocked(Inst.OverrideJobs);
		if (Next.Jobs) Inst.OverrideJobs.swap(*Next.Jobs);
		Inst.StaticSwitchHash = Next.Hash;
		Inst.ResolvedStaticSwitches.swap(Next.Switches);
		RetryFailedBindingsLocked(Inst.OverrideJobs);
	}

	void InitializeInstanceLocked(FInstanceRecord& Inst, const FMaterialRecord& Master)
	{
		FPackedInstance Next;
		PackInstanceLocked(Next, Inst, Master);
		try { PrepareBindingsLocked(Next, Master); }
		catch (...) { DiscardBindingsLocked(Next); throw; }
		CommitInstanceLocked(Next);
	}

	void EnqueueInstanceOverridesLocked(const FMaterialHash128& Hash,
		const decltype(FInstanceRecord::ResolvedStaticSwitches)& Switches,
		decltype(FInstanceRecord::OverrideJobs)& Jobs, const FMaterialRecord& Master)
	{
		if (Hash == Master.DefaultSwitchHash) return;
		const auto Model = ShadingModels.find(Master.Asset.ShadingModel);
		if (Model == ShadingModels.end()) return;
		for (const auto& [Name, Factory] : VertexFactories)
		{
			for (const auto& [PassName, Pass] : PassTemplates)
			{
				if (Pass->ShouldCompile(Master.Asset, Master.Analysis, *Factory))
					(void)EnqueueSinglePermutationLocked(Master, *Factory, *Model->second, *Pass,
						Switches, Hash, &Jobs);
			}
		}
	}

	std::uint32_t SubtreeDepthLocked(const FInstanceRecord& Parent) const
	{
		std::uint32_t Depth = 1;
		for (const auto Index : Parent.Children)
			Depth = std::max(Depth, 1u + SubtreeDepthLocked(Instances[Index]));
		return Depth;
	}

	void PrepareSubtreeLocked(std::deque<FPackedInstance>& Pending, FInstanceRecord& Inst, const FMaterialRecord& Master)
	{
		auto& Item = Pending.emplace_back();
		PackInstanceLocked(Item, Inst, Master);
		if (Item.Hash != Inst.StaticSwitchHash) PrepareBindingsLocked(Item, Master);
		for (const auto Index : Inst.Children) PrepareSubtreeLocked(Pending, Instances[Index], Master);
	}

	void ReplaceInstanceLocked(FMaterialInstanceHandle Handle, const FMaterialRecord& Master, FMaterialInstanceAsset Next)
	{
		auto& Inst = Instances[Handle.Index];
		Next.ParentMaterial = Inst.ParentMaterial;
		const auto Previous = Inst.ParentInstance;
		const bool Reparent = Next.ParentInstance != Previous;
		std::deque<FPackedInstance> Pending;
		ShaderMap.ReserveRetirements(*DeferredDestroy);
		if (Reparent && Next.ParentInstance.IsValid())
			Instances[Next.ParentInstance.Index].Children.insert(Handle.Index);
		static_assert(std::is_nothrow_swappable_v<FMaterialInstanceAsset>);
		std::swap(Inst.Desc, Next);
		Inst.ParentInstance = Inst.Desc.ParentInstance;
		try { PrepareSubtreeLocked(Pending, Inst, Master); }
		catch (...)
		{
			if (Reparent && Inst.ParentInstance.IsValid()) Instances[Inst.ParentInstance.Index].Children.erase(Handle.Index);
			Inst.ParentInstance = Previous;
			std::swap(Inst.Desc, Next);
			for (auto& Item : Pending) DiscardBindingsLocked(Item);
			throw;
		}
		if (Reparent && Previous.IsValid()) Instances[Previous.Index].Children.erase(Handle.Index);
		for (auto& Item : Pending) CommitInstanceLocked(Item);
	}

	[[nodiscard]] std::size_t ResolveJobForInstanceLocked(const FInstanceRecord& Inst,
		const FMaterialRecord& Master, const std::string& PermKey) const noexcept
	{
		const auto& Bindings = Inst.StaticSwitchHash == Master.DefaultSwitchHash
			? Master.ActiveJobs : Inst.OverrideJobs;
		const auto It = Bindings.find(PermKey);
		return It == Bindings.end() ? KInvalidJobIndex : It->second;
	}

	void ReleaseJobLocked(std::size_t Index)
	{
		const auto* Job = ShaderMap.FindJob(Index);
		if (!Job) return;
		auto Rhi = Job->Uses == 1 && bGpuReady ? AcquireLiveRhi() : TServiceLease<IRHI>{};
		if (ShaderMap.Release(Index, Rhi ? &*Rhi : nullptr, *DeferredDestroy))
		{
			std::erase_if(PendingAsyncPsoRequests, [Index](const auto& Request) { return Request.JobIndex == Index; });
		}
	}

	void ReleaseBindingsLocked(std::unordered_map<std::string, std::size_t>& Bindings)
	{
		for (const auto& [Name, Index] : Bindings) ReleaseJobLocked(Index);
		Bindings.clear();
	}

	void ReleaseLastGoodLocked(FInstanceRecord& Inst)
	{
		for (const auto& Previous : Inst.LastGood) ReleaseJobLocked(Previous.JobIndex);
		Inst.LastGood.clear();
	}

	// A successful lookup pins exactly the job that produced this target. Merely compiling a
	// shader or producing a different target never displaces the last usable pipeline.
	std::size_t LastGoodJobLocked(FInstanceRecord& Inst, FPsoBuildKey Key, bool bPromote)
	{
		const auto* Active = ShaderMap.FindJob(Key.JobIndex);
		if (!Active) return KInvalidJobIndex;
		for (auto& Previous : Inst.LastGood)
		{
			if (Previous.SubKey != Key.SubKey || Previous.bCompute != Key.bCompute) continue;
			const auto* Job = ShaderMap.FindJob(Previous.JobIndex);
			if (!Job || Job->VertexFactoryName != Active->VertexFactoryName || Job->PassName != Active->PassName)
				continue;
			if (bPromote && Previous.JobIndex != Key.JobIndex)
			{
				ReleaseJobLocked(Previous.JobIndex);
				ShaderMap.Retain(Key.JobIndex);
				Previous = Key;
			}
			return Previous.JobIndex;
		}
		if (!bPromote) return KInvalidJobIndex;
		Inst.LastGood.push_back(Key);
		ShaderMap.Retain(Key.JobIndex);
		return Key.JobIndex;
	}

	void CancelPrewarmLocked(FMaterialHandle Handle)
	{
		auto& Master = Materials[Handle.Index];
		for (auto& Entry : PrewarmEntries)
		{
			if (Entry.MaterialSlot != Handle.Index || Entry.MaterialGen != Handle.Generation
				|| Entry.State == EPrewarmEntryState::Done) continue;
			Entry.State = EPrewarmEntryState::Done;
			++PrewarmProgress.Skipped;
			++PrewarmProgress.Completed;
		}
		PrewarmProgress.bActive = PrewarmProgress.Completed < PrewarmProgress.Total;
		for (const auto Index : Master.PrewarmedJobs) ReleaseJobLocked(Index);
		Master.PrewarmedJobs.clear();
	}

	void InvalidateRemovedTemplatesLocked()
	{
		// Drop every binding to the removed object before its name can be registered again.
		// Submitted workers contain only owned source / descriptors and monotonic job IDs.
		for (std::uint32_t Slot = 0; Slot < Materials.size(); ++Slot)
		{
			auto& Master = Materials[Slot];
			if (!Master.bAlive) continue;
			const bool bNoModel = !ShadingModels.contains(Master.Asset.ShadingModel);
			auto Removed = [&](std::size_t Index)
			{
				const auto* Job = ShaderMap.FindJob(Index);
				return !Job || bNoModel || !PassTemplates.contains(Job->PassName)
					|| !VertexFactories.contains(Job->VertexFactoryName);
			};
			auto DropRemoved = [&](std::size_t Index)
			{
				if (!Removed(Index)) return false;
				ReleaseJobLocked(Index);
				return true;
			};
			auto DropBinding = [&](const auto& Pair) { return DropRemoved(Pair.second); };
			for (auto& Entry : PrewarmEntries)
			{
				if (Entry.MaterialSlot == Slot && Entry.MaterialGen == Master.Generation
					&& Entry.State != EPrewarmEntryState::Done && Removed(Entry.JobIndex))
				{
					Entry.State = EPrewarmEntryState::Done;
					++PrewarmProgress.Skipped;
					++PrewarmProgress.Completed;
				}
			}
			std::erase_if(Master.PrewarmedJobs, DropRemoved);
			std::erase_if(Master.ActiveJobs, DropBinding);
			for (auto Index : Master.InstanceSlots)
			{
				auto& Inst = Instances[Index];
				std::erase_if(Inst.OverrideJobs, DropBinding);
				std::erase_if(Inst.LastGood, [&](const auto& Key) { return DropRemoved(Key.JobIndex); });
			}
		}
		PrewarmProgress.bActive = PrewarmProgress.Completed < PrewarmProgress.Total;
	}

	// A fresh owner, explicit update or prewarm may retry failed jobs. Defer the
	// retry until all of an owner's bindings exist so a failed registration cannot
	// reset the diagnostics of an existing owner sharing that job.
	void RetryFailedJobLocked(std::size_t Index)
	{
		if (auto* Job = ShaderMap.FindJob(Index); Job && Job->State == EMaterialShaderJobState::Failed)
		{
			Job->State = EMaterialShaderJobState::Pending;
			Job->Diagnostic = {};
		}
	}

	void RetryFailedBindingsLocked(const std::unordered_map<std::string, std::size_t>& Bindings)
	{
		for (const auto& [Name, Index] : Bindings) RetryFailedJobLocked(Index);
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
		const auto PermKey = MakePermKey(VF.GetName(), Pass.GetName());
		if (OutTargetMap)
		{
			// Registration freezes the callbacks. Adding an axis cannot replace
			// existing bindings. Material and switch updates start with empty maps.
			const auto Bound = OutTargetMap->find(PermKey);
			if (Bound != OutTargetMap->end()) return Bound->second;
		}
		auto Bindings = Pass.GetBindingLayout(Master.Asset, VF, bBindless);
		// Reject a template returning another factory's ABI before a DDC lookup.
		if (Bindings.GetError().empty() && !Bindings.Matches(VF)) Bindings = {};
		FMaterialHasher PassHashMix;
		PassHashMix.AppendText("Material.Geometry.1");
		PassHashMix.AppendHash(Pass.GetCodeHash());
		PassHashMix.AppendText(Pass.GetName());
		PassHashMix.AppendText(Model.GetName());
		PassHashMix.AppendText(VF.GetName());
		PassHashMix.AppendText(Bindings.GetDeclarations());
		PassHashMix.AppendU64(Bindings.GetParameterBindings().size());
		for (const auto& Field : VF.GetParameterFields())
		{
			PassHashMix.AppendText(Field.Name);
			PassHashMix.AppendU32(static_cast<std::uint32_t>(Field.Kind));
			PassHashMix.AppendU32(static_cast<std::uint32_t>(Field.Sampler));
		}
		if (!Bindings.GetError().empty()) PassHashMix.AppendText(Bindings.GetError());
		PassHashMix.AppendU32(KMaxSampledTextureBindings);
		PassHashMix.AppendU32(Bindings.Layout.PushConstantBytes);
		PassHashMix.AppendU32(Bindings.Layout.UniformBindingCount);
		PassHashMix.AppendU32(Bindings.Layout.SampledTextureBindingCount);
		PassHashMix.AppendU32(Bindings.Layout.StorageBufferBindingCount);
		PassHashMix.AppendU32(Bindings.Layout.StorageImageBindingCount);
		PassHashMix.AppendBool(Bindings.Layout.bUseBindless);
		auto Stages = Pass.GetRequiredStages(Master.Asset, Master.Analysis);
		PassHashMix.AppendU32(static_cast<std::uint32_t>(Stages.size()));
		for (auto Stage : Stages) PassHashMix.AppendU32(static_cast<std::uint32_t>(Stage));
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

		std::string DebugName = (Master.Asset.Name.empty() ? std::string("Material") : Master.Asset.Name)
			+ "." + std::string(VF.GetName()) + "." + std::string(Pass.GetName());

		auto Register = [&]
		{
			return ShaderMap.RegisterOrFindJob(Key, std::string(VF.GetName()), std::string(Pass.GetName()),
				std::move(Bindings), std::move(Stages), StaticSwitches, std::move(DebugName));
		};
		if (!OutTargetMap) return Register();

		// Allocate the owner's entry before creating a job. Once creation succeeds
		// the first retain and publishing the index require no further allocation.
		const auto Entry = OutTargetMap->emplace(PermKey, KInvalidJobIndex).first;
		try
		{
			Entry->second = Register();
		}
		catch (...)
		{
			OutTargetMap->erase(Entry);
			throw;
		}
		ShaderMap.Retain(Entry->second);
		return Entry->second;
	}

	void EnqueueMaterialPermutationsLocked(FMaterialRecord& Master, bool bRetryFailed = true)
	{
		const auto ModIt = ShadingModels.find(Master.Asset.ShadingModel);
		if (ModIt == ShadingModels.end())
		{
			return;
		}
		const auto DefaultSwitches = CollectMasterDefaultStaticSwitches(Master.Asset);

		for (const auto& VfPair : VertexFactories)
		{
			for (const auto& PassPair : PassTemplates)
			{
				if (PassPair.second->ShouldCompile(Master.Asset, Master.Analysis, *VfPair.second))
				{
					(void)EnqueueSinglePermutationLocked(Master, *VfPair.second, *ModIt->second,
						*PassPair.second, DefaultSwitches, Master.DefaultSwitchHash, &Master.ActiveJobs);
				}
			}
		}
		if (bRetryFailed) RetryFailedBindingsLocked(Master.ActiveJobs);
	}

	template <typename T>
	bool RegisterTemplateLocked(std::unordered_map<std::string, const T*>& Registry, const T* Value)
	{
		if (bStopping || !bInitialized || !Value) return false;
		const auto Name = Value->GetName();
		// The NUL delimiter in MakePermKey must be unambiguous.
		if (Name.empty() || Name.find('\0') != Name.npos) return false;
		const auto [It, Inserted] = Registry.try_emplace(std::string(Name), Value);
		if (!Inserted) return false;
		try
		{
			EnqueueMissingPermutationsLocked();
		}
		catch (...)
		{
			// The new axis was absent on entry. Only its bindings can have been added,
			// and no worker can be dispatched before we release the service lock.
			Registry.erase(It);
			InvalidateRemovedTemplatesLocked();
			throw;
		}
		return true;
	}

	template <typename T>
	bool UnregisterTemplateLocked(std::unordered_map<std::string, const T*>& Registry, std::string_view Name)
	{
		if (!bInitialized || !DeferredDestroy) return false;
		const auto It = std::find_if(Registry.begin(), Registry.end(),
			[Name](const auto& Pair) { return Pair.first == Name; });
		if (It == Registry.end()) return false;
		// Reserve before removing the caller-owned template or any of its jobs.
		ShaderMap.ReserveRetirements(*DeferredDestroy);
		Registry.erase(It);
		InvalidateRemovedTemplatesLocked();
		return true;
	}

	void EnqueueMissingPermutationsLocked()
	{
		if (!bInitialized) return;
		for (FMaterialRecord& M : Materials)
		{
			if (M.bAlive)
			{
				EnqueueMaterialPermutationsLocked(M, false);
				for (auto Index : M.InstanceSlots)
				{
					auto& Inst = Instances[Index];
					EnqueueInstanceOverridesLocked(Inst.StaticSwitchHash, Inst.ResolvedStaticSwitches, Inst.OverrideJobs, M);
				}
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

		// Uniform defaults and names do not affect the IR hash. Require an actual binding
		// to this job, since two such masters can still select different pass layouts.
		const auto PermKey = MakePermKey(Job->VertexFactoryName, Job->PassName);
		const auto Bound = [&](const auto& Bindings)
		{
			auto It = Bindings.find(PermKey);
			return It != Bindings.end() && It->second == JobIndex;
		};
		const FMaterialRecord* OwnerMaster = nullptr;
		for (const FMaterialRecord& M : Materials)
		{
			if (!M.bAlive || M.IrHash != Job->Key.MaterialIrHash) continue;
			if (Bound(M.ActiveJobs) || M.PrewarmedJobs.contains(JobIndex)
				|| std::any_of(M.InstanceSlots.begin(), M.InstanceSlots.end(),
					[&](auto Slot) { return Bound(Instances[Slot].OverrideJobs); }))
			{
				OwnerMaster = &M;
				break;
			}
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

		const auto& PassBindings = Job->Bindings;
		OutAnchors = BuildCodeBlockAnchors(OwnerMaster->Asset);
		OutSources.clear();
		for (const EShaderStageType Stage : Job->RequiredStages)
		{
			FMaterialEmitContext Ctx{};
			BuildMaterialEmitContext(OwnerMaster->Asset, OwnerMaster->Analysis, OwnerMaster->Layout,
				*VfIt->second, *ModIt->second, PassBindings, Switches, Stage, Ctx);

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

	void HarvestResultsLocked(IRHI* Rhi)
	{
		while (!CompletedResults.empty() && CompletedResults.front().bComplete.load(std::memory_order_acquire))
		{
			auto& Result = CompletedResults.front();
			if (Result.SessionGeneration == SessionGeneration) ApplyCompileResultLocked(Result);
			CompletedResults.pop_front();
		}
		while (!CompletedPsoResults.empty() && CompletedPsoResults.front().bComplete.load(std::memory_order_acquire))
		{
			ApplyPsoBuildResultLocked(CompletedPsoResults.front(), Rhi);
			CompletedPsoResults.pop_front();
		}
	}

	static bool ValidStages(std::span<const EShaderStageType> Stages) noexcept
	{
		using Stage = EShaderStageType;
		if (Stages.size() == 1) return Stages[0] == Stage::Vertex || Stages[0] == Stage::Compute;
		return Stages.size() == 2 && ((Stages[0] == Stage::Vertex && Stages[1] == Stage::Fragment)
			|| (Stages[1] == Stage::Vertex && Stages[0] == Stage::Fragment));
	}

	// Only a depth-only pipeline may omit its fragment stage. A generated
	// fallback must never make an incompatible pass appear to support color.
	static bool StagesMatchPipeline(std::span<const EShaderStageType> Stages,
		bool bCompute, const FMaterialPipelineTargetDesc& Target) noexcept
	{
		if (!ValidStages(Stages)) return false;
		if (bCompute) return Stages.front() == EShaderStageType::Compute;
		return Target.DepthCompareOp <= ERHICompareOp::Never
			&& (Stages.size() == 2 || (Stages.front() == EShaderStageType::Vertex && !Target.Targets.ColorAttachmentCount));
	}

	bool LoadCachedStagesLocked(FMaterialShaderJob& Job)
	{
		if (CompilerIdentity.empty()) return false;
		for (const EShaderStageType Stage : Job.RequiredStages)
		{
			auto& Words = Stage == EShaderStageType::Vertex ? Job.VertexSpirv
				: Stage == EShaderStageType::Fragment ? Job.FragmentSpirv : Job.ComputeSpirv;
			if (!Ddc.Load(Job.Key.ComputeStageDdcKey(static_cast<std::uint8_t>(Stage)), Words)) return false;
		}
		if (!Job.HasAllStages()) return false;
		Job.Diagnostic.bSuccess = true;
		Job.State = EMaterialShaderJobState::Ready;
		return true;
	}

	void DispatchCompileLocked(std::size_t Index, FMaterialShaderJob& Job)
	{
		std::vector<FCodeBlockLineAnchor> Anchors;
		std::vector<std::pair<EShaderStageType, std::string>> Sources;
		if (!EmitJobSourcesLocked(Index, Sources, Anchors, Job.Diagnostic))
		{
			Job.State = EMaterialShaderJobState::Failed;
			return;
		}
		auto& Result = CompletedResults.emplace_back();
		Result.JobIndex = Index;
		Result.SessionGeneration = SessionGeneration;
		Job.State = EMaterialShaderJobState::Compiling;
		ShaderMap.RecordCompileAttempt();
		try
		{
			auto Compile = [this, &Result, Key = Job.Key, Name = Job.DebugName,
				Sources = std::move(Sources), Anchors = std::move(Anchors)]() noexcept
			{
				try
				{
					auto Compiler = Services->Acquire<IShaderCompiler>();
					if (!Compiler || Compiler->GetCacheIdentity() != CompilerIdentity)
					{
						Result.Diagnostic.Section = "Compiler";
						Result.Diagnostic.Message = "shader compiler unavailable or changed";
					}
					else
					{
						Result.bSuccess = true;
						for (const auto& [Stage, Source] : Sources)
						{
							auto& Words = Stage == EShaderStageType::Vertex ? Result.VertexSpirv
								: Stage == EShaderStageType::Fragment ? Result.FragmentSpirv : Result.ComputeSpirv;
							std::string Log;
							if (bStopping || !Compiler->CompileGlslStageToSpirvWithDiagnostics(
								Source, Stage, Name, Words, Log) || Words.size() < 5u || Words.front() != 0x07230203u)
							{
								Result.bSuccess = false;
								(void)MapCompilerDiagnostics(Anchors, Log, Name + MakeStageSuffix(Stage), Result.Diagnostic);
								break;
							}
							if (!CompilerIdentity.empty())
								Ddc.Store(Key.ComputeStageDdcKey(static_cast<std::uint8_t>(Stage)), Words);
						}
					}
				}
				catch (...) { Result.bSuccess = false; }
				Result.Diagnostic.bSuccess = Result.bSuccess;
				Result.bComplete.store(true, std::memory_order_release);
			};
			if (!Config.bEnableAsyncCompile) Compile();
			else if (!CompileServer.TryPost(std::move(Compile)))
				Result.bComplete.store(true, std::memory_order_release);
		}
		catch (...) { Result.bComplete.store(true, std::memory_order_release); }
	}

	void DispatchPsoLocked(const FPsoBuildKey& Key, FAsyncPsoBuildRequest&& Request)
	{
		// The caller retains the request until both allocations succeed. After
		// that even a rejected post has a completion node to settle its key.
		auto& Result = CompletedPsoResults.emplace_back();
		try
		{
			if (!InFlightPsoBuilds.insert(Key).second)
			{
				CompletedPsoResults.pop_back();
				return;
			}
		}
		catch (...)
		{
			CompletedPsoResults.pop_back();
			throw;
		}
		Result.JobIndex = Request.JobIndex;
		Result.SubKey = Request.SubKey;
		Result.SessionGeneration = Request.SessionGeneration;
		Result.bCompute = Request.bCompute;
		try
		{
			auto Build = [this, &Result, R = std::move(Request)]() mutable noexcept
			{
				try
				{
					auto Rhi = AcquireLiveRhi();
					if (Rhi && !bStopping)
					{
						if (R.bCompute)
						{
							R.ComputeDesc.ComputeShader = FRHIShaderBytecode::FromSpirV(R.ComputeSpirv);
							R.ComputeDesc.DebugName = R.DebugName;
							Result.ComputeHandle = Rhi->CreateComputePipeline(R.ComputeDesc);
						}
						else
						{
							R.GraphicsDesc.VertexShader = FRHIShaderBytecode::FromSpirV(R.VertexSpirv);
							R.GraphicsDesc.FragmentShader = R.FragmentSpirv.empty()
								? FRHIShaderBytecode{} : FRHIShaderBytecode::FromSpirV(R.FragmentSpirv);
							R.GraphicsDesc.VertexBindings = R.VertexBindings;
							R.GraphicsDesc.VertexAttributes = R.VertexAttributes;
							R.GraphicsDesc.DebugName = R.DebugName;
							Result.GraphicsHandle = Rhi->CreateGraphicsPipeline(R.GraphicsDesc);
						}
					}
				}
				catch (...) {} // Invalid handle settles the pending key and fails any waiting recipe.
				Result.bComplete.store(true, std::memory_order_release);
			};
			if (!Config.bEnableAsyncCompile && !bEnableAsyncPso) Build();
			else if (!PsoServer.TryPost(std::move(Build)))
				Result.bComplete.store(true, std::memory_order_release);
		}
		catch (...) { Result.bComplete.store(true, std::memory_order_release); }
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
		}
		else
		{
			Job->Diagnostic = std::move(Res.Diagnostic);
			Job->State      = EMaterialShaderJobState::Failed;
			Job->Diagnostic.bSuccess = false;
			// A failed diagnostic allocation must not replay this completion on
			// the next pump after the caller has already retried the job.
			try
			{
				if (Job->Diagnostic.Message.empty()) Job->Diagnostic.Message = "compile failed, canceled or rejected";
#if MAHO_WITH_LOGGING
				LogError("shader compile failed for " + Job->DebugName + " (" + Job->Diagnostic.Section
					+ ":" + std::to_string(Job->Diagnostic.Line) + "): " + Job->Diagnostic.Message);
#endif
			}
			catch (...) {}
		}
	}

	FRHIPipelineHandle CreateGraphicsPsoLocked(IRHI& Rhi, std::size_t JobIndex, std::uint64_t SubKey,
		const FRHIGraphicsPipelineDesc& Desc, bool bFallback = false)
	{
		const auto Created = Rhi.CreateGraphicsPipeline(Desc);
		if (!Created.IsValid()) return {};
		try { ShaderMap.StoreGraphicsPipeline(JobIndex, SubKey, Created, *DeferredDestroy, Rhi, bFallback); }
		catch (...)
		{
			// No recording or submission can reference this unpublished handle.
			Rhi.DestroyPipeline(Created);
			throw;
		}
		return Created;
	}

	FRHIPipelineHandle GetOrCreateFallbackGraphicsPipelineLocked(
		IRHI& Rhi, std::size_t JobIndex,
		const FMaterialRecord& Master,
		const IMaterialVertexFactory& VF,
		const IMaterialShadingModel& Model,
		const IMaterialPassTemplate& Pass,
		const FMaterialPipelineTargetDesc& TargetDesc,
		const FVertexInputLayout& VertexLayout,
		std::uint64_t SubKey)
	{
		const auto* Job = ShaderMap.FindJob(JobIndex);
		if (!Job || !Job->Bindings.IsValid(bBindless)
			|| !StagesMatchPipeline(Job->RequiredStages, false, TargetDesc)) return {};
		if (auto Cached = ShaderMap.FindGraphicsPipeline(JobIndex, SubKey, true); Cached.IsValid())
		{
			return Cached;
		}
		auto LocalCompiler = (Services != nullptr) ? Services->Acquire<IShaderCompiler>() : TServiceLease<IShaderCompiler>{};
		if (!LocalCompiler)
		{
			return {};
		}

		std::string VertSrc;
		std::string FragSrc;

		FMaterialEmitContext VertCtx{};
		BuildMaterialEmitContext(Master.Asset, Master.Analysis, Master.Layout,
			VF, Model, Job->Bindings, Job->StaticSwitches, EShaderStageType::Vertex, VertCtx);
		if (!Pass.EmitFallbackStageGlsl(EShaderStageType::Vertex, VertCtx, VertSrc))
		{
			VertSrc = "#version 460\nvoid main() { gl_Position = vec4(0.0, 0.0, 0.0, 1.0); }\n";
		}

		FMaterialEmitContext FragCtx{};
		BuildMaterialEmitContext(Master.Asset, Master.Analysis, Master.Layout,
			VF, Model, Job->Bindings, Job->StaticSwitches, EShaderStageType::Fragment, FragCtx);
		const std::uint32_t RtCount = TargetDesc.Targets.ColorAttachmentCount;
		if (RtCount > 0 && !Pass.EmitFallbackStageGlsl(EShaderStageType::Fragment, FragCtx, FragSrc))
		{
			FragSrc = "#version 460\n";
			std::string Writes;
			for (std::uint32_t I = 0; I < RtCount; ++I)
			{
				// A mixed MRT may contain IDs next to display colors. Keep the
				// checkerboard on floating outputs and write zero to each integer lane.
				const auto Format = TargetDesc.Targets.ColorFormats[I];
				const bool Integer = IsIntegerColorFormat(Format);
				const char* Type = Integer ? (Format == ERHIFormat::R32_UInt ? "uint" : "uvec2") : "vec4";
				const auto Index = std::to_string(I);
				const auto Name = "oFallbackColor" + Index;
				FragSrc += "layout(location = " + Index + ") out " + Type + " " + Name + ";\n";
				Writes += "    " + Name + " = ";
				Writes += Integer ? std::string(Type) + "(0u);\n" : "col;\n";
			}
			FragSrc += "void main() {\n"
					   "    ivec2 cell = ivec2(gl_FragCoord.xy) >> 4;\n"
					   "    float checker = float((cell.x ^ cell.y) & 1);\n"
					   "    vec4 col = vec4(mix(vec3(0.35), vec3(0.70), checker), 1.0);\n";
			FragSrc += Writes;
			FragSrc += "}\n";
		}

		FMaterialShaderJob FallbackJob{};
		FallbackJob.DebugName = "Material.Fallback";
		FallbackJob.Bindings.Layout = Job->Bindings.Layout;
		// Share fallback bytecode by the actual emitted text, not by the master/job.
		// A cold fallback remains synchronous because this call must return a usable PSO.
		auto CompileFallback = [&](const std::string& Source, EShaderStageType Stage, auto& Words)
		{
			FMaterialHasher Hasher;
			Hasher.AppendText("MahoMaterialFallbackV1");
			Hasher.AppendHash(EnvHash);
			Hasher.AppendU32(static_cast<std::uint32_t>(Stage));
			Hasher.AppendText(Source);
			const auto Key = Hasher.Finalize128();
			if (!CompilerIdentity.empty() && Ddc.Load(Key, Words)) return true;
			if (!LocalCompiler->CompileGlslStageToSpirv(Source, Stage, "Material.Fallback", Words))
				return false;
			if (!CompilerIdentity.empty()) Ddc.Store(Key, Words);
			return true;
		};
		if (LocalCompiler->GetCacheIdentity() != CompilerIdentity
			|| !CompileFallback(VertSrc, EShaderStageType::Vertex, FallbackJob.VertexSpirv)
			|| (RtCount > 0 && !CompileFallback(FragSrc, EShaderStageType::Fragment, FallbackJob.FragmentSpirv)))
			return {};

		const auto Desc = BuildGraphicsPipelineDesc(
			Master, Pass, TargetDesc, VertexLayout, FallbackJob);
		return CreateGraphicsPsoLocked(Rhi, JobIndex, SubKey, Desc, true);
	}

	// ── PSO Descriptor, Recording, Prewarm & Async PSO helpers (called under `Mutex`) ──────

	[[nodiscard]] static FRHIGraphicsPipelineDesc BuildGraphicsPipelineDesc(
		const FMaterialRecord& Master,
		const IMaterialPassTemplate& Pass,
		const FMaterialPipelineTargetDesc& TargetDesc,
		const FVertexInputLayout& VertexLayout,
		const FMaterialShaderJob& Job)
	{
		FRHIGraphicsPipelineDesc Desc{};
		if (TargetDesc.bUsePerAttachmentBlend)
		{
			Desc.ColorBlendModes = TargetDesc.ColorBlendModes;
		}
		else
		{
			Desc.ColorBlendModes.fill(TargetDesc.bOverrideBlend
				? TargetDesc.BlendMode : ToRHIBlendMode(Master.Asset.BlendMode));
		}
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
		Desc.DebugName                  = Job.DebugName;

		Pass.CustomizeGraphicsPipelineDesc(Master.Asset, TargetDesc, Desc);
		// Only the selected factory defines vertex input, including empty pulling layouts.
		Desc.VertexBindings = VertexLayout.Bindings;
		Desc.VertexAttributes = VertexLayout.Attributes;
		Desc.Targets = TargetDesc.Targets;
		Desc.NormalizeInactiveState();
		Desc.Layout = Job.Bindings.Layout;
		Desc.VertexShader = FRHIShaderBytecode::FromSpirV(Job.VertexSpirv);
		Desc.FragmentShader = Job.FragmentSpirv.empty() ? FRHIShaderBytecode{} : FRHIShaderBytecode::FromSpirV(Job.FragmentSpirv);
		return Desc;
	}

	[[nodiscard]] static FRHIComputePipelineDesc BuildComputePipelineDesc(
		const FMaterialShaderJob& Job) noexcept
	{
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeShader = FRHIShaderBytecode::FromSpirV(Job.ComputeSpirv);
		Desc.Layout = Job.Bindings.Layout;
		Desc.DebugName = Job.DebugName;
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
		const auto [It, Added] = RecordedPsoIds.insert(Id);
		if (!Added) return;
		try { RecordedPsoRecipes.push_back(std::move(Recipe)); }
		catch (...) { RecordedPsoIds.erase(It); throw; }
	}

	[[nodiscard]] FMaterialRecord* FindMaterialByRecipeLocked(
		const FMaterialPsoRecipe& Recipe, std::uint32_t& OutSlot) noexcept
	{
		FMaterialRecord* Found = nullptr;
		for (std::uint32_t I = 0; I < Materials.size(); ++I)
		{
			auto& Candidate = Materials[I];
			if (!Candidate.bAlive) continue;
			const bool Match = Recipe.MaterialGuid.IsValid() ? Candidate.Asset.Guid == Recipe.MaterialGuid
				: !Recipe.MaterialName.empty() ? Candidate.Asset.Name == Recipe.MaterialName
				: Recipe.MaterialIrHash.IsValid() && Candidate.IrHash == Recipe.MaterialIrHash;
			if (!Match) continue;
			if (Found) return nullptr; // Do not guess among duplicate identities.
			Found = &Candidate;
			OutSlot = I;
		}
		return Found;
	}

	static void CaptureGraphicsInputs(FAsyncPsoBuildRequest& Request, const FRHIGraphicsPipelineDesc& Desc,
		const FMaterialShaderJob& Job)
	{
		Request.VertexSpirv = Job.VertexSpirv;
		Request.FragmentSpirv = Job.FragmentSpirv;
		Request.VertexBindings.assign(Desc.VertexBindings.begin(), Desc.VertexBindings.end());
		Request.VertexAttributes.assign(Desc.VertexAttributes.begin(), Desc.VertexAttributes.end());
		Request.DebugName = Desc.DebugName;
		Request.GraphicsDesc = Desc;
		// Borrowed spans never cross the template lifetime boundary. The server rebinds
		// the descriptor to its owned storage after the last move.
		Request.GraphicsDesc.VertexBindings = {};
		Request.GraphicsDesc.VertexAttributes = {};
		Request.GraphicsDesc.VertexShader = {};
		Request.GraphicsDesc.FragmentShader = {};
		Request.GraphicsDesc.DebugName = {};
	}

	void EnqueueAsyncGraphicsPsoLocked(std::size_t JobIndex, std::uint64_t SubKey,
		const FRHIGraphicsPipelineDesc& Desc, const FMaterialShaderJob& Job)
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
		CaptureGraphicsInputs(Req, Desc, Job);
		PendingAsyncPsoRequests.push_back(std::move(Req));
	}

	void EnqueueAsyncComputePsoLocked(
		std::size_t JobIndex,
		std::uint64_t SubKey,
		const FMaterialShaderJob& Job)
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
		Req.ComputeSpirv      = Job.ComputeSpirv;
		Req.DebugName         = Job.DebugName;
		Req.ComputeDesc       = BuildComputePipelineDesc(Job);
		Req.ComputeDesc.ComputeShader = {};
		Req.ComputeDesc.DebugName = {};
		PendingAsyncPsoRequests.push_back(std::move(Req));
	}

	void DispatchPsoBuildsLocked(IRHI* RhiPtr)
	{
		const std::uint32_t PsoBudget = (Config.MaxPsoCreatesPerPump == 0u)
			? std::numeric_limits<std::uint32_t>::max()
			: Config.MaxPsoCreatesPerPump;
		std::uint32_t Dispatched = 0;

		// 1. Drain any runtime async PSO build requests queued by `Get*Pipeline`.
		while (!PendingAsyncPsoRequests.empty() && Dispatched < PsoBudget)
		{
			auto& Req = PendingAsyncPsoRequests.front();
			const FPsoBuildKey BuildKey{ Req.JobIndex, Req.SubKey, Req.bCompute };
			if (RhiPtr && !InFlightPsoBuilds.contains(BuildKey)
				&& !(Req.bCompute ? ShaderMap.HasComputePipeline(Req.JobIndex, Req.SubKey)
				                  : ShaderMap.HasGraphicsPipeline(Req.JobIndex, Req.SubKey)))
			{
				DispatchPsoLocked(BuildKey, std::move(Req));
				++Dispatched;
			}
			PendingAsyncPsoRequests.pop_front();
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


			FAsyncPsoBuildRequest Req{};
			Req.JobIndex          = Entry.JobIndex;
			Req.SubKey            = Entry.SubKey;
			Req.SessionGeneration = SessionGeneration;
			Req.bCompute          = Entry.bCompute;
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
				Req.ComputeDesc  = BuildComputePipelineDesc(*Job);
				Req.ComputeDesc.ComputeShader = {};
				Req.ComputeDesc.DebugName = {};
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
				const auto Desc = BuildGraphicsPipelineDesc(
					*Master, *PassIt->second, Entry.TargetDesc, VertexLayout, *Job);
				CaptureGraphicsInputs(Req, Desc, *Job);
			}

			// Dispatch each prepared recipe immediately. Failure preparing the
			// next one cannot strand earlier recipes without a submitted build.
			DispatchPsoLocked(BuildKey, std::move(Req));
			Entry.State = EPrewarmEntryState::WaitingForPso;
			++Dispatched;
		}

		PrewarmProgress.bActive = (PrewarmProgress.Completed < PrewarmProgress.Total);
	}

	void ApplyPsoBuildResultLocked(FAsyncPsoBuildResult& Res, IRHI* RhiPtr)
	{
		const FPsoBuildKey BuildKey{ Res.JobIndex, Res.SubKey, Res.bCompute };
		const bool bValid = Res.bCompute ? Res.ComputeHandle.IsValid() : Res.GraphicsHandle.IsValid();
		const bool bCurrent = Res.SessionGeneration == SessionGeneration && ShaderMap.FindJob(Res.JobIndex);

		bool bStored = false;
		if (bValid && RhiPtr != nullptr)
		{
			const bool bAlreadyCached = Res.bCompute
				? ShaderMap.HasComputePipeline(Res.JobIndex, Res.SubKey)
				: ShaderMap.HasGraphicsPipeline(Res.JobIndex, Res.SubKey);
			if (!bCurrent || bAlreadyCached)
			{
				const std::uint64_t Epoch = RhiPtr->GetCurrentFrameEpoch();
				if (Res.bCompute) DeferredDestroy->EnqueueComputePipeline(Res.ComputeHandle, Epoch, *RhiPtr);
				else              DeferredDestroy->EnqueuePipeline(Res.GraphicsHandle, Epoch, *RhiPtr);
			}
			else
			{
				if (Res.bCompute) ShaderMap.StoreComputePipeline(Res.JobIndex, Res.SubKey, Res.ComputeHandle);
				else ShaderMap.StoreGraphicsPipeline(Res.JobIndex, Res.SubKey, Res.GraphicsHandle, *DeferredDestroy, *RhiPtr);
				++AsyncPsoBuildsCount;
			}
			bStored = bCurrent;
		}

		// Until storage or retirement succeeds the result node owns the handle.
		// An allocation failure leaves it and its key intact for the next pump.
		InFlightPsoBuilds.erase(BuildKey);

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
	bool                          bReflectionRollbackFailed = false;
	bool                          bReflectDiscovered = false;
	FModuleManager*               Modules = nullptr;
	std::thread::id               ModuleThread{};
	TServiceLease<IReflectRegistry> HostReflect;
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
	std::uint32_t                 NextHandleGeneration = 1;
	std::uint32_t                 AsyncPsoBuildsCount = 0;
	FMaterialHash128              EnvHash{};
	FMaterialServiceConfig        Config{};

	std::string CompilerIdentity;
	FThreadedServer CompileServer{ "MaterialCompile" };
	FThreadedServer PsoServer{ "MaterialPSO" };

	// Stable nodes allocated by the driver before dispatch. Workers never allocate to
	// publish completion, and never contend with Shutdown or Pump for the service lock.
	std::list<FAsyncCompileResult> CompletedResults;
	std::list<FAsyncPsoBuildResult> CompletedPsoResults;

	FMaterialCodec             Codec;
	FMaterialParamBuffer       ParamBuffer;
	FMaterialDdc               Ddc;
	FMaterialShaderMapRegistry ShaderMap;
	std::optional<FRHIDeferredDestroyQueue> DeferredDestroy;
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
	std::deque<FAsyncPsoBuildRequest>                           PendingAsyncPsoRequests;
	std::unordered_set<FPsoBuildKey, FPsoBuildKeyHasher>        InFlightPsoBuilds;
};

} // namespace

} // namespace Maho::MaterialDetail

// Material declares only Log as a hard runtime dependency; RHI, ShaderCompiler, VFS, Reflect, Archive
// are optional and acquired at runtime via TServiceLease so CPU-only cooks / tests need zero GPU plugins.
static constexpr const char* KMaterialDependencies[] = { "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::MaterialDetail::FMaterialModule, "Material", KMaterialDependencies)
