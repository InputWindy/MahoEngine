#include <MahoPlugins.h>
#include <Name/IName.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <unordered_set>

namespace
{
using namespace Maho;
#define EXPECT(Expr) do { if (!(Expr)) throw std::runtime_error(#Expr); } while (false)

void CheckPool(FModuleManager& Manager, FServiceRegistry& Registry)
{
    EXPECT(!GetNamePool(Registry) && MakeName("missing", Registry).IsNone());
    EXPECT(NameToString(FName{1}, Registry).empty());
    const auto Directory = std::filesystem::current_path();
    EXPECT(Manager.InstallBatch(Plugins, Directory));
    auto Pool = GetNamePool(Registry);
    EXPECT(Pool && !GetNamePool());
    EXPECT(Pool->Intern({}) == KNameNone && Pool->Count() == 0);
    EXPECT(Pool->Resolve(KNameNone).empty() && Pool->Resolve(FName{42}).empty());

    const auto Name = MakeName("角色", Registry);
    EXPECT(!Name.IsNone() && Name == Pool->Intern("角色"));
    const auto Copy = NameToString(Name, Registry);
    {
        const auto View = Pool->Resolve(Name);
        const auto Upper = Pool->Intern("Actor");
        const auto Lower = Pool->Intern("actor");
        const std::unordered_set<FName> Names{Name, Upper, Lower, Name};
        EXPECT(Names.size() == 3 && (Upper < Lower || Lower < Upper));
        constexpr std::string_view Embedded("a\0b", 3);
        EXPECT(Pool->Resolve(Pool->Intern(Embedded)) == Embedded);
        for (int i = 0; i < 4096; ++i)
            EXPECT(!Pool->Intern(std::to_string(i)).IsNone());
        EXPECT(Pool->Count() == 4100 && View == "角色");

        EXPECT(Manager.BeginUninstall("Name").IsPending());
        EXPECT(!GetNamePool(Registry) && MakeName("Actor", Registry).IsNone());
        EXPECT(Pool->Resolve(Name) == View && Pool->Intern(View) == Name);
    }
    Pool.Reset();
    EXPECT(Manager.Wait() && Registry.Count() == 0);
    EXPECT(Copy == "角色");
    EXPECT(Manager.InstallBatch(Plugins, Directory));
    auto Fresh = GetNamePool(Registry);
    EXPECT(Fresh && Fresh->Count() == 0);
}
} // namespace

int main()
{
    FServiceRegistry Registry;
    FModuleManager Manager(Registry);
    bool Passed = false;
    try
    {
        CheckPool(Manager, Registry);
        Passed = true;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr, "Name: %s\n", Error.what());
    }
    catch (...) { std::fprintf(stderr, "Unexpected error testing Name\n"); }
    if (Manager.GetOperationStatus() == EModuleOperationStatus::Pending && !Manager.Wait())
        Passed = false;
    if (Manager.GetOperationStatus() == EModuleOperationStatus::Blocked || !Manager.UninstallAll())
    {
        std::fprintf(stderr, "Unable to safely unload Name\n");
        std::_Exit(EXIT_FAILURE);
    }
    return Registry.Count() == 0 && Passed ? 0 : 1;
}
