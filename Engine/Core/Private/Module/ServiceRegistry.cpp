#include <Core/Module/ServiceRegistry.h>

#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>

namespace Maho
{
struct FServiceRegistry::FImpl
{
    struct FEntry
    {
        FServiceRegistry* Owner;
        void* Instance;
    };

    mutable std::shared_mutex Mutex;
    std::map<std::string, FEntry, std::less<>> Services;
};

FServiceRegistry::FServiceRegistry() : Index(new FImpl), OwnsIndex(true) {}
FServiceRegistry::FServiceRegistry(FImpl* Shared) : Index(Shared), OwnsIndex(false) {}

FServiceRegistry::~FServiceRegistry()
{
    if (OwnsIndex)
        delete Index;
    else
        Clear();
}

bool FServiceRegistry::RegisterRaw(std::string_view Name, void* Instance)
{
    if (Name.empty() || !Instance)
        return false;
    std::unique_lock Lock(Index->Mutex);
    return Index->Services.try_emplace(std::string(Name), FImpl::FEntry{this, Instance}).second;
}

bool FServiceRegistry::UnregisterRaw(std::string_view Name, void* Expected)
{
    std::unique_lock Lock(Index->Mutex);
    auto It = Index->Services.find(Name);
    if (It == Index->Services.end() || It->second.Owner != this ||
        (Expected && It->second.Instance != Expected))
        return false;
    Index->Services.erase(It);
    return true;
}

void* FServiceRegistry::FindRaw(std::string_view Name) const
{
    std::shared_lock Lock(Index->Mutex);
    auto It = Index->Services.find(Name);
    return It == Index->Services.end() ? nullptr : It->second.Instance;
}

std::size_t FServiceRegistry::Count() const
{
    std::shared_lock Lock(Index->Mutex);
    return Index->Services.size();
}

void FServiceRegistry::Clear()
{
    std::unique_lock Lock(Index->Mutex);
    std::erase_if(Index->Services, [this](const auto& Item) { return Item.second.Owner == this; });
}

FServiceRegistry& GetServiceRegistry()
{
    static FServiceRegistry Registry;
    return Registry;
}
} // namespace Maho
