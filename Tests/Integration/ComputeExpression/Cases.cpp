// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeGraph/BoundFunction.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>

namespace
{
using namespace Maho::Compute;
using namespace Maho::Compute::Expr;

#define CHECK(X) do { if (!(X)) { std::fprintf(stderr,"line %d: %s\n",__LINE__,#X); \
    throw std::runtime_error("Expression conformance"); } } while(false)

void Project()
{
    constexpr std::array<std::string_view,4> Names{"Position","Coverage","Color","Glow"};
    constexpr std::string_view Labels="HADTEP";
    std::string Error;
    for (bool Holes : {false,true}) for (bool Dynamic : {false,true})
    {
        FBuilder B;
        auto H=B.Capture("H"), A=B.Capture("A"), D=B.Capture("D");
        auto T=B.Capture("T"), E=B.Capture("E"), P=B.Capture("P");
        B.Output("Position",H);
        B.Output("Coverage",Holes ? A*(1.f-D) : A);
        B.Output("Color",T*(1.f-.5f*D));
        B.Output("Glow",Dynamic ? E*P : FTerm(0.f));
        const auto Reference=[&](unsigned X)
        {
            auto Bit=[=](unsigned I){return float((X>>I)&1u);};
            return std::array{Bit(0),Bit(1) && (!Holes || !Bit(2)) ? 1.f : 0.f,
                              Bit(3)*(1.f-.5f*Bit(2)),Dynamic ? Bit(4)*Bit(5) : 0.f};
        };
        for (unsigned Mask=1; Mask<16; ++Mask)
        {
            std::vector<std::string_view> Demand;
            for (unsigned I=0; I<4; ++I) if ((Mask>>I)&1u) Demand.push_back(Names[I]);
            FProgram Program;
            CHECK(B.Compile(Demand,Program,Error));
            unsigned Expected=0,Actual=0;
            for (unsigned X=0; X<64; ++X)
            {
                std::vector<FValue> Values, Results(Demand.size());
                for (const auto& In : Program.Inputs())
                {
                    const auto Index=Labels.find(In.Name);
                    CHECK(Index<6);
                    Actual |= 1u<<Index;
                    Values.emplace_back(float((X>>Index)&1u));
                }
                CHECK(Program.Evaluate(Values,Results,Error));
                const auto Ref=Reference(X);
                unsigned K=0;
                for (unsigned I=0; I<4; ++I)
                {
                    if (!((Mask>>I)&1u)) continue;
                    CHECK(Results[K++].Data[0] == Ref[I]);
                    for (unsigned J=0; J<6; ++J)
                        if (Reference(X^(1u<<J))[I]!=Ref[I]) Expected|=1u<<J;
                }
            }
            CHECK(Expected==Actual);
        }
    }
}

void Closure()
{
    FBuilder B;
    const auto Height=B.Capture("Height",1,"meters");
    const auto X=B.Argument("X",1,"meters");
    const auto Eye=B.Capture("Eye");
    B.Output("World",X+Height,"meters");
    B.Output("Projected",X+Height-Eye,"meters");
    FProgram World, Projected;
    std::string Error;
    CHECK(B.Compile({"World"},World,Error) && B.Compile({"Projected"},Projected,Error));
    CHECK(World.Revision() != Projected.Revision());
    FGraph Graph;
    const auto Elevation=Graph.Input<FValue>("H",false,"meters",1);
    const auto Camera=Graph.Input<FValue>("Camera",true);
    const FInput Args[]{{"X",1,"meters"}};
    FCapturePort Captures[]{{"Eye",Camera},{"Height",Elevation,1,"density"}};
    CHECK(!FBoundFunction::Bind(Graph,"WrongSemantic",World,Args,Captures,Error));
    Captures[1].Semantic="meters";
    CHECK(!FBoundFunction::Bind(Graph,"Missing",Projected,Args,std::span(Captures).last(1),Error));
    const auto Shared=FBoundFunction::Bind(Graph,"World",World,Args,Captures,Error);
    const auto PerView=FBoundFunction::Bind(Graph,"View",Projected,Args,Captures,Error);
    CHECK(Shared && PerView && Graph.Compile(Error,{false}));
    FInstance State;
    auto Call=[&](const auto& Function, float Expected)
    {
        const FValue In[]{4.f};
        FValue Out[1];
        CHECK(Function && Function->Evaluate(In,Out,Error));
        CHECK(Out[0].Data[0]==Expected && !Function->Evaluate({},Out,Error));
    };
    FRun First(Graph,State);
    CHECK(First.Bind(Elevation,1,FValue(5.f)));
    CHECK(First.Require(*Shared,1) && First.Require(*Shared,2) && First.Execute());
    CHECK(First.Stats().Executed==1 && !First.Explain(Camera,1));
    auto Old=First.Get<FBoundFunction>(*Shared);
    Call(Old,9.f);
    CHECK(Old->Signature().Inputs.size()==1 && Old->Signature().Inputs.front()==Args[0]);
    CHECK(Old->Signature().Accepts(ETarget::Host,EEffect::Pure,Args,Error));
    CHECK(!Old->Signature().Accepts(ETarget::Device,EEffect::Pure,World.Inputs(),Error));
    CHECK(!Old->Signature().Accepts(ETarget::Inline,EEffect::Pure,Args,Error));
    CHECK(Old->SourceSignature().Accepts(ETarget::Device,EEffect::Pure,World.Inputs(),Error));
    CHECK(Old->Signature().Outputs==World.Outputs() && Old->Signature().Revision==World.Revision());
    CHECK(First.Explain(*Shared)->KernelRevision==World.Revision());
    CHECK(First.Commit());
    FRun Views(Graph,State);
    CHECK(Views.Bind(Elevation,1,FValue(5.f)));
    for (unsigned V : {1u,2u})
        CHECK(Views.Bind(Camera,1,FValue(float(V)),V) && Views.Require(*PerView,V));
    CHECK(Views.Require(*Shared) && Views.Execute() && Views.Stats().Reused==1 && Views.Stats().Executed==2);
    Call(Views.Get<FBoundFunction>(*PerView,1),8.f);
    Call(Views.Get<FBoundFunction>(*PerView,2),7.f);
    CHECK(Views.Commit());
    FRun Invalid(Graph,State);
    CHECK(Invalid.Bind(Elevation,2,FValue(3.f,4.f)) && Invalid.Require(*Shared) && !Invalid.Execute());
    FRun Changed(Graph,State);
    CHECK(Changed.Bind(Elevation,2,FValue(8.f)) && Changed.Require(*Shared) && Changed.Execute());
    Call(Changed.Get<FBoundFunction>(*Shared),12.f);
    CHECK(Changed.Explain(*Shared)->OutputRevision!=First.Explain(*Shared)->OutputRevision);
    CHECK(Changed.Get<FBoundFunction>(*Shared)->Signature().Revision==Old->Signature().Revision);
    CHECK(Changed.Commit());
    Call(Old,9.f);
}

void Producers()
{
    FBuilder B;
    const auto H=B.Capture("Height",1,"meters");
    const auto X=B.Argument("X");
    B.Output("Z",X+H,"meters");
    B.Output("Density",X*10.f,"density");
    FProgram World, Other;
    std::string Error;
    CHECK(B.Compile({"Z"},World,Error) && B.Compile({"Density"},Other,Error));
    const FInput Args[]{{"X"}};
    FGraph Graph, Foreign;
    const auto Local=Graph.Input<FValue>("H",false,"meters",1);
    const auto Density=Graph.Input<FValue>("WrongUnit",false,"density",1);
    const auto Vector=Graph.Input<FValue>("Vector",false,"meters",3);
    const auto Untagged=Graph.Input<FValue>("Untagged");
    const auto Outside=Foreign.Input<FValue>("Outside",false,"meters",1);
    const auto Bind=[&](const auto& Port)
    {
        const FCapturePort C[]{{"Height",Port,1,"meters"}};
        return FBoundFunction::Bind(Graph,"World",World,Args,C,Error);
    };
    CHECK(!Bind(Density) && !Bind(Untagged) && !Bind(Vector) && !Bind(Outside));
    const FCapturePort Valid[]{{"Height",Local}};
    const auto F=FBoundFunction::Bind(Graph,"World",World,Args,Valid,Error);
    const FCapturePort Dead[]{{"Height",Outside}};
    const auto G=FBoundFunction::Bind(Graph,"Unrelated",Other,Args,Dead,Error);
    const auto Mid=Graph.Map("Copy",[](const FValue& V){return V;},Local);
    CHECK(F && G && Graph.Compile(Error));
    FInstance State;
    FRun Source(Graph,State);
    CHECK(Source.Require(*G) && Source.Execute() && !Source.Explain(Local));
    auto Wrong=Source.Get<FBoundFunction>(*G);
    CHECK(Wrong && Wrong->Signature().Outputs.front().Name=="Density" && Source.Commit());
    auto Delivered=Source.Deliver(*G);
    FRun Import(Graph,State);
    CHECK(Delivered && !Import.BindDelivery(*F,*Delivered));
    FRun Replace(Graph,State);
    CHECK(!Replace.BindShared(*F,133,Wrong) && !Replace.Error().empty());
    FRun Copy(Graph,State);
    CHECK(!Copy.Bind(*F,134,*Wrong));
    FRun Timed(Graph,State);
    CHECK(!Timed.BindSample(*F,TSample<FBoundFunction>{Wrong,135,2},{2,0}));
    FRun Normal(Graph,State);
    CHECK(Normal.Bind(Mid,9,FValue(42.f)) && Normal.Require(Mid) && Normal.Execute());
    CHECK(Normal.Get<FValue>(Mid)->Data[0]==42.f && !Normal.Explain(Local));
    FRun Ready(Graph,State);
    CHECK(Ready.Bind(Local,2,FValue(6.f)) && Ready.Require(*F) && Ready.Execute());
    const FValue In[]{2.f};
    FValue Out[1];
    CHECK(Ready.Get<FBoundFunction>(*F)->Evaluate(In,Out,Error) && Out[0].Data[0]==8.f);
}

void Contracts()
{
    const auto Siblings=[](bool Reverse)
    {
        FBuilder Source;
        auto A=Source.Argument("A"), B=Source.Argument("B");
        FTerm L=0.f, R=0.f;
        if (Reverse) { R=B*2.f; L=A+1.f; }
        else { L=A+1.f; R=B*2.f; }
        Source.Output("Difference",L-R);
        FProgram Program;
        std::string Why;
        CHECK(Source.Compile({"Difference"},Program,Why));
        return Program.Revision();
    };
    CHECK(Siblings(false)==Siblings(true));
    FBuilder B;
    auto X=B.Argument("X",3,"world");
    B.Output("Len",Sqrt(Dot(X,X)));
    std::string Error,Text="unchanged";
    FProgram P;
    CHECK(B.Compile({"Len"},P,Error));
    const auto Version=P.Revision();
    B.Output("Other",Length(X)+1.f);
    CHECK(B.Compile({"Len"},P,Error) && P.Revision()==Version);
    CHECK(!B.Compile({"Len","Len"},P,Error) && !B.Compile({"Missing"},P,Error) && P.Revision()==Version);
    CHECK(!P.EmitGLSL({{"X",3,"x","uv"}},{"result"},Text,Error) && Text=="unchanged");
    CHECK(P.EmitGLSL({{"X",3,"x","world"}},{"result"},Text,Error));
    FSignature Native=P.Signature();
    Native.Targets={ETarget::Host};
    Native.Effect=EEffect::Write;
    CHECK(!Native.Accepts(ETarget::Host,EEffect::Pure,P.Inputs(),Error));
    CHECK(!Native.Accepts(ETarget::Device,EEffect::Write,P.Inputs(),Error));
    Native.Targets.push_back(ETarget::Inline);
    CHECK(!Native.Accepts(ETarget::Inline,EEffect::Write,P.Inputs(),Error));
    CHECK(Native.Accepts(ETarget::Host,EEffect::Write,P.Inputs(),Error));
    FValue Result[]{42.f};
    FBuilder Constant;
    Constant.Output("Length",Length(FTerm(-3.f)));
    Constant.Output("Positive",Length(FTerm(4.f)));
    FProgram Folded;
    FValue Magnitudes[2];
    CHECK(Constant.Compile({"Length","Positive"},Folded,Error) && Folded.Evaluate({},Magnitudes,Error));
    CHECK(Magnitudes[0].Data[0]==3.f && Magnitudes[1].Data[0]==4.f);
    Constant.Output("Invalid",Min(FTerm(1.f),Sqrt(FTerm(-1.f))));
    CHECK(!Constant.Compile({"Invalid"},Folded,Error));
    CHECK(Constant.Compile({"Length"},Folded,Error));
    const FValue Bad[]{FValue(0.f,std::numeric_limits<float>::infinity(),0.f)};
    CHECK(!P.Evaluate(Bad,Result,Error) && Result[0].Data[0]==42.f);
    FBuilder Foreign,WrongType;
    Foreign.Output("Out",X+Foreign.Argument("Z",3));
    CHECK(!Foreign.Compile({"Out"},P,Error));
    CHECK(B.Compile({"Len"},P,Error) && P.Revision()==Version);
    WrongType.Output("Out",WrongType.Argument("A",2)+WrongType.Argument("B",3));
    CHECK(!WrongType.Compile({"Out"},P,Error));
    FBuilder Deep;
    auto Value=Deep.Argument("X");
    for (unsigned I=0; I<1024; ++I) Value=Value+1.f;
    Deep.Output("Long",Value);
    const FValue Start[]{2.f};
    CHECK(Deep.Compile({"Long"},P,Error) && P.Evaluate(Start,Result,Error) && Result[0].Data[0]==1026.f);
    FBuilder Zero;
    Zero.Output("Bad",1.f/Zero.Argument("Divisor"));
    const FValue Nil[]{0.f};
    CHECK(Zero.Compile({"Bad"},P,Error) && !P.Evaluate(Nil,Result,Error) && Result[0].Data[0]==1026.f);
}
}

int main()
{
    try { Project(); Closure(); Producers(); Contracts(); }
    catch (const std::exception& E) { std::fprintf(stderr,"%s\n",E.what()); return 1; }
    std::puts("Compute.Expression masks=60 states=3840 shared=1 views=2 old_snapshot=1 deep=1024");
    return 0;
}
