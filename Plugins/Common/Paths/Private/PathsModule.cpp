// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <Core/HAL/Paths.h>
#include <Core/Module/Module.h>
#include <Paths/IPaths.h>

#include <cstddef>
#include <filesystem>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace
{

struct FTransparentStringHash
{
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(std::string_view Value) const noexcept
    {
        return std::hash<std::string_view>{}(Value);
    }

    [[nodiscard]] std::size_t operator()(const std::string& Value) const noexcept
    {
        return std::hash<std::string_view>{}(Value);
    }
};

struct FTransparentStringEqual
{
    using is_transparent = void;

    [[nodiscard]] bool operator()(std::string_view Left, std::string_view Right) const noexcept
    {
        return Left == Right;
    }
};

[[nodiscard]] std::filesystem::path PathFromUtf8(std::string_view Utf8)
{
    return std::filesystem::path(std::u8string(Utf8.begin(), Utf8.end()));
}

class FPathsModule final
    : public Maho::IModule
    , public Maho::IPaths
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        std::error_code ErrorCode;
        const auto Executable = Maho::HAL::GetExecutablePath(ErrorCode);
        if (ErrorCode || !Executable.has_parent_path())
            return false;
        const auto ExeDir = Executable.parent_path();
        std::filesystem::path ProjectDir = std::filesystem::current_path(ErrorCode);
        if (ErrorCode)
        {
            ProjectDir = ExeDir;
        }

        CachedExecutableDir = ExeDir;
        Roots.emplace("Bin", ExeDir);
        Roots.emplace("Project", ProjectDir);
#if MAHO_PLATFORM_ANDROID || MAHO_PLATFORM_IOS
        // Neither the system host image nor an application bundle is a data directory.
        using Maho::HAL::EApplicationDirectory;
        const auto Data = Maho::HAL::GetApplicationDirectory(EApplicationDirectory::Data, "Maho", ErrorCode);
        if (ErrorCode)
            return false;
        const auto Config = Maho::HAL::GetApplicationDirectory(EApplicationDirectory::Config, "Maho", ErrorCode);
        if (ErrorCode)
            return false;
        Roots.emplace("Saved", Data);
        Roots.emplace("Config", Config);
#else
        Roots.emplace("Saved", ExeDir / "Saved");
        Roots.emplace("Config", ExeDir / "Config");
#endif

        return Context.Services.Register<Maho::IPaths>(this);
    }

    // Core closes admission and clears the module's registrations before destruction.
    void Shutdown(Maho::FModuleContext&) noexcept override {}

    void SetRoot(std::string_view Alias, const std::filesystem::path& PhysicalPath) override
    {
        if (Alias.empty())
        {
            return;
        }
        std::unique_lock Lock(Mutex);
        const auto It = Roots.find(Alias);
        if (It != Roots.end())
        {
            It->second = PhysicalPath;
        }
        else
        {
            Roots.emplace(std::string(Alias), PhysicalPath);
        }
    }

    bool HasRoot(std::string_view Alias) const override
    {
        std::shared_lock Lock(Mutex);
        return Roots.find(Alias) != Roots.end();
    }

    std::filesystem::path Resolve(std::string_view VirtualPath) const override
    {
        if (VirtualPath.empty())
        {
            return {};
        }

        std::string_view Alias;
        std::string_view Remainder;
        bool             bHasSeparator = false;

        const std::size_t SepPos = VirtualPath.find_first_of(":/\\");
        if (SepPos == std::string_view::npos)
        {
            Alias = VirtualPath;
        }
        else if (SepPos > 0)
        {
            Alias         = VirtualPath.substr(0, SepPos);
            Remainder     = VirtualPath.substr(SepPos + 1);
            bHasSeparator = true;

            // Strip leading slashes after ':' or '/' (e.g. "Alias:/Sub/Path" or "Alias//Sub/Path").
            while (!Remainder.empty() && (Remainder.front() == '/' || Remainder.front() == '\\'))
            {
                Remainder.remove_prefix(1);
            }
        }

        if (!Alias.empty())
        {
            std::shared_lock Lock(Mutex);
            const auto It = Roots.find(Alias);
            if (It != Roots.end())
            {
                if (!bHasSeparator || Remainder.empty())
                {
                    return It->second.lexically_normal();
                }
                return (It->second / PathFromUtf8(Remainder)).lexically_normal();
            }
        }

        return PathFromUtf8(VirtualPath).lexically_normal();
    }

    std::filesystem::path GetExecutableDir() const override
    {
        std::shared_lock Lock(Mutex);
        return CachedExecutableDir;
    }

private:
    using FRootMap = std::unordered_map<
        std::string,
        std::filesystem::path,
        FTransparentStringHash,
        FTransparentStringEqual>;

    mutable std::shared_mutex Mutex;
    std::filesystem::path     CachedExecutableDir;
    FRootMap                  Roots;
};

} // namespace

MAHO_IMPLEMENT_MODULE(FPathsModule, "Paths", nullptr)
