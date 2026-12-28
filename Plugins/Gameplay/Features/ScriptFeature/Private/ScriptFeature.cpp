// Copyright (c) 2026 Maho Engine contributors.
#include <ScriptFeature/ScriptFeature.h>

#include <cmath>
#include <utility>

namespace Maho
{
namespace
{
// Invalid results and ignored stop results can contain nested VM pins.
void ReleaseResult(IScriptVM& VM, const FScriptValue& Value) noexcept
{
    if (Value.IsFunctionRef()) { VM.ReleaseFunction(Value.AsFunctionRef()); }
    else if (Value.IsObjectRef()) { VM.ReleaseObject(Value.AsObjectRef()); }
    else if (const auto* Array = Value.TryGetArray())
    {
        for (const auto& Item : *Array) { ReleaseResult(VM, Item); }
    }
    else if (const auto* Map = Value.TryGetMap())
    {
        for (const auto& Entry : *Map) { ReleaseResult(VM, Entry.Value); }
    }
}
} // namespace

bool FScriptFeature::Failed(EScriptErrorCode Code) noexcept
{
    Error = Code;
    return false;
}

bool FScriptFeature::OnAttach(const FGameplayContext& Context) noexcept
try
{
    if (Registry) { return false; }
    if (!Context.Registry || !Context.Services) { return Failed(EScriptErrorCode::InvalidArgument); }
    auto Service = Context.Services->Acquire<IScriptRuntime>();
    if (!Service) { return Failed(EScriptErrorCode::VmDisposed); }
    const auto Flags = Service->GetBackendInfo().Capabilities;
    if (!HasScriptCapability(Flags, EScriptCapability::EvalSource)
        || (InstructionLimit && !HasScriptCapability(Flags, EScriptCapability::InstructionLimit)))
    {
        return Failed(EScriptErrorCode::UnsupportedCapability);
    }
    if (!Context.Registry->RegisterComponent<FScriptComponent>()) { return Failed(EScriptErrorCode::InternalError); }

    Args.reserve(3);
    FScriptVMDesc Desc{};
    Desc.Name = std::string(Context.WorldName);
    Desc.MaxInstructionsPerCall = InstructionLimit;
    auto Created = Service->CreateVM(Desc);
    if (!Created) { return Failed(Created.Error.Code); }
    if (!Created.Value) { return Failed(EScriptErrorCode::VmDisposed); }

    Runtime = std::move(Service);
    VM = std::move(Created.Value);
    Registry = Context.Registry;
    Error = EScriptErrorCode::Ok;
    return true;
}
catch (...) { return Failed(EScriptErrorCode::InternalError); }

void FScriptFeature::OnDetach(const FGameplayContext& Context) noexcept
{
    if (!Registry || Context.Registry != Registry) { return; }
    while (!Instances.empty()) { (void)Retire(Instances.begin()->first); }
    for (const auto& Entry : Factories) { VM->ReleaseFunction(Entry.second); }
    Factories.clear();
    Scripts = {};
    Args.clear();
    VM.reset();
    Runtime.Reset();
    Registry = nullptr;
}

bool FScriptFeature::RegisterSource(FAssetGuid Key, std::string_view Source) noexcept
try
{
    if (!VM || !Key.IsValid() || Source.empty() || Factories.contains(Key))
    {
        return Failed(EScriptErrorCode::InvalidArgument);
    }
    auto Result = VM->ExecuteSource(Source, Key.ToString());
    if (!Result) { return Failed(Result.Error.Code); }
    const auto Ref = Result.Value.AsFunctionRef();
    if (!Ref.IsValid() || Ref.VmId != VM->GetId())
    {
        ReleaseResult(*VM, Result.Value);
        return Failed(EScriptErrorCode::TypeMismatch);
    }
    try { Factories.emplace(Key, Ref); }
    catch (...) { VM->ReleaseFunction(Ref); return Failed(EScriptErrorCode::InternalError); }
    Error = EScriptErrorCode::Ok;
    return true;
}
catch (...) { return Failed(EScriptErrorCode::InternalError); }

bool FScriptFeature::UnregisterSource(FAssetGuid Key) noexcept
{
    const auto Factory = Factories.find(Key);
    if (Factory == Factories.end()) { return Failed(EScriptErrorCode::InvalidArgument); }
    Error = EScriptErrorCode::Ok;
    bool Ok = true;
    for (auto It = Instances.begin(); It != Instances.end(); )
    {
        const auto Current = It++;
        if (Current->second.Script == Key && !Retire(Current->first)) { Ok = false; }
    }
    VM->ReleaseFunction(Factory->second);
    Factories.erase(Factory);
    return Ok;
}

bool FScriptFeature::Retire(FEntity Entity) noexcept
{
    const auto It = Instances.find(Entity);
    if (It == Instances.end()) { return true; }
    const auto Callback = It->second.Callback;
    Instances.erase(It);
    bool Ok = true;
    try
    {
        Args.resize(2);
        Args[0] = FScriptValue::MakeDouble(0.0);
        Args[1] = FScriptValue::MakeBool(true);
        auto Result = VM->Invoke(Callback, Args);
        if (!Result) { Ok = Failed(Result.Error.Code); }
        else { ReleaseResult(*VM, Result.Value); }
    }
    catch (...) { Ok = Failed(EScriptErrorCode::InternalError); }
    VM->ReleaseFunction(Callback);
    return Ok;
}

bool FScriptFeature::Evaluate(FEntity Entity, const FScriptComponent& Component, double Dt)
{
    double Output = Component.Value;
    auto It = Instances.find(Entity);
    if (It == Instances.end())
    {
        if (!std::isfinite(Component.InitialValue)) { return Failed(EScriptErrorCode::InvalidArgument); }
        const auto Factory = Factories.find(Component.Script);
        if (Factory == Factories.end()) { return Failed(EScriptErrorCode::ModuleNotFound); }
        Args.resize(3);
        Args[0] = FScriptValue::MakeInt(Entity.Index);
        Args[1] = FScriptValue::MakeInt(Entity.Generation);
        Args[2] = FScriptValue::MakeDouble(Component.InitialValue);
        auto Result = VM->Invoke(Factory->second, Args);
        if (!Result) { return Failed(Result.Error.Code); }
        const auto Ref = Result.Value.AsFunctionRef();
        if (!Ref.IsValid() || Ref.VmId != VM->GetId())
        {
            ReleaseResult(*VM, Result.Value);
            return Failed(EScriptErrorCode::TypeMismatch);
        }
        try
        {
            It = Instances.emplace(Entity, FInstance{
                Component.Script, Component.InitialValue, Component.Revision, Ref}).first;
        }
        catch (...) { VM->ReleaseFunction(Ref); throw; }
        Output = Component.InitialValue;
    }

    Args.resize(2);
    Args[0] = FScriptValue::MakeDouble(Dt);
    Args[1] = FScriptValue::MakeBool(false);
    auto Result = VM->Invoke(It->second.Callback, Args);
    if (!Result) { return Failed(Result.Error.Code); }
    if (!Result.Value.IsNull())
    {
        if (!Result.Value.IsNumber() || !std::isfinite(Result.Value.AsDouble()))
        {
            ReleaseResult(*VM, Result.Value);
            return Failed(EScriptErrorCode::TypeMismatch);
        }
        Output = Result.Value.AsDouble();
    }
    if (Output != Component.Value)
    {
        auto* Writable = Registry->GetComponent<FScriptComponent>(Entity);
        if (!Writable) { return Failed(EScriptErrorCode::InternalError); }
        Writable->Value = Output;
    }
    return true;
}

void FScriptFeature::OnTick(const FGameplayTickContext& Context) noexcept
try
{
    if (!Registry || Context.Registry != Registry) { Context.Fail(); return; }
    if (!Context.Synchronize<FScriptComponent>())
    {
        Error = EScriptErrorCode::InternalError;
        Context.Fail();
        return;
    }

    Error = EScriptErrorCode::Ok;
    bool Ok = true;
    // Reconciliation depends only on final entity generation and component state.
    // Bump Revision for a restart that must be observed within a single tick.
    if (!Instances.empty() && Scripts.Changed<FScriptComponent>(*Registry))
    {
        for (auto It = Instances.begin(); It != Instances.end(); )
        {
            const auto Current = It++;
            const auto Entity = Current->first;
            const auto& Last = Current->second;
            const auto* S = Registry->GetComponentConst<FScriptComponent>(Entity);
            if (!S || !S->bEnabled || Last.Script != S->Script || Last.InitialValue != S->InitialValue
                || Last.Revision != S->Revision || !Registry->IsPartitionGroupActive(Registry->GetEntityPartitionGroup(Entity)))
            {
                if (!Retire(Entity)) { Ok = false; }
            }
        }
    }

    // Claim a mutable column only when Evaluate publishes a different output.
    std::as_const(*Registry).Query().ForEach([&](FEntity Entity, const FScriptComponent& S)
    {
        if (Ok && S.bEnabled) { Ok = Evaluate(Entity, S, Context.StepDeltaTime); }
    });
    if (!Ok) { Context.Fail(); return; }
    Scripts.Commit(*Registry);
}
catch (...)
{
    Error = EScriptErrorCode::InternalError;
    Context.Fail();
}

} // namespace Maho
