// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Language-agnostic script runtime capability flags, VM configuration, diagnostics,
///        error codes, and memory statistics shared by all `Script` backends.
#pragma once

#include <Script/ScriptValue.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief Capability bitmask exposed by a `Script` backend so callers can negotiate optional
///        language/VM features (e.g., Lua vs Python vs JavaScript vs C# AOT) without hardcoding
///        backend names.
enum class EScriptCapability : std::uint32_t
{
    None               = 0u,
    EvalSource         = 1u << 0u, ///< Supports executing UTF-8 source text at runtime
    PrecompileBytecode = 1u << 1u, ///< Supports compiling source to backend-specific bytecode
    ExecuteBytecode    = 1u << 2u, ///< Supports loading and running precompiled bytecode
    HotReload          = 1u << 3u, ///< Supports reloading loaded script modules in-place
    Sandboxing         = 1u << 4u, ///< Supports restricting filesystem/OS/native-FFI access
    InstructionLimit   = 1u << 5u, ///< Supports aborting runaway scripts by instruction/step quota
    MemoryLimit        = 1u << 6u, ///< Supports hard per-VM heap byte limits
    MultiVM            = 1u << 7u, ///< Supports multiple isolated VMs inside one process
    IncrementalGC      = 1u << 8u, ///< Supports incremental / budgeted GC stepping
    ReflectBridge      = 1u << 9u, ///< Supports live `IReflectRegistry` struct/field proxying
    HostFunctions      = 1u << 10u, ///< Supports registering C++ callbacks callable from scripts
};

[[nodiscard]] constexpr EScriptCapability operator|(EScriptCapability A, EScriptCapability B) noexcept
{
    return static_cast<EScriptCapability>(static_cast<std::uint32_t>(A) | static_cast<std::uint32_t>(B));
}

[[nodiscard]] constexpr EScriptCapability operator&(EScriptCapability A, EScriptCapability B) noexcept
{
    return static_cast<EScriptCapability>(static_cast<std::uint32_t>(A) & static_cast<std::uint32_t>(B));
}

[[nodiscard]] constexpr bool HasScriptCapability(EScriptCapability Mask, EScriptCapability Flag) noexcept
{
    return (static_cast<std::uint32_t>(Mask) & static_cast<std::uint32_t>(Flag)) != 0u;
}

/// @brief Standardized error codes returned by every `Script` backend.
enum class EScriptErrorCode : std::uint16_t
{
    Ok = 0,
    InvalidArgument,
    UnsupportedCapability,
    ModuleNotFound,
    SyntaxError,
    RuntimeError,
    TypeMismatch,
    MemoryLimitExceeded,
    InstructionLimitExceeded,
    SandboxViolation,
    InvalidHandle,
    FunctionNotFound,
    PropertyNotFound,
    HostCallbackError,
    VmDisposed,
    InternalError,
};

/// @brief Sandbox policy for a newly created `IScriptVM`.
enum class EScriptSandboxMode : std::uint8_t
{
    /// Default: blocks OS process spawning, arbitrary host filesystem I/O, native FFI/DLL loading,
    /// and unsafe debug introspection. Module loading routes through the configured source loader / VFS.
    Strict = 0,
    /// Permits backend standard libraries (still subject to memory/instruction limits if configured).
    Trusted = 1,
};

/// @brief Static descriptor identifying the active `Script` backend implementation.
struct FScriptBackendInfo
{
    std::string       Language;          ///< Canonical language name: "Lua", "Python", "JavaScript", "CSharp", ...
    std::string       BackendName;       ///< Implementation identifier, e.g. "Lua54", "QuickJS", "CPython", "CoreCLR"
    std::string       LanguageVersion;   ///< Language/runtime version, e.g. "5.4.7"
    std::string       DefaultExtension;  ///< Canonical source extension with dot, e.g. ".lua", ".py", ".js", ".cs"
    EScriptCapability Capabilities = EScriptCapability::None;
};

/// @brief Structured diagnostic returned on failure (or warning callbacks).
struct FScriptError
{
    EScriptErrorCode Code    = EScriptErrorCode::Ok;
    std::string      Message;
    std::string      SourceName; ///< Virtual path or chunk identifier, when known
    std::int32_t     Line    = 0; ///< 1-based line number, or 0 if unavailable
    std::string      StackTrace;

    [[nodiscard]] bool IsOk() const noexcept { return Code == EScriptErrorCode::Ok; }
};

/// @brief Language-agnostic result wrapper (never throws across module boundaries).
template <typename T>
struct TScriptResult
{
    bool         bOk = false;
    T            Value{};
    FScriptError Error{};

    [[nodiscard]] explicit operator bool() const noexcept { return bOk; }

    [[nodiscard]] static TScriptResult Ok(T InValue)
    {
        TScriptResult Out;
        Out.bOk   = true;
        Out.Value = std::move(InValue);
        return Out;
    }

    [[nodiscard]] static TScriptResult Fail(FScriptError InError)
    {
        TScriptResult Out;
        Out.bOk   = false;
        Out.Error = std::move(InError);
        if (Out.Error.Code == EScriptErrorCode::Ok)
        {
            Out.Error.Code = EScriptErrorCode::InternalError;
        }
        return Out;
    }

    [[nodiscard]] static TScriptResult Fail(
        EScriptErrorCode Code, std::string Message, std::string SourceName = {},
        std::int32_t Line = 0, std::string StackTrace = {})
    {
        FScriptError Err;
        Err.Code       = Code;
        Err.Message    = std::move(Message);
        Err.SourceName = std::move(SourceName);
        Err.Line       = Line;
        Err.StackTrace = std::move(StackTrace);
        return Fail(std::move(Err));
    }
};

/// @brief Specialization for operations that return no payload value.
template <>
struct TScriptResult<void>
{
    bool         bOk = false;
    FScriptError Error{};

    [[nodiscard]] explicit operator bool() const noexcept { return bOk; }

    [[nodiscard]] static TScriptResult Ok() noexcept
    {
        TScriptResult Out;
        Out.bOk = true;
        return Out;
    }

    [[nodiscard]] static TScriptResult Fail(FScriptError InError)
    {
        TScriptResult Out;
        Out.bOk   = false;
        Out.Error = std::move(InError);
        if (Out.Error.Code == EScriptErrorCode::Ok)
        {
            Out.Error.Code = EScriptErrorCode::InternalError;
        }
        return Out;
    }

    [[nodiscard]] static TScriptResult Fail(
        EScriptErrorCode Code, std::string Message, std::string SourceName = {},
        std::int32_t Line = 0, std::string StackTrace = {})
    {
        FScriptError Err;
        Err.Code       = Code;
        Err.Message    = std::move(Message);
        Err.SourceName = std::move(SourceName);
        Err.Line       = Line;
        Err.StackTrace = std::move(StackTrace);
        return Fail(std::move(Err));
    }
};

/// @brief Memory & GC telemetry reported by an `IScriptVM`.
struct FScriptMemoryStats
{
    std::size_t   CurrentBytes     = 0;
    std::size_t   PeakBytes        = 0;
    std::size_t   LimitBytes       = 0; ///< 0 means unlimited
    std::uint64_t AllocationCount  = 0;
    std::uint64_t FreeCount        = 0;
    std::uint64_t FailedAllocCount = 0;
};

/// @brief Optional external module source loader callback.
///
/// Given a logical module name (e.g., `"gameplay.units"` or `"/Scripts/main.lua"`), resolves and
/// returns UTF-8 source text plus canonical `OutResolvedPath` (used for diagnostics). Returning
/// `false` causes the VM to fall back to `IVFS` search paths (when VFS is available).
using FScriptSourceLoader = std::function<bool(
    std::string_view ModuleName, std::string& OutSource, std::string& OutResolvedPath)>;

/// @brief Optional print / diagnostic sink attached to a VM (defaults to `ILog` when available).
using FScriptPrintSink = std::function<void(std::string_view Message)>;

/// @brief Creation parameters for one isolated `IScriptVM`.
struct FScriptVMDesc
{
    std::string        Name = "Default";
    EScriptSandboxMode SandboxMode = EScriptSandboxMode::Strict;

    /// Hard memory ceiling in bytes enforced by backends with `EScriptCapability::MemoryLimit`.
    /// 0 = unlimited.
    std::size_t        MaxMemoryBytes = 0;

    /// Per-call instruction/operation budget enforced by backends with
    /// `EScriptCapability::InstructionLimit`. 0 = unlimited.
    std::uint64_t      MaxInstructionsPerCall = 0;

    /// Virtual directory prefixes searched via `IVFS` when resolving logical module names
    /// (e.g., `"/Scripts"` resolves `"gameplay.ai"` to `"/Scripts/gameplay/ai<ext>"`).
    std::vector<std::string> ModuleSearchPaths{ "/Scripts", "/" };

    /// Optional custom source resolver invoked before `IVFS` lookup.
    FScriptSourceLoader SourceLoader;

    /// Optional sink for script print/stdout output. When empty, backends forward to `ILog`.
    FScriptPrintSink    PrintSink;
};

/// @brief Execution context passed to C++ host functions invoked from scripts.
struct FScriptHostCallContext
{
    class IScriptVM* VM = nullptr;
    std::string_view Namespace;
    std::string_view FunctionName;
};

/// @brief C++ callback signature exposed to script code via `IScriptVM::RegisterHostFunction`.
///
/// Must not throw exceptions across the script boundary; report errors via `TScriptResult::Fail`.
using FScriptHostFunction = std::function<TScriptResult<FScriptValue>(
    const FScriptHostCallContext& Context, const std::vector<FScriptValue>& Args)>;

/// @brief Result of compiling script source to backend-specific bytecode.
struct FScriptBytecode
{
    std::string            BackendName;
    std::string            LanguageVersion;
    std::vector<std::byte> Bytes;
};

} // namespace Maho
