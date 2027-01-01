// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeFunction/Charge.h>
#include <ComputeGraph/Replay.h>

namespace Maho::Charge
{
using namespace Compute;
namespace
{
bool Tick(const Expr::FProgram& Program, const FState& Before, std::int32_t Feed, FState& After)
{
    if (Feed < -256 || Feed > 256 || Before.size() > Cells) return false;
    const FColumn Columns[]{{"Stored", Before}};
    const FCapture Captures[]{{"Feed", Expr::FValue(static_cast<float>(Feed) / 256.f)}};
    std::string Error;
    return EvaluateRows(Program, Columns, Captures, {0, Before.size()},
                        Cells * sizeof(Expr::FValue), After, Error);
}

std::shared_ptr<const Expr::FProgram> Build()
{
    Expr::FBuilder B;
    const auto Stored = B.Argument("Stored");
    const auto Feed = B.Capture("Feed");
    B.Output("Charge", Saturate(Stored * .875f + Feed));
    auto Program = std::make_shared<Expr::FProgram>();
    std::string Error;
    if (!B.Compile({"Charge"}, *Program, Error)) throw std::logic_error(Error);
    return Program;
}
}

bool FRecipe::Valid() const noexcept
{
    return First < Cells && Count && Count <= Cells - First && Step <= 256 && Feed >= -256 && Feed <= 256;
}

FModel::FModel() : FModel(Build()) {}

FModel::FModel(std::shared_ptr<const Expr::FProgram> Program)
    : Next(Plan.Add<FState>("Advance", {Previous, Feed}, [Program](FContext& C)
    {
        FState Result;
        return Tick(*Program, C.Read<FState>(0), C.Read<std::int32_t>(1), Result)
            && C.Write(std::move(Result));
    }, Program->Revision(), EPolicy::Evolution)), Revision(Program->Revision())
{
    std::string Error;
    if (!Plan.Compile(Error, {false})) throw std::logic_error(Error);
}

FCheckpoint FModel::Initial(const FRecipe& Input) const
{
    const auto Key = FKey{Input, Revision}.InitialVersion();
    if (!Key) return {};
    auto Values = std::make_shared<FState>();
    Values->reserve(Input.Count);
    for (auto I = Input.First; I < Input.First + Input.Count; ++I)
        Values->emplace_back(static_cast<float>(1 + I % 251) / 256.f);
    return {std::move(Values), Key, 0};
}

bool FModel::Bind(FRun& Run, std::int32_t Value) const
{
    return Value >= -256 && Value <= 256 && Run.Bind(Feed, static_cast<FRevision>(Value+257), Value);
}

FRevision FModel::Produced(const FRun& Run) const
{
    const auto Prior = Run.Explain(Previous);
    const auto Input = Run.Get<std::int32_t>(Feed);
    const auto Step = Run.ActualStep(Next);
    if (!Prior || !Input || !Step) return 0;
    return FKey::Extend(Revision, Prior->OutputRevision, *Step, *Input);
}

FCheckpoint FModel::Replay(const FRecipe& Input) const
{
    auto Result = Initial(Input);
    std::string Error;
    if (!ReplayTo(Plan, Previous, Next, Result, Input.Step, 256,
        [&](FRun& Run, std::uint64_t) { return Bind(Run, Input.Feed); },
        [&](const FRun& Run) { return Produced(Run); }, Result, Error)) return {};
    return Result;
}

bool FModel::Advance(FCheckpoint& From, std::span<const std::int32_t> Future) const
{
    if (!From.Value || From.Value->empty() || From.Value->size() > Cells ||
        Future.size() > UINT64_MAX - From.Step) return false;
    for (const auto& Row : *From.Value)
        if (Row.Width != 1 || !(Row.Data[0] >= 0.f && Row.Data[0] <= 1.f)) return false;
    std::string Error;
    const auto First = From.Step;
    return ReplayTo(Plan, Previous, Next, From, First+Future.size(), Future.size(),
        [&](FRun& Run, std::uint64_t Step) { return Bind(Run, Future[static_cast<std::size_t>(Step-First-1)]); },
        [&](const FRun& Run) { return Produced(Run); }, From, Error);
}
}
