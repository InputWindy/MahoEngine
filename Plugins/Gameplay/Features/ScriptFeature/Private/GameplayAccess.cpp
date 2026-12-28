// Copyright (c) 2026 Maho Engine contributors.
#include "GameplayScriptsInternal.h"
#include <ScriptFeature/GameplayFields.h>

#include <charconv>
#include <cstring>
#include <unordered_map>

namespace Maho
{
using namespace GameplayScriptDetail;

FEntity FGameplayScripts::FImpl::FCall::Entity(const V& Id, bool Optional) const
{
    Require(Id.IsInt(), "expected an entity");
    const auto Key = static_cast<std::uint64_t>(Id.AsInt());
    if (!Key && Optional) { return {}; }
    auto E = FEntity::Unpack(Key);
    if (Indexed < Batches.size())
    {
        Observed.reserve(Rows);
        while (Indexed < Batches.size())
        {
            for (auto Item : Batches[Indexed++]) { Observed.insert(Item.Pack()); }
        }
    }
    Require(Observed.contains(Key) && Registry.IsAlive(E), "unobserved or stale entity");
    return E;
}

void FGameplayScripts::FImpl::FCall::CheckArguments(const FBoundOperation& Op, FEntity Target, const V& Params) const
{
    for (auto& Key : Op.Capability->EntityArguments) { (void)Entity(Get(Params,Key),true); }
    Require(Target.IsValid() || Op.Writes.empty(), "command requires a target");
    if (!Owner.Replication) { return; }
    for (auto& Write : Op.Writes)
    {
        Require(Owner.Replication->CanWrite(Target,*Write.Type,Write.Index),
            "native command cannot modify a replicated field");
    }
}

FScriptValue FGameplayScripts::FImpl::FCall::Inspect(const FScriptArray& Args)
{
    Require(Args.size() == 3, "invalid query parameters");
    auto& Op = Feature.Operation(Args[0].AsString(), true);
    const auto Target = Entity(Args[1],true);
    CheckArguments(Op,Target,Args[2]);
    auto Answer = Op.Capability->Invoke(Feature.Base,Target,Snapshot(Args[2]));
    Require(Answer.bOk, Answer.Error.Message);
    Require(Plain(Answer.Value),"query returned a non-value");
    return std::move(Answer.Value);
}

void FGameplayScripts::FImpl::FCall::Charge(std::size_t Count, std::size_t Width)
{
    if (Count > Owner.Options.MaxRowsPerCall - Rows ||
        (Width && Count > (Owner.Options.MaxFieldsPerCall - Cells) / Width))
    {
        ++Owner.Counters.BudgetFailures;
        throw std::runtime_error("gameplay data budget exceeded");
    }
    Rows += Count;
    Cells += Count * Width;
    Owner.Counters.Rows += Count;
}

FScriptValue FGameplayScripts::FImpl::FCall::ReadColumns(
    const Schema& Type, std::span<const FEntity> Entities)
{
    auto Fields = Type.Fields();
    FScriptMap Columns;
    Columns.reserve(Fields.size());
    for (auto& Field : Fields)
    {
        Columns.push_back({Field.Name,V::MakeArray()});
        Columns.back().Value.TryGetMutableArray()->reserve(Entities.size());
    }
    if (!Fields.empty())
    {
        for (auto E : Entities)
        {
            auto* Data = Registry.GetComponentConstRaw(E,Type.Descriptor().TypeId);
            Require(Data != nullptr,"missing query row");
            for (std::size_t I=0; I<Fields.size(); ++I)
            {
                auto X = Type.Read(Data,I);
                Require(!X.IsNull(),"unreadable gameplay field");
                // A resolved reference read from a replica is itself an
                // observation. Local Entity fields do not grant this access.
                auto* Model = Owner.Replication;
                if (Fields[I].Kind == EGameplayScalar::Entity && X.AsInt() && Model && Model->IsReplica(E))
                {
                    const auto Target = FEntity::Unpack(static_cast<std::uint64_t>(X.AsInt()));
                    const auto* Id = Registry.GetComponentConst<Gameplay::FReplicationComponent>(Target);
                    if (Id && Model->Resolve(Id->Object) == Target)
                    {
                        const bool Owned = Model->IsOwner(E);
                        using A = Gameplay::EReplicationAudience;
                        for (const auto& D : Model->Schema().Domains())
                        {
                            if (D.Component != &Type || (D.Audience == A::Owner && !Owned) ||
                                (D.Audience == A::NonOwnerRelevant && Owned)) continue;
                            const auto Indices = Model->Schema().Indices(D.Id);
                            if (std::ranges::find(Indices, I) != Indices.end())
                            {
                                Observed.insert(Target.Pack());
                                break;
                            }
                        }
                    }
                }
                Columns[I].Value.TryGetMutableArray()->push_back(std::move(X));
            }
        }
    }
    return V::MakeMap(std::move(Columns));
}

FScriptValue FGameplayScripts::FImpl::FCall::Lookup(const FScriptArray& Args)
{
    Require(Args.size() == 2,"invalid component lookup");
    const auto E = Entity(Args[0]);
    const auto& Type = Feature.Resolve(Args[1].AsString(),false);
    ++Owner.Counters.Queries;
    if (!Registry.HasComponentRaw(E,Type.Descriptor().TypeId)) { return {}; }
    Charge(1,Type.Fields().size());
    return ReadColumns(Type,{&E,1});
}

FScriptValue FGameplayScripts::FImpl::FCall::Query(const FScriptArray& Args)
{
    Require(Args.size() == 2 && Args[1].IsBool(),"invalid query");
    const auto& Names = List(Args[0]);
    Require(!Names.empty() && Names.size() <= KMaxArchetypeComponents, "invalid query width");
    std::vector<const Schema*> Selected;
    std::size_t Width = 0;
    std::vector<const void*> IDs;
    std::string Key(Phase);
    for (auto& N : Names)
    {
        const auto& S = Feature.Resolve(N.AsString(), false);
        auto ID = S.Descriptor().TypeId;
        Require(std::find(IDs.begin(), IDs.end(), ID) == IDs.end(), "duplicate query column");
        Selected.push_back(&S);
        Width += S.Fields().size();
        IDs.push_back(ID);
        Key.push_back('\0');
        Key.append(S.Name());
    }

    ++Owner.Counters.Queries;
    FEntityQueryDesc Desc{};
    Desc.WithAll = IDs;
    std::vector<FEntityChunkView> Chunks;
    bool Full = true;
    if (Args[1].AsBool())
    {
        Require(!Invocation,"command decisions cannot advance query cursors");
        const FCursor Now{Registry.GetComponentWriteVersion(), Registry.GetVisibilityVersion(),
                          Registry.GetLifecycleEventSequence()};
        Next[Key] = Now;
        auto Prior = Feature.Cursors.find(Key);
        if (Prior != Feature.Cursors.end() && Prior->second.Visibility == Now.Visibility &&
            Prior->second.Lifetime == Now.Lifetime)
        {
            Full = false;
            if (Prior->second.Write == Now.Write)
            {
                ++Owner.Counters.Skipped;
                return V::MakeArray();
            }
            // ChangedFilters is conjunctive. This query needs a union. Preserve the
            // registry's traversal order and include a chunk once across all columns.
            std::unordered_set<const FEntity*> Dirty;
            std::vector<FEntityChunkView> Matches;
            for (const auto* Type : IDs)
            {
                FChangeFilterDesc Filter{Type, Prior->second.Write, true};
                Desc.ChangedFilters = {&Filter,1};
                Matches.clear();
                Registry.QueryChunksConstRaw(Desc, Matches);
                if (IDs.size() == 1) { Chunks.swap(Matches); break; }
                for (auto& Chunk : Matches) { Dirty.insert(Chunk.Entities); }
            }
            Desc.ChangedFilters = {};
            if (!Dirty.empty())
            {
                Registry.QueryChunksConstRaw(Desc,Chunks);
                std::erase_if(Chunks,[&](auto& Chunk){ return !Dirty.contains(Chunk.Entities); });
            }
        }
    }
    if (Full) { Registry.QueryChunksConstRaw(Desc, Chunks); }

    FScriptArray Packets;
    Packets.reserve(Chunks.size());
    for (auto& Chunk : Chunks)
    {
        auto Entities = Chunk.GetEntities();
        if (Entities.empty()) { continue; }
        Charge(Entities.size(),Width);
        ++Owner.Counters.Chunks;
        FScriptArray Packet, Packed;
        Packed.reserve(Entities.size());
        for (auto E : Entities)
        {
            Packed.push_back(V::MakeInt(static_cast<std::int64_t>(E.Pack())));
        }
        Packet.push_back(V::MakeArray(std::move(Packed)));
        for (auto* T : Selected) { Packet.push_back(ReadColumns(*T,Entities)); }
        // A synchronous query borrows only until publication. Structural commands
        // run after these spans have been consumed. No ECS addresses enter Lua.
        Batches.push_back(Entities);
        Packet.push_back(V::MakeInt(Batches.size()));
        Packets.push_back(V::MakeArray(std::move(Packet)));
    }
    return V::MakeArray(std::move(Packets));
}

namespace
{
struct FRow
{
    const Schema* Type;
    FEntity Target;
    std::vector<std::byte> Data;
    FRow(const Schema& S, FEntity E) : Type(&S), Target(E), Data(S.Descriptor().Size) {}
};

std::size_t FieldIndex(const Schema& Type, std::string_view Name)
{
    auto Fields = Type.Fields();
    for (std::size_t I=0; I<Fields.size(); ++I)
    {
        if (Fields[I].Name == Name) { return I; }
    }
    throw std::runtime_error("unknown field " + std::string(Name));
}

struct FAction
{
    std::string_view Kind;
    std::string_view Submission;
    std::uint64_t Observer = 0;
    FEntity Target{};
    std::vector<FRow> Values;
    const FBoundOperation* Command = nullptr;
    const V* Params = nullptr;
    const Schema* Removal = nullptr;
};
}

void FGameplayScripts::FImpl::FCall::Publish(const V& Packet)
{
    Require(Packet.IsMap() && Plain(Packet), "invalid gameplay result");
    const auto& Actions = List(Get(Packet,"Actions"));
    Require(!Invocation || (Actions.empty() && !Packet.FindMapValue("Output")),
        "a command decision may only stage field edits");
    if (Actions.size() > Owner.Options.MaxActionsPerCall)
    {
        ++Owner.Counters.BudgetFailures;
        throw std::runtime_error("gameplay command budget exceeded");
    }
    auto Edit = [&](const Schema& Type, void* Data, std::size_t I, const V& Value)
    {
        auto& Field = Type.Fields()[I];
        if (Field.Kind == EGameplayScalar::Entity) { (void)Entity(Value,true); }
        if (!Type.Write(Data,I,Value))
        {
            throw std::runtime_error("invalid or read-only field " + std::string(Type.Name()) + "." + Field.Name);
        }
    };

    // Validate the whole patch set on copies, including native range checks. Do
    // not acquire a mutable ECS address (which would stamp a write) before success.
    struct FChange { const Schema* Type; FEntity Target; std::size_t Offset; };
    std::vector<FChange> Changes;
    std::vector<std::byte> Storage;
    std::unordered_map<const void*,std::size_t> Existing;
    std::size_t Assignments = 0;
    const auto& Patches = List(Get(Packet,"Patches"));
    for (auto& Batch : Patches)
    {
        auto& P = List(Batch);
        Require(P.size()==4,"invalid column patch");
        auto& Type = Feature.Resolve(P[0].AsString(),true);
        Require(!Owner.Replication || Type.Name() != "Replication","replication identity is read-only");
        auto Index = FieldIndex(Type,P[1].AsString());
        const auto Token = P[2].IsInt() ? P[2].AsInt() : 0;
        Require(Token>=0 && std::uint64_t(Token)<=Batches.size(), "invalid chunk");
        std::span<const FEntity> Dense;
        if (Token) { Dense = Batches[Token-1]; }
        const auto* Sparse = P[2].TryGetArray();
        auto& Values = List(P[3]);
        Require(Values.size()==(Sparse ? Sparse->size() : Dense.size()),"mismatched column length");
        Require(Values.size()<=Cells-Assignments,"too many field assignments");
        Assignments += Values.size();
        if (Changes.empty() && !Invocation)
        {
            Changes.reserve(std::min(Rows,Assignments*Patches.size()));
            Storage.reserve(std::min(Rows,Assignments*Patches.size())*Type.Descriptor().Size);
        }
        for (std::size_t I=0; I<Values.size(); ++I)
        {
            auto Target = Sparse ? Entity((*Sparse)[I]) : Dense[I];
            Require(!Owner.Replication || Owner.Replication->CanWrite(Target,Type,Index),
                "replicated field is server-authoritative");
            if (Invocation)
            {
                // The model commits this plan only after the complete handler
                // succeeds. Neither the ECS nor other gameplay outputs change here.
                auto& Field = Type.Fields()[Index];
                if (Field.Kind == EGameplayScalar::Entity) { (void)Entity(Values[I],true); }
                Require(Invocation->Set(Target,Type,Field.Name,Values[I]),"invalid network command edit");
                continue;
            }
            auto& Desc = Type.Descriptor();
            auto* Source = Registry.GetComponentConstRaw(Target,Desc.TypeId);
            Require(Source != nullptr,"missing component patch target");
            auto Offset = Storage.size();
            if (Patches.size() > 1 && Type.Fields().size() > 1)
            {
                Offset = Existing.try_emplace(Source,Offset).first->second;
            }
            if (Offset == Storage.size())
            {
                Changes.push_back({&Type,Target,Offset});
                Storage.resize(Offset+Desc.Size);
                std::memcpy(Storage.data()+Offset,Source,Desc.Size);
            }
            Edit(Type,Storage.data()+Offset,Index,Values[I]);
        }
    }
    if (Invocation) { return; }

    std::vector<FAction> Queue;
    Queue.reserve(Actions.size());
    std::set<FEntity> Dead;
    std::map<FEntity,std::vector<const void*>> Membership;
    auto PrepareRow = [&](FAction& Action, std::string_view Key, const V& Fields)
    {
        auto& S = Feature.Resolve(Key,true);
        const bool Identity = Owner.Replication && Key == "Replication";
        Require(!Identity || (Action.Kind == "spawn" &&
            Owner.Replication->Role() == Gameplay::EReplicationRole::Publisher),
            "only an authority spawn can create replication identity");
        auto& Row = Action.Values.emplace_back(S,Action.Target);
        Require(S.Initialize(Row.Data.data()),"component not constructible by scripts");
        Require(Fields.IsMap(),"expected component fields");
        for (auto& Pair : *Fields.TryGetMap())
        {
            const auto Index = FieldIndex(S,Pair.Key);
            if (Identity && Pair.Key == "Controller" && Pair.Value.IsInt())
            {
                Require(Pair.Value.AsInt() >= 0,"negative replication controller");
                Edit(S,Row.Data.data(),Index,GameplayFields::ToScalar(static_cast<std::uint64_t>(Pair.Value.AsInt())));
            }
            else { Edit(S,Row.Data.data(),Index,Pair.Value); }
        }
    };
    for (auto& Item : Actions)
    {
        auto& A = List(Item);
        Require(A.size()==4,"invalid gameplay action");
        auto& Action = Queue.emplace_back();
        auto Kind = Action.Kind = A[0].AsString();
        auto E = Action.Target = Entity(A[1],Kind=="spawn" || Kind=="command");
        Require(!Dead.contains(E),"action after destroy");
        if (Kind=="emit")
        {
            using Dir = Gameplay::EReplicationDirection;
            const auto Key = A[2].AsString();
            Require(Owner.Replication && Owner.Replication->Role()==Gameplay::EReplicationRole::Publisher &&
                Feature.Emissions.contains(Key),"undeclared network event");
            const auto& Contract = Owner.Replication->Schema();
            for (const auto& C : Contract.Commands())
            {
                if (C.Name != Key) continue;
                auto* Observer = A[3].FindMapValue("Observer");
                Require((Observer != nullptr)==(C.Direction==Dir::AuthorityToObserver),"wrong event audience");
                if (Observer)
                {
                    if (Observer->IsInt() && Observer->AsInt()>0)
                        Action.Observer = static_cast<std::uint64_t>(Observer->AsInt());
                    else
                    {
                        auto Text = Observer->AsString();
                        Require(Text.size()==16,"invalid event observer");
                        auto End = Text.data()+Text.size();
                        const auto Parsed = std::from_chars(Text.data(),End,Action.Observer,16);
                        Require(Parsed.ec==std::errc{} && Parsed.ptr==End && Action.Observer,"invalid event observer");
                    }
                }
                Action.Params = &Get(A[3],"Data");
                std::vector<std::byte> Bytes;
                Require(Contract.EncodeCommand(C.Id,*Action.Params,Bytes),"invalid event data");
                Action.Submission = Key;
                break;
            }
            Require(Action.Params,"unknown event");
            continue;
        }
        if (Kind=="submit")
        {
            auto Key = A[2].AsString();
            Require(Owner.Replication && Feature.Submissions.contains(Key) && Owner.Replication->IsOwner(E),
                "unauthorized network command");
            const auto& Contract = Owner.Replication->Schema();
            std::vector<std::byte> Bytes;
            for (const auto& C : Contract.Commands())
            {
                if (C.Name != Key) { continue; }
                Require(Contract.EncodeCommand(C.Id,A[3],Bytes),"invalid network command arguments");
                Action.Submission = Key;
                Action.Params = &A[3];
                break;
            }
            Require(Action.Params,"unknown network command");
            continue;
        }
        if (Kind=="command")
        {
            Action.Command = &Feature.Operation(A[2].AsString(),false);
            Action.Params = &A[3];
            CheckArguments(*Action.Command,E,*Action.Params);
            continue;
        }
        Require(Feature.Structural, "missing structural permission");
        if (Kind=="spawn")
        {
            Require(!E.IsValid() && A[3].IsMap(),"invalid spawn");
            auto& Components = *A[3].TryGetMap();
            Require(!Components.empty() && Components.size()<=KMaxArchetypeComponents,"invalid spawn width");
            for (auto& Entry : Components) { PrepareRow(Action,Entry.Key,Entry.Value); }
            std::sort(Action.Values.begin(),Action.Values.end(),[](auto& L,auto& R){ return L.Type->Name()<R.Type->Name(); });
            continue;
        }
        const bool Replica = Owner.Replication && Owner.Replication->IsReplica(E);
        if (Kind=="destroy")
        {
            Require(!Replica,"cannot destroy a replica");
            Dead.insert(E);
            continue;
        }
        auto& Type = Feature.Resolve(A[2].AsString(),true);
        Require(!Replica || !Owner.Projected(Type),"cannot change replica component membership");
        auto [It,Inserted] = Membership.try_emplace(E);
        auto& IDs = It->second;
        if (Inserted) { Require(Registry.GetEntityComponentTypes(E,IDs),"missing entity"); }
        auto Present = std::find(IDs.begin(),IDs.end(),Type.Descriptor().TypeId);
        if (Kind=="add")
        {
            Require(Present==IDs.end() && IDs.size()<KMaxArchetypeComponents,"invalid component addition");
            PrepareRow(Action,Type.Name(),A[3]);
            IDs.push_back(Type.Descriptor().TypeId);
        }
        else
        {
            Require(Kind=="remove" && Present!=IDs.end() && Type.IsDynamic(),"invalid component removal");
            Action.Removal = &Type;
            IDs.erase(Present);
        }
    }
    for (auto& R : Changes)
    {
        auto* Dest = Registry.GetComponentRaw(R.Target,R.Type->Descriptor().TypeId);
        Require(Dest != nullptr,"component lost before publication");
        std::memcpy(Dest,Storage.data()+R.Offset,R.Type->Descriptor().Size);
    }
    Owner.Counters.Published += Assignments;
    Batches.clear();
    // Ordered external effects cannot be rolled back. Stop at the first failure,
    // never advance the cursor, retry commands or expose a partial output packet.
    for (auto& A : Queue)
    {
        auto E = A.Target;
        if (A.Kind=="emit")
        {
            Require(Owner.Replication->Emit(E,A.Submission,*A.Params,A.Observer).Result == Gameplay::ECommandResult::Success,
                "network event not admitted");
            ++Owner.Counters.Commands;
        }
        else if (!A.Submission.empty())
        {
            Require(Owner.Replication->Submit(E,A.Submission,*A.Params) == Gameplay::ECommandResult::Success,
                "network command submission failed");
            ++Owner.Counters.Commands;
        }
        else if (A.Command)
        {
            Require(!E.IsValid() || Registry.IsAlive(E),"stale command target");
            CheckArguments(*A.Command,E,*A.Params);
            auto Receipt = A.Command->Capability->Invoke(Feature.Base,E,Snapshot(*A.Params));
            Require(Receipt.bOk,Receipt.Error.Message);
            ++Owner.Counters.Commands;
        }
        else if (A.Kind=="spawn")
        {
            std::vector<FComponentTypeDesc> Descs;
            std::vector<const void*> Data;
            for (auto& Row : A.Values) { Descs.push_back(Row.Type->Descriptor()); Data.push_back(Row.Data.data()); }
            Require(Registry.CreateEntityInPartitionRaw(KGlobalChunkGroup,Descs,Data).IsValid(),"entity creation failed");
        }
        else if (A.Kind=="destroy") { Require(Registry.DestroyEntity(E),"entity destruction failed"); }
        else if (A.Kind=="remove")
        {
            Require(Registry.RemoveComponentRaw(E,A.Removal->Descriptor().TypeId),"component removal failed");
        }
        else
        {
            auto& Row = A.Values.front();
            Require(!Registry.HasComponentRaw(E,Row.Type->Descriptor().TypeId),"earlier command already added component");
            Require(Registry.AddComponentRaw(E,Row.Type->Descriptor(),Row.Data.data()),"component addition failed");
        }
    }
    for (auto& [Key,Cursor] : Next) { Feature.Cursors[Key] = Cursor; }
    // The Lua provider may be a DLL. Own every nested array/map control block
    // in the consumer before returning the last service lease.
    if (auto* Output = Packet.FindMapValue("Output")) { Owner.Result = Snapshot(*Output); }
}
} // namespace Maho
