// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeGraph/BoundFunction.h>

#include <algorithm>
#include <cmath>

namespace Maho::Compute::Expr
{
std::optional<TResourceRef<FBoundFunction>> FBoundFunction::Bind(
    FGraph& Graph, std::string_view Name, const FProgram& Program,
    std::span<const FInput> Arguments, std::span<const FCapturePort> Captures, std::string& Error)
{
    std::vector<FInput> Available(Arguments.begin(),Arguments.end());
    for (const auto& Arg : Arguments)
        if (Arg.Kind != EInput::Argument) { Error = "Expected host argument: " + Arg.Name; return {}; }
    for (const auto& C : Captures)
    {
        // Inactive bindings need no producer, even in a different graph.
        if (std::ranges::find(Program.Inputs(),C.Name,&FInput::Name) == Program.Inputs().end()) continue;
        const auto Producer = Graph.Describe(C.Port);
        if (!Producer) { Error = "Foreign capture: " + C.Name; return {}; }
        if ((Producer->Width && C.Width != Producer->Width)
            || (!C.Semantic.empty() && C.Semantic != Producer->Semantic))
        { Error = "Incompatible capture producer: " + C.Name; return {}; }
        Available.push_back({C.Name,C.Width,std::string(Producer->Semantic),EInput::Capture});
    }
    if (!Program.Signature().Accepts(ETarget::Host,EEffect::Pure,Available,Error)) return {};

    std::vector<FPort> Parents;
    for (const auto& In : Program.Inputs())
        if (In.Kind == EInput::Capture)
            Parents.push_back(std::ranges::find(Captures,In.Name,&FCapturePort::Name)->Port);
    auto CallDesc = std::make_shared<FSignature>(Program.Signature());
    CallDesc->Targets = {ETarget::Host};
    std::erase_if(CallDesc->Inputs,[](const auto& In){return In.Kind == EInput::Capture;});
    // An external value would bypass both producer validation and capture
    // versions. Ordinary intermediate graph results remain replaceable.
    FKernelDesc Desc{Name,Program.Revision()};
    Desc.AllowOverride = false;
    auto Port = Graph.Add<FBoundFunction>(Desc,Parents,[Program,CallDesc=std::move(CallDesc)](FContext& C)
    {
        FBoundFunction Fn(Program,CallDesc);
        for (const auto& In : Program.Inputs())
        {
            if (In.Kind == EInput::Argument) continue;
            const auto& V = C.Read<FValue>(Fn.Captured.size());
            if (V.Width != In.Width || !std::all_of(V.Data.begin(),V.Data.begin()+In.Width,
                [](float X){return std::isfinite(X);})) return false;
            Fn.Captured.push_back(V);
        }
        return C.Write(std::move(Fn));
    });
    if (!Port.IsValid()) { Error = "Capture from another graph"; return {}; }
    return Port;
}

bool FBoundFunction::Evaluate(std::span<const FValue> Arguments, std::span<FValue> Results,
                              std::string& Error) const
{
    if (!Callable || Callable->Inputs.size() != Arguments.size())
    { Error = "Incorrect argument count"; return false; }
    std::array<FValue,16> Local;
    std::vector<FValue> Large;
    if (Program.Inputs().size() > Local.size()) Large.resize(Program.Inputs().size());
    auto Values = Large.empty() ? std::span(Local).first(Program.Inputs().size()) : std::span(Large);
    std::size_t NextArg=0, NextCapture=0;
    for (std::size_t I=0; I<Values.size(); ++I)
        Values[I] = Program.Inputs()[I].Kind == EInput::Capture ? Captured[NextCapture++] : Arguments[NextArg++];
    return Program.Evaluate(Values,Results,Error);
}
}
