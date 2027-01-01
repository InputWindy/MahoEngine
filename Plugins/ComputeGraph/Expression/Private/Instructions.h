// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeGraph/Expression.h>

namespace Maho::Compute::Expr::Detail
{
enum class EOp : unsigned
{
    Input, Literal, Abs, Sqrt, Length, Saturate, Add, Sub, Mul, Div, Min, Max, Dot
};
struct FInstruction
{
    EOp Op;
    unsigned Width;
    std::size_t A{}, B{};
    float Literal{};
};
struct FCode
{
    FSignature Signature;
    std::vector<FInstruction> Steps;
    std::vector<std::size_t> Results;
};
inline bool Fail(std::string& Error, std::string Message)
{
    Error = std::move(Message);
    return false;
}
bool Calculate(const FInstruction& I, const FValue& A, const FValue& B, FValue& Value);
}
