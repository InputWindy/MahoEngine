#include <Core/Memory/Memory.h>

Maho::IMalloc& Maho::Detail::GetMallocBackend() noexcept
{
    // Constant initialization and trivial destruction avoid static order dependencies.
    static constinit FDefaultMalloc Backend;
    return Backend;
}
