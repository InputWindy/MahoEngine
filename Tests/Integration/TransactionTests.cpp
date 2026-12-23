#include "HistoryCleanup.h"
#include <MahoPlugins.h>
#include <Transaction/ITransaction.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <stdexcept>

namespace TransactionTests
{
using namespace Maho;
using EStatus = EModuleOperationStatus;
#define EXPECT(Expr) do { if (!(Expr)) throw std::runtime_error(#Expr); } while (false)

void CheckEdits(const TServiceLease<ITransactionService>& History)
{
    EXPECT(!History->Undo() && !History->Redo() && !History->CancelTransaction());
    EXPECT(!History->RecordAction({"invalid", {}, [] {}}));
    EXPECT(!History->RecordAction({"invalid", [] {}, {}}));
    EXPECT(History->GetMaxHistory() == 128);
    int Value = 1;
    const Test::FHistoryCleanup Cleanup{*History};
    {
        FScopedTransaction Outer(History, "Paint\n\"青\"");
        EXPECT(Outer.IsActive() && History->IsInTransaction());
        EXPECT(History->RecordAction({"add", [&Value, N = std::make_unique<int>(2)] { Value += *N; },
            [&] { Value -= 2; }}, true));
        {
            FScopedTransaction Dropped(History, "cancel");
            EXPECT(History->GetNestingDepth() == 2);
            EXPECT(History->RecordAction({"multiply", [&] { Value *= 4; }, [&] { Value /= 4; }}, true));
            EXPECT(History->RecordAction({"add", [&] { ++Value; }, [&] { --Value; }}, true));
            EXPECT(Value == 13);
        }
        EXPECT(Value == 3 && History->GetNestingDepth() == 1);
        FScopedTransaction Inner(History, "merge");
        Value *= 2; // Already applied by the editor.
        EXPECT(History->RecordAction({"double", [&] { Value *= 2; }, [&] { Value /= 2; }}));
        EXPECT(Inner.Commit() && !History->CanUndo());
        EXPECT(Outer.Commit() && !Outer.IsActive() && !Outer.Commit());
    }
    const auto Stack = History->ListUndoStack();
    EXPECT(Stack.size() == 1 && Stack[0].Label == "Paint\n\"青\"" && Stack[0].ActionCount == 2);
    EXPECT(History->ExportHistoryJson().find("Paint\\n\\\"青\\\"") != std::string::npos);
    EXPECT(Value == 6 && History->Undo() && Value == 1);
    const auto Redo = History->ListRedoStack();
    EXPECT(Redo.size() == 1 && Redo[0].Id == Stack[0].Id);
    EXPECT(History->BeginTransaction("empty") && !History->CommitTransaction() && History->CanRedo());
    EXPECT(History->Redo() && Value == 6 && !History->CanRedo());
    EXPECT(History->Undo());
    EXPECT(History->RecordAction({"branch", [&] { Value = 7; }, [&] { Value = 1; }}, true));
    EXPECT(Value == 7 && !History->CanRedo());
    History->SetMaxHistory(0);
    EXPECT(History->RecordAction({"keep", [] {}, [] {}}) && History->GetUndoCount() == 2);
    History->SetMaxHistory(1);
    EXPECT(History->GetUndoCount() == 1 && History->ListUndoStack()[0].Label == "keep");
    History->ClearHistory();
    EXPECT(!History->CanUndo() && !History->CanRedo());
}

void CheckFailures(ITransactionService& History)
{
    auto Fail = [] { throw std::runtime_error("caller failure"); };
    EXPECT(!History.RecordAction({"throwing", Fail, [] {}}, true));
    EXPECT(!History.CanUndo());
    int Value = 0;
    bool ReadBack = false;
    const Test::FHistoryCleanup Cleanup{History};
    FScopedTransaction Edit(&History, "two actions");
    EXPECT(Edit.IsActive());
    EXPECT(History.RecordAction({"throwing undo", [] {}, Fail}));
    EXPECT(History.RecordAction({"reenter", [&] { ++Value; }, [&] {
        ReadBack = History.GetUndoCount() == 1 && !History.BeginTransaction("invalid");
        --Value;
    }}, true));
    EXPECT(Edit.Commit() && Value == 1);
    EXPECT(!History.Undo() && ReadBack && Value == 1);
    EXPECT(History.CanUndo() && !History.CanRedo());
    History.ClearHistory();
    {
        FScopedTransaction Guard(&History, "throwing cancel");
        EXPECT(Guard.IsActive() && History.RecordAction({"undo", [] {}, Fail}));
    }
    EXPECT(!History.IsInTransaction());
}

struct FDocument
{
    std::string Title;
    std::vector<std::int32_t> Pages;
    bool operator==(const FDocument&) const = default;
};

void CheckSnapshots(ITransactionService& History, FServiceRegistry& Services, FModuleManager& Manager)
{
    auto Reflect = GetReflectRegistry(Services);
    EXPECT(Reflect);
    const FDocument Original{"before", {2, 3}};
    FDocument Edited = Original;
    const Test::FHistoryCleanup Cleanup{History};
    std::vector<std::byte> Before;
    EXPECT(!History.CaptureReflectedBefore(Edited, Before));
    EXPECT(TReflectTypeBuilder<FDocument>("EditDocument")
        .Field("Title", &FDocument::Title).Field("Pages", &FDocument::Pages).Register(*Reflect));
    EXPECT(History.CaptureReflectedBefore(Edited, Before) && !Before.empty());
    EXPECT(!History.RecordReflectedChange(Edited, Before) && !History.CanUndo());
    Edited = {"after", {4, 9, 10}};
    const FDocument After = Edited;
    EXPECT(History.RecordReflectedChange(Edited, Before, "pages"));
    EXPECT(History.Undo() && Edited == Original);
    EXPECT(History.Redo() && Edited == After);
    History.ClearHistory();

    // The raw API accepts caller-provided binary images. Decoder failure must
    // not mark an undo as successful or move its entry to the other stack.
    const std::byte Invalid[]{std::byte{1}};
    EXPECT(History.RecordReflectedChangeRaw(&Edited, TypeToken<FDocument>(), Invalid, Before));
    EXPECT(!History.Undo() && Edited == After && History.CanUndo() && !History.CanRedo());
    History.ClearHistory();

    EXPECT(History.RecordReflectedChange(Edited, Before));
    EXPECT(Manager.Uninstall("Archive")); // Only borrowed for individual calls.
    EXPECT(!History.Undo() && History.CanUndo() && Edited == After);
    EXPECT(!History.CaptureReflectedBefore(Edited, Before) && Before.empty());
    History.ClearHistory();
    EXPECT(Reflect->UnregisterType(TypeToken<FDocument>()));
    Reflect.Reset();
    EXPECT(Manager.Uninstall("Reflect"));
}

void CheckStop(FModuleManager& Manager, FServiceRegistry& Services, TServiceLease<ITransactionService>& History)
{
    // This callback belongs to the resident Core test host. It starts a stop on
    // the host thread with a synchronous edit still in flight.
    auto Owner = std::make_shared<int>(0);
    const std::weak_ptr<int> Capture = Owner;
    auto Pending = std::make_shared<bool>(false);
    EXPECT(History->RecordAction({"stop", [] {}, [&Manager, Pending, Capture, Keep = std::move(Owner)] {
        *Pending = Keep && Manager.BeginUninstall("Transaction").IsPending() &&
            Manager.GetModuleState("Transaction") == EModuleState::Stopping && !Capture.expired();
    }}));
    EXPECT(History->Undo() && *Pending);
    EXPECT(!GetTransactionService(Services) && !History->BeginTransaction("rejected"));
    bool Ran = false;
    EXPECT(!History->RecordAction({"late", [&] { Ran = true; }, [] {}}, true) && !Ran);
    EXPECT(Manager.WaitFor(std::chrono::milliseconds::zero()).TimedOut);
    EXPECT(Capture.expired() && !History->CanRedo());
    History.Reset();
    EXPECT(Manager.Wait() && Manager.IsInstalled("Log"));
}

// A failed Startup gets no Shutdown. Scope cancellation must release all
// dependent state before the caller is destroyed and providers roll back.
struct FFailedEdit final : IModule
{
    static inline bool Recorded = false;
    static inline std::weak_ptr<int> Capture;

    bool Startup(FModuleContext& Context) override
    {
        auto History = GetTransactionService(Context.Services);
        if (!History)
            return false;
        FScopedTransaction Scope(History, "startup");
        auto Token = std::make_shared<int>(0);
        Capture = Token;
        Recorded = Scope.IsActive() && History->RecordAction(
            {"startup action", [Token] { ++*Token; }, [Token] { --*Token; }}, true);
        return false;
    }

    void Shutdown(FModuleContext&) noexcept override { std::abort(); }
    ~FFailedEdit() override { if (!Capture.expired()) std::abort(); }
};

constexpr const char* Dependencies[] = {"Transaction", nullptr};
constexpr FModuleDescriptor Failing{KModuleAbiVersion, "FailedEdit", Dependencies,
    []() -> IModule* { return new FFailedEdit; }, [](IModule* Instance) { delete Instance; }};

void Exercise(FServiceRegistry& Services, FModuleManager& Manager)
{
    const auto Directory = std::filesystem::current_path();
    static_assert(Plugins.size() == 4);
    EXPECT(std::string_view(Plugins.front().ExpectedName) == "Transaction");
    EXPECT(Manager.InstallBatch(std::span(Plugins).first(1), Directory).Status == EStatus::Failed);
    const FModuleSource Rollback[] = {Plugins.front(), Plugins.back(), {[] { return &Failing; }}};
    const auto Failure = Manager.InstallBatch(Rollback, Directory);
    EXPECT(Failure.Status == EStatus::Failed && Failure.Module == Failing.Name);
    EXPECT(FFailedEdit::Recorded && Services.Count() == 0 && Manager.InstalledCount() == 0);
    EXPECT(Manager.InstallBatch(Plugins, Directory));
    auto History = GetTransactionService(Services);
    EXPECT(History && !GetTransactionService());
    CheckSnapshots(*History, Services, Manager);
    EXPECT(Manager.BeginUninstall("Log").Status == EStatus::Failed);
    // Only Transaction and Log remain. Commands and scopes work without Archive or Reflect.
    CheckEdits(History);
    CheckFailures(*History);
    CheckStop(Manager, Services, History);
    EXPECT(Manager.InstallBatch(std::span(Plugins).first(1), Directory));
    History = GetTransactionService(Services);
    EXPECT(History && !History->CanUndo() && History->GetMaxHistory() == 128);
    std::weak_ptr<int> Pending;
    {
        auto Token = std::make_shared<int>(1);
        Pending = Token;
        EXPECT(History->BeginTransaction("unfinished"));
        EXPECT(History->RecordAction({"abandoned", [Token] {}, [] {}}));
    }
    History.Reset();
    EXPECT(!Pending.expired() && Manager.UninstallAll() && Pending.expired());
}
} // namespace TransactionTests

int main()
{
    using namespace TransactionTests;
    FServiceRegistry Services;
    FModuleManager Manager(Services);
    bool Passed = false;
    try
    {
        Exercise(Services, Manager);
        Passed = true;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr, "Transaction: %s\n", Error.what());
    }
    catch (...) { std::fprintf(stderr, "Unexpected error testing Transaction\n"); }
    if (Manager.GetOperationStatus() == EStatus::Pending && !Manager.Wait())
        Passed = false;
    if (Manager.GetOperationStatus() == EStatus::Blocked || !Manager.UninstallAll())
    {
        std::fprintf(stderr, "Transaction shutdown blocked\n");
        std::_Exit(EXIT_FAILURE);
    }
    return Passed && Services.Count() == 0 ? 0 : 1;
}
