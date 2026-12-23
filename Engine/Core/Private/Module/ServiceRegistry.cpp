#include <Core/Module/ServiceRegistry.h>
#include <Core/Diagnostics/Fatal.h>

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

FServiceRegistry::FServiceRegistry() : FServiceRegistry(nullptr) {}

// Exactly one control block per provider. Its last release publishes completion
// to the host thread, never deletes a service or runs a plugin destructor.
FServiceRegistry::FServiceRegistry(FImpl* shared)
    : Admission(this, [](FServiceRegistry* owner) noexcept {
          owner->Drained.store(true, std::memory_order_release);
      }),
      Index(shared ? shared : new FImpl), OwnsIndex(!shared)
{}

FServiceRegistry::~FServiceRegistry()
{
    CloseAdmission();
    if (!IsDrained())
        ReportFatal("Registry destroyed with outstanding service leases");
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
    if (!Admission)
        return false;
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

std::shared_ptr<void> FServiceRegistry::AcquireRaw(std::string_view Name) const
{
    std::shared_lock Lock(Index->Mutex);
    auto It = Index->Services.find(Name);
    if (It == Index->Services.end() || !It->second.Owner->Admission)
        return {};
    return {It->second.Owner->Admission, It->second.Instance};
}

void FServiceRegistry::CloseAdmission()
{
    // The check and acquisition above share this lock with closure. Even
    // previously unregistered services still pin this same provider.
    std::unique_lock Lock(Index->Mutex);
    Admission.reset();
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
