// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Language-agnostic scripting layer contract (`Script` logical module).
///
/// Architectural contract (R1):
///   - `Maho::Script` is a pure header-only interface with ZERO language-runtime or OS SDK headers.
///   - Any scripting language backend (Lua 5.4 default, Python, JavaScript, C#, Luau, etc.)
///     implements `IScriptRuntime` + `IScriptVM` under the logical module name `"Script"` and can
///     be swapped at build time via `maho_link_plugins(... OVERRIDES Script=<BackendTarget>)`
///     without modifying consumers.
///   - Threading & lifecycle (R0-3):
///     * `IScriptRuntime` is thread-safe for querying backend info and creating/destroying VMs.
///     * Each `IScriptVM` is single-thread affine (caller serializes access per VM). Backends must
///       not spawn private business threads; async integration routes through `Runtime/Async` Mailboxes.
///     * Hold a valid `TServiceLease<IScriptRuntime>` for the entire lifetime of any `IScriptVM`
///       created from it; destroy all VMs before returning the final lease / shutting down the module.
///     * No exceptions cross the `IScriptRuntime` / `IScriptVM` boundary; all failures return
///       structured `TScriptResult`.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Script/ScriptTypes.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief One isolated script virtual machine / execution environment.
class IScriptVM
{
public:
    virtual ~IScriptVM() = default;

    /// @brief Process-unique non-zero VM identifier stamped into every `FScriptObjectRef` / `FScriptFunctionRef`.
    [[nodiscard]] virtual std::uint64_t GetId() const noexcept = 0;

    /// @brief Human-readable VM name from `FScriptVMDesc::Name`.
    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

    /// @brief Backend identity & capabilities (same as owning runtime).
    [[nodiscard]] virtual const FScriptBackendInfo& GetBackendInfo() const noexcept = 0;

    // ── Execution, Precompilation & Module Management ───────────────────────────────────────────

    /// @brief Executes a UTF-8 source chunk and returns its result value (or `Null` if none).
    [[nodiscard]] virtual TScriptResult<FScriptValue> ExecuteSource(
        std::string_view Source, std::string_view ChunkName = "<inline>") = 0;

    /// @brief Compiles UTF-8 source into backend-specific bytecode without executing it.
    [[nodiscard]] virtual TScriptResult<FScriptBytecode> CompileSource(
        std::string_view Source, std::string_view ChunkName = "<chunk>", bool bStripDebugInfo = false) = 0;

    /// @brief Executes precompiled bytecode previously produced by `CompileSource` (or offline tools).
    [[nodiscard]] virtual TScriptResult<FScriptValue> ExecuteBytecode(
        std::span<const std::byte> Bytecode, std::string_view ChunkName = "<bytecode>") = 0;

    /// @brief Loads (or returns cached) logical module via `SourceLoader` / `IVFS` search paths.
    [[nodiscard]] virtual TScriptResult<FScriptValue> LoadModule(std::string_view ModuleName) = 0;

    /// @brief Invalidates cached module state and reloads it from `SourceLoader` / `IVFS`.
    [[nodiscard]] virtual TScriptResult<FScriptValue> ReloadModule(std::string_view ModuleName) = 0;

    // ── Globals, Functions & Object Operations ──────────────────────────────────────────────────

    /// @brief Sets a global variable in the VM root scope.
    [[nodiscard]] virtual TScriptResult<void> SetGlobal(
        std::string_view Name, const FScriptValue& Value) = 0;

    /// @brief Reads a global variable from the VM root scope (`Null` when absent).
    [[nodiscard]] virtual TScriptResult<FScriptValue> GetGlobal(std::string_view Name) = 0;

    /// @brief Calls a function by namespace/module path (`""` for global scope) and function name.
    ///
    /// Dotted namespaces (e.g., `"gameplay.rules"`) traverse nested containers/modules uniformly
    /// across Lua, Python, JavaScript, and C#.
    [[nodiscard]] virtual TScriptResult<FScriptValue> CallFunction(
        std::string_view NamespaceOrModule,
        std::string_view FunctionName,
        const std::vector<FScriptValue>& Args = {}) = 0;

    /// @brief Invokes a previously captured script function / closure handle.
    [[nodiscard]] virtual TScriptResult<FScriptValue> Invoke(
        FScriptFunctionRef Function, const std::vector<FScriptValue>& Args = {}) = 0;

    /// @brief Invokes a named method on a script object handle.
    [[nodiscard]] virtual TScriptResult<FScriptValue> InvokeMethod(
        FScriptObjectRef Object,
        std::string_view MethodName,
        const std::vector<FScriptValue>& Args = {}) = 0;

    /// @brief Reads a named property / field from a script object handle.
    [[nodiscard]] virtual TScriptResult<FScriptValue> GetProperty(
        FScriptObjectRef Object, std::string_view PropertyName) = 0;

    /// @brief Writes a named property / field on a script object handle.
    [[nodiscard]] virtual TScriptResult<void> SetProperty(
        FScriptObjectRef Object, std::string_view PropertyName, const FScriptValue& Value) = 0;

    /// @brief Releases a script object handle pinned in this VM. Safe to call with an invalid handle.
    virtual void ReleaseObject(FScriptObjectRef Object) noexcept = 0;

    /// @brief Releases a script function handle pinned in this VM. Safe to call with an invalid handle.
    virtual void ReleaseFunction(FScriptFunctionRef Function) noexcept = 0;

    // ── Host C++ Bindings & Reflect Bridge ──────────────────────────────────────────────────────

    /// @brief Exposes a C++ callback into script space under `Namespace` (`""` = global scope).
    ///
    /// Nested dotted namespaces (e.g., `"engine.audio"`) are created automatically.
    [[nodiscard]] virtual TScriptResult<void> RegisterHostFunction(
        std::string_view Namespace, std::string_view FunctionName, FScriptHostFunction Callback) = 0;

    /// @brief Removes a previously registered host function.
    [[nodiscard]] virtual TScriptResult<void> UnregisterHostFunction(
        std::string_view Namespace, std::string_view FunctionName) = 0;

    /// @brief Wraps a live C++ struct instance described in `IReflectRegistry` as a script object.
    ///
    /// Reads/writes on the returned `FScriptObjectRef` directly read/mutate the underlying C++ fields
    /// (`Bool`, `Int32/UInt32/Int64/UInt64`, `Float/Double`, `String`, `Vec2/3/4`, `Enum`, `Struct`,
    /// `Array`), obeying `bReadOnly` metadata. The caller guarantees `InstancePtr` outlives active
    /// script accesses or invalidates the proxy via `DetachReflectedProxy`.
    [[nodiscard]] virtual TScriptResult<FScriptObjectRef> CreateReflectedProxy(
        const void* TypeId, void* InstancePtr, bool bReadOnly = false) = 0;

    /// @brief Convenience overload resolving `TypeName` via `IReflectRegistry::GetTypeDescByName`.
    [[nodiscard]] virtual TScriptResult<FScriptObjectRef> CreateReflectedProxyByName(
        std::string_view TypeName, void* InstancePtr, bool bReadOnly = false) = 0;

    /// @brief Detaches a reflected proxy from its C++ instance so subsequent script accesses safely
    ///        fail instead of dereferencing freed memory.
    virtual void DetachReflectedProxy(FScriptObjectRef Proxy) noexcept = 0;

    // ── Quotas, GC & Telemetry ──────────────────────────────────────────────────────────────────

    /// @brief Updates per-call instruction/operation budget (`0` = unlimited).
    virtual void SetInstructionLimit(std::uint64_t MaxInstructionsPerCall) noexcept = 0;

    /// @brief Updates hard memory ceiling in bytes (`0` = unlimited).
    virtual void SetMemoryLimit(std::size_t MaxMemoryBytes) noexcept = 0;

    /// @brief Performs a full garbage collection cycle.
    virtual void CollectGarbage() = 0;

    /// @brief Advances incremental GC within an approximate step/millisecond budget.
    virtual void StepGC(std::uint32_t BudgetSteps) = 0;

    /// @brief Returns current memory and allocation statistics for this VM.
    [[nodiscard]] virtual FScriptMemoryStats GetMemoryStats() const noexcept = 0;
};

/// @brief Service published by the `"Script"` logical module.
///
/// Acts as the backend-agnostic factory and capability discovery point for scripting VMs.
class IScriptRuntime
{
protected:
    virtual ~IScriptRuntime() = default;

public:
    /// @brief Returns static identity and capability flags of the active scripting backend.
    [[nodiscard]] virtual const FScriptBackendInfo& GetBackendInfo() const noexcept = 0;

    /// @brief Creates a new isolated `IScriptVM` configured by `Desc`.
    ///
    /// Returns failure if the runtime is stopping, if `Desc` requests an unsupported capability
    /// constraint, or if VM initialization fails.
    [[nodiscard]] virtual TScriptResult<std::unique_ptr<IScriptVM>> CreateVM(
        const FScriptVMDesc& Desc = {}) = 0;

    /// @brief Number of live VMs currently created by this runtime.
    [[nodiscard]] virtual std::size_t GetActiveVMCount() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<IScriptRuntime> GetScriptRuntime(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IScriptRuntime>();
}

} // namespace Maho
