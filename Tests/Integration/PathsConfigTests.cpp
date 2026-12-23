#include <Config/IConfig.h>
#include <Core/HAL/Paths.h>
#include <MahoPlugins.h>
#include <Paths/IPaths.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>

namespace
{
using namespace Maho;
namespace fs = std::filesystem;

#define EXPECT(Expr) do { if (!(Expr)) throw std::runtime_error(#Expr); } while (false)

struct FTemporaryConfig
{
    const fs::path Root = fs::current_path() / ("maho-paths-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

    FTemporaryConfig() { EXPECT(fs::create_directory(Root)); }

    ~FTemporaryConfig()
    {
        std::error_code Ignored;
        fs::remove_all(Root, Ignored);
    }
};

void CheckValues(IConfig& Config, ICVarRegistry& Vars)
{
    Config.LoadText("\xef\xbb\xbf; comment\r\n[ MahoTest ]\r\n"
                    "Name=\"a;#b\" ; trailing comment\nMode = YeS # on\n"
                    "Count=-17\nScale=1.25\nBad=9x\nHuge=1e9999\n"
                    "[ConsoleVariables]\nmaho.test.int=42\nmaho.test.readonly=3\n");
    EXPECT(Config.HasKey("MahoTest", "Mode") && Config.GetBool("MahoTest", "Mode"));
    EXPECT(Config.GetString("MahoTest", "Name") == "a;#b");
    EXPECT(Config.GetInt("MahoTest", "Count") == -17);
    EXPECT(Config.GetFloat("MahoTest", "Scale") == 1.25f);
    EXPECT(Config.GetInt("MahoTest", "Bad", 9) == 9);
    EXPECT(Config.GetFloat("MahoTest", "Huge", 7.f) == 7.f);
    EXPECT(Config.GetString("MahoTest", "Absent", "fallback") == "fallback");
    Config.LoadText("[MahoTest]\nCount=18\n");
    EXPECT(Config.GetInt("MahoTest", "Count") == 18 && Config.GetBool("MahoTest", "Mode"));

    constexpr auto Both = ECVarFlags::Shipping;
    auto* Number = Vars.RegisterInt("maho.test.int", 5, "integer", Both);
    auto* Locked = Vars.RegisterInt("maho.test.readonly", 0, "", Both | ECVarFlags::ReadOnly);
    auto* Scale = Vars.RegisterFloat("maho.test.scale", 1.25f, "", Both);
    auto* Enabled = Vars.RegisterBool("maho.test.enabled", true, "", Both);
    auto* Name = Vars.RegisterString("maho.test.name", "default", "", Both);
    EXPECT(Number && Number->GetInt() == 42 && Number->GetDescription() == "integer");
    EXPECT(Vars.RegisterInt("maho.test.int", 19, "duplicate", Both) == Number);
    EXPECT(!Number->SetString("5x") && Number->GetInt() == 42);
    EXPECT(Locked && Locked->GetInt() == 3 && !Locked->SetInt(7) && !Locked->SetString("7"));
    EXPECT(Scale && Scale->GetFloat() == 1.25f && Scale->SetString("2.5"));
    EXPECT(!Scale->SetFloat(std::numeric_limits<float>::infinity()) && Scale->GetFloat() == 2.5f);
    EXPECT(Enabled && Enabled->SetString("off") && !Enabled->GetBool());
    EXPECT(Name && Name->SetString("value") && Name->GetString() == "value");
    Config.SetString("ConsoleVariables", "maho.test.int", "17");
    EXPECT(Number->GetInt() == 17);
    Config.LoadText("[ConsoleVariables]\nmaho.test.scale=0.5\n");
    EXPECT(Scale->GetFloat() == 0.5f);
    auto* Debug = Vars.RegisterBool("maho.test.debug", false, "", ECVarFlags::Cheat);
    EXPECT((Debug != nullptr) == bool(MAHO_BUILD_DEVELOPMENT));
    EXPECT(Vars.Find("maho.test.debug") == Debug);
    const auto Names = Vars.ListNames();
    EXPECT(std::is_sorted(Names.begin(), Names.end()));
    EXPECT(std::count(Names.begin(), Names.end(), "maho.test.int") == 1);
}

void CheckModules(FModuleManager& Manager, FServiceRegistry& Registry)
{
    const auto Directory = fs::current_path();
    static_assert(Plugins.size() == 2);
    EXPECT(Manager.InstallBatch(Plugins, Directory));
    EXPECT(!GetPaths() && !GetConfig() && !GetCVarRegistry());
    auto Paths = GetPaths(Registry);
    auto Config = GetConfig(Registry);
    auto Vars = GetCVarRegistry(Registry);
    EXPECT(Paths && Config && Vars);
    std::error_code Error;
    const auto Bin = HAL::GetExecutablePath(Error).parent_path();
    EXPECT(!Error && Paths->GetExecutableDir() == Bin && Paths->Resolve("Bin") == Bin);
    EXPECT(Paths->Resolve("Project") == Directory);
    EXPECT(Paths->HasRoot("Config") && Paths->HasRoot("Saved") && !Paths->HasRoot(""));
    EXPECT(Paths->Resolve("").empty() && Paths->Resolve("other/a/../b") == fs::path("other/b"));
    FTemporaryConfig Temp;
    Paths->SetRoot("Data", Temp.Root);
    EXPECT(Paths->Resolve("Data://sub/../目录") == Temp.Root / u8"目录");
    Paths->SetRoot("Data", Temp.Root / "nested");
    EXPECT(Paths->Resolve("Data\\name") == Temp.Root / "nested" / "name");
    EXPECT(!Config->LoadFile(Temp.Root / "missing.ini"));
    CheckValues(*Config, *Vars);
    EXPECT(Manager.BeginUninstall("Paths").Status == EModuleOperationStatus::Failed);
    EXPECT(Manager.BeginUninstall("Config").IsPending());
    EXPECT(!GetConfig(Registry) && !GetCVarRegistry(Registry));
    EXPECT(Config->GetInt("MahoTest", "Count") == 18);
    Config.Reset();
    EXPECT(Manager.Poll().IsPending() && Vars->Find("maho.test.int"));
    Vars.Reset();
    EXPECT(Manager.Wait());

    // Reinstall only Config. Both startup locations are now isolated from the application.
    Paths->SetRoot("Config", Temp.Root);
    Paths->SetRoot("Project", Temp.Root);
    EXPECT(fs::create_directory(Temp.Root / "Config"));
    const auto Fallback = Temp.Root / "Config" / "DefaultEngine.ini";
    EXPECT((std::ofstream(Fallback) << "[Source]\nName=project\n").good());
    const auto ConfigOnly = std::span(Plugins).first(1);
    EXPECT(Manager.InstallBatch(ConfigOnly, Directory));
    Config = GetConfig(Registry);
    EXPECT(Config && Config->GetString("Source", "Name") == "project");
    Config.Reset();
    EXPECT(Manager.Uninstall("Config"));
    EXPECT((std::ofstream(Temp.Root / "DefaultEngine.ini")
            << "[Source]\nName=primary\n[ConsoleVariables]\nr.FramesInFlight=4\n").good());
    EXPECT(Manager.InstallBatch(ConfigOnly, Directory));
    Config = GetConfig(Registry);
    Vars = GetCVarRegistry(Registry);
    EXPECT(Config && Vars && Config->GetString("Source", "Name") == "primary");
    EXPECT(Vars->ListNames().empty() && !Vars->Find("r.FramesInFlight"));
    auto* Frames = Vars->RegisterInt("r.FramesInFlight", 2, "Requested by the test consumer",
                                    ECVarFlags::Shipping | ECVarFlags::ReadOnly);
    EXPECT(Frames && Frames->GetInt() == 4 && !Frames->SetInt(2));
    EXPECT(Config->LoadFile(Fallback) && Config->GetString("Source", "Name") == "project");
}
} // namespace

int main()
{
    Maho::FServiceRegistry Registry;
    Maho::FModuleManager Manager(Registry);
    bool Passed = false;
    try
    {
        CheckModules(Manager, Registry);
        Passed = true;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr, "Paths/Config: %s\n", Error.what());
    }
    if (Manager.GetOperationStatus() == Maho::EModuleOperationStatus::Pending && !Manager.Wait())
        Passed = false;
    if (Manager.GetOperationStatus() == Maho::EModuleOperationStatus::Blocked)
    {
        std::fprintf(stderr, "Paths/Config shutdown blocked\n");
        return 1;
    }
    return Manager.UninstallAll() && Registry.Count() == 0 && Passed ? 0 : 1;
}
