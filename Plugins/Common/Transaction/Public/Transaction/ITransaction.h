// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <Archive/IArchive.h>
#include <Reflect/IReflect.h>

#include <Core/Module/ServiceRegistry.h>
#include <Runtime/Async/TypeToken.h>
#include <Runtime/Async/UniqueFunction.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief One reversible command: what redo runs and what undo runs.
///
/// The callbacks are `TUniqueFunction`, i.e. move-only and heap-free for a small capture -- which is what
/// lets a caller capture a value by copy without paying an allocation per edit. `Description` is the
/// audit label that shows up in `FTransactionSummary` and in `ExportHistoryJson()`.
struct FTransactionAction
{
    std::string             Description;    ///< audit label (`"Move X"`, `"Paint terrain"`, ...)
    TUniqueFunction<void()> DoFn;           ///< executes / re-executes the action
    TUniqueFunction<void()> UndoFn;         ///< reverts the action
};

/// @brief One entry of the undo (`CanUndo`) or redo (`CanRedo`) stack.
struct FTransactionSummary
{
    std::uint64_t Id          = 0; ///< monotonic id within this service instance
    std::string   Label;           ///< the label passed to `BeginTransaction`
    std::size_t   ActionCount = 0; ///< how many actions the transaction merged
};

// One synchronous writer drives all edits, including a complete nested scope.
// Summaries and counters may be read on other threads and from action callbacks.
// Reentrant writes are rejected. The caller synchronizes access to edited objects.
// Standard library exceptions may propagate while the service lease is held.
// Action exceptions are caught and reported as failure. Actions must leave the
// target unchanged on failure. Capture moves and destructors must not throw or block.
//
// The caller keeps targets, type registrations, callback code and captured data
// alive until their entries are gone. Before unloading a contributing module,
// finish or cancel all its scopes, then ClearHistory on the writer thread after
// any in-flight replay. Never capture a lease that could prevent that cleanup.
// On stop new writes are refused, in-flight work finishes, then all open and
// committed history is discarded without replay. Existing leases can still read.
// Remaining captures are destroyed on the host's stop thread. Release any
// thread-affine captures on their required thread before shutdown begins.
class ITransactionService
{
protected:
    virtual ~ITransactionService() = default;

    // Use the implementing module's registry for typed calls, including in a private host.
    virtual bool CaptureReflectedBeforeRaw(const void* Object, const void* TypeId,
        std::vector<std::byte>& OutBefore) const = 0;

public:
    /// @brief Opens one nesting level. The OUTERMOST call starts a fresh transaction with `Label`.
    virtual bool BeginTransaction(std::string_view Label) = 0;

    /// @brief Records one generic command.
    ///
    /// `bExecuteNow == false` (the default) means "the caller already applied it" -- the normal editor
    /// widget flow. `bExecuteNow == true` runs `DoFn` immediately before storing the action.
    /// With no active transaction the action is committed as a ONE-action transaction, so a simple
    /// caller never has to open a scope for a single edit.
    /// Both callbacks are required. Failed execution records nothing.
    virtual bool RecordAction(FTransactionAction Action, bool bExecuteNow = false) = 0;

    /// @brief Records an already-captured before / after snapshot pair of a REFLECTED type.
    ///
    /// Undo deserializes `BeforeBinary` into `TargetObject`, redo deserializes `AfterBinary`; both go
    /// through `Archive`'s binary backend, so a struct with `std::string` / `std::vector` members is
    /// restored correctly instead of being byte-copied.
    /// @param TargetObject  The live instance the snapshots were taken from (must outlive the history).
    /// @param TypeId        `TypeToken<T>()` of that instance.
    /// @param FieldHint     Optional audit label, ignored during restore.
    /// Supply valid snapshots of the same type. Archive decodes in place, so a
    /// malformed image can leave a partially modified target on replay failure.
    /// @return `false` when the byte ranges are equal (no change -> nothing recorded), when the service
    ///         is shut down, or when `Archive` / `Reflect` is not installed.
    virtual bool RecordReflectedChangeRaw(void* TargetObject, const void* TypeId,
        std::span<const std::byte> BeforeBinary, std::span<const std::byte> AfterBinary,
        std::string_view FieldHint = {}) = 0;

    /// @brief Closes one nesting level.
    /// @return `true` when the outermost level pushed a non-empty transaction onto the undo stack (or an
    ///         inner level closed); `false` for a level with no action or with no open transaction.
    virtual bool CommitTransaction() = 0;

    /// @brief Closes the CURRENT level and rolls its actions back in REVERSE order.
    /// @return False for no open level or failed rollback. A cancelled level is discarded.
    virtual bool CancelTransaction() noexcept = 0;

    /// @brief Whether at least one nesting level is open.
    [[nodiscard]] virtual bool IsInTransaction() const = 0;

    /// @brief How many nesting levels are open (`0` == not in a transaction).
    [[nodiscard]] virtual std::uint32_t GetNestingDepth() const = 0;

    // Only closed transactions may be replayed. Failure leaves the entry on its
    // source stack. Recovery of earlier actions is best effort, not atomic.
    /// @brief Reverts the newest committed transaction (running its undo functions in reverse order).
    /// @return `false` when the undo stack is empty or `Archive` cannot restore a reflected diff.
    virtual bool Undo() = 0;

    /// @brief Re-applies the newest undone transaction (running its redo functions in order).
    virtual bool Redo() = 0;

    [[nodiscard]] virtual bool CanUndo() const = 0;
    [[nodiscard]] virtual bool CanRedo() const = 0;
    [[nodiscard]] virtual std::size_t GetUndoCount() const = 0;
    [[nodiscard]] virtual std::size_t GetRedoCount() const = 0;

    /// @brief Bounds the undo stack to the newest `MaxDepth` transactions (`0` == unlimited).
    virtual void SetMaxHistory(std::size_t MaxDepth) = 0;

    /// @brief The current bound (`0` == unlimited).
    [[nodiscard]] virtual std::size_t GetMaxHistory() const = 0;

    /// @brief Drops every committed transaction from both stacks (the open transaction is untouched).
    virtual void ClearHistory() = 0;

    /// @brief A snapshot of the undo stack, OLDEST first (the order `Undo` walks backwards).
    [[nodiscard]] virtual std::vector<FTransactionSummary> ListUndoStack() const = 0;

    /// @brief A snapshot of the redo stack. Redo takes the last entry.
    [[nodiscard]] virtual std::vector<FTransactionSummary> ListRedoStack() const = 0;

    /// @brief Exports ids, labels, counts and depth as JSON. Supply UTF-8 labels.
    [[nodiscard]] virtual std::string ExportHistoryJson() const = 0;

    /// @brief Serializes `Object` (through `Archive`'s binary backend) into `OutBefore`.
    /// @return `false` when `Archive` is not installed or the type is not reflected.
    template <typename T>
    bool CaptureReflectedBefore(const T& Object, std::vector<std::byte>& OutBefore) const
    {
        return CaptureReflectedBeforeRaw(std::addressof(Object), TypeToken<T>(), OutBefore);
    }

    /// @brief Serializes `Object` NOW and records the `(BeforeBinary -> After)` diff as one action.
    /// @return Whatever `RecordReflectedChangeRaw` answered (`false` when nothing changed).
    template <typename T>
    bool RecordReflectedChange(T& Object, std::span<const std::byte> BeforeBinary,
        std::string_view FieldHint = {})
    {
        std::vector<std::byte> After;
        if (!CaptureReflectedBefore(Object, After))
            return false;
        return RecordReflectedChangeRaw(std::addressof(Object), TypeToken<T>(), BeforeBinary, After, FieldHint);
    }
};

/// @brief RAII transaction scope: leaving the scope WITHOUT an explicit `Commit()` rolls it back.
///
/// ```cpp
/// {
///     Maho::FScopedTransaction Scope(Transaction, "Paint terrain");
///     Terrain.Paint(...);
///     Transaction->RecordAction(...);
///     Scope.Commit();          // omit this and the scope cancels instead
/// }
/// ```
class FScopedTransaction
{
public:
    // In either overload keep the caller's lease alive until the scope ends.
    explicit FScopedTransaction(const TServiceLease<ITransactionService>& Lease, std::string_view Label)
        : FScopedTransaction(Lease ? &*Lease : nullptr, Label)
    {
    }
    FScopedTransaction(const TServiceLease<ITransactionService>&&, std::string_view) = delete;

    /// @brief Opens one level on `InService` (`nullptr` makes the guard inert, which keeps an optional
    ///        service usable without branching at every call site).
    explicit FScopedTransaction(ITransactionService* InService, std::string_view Label)
        : Service(InService)
        , bActive((InService != nullptr) && InService->BeginTransaction(Label))
    {
    }

    ~FScopedTransaction()
    {
        if (bActive && Service != nullptr)
        {
            Service->CancelTransaction();
        }
    }

    FScopedTransaction(const FScopedTransaction&)            = delete;
    FScopedTransaction& operator=(const FScopedTransaction&) = delete;

    /// @brief Commits this level and disarms the guard.
    /// @return Whatever `CommitTransaction()` answered.
    bool Commit()
    {
        if (!bActive || Service == nullptr)
        {
            return false;
        }
        const bool Committed = Service->CommitTransaction();
        bActive = false;
        return Committed;
    }

    /// @brief Cancels this level explicitly, then disarms the guard (the destructor is a no-op then).
    void Cancel() noexcept
    {
        if (bActive && Service != nullptr)
        {
            bActive = false;
            Service->CancelTransaction();
        }
    }

    /// @brief Whether this scope still owns an open, uncommitted level.
    [[nodiscard]] bool IsActive() const noexcept
    {
        return bActive;
    }

private:
    ITransactionService* Service = nullptr; ///< the service the scope was opened on (never owned)
    bool                 bActive = false;   ///< `true` until `Commit()` / `Cancel()` / destruction
};

[[nodiscard]] inline TServiceLease<ITransactionService> GetTransactionService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<ITransactionService>();
}

} // namespace Maho
