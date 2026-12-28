// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RDG/IRDG.h>

#include <utility>
#include <vector>

namespace Maho::Detail
{
// One atlas is written in execution order on one driver. Keep one accepted
// mapping plus plans for outstanding submissions. Cancellation and recording
// failure leave storage intact. Never sample across an unresolved writer.
template<class T>
class TAtlasHistory
{
    struct FPlan
    {
        FRDGSubmissionTicket Ticket;
        T Mapping;
    };
    std::vector<FPlan> Plans;
    FRDGSubmissionTicket Guard;

public:
    // False only for a second declaration before Execute or Abort. After
    // Execute, a pending graph allows another declaration with a full refill.
    bool Resolve(const T*& Prior)
    {
        Prior = nullptr;
        if (Guard && !Guard.IsScheduled() && Guard.GetStatus() == ERDGSubmitStatus::Pending)
            return false;
        Guard = {};
        for (auto I = Plans.size(); I-- > 0;)
        {
            const auto& Ticket = Plans[I].Ticket;
            const auto State = Ticket.GetStatus();
            if (State == ERDGSubmitStatus::Pending)
            {
                if (!Ticket.IsScheduled()) return false;
                continue;
            }
            if (State == ERDGSubmitStatus::Accepted)
            {
                if (I) Plans.erase(Plans.begin(), Plans.begin()+I);
                if (Plans.size() == 1) Prior = &Plans.front().Mapping;
                break;
            }
            if (State == ERDGSubmitStatus::Failed)
            {
                const auto Result = Ticket.GetSubmitResult().Status;
                if (Result != ERHISubmitStatus::NotSubmitted && Result != ERHISubmitStatus::Rejected)
                {
                    // A partial write may have destroyed the old mapping.
                    Plans.erase(Plans.begin(), Plans.begin()+I+1);
                    break;
                }
            }
            Plans.erase(Plans.begin()+I);
        }
        return true;
    }

    // A reader shares the latest accepted atlas; cancellation cannot lose it.
    bool StageReadOnly(const FRDGGraphView& Graph) noexcept
    {
        Guard = Graph.SubmissionTicket();
        return bool(Guard);
    }

    bool Stage(const FRDGGraphView& Graph, T&& Mapping)
    {
        auto Ticket = Graph.SubmissionTicket();
        if (!Ticket) return false;
        Plans.push_back({std::move(Ticket),std::move(Mapping)});
        return true;
    }

    // Discard data but keep the order fence of a draft that can still be
    // submitted later and overwrite the same physical atlas.
    void Reset() noexcept
    {
        if (!Plans.empty() && !Plans.back().Ticket.IsScheduled()
            && Plans.back().Ticket.GetStatus()==ERDGSubmitStatus::Pending)
            Guard = Plans.back().Ticket;
        else if (!Guard || Guard.IsScheduled() || Guard.GetStatus()!=ERDGSubmitStatus::Pending)
            Guard = {};
        Plans.clear();
    }

    bool Matches(const FRDGGraphView& Graph) const noexcept
    {
        return !Plans.empty() && Plans.back().Ticket == Graph.SubmissionTicket();
    }
};
} // namespace Maho::Detail
