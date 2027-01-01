// Copyright (c) 2026 Maho Engine contributors.
#include <AssetCompiler/MaterialX.h>

#if MAHO_ASSET_MATERIALX
#include "Compiler.h"
#include "Libraries.h"
#include "XmlPreflight.h"
#include <MaterialXFormat/XmlIo.h>

#include <charconv>

namespace Maho::AssetCompiler::Detail
{
namespace
{
const MX::DocumentPtr& Definitions()
{
    // Share immutable declarations only. No search through cwd, DCC paths,
    // arbitrary node implementations, environment variables or XIncludes.
    static const auto Library = []
    {
        auto Lib = MX::createDocument();
        for (auto Name : {"stdlib/stdlib_defs.mtlx", "pbrlib/pbrlib_defs.mtlx",
                          "nprlib/nprlib_defs.mtlx", "bxdf/standard_surface.mtlx", "bxdf/open_pbr_surface.mtlx"})
        {
            const std::string Text(MaterialXLibrary(Name));
            if (Text.empty()) throw std::runtime_error("Missing MaterialX definition library "s + Name);
            auto Part = MX::createDocument();
            MX::readFromXmlString(Part, Text);
            Lib->importLibrary(Part);
        }
        if (Lib->getMatchingNodeDefs("surfacematerial").empty())
            throw std::runtime_error("Incomplete MaterialX definition library");
        return Lib;
    }();
    return Library;
}

struct FVisit
{
    std::set<const MX::Element*>& Active;
    const MX::Element* Element;
    FVisit(std::set<const MX::Element*>& Visited, const MX::ElementPtr& Item) : Active(Visited), Element(Item.get())
    {
        if (Active.size() >= 96) Reject(Item, "material graph exceeds traversal depth");
        if (!Active.insert(Element).second) Reject(Item, "cycle in connected material graph");
    }
    ~FVisit() { Active.erase(Element); }
};

std::string_view Trim(std::string_view Text)
{
    const auto Start = Text.find_first_not_of(" \t\r\n");
    if (Start == Text.npos) return {};
    return Text.substr(Start, Text.find_last_not_of(" \t\r\n") + 1 - Start);
}

void CheckPort(const FPort& P)
{
    const unsigned Count = P->hasValueString() + P->hasNodeName() + P->hasNodeGraphString() + P->hasInterfaceName();
    if (Count != 1 || (P->hasOutputString() && !P->hasNodeName() && !P->hasNodeGraphString()))
        Reject(P,"expected exactly one value or connection");
    const auto Owner = P->getParent();
    const auto Category = Owner->isA<MX::NodeDef>() ? Owner->asA<MX::NodeDef>()->getNodeString() : Owner->getCategory();
    const bool Angle = (Category=="rotate2d" && P->getName()=="amount")
        || (Category=="place2d" && P->getName()=="rotate");
    if (P->hasAttribute("defaultgeomprop") || (P->hasInterfaceName() && !P->isA<MX::Input>()))
        Reject(P,"invalid interface or geometry binding");
    if (P->hasAttribute("channels") || ((P->hasAttribute("unit") || P->hasAttribute("unittype")) &&
        (!Angle || P->getAttribute("unit")!="degree" || (P->hasAttribute("unittype") && P->getAttribute("unittype")!="angle"))))
        Reject(P,"unsupported channel or unit conversion");
    if (!P->hasType() || !P->getChildren().empty()) Reject(P,"expected a typed leaf port");
}
}

[[noreturn]] void Reject(const MX::ElementPtr& Element, const std::string& Why)
{
    throw std::runtime_error(Element->getNamePath() + " [" + Element->getCategory() + "] " + Why);
}

unsigned Width(const std::string& Type)
{
    if (Type == "float") return 1;
    if (Type == "vector2") return 2;
    if (Type == "vector3" || Type == "color3") return 3;
    if (Type == "vector4" || Type == "color4") return 4;
    return 0;
}

std::string GLSL(const std::string& Type)
{
    const auto N = Width(Type);
    if (!N) throw std::runtime_error("unsupported result type " + Type);
    return N == 1 ? "float" : "vec" + std::to_string(N);
}

bool IsLinear(const std::string& Space)
{
    return Space.empty() || Space == "lin_rec709" || Space == "linear" || Space == "raw";
}

FNumbers Numbers(const FPort& P)
{
    const auto N = Width(P->getType());
    if (!P->hasValueString() || !N) Reject(P,"expected a numeric value");
    std::string_view Rest = P->getValueString();
    FNumbers V{};
    for (unsigned I=0; I<N; ++I)
    {
        const auto Sep = Rest.find(',');
        auto Field = Trim(Rest.substr(0,Sep));
        if ((Sep == Rest.npos) != (I+1 == N) || Field.empty()) Reject(P,"incorrect component count");
        if (Field.front() == '+')
        {
            Field.remove_prefix(1);
            if (Field.empty() || Field.front()=='-') Reject(P,"invalid signed value");
        }
        const auto R = std::from_chars(Field.data(), Field.data()+Field.size(), V[I]);
        if (R.ec != std::errc{} || R.ptr != Field.data()+Field.size() || !std::isfinite(V[I]))
            Reject(P,"invalid or nonfinite numeric value");
        if (Sep != Rest.npos) Rest.remove_prefix(Sep+1);
    }
    if (P->getType().starts_with("color") && !IsLinear(P->getActiveColorSpace()))
    {
        if (P->getActiveColorSpace() != "srgb_texture") Reject(P,"unsupported color space");
        for (unsigned I=0; I<3; ++I)
            V[I] = V[I] <= .04045f ? V[I]/12.92f : std::pow((V[I]+.055f)/1.055f, 2.4f);
    }
    for (float Value : V)
        if (!std::isfinite(Value)) Reject(P,"color conversion overflow");
    return V;
}

std::string Literal(const FPort& P)
{
    const auto V = Numbers(P);
    auto Text = GLSL(P->getType()) + "(";
    for (unsigned I=0; I<Width(P->getType()); ++I)
    {
        char Buf[64];
        auto End = std::to_chars(Buf, Buf+sizeof Buf,V[I],std::chars_format::scientific);
        if (End.ec != std::errc{}) Reject(P,"unable to emit value");
        if (I) Text += ',';
        Text.append(Buf,End.ptr);
    }
    return Text + ")";
}

FInput FCall::Input(const std::string& Name)
{
    Consumed.insert(Name);
    if (auto In = Node->getInput(Name)) return In;
    if (auto In = Def->getActiveInput(Name)) return In;
    Reject(Node,"missing declaration for " + Name);
}

std::string FCall::Uniform(const std::string& Name)
{
    const auto P = Input(Name);
    if (!P->hasValueString()) Reject(P, "requires a static value");
    return P->getValueString();
}

unsigned FCall::Index(const std::string& Name)
{
    auto Text = Uniform(Name);
    unsigned Value{};
    auto End = std::from_chars(Text.data(), Text.data()+Text.size(), Value);
    if (End.ec!=std::errc{} || End.ptr!=Text.data()+Text.size() || Value>=UINT16_MAX)
        Reject(Node,"invalid index for " + Name);
    return Value;
}

bool FCall::IsDefault(const std::string& Name)
{
    const auto Given = Node->getInput(Name);
    if (!Given) return true;
    const auto Ref = Def->getActiveInput(Name);
    if (!Ref || !Given->hasValueString() || !Ref->hasValueString()) return false;
    return Width(Ref->getType()) ? Numbers(Given)==Numbers(Ref) : Given->getValueString()==Ref->getValueString();
}

void FCall::Finish()
{
    for (const auto& In : Node->getInputs())
        if (!Consumed.contains(In->getName()) && !IsDefault(In->getName()))
            Reject(In,"unsupported active input");
}

FDefinition FTranslation::Definition(const FNode& Node)
{
    const auto Def = Node->getNodeDef({},false);
    if (!Def || Def->getNodeString()!=Node->getCategory() || Def->getType()!=Node->getType()
        || Definitions()->getNodeDef(Def->getName()) != Def
        || ((!Node->hasAttribute("nodedef") || Node->hasAttribute("version"))
            && !Def->isVersionCompatible(Node->getVersionString())))
        Reject(Node,"unsupported standard node, version or input signature");
    for (const auto& Key : Node->getAttributeNames())
        if (Key!="type" && Key!="nodedef" && Key!="version" && Key!="colorspace" && Key!="xpos"
            && Key!="ypos" && Key!="doc" && Key!="uiname" && Key!="uifolder" && Key!="uicolor")
            Reject(Node,"unsupported node attribute " + Key);
    for (const auto& Child : Node->getChildren())
        if (!Child->isA<MX::Input>()) Reject(Child,"only input ports may bind a standard node");
    for (const auto& In : Node->getInputs())
    {
        const auto Expected = Def->getActiveInput(In->getName());
        if (!Expected || Expected->getType()!=In->getType()) Reject(In,"mismatched input type");
        CheckPort(In);
    }
    return Def;
}

void FTranslation::Declare(const std::string& Name, EMaterialInput Type, unsigned Channel)
{
    auto& List = Result.Source.Inputs;
    if (auto [It,New] = Fields.emplace(Name,List.size()); !New)
    {
        if (List[It->second].Type!=Type || List[It->second].Channel!=Channel)
            throw std::runtime_error("incompatible binding " + Name);
        return;
    }
    if (List.size()>=1024) throw std::runtime_error("material input budget exceeded");
    List.push_back({Name,Type,Channel});
}

std::string FTranslation::Parameter(const std::string& Name, const std::string& Type, const FNumbers& Default,
    bool Required, bool Interface)
{
    using E = EMaterialInput;
    constexpr E Kinds[]{E::Float,E::Float2,E::Float3,E::Float4};
    if (Name.empty() || Name.size()>1024 || !Width(Type))
        throw std::runtime_error("invalid geometry or interface parameter " + Name);
    const auto [It,New] = Properties.emplace(Name,FProperty{Result.Parameters.size(),Type,Interface});
    if (It->second.Type!=Type || It->second.Interface!=Interface)
        throw std::runtime_error("ambiguous property " + Name);
    auto Binding = BindingPrefix + "param" + std::to_string(It->second.Index);
    Declare(Binding,Kinds[Width(Type)-1]);
    if (New) Result.Parameters.push_back({Binding,Name,Default,Required});
    else if (const auto& P=Result.Parameters[It->second.Index]; P.Value!=Default || P.Required!=Required)
        throw std::runtime_error("inconsistent defaults for " + Name);
    return "GetValue(" + Binding + ")";
}

std::string FTranslation::Local(const std::string& Type, const std::string& Expr)
{
    const auto Name = "mxv" + std::to_string(Locals++);
    Result.Source.Surface += GLSL(Type) + " " + Name + "=" + Expr + ";\n";
    if (Result.Source.Surface.size()>120000) throw std::runtime_error("surface code budget exceeded");
    return Name;
}

FPort FTranslation::OutputPort(const FPort& P)
{
    // MaterialX owns namespace lookup. The implicit first output is safe
    // only when the referenced graph actually has a single output.
    const auto Found = P->getConnectedOutput();
    if (!Found || Found->getDocument()!=Doc || Found->getType()!=P->getType())
        Reject(P,"unknown or mismatched graph output");
    const auto Graph = Found->getParent()->asA<MX::NodeGraph>();
    if (!Graph || (!P->hasOutputString() && Graph->getOutputs().size()!=1)) Reject(P,"ambiguous graph output");
    return Found;
}

FNode FTranslation::Connection(const FPort& P)
{
    CheckPort(P);
    if (P->hasNodeGraphString())
    {
        FVisit Visiting(Stack,P);
        return Connection(OutputPort(P));
    }
    if (!P->hasNodeName()) Reject(P,"expected a node connection");
    // A compound graph input resolves its source in the outer scope.
    // The official input accessor handles that precedence before local lookup.
    const auto Node = P->getConnectedNode();
    if (!Node || Node->getDocument()!=Doc) Reject(P,"unknown connected node " + P->getNodeName());
    if (Node->getType()!="multioutput" && Node->getType()!=P->getType()) Reject(P,"connected type mismatch");
    if (Node->getType()!="multioutput" && P->hasOutputString() && P->getOutputString()!="out")
        Reject(P,"unknown output " + P->getOutputString());
    return Node;
}

FInput FTranslation::InterfaceInput(const FPort& P)
{
    const auto Graph = P->getAncestorOfType<MX::GraphElement>();
    const auto Bound = Graph ? Graph->getInput(P->getInterfaceName()) : nullptr;
    if (!Bound || Bound->getType()!=P->getType()) Reject(P,"invalid interface binding");
    CheckPort(Bound);
    return Bound;
}

FExpression FTranslation::Read(const FPort& P, EPoint Point)
{
    FVisit Visiting(Stack,P);
    CheckPort(P);
    const auto& Type = P->getType();
    if (!Width(Type)) Reject(P,"expected a numeric port");
    if (P->hasValueString())
    {
        if (P->getParent()->isA<MX::NodeGraph>() && P->isA<MX::Input>())
            return {Type,Parameter(P->getNamePath(),Type,Numbers(P),false,true)};
        return {Type,Literal(P)};
    }
    if (P->hasColorSpace() && !IsLinear(P->getColorSpace())) Reject(P,"unsupported color transform on a connection");
    if (P->hasInterfaceName()) return Read(InterfaceInput(P),Point);
    if (P->hasNodeGraphString()) return Read(OutputPort(P),Point);
    auto Value = Evaluate(Connection(P),P->getOutputString(),Point);
    if (Value.Type!=Type) Reject(P,"mismatched connection type");
    return Value;
}

FExpression FTranslation::Evaluate(const FNode& Node, const std::string& Output, EPoint Point)
{
    const FKey Key{Node.get(),Node->getType()=="multioutput" ? Output : std::string{},Point};
    if (const auto It=Done.find(Key); It!=Done.end()) return It->second;
    FVisit Visiting(Stack,Node);
    auto Def = Definition(Node);
    std::string Type = Node->getType();
    if (Type=="multioutput" || !Output.empty())
    {
        const auto Out = Def->getActiveOutput(Output);
        if (!Out) Reject(Node,"unknown or missing output " + Output);
        Type = Out->getType();
    }
    if (!Width(Type)) Reject(Node,"unsupported result type " + Type);
    FCall Call{Node,Def,Point,{}};
    bool SameRGB = false;
    const auto Code = Compute(Call,Output,Type,SameRGB);
    Call.Finish();
    return Done.emplace(Key,FExpression{Type,Local(Type,Code),SameRGB}).first->second;
}

FSurfaceDocument FTranslation::Build()
{
    FNode Root;
    for (const auto& N : Doc->getNodes())
    {
        if (N->getType()!="material" || (!Options.Material.empty() && N->getName()!=Options.Material)) continue;
        if (Root) Reject(N,"specify a material for a multi-material document");
        Root = N;
    }
    if (!Root) throw std::runtime_error("no matching surface material " + Options.Material);
    if (Root->getCategory()!="surfacematerial" || Root->getName().size()>1024) Reject(Root,"invalid surface root");
    Result.Source.Name = Root->getName();
    // The mesh host supplies the default position and coverage. A
    // specialized body cannot satisfy sibling surface requests.
    Result.Source.Outputs = Outputs | ESurfaceOutput::Silhouette;
    if (Outputs != ESurfaceOutput::Surface)
    {
        // Compacting two different output sets can put unrelated fields at
        // slot zero. Keep their binding names distinct, even after cooking.
        const auto Mask = std::to_string(static_cast<unsigned>(Outputs));
        BindingPrefix = "mxout" + Mask + "_";
        Result.Source.Name += "#outputs-" + Mask;
        if (Result.Source.Name.size()>1024) Reject(Root,"specialized material name too long");
    }
    FCall Material{Root,Definition(Root),EPoint::Center,{}};
    const auto P = Material.Input("surfaceshader");
    const auto S = Connection(P);
    Material.Finish();
    FCall Shader{S,Definition(S),EPoint::Center,{}};
    Surface(Shader);
    Shader.Finish();
    if (Result.Source.Surface.size()>120000) Reject(S,"generated shader too large");
    FMaterialSourceError Error;
    auto Program = CompileMaterialSurface(Result.Source,Error);
    if (!Program) Reject(S,Error.Message());
    if (!Program->IsValid() || Program->Bindings.size()!=Result.Source.Inputs.size()) Reject(S,"invalid surface program");
    // Binding indices are assigned by the first emitted access. Expressions
    // may read interface parameters in a different order from graph traversal.
    std::unordered_map<std::string_view,std::uint32_t> Slots;
    for (const auto& Binding : Program->Bindings) Slots.emplace(Binding.Name,Binding.Index);
    const auto Slot = [&](const auto& Row) { return Slots.at(Row.Name); };
    std::ranges::sort(Result.Parameters,{},Slot);
    std::ranges::sort(Result.Textures,{},Slot);
    Result.Program=std::move(*Program);
    return std::move(Result);
}

FSurfaceDocument Translate(std::string_view Xml, const FMaterialXOptions& Options, ESurfaceOutput Outputs)
{
    if (Outputs == ESurfaceOutput{} || Outputs > ESurfaceOutput::All
        || UsesAnySurfaceOutput(Outputs, ESurfaceOutput::Silhouette))
        throw std::runtime_error("expected a nonempty set of surface outputs; MaterialX has no position or coverage program");
    CheckMaterialXXml(Xml);
    auto Doc = MX::createDocument();
    Doc->removeAttribute("version");
    MX::XmlReadOptions Read;
    Read.upgradeVersion = false;
    Read.readXIncludeFunction = [](auto&&...) { throw std::runtime_error("external includes disabled"); };
    MX::readFromXmlString(Doc,std::string(Xml),{},&Read);
    if (Doc->getVersionString()!="1.39" && Doc->getVersionString()!="1.38")
        throw std::runtime_error("expected MaterialX 1.38 or 1.39");
    if (!Doc->getNodeDefs().empty() || !Doc->getImplementations().empty())
        throw std::runtime_error("custom implementation libraries are not accepted");
    for (const auto& Graph : Doc->getNodeGraphs())
        if (Graph->hasAttribute("nodedef")) Reject(Graph,"custom implementation graphs are not accepted");
    if (!IsLinear(Doc->getColorSpace())) throw std::runtime_error("unsupported document working color space");
    Doc->setDataLibrary(Definitions());
    return FTranslation(Doc,Options,Outputs).Build();
}
} // namespace Maho::AssetCompiler::Detail
#endif

namespace Maho::AssetCompiler
{
bool CompileMaterialX(std::string_view Xml, const FMaterialXOptions& Options, FSurfaceDocument& Out, std::string& Error)
{
    return CompileMaterialXOutputs(Xml, Options, ESurfaceOutput::Surface, Out, Error);
}

bool CompileMaterialXOutputs(std::string_view Xml, const FMaterialXOptions& Options, ESurfaceOutput Outputs,
    FSurfaceDocument& Out, std::string& Error)
{
#if MAHO_ASSET_MATERIALX
    try
    {
        auto Document = Detail::Translate(Xml,Options,Outputs);
        Out = std::move(Document);
        Error.clear();
        return true;
    }
    catch (const std::exception& E) { Error = "MaterialX: "; Error += E.what(); }
    catch (...) { Error = "MaterialX: unexpected translation failure"; }
#else
    (void)Xml; (void)Options; (void)Outputs; (void)Out;
    Error = "This offline tool was built without MAHO_ASSET_MATERIALX";
#endif
    return false;
}
} // namespace Maho::AssetCompiler
