// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <filesystem>
#include <string_view>

namespace Maho
{

// Thread-safe, synchronous alias lookup. Existing leases stay usable during
// stop. Returned paths are values. Standard library exceptions may propagate.
// Bin is the host image directory, Project the startup working directory.
// Saved and Config default to children of Bin on desktop and to the app's
// sandbox on Android/iOS. SetRoot changes an alias without creating directories.
class IPaths
{
public:
    virtual ~IPaths() = default;

    /// @brief Registers or updates a root alias (e.g. "Engine", "Project", "Config", "Saved").
    virtual void SetRoot(std::string_view Alias, const std::filesystem::path& PhysicalPath) = 0;

    /// @brief True if `Alias` is registered.
    [[nodiscard]] virtual bool HasRoot(std::string_view Alias) const = 0;

    /// @brief Resolves `"Alias/Sub/Path"` or `"Alias:Sub/Path"` to a physical path.
    ///        UTF-8 input. Unknown aliases are treated as ordinary paths. The result
    ///        is lexically normalized, with no existence or containment checks.
    [[nodiscard]] virtual std::filesystem::path Resolve(std::string_view VirtualPath) const = 0;

    /// @brief Directory of the running executable.
    [[nodiscard]] virtual std::filesystem::path GetExecutableDir() const = 0;
};

[[nodiscard]] inline TServiceLease<IPaths> GetPaths(const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IPaths>();
}

} // namespace Maho
