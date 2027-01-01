// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeGraph/Expression.h>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::Compute
{
struct FColumn
{
    std::string_view Name;
    std::span<const Expr::FValue> Values;
    std::string_view Semantic{};
};

struct FCapture
{
    std::string_view Name;
    Expr::FValue Value;
    std::string_view Semantic{};
};

struct FRowRange { std::size_t First{}, Count{}; };

// Synchronous finite-domain evaluation. Inputs borrow the same index space.
// Supply exactly the active signature. Order is free. Result is row-major,
// with Program.Outputs() in each row. On failure Result remains unchanged.
[[nodiscard]] bool EvaluateRows(const Expr::FProgram& Program, std::span<const FColumn> Columns,
                                std::span<const FCapture> Captures, FRowRange Range,
                                std::size_t MaxResultBytes, std::vector<Expr::FValue>& Result,
                                std::string& Error);
}
