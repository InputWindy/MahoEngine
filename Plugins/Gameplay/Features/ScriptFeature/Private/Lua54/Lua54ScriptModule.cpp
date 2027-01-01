// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Default Lua 5.4.7 backend implementation for the language-agnostic `Script` module.
///
/// Design & safety guarantees (R0-1 / R0-3 / R1):
///   - Lua 5.4 headers stay strictly PRIVATE to this translation unit.
///   - Every Lua heap allocation routes through `Maho::FMemory::Malloc / Free` with per-VM
///     accounting and optional hard byte ceilings (`MaxMemoryBytes`).
///   - Strict sandbox mode removes `io`, `os.execute/remove/rename/tmpname/getenv/exit/setlocale`,
///     `debug`, `dofile`, `loadfile`, and native `package.loadlib` / C searchers.
///   - Module resolution routes through caller `SourceLoader` first, then `IVFS` (when installed),
///     and supports `ReloadModule()` for development hot-reload.
///   - Live `IReflectRegistry` bridge exposes C++ reflected structs/fields (`Bool`, `Int*`, `UInt*`,
///     `Float/Double`, `String`, `Vec2/3/4`, `Guid`, `Enum`, `Struct`, `Array`) via userdata proxies
///     with explicit detachment (`DetachReflectedProxy`).
///   - Instruction quota hooks prevent runaway loops without spawning private threads.
///   - No C++ exceptions cross Lua C API or `IScriptVM` boundaries.
#include <Script/IScript.h>

#include <Core/Memory/Memory.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Reflect/IReflect.h>
#include <VFS/IVFS.h>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

using namespace Maho;

constexpr const char* KVmRegistryKey            = "__maho_lua54_vm_ptr";
constexpr const char* KBytesMetatableName       = "Maho.ScriptBytes";
constexpr const char* KReflectedMetatableName   = "Maho.ReflectedProxy";
constexpr const char* KHostFnMetatableName      = "Maho.HostFunction";
constexpr const char* KInstructionAbortMarker   = "__MAHO_INSTRUCTION_LIMIT__";
constexpr const char* KMemoryAbortMarker        = "not enough memory";
constexpr int         KMaxMarshallingDepth      = 32;

// ── Static Backend Info ──────────────────────────────────────────────────────────────────────────

const FScriptBackendInfo& GetLua54BackendInfo() noexcept
{
    static const FScriptBackendInfo Info = []()
    {
        FScriptBackendInfo B;
        B.Language         = "Lua";
        B.BackendName      = "Lua54";
        B.LanguageVersion  = "5.4.7";
        B.DefaultExtension = ".lua";
        B.Capabilities     = EScriptCapability::EvalSource
                           | EScriptCapability::PrecompileBytecode
                           | EScriptCapability::ExecuteBytecode
                           | EScriptCapability::HotReload
                           | EScriptCapability::Sandboxing
                           | EScriptCapability::InstructionLimit
                           | EScriptCapability::MemoryLimit
                           | EScriptCapability::MultiVM
                           | EScriptCapability::IncrementalGC
                           | EScriptCapability::ReflectBridge
                           | EScriptCapability::HostFunctions;
        return B;
    }();
    return Info;
}

// ── Helpers ──────────────────────────────────────────────────────────────────────────────────────

std::vector<std::string_view> SplitDottedPath(std::string_view Path)
{
    std::vector<std::string_view> Parts;
    std::size_t Start = 0;
    while (Start <= Path.size())
    {
        const std::size_t Dot = Path.find('.', Start);
        const std::string_view Seg = (Dot == std::string_view::npos)
            ? Path.substr(Start)
            : Path.substr(Start, Dot - Start);
        if (!Seg.empty())
        {
            Parts.push_back(Seg);
        }
        if (Dot == std::string_view::npos)
        {
            break;
        }
        Start = Dot + 1;
    }
    return Parts;
}

std::string NormalizeSearchDir(std::string_view Dir)
{
    std::string Out(Dir);
    while (Out.size() > 1 && Out.back() == '/')
    {
        Out.pop_back();
    }
    if (Out.empty())
    {
        return "/";
    }
    if (Out.front() != '/')
    {
        Out.insert(Out.begin(), '/');
    }
    return Out;
}

std::string ReplaceDotsWithSlashes(std::string_view ModuleName)
{
    std::string Out(ModuleName);
    for (char& C : Out)
    {
        if (C == '.')
        {
            C = '/';
        }
    }
    return Out;
}

// ── Custom FMemory Lua Allocator ─────────────────────────────────────────────────────────────────

struct FLuaAllocatorState
{
    std::atomic<std::size_t>   CurrentBytes{ 0 };
    std::atomic<std::size_t>   PeakBytes{ 0 };
    std::atomic<std::size_t>   LimitBytes{ 0 };
    std::atomic<std::uint64_t> AllocCount{ 0 };
    std::atomic<std::uint64_t> FreeCount{ 0 };
    std::atomic<std::uint64_t> FailedAllocCount{ 0 };
    std::atomic<bool>          bLimitHit{ false };

    static void* Alloc(void* Ud, void* Ptr, std::size_t OSize, std::size_t NSize) noexcept
    {
        auto* State = static_cast<FLuaAllocatorState*>(Ud);
        // Per Lua manual: when Ptr == nullptr, OSize encodes the Lua object type tag, NOT old size.
        const std::size_t OldBytes = (Ptr != nullptr) ? OSize : 0u;

        if (NSize == 0u)
        {
            if (Ptr != nullptr)
            {
                FMemory::Free(Ptr, OldBytes, FMemory::DefaultAlignment);
                State->FreeCount.fetch_add(1u, std::memory_order_relaxed);
                State->CurrentBytes.fetch_sub(OldBytes, std::memory_order_relaxed);
            }
            return nullptr;
        }

        const std::size_t Limit = State->LimitBytes.load(std::memory_order_relaxed);
        const std::size_t Cur   = State->CurrentBytes.load(std::memory_order_relaxed);
        if (Limit > 0u)
        {
            const std::size_t Projected = (NSize >= OldBytes)
                ? (Cur + (NSize - OldBytes))
                : (Cur - (OldBytes - NSize));
            if (Projected > Limit)
            {
                State->FailedAllocCount.fetch_add(1u, std::memory_order_relaxed);
                State->bLimitHit.store(true, std::memory_order_relaxed);
                return nullptr;
            }
        }

        void* NewPtr = FMemory::Malloc(NSize, FMemory::DefaultAlignment);
        if (!NewPtr)
        {
            State->FailedAllocCount.fetch_add(1u, std::memory_order_relaxed);
            return nullptr;
        }

        if (Ptr != nullptr)
        {
            const std::size_t CopyBytes = (std::min)(OldBytes, NSize);
            if (CopyBytes > 0u)
            {
                std::memcpy(NewPtr, Ptr, CopyBytes);
            }
            FMemory::Free(Ptr, OldBytes, FMemory::DefaultAlignment);
            State->FreeCount.fetch_add(1u, std::memory_order_relaxed);
        }

        State->AllocCount.fetch_add(1u, std::memory_order_relaxed);
        std::size_t After = 0;
        if (NSize >= OldBytes)
        {
            After = State->CurrentBytes.fetch_add(NSize - OldBytes, std::memory_order_relaxed) + (NSize - OldBytes);
        }
        else
        {
            After = State->CurrentBytes.fetch_sub(OldBytes - NSize, std::memory_order_relaxed) - (OldBytes - NSize);
        }

        std::size_t PrevPeak = State->PeakBytes.load(std::memory_order_relaxed);
        while (After > PrevPeak && !State->PeakBytes.compare_exchange_weak(
                   PrevPeak, After, std::memory_order_relaxed, std::memory_order_relaxed))
        {
        }
        return NewPtr;
    }
};

// ── Userdata Payloads ────────────────────────────────────────────────────────────────────────────

struct FLuaBytesUserdata
{
    FScriptBytes* Data = nullptr;
};

struct FLuaReflectedProxyState
{
    const void*                               TypeId      = nullptr;
    std::string                               TypeName;
    void*                                     InstancePtr = nullptr;
    bool                                      bReadOnly   = false;
    bool                                      bDetached   = false;
    std::shared_ptr<FLuaReflectedProxyState>  ParentState;

    [[nodiscard]] bool IsDetached() const noexcept
    {
        if (bDetached || !InstancePtr)
        {
            return true;
        }
        return ParentState && ParentState->IsDetached();
    }
};

struct FLuaReflectedUserdata
{
    std::shared_ptr<FLuaReflectedProxyState>* SharedState = nullptr;
};

struct FLuaHostFnSlot
{
    std::string         Namespace;
    std::string         Name;
    FScriptHostFunction Callback;
    bool                bActive = true;
};

struct FLuaHostFnUserdata
{
    std::shared_ptr<FLuaHostFnSlot>* Slot = nullptr;
};

// ── Lua 5.4 VM Implementation ────────────────────────────────────────────────────────────────────

class FLua54VM final : public IScriptVM
{
public:
    FLua54VM(std::uint64_t InVmId,
             const FScriptVMDesc& InDesc,
             const FServiceRegistry* InServices,
             std::atomic<std::size_t>* InActiveCount)
        : VmId(InVmId)
        , Desc(InDesc)
        , Services(InServices)
        , ActiveCount(InActiveCount)
    {
        AllocState.LimitBytes.store(InDesc.MaxMemoryBytes, std::memory_order_relaxed);
        InstructionLimit = InDesc.MaxInstructionsPerCall;
    }

    ~FLua54VM() override
    {
        Shutdown();
    }

    TScriptResult<void> Initialize()
    {
        // Note: initial VM creation should succeed even if MaxMemoryBytes is tight for user allocations;
        // enforce MaxMemoryBytes from the very beginning so callers can also test tight ceilings.
        L = lua_newstate(&FLuaAllocatorState::Alloc, &AllocState);
        if (!L)
        {
            return TScriptResult<void>::Fail(
                AllocState.bLimitHit.load() ? EScriptErrorCode::MemoryLimitExceeded : EScriptErrorCode::InternalError,
                "Failed to allocate Lua 5.4 VM state");
        }

        // Store VM pointer in Lua registry for C callbacks.
        lua_pushlightuserdata(L, this);
        lua_setfield(L, LUA_REGISTRYINDEX, KVmRegistryKey);

        // Register custom metatables.
        RegisterBytesMetatable();
        RegisterReflectedMetatable();
        RegisterHostFnMetatable();

        // Open standard libraries according to sandbox mode.
        OpenLibraries();

        // Redirect `print` to PrintSink / ILog.
        lua_pushlightuserdata(L, this);
        lua_pushcclosure(L, &FLua54VM::LuaPrint, 1);
        lua_setglobal(L, "print");

        // Install VFS / SourceLoader searcher for `require()`.
        InstallModuleSearcher();

        if (ActiveCount)
        {
            ActiveCount->fetch_add(1u, std::memory_order_relaxed);
        }
        return TScriptResult<void>::Ok();
    }

    void Shutdown() noexcept
    {
        if (!L)
        {
            return;
        }
        // Detach all reflected proxies & invalidate host slots first.
        for (auto& [HandleId, Proxy] : ReflectedProxies)
        {
            if (Proxy)
            {
                Proxy->bDetached   = true;
                Proxy->InstancePtr = nullptr;
            }
        }
        ReflectedProxies.clear();

        for (auto& [Key, Slot] : HostFunctions)
        {
            if (Slot)
            {
                Slot->bActive  = false;
                Slot->Callback = nullptr;
            }
        }
        HostFunctions.clear();

        ObjectHandles.clear();
        FunctionHandles.clear();

        lua_close(L);
        L = nullptr;

        if (ActiveCount)
        {
            ActiveCount->fetch_sub(1u, std::memory_order_relaxed);
        }
    }

    // ── IScriptVM Identity ───────────────────────────────────────────────────────────────────────

    std::uint64_t GetId() const noexcept override { return VmId; }
    std::string_view GetName() const noexcept override { return Desc.Name; }
    const FScriptBackendInfo& GetBackendInfo() const noexcept override { return GetLua54BackendInfo(); }

    // ── Execution, Compilation & Modules ─────────────────────────────────────────────────────────

    TScriptResult<FScriptValue> ExecuteSource(
        std::string_view Source, std::string_view ChunkName) override
    {
        if (!L)
        {
            return TScriptResult<FScriptValue>::Fail(EScriptErrorCode::VmDisposed, "VM is disposed");
        }
        FStackGuard Guard(L);
        AllocState.bLimitHit.store(false, std::memory_order_relaxed);
        bInstructionLimitTriggered = false;
        const std::string ChunkLabel = FormatChunkName(ChunkName);
        const int LoadStatus = luaL_loadbufferx(L, Source.data(), Source.size(), ChunkLabel.c_str(), "t");
        if (LoadStatus != LUA_OK)
        {
            return MakeErrorFromStack<FScriptValue>(LoadStatus, ChunkName);
        }
        return ProtectedCall(0, 1, ChunkName);
    }

    TScriptResult<FScriptBytecode> CompileSource(
        std::string_view Source, std::string_view ChunkName, bool bStripDebugInfo) override
    {
        if (!L)
        {
            return TScriptResult<FScriptBytecode>::Fail(EScriptErrorCode::VmDisposed, "VM is disposed");
        }
        FStackGuard Guard(L);
        AllocState.bLimitHit.store(false, std::memory_order_relaxed);
        bInstructionLimitTriggered = false;
        const std::string ChunkLabel = FormatChunkName(ChunkName);
        const int LoadStatus = luaL_loadbufferx(L, Source.data(), Source.size(), ChunkLabel.c_str(), "t");
        if (LoadStatus != LUA_OK)
        {
            return MakeErrorFromStack<FScriptBytecode>(LoadStatus, ChunkName);
        }

        FScriptBytecode Out;
        Out.BackendName     = GetLua54BackendInfo().BackendName;
        Out.LanguageVersion = GetLua54BackendInfo().LanguageVersion;

        const int DumpStatus = lua_dump(
            L,
            [](lua_State*, const void* Data, std::size_t Size, void* Ud) -> int
            {
                auto* Vec = static_cast<std::vector<std::byte>*>(Ud);
                const auto* Bytes = static_cast<const std::byte*>(Data);
                Vec->insert(Vec->end(), Bytes, Bytes + Size);
                return 0;
            },
            &Out.Bytes,
            bStripDebugInfo ? 1 : 0);

        if (DumpStatus != 0)
        {
            return TScriptResult<FScriptBytecode>::Fail(
                EScriptErrorCode::InternalError, "lua_dump failed", std::string(ChunkName));
        }
        return TScriptResult<FScriptBytecode>::Ok(std::move(Out));
    }

    TScriptResult<FScriptValue> ExecuteBytecode(
        std::span<const std::byte> Bytecode, std::string_view ChunkName) override
    {
        if (!L)
        {
            return TScriptResult<FScriptValue>::Fail(EScriptErrorCode::VmDisposed, "VM is disposed");
        }
        if (Bytecode.empty())
        {
            return TScriptResult<FScriptValue>::Fail(
                EScriptErrorCode::InvalidArgument, "Bytecode buffer is empty", std::string(ChunkName));
        }
        FStackGuard Guard(L);
        const std::string ChunkLabel = FormatChunkName(ChunkName);
        const int LoadStatus = luaL_loadbufferx(
            L,
            reinterpret_cast<const char*>(Bytecode.data()),
            Bytecode.size(),
            ChunkLabel.c_str(),
            "b");
        if (LoadStatus != LUA_OK)
        {
            return MakeErrorFromStack<FScriptValue>(LoadStatus, ChunkName);
        }
        return ProtectedCall(0, 1, ChunkName);
    }

    TScriptResult<FScriptValue> LoadModule(std::string_view ModuleName) override
    {
        return RequireModule(ModuleName, false);
    }

    TScriptResult<FScriptValue> ReloadModule(std::string_view ModuleName) override
    {
        return RequireModule(ModuleName, true);
    }

    // ── Globals, Calls & Objects ─────────────────────────────────────────────────────────────────

    TScriptResult<void> SetGlobal(std::string_view Name, const FScriptValue& Value) override
    {
        if (!L)
        {
            return TScriptResult<void>::Fail(EScriptErrorCode::VmDisposed, "VM is disposed");
        }
        if (Name.empty())
        {
            return TScriptResult<void>::Fail(EScriptErrorCode::InvalidArgument, "Global name is empty");
        }
        FStackGuard Guard(L);
        std::string Err;
        if (!PushValue(Value, Err))
        {
            return TScriptResult<void>::Fail(EScriptErrorCode::InvalidHandle, std::move(Err));
        }
        lua_pushglobaltable(L);
        lua_pushlstring(L, Name.data(), Name.size());
        lua_pushvalue(L, -3);
        lua_settable(L, -3);
        return TScriptResult<void>::Ok();
    }

    TScriptResult<FScriptValue> GetGlobal(std::string_view Name) override
    {
        if (!L)
        {
            return TScriptResult<FScriptValue>::Fail(EScriptErrorCode::VmDisposed, "VM is disposed");
        }
        if (Name.empty())
        {
            return TScriptResult<FScriptValue>::Fail(EScriptErrorCode::InvalidArgument, "Global name is empty");
        }
        FStackGuard Guard(L);
        if (!lua_checkstack(L, 3))
        {
            return TScriptResult<FScriptValue>::Fail(EScriptErrorCode::MemoryLimitExceeded, "Global read stack");
        }
        lua_pushcfunction(L, &LuaReadGlobal);
        lua_pushlightuserdata(L, &Name);
        return ProtectedCall(1, 1, Name);
    }

    TScriptResult<FScriptValue> CallFunction(
        std::string_view NamespaceOrModule,
        std::string_view FunctionName,
        const std::vector<FScriptValue>& Args) override
    {
        if (!L)
        {
            return TScriptResult<FScriptValue>::Fail(EScriptErrorCode::VmDisposed, "VM is disposed");
        }
        if (FunctionName.empty())
        {
            return TScriptResult<FScriptValue>::Fail(
                EScriptErrorCode::InvalidArgument, "Function name must not be empty");
        }
        FStackGuard Guard(L);

        if (!PushNamespaceTable(NamespaceOrModule, /*bCreateIfMissing=*/false))
        {
            // Also check `package.loaded[NamespaceOrModule]` so modules returned via `require` work directly.
            bool bFoundInLoaded = false;
            if (!NamespaceOrModule.empty())
            {
                lua_getglobal(L, "package");
                if (lua_istable(L, -1))
                {
                    lua_getfield(L, -1, "loaded");
                    if (lua_istable(L, -1))
                    {
                        lua_pushlstring(L, NamespaceOrModule.data(), NamespaceOrModule.size());
                        lua_gettable(L, -2);
                        if (lua_istable(L, -1))
                        {
                            lua_remove(L, -2); // remove package.loaded
                            lua_remove(L, -2); // remove package
                            bFoundInLoaded = true;
                        }
                        else
                        {
                            lua_pop(L, 3);
                        }
                    }
                    else
                    {
                        lua_pop(L, 2);
                    }
                }
                else
                {
                    lua_pop(L, 1);
                }
            }
            if (!bFoundInLoaded)
            {
                return TScriptResult<FScriptValue>::Fail(
                    EScriptErrorCode::FunctionNotFound,
                    "Namespace or module not found: " + std::string(NamespaceOrModule));
            }
        }

        lua_pushlstring(L, FunctionName.data(), FunctionName.size());
        lua_gettable(L, -2);
        lua_remove(L, -2); // remove container table

        if (!lua_isfunction(L, -1))
        {
            return TScriptResult<FScriptValue>::Fail(
                EScriptErrorCode::FunctionNotFound,
                "Function not found: " + std::string(FunctionName));
        }

        std::string Err;
        for (const FScriptValue& Arg : Args)
        {
            if (!PushValue(Arg, Err))
            {
                return TScriptResult<FScriptValue>::Fail(EScriptErrorCode::InvalidHandle, std::move(Err));
            }
        }
        return ProtectedCall(static_cast<int>(Args.size()), 1, FunctionName);
    }

    TScriptResult<FScriptValue> Invoke(
        FScriptFunctionRef Function, const std::vector<FScriptValue>& Args) override
    {
        if (!L)
        {
            return TScriptResult<FScriptValue>::Fail(EScriptErrorCode::VmDisposed, "VM is disposed");
        }
        FStackGuard Guard(L);
        if (!PushFunctionHandle(Function))
        {
            return TScriptResult<FScriptValue>::Fail(
                EScriptErrorCode::InvalidHandle, "Invalid or released FScriptFunctionRef");
        }
        std::string Err;
        for (const FScriptValue& Arg : Args)
        {
            if (!PushValue(Arg, Err))
            {
                return TScriptResult<FScriptValue>::Fail(EScriptErrorCode::InvalidHandle, std::move(Err));
            }
        }
        return ProtectedCall(static_cast<int>(Args.size()), 1, "<function>");
    }

    TScriptResult<FScriptValue> InvokeMethod(
        FScriptObjectRef Object,
        std::string_view MethodName,
        const std::vector<FScriptValue>& Args) override
    {
        if (!L)
        {
            return TScriptResult<FScriptValue>::Fail(EScriptErrorCode::VmDisposed, "VM is disposed");
        }
        if (MethodName.empty())
        {
            return TScriptResult<FScriptValue>::Fail(
                EScriptErrorCode::InvalidArgument, "Method name must not be empty");
        }
        FStackGuard Guard(L);
        if (!PushObjectHandle(Object))
        {
            return TScriptResult<FScriptValue>::Fail(
                EScriptErrorCode::InvalidHandle, "Invalid or released FScriptObjectRef");
        }

        const int SelfIdx = lua_gettop(L);
        lua_pushlstring(L, MethodName.data(), MethodName.size());
        lua_gettable(L, SelfIdx); // may invoke __index
        if (!lua_isfunction(L, -1))
        {
            return TScriptResult<FScriptValue>::Fail(
                EScriptErrorCode::FunctionNotFound,
                "Method not found on object: " + std::string(MethodName));
        }

        // Pass `self` as first argument (`obj:method(args...)`).
        lua_pushvalue(L, SelfIdx);
        std::string Err;
        for (const FScriptValue& Arg : Args)
        {
            if (!PushValue(Arg, Err))
            {
                return TScriptResult<FScriptValue>::Fail(EScriptErrorCode::InvalidHandle, std::move(Err));
            }
        }
        return ProtectedCall(static_cast<int>(Args.size()) + 1, 1, MethodName);
    }

    TScriptResult<FScriptValue> GetProperty(
        FScriptObjectRef Object, std::string_view PropertyName) override
    {
        if (!L)
        {
            return TScriptResult<FScriptValue>::Fail(EScriptErrorCode::VmDisposed, "VM is disposed");
        }
        if (PropertyName.empty())
        {
            return TScriptResult<FScriptValue>::Fail(
                EScriptErrorCode::InvalidArgument, "Property name must not be empty");
        }
        FStackGuard Guard(L);
        if (!PushObjectHandle(Object))
        {
            return TScriptResult<FScriptValue>::Fail(
                EScriptErrorCode::InvalidHandle, "Invalid or released FScriptObjectRef");
        }

        // Use a small protected C helper so metamethod errors (e.g. detached reflected proxy) do not panic.
        lua_pushcfunction(L, &FLua54VM::LuaSafeGetField);
        lua_pushvalue(L, -2);
        lua_pushlstring(L, PropertyName.data(), PropertyName.size());
        return ProtectedCall(2, 1, PropertyName);
    }

    TScriptResult<void> SetProperty(
        FScriptObjectRef Object, std::string_view PropertyName, const FScriptValue& Value) override
    {
        if (!L)
        {
            return TScriptResult<void>::Fail(EScriptErrorCode::VmDisposed, "VM is disposed");
        }
        if (PropertyName.empty())
        {
            return TScriptResult<void>::Fail(
                EScriptErrorCode::InvalidArgument, "Property name must not be empty");
        }
        FStackGuard Guard(L);
        if (!PushObjectHandle(Object))
        {
            return TScriptResult<void>::Fail(
                EScriptErrorCode::InvalidHandle, "Invalid or released FScriptObjectRef");
        }

        lua_pushcfunction(L, &FLua54VM::LuaSafeSetField);
        lua_pushvalue(L, -2);
        lua_pushlstring(L, PropertyName.data(), PropertyName.size());
        std::string Err;
        if (!PushValue(Value, Err))
        {
            return TScriptResult<void>::Fail(EScriptErrorCode::InvalidHandle, std::move(Err));
        }

        auto Res = ProtectedCall(3, 0, PropertyName);
        if (!Res)
        {
            return TScriptResult<void>::Fail(std::move(Res.Error));
        }
        return TScriptResult<void>::Ok();
    }

    void ReleaseObject(FScriptObjectRef Object) noexcept override
    {
        if (!L || Object.VmId != VmId || Object.Id == 0)
        {
            return;
        }
        auto It = ObjectHandles.find(Object.Id);
        if (It == ObjectHandles.end() || It->second.Generation != Object.Generation)
        {
            return;
        }
        luaL_unref(L, LUA_REGISTRYINDEX, It->second.RegistryRef);
        ObjectHandles.erase(It);
        ReflectedProxies.erase(Object.Id);
    }

    void ReleaseFunction(FScriptFunctionRef Function) noexcept override
    {
        if (!L || Function.VmId != VmId || Function.Id == 0)
        {
            return;
        }
        auto It = FunctionHandles.find(Function.Id);
        if (It == FunctionHandles.end() || It->second.Generation != Function.Generation)
        {
            return;
        }
        luaL_unref(L, LUA_REGISTRYINDEX, It->second.RegistryRef);
        FunctionHandles.erase(It);
    }

    // ── Host Bindings & Reflect Bridge ───────────────────────────────────────────────────────────

    TScriptResult<void> RegisterHostFunction(
        std::string_view Namespace, std::string_view FunctionName, FScriptHostFunction Callback) override
    {
        if (!L)
        {
            return TScriptResult<void>::Fail(EScriptErrorCode::VmDisposed, "VM is disposed");
        }
        if (FunctionName.empty() || !Callback)
        {
            return TScriptResult<void>::Fail(
                EScriptErrorCode::InvalidArgument, "Host function name and callback must be non-empty");
        }
        FStackGuard Guard(L);

        const std::string Key = std::string(Namespace) + "::" + std::string(FunctionName);
        if (auto It = HostFunctions.find(Key); It != HostFunctions.end() && It->second)
        {
            It->second->bActive  = false;
            It->second->Callback = nullptr;
        }

        auto Slot       = std::make_shared<FLuaHostFnSlot>();
        Slot->Namespace = std::string(Namespace);
        Slot->Name      = std::string(FunctionName);
        Slot->Callback  = std::move(Callback);
        Slot->bActive   = true;
        HostFunctions[Key] = Slot;

        if (!PushNamespaceTable(Namespace, /*bCreateIfMissing=*/true))
        {
            return TScriptResult<void>::Fail(
                EScriptErrorCode::TypeMismatch,
                "Cannot create namespace path (non-table segment): " + std::string(Namespace));
        }

        // Push userdata holding shared_ptr<FLuaHostFnSlot> as upvalue 1, VM* as upvalue 2.
        auto* Ud = static_cast<FLuaHostFnUserdata*>(lua_newuserdatauv(L, sizeof(FLuaHostFnUserdata), 0));
        Ud->Slot = new std::shared_ptr<FLuaHostFnSlot>(Slot);
        luaL_setmetatable(L, KHostFnMetatableName);
        lua_pushlightuserdata(L, this);
        lua_pushcclosure(L, &FLua54VM::LuaDispatchHostFunction, 2);

        lua_pushlstring(L, FunctionName.data(), FunctionName.size());
        lua_pushvalue(L, -2);
        lua_settable(L, -4);
        return TScriptResult<void>::Ok();
    }

    TScriptResult<void> UnregisterHostFunction(
        std::string_view Namespace, std::string_view FunctionName) override
    {
        if (!L)
        {
            return TScriptResult<void>::Fail(EScriptErrorCode::VmDisposed, "VM is disposed");
        }
        const std::string Key = std::string(Namespace) + "::" + std::string(FunctionName);
        auto It = HostFunctions.find(Key);
        if (It == HostFunctions.end())
        {
            return TScriptResult<void>::Fail(
                EScriptErrorCode::FunctionNotFound, "Host function not registered: " + Key);
        }
        if (It->second)
        {
            It->second->bActive  = false;
            It->second->Callback = nullptr;
        }
        HostFunctions.erase(It);

        FStackGuard Guard(L);
        if (PushNamespaceTable(Namespace, /*bCreateIfMissing=*/false))
        {
            lua_pushlstring(L, FunctionName.data(), FunctionName.size());
            lua_pushnil(L);
            lua_settable(L, -3);
        }
        return TScriptResult<void>::Ok();
    }

    TScriptResult<FScriptObjectRef> CreateReflectedProxy(
        const void* TypeId, void* InstancePtr, bool bReadOnly) override
    {
        if (!L)
        {
            return TScriptResult<FScriptObjectRef>::Fail(EScriptErrorCode::VmDisposed, "VM is disposed");
        }
        if (!TypeId || !InstancePtr)
        {
            return TScriptResult<FScriptObjectRef>::Fail(
                EScriptErrorCode::InvalidArgument, "TypeId and InstancePtr must be non-null");
        }
        auto Reflect = AcquireReflect();
        if (!Reflect)
        {
            return TScriptResult<FScriptObjectRef>::Fail(
                EScriptErrorCode::UnsupportedCapability, "IReflectRegistry service is not installed");
        }
        FReflectTypeDesc TypeDesc;
        if (!Reflect->GetTypeDesc(TypeId, TypeDesc))
        {
            return TScriptResult<FScriptObjectRef>::Fail(
                EScriptErrorCode::TypeMismatch, "Reflected type is not registered in IReflectRegistry");
        }
        return CreateReflectedProxyInternal(TypeDesc, InstancePtr, bReadOnly);
    }

    TScriptResult<FScriptObjectRef> CreateReflectedProxyByName(
        std::string_view TypeName, void* InstancePtr, bool bReadOnly) override
    {
        if (!L)
        {
            return TScriptResult<FScriptObjectRef>::Fail(EScriptErrorCode::VmDisposed, "VM is disposed");
        }
        if (TypeName.empty() || !InstancePtr)
        {
            return TScriptResult<FScriptObjectRef>::Fail(
                EScriptErrorCode::InvalidArgument, "TypeName and InstancePtr must be non-empty/non-null");
        }
        auto Reflect = AcquireReflect();
        if (!Reflect)
        {
            return TScriptResult<FScriptObjectRef>::Fail(
                EScriptErrorCode::UnsupportedCapability, "IReflectRegistry service is not installed");
        }
        FReflectTypeDesc TypeDesc;
        if (!Reflect->GetTypeDescByName(TypeName, TypeDesc))
        {
            return TScriptResult<FScriptObjectRef>::Fail(
                EScriptErrorCode::TypeMismatch,
                "Reflected type not found: " + std::string(TypeName));
        }
        return CreateReflectedProxyInternal(TypeDesc, InstancePtr, bReadOnly);
    }

    void DetachReflectedProxy(FScriptObjectRef Proxy) noexcept override
    {
        if (Proxy.VmId != VmId || Proxy.Id == 0)
        {
            return;
        }
        if (auto It = ReflectedProxies.find(Proxy.Id); It != ReflectedProxies.end() && It->second)
        {
            It->second->bDetached   = true;
            It->second->InstancePtr = nullptr;
        }
    }

    // ── Quotas, GC & Telemetry ───────────────────────────────────────────────────────────────────

    void SetInstructionLimit(std::uint64_t MaxInstructionsPerCall) noexcept override
    {
        InstructionLimit = MaxInstructionsPerCall;
    }

    void SetMemoryLimit(std::size_t MaxMemoryBytes) noexcept override
    {
        AllocState.LimitBytes.store(MaxMemoryBytes, std::memory_order_relaxed);
    }

    void CollectGarbage() override
    {
        if (L)
        {
            lua_gc(L, LUA_GCCOLLECT, 0);
        }
    }

    void StepGC(std::uint32_t BudgetSteps) override
    {
        if (L)
        {
            lua_gc(L, LUA_GCSTEP, static_cast<int>(BudgetSteps));
        }
    }

    FScriptMemoryStats GetMemoryStats() const noexcept override
    {
        FScriptMemoryStats Stats;
        Stats.CurrentBytes     = AllocState.CurrentBytes.load(std::memory_order_relaxed);
        Stats.PeakBytes        = AllocState.PeakBytes.load(std::memory_order_relaxed);
        Stats.LimitBytes       = AllocState.LimitBytes.load(std::memory_order_relaxed);
        Stats.AllocationCount  = AllocState.AllocCount.load(std::memory_order_relaxed);
        Stats.FreeCount        = AllocState.FreeCount.load(std::memory_order_relaxed);
        Stats.FailedAllocCount = AllocState.FailedAllocCount.load(std::memory_order_relaxed);
        return Stats;
    }

private:
    struct FStackGuard
    {
        lua_State* State = nullptr;
        int        Top   = 0;

        explicit FStackGuard(lua_State* InState) noexcept
            : State(InState), Top(InState ? lua_gettop(InState) : 0) {}

        ~FStackGuard() noexcept
        {
            if (State)
            {
                lua_settop(State, Top);
            }
        }
    };

    struct FHandleEntry
    {
        int           RegistryRef = LUA_NOREF;
        std::uint32_t Generation  = 1;
    };

    static FLua54VM* GetVmFromState(lua_State* State) noexcept
    {
        lua_getfield(State, LUA_REGISTRYINDEX, KVmRegistryKey);
        auto* Vm = static_cast<FLua54VM*>(lua_touserdata(State, -1));
        lua_pop(State, 1);
        return Vm;
    }

    TServiceLease<ILog> AcquireLog() const
    {
        return Services ? Services->Acquire<ILog>() : TServiceLease<ILog>{};
    }

    TServiceLease<IVirtualFileSystem> AcquireVFS() const
    {
        return Services ? Services->Acquire<IVirtualFileSystem>() : TServiceLease<IVirtualFileSystem>{};
    }

    TServiceLease<IReflectRegistry> AcquireReflect() const
    {
        return Services ? Services->Acquire<IReflectRegistry>() : TServiceLease<IReflectRegistry>{};
    }

    static std::string FormatChunkName(std::string_view ChunkName)
    {
        if (ChunkName.empty())
        {
            return "=<inline>";
        }
        if (ChunkName.front() == '=' || ChunkName.front() == '@')
        {
            return std::string(ChunkName);
        }
        return "@" + std::string(ChunkName);
    }

    // ── Libraries & Sandbox ──────────────────────────────────────────────────────────────────────

    void OpenLibraries()
    {
        static constexpr luaL_Reg SafeLibs[] = {
            { LUA_GNAME,       luaopen_base },
            { LUA_LOADLIBNAME, luaopen_package },
            { LUA_COLIBNAME,   luaopen_coroutine },
            { LUA_TABLIBNAME,  luaopen_table },
            { LUA_STRLIBNAME,  luaopen_string },
            { LUA_UTF8LIBNAME, luaopen_utf8 },
            { LUA_MATHLIBNAME, luaopen_math },
            { LUA_OSLIBNAME,   luaopen_os },
            { nullptr,         nullptr },
        };

        for (const luaL_Reg* Lib = SafeLibs; Lib->func != nullptr; ++Lib)
        {
            luaL_requiref(L, Lib->name, Lib->func, 1);
            lua_pop(L, 1);
        }

        if (Desc.SandboxMode == EScriptSandboxMode::Trusted)
        {
            luaL_requiref(L, LUA_IOLIBNAME, luaopen_io, 1);
            lua_pop(L, 1);
            luaL_requiref(L, LUA_DBLIBNAME, luaopen_debug, 1);
            lua_pop(L, 1);
            return;
        }

        // Strict sandbox: strip filesystem, process spawning, native DLL loading, and unsafe loaders.
        const char* BlockedGlobals[] = { "dofile", "loadfile", "io", "debug" };
        for (const char* Name : BlockedGlobals)
        {
            lua_pushnil(L);
            lua_setglobal(L, Name);
        }

        // Restrict `os` to pure time/clock/difftime/date only.
        lua_getglobal(L, "os");
        if (lua_istable(L, -1))
        {
            const char* BlockedOs[] = {
                "execute", "exit", "getenv", "remove", "rename", "setlocale", "tmpname"
            };
            for (const char* Name : BlockedOs)
            {
                lua_pushnil(L);
                lua_setfield(L, -2, Name);
            }
        }
        lua_pop(L, 1);

        // Strip native C library loading from `package`.
        lua_getglobal(L, "package");
        if (lua_istable(L, -1))
        {
            lua_pushnil(L);
            lua_setfield(L, -2, "loadlib");
            lua_pushstring(L, "");
            lua_setfield(L, -2, "cpath");
        }
        lua_pop(L, 1);
    }

    void InstallModuleSearcher()
    {
        FStackGuard Guard(L);
        lua_getglobal(L, "package");
        if (!lua_istable(L, -1))
        {
            return;
        }

        // Build clean searchers table:
        //   [1] package.preload searcher (keep Lua default)
        //   [2] Maho SourceLoader + IVFS searcher
        //   (In Trusted mode, also retain Lua default filesystem searcher after ours.)
        lua_getfield(L, -1, "searchers");
        if (!lua_istable(L, -1))
        {
            return;
        }

        lua_newtable(L);
        const int NewSearchersIdx = lua_gettop(L);

        // Keep slot 1: preload searcher
        lua_rawgeti(L, NewSearchersIdx - 1, 1);
        lua_rawseti(L, NewSearchersIdx, 1);

        // Slot 2: Maho virtual module searcher
        lua_pushlightuserdata(L, this);
        lua_pushcclosure(L, &FLua54VM::LuaModuleSearcher, 1);
        lua_rawseti(L, NewSearchersIdx, 2);

        if (Desc.SandboxMode == EScriptSandboxMode::Trusted)
        {
            lua_rawgeti(L, NewSearchersIdx - 1, 2);
            lua_rawseti(L, NewSearchersIdx, 3);
        }

        lua_setfield(L, -3, "searchers");
    }

    bool ResolveModuleSource(
        std::string_view ModuleName, std::string& OutSource, std::string& OutResolvedPath) const
    {
        if (Desc.SourceLoader)
        {
            if (Desc.SourceLoader(ModuleName, OutSource, OutResolvedPath))
            {
                if (OutResolvedPath.empty())
                {
                    OutResolvedPath = std::string(ModuleName);
                }
                return true;
            }
        }

        auto Vfs = AcquireVFS();
        if (!Vfs)
        {
            return false;
        }

        const std::string RelSlash = ReplaceDotsWithSlashes(ModuleName);
        std::vector<std::string> Candidates;
        if (!ModuleName.empty() && ModuleName.front() == '/')
        {
            Candidates.emplace_back(ModuleName);
            if (!ModuleName.ends_with(".lua"))
            {
                Candidates.push_back(std::string(ModuleName) + ".lua");
            }
        }
        else
        {
            for (const std::string& RawDir : Desc.ModuleSearchPaths)
            {
                const std::string Dir = NormalizeSearchDir(RawDir);
                const std::string Prefix = (Dir == "/") ? "/" : (Dir + "/");
                if (RelSlash.ends_with(".lua"))
                {
                    Candidates.push_back(Prefix + RelSlash);
                }
                else
                {
                    Candidates.push_back(Prefix + RelSlash + ".lua");
                    Candidates.push_back(Prefix + RelSlash + "/init.lua");
                }
            }
        }

        for (const std::string& Candidate : Candidates)
        {
            if (!Vfs->Exists(Candidate))
            {
                continue;
            }
            std::vector<std::byte> Bytes;
            if (Vfs->ReadFile(Candidate, Bytes))
            {
                OutSource.assign(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
                OutResolvedPath = Candidate;
                return true;
            }
        }
        return false;
    }

    struct FModuleRequest
    {
        FLua54VM* Vm;
        std::string_view Name;
        bool Reload;
        const char* SetupError = nullptr;
        TScriptResult<FScriptValue> Export;
    };

    TScriptResult<FScriptValue> RequireModule(std::string_view Name, bool Reload)
    {
        using R = TScriptResult<FScriptValue>;
        if (!L) { return R::Fail(EScriptErrorCode::VmDisposed, "VM is disposed"); }
        if (Name.empty() || Name.find('\0') != Name.npos)
        {
            return R::Fail(EScriptErrorCode::InvalidArgument, "Expected a nonempty module name without NUL");
        }
        FStackGuard Guard(L);
        FModuleRequest Request{this, Name, Reload, nullptr, {}};
        // A zero-upvalue C function and light userdata need no Lua heap
        // allocation. Even interning the module name must happen inside pcall.
        if (!lua_checkstack(L, 3))
        {
            return R::Fail(EScriptErrorCode::MemoryLimitExceeded, "Cannot reserve module call stack");
        }
        lua_pushcfunction(L, &FLua54VM::LuaRequireModule);
        lua_pushlightuserdata(L, &Request);
        auto Result = ProtectedCall(1, 0, Name);
        if (Request.SetupError) { return R::Fail(EScriptErrorCode::InternalError, Request.SetupError); }
        return Result ? std::move(Request.Export) : std::move(Result);
    }

    static int LuaRequireModule(lua_State* State)
    {
        auto* Request = static_cast<FModuleRequest*>(lua_touserdata(State, 1));
        if (lua_getglobal(State, "require") != LUA_TFUNCTION)
        {
            Request->SetupError = "Global require function is unavailable";
            return 0;
        }
        const int Require = lua_gettop(State);
        lua_pushlstring(State, Request->Name.data(), Request->Name.size());
        if (!Request->Reload)
        {
            lua_call(State, 1, 1);
            Request->Export = Request->Vm->ReadValue(-1, Request->Name);
            return 0;
        }
        const int Key = lua_gettop(State);
        if (lua_getfield(State, LUA_REGISTRYINDEX, LUA_LOADED_TABLE) != LUA_TTABLE)
        {
            Request->SetupError = "Module cache is unavailable";
            return 0;
        }
        const int Cache = lua_gettop(State);
        // Pin the exact export, including its closures and metatables. Only
        // the candidate runs inside the inner pcall. The outer one protects
        // preparation and restoration even under a tight allocation limit.
        lua_pushvalue(State, Key);
        lua_rawget(State, Cache);
        const int Previous = lua_gettop(State);
        lua_pushvalue(State, Require);
        lua_pushvalue(State, Key);
        lua_pushvalue(State, Key);
        lua_pushnil(State);
        lua_rawset(State, Cache);
        const int Status = lua_pcall(State, 1, 1, 0);
        if (Status == LUA_OK)
        {
            // Keep the previous export rooted until the host owns every result handle.
            Request->Export = Request->Vm->ReadValue(-1, Request->Name);
            if (Request->Export) { return 0; }
        }
        lua_pushvalue(State, Key);
        lua_pushvalue(State, Previous);
        lua_rawset(State, Cache);
        return Status == LUA_OK ? 0 : lua_error(State);
    }

    struct FModuleSource
    {
        std::string Source, Path, ChunkLabel;
        bool Found = false;
    };

    static int LuaPushSearchResult(lua_State* State)
    {
        const auto* Data = static_cast<const FModuleSource*>(lua_touserdata(State, 1));
        if (!Data->Found)
        {
            lua_pushlstring(State, Data->Source.data(), Data->Source.size());
            return 1;
        }
        if (luaL_loadbufferx(State, Data->Source.data(), Data->Source.size(), Data->ChunkLabel.c_str(), "t") != LUA_OK)
        {
            return lua_error(State);
        }
        lua_pushlstring(State, Data->Path.data(), Data->Path.size());
        return 2;
    }

    static int LuaModuleSearcher(lua_State* State)
    {
        // Lua is built as C. Raising a Lua error can longjmp out of this
        // callback, so keep C++ exception handling in a completed call frame.
        std::size_t Len = 0;
        const char* RawName = luaL_checklstring(State, 1, &Len);
        const int Results = TrySearchModule(State, {RawName, Len});
        if (Results == -2) { lua_pushliteral(State, "Exception while loading module source"); }
        return Results < 0 ? lua_error(State) : Results;
    }

    static int TrySearchModule(lua_State* State, std::string_view ModuleName)
    {
        auto* Vm = static_cast<FLua54VM*>(lua_touserdata(State, lua_upvalueindex(1)));
        FModuleSource Data;
        try
        {
            Data.Found = Vm && Vm->ResolveModuleSource(ModuleName, Data.Source, Data.Path);
            if (Data.Found) { Data.ChunkLabel = FormatChunkName(Data.Path); }
            else { Data.Source = "\n\tno Maho VFS/SourceLoader module '" + std::string(ModuleName) + "'"; }
        }
        catch (...) { return -2; }

        // Keep the owning strings outside all Lua allocations. An error
        // returns normally here before the searcher raises it to require.
        lua_pushcfunction(State, &FLua54VM::LuaPushSearchResult);
        lua_pushlightuserdata(State, &Data);
        const int Results = Data.Found ? 2 : 1;
        return lua_pcall(State, 1, Results, 0) == LUA_OK ? Results : -1;
    }

    // ── Print & Error Handling ───────────────────────────────────────────────────────────────────

    static int LuaPrint(lua_State* State)
    {
        const int Result = TryPrint(State);
        return Result < 0 ? lua_error(State) : Result;
    }

    static int TryPrint(lua_State* State)
    {
        auto* Vm = static_cast<FLua54VM*>(lua_touserdata(State, lua_upvalueindex(1)));
        const int N = lua_gettop(State);
        std::string Line;
        for (int I = 1; I <= N; ++I)
        {
            std::size_t Len = 0;
            lua_pushcfunction(State, &LuaKeyString);
            lua_pushvalue(State, I);
            if (lua_pcall(State, 1, 1, 0) != LUA_OK) { return -1; }
            const char* S = lua_tolstring(State, -1, &Len);
            if (I > 1)
            {
                Line.push_back('\t');
            }
            if (S && Len > 0)
            {
                Line.append(S, Len);
            }
            lua_pop(State, 1); // pop tolstring result
        }

        if (Vm)
        {
            if (Vm->Desc.PrintSink)
            {
                Vm->Desc.PrintSink(Line);
            }
            else if (auto Log = Vm->AcquireLog())
            {
                Log->LogRaw(ELogLevel::Info, "Script.Lua54", Line);
            }
        }
        return 0;
    }

    static int LuaTracebackHandler(lua_State* State)
    {
        const char* Msg = lua_tostring(State, 1);
        if (Msg)
        {
            luaL_traceback(State, State, Msg, 1);
        }
        else
        {
            luaL_traceback(State, State, "(non-string Lua error object)", 1);
        }
        return 1;
    }

    static void LuaInstructionHook(lua_State* State, lua_Debug*)
    {
        auto* Vm = GetVmFromState(State);
        if (Vm)
        {
            Vm->bInstructionLimitTriggered = true;
        }
        luaL_error(State, "%s", KInstructionAbortMarker);
    }

    template <typename T>
    TScriptResult<T> MakeErrorFromStack(int LuaStatus, std::string_view DefaultSource)
    {
        std::string FullMsg;
        if (lua_type(L, -1) == LUA_TSTRING)
        {
            FullMsg = lua_tostring(L, -1);
        }
        else
        {
            FullMsg = "Unknown Lua error";
        }

        FScriptError Err;
        Err.SourceName = std::string(DefaultSource);

        // Split traceback if present.
        const std::size_t TracePos = FullMsg.find("\nstack traceback:");
        if (TracePos != std::string::npos)
        {
            Err.Message    = FullMsg.substr(0, TracePos);
            Err.StackTrace = FullMsg.substr(TracePos + 1);
        }
        else
        {
            Err.Message = FullMsg;
        }

        // Parse standard `<source>:<line>: <msg>` prefix when present.
        const std::size_t FirstColon = Err.Message.find(':');
        if (FirstColon != std::string::npos)
        {
            const std::size_t SecondColon = Err.Message.find(':', FirstColon + 1);
            if (SecondColon != std::string::npos && SecondColon > FirstColon + 1)
            {
                const std::string LineStr = Err.Message.substr(FirstColon + 1, SecondColon - FirstColon - 1);
                bool bAllDigits = !LineStr.empty();
                for (char C : LineStr)
                {
                    if (C < '0' || C > '9')
                    {
                        bAllDigits = false;
                        break;
                    }
                }
                if (bAllDigits)
                {
                    Err.SourceName = Err.Message.substr(0, FirstColon);
                    for (const char Digit : LineStr)
                    {
                        const auto Value = Digit - '0';
                        if (Err.Line > ((std::numeric_limits<std::int32_t>::max)() - Value) / 10)
                        {
                            Err.Line = 0;
                            break;
                        }
                        Err.Line = 10 * Err.Line + Value;
                    }
                }
            }
        }

        if (bInstructionLimitTriggered || Err.Message.find(KInstructionAbortMarker) != std::string::npos)
        {
            Err.Code    = EScriptErrorCode::InstructionLimitExceeded;
            Err.Message = "Script exceeded per-call instruction limit";
        }
        else if (LuaStatus == LUA_ERRMEM || AllocState.bLimitHit.load(std::memory_order_relaxed)
                 || Err.Message.find(KMemoryAbortMarker) != std::string::npos)
        {
            Err.Code = EScriptErrorCode::MemoryLimitExceeded;
        }
        else if (LuaStatus == LUA_ERRSYNTAX)
        {
            Err.Code = EScriptErrorCode::SyntaxError;
        }
        else if (Err.Message.find("module '") != std::string::npos
                 && Err.Message.find("' not found") != std::string::npos)
        {
            Err.Code = EScriptErrorCode::ModuleNotFound;
        }
        else
        {
            Err.Code = EScriptErrorCode::RuntimeError;
        }

        return TScriptResult<T>::Fail(std::move(Err));
    }

    TScriptResult<FScriptValue> ProtectedCall(int NumArgs, int NumResults, std::string_view SourceHint)
    {
        const int FuncIdx = lua_gettop(L) - NumArgs;
        lua_pushcfunction(L, &FLua54VM::LuaTracebackHandler);
        lua_insert(L, FuncIdx);
        const int ErrHandlerIdx = FuncIdx;

        // Arm instruction quota hook ONLY at top-level (re-entrant calls inherit remaining hook).
        const bool bIsTopLevel = (CallDepth == 0);
        ++CallDepth;
        if (bIsTopLevel)
        {
            bInstructionLimitTriggered = false;
            AllocState.bLimitHit.store(false, std::memory_order_relaxed);
            if (InstructionLimit > 0)
            {
                const int HookCount = static_cast<int>((std::min)(
                    InstructionLimit, static_cast<std::uint64_t>((std::numeric_limits<int>::max)())));
                lua_sethook(L, &FLua54VM::LuaInstructionHook, LUA_MASKCOUNT, HookCount);
            }
            else
            {
                lua_sethook(L, nullptr, 0, 0);
            }
        }

        const int Status = lua_pcall(L, NumArgs, NumResults, ErrHandlerIdx);
        // A map key can run a __tostring metamethod. Keep the quota armed.
        auto Result = Status != LUA_OK ? MakeErrorFromStack<FScriptValue>(Status, SourceHint)
            : NumResults ? ReadValue(-1, SourceHint)
                         : TScriptResult<FScriptValue>::Ok(FScriptValue::MakeNull());

        --CallDepth;
        if (bIsTopLevel)
        {
            lua_sethook(L, nullptr, 0, 0);
        }

        lua_remove(L, ErrHandlerIdx);
        return Result;
    }

    // ── Safe Field Metamethod Helpers ────────────────────────────────────────────────────────────

    static int LuaReadGlobal(lua_State* State)
    {
        const auto& Name = *static_cast<const std::string_view*>(lua_touserdata(State, 1));
        lua_pushglobaltable(State);
        lua_pushlstring(State, Name.data(), Name.size());
        lua_gettable(State, -2);
        return 1;
    }

    static int LuaSafeGetField(lua_State* State)
    {
        lua_pushvalue(State, 2);
        lua_gettable(State, 1);
        return 1;
    }

    static int LuaSafeSetField(lua_State* State)
    {
        lua_pushvalue(State, 2);
        lua_pushvalue(State, 3);
        lua_settable(State, 1);
        return 0;
    }

    // ── Namespace Navigation ─────────────────────────────────────────────────────────────────────

    bool PushNamespaceTable(std::string_view Namespace, bool bCreateIfMissing)
    {
        lua_pushglobaltable(L);
        if (Namespace.empty())
        {
            return true;
        }
        const auto Segments = SplitDottedPath(Namespace);
        for (std::string_view Seg : Segments)
        {
            lua_pushlstring(L, Seg.data(), Seg.size());
            lua_gettable(L, -2);
            if (lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                if (!bCreateIfMissing)
                {
                    lua_pop(L, 1);
                    return false;
                }
                lua_newtable(L);
                lua_pushlstring(L, Seg.data(), Seg.size());
                lua_pushvalue(L, -2);
                lua_settable(L, -4);
            }
            else if (!lua_istable(L, -1))
            {
                lua_pop(L, 2);
                return false;
            }
            lua_remove(L, -2); // remove parent table
        }
        return true;
    }

    // ── Handle Registry ──────────────────────────────────────────────────────────────────────────

    // Only trivial C frames may be unwound by Lua. A result read can recurse
    // through C++ arrays and maps, so isolate the allocating operations here.
    struct FValueRead
    {
        int Status = LUA_OK;
        std::vector<std::uint64_t> Pins;
    };

    static int LuaPin(lua_State* State)
    {
        const int Ref = luaL_ref(State, LUA_REGISTRYINDEX);
        lua_pushinteger(State, Ref);
        return 1;
    }

    FScriptValue PinValue(int AbsIdx, FValueRead& Read)
    {
        lua_pushcfunction(L, &LuaPin);
        lua_pushvalue(L, AbsIdx);
        Read.Status = lua_pcall(L, 1, 1, 0);
        if (Read.Status != LUA_OK) { return FScriptValue::MakeNull(); }
        const int Ref = static_cast<int>(lua_tointeger(L, -1));
        lua_pop(L, 1);
        const std::uint64_t Id = NextHandleId++;
        Read.Pins.push_back(Id);
        if (lua_isfunction(L, AbsIdx))
        {
            FunctionHandles.emplace(Id, FHandleEntry{Ref, 1u});
            return FScriptValue::MakeFunctionRef({VmId, Id, 1u});
        }
        ObjectHandles.emplace(Id, FHandleEntry{Ref, 1u});
        return FScriptValue::MakeObjectRef({VmId, Id, 1u});
    }

    bool PushObjectHandle(FScriptObjectRef Ref)
    {
        if (Ref.VmId != VmId || Ref.Id == 0)
        {
            return false;
        }
        const auto It = ObjectHandles.find(Ref.Id);
        if (It == ObjectHandles.end() || It->second.Generation != Ref.Generation)
        {
            return false;
        }
        lua_rawgeti(L, LUA_REGISTRYINDEX, It->second.RegistryRef);
        return true;
    }

    bool PushFunctionHandle(FScriptFunctionRef Ref)
    {
        if (Ref.VmId != VmId || Ref.Id == 0)
        {
            return false;
        }
        const auto It = FunctionHandles.find(Ref.Id);
        if (It == FunctionHandles.end() || It->second.Generation != Ref.Generation)
        {
            return false;
        }
        lua_rawgeti(L, LUA_REGISTRYINDEX, It->second.RegistryRef);
        return true;
    }

    // ── Bidirectional Value Marshalling (0-based Array <-> 1-based Lua Sequence) ─────────────────

    bool PushValue(const FScriptValue& Value, std::string& OutError, int Depth = 0)
    {
        if (Depth > KMaxMarshallingDepth)
        {
            OutError = "Exceeded maximum value nesting depth";
            return false;
        }

        switch (Value.GetType())
        {
        case EScriptValueType::Null:
            lua_pushnil(L);
            return true;
        case EScriptValueType::Bool:
            lua_pushboolean(L, Value.AsBool() ? 1 : 0);
            return true;
        case EScriptValueType::Int64:
            lua_pushinteger(L, static_cast<lua_Integer>(Value.AsInt()));
            return true;
        case EScriptValueType::Double:
            lua_pushnumber(L, static_cast<lua_Number>(Value.AsDouble()));
            return true;
        case EScriptValueType::String:
        {
            const std::string_view S = Value.AsString();
            lua_pushlstring(L, S.data(), S.size());
            return true;
        }
        case EScriptValueType::Bytes:
        {
            const FScriptBytes* Bytes = Value.TryGetBytes();
            auto* Ud = static_cast<FLuaBytesUserdata*>(lua_newuserdatauv(L, sizeof(FLuaBytesUserdata), 0));
            Ud->Data = Bytes ? new FScriptBytes(*Bytes) : new FScriptBytes{};
            luaL_setmetatable(L, KBytesMetatableName);
            return true;
        }
        case EScriptValueType::Array:
        {
            const FScriptArray* Arr = Value.TryGetArray();
            const std::size_t Count = Arr ? Arr->size() : 0u;
            lua_createtable(L, static_cast<int>(Count), 0);
            if (Arr)
            {
                for (std::size_t I = 0; I < Count; ++I)
                {
                    if (!PushValue((*Arr)[I], OutError, Depth + 1))
                    {
                        lua_pop(L, 1);
                        return false;
                    }
                    lua_rawseti(L, -2, static_cast<lua_Integer>(I + 1)); // 0-based -> 1-based
                }
            }
            return true;
        }
        case EScriptValueType::Map:
        {
            const FScriptMap* Map = Value.TryGetMap();
            const std::size_t Count = Map ? Map->size() : 0u;
            lua_createtable(L, 0, static_cast<int>(Count));
            if (Map)
            {
                for (const FScriptMapEntry& Entry : *Map)
                {
                    lua_pushlstring(L, Entry.Key.data(), Entry.Key.size());
                    if (!PushValue(Entry.Value, OutError, Depth + 1))
                    {
                        lua_pop(L, 2);
                        return false;
                    }
                    lua_rawset(L, -3);
                }
            }
            return true;
        }
        case EScriptValueType::ObjectRef:
            if (!PushObjectHandle(Value.AsObjectRef()))
            {
                OutError = "Invalid or cross-VM FScriptObjectRef";
                return false;
            }
            return true;
        case EScriptValueType::FunctionRef:
            if (!PushFunctionHandle(Value.AsFunctionRef()))
            {
                OutError = "Invalid or cross-VM FScriptFunctionRef";
                return false;
            }
            return true;
        }
        lua_pushnil(L);
        return true;
    }

    TScriptResult<void> ReadValues(int First, int Count, FScriptValue* Values, std::string_view Source)
    {
        FStackGuard Guard(L);
        FValueRead Read;
        for (int I = 0; I < Count; ++I)
        {
            Values[I] = PopToValue(First + I, Read);
            if (Read.Status == LUA_OK) { continue; }
            for (auto Id : Read.Pins)
            {
                if (FunctionHandles.contains(Id)) { ReleaseFunction({VmId, Id, 1u}); }
                else { ReleaseObject({VmId, Id, 1u}); }
            }
            if (Read.Status == LUA_ERRMEM)
            {
                return TScriptResult<void>::Fail(EScriptErrorCode::MemoryLimitExceeded,
                    "Not enough memory to deliver script values", std::string(Source));
            }
            return MakeErrorFromStack<void>(Read.Status, Source);
        }
        return TScriptResult<void>::Ok();
    }

    TScriptResult<FScriptValue> ReadValue(int Index, std::string_view Source)
    {
        FScriptValue Value;
        auto Status = ReadValues(Index, 1, &Value, Source);
        return Status ? TScriptResult<FScriptValue>::Ok(std::move(Value))
                      : TScriptResult<FScriptValue>::Fail(std::move(Status.Error));
    }

    static int LuaKeyString(lua_State* State)
    {
        luaL_tolstring(State, 1, nullptr);
        return 1;
    }

    static int LuaMapNext(lua_State* State)
    {
        return lua_next(State, 1) ? 2 : 0;
    }

    FScriptValue PopToValue(int StackIdx, FValueRead& Read, int Depth = 0)
    {
        const int AbsIdx = lua_absindex(L, StackIdx);
        if (Depth > KMaxMarshallingDepth)
        {
            return FScriptValue::MakeNull();
        }

        const int Type = lua_type(L, AbsIdx);
        if ((Type == LUA_TTABLE || Type == LUA_TFUNCTION || Type == LUA_TUSERDATA) && !lua_checkstack(L, 6))
        {
            Read.Status = LUA_ERRMEM;
            return FScriptValue::MakeNull();
        }
        switch (Type)
        {
        case LUA_TNIL:
        case LUA_TNONE:
            return FScriptValue::MakeNull();
        case LUA_TBOOLEAN:
            return FScriptValue::MakeBool(lua_toboolean(L, AbsIdx) != 0);
        case LUA_TNUMBER:
            if (lua_isinteger(L, AbsIdx))
            {
                return FScriptValue::MakeInt(static_cast<std::int64_t>(lua_tointeger(L, AbsIdx)));
            }
            return FScriptValue::MakeDouble(static_cast<double>(lua_tonumber(L, AbsIdx)));
        case LUA_TSTRING:
        {
            std::size_t Len = 0;
            const char* S = lua_tolstring(L, AbsIdx, &Len);
            return FScriptValue::MakeString(std::string(S ? S : "", Len));
        }
        case LUA_TFUNCTION:
            return PinValue(AbsIdx, Read);
        case LUA_TUSERDATA:
        {
            if (auto* BytesUd = static_cast<FLuaBytesUserdata*>(luaL_testudata(L, AbsIdx, KBytesMetatableName)))
            {
                return FScriptValue::MakeBytes(BytesUd->Data ? *BytesUd->Data : FScriptBytes{});
            }
            return PinValue(AbsIdx, Read);
        }
        case LUA_TTABLE:
        {
            // Tables with metatables (e.g., OOP class instances) are returned as live `ObjectRef`
            // so callers can use `InvokeMethod` / `GetProperty` / `SetProperty`.
            if (lua_getmetatable(L, AbsIdx) != 0)
            {
                lua_pop(L, 1);
                return PinValue(AbsIdx, Read);
            }

            // Inspect whether the table is a pure 1..N contiguous sequence (Array) or Map.
            // Also detect if it contains function members -> return ObjectRef if requested? No: plain
            // tables with function values can hold FunctionRefs inside Map, or ObjectRef when metatable-backed.
            bool bIsPureArray = true;
            std::size_t MaxIntKey = 0;
            std::size_t EntryCount = 0;
            lua_pushnil(L);
            while (lua_next(L, AbsIdx) != 0)
            {
                ++EntryCount;
                if (lua_type(L, -2) == LUA_TNUMBER && lua_isinteger(L, -2))
                {
                    const lua_Integer K = lua_tointeger(L, -2);
                    if (K >= 1)
                    {
                        MaxIntKey = (std::max)(MaxIntKey, static_cast<std::size_t>(K));
                    }
                    else
                    {
                        bIsPureArray = false;
                    }
                }
                else
                {
                    bIsPureArray = false;
                }
                lua_pop(L, 1); // pop value, keep key
            }

            if (EntryCount > 0 && bIsPureArray && MaxIntKey == EntryCount)
            {
                FScriptArray Arr;
                Arr.reserve(EntryCount);
                for (std::size_t I = 1; I <= EntryCount; ++I)
                {
                    lua_rawgeti(L, AbsIdx, static_cast<lua_Integer>(I));
                    Arr.push_back(PopToValue(-1, Read, Depth + 1));
                    if (Read.Status != LUA_OK) { return FScriptValue::MakeNull(); }
                    lua_pop(L, 1);
                }
                return FScriptValue::MakeArray(std::move(Arr));
            }

            FScriptMap Map;
            Map.reserve(EntryCount);
            lua_pushnil(L);
            for (;;)
            {
                // A key metamethod may have mutated the table since the previous row.
                lua_pushcfunction(L, &LuaMapNext);
                lua_pushvalue(L, AbsIdx);
                lua_rotate(L, -3, -1);
                Read.Status = lua_pcall(L, 2, 2, 0);
                if (Read.Status != LUA_OK) { return FScriptValue::MakeNull(); }
                if (lua_isnil(L, -2)) { lua_pop(L, 2); break; }
                std::string KeyStr;
                if (lua_type(L, -2) == LUA_TSTRING)
                {
                    std::size_t KLen = 0;
                    const char* KPtr = lua_tolstring(L, -2, &KLen);
                    KeyStr.assign(KPtr ? KPtr : "", KLen);
                }
                else if (lua_type(L, -2) == LUA_TNUMBER && lua_isinteger(L, -2))
                {
                    KeyStr = std::to_string(static_cast<std::int64_t>(lua_tointeger(L, -2)));
                }
                else
                {
                    lua_pushcfunction(L, &LuaKeyString);
                    lua_pushvalue(L, -3);
                    Read.Status = lua_pcall(L, 1, 1, 0);
                    if (Read.Status != LUA_OK) { return FScriptValue::MakeNull(); }
                    std::size_t KLen = 0;
                    const char* KPtr = lua_tolstring(L, -1, &KLen);
                    KeyStr.assign(KPtr ? KPtr : "", KLen);
                    lua_pop(L, 1);
                }
                FScriptValue Val = PopToValue(-1, Read, Depth + 1);
                if (Read.Status != LUA_OK) { return FScriptValue::MakeNull(); }
                Map.push_back(FScriptMapEntry{ std::move(KeyStr), std::move(Val) });
                lua_pop(L, 1);
            }
            return FScriptValue::MakeMap(std::move(Map));
        }
        default:
            return FScriptValue::MakeNull();
        }
    }

    // ── Bytes Userdata Metatable ─────────────────────────────────────────────────────────────────

    void RegisterBytesMetatable()
    {
        if (luaL_newmetatable(L, KBytesMetatableName))
        {
            lua_pushcfunction(L, [](lua_State* State) -> int
            {
                auto* Ud = static_cast<FLuaBytesUserdata*>(luaL_checkudata(State, 1, KBytesMetatableName));
                delete Ud->Data;
                Ud->Data = nullptr;
                return 0;
            });
            lua_setfield(L, -2, "__gc");

            lua_pushcfunction(L, [](lua_State* State) -> int
            {
                auto* Ud = static_cast<FLuaBytesUserdata*>(luaL_checkudata(State, 1, KBytesMetatableName));
                lua_pushinteger(State, Ud->Data ? static_cast<lua_Integer>(Ud->Data->size()) : 0);
                return 1;
            });
            lua_setfield(L, -2, "__len");
        }
        lua_pop(L, 1);
    }

    // ── Host Function Userdata & Dispatcher ──────────────────────────────────────────────────────

    void RegisterHostFnMetatable()
    {
        if (luaL_newmetatable(L, KHostFnMetatableName))
        {
            lua_pushcfunction(L, [](lua_State* State) -> int
            {
                auto* Ud = static_cast<FLuaHostFnUserdata*>(luaL_checkudata(State, 1, KHostFnMetatableName));
                delete Ud->Slot;
                Ud->Slot = nullptr;
                return 0;
            });
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);
    }

    static int LuaDispatchHostFunction(lua_State* State)
    {
        auto* Ud = static_cast<FLuaHostFnUserdata*>(luaL_checkudata(State, lua_upvalueindex(1), KHostFnMetatableName));
        auto* Vm = static_cast<FLua54VM*>(lua_touserdata(State, lua_upvalueindex(2)));
        if (!Ud || !Ud->Slot || !(*Ud->Slot) || !(*Ud->Slot)->bActive || !(*Ud->Slot)->Callback || !Vm)
        {
            return luaL_error(State, "Host function has been unregistered");
        }

        const int Results = TryDispatchHostFunction(State, Ud, Vm);
        return Results < 0 ? lua_error(State) : Results;
    }

    struct FHostResult
    {
        FLua54VM* Vm;
        TScriptResult<FScriptValue> Result;
    };

    static int LuaPushHostResult(lua_State* State)
    {
        auto* Data = static_cast<FHostResult*>(lua_touserdata(State, 1));
        auto& Message = Data->Result.Error.Message;
        if (Data->Result && Data->Vm->PushValue(Data->Result.Value, Message)) { return 1; }
        lua_pushlstring(State, Message.data(), Message.size());
        return lua_error(State);
    }

    static int TryDispatchHostFunction(lua_State* State, FLuaHostFnUserdata* Ud, FLua54VM* Vm)
    {
        auto Slot = *Ud->Slot;
        const int ArgCount = lua_gettop(State);
        std::vector<FScriptValue> Args(static_cast<std::size_t>(ArgCount));
        auto Read = Vm->ReadValues(1, ArgCount, Args.data(), Slot->Name);
        FScriptHostCallContext Ctx;
        Ctx.VM           = Vm;
        Ctx.Namespace    = Slot->Namespace;
        Ctx.FunctionName = Slot->Name;

        FHostResult Data{Vm, Read ? Slot->Callback(Ctx, Args)
                                  : TScriptResult<FScriptValue>::Fail(std::move(Read.Error))};
        if (!Data.Result && Data.Result.Error.Message.empty()) { Data.Result.Error.Message = "Host callback failed"; }
        lua_pushcfunction(State, &LuaPushHostResult);
        lua_pushlightuserdata(State, &Data);
        return lua_pcall(State, 1, 1, 0) == LUA_OK ? 1 : -1;
    }

    // ── Reflected Struct Proxy Bridge (IReflectRegistry) ─────────────────────────────────────────

    TScriptResult<FScriptObjectRef> CreateReflectedProxyInternal(
        const FReflectTypeDesc& TypeDesc, void* InstancePtr, bool bReadOnly)
    {
        FStackGuard Guard(L);
        auto State        = std::make_shared<FLuaReflectedProxyState>();
        State->TypeId      = TypeDesc.TypeId;
        State->TypeName    = TypeDesc.TypeName;
        State->InstancePtr = InstancePtr;
        State->bReadOnly   = bReadOnly;
        State->bDetached   = false;

        auto* Ud = static_cast<FLuaReflectedUserdata*>(lua_newuserdatauv(L, sizeof(FLuaReflectedUserdata), 0));
        Ud->SharedState = new std::shared_ptr<FLuaReflectedProxyState>(State);
        luaL_setmetatable(L, KReflectedMetatableName);

        auto Pinned = ReadValue(-1, "reflected object");
        if (!Pinned) { return TScriptResult<FScriptObjectRef>::Fail(std::move(Pinned.Error)); }
        const FScriptObjectRef Ref = Pinned.Value.AsObjectRef();
        ReflectedProxies[Ref.Id]   = std::move(State);
        return TScriptResult<FScriptObjectRef>::Ok(Ref);
    }

    void RegisterReflectedMetatable()
    {
        if (luaL_newmetatable(L, KReflectedMetatableName))
        {
            lua_pushcfunction(L, [](lua_State* State) -> int
            {
                auto* Ud = static_cast<FLuaReflectedUserdata*>(luaL_checkudata(State, 1, KReflectedMetatableName));
                delete Ud->SharedState;
                Ud->SharedState = nullptr;
                return 0;
            });
            lua_setfield(L, -2, "__gc");

            lua_pushcfunction(L, &FLua54VM::LuaReflectedIndex);
            lua_setfield(L, -2, "__index");

            lua_pushcfunction(L, &FLua54VM::LuaReflectedNewIndex);
            lua_setfield(L, -2, "__newindex");
        }
        lua_pop(L, 1);
    }

    static bool PushReflectedFieldValue(
        lua_State* State,
        FLua54VM* Vm,
        const IReflectRegistry& Reflect,
        const std::shared_ptr<FLuaReflectedProxyState>& ParentProxy,
        EReflectFieldType FieldType,
        const void* FieldPtr,
        std::size_t FieldSize,
        const void* SubTypeId,
        const std::vector<FReflectEnumEntry>& EnumEntries,
        bool bReadOnly)
    {
        switch (FieldType)
        {
        case EReflectFieldType::Bool:
            lua_pushboolean(State, *static_cast<const bool*>(FieldPtr) ? 1 : 0);
            return true;
        case EReflectFieldType::Int32:
            lua_pushinteger(State, static_cast<lua_Integer>(*static_cast<const std::int32_t*>(FieldPtr)));
            return true;
        case EReflectFieldType::UInt32:
            lua_pushinteger(State, static_cast<lua_Integer>(*static_cast<const std::uint32_t*>(FieldPtr)));
            return true;
        case EReflectFieldType::Int64:
            lua_pushinteger(State, static_cast<lua_Integer>(*static_cast<const std::int64_t*>(FieldPtr)));
            return true;
        case EReflectFieldType::UInt64:
            lua_pushinteger(State, static_cast<lua_Integer>(*static_cast<const std::uint64_t*>(FieldPtr)));
            return true;
        case EReflectFieldType::Float:
            lua_pushnumber(State, static_cast<lua_Number>(*static_cast<const float*>(FieldPtr)));
            return true;
        case EReflectFieldType::Double:
            lua_pushnumber(State, static_cast<lua_Number>(*static_cast<const double*>(FieldPtr)));
            return true;
        case EReflectFieldType::String:
        {
            const auto& S = *static_cast<const std::string*>(FieldPtr);
            lua_pushlstring(State, S.data(), S.size());
            return true;
        }
        case EReflectFieldType::Vec2:
        case EReflectFieldType::Vec3:
        case EReflectFieldType::Vec4:
        {
            const int Count = (FieldType == EReflectFieldType::Vec2) ? 2
                            : (FieldType == EReflectFieldType::Vec3) ? 3 : 4;
            const auto* Floats = static_cast<const float*>(FieldPtr);
            lua_createtable(State, Count, 0);
            for (int I = 0; I < Count; ++I)
            {
                lua_pushnumber(State, static_cast<lua_Number>(Floats[I]));
                lua_rawseti(State, -2, I + 1);
            }
            return true;
        }
        case EReflectFieldType::Guid:
        {
            const auto* Parts = static_cast<const std::uint64_t*>(FieldPtr);
            lua_createtable(State, 2, 0);
            lua_pushinteger(State, static_cast<lua_Integer>(Parts[0]));
            lua_rawseti(State, -2, 1);
            lua_pushinteger(State, static_cast<lua_Integer>(Parts[1]));
            lua_rawseti(State, -2, 2);
            return true;
        }
        case EReflectFieldType::Enum:
        {
            std::int64_t RawVal = 0;
            if (FieldSize == 1)      RawVal = *static_cast<const std::int8_t*>(FieldPtr);
            else if (FieldSize == 2) RawVal = *static_cast<const std::int16_t*>(FieldPtr);
            else if (FieldSize == 4) RawVal = *static_cast<const std::int32_t*>(FieldPtr);
            else if (FieldSize == 8) RawVal = *static_cast<const std::int64_t*>(FieldPtr);
            for (const FReflectEnumEntry& Entry : EnumEntries)
            {
                if (Entry.Value == RawVal)
                {
                    lua_pushlstring(State, Entry.Name.data(), Entry.Name.size());
                    return true;
                }
            }
            lua_pushinteger(State, static_cast<lua_Integer>(RawVal));
            return true;
        }
        case EReflectFieldType::Struct:
        {
            FReflectTypeDesc SubDesc;
            if (!SubTypeId || !Reflect.GetTypeDesc(SubTypeId, SubDesc))
            {
                return false;
            }
            auto SubState        = std::make_shared<FLuaReflectedProxyState>();
            SubState->TypeId      = SubDesc.TypeId;
            SubState->TypeName    = SubDesc.TypeName;
            SubState->InstancePtr = const_cast<void*>(FieldPtr);
            SubState->bReadOnly   = bReadOnly;
            SubState->bDetached   = false;
            SubState->ParentState = ParentProxy;

            auto* SubUd = static_cast<FLuaReflectedUserdata*>(
                lua_newuserdatauv(State, sizeof(FLuaReflectedUserdata), 0));
            SubUd->SharedState = new std::shared_ptr<FLuaReflectedProxyState>(std::move(SubState));
            luaL_setmetatable(State, KReflectedMetatableName);
            (void)Vm;
            return true;
        }
        case EReflectFieldType::Array:
            return false;
        }
        return false;
    }

    static bool WriteReflectedFieldValue(
        lua_State* State,
        int ValueIdx,
        EReflectFieldType FieldType,
        void* FieldPtr,
        std::size_t FieldSize,
        const std::vector<FReflectEnumEntry>& EnumEntries,
        std::string& OutError)
    {
        switch (FieldType)
        {
        case EReflectFieldType::Bool:
            if (!lua_isboolean(State, ValueIdx))
            {
                OutError = "Expected boolean for reflected Bool field";
                return false;
            }
            *static_cast<bool*>(FieldPtr) = (lua_toboolean(State, ValueIdx) != 0);
            return true;
        case EReflectFieldType::Int32:
            if (!lua_isnumber(State, ValueIdx)) { OutError = "Expected number for Int32"; return false; }
            *static_cast<std::int32_t*>(FieldPtr) = static_cast<std::int32_t>(lua_tointeger(State, ValueIdx));
            return true;
        case EReflectFieldType::UInt32:
            if (!lua_isnumber(State, ValueIdx)) { OutError = "Expected number for UInt32"; return false; }
            *static_cast<std::uint32_t*>(FieldPtr) = static_cast<std::uint32_t>(lua_tointeger(State, ValueIdx));
            return true;
        case EReflectFieldType::Int64:
            if (!lua_isnumber(State, ValueIdx)) { OutError = "Expected number for Int64"; return false; }
            *static_cast<std::int64_t*>(FieldPtr) = static_cast<std::int64_t>(lua_tointeger(State, ValueIdx));
            return true;
        case EReflectFieldType::UInt64:
            if (!lua_isnumber(State, ValueIdx)) { OutError = "Expected number for UInt64"; return false; }
            *static_cast<std::uint64_t*>(FieldPtr) = static_cast<std::uint64_t>(lua_tointeger(State, ValueIdx));
            return true;
        case EReflectFieldType::Float:
            if (!lua_isnumber(State, ValueIdx)) { OutError = "Expected number for Float"; return false; }
            *static_cast<float*>(FieldPtr) = static_cast<float>(lua_tonumber(State, ValueIdx));
            return true;
        case EReflectFieldType::Double:
            if (!lua_isnumber(State, ValueIdx)) { OutError = "Expected number for Double"; return false; }
            *static_cast<double*>(FieldPtr) = static_cast<double>(lua_tonumber(State, ValueIdx));
            return true;
        case EReflectFieldType::String:
        {
            if (!lua_isstring(State, ValueIdx)) { OutError = "Expected string for String"; return false; }
            std::size_t Len = 0;
            const char* S = lua_tolstring(State, ValueIdx, &Len);
            static_cast<std::string*>(FieldPtr)->assign(S ? S : "", Len);
            return true;
        }
        case EReflectFieldType::Vec2:
        case EReflectFieldType::Vec3:
        case EReflectFieldType::Vec4:
        {
            if (!lua_istable(State, ValueIdx)) { OutError = "Expected array table for Vec field"; return false; }
            const int Count = (FieldType == EReflectFieldType::Vec2) ? 2
                            : (FieldType == EReflectFieldType::Vec3) ? 3 : 4;
            auto* Floats = static_cast<float*>(FieldPtr);
            for (int I = 0; I < Count; ++I)
            {
                lua_rawgeti(State, ValueIdx, I + 1);
                if (!lua_isnumber(State, -1))
                {
                    lua_pop(State, 1);
                    OutError = "Vec element must be numeric";
                    return false;
                }
                Floats[I] = static_cast<float>(lua_tonumber(State, -1));
                lua_pop(State, 1);
            }
            return true;
        }
        case EReflectFieldType::Enum:
        {
            std::int64_t RawVal = 0;
            if (lua_type(State, ValueIdx) == LUA_TSTRING)
            {
                std::size_t Len = 0;
                const char* Name = lua_tolstring(State, ValueIdx, &Len);
                const std::string_view NameView(Name ? Name : "", Len);
                bool bMatched = false;
                for (const FReflectEnumEntry& Entry : EnumEntries)
                {
                    if (Entry.Name == NameView)
                    {
                        RawVal   = Entry.Value;
                        bMatched = true;
                        break;
                    }
                }
                if (!bMatched)
                {
                    OutError = "Unknown enum enumerator: " + std::string(NameView);
                    return false;
                }
            }
            else if (lua_isnumber(State, ValueIdx))
            {
                RawVal = static_cast<std::int64_t>(lua_tointeger(State, ValueIdx));
            }
            else
            {
                OutError = "Expected enum name string or integer";
                return false;
            }

            if (FieldSize == 1)      *static_cast<std::int8_t*>(FieldPtr)  = static_cast<std::int8_t>(RawVal);
            else if (FieldSize == 2) *static_cast<std::int16_t*>(FieldPtr) = static_cast<std::int16_t>(RawVal);
            else if (FieldSize == 4) *static_cast<std::int32_t*>(FieldPtr) = static_cast<std::int32_t>(RawVal);
            else if (FieldSize == 8) *static_cast<std::int64_t*>(FieldPtr) = RawVal;
            return true;
        }
        default:
            OutError = "Direct assignment not supported for this reflected field kind";
            return false;
        }
    }

    static int LuaReflectedIndex(lua_State* State)
    {
        auto* Ud = static_cast<FLuaReflectedUserdata*>(luaL_checkudata(State, 1, KReflectedMetatableName));
        if (!Ud || !Ud->SharedState || !(*Ud->SharedState) || (*Ud->SharedState)->IsDetached())
        {
            return luaL_error(State, "Reflected proxy has been detached");
        }
        auto Proxy = *Ud->SharedState;

        std::size_t KeyLen = 0;
        const char* KeyPtr = luaL_checklstring(State, 2, &KeyLen);
        const std::string_view FieldName(KeyPtr, KeyLen);

        auto* Vm = GetVmFromState(State);
        if (!Vm)
        {
            return luaL_error(State, "Script VM unavailable");
        }
        auto Reflect = Vm->AcquireReflect();
        if (!Reflect)
        {
            return luaL_error(State, "IReflectRegistry unavailable");
        }
        FReflectTypeDesc TypeDesc;
        if (!Reflect->GetTypeDesc(Proxy->TypeId, TypeDesc))
        {
            return luaL_error(State, "Reflected type '%s' unregistered", Proxy->TypeName.c_str());
        }
        const FReflectFieldDesc* Field = TypeDesc.FindField(FieldName);
        if (!Field)
        {
            lua_pushnil(State);
            return 1;
        }

        const auto* BaseBytes = static_cast<const std::byte*>(Proxy->InstancePtr);
        const void* FieldPtr  = BaseBytes + Field->Offset;

        if (Field->FieldType == EReflectFieldType::Array)
        {
            const std::size_t Count = Field->ArrayOps.GetSize(FieldPtr);
            lua_createtable(State, static_cast<int>(Count), 0);
            for (std::size_t I = 0; I < Count; ++I)
            {
                const void* ElemPtr = Field->ArrayOps.GetElementConst(FieldPtr, I);
                if (!ElemPtr || !PushReflectedFieldValue(
                        State, Vm, *Reflect, Proxy, Field->ElementType, ElemPtr, Field->ElementSize,
                        Field->SubTypeId, Field->EnumEntries, Proxy->bReadOnly || Field->Meta.bReadOnly))
                {
                    lua_pushnil(State);
                }
                lua_rawseti(State, -2, static_cast<lua_Integer>(I + 1));
            }
            return 1;
        }

        if (!PushReflectedFieldValue(
                State, Vm, *Reflect, Proxy, Field->FieldType, FieldPtr, Field->Size,
                Field->SubTypeId, Field->EnumEntries, Proxy->bReadOnly || Field->Meta.bReadOnly))
        {
            return luaL_error(State, "Unsupported reflected field '%s'", Field->Name.c_str());
        }
        return 1;
    }

    static int LuaReflectedNewIndex(lua_State* State)
    {
        auto* Ud = static_cast<FLuaReflectedUserdata*>(luaL_checkudata(State, 1, KReflectedMetatableName));
        if (!Ud || !Ud->SharedState || !(*Ud->SharedState) || (*Ud->SharedState)->IsDetached())
        {
            return luaL_error(State, "Reflected proxy has been detached");
        }
        auto Proxy = *Ud->SharedState;
        if (Proxy->bReadOnly)
        {
            return luaL_error(State, "Reflected proxy '%s' is read-only", Proxy->TypeName.c_str());
        }

        std::size_t KeyLen = 0;
        const char* KeyPtr = luaL_checklstring(State, 2, &KeyLen);
        const std::string_view FieldName(KeyPtr, KeyLen);

        auto* Vm = GetVmFromState(State);
        if (!Vm)
        {
            return luaL_error(State, "Script VM unavailable");
        }
        auto Reflect = Vm->AcquireReflect();
        if (!Reflect)
        {
            return luaL_error(State, "IReflectRegistry unavailable");
        }
        FReflectTypeDesc TypeDesc;
        if (!Reflect->GetTypeDesc(Proxy->TypeId, TypeDesc))
        {
            return luaL_error(State, "Reflected type '%s' unregistered", Proxy->TypeName.c_str());
        }
        const FReflectFieldDesc* Field = TypeDesc.FindField(FieldName);
        if (!Field)
        {
            return luaL_error(State, "Field '%s' does not exist on '%s'",
                              std::string(FieldName).c_str(), Proxy->TypeName.c_str());
        }
        if (Field->Meta.bReadOnly)
        {
            return luaL_error(State, "Field '%s.%s' is read-only",
                              Proxy->TypeName.c_str(), Field->Name.c_str());
        }

        auto* BaseBytes = static_cast<std::byte*>(Proxy->InstancePtr);
        void* FieldPtr  = BaseBytes + Field->Offset;

        if (Field->FieldType == EReflectFieldType::Array)
        {
            if (!lua_istable(State, 3))
            {
                return luaL_error(State, "Expected array table for reflected array '%s'", Field->Name.c_str());
            }
            const std::size_t NewLen = static_cast<std::size_t>(lua_rawlen(State, 3));
            Field->ArrayOps.Resize(FieldPtr, NewLen);
            std::string WriteErr;
            for (std::size_t I = 0; I < NewLen; ++I)
            {
                lua_rawgeti(State, 3, static_cast<lua_Integer>(I + 1));
                void* ElemPtr = Field->ArrayOps.GetElement(FieldPtr, I);
                const bool bOk = ElemPtr && WriteReflectedFieldValue(
                    State, -1, Field->ElementType, ElemPtr, Field->ElementSize, Field->EnumEntries, WriteErr);
                lua_pop(State, 1);
                if (!bOk)
                {
                    return luaL_error(State, "%s", WriteErr.c_str());
                }
            }
            return 0;
        }

        std::string WriteErr;
        if (!WriteReflectedFieldValue(
                State, 3, Field->FieldType, FieldPtr, Field->Size, Field->EnumEntries, WriteErr))
        {
            return luaL_error(State, "%s", WriteErr.c_str());
        }
        return 0;
    }

    // ── Data Members ─────────────────────────────────────────────────────────────────────────────

    std::uint64_t             VmId = 0;
    FScriptVMDesc             Desc{};
    const FServiceRegistry*   Services = nullptr;
    std::atomic<std::size_t>* ActiveCount = nullptr;
    FLuaAllocatorState        AllocState{};
    lua_State*                L = nullptr;

    std::uint64_t             InstructionLimit = 0;
    int                       CallDepth = 0;
    bool                      bInstructionLimitTriggered = false;

    std::uint64_t             NextHandleId = 1;
    std::unordered_map<std::uint64_t, FHandleEntry>                             ObjectHandles;
    std::unordered_map<std::uint64_t, FHandleEntry>                             FunctionHandles;
    std::unordered_map<std::uint64_t, std::shared_ptr<FLuaReflectedProxyState>> ReflectedProxies;
    std::unordered_map<std::string, std::shared_ptr<FLuaHostFnSlot>>            HostFunctions;
};

// ── Lua 5.4 Runtime Service & Module ─────────────────────────────────────────────────────────────

class FLua54ScriptModule final : public IModule, public IScriptRuntime
{
public:
    bool Startup(FModuleContext& Context) override
    {
        Services = &Context.Services;
        bStopping.store(false, std::memory_order_release);
        if (!Context.Services.Register<IScriptRuntime>(this))
        {
            if (auto Log = Context.Services.Acquire<ILog>())
            {
                Log->Error("Script.Lua54", "IScriptRuntime registration failed");
            }
            return false;
        }
        return true;
    }

    void RequestStop(FModuleContext&) noexcept override
    {
        bStopping.store(true, std::memory_order_release);
    }

    EModuleStopStatus PollStop(FModuleContext&) noexcept override
    {
        // All VMs must be destroyed by callers while holding a runtime lease; once active VM count is 0, ready.
        return ActiveVMCount.load(std::memory_order_acquire) == 0u
            ? EModuleStopStatus::Ready
            : EModuleStopStatus::Pending;
    }

    void Shutdown(FModuleContext&) noexcept override
    {
        Services = nullptr;
    }

    const FScriptBackendInfo& GetBackendInfo() const noexcept override
    {
        return GetLua54BackendInfo();
    }

    TScriptResult<std::unique_ptr<IScriptVM>> CreateVM(const FScriptVMDesc& Desc) override
    {
        if (bStopping.load(std::memory_order_acquire))
        {
            return TScriptResult<std::unique_ptr<IScriptVM>>::Fail(
                EScriptErrorCode::VmDisposed, "Script runtime is stopping");
        }

        const std::uint64_t Id = NextVmId.fetch_add(1u, std::memory_order_relaxed);
        auto Vm = std::make_unique<FLua54VM>(Id, Desc, Services, &ActiveVMCount);
        auto InitRes = Vm->Initialize();
        if (!InitRes)
        {
            return TScriptResult<std::unique_ptr<IScriptVM>>::Fail(std::move(InitRes.Error));
        }
        return TScriptResult<std::unique_ptr<IScriptVM>>::Ok(std::move(Vm));
    }

    std::size_t GetActiveVMCount() const noexcept override
    {
        return ActiveVMCount.load(std::memory_order_acquire);
    }

private:
    const FServiceRegistry*    Services = nullptr;
    std::atomic<bool>          bStopping{ false };
    std::atomic<std::uint64_t> NextVmId{ 1 };
    std::atomic<std::size_t>   ActiveVMCount{ 0 };
};

constexpr const char* KScriptLua54Deps[] = { nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FLua54ScriptModule, MAHO_LOGICAL_MODULE_NAME, KScriptLua54Deps)
