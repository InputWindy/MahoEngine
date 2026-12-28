// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <ReplicationFeature/ReplicationFeature.h>
#include <ScriptFeature/GameplayBindings.h>
#include <ScriptFeature/GameplayFields.h>
#include <ScriptFeature/GameplayScripts.h>

#include <cmath>
#include <cstdio>
#include <string>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using G = TGameplayFramework<ESpaceDimType::Space2D>;
using R = EReplicationResult;
using C = ECommandResult;
using Side = EReplicationRole;
using Tick = EGameplayTickResult;
using Value = FScriptValue;

#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr,"Replication Lua %d: %s\n", \
    __LINE__, #__VA_ARGS__); return false; } } while(false)

constexpr std::string_view GameSource = R"lua(
local M=require("maho")
local Rep=M.NativeComponent("Replication")
local Actor=M.Component{Name="Actor",Version=3,Fields={
    HP=M.Int32(100),Speed=M.Float(),Shield=M.Int32(),Badge=M.Int32(),Local=M.Int32()
}}
M.Replication{Component=Actor,Domains={
    {Name="Public",Id=1,Fields={"HP",{Name="Speed",Min=0,Max=8,Bits=12}},
        Audience=M.Audience.Relevant,Authority=M.Authority.Server,Priority=100,Frequency=60},
    {Name="Private",Id=2,Fields={"Shield"},Audience=M.Audience.Owner,Authority=M.Authority.Server},
    {Name="Others",Id=3,Fields={"Badge"},Audience=M.Audience.NonOwnerRelevant,Authority=M.Authority.Server}
}}
local Attack=M.NetworkCommand{Name="Attack",Id=8,Version=2,Direction=M.Direction.OwnerToAuthority,
    Fields={Amount=M.Int32()}}
M.GameplayFeature{Name="Rules",Execution=M.Execution.Authority,
    Access={Write={Rep,Actor},Structural=true},Handles={Attack},
    OnAttach=function(ctx)
        ctx:Spawn{[Rep]={Controller=21},[Actor]={HP=90,Speed=3,Shield=8,Badge=17,Local=52}}
    end,
    OnCommand=function(ctx,cmd)
        assert(cmd.Name==Attack and cmd.Sender==21 and cmd.Sequence>0)
        local a=ctx:Get(cmd.Entity,Actor)
        local amount=cmd.Data.Amount
        a.HP=a.HP-amount
        a.Shield=a.Shield+1
        assert(ctx:Get(cmd.Entity,Actor).HP==a.HP)
        if amount==11 then return M.Decision.Reject end
        if amount==12 then error("cancel attack") end
        if amount==13 then a.Shield="bad" end
        if amount==14 then ctx:Destroy(cmd.Entity) end
        if amount==15 and not ctx.Input then return M.Decision.Defer end
        return M.Decision.Accept
    end}
local settled=0
M.GameplayFeature{Name="HUD",Execution=M.Execution.Client,
    Access={Write={Actor,Rep},Commands={Attack},Structural=true},
    Observe={{Component=Actor,Fields={"HP","Shield"},Source=M.ChangeSource.Replication}},
    OnChanged=function(ctx,e,change)
        local a=ctx:Get(e,Actor)
        assert(change.Component==Actor and change.Source==M.ChangeSource.Replication)
        assert(change.New.HP==a.HP and change.New.Badge==nil)
        if change.Initial then assert(change.Old.HP==nil and change.Old.Shield==nil)
        else assert(change.Old.HP~=a.HP) end
        if ctx:IsOwner(e) then assert(change.New.Shield==a.Shield)
        else assert(change.Old.Shield==nil and change.New.Shield==nil) end
        a.Local=a.Local+1
        ctx:Output(a.HP)
    end,
    OnDecision=function(ctx,result)
        assert(result.Sequence==settled+1)
        settled=result.Sequence
        ctx:Output(result.Accepted and settled or -settled)
    end,
    OnTick=function(ctx)
        if ctx.Input==-1 then
            for chunk in ctx:QueryChunks(Actor) do chunk:Edit(Actor,"HP")[1]=0 end
            return
        end
        for e,a,id in ctx:Query(Actor,Rep) do
            assert(ctx:Resolve(id.Object)==e and #id.Object==16)
            if ctx.Input==-2 then a.Local=999 a.HP=0
            elseif ctx.Input==-3 then ctx:Remove(e,Actor)
            elseif ctx.Input==-4 then ctx:Destroy(e)
            elseif ctx.Input==-5 then ctx:Submit(Attack,e,{Amount=1.5})
            elseif ctx.Input==-6 then ctx:Submit(Attack,e,{Amount=7})
            elseif ctx.Input==-7 then ctx:Spawn{[Rep]={Controller=21}}
            elseif ctx.Input==-8 then id.Controller="000000000000002a"
            elseif ctx:IsOwner(e) and ctx.Input then
                local data={Amount=ctx.Input}
                ctx:Submit(Attack,e,data)
                data.Amount=99
            end
        end
    end}
)lua";

FEntity First(const G& Game)
{
    const auto* Id = TypeToken<FReplicationComponent>();
    FEntityQueryDesc Query{};
    Query.WithAll = {&Id,1};
    std::vector<FEntityChunkView> Chunks;
    Game.GetRegistry().QueryChunksConstRaw(Query,Chunks);
    return Chunks.empty() ? FEntity{} : Chunks.front().Entities[0];
}

struct FLuaWorld
{
    FReplicationModel Model;
    FGameplayScripts Scripts;
    G Game;
    FReplicationFeature* Link = Game.AddFeature<FReplicationFeature>(73,Model);
    FReplicationScope Scope{73,1,21};
    explicit FLuaWorld(Side Role) : Model(Role,Role == Side::Subscriber ? 21 : 0) {}
    bool Open(std::string_view Source=GameSource)
    {
        CHECK(Link && Scripts.BindReplication(Model) && Scripts.Load(GetServiceRegistry(),Source));
        CHECK(Scripts.Install(Game) && Game.Initialize());
        Scope.Schema = Model.Schema().Version();
        CHECK(Link->Open({Scope,Model.Role()}));
        return true;
    }
    Value ReadField(std::string_view Component,std::string_view Field) const
    {
        const auto& Actor = *Scripts.FindComponent(Component);
        auto* Row = Game.GetRegistry().GetComponentConstRaw(First(Game),Actor.Descriptor().TypeId);
        for (std::size_t I=0; I<Actor.Fields().size(); ++I)
        {
            if (Actor.Fields()[I].Name==Field) { return Actor.Read(Row,I); }
        }
        return {};
    }
    std::int64_t Read(std::string_view Field) const { return ReadField("Actor",Field).AsInt(INT64_MIN); }
};

bool Publish(FLuaWorld& A,FLuaWorld& B)
{
    auto S = A.Scope;
    CHECK(S==B.Scope && A.Game.Tick({.DeltaTime=1./30})==Tick::Success);
    CHECK(A.Link->Publish(A.Game,S,4096)==R::Success);
    auto Wire = A.Link->State(S)->Packet();
    CHECK(B.Link->Apply(B.Game,S,Wire.first(Wire.size()-1))==R::Invalid);
    CHECK(B.Link->Apply(B.Game,S,Wire)==R::Success);
    CHECK(B.Link->Apply(B.Game,S,Wire)==R::Duplicate);
    CHECK(A.Link->Confirm(S,B.Link->State(S)->Ack())==R::Success);
    return true;
}

bool Command(FLuaWorld& A,FLuaWorld& B,int Amount,bool Accept)
{
    auto S=A.Scope;
    auto HP=A.Read("HP"), Shield=A.Read("Shield");
    auto& Out=*B.Link->Commands(S);
    auto Seq=Out.Confirmed()+1;
    CHECK(B.Scripts.SetInput(Value::MakeInt(Amount)) && B.Game.Tick({})==Tick::Success);
    CHECK(Out.Pending()==1 && A.Link->ReceiveCommand(S,Out.Packet())==C::Success);
    CHECK(A.Link->ReceiveCommand(S,Out.Packet())==C::Duplicate);
    if (Amount==15)
    {
        CHECK(!A.Link->DecideNext(A.Game,S) && A.Read("HP")==HP && A.Read("Shield")==Shield);
        CHECK(A.Scripts.SetInput(Value::MakeBool(true)));
    }
    CHECK(A.Link->DecideNext(A.Game,S) && !A.Link->DecideNext(A.Game,S));
    CHECK(A.Read("HP")==HP-(Accept?Amount:0) && A.Read("Shield")==Shield+(Accept?1:0));
    CHECK(A.Link->ReceiveCommand(S,Out.Packet())==C::Stale);
    auto Receipt=A.Link->Received(S)->Receipt();
    FCommandDecisions Decisions;
    const auto Calls=B.Scripts.Stats().Calls;
    CHECK(B.Link->ConfirmCommands(S,Receipt,Decisions)==C::Success && Decisions.Accepted(Seq)==Accept);
    CHECK(B.Link->ConfirmCommands(S,Receipt,Decisions)==C::Duplicate);
    CHECK(B.Scripts.Stats().Calls==Calls && B.Link->Dispatch(B.Game) && B.Link->Dispatch(B.Game));
    CHECK(B.Scripts.Stats().Calls==Calls+1 && B.Scripts.Output().AsInt()==std::int64_t(Seq)*(Accept?1:-1));
    return true;
}

bool LuaPair()
{
    FLuaWorld A(Side::Publisher), B(Side::Subscriber);
    CHECK(A.Open() && B.Open());
    CHECK(!First(B.Game).IsValid() && A.Read("Local")==52 && Publish(A,B));
    CHECK(B.Read("HP")==90 && B.Read("Shield")==8 && B.Read("Badge")==0);
    CHECK(B.Read("Local")==0 && B.Scripts.Output().IsNull());
    CHECK(B.Link->Dispatch(B.Game) && B.Link->Dispatch(B.Game) && B.Read("Local")==1);
    CHECK(B.Scripts.Output().AsInt()==90 && Command(A,B,7,true) && Command(A,B,11,false));
    CHECK(B.Read("HP")==90 && Publish(A,B) && B.Read("Local")==1 && B.Read("HP")==83);
    CHECK(B.Link->Dispatch(B.Game) && B.Read("Local")==2 && B.Scripts.Output().AsInt()==83);
    CHECK(Command(A,B,15,true) && A.Scripts.Error().empty());
    CHECK(Command(A,B,12,false) && A.Scripts.Error().find("cancel attack")!=std::string_view::npos);
    CHECK(Command(A,B,13,false) && Command(A,B,14,false));
    CHECK(A.Model.Transfer(First(A.Game),42) && Publish(A,B));
    CHECK(!B.Model.IsOwner(First(B.Game)) && B.Read("Shield")==0 && B.Read("Badge")==17);
    CHECK(B.Link->Dispatch(B.Game) && B.Read("Local")==3 && B.Read("HP")==68);
    CHECK(B.Scripts.Error().empty());
    return true;
}

bool Events()
{
    constexpr auto Code = R"lua(
local M = require("maho")
local Rep = M.NativeComponent("Replication")
local Actor = M.Component{Name="Actor",Fields={HP=M.Int32(),Local=M.Int32()}}
M.Replication{Component=Actor,Domains={{Name="State",Id=1,Fields={"HP"},
    Audience=M.Audience.Relevant,Authority=M.Authority.Server}}}
local Splash = M.NetworkEvent{Name="Splash",Id=2,Direction=M.Direction.AuthorityToObserver,
    Fields={Size=M.Int32()}}
M.GameplayFeature{Name="Logic",Execution=M.Execution.Authority,
    Access={Write={Rep,Actor},Structural=true,Emits={Splash}},
    OnAttach=function(ctx) ctx:Spawn{[Rep]={Controller=21},[Actor]={HP=44}} end,
    OnTick=function(ctx)
        if not ctx.Input then return end
        for e,a in ctx:Query(Actor) do
            local data={Size=a.HP}
            ctx:Emit(Splash,e,data,"0000000000000015")
            data.Size=0
        end
    end}
M.GameplayFeature{Name="Fx",Execution=M.Execution.Client,
    Access={Write={Actor}},Events={Splash},
    OnEvent=function(ctx,msg)
        assert(msg.Sequence==1 and msg.BaselineStep>0 and msg.Name==Splash)
        local actor=ctx:Get(msg.Entity,Actor)
        actor.Local=actor.Local+msg.Data.Size
        ctx:Output(actor.Local)
    end}
)lua";
    FLuaWorld A(Side::Publisher), B(Side::Subscriber);
    CHECK(A.Open(Code) && B.Open(Code) && Publish(A,B));
    const auto S = A.Scope;
    CHECK(A.Scripts.SetInput(Value::MakeBool(true)) && A.Game.Tick({.DeltaTime=1./30})==Tick::Success);
    std::span<const std::byte> Message;
    CHECK(A.Link->PrepareEvent(A.Game,S,0,Message)==R::Success);
    CHECK(B.Link->ReceiveEvent(S,Message)==C::Success && B.Read("Local")==0);
    CHECK(B.Link->Dispatch(B.Game) && B.Read("Local")==44 && B.Scripts.Output().AsInt()==44);
    CHECK(B.Link->ReceiveEvent(S,Message)==C::Stale && B.Link->Dispatch(B.Game) && B.Read("Local")==44);
    FCommandDecisions D;
    CHECK(A.Link->ConfirmEvents(S,B.Link->ReceivedEvents(S)->Receipt(),D)==C::Success && D.Accepted(1));

    for (const bool MissingPermission : {true,false})
    {
        std::string Bad = Code;
        const std::string_view Body = MissingPermission ? ",Emits={Splash}" : "AuthorityToObserver";
        Bad.replace(Bad.find(Body),Body.size(),MissingPermission ? "" : "AuthorityToOwner");
        FLuaWorld X(Side::Publisher), Y(Side::Subscriber);
        CHECK(X.Open(Bad) && Y.Open(Bad) && Publish(X,Y));
        CHECK(X.Scripts.SetInput(Value::MakeBool(true)) && X.Game.Tick({})==Tick::FeatureFailed);
        CHECK(!X.Link->Events(X.Scope).Pending && X.Scripts.Error().find(
            MissingPermission ? "undeclared network event" : "wrong event audience")!=std::string_view::npos);
    }
    return true;
}

bool Rejections()
{
    {
        FGameplayScripts NoModel;
        CHECK(!NoModel.Load(GetServiceRegistry(),GameSource));
    }
    {
        FReplicationModel Model(Side::Publisher);
        FGameplayScripts Scripts;
        G Game;
        CHECK(Game.AddFeature<FReplicationFeature>(73,Model));
        auto Source = std::string(GameSource) + R"lua(
            M.GameplayFeature{Name="OnlyUI",Execution=M.Execution.Client,After={"UI"},
                Read={"UIView"},Commands={"UI.Show"},OnAttach=function() error("wrong role") end}
        )lua";
        CHECK(Scripts.BindReplication(Model) && Scripts.Load(GetServiceRegistry(),Source));
        CHECK(Scripts.Install(Game) && Game.Initialize() && Scripts.Error().empty());
    }
    for (const auto* Bad : {
        "M.Replication{Component=X,Domains={{Name='D',Id=1,Fields={'E'},Audience='Owner',Authority='Server'}}}",
        "M.Replication{Component=X,Domains={{Name='D',Id=1,Fields={'A'},Audience='All',Authority='Server'}}}",
        "M.NetworkCommand{Name='Move',Id=1,Direction='Client',Fields={x='int'}}",
        "M.GameplayFeature{Name='Bad',Handles={'Unknown'},OnCommand=function() end}",
        "M.NetworkEvent{Name='Evt',Id=8,Direction='OwnerToAuthority',Fields={Amount=M.Int32()}}",
        "M.NetworkEvent{Name='Evt',Id=8,Direction='AuthorityToOwner',Fields={Amount=M.Int32()}} "
            "M.GameplayFeature{Name='Bad',Execution='Client',Emits={'Evt'},OnTick=function() end}",
        "M.NetworkEvent{Name='Evt',Id=8,Direction='AuthorityToOwner',Fields={Amount=M.Int32()}} "
            "M.GameplayFeature{Name='Bad',Execution='Authority',Events={'Evt'},OnEvent=function() end}",
        "M.GameplayFeature{Name='Bad',OnChanged=function() end}"})
    {
        FReplicationModel Model(Side::Publisher);
        FGameplayScripts Scripts;
        std::string Code="local M=Maho local X=M.Component{Name='X',Fields={A='int',E='entity'}} "
            "M.Replication{Component=X,Domains={{Name='OK',Id=2,Fields={'A'},Audience='Relevant',Authority='Server'}}} ";
        CHECK(Scripts.BindReplication(Model) && !Scripts.Load(GetServiceRegistry(),Code+Bad));
    }
    for (int Mode=-1; Mode>=-8; --Mode)
    {
        FLuaWorld A(Side::Publisher), B(Side::Subscriber);
        CHECK(A.Open() && B.Open());
        if (Mode==-6) { CHECK(A.Model.Transfer(First(A.Game),42)); }
        CHECK(Publish(A,B) && B.Link->Dispatch(B.Game) && B.Scripts.SetInput(Value::MakeInt(Mode)));
        CHECK(B.Game.Tick({})==Tick::FeatureFailed && !B.Scripts.Error().empty());
        CHECK(B.Read("Local")==1 && B.Read("HP")==90 && !B.Link->Commands(B.Scope)->Pending());
    }
    return true;
}

bool NativeCommands()
{
    struct FNative { std::int32_t Input = 0; };
    for (bool Alias : {false,true})
    {
        auto Row = FGameplaySchema::Native<FNative>("Native",{
            GameplayFields::Input<FNative>("value",&FNative::Input)},true);
        FReplicationModel Model(Side::Subscriber,21);
        FGameplayScripts Scripts;
        CHECK(Model.Schema().AddDomain({1,"OnlyNative",Row.get(),{{"value"}}}));
        CHECK(Scripts.BindReplication(Model));
        if (Alias)
        {
            CHECK(Scripts.Bind(FGameplaySchema::Native<FNative>("Alias",{
                GameplayFields::Input<FNative>("local",&FNative::Input)},true)));
        }
        CHECK(Scripts.Load(GetServiceRegistry(),"return true")!=Alias);
    }
    for (std::string Field : {"goalX","goalY","goalZ","requestId","areaMask"})
    {
        FLuaWorld A(Side::Publisher), B(Side::Subscriber);
        CHECK(BindGameplayComponents(A.Scripts) && BindGameplayComponents(B.Scripts));
        const auto Source = "local field='" + Field + R"lua('
            local M=Maho
            M.Replication{Component="NavAgent",Domains={{Name="Goal",Id=4,Fields={field},
                Audience=M.Audience.Relevant,Authority=M.Authority.Server}}}
            M.Replication{Component="LocalTransform2D",Domains={{Name="Scale",Id=5,Fields={"scaleX"},
                Audience=M.Audience.Relevant,Authority=M.Authority.Server}}}
            M.GameplayFeature{Name="Spawn",Execution=M.Execution.Authority,Structural=true,
                Write={"Replication","NavAgent","LocalTransform2D"},
                OnAttach=function(ctx)
                    ctx:Spawn{Replication={Controller=21},LocalTransform2D={scaleX=2},
                        NavAgent={goalX=1,goalY=2,goalZ=3,requestId="000000000000000b"}}
                end}
            M.GameplayFeature{Name="Move",Execution=M.Execution.Client,
                Read={"NavAgent"},Write={"LocalTransform2D"},
                Commands={"Scene.SetLocalPosition","Navigation.SetGoal"},
                OnTick=function(ctx)
                    for e,t in ctx:Query("LocalTransform2D","NavAgent") do
                        t.scaleY=3
                        ctx:Command("Scene.SetLocalPosition",e,{x=7,y=4})
                        ctx:Command("Navigation.SetGoal",e,{x=5,y=6})
                    end
                end}
        )lua";
        CHECK(A.Open(Source) && B.Open(Source) && Publish(A,B));
        const auto Before=B.Game.GetRegistry().GetComponentWriteVersion();
        const auto Result=B.Game.Tick({});
        CHECK(B.ReadField("LocalTransform2D","scaleX").AsDouble()==2);
        if (Field=="areaMask")
        {
            CHECK(Result==Tick::Success && B.Scripts.Stats().Commands==2);
            CHECK(B.ReadField("LocalTransform2D","x").AsDouble()==7);
            CHECK(B.ReadField("LocalTransform2D","scaleY").AsDouble()==3);
            CHECK(B.ReadField("NavAgent","goalX").AsDouble()==5 && B.ReadField("NavAgent","goalY").AsDouble()==6);
            CHECK(B.ReadField("NavAgent","requestId").AsString()=="0000000000000001");
        }
        else
        {
            CHECK(Result==Tick::FeatureFailed && B.Scripts.Stats().Commands==0);
            CHECK(B.Scripts.Error().find("native command")!=std::string_view::npos);
            CHECK(B.Game.GetRegistry().GetComponentWriteVersion()==Before);
        }
    }
    return true;
}

// A native endpoint has different component storage and private state.
// Its compatibility with Lua comes only from the selected field contracts.
struct FNativeActor
{
    float Speed = 0;
    std::int32_t Local = -41, Badge = 0, Shield = 0, HP = 100;
};

bool Interop(Side NativeRole)
{
    using T = FNativeActor;
    auto Type = FGameplaySchema::Native<T>("Actor",{
        GameplayFields::Input<T>("Shield",&T::Shield),
        GameplayFields::Input<T>("Speed",&T::Speed),
        GameplayFields::Input<T>("Badge",&T::Badge),
        GameplayFields::Input<T>("HP",&T::HP)
    },true,3);
    FReplicationModel Model(NativeRole,NativeRole==Side::Subscriber ? 21 : 0);
    auto& Schema=Model.Schema();
    using Audience = EReplicationAudience;
    CHECK(Type && Schema.AddDomain({2,"Private",Type.get(),{{"Shield"}},Audience::Owner}));
    CHECK(Schema.AddDomain({3,"Others",Type.get(),{{"Badge"}},Audience::NonOwnerRelevant}));
    CHECK(Schema.AddDomain({1,"Public",Type.get(),
        {{"HP"},{"Speed",FReplicationQuantization{0,8,12}}},Audience::Relevant}));
    CHECK(Schema.AddCommand({8,"Attack",2,{{"Amount",EGameplayScalar::Int32}}}) && Schema.Seal());
    if (NativeRole==Side::Publisher)
    {
        CHECK(Model.Handle("Attack",[&](const FReplicationInvocation& Cmd)
        {
            auto* Amount=Cmd.Data.FindMapValue("Amount");
            auto* Actor=Cmd.Registry.GetComponentConst<T>(Cmd.Entity);
            return Cmd.Sender==21 && Actor && Amount &&
                Cmd.Set(Cmd.Entity,*Type,"HP",Value::MakeInt(Actor->HP-Amount->AsInt())) ?
                EReplicationDecision::Accept : EReplicationDecision::Reject;
        }));
    }
    G Native;
    auto* Link = Native.AddFeature<FReplicationFeature>(73,Model);
    FLuaWorld Lua(NativeRole==Side::Publisher ? Side::Subscriber : Side::Publisher);
    CHECK(Lua.Open() && Lua.Scope.Schema==Schema.Version());
    auto S=Lua.Scope;
    CHECK(Link && Native.Initialize() && Link->Open({S,NativeRole}));
    if (NativeRole==Side::Publisher)
    {
        auto Entity=Native.GetRegistry().CreateEntity(FReplicationComponent{17,1,21,1},T{3,71,17,8,90});
        CHECK(Entity.IsValid() && Link->Publish(Native,S,4096)==R::Success);
        CHECK(Lua.Link->Apply(Lua.Game,S,Link->State(S)->Packet())==R::Success && Lua.Link->Dispatch(Lua.Game));
        CHECK(Lua.Read("Local")==1 && Lua.Read("HP")==90 && Lua.Read("Shield")==8 && Lua.Read("Badge")==0);
        CHECK(Lua.Scripts.SetInput(Value::MakeInt(7)) && Lua.Game.Tick({})==Tick::Success);
        CHECK(Link->ReceiveCommand(S,Lua.Link->Commands(S)->Packet())==C::Success);
        CHECK(Link->DecideNext(Native,S) && Native.GetRegistry().GetComponentConst<T>(Entity)->HP==83);
    }
    else
    {
        CHECK(Lua.Link->Publish(Lua.Game,S,4096)==R::Success);
        CHECK(Link->Apply(Native,S,Lua.Link->State(S)->Packet())==R::Success);
        const auto Entity=First(Native);
        auto* Row=Native.GetRegistry().GetComponentConst<T>(Entity);
        CHECK(Row && Row->Local==-41 && Row->HP==90 && Row->Shield==8 && Row->Badge==0 && std::abs(Row->Speed-3)<0.002);
        CHECK(Model.Submit(Entity,"Attack",Value::MakeMap({{"Amount",Value::MakeInt(7)}}))==C::Success);
        CHECK(Lua.Link->ReceiveCommand(S,Link->Commands(S)->Packet())==C::Success);
        CHECK(Lua.Link->DecideNext(Lua.Game,S) && Lua.Read("HP")==83 && Lua.Read("Shield")==9);
    }
    return Lua.Scripts.Error().empty();
}

class FTest final : public FEngineBase
{
    int OnRun() override
    {
        return LuaPair() && Events() && Interop(Side::Publisher) && Interop(Side::Subscriber)
            && Rejections() && NativeCommands() ? 0 : 1;
    }
};
}
MAHO_IMPLEMENT_ENGINE(FTest)
