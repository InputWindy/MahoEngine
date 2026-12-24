// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Alternative `Script` module backend verifying R1-4 build-time language backend replacement
///        (`OVERRIDES Script=AlternativeScriptBackend`) without modifying consumer code.
///
/// Simulates a non-Lua backend (e.g., Python / JavaScript / C# / custom DSL) implementing the exact
/// same `IScriptRuntime` + `IScriptVM` abstraction contract.
#include <Core/Module/Module.h>
#include <Script/IScript.h>

#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>

namespace
{

using namespace Maho;

const FScriptBackendInfo& GetAlternativeBackendInfo() noexcept
{
    static const FScriptBackendInfo Info = []()
    {
        FScriptBackendInfo B;
        B.Language         = "MockJS";
        B.BackendName      = "AlternativeScriptBackend";
        B.LanguageVersion  = "1.0.0";
        B.DefaultExtension = ".mjs";
        B.Capabilities     = EScriptCapability::EvalSource
                           | EScriptCapability::HostFunctions
                           | EScriptCapability::MultiVM;
        return B;
    }();
    return Info;
}

class FAlternativeScriptVM final : public IScriptVM
{
public:
    FAlternativeScriptVM(std::uint64_t InId, std::string InName, std::atomic<std::size_t>* InCounter)
        : VmId(InId), Name(std::move(InName)), Counter(InCounter)
    {
        if (Counter)
        {
            Counter->fetch_add(1u, std::memory_order_relaxed);
        }
    }

    ~FAlternativeScriptVM() override
    {
        if (Counter)
        {
            Counter->fetch_sub(1u, std::memory_order_relaxed);
        }
    }

    std::uint64_t GetId() const noexcept override { return VmId; }
    std::string_view GetName() const noexcept override { return Name; }
    const FScriptBackendInfo& GetBackendInfo() const noexcept override { return GetAlternativeBackendInfo(); }

    TScriptResult<FScriptValue> ExecuteSource(std::string_view Source, std::string_view) override
    {
        return TScriptResult<FScriptValue>::Ok(FScriptValue::MakeString("alt:" + std::string(Source)));
    }

    TScriptResult<FScriptBytecode> CompileSource(std::string_view, std::string_view, bool) override
    {
        return TScriptResult<FScriptBytecode>::Fail(
            EScriptErrorCode::UnsupportedCapability, "Bytecode compilation not supported");
    }

    TScriptResult<FScriptValue> ExecuteBytecode(std::span<const std::byte>, std::string_view) override
    {
        return TScriptResult<FScriptValue>::Fail(
            EScriptErrorCode::UnsupportedCapability, "Bytecode execution not supported");
    }

    TScriptResult<FScriptValue> LoadModule(std::string_view ModuleName) override
    {
        return TScriptResult<FScriptValue>::Ok(FScriptValue::MakeString("module:" + std::string(ModuleName)));
    }

    TScriptResult<FScriptValue> ReloadModule(std::string_view ModuleName) override
    {
        return LoadModule(ModuleName);
    }

    TScriptResult<void> SetGlobal(std::string_view Key, const FScriptValue& Value) override
    {
        Globals[std::string(Key)] = Value;
        return TScriptResult<void>::Ok();
    }

    TScriptResult<FScriptValue> GetGlobal(std::string_view Key) override
    {
        if (const auto It = Globals.find(std::string(Key)); It != Globals.end())
        {
            return TScriptResult<FScriptValue>::Ok(It->second);
        }
        return TScriptResult<FScriptValue>::Ok(FScriptValue::MakeNull());
    }

    TScriptResult<FScriptValue> CallFunction(
        std::string_view NamespaceOrModule,
        std::string_view FunctionName,
        const std::vector<FScriptValue>& Args) override
    {
        const std::string Key = std::string(NamespaceOrModule) + "::" + std::string(FunctionName);
        if (const auto It = HostFns.find(Key); It != HostFns.end() && It->second)
        {
            FScriptHostCallContext Ctx{ this, NamespaceOrModule, FunctionName };
            return It->second(Ctx, Args);
        }
        return TScriptResult<FScriptValue>::Fail(EScriptErrorCode::FunctionNotFound, "Function not found");
    }

    TScriptResult<FScriptValue> Invoke(FScriptFunctionRef, const std::vector<FScriptValue>&) override
    {
        return TScriptResult<FScriptValue>::Fail(EScriptErrorCode::InvalidHandle, "Invalid handle");
    }

    TScriptResult<FScriptValue> InvokeMethod(
        FScriptObjectRef, std::string_view, const std::vector<FScriptValue>&) override
    {
        return TScriptResult<FScriptValue>::Fail(EScriptErrorCode::InvalidHandle, "Invalid handle");
    }

    TScriptResult<FScriptValue> GetProperty(FScriptObjectRef, std::string_view) override
    {
        return TScriptResult<FScriptValue>::Fail(EScriptErrorCode::InvalidHandle, "Invalid handle");
    }

    TScriptResult<void> SetProperty(FScriptObjectRef, std::string_view, const FScriptValue&) override
    {
        return TScriptResult<void>::Fail(EScriptErrorCode::InvalidHandle, "Invalid handle");
    }

    void ReleaseObject(FScriptObjectRef) noexcept override {}
    void ReleaseFunction(FScriptFunctionRef) noexcept override {}

    TScriptResult<void> RegisterHostFunction(
        std::string_view Namespace, std::string_view FunctionName, FScriptHostFunction Callback) override
    {
        HostFns[std::string(Namespace) + "::" + std::string(FunctionName)] = std::move(Callback);
        return TScriptResult<void>::Ok();
    }

    TScriptResult<void> UnregisterHostFunction(
        std::string_view Namespace, std::string_view FunctionName) override
    {
        const std::string Key = std::string(Namespace) + "::" + std::string(FunctionName);
        return HostFns.erase(Key) > 0
            ? TScriptResult<void>::Ok()
            : TScriptResult<void>::Fail(EScriptErrorCode::FunctionNotFound, "Function not found");
    }

    TScriptResult<FScriptObjectRef> CreateReflectedProxy(const void*, void*, bool) override
    {
        return TScriptResult<FScriptObjectRef>::Fail(
            EScriptErrorCode::UnsupportedCapability, "Reflect bridge not supported");
    }

    TScriptResult<FScriptObjectRef> CreateReflectedProxyByName(std::string_view, void*, bool) override
    {
        return TScriptResult<FScriptObjectRef>::Fail(
            EScriptErrorCode::UnsupportedCapability, "Reflect bridge not supported");
    }

    void DetachReflectedProxy(FScriptObjectRef) noexcept override {}
    void SetInstructionLimit(std::uint64_t) noexcept override {}
    void SetMemoryLimit(std::size_t) noexcept override {}
    void CollectGarbage() override {}
    void StepGC(std::uint32_t) override {}
    FScriptMemoryStats GetMemoryStats() const noexcept override { return {}; }

private:
    std::uint64_t                                       VmId = 0;
    std::string                                         Name;
    std::atomic<std::size_t>*                           Counter = nullptr;
    std::unordered_map<std::string, FScriptValue>       Globals;
    std::unordered_map<std::string, FScriptHostFunction> HostFns;
};

class FAlternativeScriptModule final : public IModule, public IScriptRuntime
{
public:
    bool Startup(FModuleContext& Context) override
    {
        return Context.Services.Register<IScriptRuntime>(this);
    }

    EModuleStopStatus PollStop(FModuleContext&) noexcept override
    {
        return ActiveVMs.load() == 0u ? EModuleStopStatus::Ready : EModuleStopStatus::Pending;
    }

    void Shutdown(FModuleContext&) noexcept override {}

    const FScriptBackendInfo& GetBackendInfo() const noexcept override
    {
        return GetAlternativeBackendInfo();
    }

    TScriptResult<std::unique_ptr<IScriptVM>> CreateVM(const FScriptVMDesc& Desc) override
    {
        const std::uint64_t Id = NextVmId.fetch_add(1u, std::memory_order_relaxed);
        return TScriptResult<std::unique_ptr<IScriptVM>>::Ok(
            std::make_unique<FAlternativeScriptVM>(Id, Desc.Name, &ActiveVMs));
    }

    std::size_t GetActiveVMCount() const noexcept override { return ActiveVMs.load(); }

private:
    std::atomic<std::uint64_t> NextVmId{ 1 };
    std::atomic<std::size_t>   ActiveVMs{ 0 };
};

constexpr const char* KAltScriptDeps[] = { nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FAlternativeScriptModule, MAHO_LOGICAL_MODULE_NAME, KAltScriptDeps)
