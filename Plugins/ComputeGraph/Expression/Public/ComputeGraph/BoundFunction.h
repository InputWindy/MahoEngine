// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeGraph/Expression.h>
#include <ComputeGraph/Graph.h>

namespace Maho::Compute::Expr
{
struct FCapturePort
{
    std::string Name;
    TResourceRef<FValue> Port;
    unsigned Width = 1;
    // Optional assertion. The producer declares the actual semantic.
    std::string Semantic{};
};

// A frozen, reentrant CPU callable. Callers supply arguments in the live
// declaration order, skipping captures. It owns no world or graph references.
class FBoundFunction final
{
    FProgram Program;
    std::shared_ptr<const FSignature> Callable;
    std::vector<FValue> Captured;
    FBoundFunction(FProgram P, std::shared_ptr<const FSignature> S)
        : Program(std::move(P)), Callable(std::move(S)) {}
public:
    // Revision identifies the algorithm. Get the capture-dependent value
    // version from the graph result, never use Revision as its cache key.
    [[nodiscard]] const FSignature& Signature() const noexcept { return Callable ? *Callable : Program.Signature(); }
    [[nodiscard]] const FSignature& SourceSignature() const noexcept { return Program.Signature(); }
    [[nodiscard]] bool Evaluate(std::span<const FValue> Arguments, std::span<FValue> Results,
                                std::string& Error) const;
    // Bind only live capture edges, never the per-invocation arguments. An
    // unrelated per-view capture must not turn a shared function into a per-view one.
    // Validate the producer before adding the edge. A rejected binding
    // leaves the graph available for a corrected attempt.
    [[nodiscard]] static std::optional<TResourceRef<FBoundFunction>> Bind(
        FGraph& Graph, std::string_view Name, const FProgram& Program,
        std::span<const FInput> Arguments, std::span<const FCapturePort> Captures, std::string& Error);
};
}
