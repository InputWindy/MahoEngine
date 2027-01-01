// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <AssetCompiler/MaterialX.h>
#include <MaterialXCore/Document.h>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace Maho::AssetCompiler::Detail
{
namespace MX = MaterialX;
using namespace std::string_literals;
using FPort = MX::PortElementPtr;
using FNode = MX::NodePtr;
using FInput = MX::InputPtr;
using FDefinition = MX::NodeDefPtr;
using FNumbers = std::array<float,4>;

// Store one local per reachable typed result. A UV expression can be evaluated
// at the neighboring pixel for explicit texture gradients in compute resolves.
enum class EPoint { Center, Right, Down };
struct FExpression
{
    std::string Type, Code;
    // Structural proof for every instance. A color's current default is not proof.
    bool SameRGB = false;
};
struct FCall
{
    FNode Node;
    FDefinition Def;
    EPoint Point;
    std::set<std::string> Consumed;
    [[nodiscard]] FInput Input(const std::string& Name);
    [[nodiscard]] std::string Uniform(const std::string& Name);
    [[nodiscard]] unsigned Index(const std::string& Name);
    [[nodiscard]] bool IsDefault(const std::string& Name);
    void Finish();
};

[[noreturn]] void Reject(const MX::ElementPtr& Element, const std::string& Why);
[[nodiscard]] unsigned Width(const std::string& Type);
[[nodiscard]] std::string GLSL(const std::string& Type);
[[nodiscard]] FNumbers Numbers(const FPort& Port);
[[nodiscard]] std::string Literal(const FPort& Port);
[[nodiscard]] bool IsLinear(const std::string& Space);

class FTranslation
{
public:
    FTranslation(const MX::DocumentPtr& Document, const FMaterialXOptions& Opt, ESurfaceOutput Selected)
        : Doc(Document), Options(Opt), Outputs(Selected) {}
    FSurfaceDocument Build();
private:
    using FKey = std::tuple<const MX::Element*,std::string,EPoint>;
    const MX::DocumentPtr& Doc;
    const FMaterialXOptions& Options;
    ESurfaceOutput Outputs;
    std::string BindingPrefix;
    FSurfaceDocument Result;
    std::map<FKey,FExpression> Done;
    std::set<const MX::Element*> Stack;
    std::map<std::string,std::size_t> Fields;
    struct FProperty { std::size_t Index; std::string Type; bool Interface; };
    std::map<std::string,FProperty> Properties;
    unsigned Locals = 0;
    FDefinition Definition(const FNode& Node);
    void Declare(const std::string& Name, EMaterialInput Type, unsigned Channel = 0);
    std::string Parameter(const std::string& Name, const std::string& Type, const FNumbers& Default,
        bool Required, bool Interface = false);
    std::string Local(const std::string& Type, const std::string& Expr);
    FExpression Read(const FPort& Port, EPoint Point);
    FExpression Evaluate(const FNode& Node, const std::string& Output, EPoint Point);
    std::string Compute(FCall& Call, const std::string& Output, const std::string& Type, bool& SameRGB);
    FInput InterfaceInput(const FPort& Port);
    std::string Image(FCall& Call);
    std::string UV(unsigned Index, EPoint Point);
    void Surface(FCall& Call);
    FNode Connection(const FPort& Port);
    FPort OutputPort(const FPort& Port);
};
} // namespace Maho::AssetCompiler::Detail
