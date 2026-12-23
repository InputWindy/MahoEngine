#include <MahoPlugins.h>
#include <Reflect/IReflect.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>

namespace ReflectTests
{
using namespace Maho;
using namespace std::chrono_literals;
using EStatus = EModuleOperationStatus;
#define EXPECT(expr) do { if (!(expr)) { std::fprintf(stderr, "Reflect %d: %s\n", __LINE__, #expr); return false; } } while (false)

// A host-owned entry forces Reflect startup to roll back after Log started.
struct FReservedRegistry final : IReflectRegistry
{
    bool RegisterType(FReflectTypeDesc) override { return false; }
    bool UnregisterType(const void*) override { return false; }
    bool GetTypeDesc(const void*, FReflectTypeDesc&) const override { return false; }
    bool GetTypeDescByName(std::string_view, FReflectTypeDesc&) const override { return false; }
    bool HasType(const void*) const override { return false; }
    std::vector<FReflectTypeDesc> ListTypes() const override { return {}; }
    std::size_t GetTypeCount() const override { return 0; }
};

struct FItem { std::int32_t Value = 0; };
struct FOther {};
enum class EState : std::uint16_t { Idle, Active };
struct FRecord
{
    std::string Name;
    FItem Item;
    std::vector<FItem> Items;
    EState State = EState::Idle;
    std::array<float, 2> Position{};
    std::array<float, 3> Scale{};
    std::array<float, 4> Color{};
    std::array<std::uint64_t, 2> Id{};
};

bool CheckRejections(IReflectRegistry& registry, const FReflectTypeDesc& valid)
{
    EXPECT(!registry.RegisterType({}));
    auto invalid = valid;
    invalid.Fields[0].Offset = std::numeric_limits<std::size_t>::max();
    EXPECT(!registry.RegisterType(invalid));
    invalid = valid;
    invalid.Fields[0].Size = 1; // incorrect width for std::string
    EXPECT(!registry.RegisterType(invalid));
    invalid = valid;
    invalid.Fields[1].SubTypeId = nullptr;
    EXPECT(!registry.RegisterType(invalid));
    invalid = valid;
    invalid.Fields[2].ArrayOps.Resize = nullptr;
    EXPECT(!registry.RegisterType(invalid));
    invalid = valid;
    invalid.Fields[2].SubTypeId = nullptr;
    EXPECT(!registry.RegisterType(invalid));
    invalid = valid;
    invalid.Fields.back().Name = invalid.Fields.front().Name;
    EXPECT(!registry.RegisterType(invalid));
    EXPECT(!registry.HasType(valid.TypeId) && !registry.UnregisterType(nullptr));
    return true;
}

bool CheckMetadata(IReflectRegistry& registry)
{
    TReflectTypeBuilder<FRecord> builder("Record");
    FReflectFieldMeta meta;
    meta.Category = "Editor";
    meta.bTransient = true;
    builder.WithSchemaVersion(3)
        .Field("Name", &FRecord::Name, meta)
        .FieldStruct("Item", &FRecord::Item)
        .Field("Items", &FRecord::Items)
        .FieldEnum("State", &FRecord::State, {{"Idle", 0}, {"Active", 1}})
        .FieldVec2("Position", &FRecord::Position)
        .FieldVec3("Scale", &FRecord::Scale)
        .FieldVec4("Color", &FRecord::Color)
        .FieldGuid("Id", &FRecord::Id);
    EXPECT(!builder.Register(nullptr));
    EXPECT(CheckRejections(registry, builder.GetDesc()));
    EXPECT(TReflectTypeBuilder<FItem>("Item").Field("Value", &FItem::Value).Register(registry));
    EXPECT(builder.Register(registry));
    EXPECT(!TReflectTypeBuilder<FRecord>("Other").Register(registry));
    EXPECT(!TReflectTypeBuilder<FOther>("Item").Register(registry));
    EXPECT(registry.GetTypeCount() == 2 && registry.HasType(TypeToken<FRecord>()));
    auto list = registry.ListTypes();
    EXPECT(list.size() == 2 && list[0].TypeName == "Item" && list[1].TypeName == "Record");
    list[1].Fields.clear();
    FReflectTypeDesc desc;
    EXPECT(registry.GetTypeDescByName("Record", desc));
    EXPECT(desc.TypeId == TypeToken<FRecord>() && desc.Size == sizeof(FRecord));
    EXPECT(desc.Alignment == alignof(FRecord) && desc.SchemaVersion == 3 && desc.Fields.size() == 8);
    EXPECT(desc.Fields[0].Meta.DisplayName == "Name" && desc.Fields[0].Meta.bTransient);
    EXPECT(desc.Fields[0].Meta.Category == "Editor" && desc.Fields[1].SubTypeId == TypeToken<FItem>());
    EXPECT(desc.Fields[3].EnumEntries.size() == 2 && desc.Fields[3].EnumEntries[1].Name == "Active");
    EXPECT(desc.Fields[4].FieldType == EReflectFieldType::Vec2 && desc.Fields[7].FieldType == EReflectFieldType::Guid);
    EXPECT(!desc.FindField("Missing"));
    const auto* field = desc.FindField("Items");
    EXPECT(field && field->FieldType == EReflectFieldType::Array && field->SubTypeId == TypeToken<FItem>());
    EXPECT(field->ElementType == EReflectFieldType::Struct && field->ElementSize == sizeof(FItem));
    FRecord record;
    auto* items = reinterpret_cast<std::byte*>(&record) + field->Offset;
    EXPECT(static_cast<void*>(items) == &record.Items);
    const auto& ops = field->ArrayOps;
    EXPECT(!ops.GetSize(items) && !ops.GetElement(items, 0));
    ops.Resize(items, 2);
    EXPECT(ops.GetSize(items) == 2 && !ops.GetElementConst(items, 2));
    EXPECT(ops.GetElement(items, 0) == &record.Items[0] && ops.GetElementConst(items, 1) == &record.Items[1]);
    EXPECT(registry.UnregisterType(TypeToken<FRecord>()));
    EXPECT(!registry.GetTypeDesc(TypeToken<FRecord>(), desc) && desc.Fields.size() == 8);
    EXPECT(!registry.GetTypeDescByName("Record", desc) && desc.TypeName == "Record");
    EXPECT(registry.UnregisterType(TypeToken<FItem>()) && !registry.GetTypeCount());
    return true;
}

bool Exercise(FServiceRegistry& services, FModuleManager& manager, IReflectRegistry& reserved)
{
    const auto directory = std::filesystem::current_path();
    EXPECT(!GetReflectRegistry(services));
    EXPECT(services.Register<IReflectRegistry>(&reserved));
    const auto conflict = manager.InstallBatch(Plugins, directory);
    EXPECT(conflict.Status == EStatus::Failed && !manager.InstalledCount() && services.Count() == 1);
    EXPECT(services.Unregister<IReflectRegistry>(&reserved));
    EXPECT(manager.InstallBatch(Plugins, directory));
    EXPECT(!GetReflectRegistry());
    auto lease = GetReflectRegistry(services);
    EXPECT(lease && CheckMetadata(*lease));
    EXPECT(TReflectTypeBuilder<FItem>("Item").Register(*lease));
    EXPECT(manager.BeginUninstall("Reflect").IsPending());
    EXPECT(!GetReflectRegistry(services) && manager.WaitFor(0ms).TimedOut);
    EXPECT(lease->HasType(TypeToken<FItem>()) && lease->UnregisterType(TypeToken<FItem>()));
    EXPECT(!TReflectTypeBuilder<FItem>("Item").Register(*lease));
    lease.Reset();
    EXPECT(manager.Wait() && manager.IsInstalled("Log"));
    EXPECT(manager.UninstallAll() && !services.Count());
    EXPECT(manager.InstallBatch(Plugins, directory));
    lease = GetReflectRegistry(services);
    EXPECT(lease && lease->ListTypes().empty());
    return true;
}
} // namespace ReflectTests

int main()
{
    using namespace ReflectTests;
    FReservedRegistry reserved;
    FServiceRegistry services;
    FModuleManager manager(services);
    bool passed = false;
    try { passed = Exercise(services, manager, reserved); }
    catch (...) { std::fprintf(stderr, "Unexpected exception in Reflect test\n"); }
    if (manager.GetOperationStatus() == EStatus::Pending && !manager.Wait())
        passed = false;
    if (manager.GetOperationStatus() == EStatus::Blocked || !manager.UninstallAll())
    {
        std::fprintf(stderr, "Unable to safely unload Reflect\n");
        std::_Exit(EXIT_FAILURE);
    }
    return passed && !services.Count() ? 0 : 1;
}
