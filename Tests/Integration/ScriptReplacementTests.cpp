// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Build-time replacement test verifying `OVERRIDES Script=AlternativeScriptBackend` (R1-4).
#include <Core/Diagnostics/Assertion.h>
#include <EntryPoint.h>
#include <Script/IScript.h>

#include <cstdio>

namespace
{

using namespace Maho;

class FScriptReplacementTestApp final : public FEngineBase
{
protected:
    int OnRun() override
    {
        auto Runtime = GetScriptRuntime();
        MAHO_VERIFY(Runtime);

        const FScriptBackendInfo& Info = Runtime->GetBackendInfo();
        MAHO_VERIFY(Info.Language == "MockJS");
        MAHO_VERIFY(Info.BackendName == "AlternativeScriptBackend");
        MAHO_VERIFY(Info.DefaultExtension == ".mjs");
        MAHO_VERIFY(HasScriptCapability(Info.Capabilities, EScriptCapability::EvalSource));
        MAHO_VERIFY(!HasScriptCapability(Info.Capabilities, EScriptCapability::PrecompileBytecode));

        auto VmRes = Runtime->CreateVM(FScriptVMDesc{ .Name = "AltVM" });
        MAHO_VERIFY(VmRes && VmRes.Value);
        auto& Vm = *VmRes.Value;
        MAHO_VERIFY(Runtime->GetActiveVMCount() == 1u);

        auto EvalRes = Vm.ExecuteSource("hello");
        MAHO_VERIFY(EvalRes && EvalRes.Value.AsString() == "alt:hello");

        // Unsupported capability reports clean structured error
        auto CompileRes = Vm.CompileSource("hello");
        MAHO_VERIFY(!CompileRes && CompileRes.Error.Code == EScriptErrorCode::UnsupportedCapability);

        // Globals & host functions work identically through the abstract contract
        MAHO_VERIFY(Vm.SetGlobal("answer", FScriptValue::MakeInt(42)));
        auto GlobalRes = Vm.GetGlobal("answer");
        MAHO_VERIFY(GlobalRes && GlobalRes.Value.AsInt() == 42);

        MAHO_VERIFY(Vm.RegisterHostFunction(
            "app", "echo",
            [](const FScriptHostCallContext&, const std::vector<FScriptValue>& Args)
            {
                return TScriptResult<FScriptValue>::Ok(
                    Args.empty() ? FScriptValue::MakeNull() : Args[0]);
            }));
        auto CallRes = Vm.CallFunction("app", "echo", { FScriptValue::MakeString("swapped") });
        MAHO_VERIFY(CallRes && CallRes.Value.AsString() == "swapped");

        VmRes.Value.reset();
        MAHO_VERIFY(Runtime->GetActiveVMCount() == 0u);

        std::printf("[ScriptReplacementTests] PASS\n");
        return 0;
    }
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FScriptReplacementTestApp)
