#pragma once

#include <Core/Diagnostics/Fatal.h>
#include <Transaction/ITransaction.h>

namespace Test
{
// Declare after the edited objects and before the first transaction scope.
// Exceptions from an assertion or replay must not strand a stack address.
struct FHistoryCleanup
{
    Maho::ITransactionService& History;

    ~FHistoryCleanup() noexcept
    {
        try
        {
            History.ClearHistory();
            if (!History.IsInTransaction() && !History.CanUndo() && !History.CanRedo())
                return;
        }
        catch (...) {}
        Maho::ReportFatal("Could not release transaction history before its test targets");
    }
};
} // namespace Test
