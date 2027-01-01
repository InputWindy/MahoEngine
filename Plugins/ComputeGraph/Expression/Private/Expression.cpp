// Copyright (c) 2026 Maho Engine contributors.
#include "Instructions.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <map>
#include <set>

namespace Maho::Compute::Expr
{
namespace Detail
{
struct FSource : FCode
{
    std::string Issue;
    std::map<std::size_t,std::string> LocalIssues;
};

struct FAccess
{
    static std::size_t Resolve(const std::shared_ptr<FSource>& Source, const FTerm& Term)
    {
        if (Term.Owner == Source) return Term.Id;
        if (Term.Owner) Source->LocalIssues.emplace(Source->Steps.size(),"Expression from a different builder");
        if (!std::isfinite(Term.Literal)) Source->LocalIssues.emplace(Source->Steps.size(),"Non-finite constant");
        Source->Steps.push_back({EOp::Literal,1,0,0,Term.Literal});
        return Source->Steps.size()-1;
    }
    static FTerm Append(const std::shared_ptr<FSource>& Source, FInstruction I)
    {
        FTerm Value(0);
        Value.Owner = Source;
        Value.Id = Source->Steps.size();
        Source->Steps.push_back(I);
        return Value;
    }
    static FTerm Make(EOp Op, const FTerm& A, const FTerm& B = 0.f)
    {
        const auto& Source = A.Owner ? A.Owner : B.Owner;
        if (!Source)
        {
            FValue Out;
            if (!std::isfinite(A.Literal) || !std::isfinite(B.Literal) || !Calculate({Op,1},A.Literal,B.Literal,Out))
                return std::numeric_limits<float>::quiet_NaN();
            return Out.Data[0];
        }
        const auto L = Resolve(Source,A);
        const auto R = Op >= EOp::Add ? Resolve(Source,B) : L;
        const auto X = Source->Steps[L].Width;
        const auto Y = Source->Steps[R].Width;
        if (X != Y && (Op == EOp::Dot || (X != 1 && Y != 1)))
            Source->LocalIssues.emplace(Source->Steps.size(),"Incompatible operand widths");
        const auto Width = Op == EOp::Length || Op == EOp::Dot ? 1u : std::max(X,Y);
        return Append(Source,{Op,Width,L,R});
    }
};

// Stable over inactive branches and builder allocation. Delimit each label and
// include the projected wiring, schema and arithmetic revision, never pointers.
static FRevision ProgramRevision(const FCode& Program)
{
    FRevision H = 14695981039346656037ull;
    auto Add = [&](std::uint64_t V)
    {
        for (unsigned I=0; I<8; ++I) { H ^= V & 255u; H *= 1099511628211ull; V >>= 8; }
    };
    auto Label = [&](std::string_view S)
    {
        Add(S.size());
        for (unsigned char C : S) { H ^= C; H *= 1099511628211ull; }
    };
    Add(1);
    Add(Program.Signature.Inputs.size());
    for (const auto& Input : Program.Signature.Inputs)
    {
        Label(Input.Name); Add(Input.Width); Label(Input.Semantic); Add(static_cast<unsigned>(Input.Kind));
    }
    Add(Program.Steps.size());
    for (const auto& I : Program.Steps)
    {
        Add(static_cast<unsigned>(I.Op)); Add(I.Width); Add(I.A); Add(I.B); Add(std::bit_cast<unsigned>(I.Literal));
    }
    Add(Program.Results.size());
    for (const auto& Output : Program.Signature.Outputs)
    {
        Label(Output.Name); Add(Output.Width); Label(Output.Semantic);
    }
    for (auto R : Program.Results) Add(R);
    return H ? H : 1;
}
}
using namespace Detail;

bool FSignature::Accepts(ETarget Target, EEffect Allowed, std::span<const FInput> Available, std::string& Error) const
{
    Error.clear();
    if (!Revision || Outputs.empty() || std::find(Targets.begin(),Targets.end(),Target) == Targets.end())
        return Fail(Error,"Invalid signature or unsupported execution target");
    if (Effect > Allowed || (Effect == EEffect::Write && Target == ETarget::Inline))
        return Fail(Error,"Implementation effects exceed host permissions");
    std::set<std::string_view> Names;
    for (const auto& Out : Outputs)
        if (Out.Name.empty() || !Names.insert(Out.Name).second || !Out.Width || Out.Width > 4)
            return Fail(Error,"Invalid output: " + Out.Name);
    Names.clear();
    for (const auto& In : Inputs)
    {
        if (In.Name.empty() || !Names.insert(In.Name).second || !In.Width || In.Width > 4)
            return Fail(Error,"Invalid input: " + In.Name);
        const auto Matches = [&](const FInput& A){return A.Name == In.Name;};
        const auto It = std::find_if(Available.begin(),Available.end(),Matches);
        if (It == Available.end() || *It != In || std::find_if(It+1,Available.end(),Matches) != Available.end())
            return Fail(Error,"Missing, ambiguous or incompatible input: " + In.Name);
    }
    return true;
}

FTerm operator+(FTerm A, FTerm B) { return FAccess::Make(EOp::Add,A,B); }
FTerm operator-(FTerm A, FTerm B) { return FAccess::Make(EOp::Sub,A,B); }
FTerm operator-(FTerm A)          { return FAccess::Make(EOp::Sub,0.f,A); }
FTerm operator*(FTerm A, FTerm B) { return FAccess::Make(EOp::Mul,A,B); }
FTerm operator/(FTerm A, FTerm B) { return FAccess::Make(EOp::Div,A,B); }
FTerm Min(FTerm A, FTerm B)       { return FAccess::Make(EOp::Min,A,B); }
FTerm Max(FTerm A, FTerm B)       { return FAccess::Make(EOp::Max,A,B); }
FTerm Dot(FTerm A, FTerm B)       { return FAccess::Make(EOp::Dot,A,B); }
FTerm Abs(FTerm A)                { return FAccess::Make(EOp::Abs,A); }
FTerm Length(FTerm A)             { return FAccess::Make(EOp::Length,A); }
FTerm Sqrt(FTerm A)               { return FAccess::Make(EOp::Sqrt,A); }
FTerm Saturate(FTerm A)           { return FAccess::Make(EOp::Saturate,A); }

FBuilder::FBuilder() : Source(std::make_shared<FSource>()) {}
FTerm FBuilder::Argument(std::string Name, unsigned Width, std::string Tag)
{ return Input({std::move(Name),Width,std::move(Tag),EInput::Argument}); }
FTerm FBuilder::Capture(std::string Name, unsigned Width, std::string Tag)
{ return Input({std::move(Name),Width,std::move(Tag),EInput::Capture}); }

FTerm FBuilder::Input(FInput Desc)
{
    auto& Inputs = Source->Signature.Inputs;
    if (Desc.Name.empty() || Desc.Width < 1 || Desc.Width > 4 ||
        std::any_of(Inputs.begin(),Inputs.end(),[&](const auto& I){return I.Name == Desc.Name;}))
        Source->Issue = "Invalid or duplicate input: " + Desc.Name;
    Inputs.push_back(std::move(Desc));
    return FAccess::Append(Source,{EOp::Input,Inputs.back().Width,Inputs.size()-1});
}

void FBuilder::Output(std::string Name, FTerm Value, std::string Tag)
{
    auto& Outputs = Source->Signature.Outputs;
    if (Name.empty() || std::any_of(Outputs.begin(),Outputs.end(),[&](const auto& O){return O.Name == Name;}))
        Source->Issue = "Invalid or duplicate output: " + Name;
    const auto Id = FAccess::Resolve(Source,Value);
    Source->Results.push_back(Id);
    Outputs.push_back({std::move(Name),Source->Steps[Id].Width,std::move(Tag)});
}

bool FBuilder::Compile(std::span<const std::string_view> Wanted, FProgram& Out, std::string& Error) const
{
    Error.clear();
    if (!Source->Issue.empty()) return Fail(Error,Source->Issue);
    if (Wanted.empty()) return Fail(Error,"No outputs requested");
    const auto& Ops = Source->Steps;
    const auto& Outputs = Source->Signature.Outputs;
    auto Program = std::make_shared<FCode>();
    auto& Desc = Program->Signature;
    Desc.Targets = {ETarget::Host,ETarget::Device,ETarget::Inline};
    std::vector<bool> Live(Ops.size());
    std::vector<std::size_t> Remap(Ops.size());
    std::set<std::string_view> Selected;
    for (auto Name : Wanted)
    {
        auto It = std::find_if(Outputs.begin(),Outputs.end(),[&](const auto& O){return O.Name == Name;});
        if (It == Outputs.end() || !Selected.insert(Name).second)
            return Fail(Error,"Missing or repeated output: " + std::string(Name));
        Desc.Outputs.push_back(*It);
        const auto Id = Source->Results[It-Outputs.begin()];
        Live[Id] = true;
        Program->Results.push_back(Id);
    }
    for (auto N=Ops.size(); N-- > 0;)
        if (Live[N] && Ops[N].Op >= EOp::Abs)
            Live[Ops[N].A] = Live[Ops[N].B] = true;
    for (const auto& [Id,Issue] : Source->LocalIssues)
        if (Live[Id]) return Fail(Error,Issue);
    // C++ leaves the build order of sibling operands unspecified. Assign
    // canonical registers by output and operand order for the cooked identity.
    // Keep the user-declared order of live arguments as the calling convention.
    std::vector<std::size_t> Stack;
    for (std::size_t N=0; N<Ops.size(); ++N)
    {
        if (!Live[N] || Ops[N].Op != EOp::Input) continue;
        auto I = Ops[N];
        Desc.Inputs.push_back(Source->Signature.Inputs[I.A]);
        I.A = Desc.Inputs.size()-1;
        Remap[N] = Program->Steps.size();
        Program->Steps.push_back(I);
        Live[N] = false;
    }
    for (auto& Id : Program->Results)
    {
        Stack.push_back(Id);
        while (!Stack.empty())
        {
            const auto N = Stack.back();
            if (!Live[N]) { Stack.pop_back(); continue; }
            auto I = Ops[N];
            if (I.Op >= EOp::Abs)
            {
                if (Live[I.A]) { Stack.push_back(I.A); continue; }
                if (Live[I.B]) { Stack.push_back(I.B); continue; }
                I.A = Remap[I.A];
                I.B = Remap[I.B];
            }
            Remap[N] = Program->Steps.size();
            Program->Steps.push_back(I);
            Live[N] = false;
            Stack.pop_back();
        }
        Id = Remap[Id];
    }
    Desc.Revision = ProgramRevision(*Program);
    Out.Code = std::move(Program);
    return true;
}

const FSignature& FProgram::Signature() const noexcept
{
    static const FSignature Empty;
    return Code ? Code->Signature : Empty;
}
}
