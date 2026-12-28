// Copyright (c) 2026 Maho Engine contributors.
#include <ScriptFeature/GameplayScripts.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace
{
using namespace Maho;
using V = FScriptValue;
using G = TGameplayFramework<ESpaceDimType::Space2D>;
using R = EGameplayTickResult;

#define EXPECT(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr,"Lua line %d, %s (%s)\n", \
    __LINE__, #__VA_ARGS__, std::string(Scripts.Error()).c_str()); return false; } } while (false)

FEntity First(const G& Game, const FGameplaySchema& Type)
{
    std::vector<FEntityChunkView> Chunks;
    FEntityQueryDesc D{};
    D.WithAll = {&Type.Descriptor().TypeId, 1};
    Game.GetRegistry().QueryChunksConstRaw(D,Chunks);
    return Chunks.empty() ? FEntity{} : Chunks.front().Entities[0];
}

struct FCompanion final : IGameplayFeature
{
    const FGameplaySchema* HP = nullptr;
    int Visits = 0;
    std::string_view GetName() const noexcept override { return "Companion"; }
    std::int32_t GetOrder() const noexcept override { return 50; }
    void OnFixedTick(const FGameplayTickContext& Ctx) override
    {
        FEntityQueryDesc D{};
        D.WithAll = {&HP->Descriptor().TypeId,1};
        if (!Ctx.SynchronizeColumns(D.WithAll)) { Ctx.Fail(); return; }
        std::vector<FEntityChunkView> Chunks;
        auto& Registry = *Ctx.Registry;
        Registry.QueryChunksConstRaw(D,Chunks);
        for (auto& Chunk : Chunks)
        {
            for (auto E : Chunk.GetEntities())
            {
                auto* Data = Registry.GetComponentRaw(E,HP->Descriptor().TypeId);
                if (!HP->Write(Data,0,V::MakeInt(HP->Read(Data,0).AsInt()+2))) { Ctx.Fail(); return; }
                ++Visits;
            }
        }
    }
};

bool Lifecycle(FTaskSystem& Tasks)
{
    std::vector<std::int64_t> Seen;
    FGameplayScriptOptions Settings;
    Settings.SourceLoader = [](std::string_view Name, std::string& Out, std::string& Path)
    {
        if (Name!="Health") { return false; }
        Out = "local M=require('maho') return M.Component{Name='HP',Fields={v=M.Int32(5)}}";
        Path = "Health.lua";
        return true;
    };
    FGameplayScripts Scripts(std::move(Settings));
    G Game;
    auto* Native = Game.AddFeature<FCompanion>();
    EXPECT(Native);
    EXPECT(Scripts.Bind({"Observe",false,true,[&](const auto&,FEntity,const V& Params)
    {
        Seen.push_back(Params.FindMapValue("n")->AsInt());
        return TScriptResult<V>::Ok({});
    }}));
    EXPECT(Scripts.Load(GetServiceRegistry(),R"lua(
        local M,HP=require("maho"),require("Health")
        M.Component{Name="Stats",Version=2,Fields={
            ammo=M.FixedArray(M.UInt32(4),2), direction=M.Float3(1,0,1), team=M.Enum({1,2}),
            foreign=M.Entity(), record=M.Struct{points=M.Int(8)}}}
        M.Tag("New")
        M.GameplayFeature{Name="Heal", Order=20, Before={"Companion"},
            Access={Write={HP,"Stats","New"},Structural=true,Commands={"Observe"}},
            OnAttach=function(ctx)
                local params={n=1}
                ctx:Command("Observe",0,params)
                params.n=2
                ctx:Command("Observe",0,params)
                ctx:Spawn{HP={},Stats={},New={}}
            end,
            OnBeginFrame=function(ctx)
                assert(ctx.Input.n==9)
                for id,v,s in ctx:Query(HP,"Stats","New") do
                    assert(s["ammo.2"]==4 and s["record.points"]==8 and s.team==1)
                    assert(s.direction[1]==1 and not pcall(function() s.direction[1]=0 end))
                    s.direction={3,4,5}
                    s.foreign=id
                    ctx:Remove(id,"New")
                end
            end,
            OnFixedTick=function(ctx)
                assert(ctx.StepDeltaTime==ctx.FixedDeltaTime)
                for id,h,s in ctx:Query(HP,"Stats") do
                    assert(s.direction[1]==3 and s.foreign==id)
                    h.v=h.v+1
                end
            end,
            OnDetach=function(ctx) ctx:Command("Observe",0,{n=3}) end}
        M.GameplayFeature{Name="ObserveHealth",Order=80,After={"Companion","Heal"},
            Access={Read={HP}},OnTick=function(ctx)
                for id,h in ctx:Query(HP) do ctx:Output(h.v) end
            end}
    )lua"));
    Native->HP = Scripts.FindComponent("HP");
    EXPECT(Native->HP && Scripts.FindComponent("Stats")->Version()==2);
    EXPECT(Scripts.Install(Game) && Game.Initialize());
    EXPECT(Seen==std::vector<std::int64_t>({1,2}));
    const auto* Stats = Scripts.FindComponent("Stats");
    auto* StatsRow = Game.GetRegistry().GetComponentRaw(First(Game,*Stats),Stats->Descriptor().TypeId);
    const auto Last = Stats->Fields().size()-1;
    EXPECT(Stats->Fields()[Last].Name=="team" && !Stats->Write(StatsRow,Last,V::MakeInt(9)));
    V Input = V::MakeMap({{"n",V::MakeInt(9)}});
    EXPECT(Scripts.SetInput(Input));
    Input.TryGetMutableMap()->front().Value = V::MakeInt(4);
    Tasks.Advance(Tasks.Frame()+1);
    EXPECT(Game.Tick({.FrameNumber=0,.DeltaTime=2.0/60,.Tasks=&Tasks})==R::Success);
    EXPECT(Native->Visits==2 && Scripts.Output().AsInt()==11);
    EXPECT(!Game.GetRegistry().HasComponentRaw(First(Game,*Native->HP),Scripts.FindComponent("New")->Descriptor().TypeId));
    Game.Shutdown();
    EXPECT(Seen==std::vector<std::int64_t>({1,2,3}));
    EXPECT(Scripts.Error().empty());
    return true;
}

bool Rejections()
{
    for (bool AtLoad : {true,false})
    {
        FGameplayScripts* Owner = nullptr;
        FGameplayScriptOptions Options;
        Options.SourceLoader = [&](std::string_view, std::string& Out, std::string& Path)
        {
            Owner->Close(); // Cannot destroy an executing VM.
            Out="return 1"; Path="ok.lua"; return true;
        };
        FGameplayScripts Scripts(Options);
        Owner = &Scripts;
        G Game;
        int Count = 0;
        EXPECT(Scripts.Bind({"Retire",false,false,[&](auto&,auto,auto&){ ++Count; return TScriptResult<V>::Ok({}); }}));
        std::string Code = "assert(require('ok')==1) "
            "Maho.GameplayFeature{Name='A',Commands={'Retire'},OnDetach=function(c) c:Command('Retire') end} "
            "Maho.GameplayFeature{Name='B',Order=1,";
        Code += AtLoad ? "OnAttach" : "OnTick";
        Code += "=function() error('rollback') end}";
        EXPECT(Scripts.Load(GetServiceRegistry(),Code) && Scripts.Install(Game));
        if (AtLoad) { EXPECT(!Game.Initialize()); }
        else { EXPECT(Game.Initialize() && Game.Tick({})==R::FeatureFailed); Game.Shutdown(); }
        EXPECT(Count==1 && Scripts.Error().find("rollback")!=std::string_view::npos);
    }
    for (auto Source : {
        "Maho.Component{Name='X',Version=1.5,Fields={x='int'}}",
        "Maho.Component{Name='X',Fields={p='noSuchType'}}",
        "Maho.Tag('X') Maho.Tag('X')",
        "Maho.GameplayFeature{Name='F',Write={'Missing'},OnTick=function() end}",
        "Maho.GameplayFeature{Name='X',Commands={'Unbound'},OnTick=function() end}",
        "Maho.GameplayFeature{Name='F',OnTick=123}",
        "error('unavailable game module')"})
    {
        FGameplayScripts Scripts;
        EXPECT(!Scripts.Load(GetServiceRegistry(),Source) && !Scripts.Error().empty());
    }
    {
        FGameplayScripts Scripts;
        G Game;
        EXPECT(Scripts.Load(GetServiceRegistry(),
            "Maho.GameplayFeature{Name='Broken',After={'Missing'},OnTick=function() end}"));
        EXPECT(!Scripts.Install(Game) && Game.GetFeatureCount()==0);
    }
    {
        FGameplayScripts Scripts;
        G Game;
        EXPECT(Scripts.Load(GetServiceRegistry(),
            "Maho.GameplayFeature{Name='Broken',OnAttach=function() error('abort') end}"));
        EXPECT(Scripts.Install(Game) && !Game.Initialize() && !Game.IsInitialized());
        EXPECT(Scripts.Error().find("abort") != std::string_view::npos);
    }

    for (auto Body : {"s.n=99 error('cancel')","s.n=99 s.b=2","s.n=99 s.k=1e100","s.n=99 s.k=4",
        "s.n=99 ctx:Command('Bad',id,{})","s.n=99 s.n=0/0","s.n=99 ctx:Destroy(id)",
        "s.n=99 ctx:Query('Unknown')", "s.n=99 s.n=nil","s.n=99 while true do end"})
    {
        FGameplayScripts Scripts({.InstructionsPerCall=100000});
        G Game;
        auto Code = std::string(R"lua(
            Maho.Component{Name='S',Fields={n=Maho.Int(7),b='bool',k=Maho.Enum({1,2})}}
            Maho.GameplayFeature{Name='A',Order=-1,Write={'S'},Structural=true,
                OnAttach=function(c) c:Spawn{S={}} end}
            Maho.GameplayFeature{Name='B',Write={'S'},OnTick=function(ctx)
                for id,s in ctx:Query('S') do )lua")+Body+" end end}";
        EXPECT(Scripts.Load(GetServiceRegistry(),Code) && Scripts.Install(Game) && Game.Initialize());
        auto& S=*Scripts.FindComponent("S");
        auto E=First(Game,S);
        auto Version=Game.GetRegistry().GetComponentWriteVersion();
        EXPECT(Game.Tick({})==R::FeatureFailed && Game.GetFailedFeatureName()=="B");
        EXPECT(Game.Tick({})==R::FeatureFailed && !Scripts.Error().empty());
        EXPECT(Version==Game.GetRegistry().GetComponentWriteVersion());
        EXPECT(S.Read(Game.GetRegistry().GetComponentConstRaw(E,S.Descriptor().TypeId),2).AsInt()==7);
    }
    return true;
}

bool Continuity()
{
    FGameplayScripts Scripts;
    G Game;
    EXPECT(Scripts.Load(GetServiceRegistry(),R"lua(
        Maho.Component{Name="Actor",Fields={n="int"}}
        Maho.Tag("Extra")
        local prior
        Maho.GameplayFeature{Name="Writer",Write={"Actor","Extra"},Structural=true,
            OnAttach=function(ctx) ctx:Spawn{Actor={n=1}} end,
            OnTick=function(ctx)
                for id,a in ctx:Query("Actor") do
                    if not prior then
                        ctx:Destroy(id)
                        ctx:Spawn{Actor={n=2}}
                        prior=id
                    else
                        assert(prior~=id and a.n==2)
                        ctx:Add(id,"Extra")
                        ctx:Destroy(prior)
                    end
                end
            end}
    )lua"));
    EXPECT(Scripts.Install(Game) && Game.Initialize());
    EXPECT(Game.Tick({})==R::Success);
    auto Replacement=First(Game,*Scripts.FindComponent("Actor"));
    EXPECT(Game.Tick({})==R::FeatureFailed && Game.GetRegistry().IsAlive(Replacement));
    EXPECT(!Game.GetRegistry().HasComponentRaw(Replacement,Scripts.FindComponent("Extra")->Descriptor().TypeId));
    return true;
}

bool Invalidation()
{
    FGameplayScripts Scripts;
    G Game;
    EXPECT(Scripts.Load(GetServiceRegistry(),R"lua(
        Maho.Component{Name="A",Fields={v=Maho.Int(1)}}
        Maho.Component{Name="B",Fields={v=Maho.Int(2)}}
        Maho.GameplayFeature{Name="New", Order=-1, Structural=true,Write={"A","B"},
            OnAttach=function(c) c:Spawn{A={},B={}} end}
        Maho.GameplayFeature{Name="Watch",Read={"A","B"},OnTick=function(c)
            local sum=0
            for e,a,b in c:QueryChanged("A","B") do sum=sum+a.v+b.v end
            c:Output(sum)
        end}
    )lua") && Scripts.Install(Game) && Game.Initialize());
    auto Tick = [&](int Expected) { return Game.Tick({})==R::Success && Scripts.Output().AsInt()==Expected; };
    EXPECT(Tick(3) && Tick(0) && Scripts.Stats().Skipped==1);
    auto& A=*Scripts.FindComponent("A");
    auto& B=*Scripts.FindComponent("B");
    auto E=First(Game,A);
    auto& Registry=Game.GetRegistry();
    EXPECT(B.Write(Registry.GetComponentRaw(E,B.Descriptor().TypeId),0,V::MakeInt(4)));
    EXPECT(Tick(5) && Tick(0));
    EXPECT(A.Write(Registry.GetComponentRaw(E,A.Descriptor().TypeId),0,V::MakeInt(3)));
    EXPECT(B.Write(Registry.GetComponentRaw(E,B.Descriptor().TypeId),0,V::MakeInt(5)));
    EXPECT(Tick(8));
    EXPECT(Registry.SetEntityPartitionGroup(E,9));
    Registry.SetPartitionGroupActive(9,false);
    EXPECT(Tick(0));
    Registry.SetPartitionGroupActive(9,true);
    EXPECT(Tick(8));
    return true;
}

bool Limits()
{
    {
        FGameplayScripts Scripts({.MaxActionsPerCall=1});
        G Game;
        EXPECT(Scripts.Load(GetServiceRegistry(),R"lua(
            Maho.Tag('Item')
            Maho.GameplayFeature{Name='Limit',Write={'Item'},Structural=true,OnTick=function(c)
                c:Spawn{Item={}}
                pcall(function() c:Spawn{Item={}} end)
            end}
        )lua") && Scripts.Install(Game) && Game.Initialize());
        EXPECT(Game.Tick({})==R::FeatureFailed && Scripts.Stats().BudgetFailures==1);
        EXPECT(!Game.GetRegistry().GetEntityCount());
    }
    for (int Mode=0; Mode<3; ++Mode)
    {
        FGameplayScriptOptions Options;
        if (Mode==0) { Options.MaxRowsPerCall=1; }
        if (Mode==1) { Options.MaxFieldsPerCall=3; }
        FGameplayScripts Scripts(Options);
        G Game;
        std::string Source=R"lua(
            Maho.Component{Name="A",Fields={n='number',b='bool'}}
            Maho.GameplayFeature{Name="Init",Write={"A"},Structural=true,
                OnAttach=function(c) c:Spawn{A={}} c:Spawn{A={}} end}
            Maho.GameplayFeature{Name="Run",Read={"A"},OnTick=function(c)
                for id,x in c:Query("A") do )lua";
        Source += Mode==2 ? "x.n=1 end end}" : "end end}";
        EXPECT(Scripts.Load(GetServiceRegistry(),Source) && Scripts.Install(Game) && Game.Initialize());
        EXPECT(Game.Tick({})==R::FeatureFailed);
        EXPECT(Scripts.Stats().Rows==(Mode==2 ? 2u : 0u));
    }
    return true;
}

bool Measure(int Count, bool Bulk, bool Changed, bool Dense=false)
{
    FGameplayScripts Scripts({.InstructionsPerCall=16'000'000});
    G Game;
    std::string Code="Maho.Component{Name='A',Fields={v=Maho.Int(2)}} "
        "Maho.GameplayFeature{Name='Sum',Write={'A'},OnTick=function(c) local total=0 ";
    if (Changed) { Code += "for id,x in c:QueryChanged('A') do total=total+x.v end "; }
    else if (Dense) { Code += "for ch in c:QueryChunks('A') do local x=ch:Edit('A','v') "
        "for i=1,ch.Count do x[i]=x[i]+1 total=total+x[i] end end "; }
    else if (Bulk) { Code += "for ch in c:QueryChunks('A') do local x=ch:Write('A').v "
        "for i=1,ch.Count do x[i]=x[i]+1 total=total+x[i] end end "; }
    else { Code += "for id,x in c:Query('A') do x.v=x.v+1 total=total+x.v end "; }
    Code += "c:Output(total) end}";
    EXPECT(Scripts.Load(GetServiceRegistry(),Code) && Scripts.Install(Game) && Game.Initialize());
    auto& Type=*Scripts.FindComponent("A");
    auto& D=Type.Descriptor();
    std::vector<std::byte> Row(D.Size);
    EXPECT(Type.Initialize(Row.data()));
    const void* Initial = Row.data();
    for (int I=0; I<Count; ++I)
    {
        EXPECT(Game.GetRegistry().CreateEntityInPartitionRaw(0,{&D,1},{&Initial,1}).IsValid());
    }
    std::vector<double> Times;
    for (int I=0; I<10; ++I)
    {
        const auto Start=std::chrono::steady_clock::now();
        EXPECT(Game.Tick({})==R::Success);
        double Ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-Start).count();
        if (I>0) { Times.push_back(Ms); }
        EXPECT(Scripts.Output().AsInt()==(Changed ? (I ? 0 : 2*Count) : Count*(3+I)));
    }
    EXPECT(Scripts.Stats().Queries==10 && Scripts.Stats().Rows==std::uint64_t(Count)*(Changed?1:10));
    std::sort(Times.begin(),Times.end());
    std::printf("Gameplay.Lua %s n=%d median=%.4fms max=%.4fms rows=%llu chunks=%llu\n",
        Changed?"unchanged":Dense?"dense":Bulk?"column":"row",Count,Times[4],Times.back(),
        static_cast<unsigned long long>(Scripts.Stats().Rows), static_cast<unsigned long long>(Scripts.Stats().Chunks));
    return true;
}
} // namespace

bool TestGameplayLuaContracts(Maho::FTaskSystem& Tasks)
{
    return Lifecycle(Tasks) && Rejections() && Continuity() && Invalidation() && Limits()
        && Measure(10000,false,false) && Measure(10000,true,false) && Measure(10000,true,false,true)
        && Measure(10000,false,true) && Measure(100000,true,false,true);
}
