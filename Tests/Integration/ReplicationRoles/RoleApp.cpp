// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <MahoGameplayScripts.h>
#include <ReplicationFeature/ReplicationFeature.h>

#include <cstdio>
#include <utility>

bool BindShared(Maho::FGameplayScripts&);
#if MAHO_GAME_SERVER
extern "C" bool MahoRoleServerNative(Maho::FGameplayScripts&);
#endif
#if MAHO_GAME_CLIENT
extern "C" bool MahoRoleClientNative(Maho::FGameplayScripts&);
#endif

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using Role = EReplicationRole;

struct FWorld
{
    FReplicationModel Model;
    FGameplayScripts Scripts;
    TGameplayFramework<ESpaceDimType::Space2D> Game;
    FReplicationScope Scope{73,1,21};
    FReplicationFeature* Link;

    FWorld(Role Side,FGameplayProgram& Program)
        : Model(Side,Side==Role::Subscriber ? 21 : 0),
          Scripts({.SourceLoader=std::move(Program.SourceLoader)}),
          Link(Game.AddFeature<FReplicationFeature>(Scope.World,Model)) {}

    bool Open(const FGameplayProgram& Program, int Expected)
    {
        if (!Link || !BindShared(Scripts) || !Scripts.BindReplication(Model) ||
            !Scripts.Load(GetServiceRegistry(),Program.Entry) || !Scripts.Install(Game) || !Game.Initialize())
        {
            std::fprintf(stderr,"Role load failed: %s\n",std::string(Scripts.Error()).c_str());
            return false;
        }
        Scope.Schema = Model.Schema().Version();
        return Scope.Schema && Scripts.Output().AsInt()==Expected && Link->Open({Scope,Model.Role()});
    }
};

#if MAHO_GAME_SERVER && MAHO_GAME_CLIENT
bool Exchange(FWorld& A, FWorld& B)
{
    const auto S = A.Scope;
    if (S != B.Scope) return false;
    auto Publish = [&](int HP)
    {
        using R = EReplicationResult;
        return A.Game.Tick({}) == EGameplayTickResult::Success &&
            A.Link->Publish(A.Game,S,4096) == R::Success &&
            B.Link->Apply(B.Game,S,A.Link->State(S)->Packet()) == R::Success &&
            B.Link->Dispatch(B.Game) && B.Scripts.Output().AsInt()==HP &&
            A.Link->Confirm(S,B.Link->State(S)->Ack()) == R::Success;
    };
    FCommandDecisions Result;
    return Publish(77) && B.Game.Tick({})==EGameplayTickResult::Success &&
        A.Link->ReceiveCommand(S,B.Link->Commands(S)->Packet())==ECommandResult::Success &&
        A.Link->DecideNext(A.Game,S) &&
        B.Link->ConfirmCommands(S,A.Link->Received(S)->Receipt(),Result)==ECommandResult::Success &&
        Result.Accepted(1) && Publish(68);
}
#endif

class FRoleTest final : public FEngineBase
{
    int OnRun() override
    {
        auto Publisher = GameplayProgram(Role::Publisher);
        auto Subscriber = GameplayProgram(Role::Subscriber);
        if (Publisher.has_value()!=bool(MAHO_GAME_SERVER) || Subscriber.has_value()!=bool(MAHO_GAME_CLIENT) ||
            GameplayProgram(static_cast<Role>(99))) return 1;
#if MAHO_GAME_SERVER
        FWorld Server(Role::Publisher,*Publisher);
        if (!MahoRoleServerNative(Server.Scripts) || !Server.Open(*Publisher,77)) return 2;
#endif
#if MAHO_GAME_CLIENT
        FWorld Client(Role::Subscriber,*Subscriber);
        if (!MahoRoleClientNative(Client.Scripts) || !Client.Open(*Subscriber,9)) return 3;
#endif
#if MAHO_GAME_SERVER && MAHO_GAME_CLIENT
        if (!Exchange(Server,Client)) return 4;
#endif
        return 0;
    }
};
}
MAHO_IMPLEMENT_ENGINE(FRoleTest)
