// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Language-agnostic contract & integration tests for `Maho::Script` (default Lua 5.4 backend).
///
/// Exercises:
///   1. Backend discovery & capability negotiation (`FScriptBackendInfo`).
///   2. Source evaluation, syntax/runtime error diagnostics with line & stack trace.
///   3. Bidirectional value marshalling (Null, Bool, Int64, Double, String, Bytes, 0-based Array, Map).
///   4. Precompiled bytecode round-trip (`CompileSource` -> `ExecuteBytecode`).
///   5. VFS module loading (`require`) & hot-reload (`ReloadModule`), plus custom `SourceLoader`.
///   6. Host C++ function registration (dotted namespaces), script closures (`FScriptFunctionRef`),
///      and object handles (`FScriptObjectRef` with `InvokeMethod` / `GetProperty` / `SetProperty`).
///   7. Live `IReflectRegistry` bridge (read/write fields, nested structs, enums, arrays, read-only
///      protection, and safe `DetachReflectedProxy`).
///   8. Strict sandbox enforcement (`io`, `os.execute`, `dofile`, `loadfile`, `package.loadlib` blocked).
///   9. Runaway loop protection (`MaxInstructionsPerCall`) & `FMemory` hard heap ceiling (`MaxMemoryBytes`).
///  10. Multi-VM isolation, cross-VM handle rejection, GC stepping, and clean teardown.
#include <Core/Diagnostics/Assertion.h>
#include <EntryPoint.h>
#include <Reflect/IReflect.h>
#include <Script/IScript.h>
#include <VFS/IVFS.h>

#include <cmath>
#include <cstdio>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{

using namespace Maho;

enum class ETestUnitRole : std::uint8_t
{
    Infantry = 0,
    Armor    = 1,
    Air      = 2,
};

struct FTestVec2
{
    float X = 0.0f;
    float Y = 0.0f;
};

struct FTestWeaponStats
{
    std::int32_t Damage = 25;
    float        Range  = 6.5f;
};

struct FTestUnitConfig
{
    std::string              Name    = "Trooper";
    std::int32_t             Health  = 100;
    float                    Speed   = 3.5f;
    bool                     bActive = true;
    ETestUnitRole            Role    = ETestUnitRole::Infantry;
    FTestVec2                Pos{ 1.0f, 2.0f };
    FTestWeaponStats         Weapon{};
    std::vector<std::int32_t> Tags{ 10, 20, 30 };
    std::int32_t             ImmutableId = 42;
};

void WriteVfsText(IVirtualFileSystem& Vfs, std::string_view Path, std::string_view Content)
{
    const auto* Ptr = reinterpret_cast<const std::byte*>(Content.data());
    MAHO_VERIFY(Vfs.WriteFile(Path, std::span<const std::byte>(Ptr, Content.size())));
}

void CheckReloadRecovery(IScriptRuntime& Runtime)
{
    constexpr std::string_view Name = "gameplay.round";
    constexpr std::string_view Original = R"(
        local n = 0
        return { step = function() n = n + 1 return n end }
    )";
    constexpr std::string_view Broken = R"(
        package.loaded[...] = { step = function() return -1 end }
        error('incomplete rules')
    )";
    std::string_view Source = Original;
    FScriptVMDesc Desc;
    Desc.SourceLoader = [&](std::string_view Key, std::string& Out, std::string& Path)
    {
        if (Key != Name) { return false; }
        if (Source.empty()) { throw std::runtime_error("source unavailable"); }
        Out = Source;
        Path = "round.lua";
        return true;
    };
    Desc.Name = "FirstWorld";
    auto First = Runtime.CreateVM(Desc);
    Desc.Name = "OtherWorld";
    auto Other = Runtime.CreateVM(Desc);
    MAHO_VERIFY(First && First.Value && Other && Other.Value);

    const auto Start = [](IScriptVM& Vm)
    {
        auto Result = Vm.ExecuteSource("saved = require('gameplay.round') return saved.step()");
        MAHO_VERIFY(Result && Result.Value.AsInt() == 1);
    };
    const auto CheckOld = [&](IScriptVM& Vm, int Expected)
    {
        auto Next = Vm.CallFunction(Name, "step");
        MAHO_VERIFY(Next && Next.Value.AsInt() == Expected);
        auto Same = Vm.ExecuteSource("return rawequal(require('gameplay.round'), saved)");
        MAHO_VERIFY(Same && Same.Value.AsBool());
    };

    auto& Vm = *First.Value;
    Start(Vm);
    Source = Broken;
    // An interrupted first load must not leave a half-initialized export.
    MAHO_VERIFY(!Other.Value->ReloadModule(Name));
    auto Empty = Other.Value->ExecuteSource("return package.loaded['gameplay.round'] == nil");
    MAHO_VERIFY(Empty && Empty.Value.AsBool());
    Source = Original;
    Start(*Other.Value);

    Source = "return {";
    MAHO_VERIFY(!Vm.ReloadModule(Name));
    CheckOld(Vm, 2);
    Source = Broken;
    auto Failure = Vm.ReloadModule(Name);
    MAHO_VERIFY(!Failure && Failure.Error.Message.find("incomplete rules") != std::string::npos);
    CheckOld(Vm, 3);
    Source = {};
    auto LoaderError = Vm.ReloadModule(Name);
    MAHO_VERIFY(!LoaderError && LoaderError.Error.Code == EScriptErrorCode::RuntimeError);
    CheckOld(Vm, 4);
    Vm.SetInstructionLimit(5000u);
    Source = "while true do end";
    auto Aborted = Vm.ReloadModule(Name);
    MAHO_VERIFY(!Aborted && Aborted.Error.Code == EScriptErrorCode::InstructionLimitExceeded);
    Vm.SetInstructionLimit(0u);
    CheckOld(Vm, 5);

    Source = "return { version = 2 }";
    auto Updated = Vm.ReloadModule(Name);
    MAHO_VERIFY(Updated && Updated.Value.IsMap());
    auto Now = Vm.ExecuteSource("return require('gameplay.round').version");
    MAHO_VERIFY(Now && Now.Value.AsInt() == 2);
    CheckOld(*Other.Value, 2); // The very same source loader, but a separate cache.
    std::printf("[ScriptTests] Reload recovered old export and closure, isolated 2 VMs, retry succeeded\n");
}

void CheckModuleMemoryRecovery(IScriptRuntime& Runtime)
{
    // Longer than Lua's short-string pool, even when this name is cached.
    constexpr std::string_view Name = "gameplay.round.rules.a_long_module_name_for_memory_accounting";
    int Searches = 0;
    bool LongPath = false;
    FScriptVMDesc Desc;
    Desc.Name = "ModuleBudget";
    Desc.SourceLoader = [&](std::string_view Key, std::string& Source, std::string& Path)
    {
        if (Key != Name) { return false; }
        ++Searches;
        Source = "return " + std::to_string(Searches);
        Path = LongPath ? std::string(256 * 1024, 'x') : "round.lua";
        return true;
    };
    auto Created = Runtime.CreateVM(Desc);
    MAHO_VERIFY(Created && Created.Value);
    auto& Vm = *Created.Value;
    auto First = Vm.LoadModule(Name);
    MAHO_VERIFY(First && First.Value.AsInt() == 1 && Searches == 1);
    const auto Before = Vm.GetMemoryStats();
    MAHO_VERIFY(Before.CurrentBytes > 1);
    Vm.SetMemoryLimit(1);
    auto Read = Vm.LoadModule(Name);
    auto Reload = Vm.ReloadModule(Name);
    Vm.SetMemoryLimit(Before.LimitBytes);
    MAHO_VERIFY(!Read && Read.Error.Code == EScriptErrorCode::MemoryLimitExceeded);
    MAHO_VERIFY(!Reload && Reload.Error.Code == EScriptErrorCode::MemoryLimitExceeded);
    MAHO_VERIFY(Vm.GetMemoryStats().FailedAllocCount > Before.FailedAllocCount && Searches == 1);
    auto Cached = Vm.LoadModule(Name);
    MAHO_VERIFY(Cached && Cached.Value.AsInt() == 1 && Searches == 1);

    // The compiled chunk retains its 256 KiB source label. The lower limit
    // rejects that label. The higher limit permits it, but cannot fit the
    // additional 256 KiB path returned by the searcher alongside the chunk.
    LongPath = true;
    for (int Attempt = 0; Attempt < 2; ++Attempt)
    {
        const auto Headroom = (Attempt ? 384u : 64u) * 1024;
        Vm.SetMemoryLimit(Vm.GetMemoryStats().CurrentBytes + Headroom);
        auto OverBudget = Vm.ReloadModule(Name);
        Vm.SetMemoryLimit(Before.LimitBytes);
        MAHO_VERIFY(!OverBudget && OverBudget.Error.Code == EScriptErrorCode::MemoryLimitExceeded);
        MAHO_VERIFY((Vm.GetMemoryStats().PeakBytes >= 256u * 1024) == (Attempt == 1));
        Cached = Vm.LoadModule(Name);
        MAHO_VERIFY(Cached && Cached.Value.AsInt() == 1 && Searches == 2 + Attempt);
    }
    LongPath = false;
    auto Retry = Vm.ReloadModule(Name);
    MAHO_VERIFY(Retry && Retry.Value.AsInt() == 4 && Searches == 4);
    std::printf("[ScriptTests] Module memory limits recovered at name, chunk label and path, retry succeeded\n");
}

void CheckExportDelivery(IScriptRuntime& Runtime)
{
    std::string Source = "return 12";
    FScriptVMDesc Desc;
    Desc.Name = "ExportDelivery";
    Desc.SourceLoader = [&](std::string_view, std::string& Out, std::string& Path)
    {
        Out = Source;
        Path = "export.lua";
        return true;
    };
    auto Created = Runtime.CreateVM(Desc);
    MAHO_VERIFY(Created && Created.Value);
    auto& Vm = *Created.Value;
    auto Old = Vm.LoadModule("rules");
    MAHO_VERIFY(Old && Old.Value.AsInt() == 12);
    auto Live = Vm.ExecuteSource("return function() return 42 end");
    MAHO_VERIFY(Live && Live.Value.IsFunctionRef());

    // Preallocate the Lua table. Only converting the *already loaded*
    // function and object references to host handles should exceed the limit.
    Source = "return candidate";
    for (bool Reload : {false, true})
    {
        MAHO_VERIFY(Vm.ExecuteSource(R"(
            local f, obj = function() end, setmetatable({}, {})
            weak = setmetatable({f, obj}, {__mode = 'v'})
            candidate = {}
            for i=1,32768,2 do candidate[i], candidate[i+1] = f, obj end
            package.loaded.cached = candidate
        )"));
        Vm.CollectGarbage();
        const auto Before = Vm.GetMemoryStats();
        Vm.SetMemoryLimit(Before.CurrentBytes + 64u * 1024);
        auto Failed = Reload ? Vm.ReloadModule("rules") : Vm.LoadModule("cached");
        Vm.SetMemoryLimit(Before.LimitBytes);
        MAHO_VERIFY(!Failed && Failed.Error.Code == EScriptErrorCode::MemoryLimitExceeded);
        MAHO_VERIFY(Vm.GetMemoryStats().FailedAllocCount > Before.FailedAllocCount);
        MAHO_VERIFY(Vm.ExecuteSource("package.loaded.cached = nil candidate = nil"));
        Vm.CollectGarbage();
        Vm.CollectGarbage();
        auto Released = Vm.ExecuteSource("return weak[1] == nil and weak[2] == nil");
        MAHO_VERIFY(Released && Released.Value.AsBool());
        Old = Vm.LoadModule("rules");
        MAHO_VERIFY(Old && Old.Value.AsInt() == 12);
    }
    Source = "return {[setmetatable({}, {__tostring=function() error('bad key') end})]=1}";
    auto BadKey = Vm.ReloadModule("rules");
    MAHO_VERIFY(!BadKey && BadKey.Error.Code == EScriptErrorCode::RuntimeError
        && BadKey.Error.Message.find("bad key") != std::string::npos);
    Vm.SetInstructionLimit(5000);
    Source = "return {[setmetatable({}, {__tostring=function() while true do end end})]=1}";
    auto Endless = Vm.ReloadModule("rules");
    Vm.SetInstructionLimit(0);
    MAHO_VERIFY(!Endless && Endless.Error.Code == EScriptErrorCode::InstructionLimitExceeded);
    Old = Vm.LoadModule("rules");
    MAHO_VERIFY(Old && Old.Value.AsInt() == 12);
    auto StillLive = Vm.Invoke(Live.Value.AsFunctionRef());
    MAHO_VERIFY(StillLive && StillLive.Value.AsInt() == 42);
    Vm.ReleaseFunction(Live.Value.AsFunctionRef());
    Source = "return function() return 17 end";
    auto Retry = Vm.ReloadModule("rules");
    MAHO_VERIFY(Retry && Retry.Value.IsFunctionRef());
    auto NewResult = Vm.Invoke(Retry.Value.AsFunctionRef());
    MAHO_VERIFY(NewResult && NewResult.Value.AsInt() == 17);
    Vm.ReleaseFunction(Retry.Value.AsFunctionRef());
    std::printf("[ScriptTests] Recovered export conversion, 32768 values, weak refs released, retry succeeded\n");
}

class FScriptIntegrationTestApp final : public FEngineBase
{
protected:
    int OnRun() override
    {
        auto Runtime = GetScriptRuntime();
        MAHO_VERIFY(Runtime);

        // ── 1. Backend info & capabilities ───────────────────────────────────────────────────────
        const FScriptBackendInfo& Info = Runtime->GetBackendInfo();
        MAHO_VERIFY(Info.Language == "Lua");
        MAHO_VERIFY(Info.BackendName == "Lua54");
        MAHO_VERIFY(Info.LanguageVersion == "5.4.7");
        MAHO_VERIFY(Info.DefaultExtension == ".lua");
        MAHO_VERIFY(HasScriptCapability(Info.Capabilities, EScriptCapability::EvalSource));
        MAHO_VERIFY(HasScriptCapability(Info.Capabilities, EScriptCapability::PrecompileBytecode));
        MAHO_VERIFY(HasScriptCapability(Info.Capabilities, EScriptCapability::ExecuteBytecode));
        MAHO_VERIFY(HasScriptCapability(Info.Capabilities, EScriptCapability::HotReload));
        MAHO_VERIFY(HasScriptCapability(Info.Capabilities, EScriptCapability::Sandboxing));
        MAHO_VERIFY(HasScriptCapability(Info.Capabilities, EScriptCapability::InstructionLimit));
        MAHO_VERIFY(HasScriptCapability(Info.Capabilities, EScriptCapability::MemoryLimit));
        MAHO_VERIFY(HasScriptCapability(Info.Capabilities, EScriptCapability::MultiVM));
        MAHO_VERIFY(HasScriptCapability(Info.Capabilities, EScriptCapability::ReflectBridge));
        MAHO_VERIFY(HasScriptCapability(Info.Capabilities, EScriptCapability::HostFunctions));

        // ── 2. VM creation, PrintSink, Eval, Errors ──────────────────────────────────────────────
        std::vector<std::string> PrintedLines;
        FScriptVMDesc Desc;
        Desc.Name              = "PrimaryTestVM";
        Desc.SandboxMode       = EScriptSandboxMode::Strict;
        Desc.ModuleSearchPaths = { "/Scripts" };
        Desc.PrintSink         = [&PrintedLines](std::string_view Msg)
        {
            PrintedLines.emplace_back(Msg);
        };

        auto VmRes = Runtime->CreateVM(Desc);
        MAHO_VERIFY(VmRes && VmRes.Value);
        auto& Vm = *VmRes.Value;
        MAHO_VERIFY(Runtime->GetActiveVMCount() == 1u);
        MAHO_VERIFY(Vm.GetId() != 0u);
        MAHO_VERIFY(Vm.GetName() == "PrimaryTestVM");

        auto EvalRes = Vm.ExecuteSource("print('hello', 42)\nreturn 6 * 7", "eval_basic.lua");
        MAHO_VERIFY(EvalRes && EvalRes.Value.IsInt() && EvalRes.Value.AsInt() == 42);
        MAHO_VERIFY(PrintedLines.size() == 1u && PrintedLines[0] == "hello\t42");

        // Syntax error diagnostic
        auto SyntaxErr = Vm.ExecuteSource("local x = (\nreturn x", "bad_syntax.lua");
        MAHO_VERIFY(!SyntaxErr && SyntaxErr.Error.Code == EScriptErrorCode::SyntaxError);

        // Runtime error diagnostic with line + stack trace
        auto RuntimeErr = Vm.ExecuteSource("local function boom()\n  error('kaboom')\nend\nboom()", "boom.lua");
        MAHO_VERIFY(!RuntimeErr && RuntimeErr.Error.Code == EScriptErrorCode::RuntimeError);
        MAHO_VERIFY(RuntimeErr.Error.Message.find("kaboom") != std::string::npos);
        MAHO_VERIFY(RuntimeErr.Error.Line == 2);
        MAHO_VERIFY(RuntimeErr.Error.StackTrace.find("boom") != std::string::npos);

        // ── 3. Bidirectional Value Marshalling (0-based Array, Map, Bytes, Primitives) ───────────
        FScriptArray InputArr;
        InputArr.push_back(FScriptValue::MakeInt(10));
        InputArr.push_back(FScriptValue::MakeDouble(2.5));
        InputArr.push_back(FScriptValue::MakeString("maho"));
        InputArr.push_back(FScriptValue::MakeBool(true));

        FScriptBytes RawBytes{ std::byte{ 0xDE }, std::byte{ 0xAD }, std::byte{ 0xBE }, std::byte{ 0xEF } };
        FScriptMap InputMap;
        InputMap.push_back({ "arr", FScriptValue::MakeArray(InputArr) });
        InputMap.push_back({ "bin", FScriptValue::MakeBytes(RawBytes) });
        InputMap.push_back({ "nil_val", FScriptValue::MakeNull() });

        MAHO_VERIFY(Vm.SetGlobal("Payload", FScriptValue::MakeMap(InputMap)));
        auto RoundTrip = Vm.ExecuteSource(R"(
            assert(Payload.arr[1] == 10)
            assert(Payload.arr[2] == 2.5)
            assert(Payload.arr[3] == 'maho')
            assert(Payload.arr[4] == true)
            assert(#Payload.bin == 4)
            assert(Payload.nil_val == nil)
            return {
                nums = { 100, 200, 300 },
                bin  = Payload.bin,
                tag  = 'ok'
            }
        )", "marshal.lua");
        MAHO_VERIFY(RoundTrip && RoundTrip.Value.IsMap());
        const auto* NumsVal = RoundTrip.Value.FindMapValue("nums");
        MAHO_VERIFY(NumsVal && NumsVal->IsArray());
        const auto* NumsArr = NumsVal->TryGetArray();
        MAHO_VERIFY(NumsArr && NumsArr->size() == 3u);
        MAHO_VERIFY((*NumsArr)[0].AsInt() == 100);
        MAHO_VERIFY((*NumsArr)[1].AsInt() == 200);
        MAHO_VERIFY((*NumsArr)[2].AsInt() == 300);
        const auto* BinVal = RoundTrip.Value.FindMapValue("bin");
        MAHO_VERIFY(BinVal && BinVal->IsBytes());
        const auto* OutBytes = BinVal->TryGetBytes();
        MAHO_VERIFY(OutBytes && OutBytes->size() == 4u && (*OutBytes)[0] == std::byte{ 0xDE }
                    && (*OutBytes)[3] == std::byte{ 0xEF });

        // ── 4. Bytecode precompile & execute ─────────────────────────────────────────────────────
        auto Compiled = Vm.CompileSource("return 13 + 29", "precompiled.lua", /*bStripDebugInfo=*/true);
        MAHO_VERIFY(Compiled && !Compiled.Value.Bytes.empty());
        MAHO_VERIFY(Compiled.Value.BackendName == "Lua54");
        auto BcRes = Vm.ExecuteBytecode(Compiled.Value.Bytes, "precompiled.luac");
        MAHO_VERIFY(BcRes && BcRes.Value.IsInt() && BcRes.Value.AsInt() == 42);

        // ── 5. VFS Module Loading (`require`) & Hot Reload ───────────────────────────────────────
        auto Vfs = GetVFS();
        MAHO_VERIFY(Vfs);
        auto MountHandle = Vfs->MountMemory("/Scripts", 10);
        MAHO_VERIFY(MountHandle.IsValid());

        WriteVfsText(*Vfs, "/Scripts/gameplay/math_ext.lua",
                     "local M = {}\nfunction M.scale(x) return x * 2 end\nM.version = 1\nreturn M\n");

        auto Mod1 = Vm.LoadModule("gameplay.math_ext");
        MAHO_VERIFY(Mod1 && Mod1.Value.IsMap());
        MAHO_VERIFY(Mod1.Value.FindMapValue("version")->AsInt() == 1);

        auto ScaleRes1 = Vm.CallFunction("gameplay.math_ext", "scale", { FScriptValue::MakeInt(21) });
        MAHO_VERIFY(ScaleRes1 && ScaleRes1.Value.AsInt() == 42);

        // Update file in VFS and hot-reload.
        WriteVfsText(*Vfs, "/Scripts/gameplay/math_ext.lua",
                     "local M = {}\nfunction M.scale(x) return x * 10 end\nM.version = 2\nreturn M\n");
        auto Mod2 = Vm.ReloadModule("gameplay.math_ext");
        MAHO_VERIFY(Mod2 && Mod2.Value.IsMap());
        MAHO_VERIFY(Mod2.Value.FindMapValue("version")->AsInt() == 2);

        auto ScaleRes2 = Vm.CallFunction("gameplay.math_ext", "scale", { FScriptValue::MakeInt(5) });
        MAHO_VERIFY(ScaleRes2 && ScaleRes2.Value.AsInt() == 50);

        // Missing module returns ModuleNotFound
        auto MissingMod = Vm.LoadModule("gameplay.does_not_exist");
        MAHO_VERIFY(!MissingMod && MissingMod.Error.Code == EScriptErrorCode::ModuleNotFound);
        CheckReloadRecovery(*Runtime);
        CheckModuleMemoryRecovery(*Runtime);
        CheckExportDelivery(*Runtime);
        MAHO_VERIFY(Runtime->GetActiveVMCount() == 1u);

        // ── 6. Host C++ Functions, Script Closures & OOP Object Handles ──────────────────────────
        int HostCallCount = 0;
        MAHO_VERIFY(Vm.RegisterHostFunction(
            "engine.math", "add_scaled",
            [&HostCallCount](const FScriptHostCallContext& Ctx, const std::vector<FScriptValue>& Args)
                -> TScriptResult<FScriptValue>
            {
                MAHO_VERIFY(Ctx.VM != nullptr);
                MAHO_VERIFY(Ctx.Namespace == "engine.math");
                MAHO_VERIFY(Ctx.FunctionName == "add_scaled");
                ++HostCallCount;
                if (Args.size() < 2)
                {
                    return TScriptResult<FScriptValue>::Fail(
                        EScriptErrorCode::InvalidArgument, "add_scaled requires 2 arguments");
                }
                return TScriptResult<FScriptValue>::Ok(
                    FScriptValue::MakeDouble((Args[0].AsDouble() + Args[1].AsDouble()) * 2.0));
            }));

        auto HostTest = Vm.ExecuteSource("return engine.math.add_scaled(3, 4.5)", "host_call.lua");
        MAHO_VERIFY(HostTest && std::fabs(HostTest.Value.AsDouble() - 15.0) < 1e-6);
        MAHO_VERIFY(HostCallCount == 1);

        // Host error propagates cleanly into Lua pcall / C++ TScriptResult
        auto HostErrTest = Vm.ExecuteSource("return engine.math.add_scaled(1)", "host_err.lua");
        MAHO_VERIFY(!HostErrTest && HostErrTest.Error.Message.find("add_scaled requires 2 arguments") != std::string::npos);
        auto BadArg = Vm.ExecuteSource(R"(
            local key = setmetatable({}, {__tostring = function() error("bad argument key") end})
            return engine.math.add_scaled(2, {[key]=3})
        )");
        MAHO_VERIFY(!BadArg && BadArg.Error.Message.find("bad argument key") != std::string::npos
            && HostCallCount == 2);
        auto BadPrint = Vm.ExecuteSource("print('prefix', setmetatable({}, {__tostring = function() error('bad print') end}))");
        MAHO_VERIFY(!BadPrint && BadPrint.Error.Message.find("bad print") != std::string::npos);

        // Unregister removes host function
        MAHO_VERIFY(Vm.UnregisterHostFunction("engine.math", "add_scaled"));
        auto AfterUnreg = Vm.ExecuteSource("return engine.math.add_scaled == nil", "host_unreg.lua");
        MAHO_VERIFY(AfterUnreg && AfterUnreg.Value.AsBool());

        // Closure (FScriptFunctionRef)
        auto FnRes = Vm.ExecuteSource(R"(
            local acc = 10
            return function(delta)
                acc = acc + delta
                return acc
            end
        )", "closure.lua");
        MAHO_VERIFY(FnRes && FnRes.Value.IsFunctionRef());
        const FScriptFunctionRef FnRef = FnRes.Value.AsFunctionRef();
        MAHO_VERIFY(FnRef.IsValid() && FnRef.VmId == Vm.GetId());

        auto Call1 = Vm.Invoke(FnRef, { FScriptValue::MakeInt(5) });
        MAHO_VERIFY(Call1 && Call1.Value.AsInt() == 15);
        auto Call2 = Vm.Invoke(FnRef, { FScriptValue::MakeInt(7) });
        MAHO_VERIFY(Call2 && Call2.Value.AsInt() == 22);
        Vm.ReleaseFunction(FnRef);
        auto CallAfterRelease = Vm.Invoke(FnRef);
        MAHO_VERIFY(!CallAfterRelease && CallAfterRelease.Error.Code == EScriptErrorCode::InvalidHandle);

        // OOP Object handle (metatable-backed Lua object -> FScriptObjectRef)
        auto ObjRes = Vm.ExecuteSource(R"(
            local Counter = {}
            Counter.__index = Counter
            function Counter:inc(n)
                self.value = self.value + n
                return self.value
            end
            return setmetatable({ value = 100, label = 'alpha' }, Counter)
        )", "object.lua");
        MAHO_VERIFY(ObjRes && ObjRes.Value.IsObjectRef());
        const FScriptObjectRef ObjRef = ObjRes.Value.AsObjectRef();

        auto PropGet = Vm.GetProperty(ObjRef, "label");
        MAHO_VERIFY(PropGet && PropGet.Value.AsString() == "alpha");
        MAHO_VERIFY(Vm.SetProperty(ObjRef, "label", FScriptValue::MakeString("beta")));
        auto PropGet2 = Vm.GetProperty(ObjRef, "label");
        MAHO_VERIFY(PropGet2 && PropGet2.Value.AsString() == "beta");

        auto MethodRes = Vm.InvokeMethod(ObjRef, "inc", { FScriptValue::MakeInt(23) });
        MAHO_VERIFY(MethodRes && MethodRes.Value.AsInt() == 123);
        Vm.ReleaseObject(ObjRef);
        auto PropAfterRelease = Vm.GetProperty(ObjRef, "label");
        MAHO_VERIFY(!PropAfterRelease && PropAfterRelease.Error.Code == EScriptErrorCode::InvalidHandle);

        // ── 7. Live IReflectRegistry Bridge ──────────────────────────────────────────────────────
        auto Reflect = GetReflectRegistry();
        MAHO_VERIFY(Reflect);

        MAHO_VERIFY(TReflectTypeBuilder<FTestWeaponStats>("FTestWeaponStats")
            .Field("Damage", &FTestWeaponStats::Damage)
            .Field("Range", &FTestWeaponStats::Range)
            .Register(*Reflect));

        MAHO_VERIFY(TReflectTypeBuilder<FTestUnitConfig>("FTestUnitConfig")
            .Field("Name", &FTestUnitConfig::Name)
            .Field("Health", &FTestUnitConfig::Health)
            .Field("Speed", &FTestUnitConfig::Speed)
            .Field("bActive", &FTestUnitConfig::bActive)
            .FieldEnum("Role", &FTestUnitConfig::Role, {
                { "Infantry", static_cast<std::int64_t>(ETestUnitRole::Infantry) },
                { "Armor",    static_cast<std::int64_t>(ETestUnitRole::Armor) },
                { "Air",      static_cast<std::int64_t>(ETestUnitRole::Air) },
            })
            .FieldVec2("Pos", &FTestUnitConfig::Pos)
            .FieldStruct("Weapon", &FTestUnitConfig::Weapon)
            .FieldArray("Tags", &FTestUnitConfig::Tags)
            .Field("ImmutableId", &FTestUnitConfig::ImmutableId, FReflectFieldMeta{ .bReadOnly = true })
            .Register(*Reflect));

        FTestUnitConfig Unit{};
        auto ProxyRes = Vm.CreateReflectedProxy(TypeToken<FTestUnitConfig>(), &Unit);
        MAHO_VERIFY(ProxyRes && ProxyRes.Value.IsValid());
        MAHO_VERIFY(Vm.SetGlobal("Unit", FScriptValue::MakeObjectRef(ProxyRes.Value)));

        auto MutateRes = Vm.ExecuteSource(R"(
            assert(Unit.Name == 'Trooper')
            assert(Unit.Health == 100)
            assert(Unit.Role == 'Infantry')
            assert(Unit.Weapon.Damage == 25)
            assert(Unit.Tags[1] == 10 and Unit.Tags[3] == 30)
            Unit.Name = 'HeavyTank'
            Unit.Health = 450
            Unit.Speed = 5.25
            Unit.bActive = false
            Unit.Role = 'Armor'
            Unit.Pos = { 12.5, -4.0 }
            Unit.Weapon.Damage = 95
            Unit.Tags = { 7, 8, 9, 10 }
            return Unit.ImmutableId
        )", "reflect_mutate.lua");
        MAHO_VERIFY(MutateRes && MutateRes.Value.AsInt() == 42);
        MAHO_VERIFY(Unit.Name == "HeavyTank");
        MAHO_VERIFY(Unit.Health == 450);
        MAHO_VERIFY(std::fabs(Unit.Speed - 5.25f) < 1e-5f);
        MAHO_VERIFY(!Unit.bActive);
        MAHO_VERIFY(Unit.Role == ETestUnitRole::Armor);
        MAHO_VERIFY(std::fabs(Unit.Pos.X - 12.5f) < 1e-5f && std::fabs(Unit.Pos.Y + 4.0f) < 1e-5f);
        MAHO_VERIFY(Unit.Weapon.Damage == 95);
        MAHO_VERIFY(Unit.Tags.size() == 4u && Unit.Tags[0] == 7 && Unit.Tags[3] == 10);

        // Read-only field write must fail safely
        auto RoWrite = Vm.ExecuteSource("Unit.ImmutableId = 999", "reflect_ro.lua");
        MAHO_VERIFY(!RoWrite && Unit.ImmutableId == 42);

        // Detach invalidates subsequent access (both root and nested struct)
        Vm.DetachReflectedProxy(ProxyRes.Value);
        auto DetachedAccess = Vm.ExecuteSource("return Unit.Health", "reflect_detached.lua");
        MAHO_VERIFY(!DetachedAccess);
        Vm.ReleaseObject(ProxyRes.Value);

        // ── 8. Strict Sandbox Enforcement ────────────────────────────────────────────────────────
        auto SandboxCheck = Vm.ExecuteSource(R"(
            assert(io == nil, 'io must be stripped')
            assert(debug == nil, 'debug must be stripped')
            assert(dofile == nil, 'dofile must be stripped')
            assert(loadfile == nil, 'loadfile must be stripped')
            assert(os.execute == nil, 'os.execute must be stripped')
            assert(os.remove == nil, 'os.remove must be stripped')
            assert(os.getenv == nil, 'os.getenv must be stripped')
            assert(package.loadlib == nil, 'package.loadlib must be stripped')
            assert(type(os.clock()) == 'number', 'safe os.clock remains available')
            return true
        )", "sandbox.lua");
        MAHO_VERIFY(SandboxCheck && SandboxCheck.Value.AsBool());

        // ── 9. Instruction Limit & Hard FMemory Limit ────────────────────────────────────────────
        Vm.SetInstructionLimit(5000u);
        auto InfiniteLoop = Vm.ExecuteSource("while true do end", "loop.lua");
        MAHO_VERIFY(!InfiniteLoop && InfiniteLoop.Error.Code == EScriptErrorCode::InstructionLimitExceeded);

        // VM remains healthy after instruction abort
        Vm.SetInstructionLimit(0u);
        auto HealthyAfterAbort = Vm.ExecuteSource("return 'still_alive'", "recover.lua");
        MAHO_VERIFY(HealthyAfterAbort && HealthyAfterAbort.Value.AsString() == "still_alive");

        // Memory stats & hard ceiling enforcement via FMemory allocator
        const FScriptMemoryStats MemBefore = Vm.GetMemoryStats();
        MAHO_VERIFY(MemBefore.CurrentBytes > 0u && MemBefore.AllocationCount > 0u);

        FScriptVMDesc TightDesc;
        TightDesc.Name           = "TightMemoryVM";
        TightDesc.MaxMemoryBytes = 256u * 1024u; // 256 KB
        auto TightVmRes = Runtime->CreateVM(TightDesc);
        MAHO_VERIFY(TightVmRes && TightVmRes.Value);
        MAHO_VERIFY(Runtime->GetActiveVMCount() == 2u);

        auto OomRes = TightVmRes.Value->ExecuteSource(R"(
            local t = {}
            for i = 1, 200000 do
                t[i] = string.rep('A', 64)
            end
        )", "oom.lua");
        MAHO_VERIFY(!OomRes && OomRes.Error.Code == EScriptErrorCode::MemoryLimitExceeded);
        MAHO_VERIFY(TightVmRes.Value->GetMemoryStats().FailedAllocCount > 0u);

        // ── 10. Multi-VM Isolation & Cross-VM Handle Rejection ───────────────────────────────────
        auto FnFromVm1 = Vm.ExecuteSource("return function() return 1 end", "vm1_fn.lua");
        MAHO_VERIFY(FnFromVm1 && FnFromVm1.Value.IsFunctionRef());
        auto CrossVmCall = TightVmRes.Value->Invoke(FnFromVm1.Value.AsFunctionRef());
        MAHO_VERIFY(!CrossVmCall && CrossVmCall.Error.Code == EScriptErrorCode::InvalidHandle);
        Vm.ReleaseFunction(FnFromVm1.Value.AsFunctionRef());

        // Incremental & full GC
        Vm.StepGC(8);
        Vm.CollectGarbage();

        // Clean VM destruction & ActiveVMCount accounting
        TightVmRes.Value.reset();
        MAHO_VERIFY(Runtime->GetActiveVMCount() == 1u);
        VmRes.Value.reset();
        MAHO_VERIFY(Runtime->GetActiveVMCount() == 0u);

        MAHO_VERIFY(Reflect->UnregisterType(TypeToken<FTestUnitConfig>()));
        MAHO_VERIFY(Reflect->UnregisterType(TypeToken<FTestWeaponStats>()));
        MAHO_VERIFY(Vfs->Unmount(MountHandle));

        std::printf("[ScriptTests] PASS (Lua 5.4.7 backend: all 10 contract suites verified)\n");
        return 0;
    }
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FScriptIntegrationTestApp)
