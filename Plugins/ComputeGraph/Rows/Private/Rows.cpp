// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeGraph/Rows.h>

#include <algorithm>
#include <limits>

namespace Maho::Compute
{
bool EvaluateRows(const Expr::FProgram& Program, std::span<const FColumn> Columns,
                  std::span<const FCapture> Captures, FRowRange Range,
                  std::size_t MaxResultBytes, std::vector<Expr::FValue>& Result, std::string& Error)
{
    Error.clear();
    const auto& Inputs = Program.Inputs();
    const auto Stride = Program.Outputs().size();
    if (!Stride || !Range.Count || Range.First > std::numeric_limits<std::size_t>::max() - Range.Count
        || Range.Count > MaxResultBytes / sizeof(Expr::FValue) / Stride
        || Range.Count > Result.max_size() / Stride)
    {
        Error = "Empty output, invalid row range or result over budget";
        return false;
    }
    if (Columns.size() > Inputs.size() || Captures.size() != Inputs.size() - Columns.size())
    {
        Error = "Supply exactly the active arguments and captures";
        return false;
    }
    std::vector<Expr::FInput> Available;
    Available.reserve(Inputs.size());
    for (const auto& Column : Columns)
    {
        if (Column.Values.size() < Range.First + Range.Count)
        {
            Error = std::string(Column.Name) + ": short column";
            return false;
        }
        Available.push_back({std::string(Column.Name), Column.Values[Range.First].Width,
                             std::string(Column.Semantic), Expr::EInput::Argument});
    }
    for (const auto& Fixed : Captures)
        Available.push_back({std::string(Fixed.Name), Fixed.Value.Width,
                             std::string(Fixed.Semantic), Expr::EInput::Capture});
    if (!Program.Signature().Accepts(Expr::ETarget::Host, Expr::EEffect::Pure, Available, Error)) return false;

    // Resolve names once. Only row arguments change inside the loop.
    std::vector<Expr::FValue> Args(Inputs.size());
    struct FSlot { std::size_t Index; const FColumn* Column; };
    std::vector<FSlot> Slots;
    for (std::size_t I = 0; I < Inputs.size(); ++I)
    {
        const auto& Input = Inputs[I];
        if (Input.Kind == Expr::EInput::Argument)
            Slots.push_back({I, &*std::ranges::find(Columns, Input.Name, &FColumn::Name)});
        else
            Args[I] = std::ranges::find(Captures, Input.Name, &FCapture::Name)->Value;
    }
    std::vector<Expr::FValue> Next(Stride * Range.Count);
    Expr::FWorkspace Scratch;
    for (std::size_t Row = 0; Row < Range.Count; ++Row)
    {
        for (const auto& Slot : Slots)
            Args[Slot.Index] = Slot.Column->Values[Range.First + Row];
        if (!Program.Evaluate(Args, std::span{Next}.subspan(Row * Stride, Stride), Scratch, Error))
        {
            Error = "Row " + std::to_string(Range.First + Row) + ": " + Error;
            return false;
        }
    }
    Result = std::move(Next);
    return true;
}
}
