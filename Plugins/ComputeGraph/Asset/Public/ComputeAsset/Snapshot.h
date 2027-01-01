// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/IAsset.h>
#include <ComputeGraph/Graph.h>

#include <chrono>
#include <memory>
#include <string_view>
#include <thread>
#include <utility>

namespace Maho::ComputeAsset
{
struct FDemand
{
    FAssetGuid Guid{};
    Compute::FRevision Version{};
    Compute::FSampleTime Time{};
};

enum class EStatus { Pending, Published, Superseded, Cancelled, Failed, Rejected, TimedOut };

// Single driver. The host pumps IAssetService once per frame, then polls
// individual requests. No callback on AssetIO holds a world or a slot alive.
// Decode must return independently owned data and its actual content version
// and simulation step. Return an empty sample to reject a malformed asset.
template<class T>
class TSnapshot final
{
    struct FRead;
public:
    using FSample = Compute::TSample<T>;
    using FDecode = TUniqueFunction<FSample(const IAssetObject&)>;

    class FTicket
    {
        friend class TSnapshot;
        std::weak_ptr<FRead> Read;
    };

    explicit TSnapshot(TServiceLease<IAssetService> Service = GetAssetService())
        : Assets(std::move(Service)) {}
    TSnapshot(const TSnapshot&) = delete;
    TSnapshot& operator=(const TSnapshot&) = delete;
    ~TSnapshot() { Retire(Active, EStatus::Cancelled); }

    // Use registered GUIDs during play. A loose file path lets standalone
    // tools register a single asset through Asset's on-demand header lookup.
    [[nodiscard]] FTicket Begin(FDemand Wanted, FDecode Decode, std::string_view Path = {})
    {
        auto Next = std::make_shared<FRead>();
        Next->Wanted = Wanted;
        Next->Decode = std::move(Decode);
        if (Assets && Wanted.Guid.IsValid() && Next->Decode)
        {
            FAssetLoadOptions Options;
            Options.bLoadDependencies = false;
            Next->Handle = Path.empty() ? Assets->LoadAsync(Wanted.Guid, Options)
                                        : Assets->LoadAsyncByPath(Path, Options);
        }
        if (!Next->Handle.IsValid())
        {
            Next->Status = EStatus::Failed;
            Next->Decode.Reset();
        }
        FTicket Ticket;
        Ticket.Read = Next;
        // Acquire first so replacing a request for the same GUID can share
        // the pending load. Even identical handles get distinct tickets.
        Retire(std::exchange(Active, std::move(Next)), EStatus::Superseded);
        return Ticket;
    }

    [[nodiscard]] bool Cancel(const FTicket& Ticket)
    {
        const auto Read = Ticket.Read.lock();
        if (!Read || Read != Active || Read->Status != EStatus::Pending) return false;
        Retire(Read, EStatus::Cancelled);
        return true;
    }

    [[nodiscard]] EStatus Poll(const FTicket& Ticket)
    {
        const auto Read = Ticket.Read.lock();
        if (!Read || Read != Active) return EStatus::Superseded;
        if (Read->Status != EStatus::Pending || !Read->Decode) return Read->Status;
        const auto State = Assets->GetLoadState(Read->Handle);
        if (State == EAssetLoadState::Queued || State == EAssetLoadState::Loading) return EStatus::Pending;
        if (State != EAssetLoadState::Ready)
            return Retire(Read, State == EAssetLoadState::Cancelled ? EStatus::Cancelled : EStatus::Failed);

        const auto Object = Assets->GetAsset(Read->Handle);
        if (!Object || Object->GetGuid() != Read->Wanted.Guid)
            return Retire(Read, EStatus::Rejected);
        auto Decode = std::move(Read->Decode);
        FSample Next;
        try { Next = Decode(*Object); }
        catch (...) { Next = {}; }
        // A domain callback may have initiated another request or cancelled this one.
        if (Read != Active) return EStatus::Superseded;
        if (Read->Status != EStatus::Pending) return Read->Status;
        if (!Accepts(Next, Read->Wanted)) return Retire(Read, EStatus::Rejected);
        if (Retire(Read, EStatus::Published) == EStatus::Published)
        {
            Published = std::move(Next);
            Guid = Read->Wanted.Guid;
        }
        return Read->Status;
    }

    // Standalone CLI/test drivers only. Avoid a global IO flush. A normal
    // frame owner uses Poll and continues unrelated work on Pending.
    [[nodiscard]] EStatus PumpUntil(const FTicket& Ticket, std::chrono::milliseconds Budget)
    {
        const auto End = std::chrono::steady_clock::now() + Budget;
        for (;;)
        {
            const auto Status = Poll(Ticket);
            if (Status != EStatus::Pending) return Status;
            if (std::chrono::steady_clock::now() >= End) return Retire(Active, EStatus::TimedOut);
            if (!Assets->PumpCompleted(1)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    [[nodiscard]] FSample Find(FDemand Wanted) const
    {
        return Wanted.Guid == Guid && Accepts(Published, Wanted) ? Published : FSample{};
    }

    [[nodiscard]] bool Bind(Compute::FRun& Run, Compute::TResourceRef<T> Port, FDemand Wanted,
                            Compute::FViewKey View = 0) const
    {
        const auto Sample = Find(Wanted);
        return Sample.Value && Run.BindSample(Port, Sample, Wanted.Time, View);
    }

private:
    struct FRead
    {
        FDemand Wanted{};
        FAssetHandle Handle{};
        FDecode Decode;
        EStatus Status = EStatus::Pending;
    };

    static bool Accepts(const FSample& Sample, FDemand Wanted)
    {
        return Sample.Value && Sample.Version == Wanted.Version && Wanted.Time.Accepts(Sample.Step);
    }

    EStatus Retire(std::shared_ptr<FRead> Read, EStatus Status)
    {
        if (!Read || Read->Status != EStatus::Pending) return Status;
        Read->Status = Status;
        const auto Handle = std::exchange(Read->Handle, {});
        if (Handle.IsValid())
        {
            if (Status == EStatus::Cancelled || Status == EStatus::TimedOut || Status == EStatus::Superseded)
                (void)Assets->CancelLoad(Handle); // Asset protects other owners of the same load.
            if (!Assets->Release(Handle)) Read->Status = EStatus::Failed;
        }
        Read->Decode.Reset();
        return Read->Status;
    }

    TServiceLease<IAssetService> Assets;
    std::shared_ptr<FRead> Active;
    FSample Published;
    FAssetGuid Guid{};
};
}
