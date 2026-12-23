// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <Core/Module/Module.h>
#include <Name/IName.h>

#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace
{
class FNameModule final : public Maho::IModule, public Maho::INamePool
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        Storage.emplace_back(); // reserve index zero for KNameNone
        return Context.Services.Register<Maho::INamePool>(this);
    }

    void Shutdown(Maho::FModuleContext&) noexcept override {}

    Maho::FName Intern(std::string_view Text) override
    {
        if (Text.empty())
            return Maho::KNameNone;
        {
            std::shared_lock Lock(Mutex);
            if (const auto It = Lookup.find(Text); It != Lookup.end())
                return It->second;
        }

        std::unique_lock Lock(Mutex);
        if (const auto It = Lookup.find(Text); It != Lookup.end())
            return It->second;
        if (Storage.size() > std::numeric_limits<std::uint32_t>::max())
            return Maho::KNameNone;

        const Maho::FName Name{static_cast<std::uint32_t>(Storage.size())};
        Storage.push_back(std::make_unique<const std::string>(Text));
        try
        {
            Lookup.emplace(*Storage.back(), Name);
        }
        catch (...)
        {
            Storage.pop_back();
            throw;
        }
        return Name;
    }

    std::string_view Resolve(Maho::FName Name) const override
    {
        std::shared_lock Lock(Mutex);
        if (Name.IsNone() || Name.Id >= Storage.size())
            return {};
        return *Storage[Name.Id];
    }

    std::size_t Count() const override
    {
        std::shared_lock Lock(Mutex);
        return Lookup.size();
    }

private:
    mutable std::shared_mutex Mutex;
    // Stable addresses even for short strings. Destroy the view index first.
    std::vector<std::unique_ptr<const std::string>> Storage;
    std::unordered_map<std::string_view, Maho::FName> Lookup;
};
} // namespace

MAHO_IMPLEMENT_MODULE(FNameModule, "Name", nullptr)
