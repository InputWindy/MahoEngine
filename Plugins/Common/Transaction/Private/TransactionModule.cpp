// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <Transaction/ITransaction.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <list>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

/// @brief The default history bound (`SetMaxHistory(0)` disables the bound entirely).
constexpr std::size_t KDefaultMaxHistory = 128;

/// @brief One generic command or one reflected before/after snapshot pair.
struct FStoredAction
{
    std::string                  Description;
    Maho::TUniqueFunction<void()> DoFn;   ///< generic commands only: executes / re-executes
    Maho::TUniqueFunction<void()> UndoFn; ///< generic commands only: reverts

    bool                   bReflected  = false;
    void*                  TargetObject = nullptr; ///< the live instance the snapshots belong to
    const void*            TypeId       = nullptr; ///< `TypeToken<T>()` of that instance
    std::vector<std::byte> BeforeBinary;           ///< `Archive` binary image before the edit
    std::vector<std::byte> AfterBinary;            ///< `Archive` binary image after the edit
};

/// @brief One committed (or currently open) transaction: an id, a label and its merged actions.
struct FTransactionEntry
{
    std::uint64_t             Id = 0;
    std::string               Label;
    std::vector<FStoredAction> Actions;
};

// Splice entries between stacks so that moving history needs no allocation and
// discarded captures can be destroyed after releasing the readers' mutex.
using FHistory = std::list<FTransactionEntry>;

// A mutation spans callbacks as well as changes to the stacks. Never wait for
// a caller from PollStop, or let a callback recursively edit its own entry.
struct FWriteScope
{
    explicit FWriteScope(std::atomic_flag& Flag) : Writer(Flag), Acquired(!Flag.test_and_set()) {}
    ~FWriteScope() { if (Acquired) Writer.clear(); }
    FWriteScope(const FWriteScope&) = delete;
    FWriteScope& operator=(const FWriteScope&) = delete;

    std::atomic_flag& Writer;
    const bool Acquired;
};

/// @brief Emits one string literal. Labels are UTF-8.
void AppendJsonString(std::string& Out, std::string_view Text)
{
    Out.push_back('"');
    for (const char Character : Text)
    {
        switch (Character)
        {
        case '"':  Out += "\\\""; break;
        case '\\': Out += "\\\\"; break;
        case '\n': Out += "\\n"; break;
        case '\r': Out += "\\r"; break;
        case '\t': Out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(Character) < 0x20u)
            {
                constexpr char KHex[] = "0123456789abcdef";
                const auto       Code = static_cast<unsigned char>(Character);
                Out += "\\u00";
                Out.push_back(KHex[(Code >> 4) & 0x0Fu]);
                Out.push_back(KHex[Code & 0x0Fu]);
            }
            else
            {
                Out.push_back(Character);
            }
            break;
        }
    }
    Out.push_back('"');
}

/// @brief Serializes one stack (`[{"id":..,"label":..,"actions":..}, ...]`) into `Out`.
void AppendSummaryStack(std::string& Out, const std::vector<Maho::FTransactionSummary>& Stack)
{
    Out += '[';
    for (std::size_t Index = 0; Index < Stack.size(); ++Index)
    {
        if (Index != 0)
        {
            Out += ", ";
        }
        Out += "{\"id\": ";
        Out += std::to_string(Stack[Index].Id);
        Out += ", \"label\": ";
        AppendJsonString(Out, Stack[Index].Label);
        Out += ", \"actions\": ";
        Out += std::to_string(Stack[Index].ActionCount);
        Out += '}';
    }
    Out += ']';
}

class FTransactionModule final : public Maho::IModule, public Maho::ITransactionService
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        Services = &Context.Services;
        if (!Services->Acquire<Maho::ILog>())
            return false;
        return Services->Register<Maho::ITransactionService>(this);
    }

    void RequestStop(Maho::FModuleContext&) noexcept override
    {
        Stopping.store(true);
    }

    Maho::EModuleStopStatus PollStop(Maho::FModuleContext&) noexcept override
    {
        try
        {
            FWriteScope Write(Writer);
            if (!Write.Acquired)
                return Maho::EModuleStopStatus::Pending;

            FHistory Retired;
            FTransactionEntry Abandoned;
            std::unique_lock Lock(Mutex, std::try_to_lock);
            if (!Lock)
                return Maho::EModuleStopStatus::Pending;
            Retired.splice(Retired.end(), UndoStack);
            Retired.splice(Retired.end(), RedoStack);
            Abandoned = std::move(Open);
            Levels.clear();
            // Local destruction releases the lock first, then all captures.
            return Maho::EModuleStopStatus::Ready;
        }
        catch (...)
        {
            return Maho::EModuleStopStatus::Failed;
        }
    }

    void Shutdown(Maho::FModuleContext&) noexcept override
    {
        // Core revokes registrations. PollStop already released the history.
    }

    bool BeginTransaction(std::string_view Label) override
    {
        FWriteScope Write(Writer);
        if (!Write.Acquired || Stopping || Levels.size() == std::numeric_limits<std::uint32_t>::max())
            return false;
        std::lock_guard Lock(Mutex);
        if (Levels.empty())
        {
            if (NextTransactionId == 0)
                return false;
            Open = {};
            Open.Label = Label.empty() ? "Transaction" : Label;
            Open.Id = NextTransactionId++;
        }
        Levels.push_back(Open.Actions.size());
        return true;
    }

    bool CommitTransaction() override
    {
        FWriteScope Write(Writer);
        if (!Write.Acquired || Stopping || Levels.empty())
            return false;

        FHistory Retired;
        std::lock_guard Lock(Mutex);
        if (Levels.size() > 1)
        {
            Levels.pop_back();
            return true; // Nested commits merge into the outer level.
        }
        if (Open.Actions.empty())
        {
            Levels.pop_back();
            Open = {};
            return false;
        }
        // Do the allocation first. If it throws the caller can still cancel.
        UndoStack.push_back(std::move(Open));
        Open = {};
        Levels.pop_back();
        Retired.splice(Retired.end(), RedoStack);
        TrimHistoryLocked(Retired);
        return true;
    }

    bool CancelTransaction() noexcept override
    {
        FWriteScope Write(Writer);
        if (!Write.Acquired || Stopping || Levels.empty())
            return false;
        try
        {
            const std::size_t LevelStart = Levels.back();
            {
                std::lock_guard Lock(Mutex);
                Levels.pop_back();
            }
            // The writer owns Open.Actions. Concurrent snapshots only read Levels.
            auto Actions = std::span(Open.Actions).subspan(LevelStart);
            auto Archive = BorrowForReplay(Actions);
            bool Success = true;
            for (auto It = Actions.rbegin(); It != Actions.rend(); ++It)
                if (!ApplyAction(*It, false, Archive))
                    Success = false;
            Open.Actions.resize(LevelStart);
            if (Levels.empty())
                Open = {};
            return Success;
        }
        catch (...)
        {
            return false;
        }
    }

    bool RecordAction(Maho::FTransactionAction Action, bool ExecuteNow) override
    {
        FWriteScope Write(Writer);
        if (!Write.Acquired || Stopping || !Action.DoFn || !Action.UndoFn)
            return false;

        FStoredAction Stored;
        Stored.Description = std::move(Action.Description);
        Stored.DoFn = std::move(Action.DoFn);
        Stored.UndoFn = std::move(Action.UndoFn);
        return AddRecordedAction(std::move(Stored), ExecuteNow);
    }

    bool CaptureReflectedBeforeRaw(const void* Object, const void* TypeId,
        std::vector<std::byte>& OutBefore) const override
    {
        OutBefore.clear();
        if (Stopping || !Object || !TypeId)
            return false;
        auto Archive = Services->Acquire<Maho::IArchiveService>();
        return Archive && Archive->SerializeRaw(Object, TypeId,
            Maho::EArchiveFormatType::Binary, OutBefore).bSucceeded;
    }

    bool RecordReflectedChangeRaw(void* TargetObject, const void* TypeId,
        std::span<const std::byte> BeforeBinary, std::span<const std::byte> AfterBinary,
        std::string_view FieldHint) override
    {
        FWriteScope Write(Writer);
        if (!Write.Acquired || Stopping || !TargetObject || !TypeId ||
            BeforeBinary.empty() || AfterBinary.empty() ||
            std::equal(BeforeBinary.begin(), BeforeBinary.end(), AfterBinary.begin(), AfterBinary.end()))
            return false;

        auto Archive = Services->Acquire<Maho::IArchiveService>();
        auto Reflect = Services->Acquire<Maho::IReflectRegistry>();
        if (!Archive || !Reflect)
            return false;
        try
        {
            if (!Reflect->HasType(TypeId))
                return false;
        }
        catch (...) { return false; } // Resolve optional provider errors while still borrowed.

        FStoredAction Stored;
        Stored.bReflected   = true;
        Stored.TargetObject = TargetObject;
        Stored.TypeId       = TypeId;
        Stored.BeforeBinary.assign(BeforeBinary.begin(), BeforeBinary.end());
        Stored.AfterBinary.assign(AfterBinary.begin(), AfterBinary.end());
        Stored.Description = FieldHint.empty() ? "Reflected change" : FieldHint;
        return AddRecordedAction(std::move(Stored), false);
    }

    bool Undo() override { return Replay(false); }
    bool Redo() override { return Replay(true); }

    [[nodiscard]] bool IsInTransaction() const override
    {
        std::lock_guard Lock(Mutex);
        return !Levels.empty();
    }

    [[nodiscard]] std::uint32_t GetNestingDepth() const override
    {
        std::lock_guard Lock(Mutex);
        return static_cast<std::uint32_t>(Levels.size());
    }

    [[nodiscard]] bool CanUndo() const override
    {
        std::lock_guard Lock(Mutex);
        return !UndoStack.empty();
    }

    [[nodiscard]] bool CanRedo() const override
    {
        std::lock_guard Lock(Mutex);
        return !RedoStack.empty();
    }

    [[nodiscard]] std::size_t GetUndoCount() const override
    {
        std::lock_guard Lock(Mutex);
        return UndoStack.size();
    }

    [[nodiscard]] std::size_t GetRedoCount() const override
    {
        std::lock_guard Lock(Mutex);
        return RedoStack.size();
    }

    void SetMaxHistory(std::size_t MaxDepth) override
    {
        FWriteScope Write(Writer);
        if (!Write.Acquired || Stopping)
            return;
        FHistory Retired;
        std::lock_guard Lock(Mutex);
        MaxHistory = MaxDepth;
        TrimHistoryLocked(Retired);
    }

    [[nodiscard]] std::size_t GetMaxHistory() const override
    {
        std::lock_guard Lock(Mutex);
        return MaxHistory;
    }

    void ClearHistory() override
    {
        FWriteScope Write(Writer);
        if (!Write.Acquired || Stopping)
            return;
        FHistory Retired;
        std::lock_guard Lock(Mutex);
        Retired.splice(Retired.end(), UndoStack);
        Retired.splice(Retired.end(), RedoStack);
    }

    [[nodiscard]] std::vector<Maho::FTransactionSummary> ListUndoStack() const override
    {
        std::lock_guard Lock(Mutex);
        return SummarizeLocked(UndoStack);
    }

    [[nodiscard]] std::vector<Maho::FTransactionSummary> ListRedoStack() const override
    {
        std::lock_guard Lock(Mutex);
        return SummarizeLocked(RedoStack);
    }

    [[nodiscard]] std::string ExportHistoryJson() const override
    {
        std::vector<Maho::FTransactionSummary> UndoList;
        std::vector<Maho::FTransactionSummary> RedoList;
        std::size_t                            MaxDepth = 0;
        std::uint32_t                          Depth    = 0;
        bool                                   bInTransaction = false;
        std::uint64_t                          NextId   = 0;
        {
            std::lock_guard Lock(Mutex);
            UndoList      = SummarizeLocked(UndoStack);
            RedoList      = SummarizeLocked(RedoStack);
            MaxDepth      = MaxHistory;
            Depth         = static_cast<std::uint32_t>(Levels.size());
            bInTransaction = !Levels.empty();
            NextId        = NextTransactionId;
        }

        std::string Json;
        Json.reserve(256 + ((UndoList.size() + RedoList.size()) * 64));
        Json += "{\n";
        Json += "  \"maxHistory\": ";
        Json += std::to_string(MaxDepth);
        Json += ",\n  \"nestingDepth\": ";
        Json += std::to_string(Depth);
        Json += ",\n  \"inTransaction\": ";
        Json += bInTransaction ? "true" : "false";
        Json += ",\n  \"nextTransactionId\": ";
        Json += std::to_string(NextId);
        Json += ",\n  \"undoCount\": ";
        Json += std::to_string(UndoList.size());
        Json += ",\n  \"redoCount\": ";
        Json += std::to_string(RedoList.size());
        Json += ",\n  \"undoStack\": ";
        AppendSummaryStack(Json, UndoList);
        Json += ",\n  \"redoStack\": ";
        AppendSummaryStack(Json, RedoList);
        Json += "\n}\n";
        return Json;
    }

private:
    void Warn(std::string_view Message) const noexcept
    {
#if MAHO_WITH_LOGGING
        try
        {
            if (auto Log = Services->Acquire<Maho::ILog>())
                Log->LogRaw(Maho::ELogLevel::Warn, "Transaction", Message);
        }
        catch (...) {}
#else
        (void)Message;
#endif
    }

    // One lease covers the entire replay, including any compensating actions.
    // Generic-only transactions never touch the optional services.
    Maho::TServiceLease<Maho::IArchiveService> BorrowForReplay(
        std::span<const FStoredAction> Actions) const noexcept
    {
        try
        {
            if (std::any_of(Actions.begin(), Actions.end(), &IsReflected))
                return Services->Acquire<Maho::IArchiveService>();
        }
        catch (...) {}
        return {};
    }

    static bool IsReflected(const FStoredAction& Action) noexcept { return Action.bReflected; }

    bool ApplyAction(FStoredAction& Action, bool RedoAction,
        const Maho::TServiceLease<Maho::IArchiveService>& Archive) noexcept
    {
        try
        {
            if (!Action.bReflected)
            {
                (RedoAction ? Action.DoFn : Action.UndoFn)();
                return true;
            }
            if (!Archive)
                return false;
            const auto& Bytes = RedoAction ? Action.AfterBinary : Action.BeforeBinary;
            const auto Result = Archive->DeserializeRaw(Action.TargetObject, Action.TypeId,
                Maho::EArchiveFormatType::Binary, Bytes);
            if (!Result.bSucceeded)
                Warn(Result.ErrorMessage);
            return Result.bSucceeded;
        }
        catch (...)
        {
            Warn("Transaction action threw");
            return false;
        }
    }

    bool Replay(bool IsRedo)
    {
        FWriteScope Write(Writer);
        if (!Write.Acquired || Stopping || !Levels.empty())
            return false;
        auto& Source = IsRedo ? RedoStack : UndoStack;
        auto& Destination = IsRedo ? UndoStack : RedoStack;
        if (Source.empty())
            return false;

        // Readers inspect only entry summaries. Keep the entry on its original
        // stack until the last callback succeeds, without holding their lock.
        FHistory Retired;
        auto& Actions = Source.back().Actions;
        auto Archive = BorrowForReplay(Actions);
        if (!Archive && std::any_of(Actions.begin(), Actions.end(), &IsReflected))
            return false;

        const auto At = [&](std::size_t Index) -> FStoredAction& {
            return Actions[IsRedo ? Index : Actions.size() - Index - 1];
        };
        for (std::size_t I = 0; I < Actions.size(); ++I)
        {
            if (!ApplyAction(At(I), IsRedo, Archive))
            {
                // Undo only completed actions, newest first. The failing action
                // may have touched caller-owned state, so still report failure.
                while (I > 0)
                    if (!ApplyAction(At(--I), !IsRedo, Archive))
                        Warn("An earlier action could not be restored");
                return false;
            }
        }

        std::lock_guard Lock(Mutex);
        Destination.splice(Destination.end(), Source, std::prev(Source.end()));
        TrimHistoryLocked(Retired);
        return true;
    }

    // Allocate the storage before invoking caller code. A failed action never
    // clears redo history or commits a half-initialized edit.
    bool AddRecordedAction(FStoredAction&& Action, bool ExecuteNow)
    {
        if (!Levels.empty())
        {
            Open.Actions.push_back(std::move(Action));
            if (ExecuteNow && !ApplyAction(Open.Actions.back(), true, {}))
            {
                Open.Actions.pop_back();
                return false;
            }
            return true;
        }
        if (NextTransactionId == 0)
            return false;

        // No open transaction: commit a single implicit action.
        FHistory Pending;
        auto& Entry = Pending.emplace_back();
        Entry.Label = Action.Description.empty() ? "Transaction" : Action.Description;
        Entry.Actions.push_back(std::move(Action));
        if (ExecuteNow && !ApplyAction(Entry.Actions.back(), true, {}))
            return false;

        std::lock_guard Lock(Mutex);
        Entry.Id = NextTransactionId++;
        UndoStack.splice(UndoStack.end(), Pending);
        Pending.splice(Pending.end(), RedoStack);
        TrimHistoryLocked(Pending);
        return true;
    }

    /// @brief Copies a stack into its public summaries (oldest first -- the `Undo` walk order).
    [[nodiscard]] static std::vector<Maho::FTransactionSummary> SummarizeLocked(
        const FHistory& Stack)
    {
        std::vector<Maho::FTransactionSummary> Summaries;
        Summaries.reserve(Stack.size());
        for (const FTransactionEntry& Entry : Stack)
        {
            Maho::FTransactionSummary Summary;
            Summary.Id          = Entry.Id;
            Summary.Label       = Entry.Label;
            Summary.ActionCount = Entry.Actions.size();
            Summaries.push_back(std::move(Summary));
        }
        return Summaries;
    }

    void TrimHistoryLocked(FHistory& Retired)
    {
        while (MaxHistory != 0 && UndoStack.size() > MaxHistory)
            Retired.splice(Retired.end(), UndoStack, UndoStack.begin());
    }

    Maho::FServiceRegistry* Services = nullptr;
    std::atomic<bool> Stopping{false};
    std::atomic_flag Writer{};
    mutable std::mutex Mutex;

    std::uint64_t            NextTransactionId = 1;
    std::size_t              MaxHistory = KDefaultMaxHistory;
    std::vector<std::size_t> Levels; // Action start index for each nesting level.
    FTransactionEntry        Open;
    FHistory                 UndoStack;
    FHistory                 RedoStack;
};

const char* const KTransactionDependencies[] = { "Log", nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FTransactionModule, "Transaction", KTransactionDependencies)
