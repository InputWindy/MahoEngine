// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeGraph/Types.h>
#include <array>
#include <initializer_list>
#include <span>
#include <string>
#include <vector>

namespace Maho::Compute::Expr
{
enum class EInput { Argument, Capture };
enum class ETarget { Host, Device, Inline };
enum class EEffect { Pure, ReadSnapshot, Write };

struct FInput
{
    std::string Name;
    unsigned Width = 1;
    std::string Semantic;
    EInput Kind = EInput::Argument;
    bool operator==(const FInput&) const = default;
};
struct FOutput
{
    std::string Name;
    unsigned Width = 1;
    std::string Semantic;
    bool operator==(const FOutput&) const = default;
};

// Native implementations declare a conservative signature. The domain owns the
// semantic tags and the proof that the declared requirements cover all reads.
struct FSignature
{
    FRevision Revision{};
    EEffect Effect{};
    std::vector<ETarget> Targets;
    std::vector<FInput> Inputs;
    std::vector<FOutput> Outputs;
    [[nodiscard]] bool Accepts(ETarget Target, EEffect Allowed,
        std::span<const FInput> Available, std::string& Error) const;
};

struct FValue
{
    std::array<float,4> Data{};
    unsigned Width{};
    FValue() = default;
    FValue(float X) : Data{X}, Width(1) {}
    FValue(float X, float Y) : Data{X,Y}, Width(2) {}
    FValue(float X, float Y, float Z) : Data{X,Y,Z}, Width(3) {}
    FValue(float X, float Y, float Z, float W) : Data{X,Y,Z,W}, Width(4) {}
};

struct FBinding
{
    std::string Name;
    unsigned Width;
    std::string Code;
    std::string Semantic{};
};

namespace Detail { struct FSource; struct FCode; struct FAccess; }

class FTerm final
{
    friend struct Detail::FAccess;
    friend class FBuilder;
    std::shared_ptr<Detail::FSource> Owner;
    std::size_t Id{};
    float Literal{};
public:
    FTerm(float Value) : Literal(Value) {}
};

FTerm operator+(FTerm A, FTerm B);
FTerm operator-(FTerm A, FTerm B);
FTerm operator-(FTerm A);
FTerm operator*(FTerm A, FTerm B);
FTerm operator/(FTerm A, FTerm B);
FTerm Min(FTerm A, FTerm B);
FTerm Max(FTerm A, FTerm B);
FTerm Dot(FTerm A, FTerm B);
FTerm Abs(FTerm A);
FTerm Length(FTerm A);
FTerm Sqrt(FTerm A);
FTerm Saturate(FTerm A);

// Optional reusable register file for a serial loop. Each parallel worker
// owns a separate workspace. Arguments and result memory remain caller-owned.
class FWorkspace final
{
    friend class FProgram;
    std::vector<FValue> Registers;
};

class FProgram final
{
    friend class FBuilder;
    std::shared_ptr<const Detail::FCode> Code;
public:
    [[nodiscard]] const FSignature& Signature() const noexcept;
    [[nodiscard]] const std::vector<FInput>& Inputs() const noexcept { return Signature().Inputs; }
    [[nodiscard]] const std::vector<FOutput>& Outputs() const noexcept { return Signature().Outputs; }
    [[nodiscard]] FRevision Revision() const noexcept { return Signature().Revision; }
    // Live inputs in declaration order, results in requested order. No partial writes on failure.
    [[nodiscard]] bool Evaluate(std::span<const FValue> Args, std::span<FValue> Results, std::string& Error) const;
    [[nodiscard]] bool Evaluate(std::span<const FValue> Args, std::span<FValue> Results,
                                FWorkspace& Scratch, std::string& Error) const;
    // Trusted host expressions and writable lvalues. Produces a scoped block of statements.
    [[nodiscard]] bool EmitGLSL(std::span<const FBinding> Bindings, std::span<const std::string> Destinations,
        std::string& Body, std::string& Error) const;
    [[nodiscard]] bool EmitGLSL(std::initializer_list<FBinding> Bindings, std::initializer_list<std::string> Destinations,
        std::string& Body, std::string& Error) const
    { return EmitGLSL(std::span(Bindings), std::span(Destinations), Body, Error); }
};

class FBuilder final
{
    std::shared_ptr<Detail::FSource> Source;
    FTerm Input(FInput Desc);
public:
    FBuilder();
    FBuilder(const FBuilder&) = delete;
    FBuilder& operator=(const FBuilder&) = delete;
    FTerm Argument(std::string Name, unsigned Width = 1, std::string Semantic = {});
    FTerm Capture(std::string Name, unsigned Width = 1, std::string Semantic = {});
    void Output(std::string Name, FTerm Value, std::string Semantic = {});
    // Immutable result for the selected roots only. Builder edits never affect an earlier program.
    [[nodiscard]] bool Compile(std::span<const std::string_view> Wanted, FProgram& Out, std::string& Error) const;
    [[nodiscard]] bool Compile(std::initializer_list<std::string_view> Wanted, FProgram& Out, std::string& Error) const
    { return Compile(std::span(Wanted),Out,Error); }
};
}
