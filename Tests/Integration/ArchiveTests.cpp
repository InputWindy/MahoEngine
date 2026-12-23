#include <Archive/IArchive.h>
#include <MahoPlugins.h>
#include <Reflect/IReflect.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>

namespace ArchiveTests
{
using namespace Maho;
using namespace std::chrono_literals;
using EFormat = EArchiveFormatType;
using EStatus = EModuleOperationStatus;
#define EXPECT(expr) do { if (!(expr)) { std::fprintf(stderr, "Archive %d: %s\n", __LINE__, #expr); return false; } } while (false)

struct FReservedArchive final : IArchiveService
{
    FArchiveResult SerializeRaw(const void*, const void*, EFormat, std::vector<std::byte>& out) const noexcept override
    {
        out.clear();
        return {};
    }
    FArchiveResult DeserializeRaw(void*, const void*, EFormat, std::span<const std::byte>) const noexcept override
    {
        return {};
    }
};

struct FCount { std::int32_t X = 0; };
struct FLabel
{
    std::string Name;
    bool operator==(const FLabel&) const = default;
};
enum class EMode : std::int8_t { Idle, Run };
struct FRecord
{
    FLabel Label;
    std::vector<FLabel> Labels;
    std::vector<std::int32_t> Scores;
    std::uint64_t Unsigned = 0;
    std::int64_t Signed = 0;
    std::array<float, 3> Position{};
    std::array<std::uint64_t, 2> Id{};
    double Weight = 0;
    EMode Mode = EMode::Idle;
    bool Enabled = false;
    int Scratch = 0;
    bool operator==(const FRecord&) const = default;
};

bool CheckWireFormat(IArchiveService& archive, IReflectRegistry& reflect)
{
    EXPECT(TReflectTypeBuilder<FCount>("T", 2).Field("X", &FCount::X).Register(reflect));
    // MARC v1 bytes independent of the writer implementation, including little-endian lengths.
    constexpr unsigned char marc[] = {
        'M','A','R','C', 1,0,0,0, 1,0,0,0,'T', 2,0,0,0, 1,0,0,0,
        1,0,0,0,'X', 1, 4,0,0,0, 4,3,2,1
    };
    std::vector<std::byte> bytes;
    FCount value{0x01020304};
    EXPECT(archive.Serialize(value, EFormat::Binary, bytes).bSucceeded);
    EXPECT(std::ranges::equal(bytes, std::as_bytes(std::span(marc))));
    value.X = 0;
    EXPECT(archive.Deserialize(value, EFormat::Binary, bytes).bSucceeded && value.X == 0x01020304);
    for (std::size_t length = 0; length < bytes.size(); ++length)
    {
        auto result = archive.Deserialize(value, EFormat::Binary, std::span(bytes).first(length));
        EXPECT(!result.bSucceeded && !result.ErrorMessage.empty());
    }
    auto invalid = bytes;
    invalid.push_back(std::byte{0});
    EXPECT(!archive.Deserialize(value, EFormat::Binary, invalid).bSucceeded);
    invalid = bytes;
    invalid[12] = std::byte{'U'};
    value.X = 10;
    EXPECT(!archive.Deserialize(value, EFormat::Binary, invalid).bSucceeded && value.X == 10);
    invalid = bytes;
    invalid[26] = std::byte{5}; // same width, wrong type
    EXPECT(!archive.Deserialize(value, EFormat::Binary, invalid).bSucceeded);
    invalid = bytes;
    invalid[4] = std::byte{2};
    EXPECT(!archive.Deserialize(value, EFormat::Binary, invalid).bSucceeded);
    EXPECT(!archive.DeserializeRaw(nullptr, TypeToken<FCount>(), EFormat::Binary, bytes).bSucceeded);
    EXPECT(reflect.UnregisterType(TypeToken<FCount>()));

    // The new schema retired X. Its replacement keeps the value supplied by the caller.
    EXPECT(TReflectTypeBuilder<FCount>("T", 3).Field("Y", &FCount::X).Register(reflect));
    value.X = 42;
    const auto saved = archive.Deserialize(value, EFormat::Binary, bytes);
    EXPECT(saved.bSucceeded && saved.SourceVersion == 2 && saved.FieldsRead == 0 &&
           saved.FieldsSkipped == 1 && value.X == 42);
    EXPECT(!archive.SerializeRaw(nullptr, TypeToken<FCount>(), EFormat::Binary, bytes).bSucceeded && bytes.empty());
    EXPECT(!archive.Serialize(value, static_cast<EFormat>(99), bytes).bSucceeded);
    EXPECT(reflect.UnregisterType(TypeToken<FCount>()));
    EXPECT(!archive.Serialize(value, EFormat::Binary, bytes).bSucceeded && bytes.empty());
    return true;
}

bool CheckObjects(IArchiveService& archive, IReflectRegistry& reflect)
{
    FReflectFieldMeta transient;
    transient.bTransient = true;
    EXPECT(TReflectTypeBuilder<FRecord>("Record", 7)
        .Field("Label", &FRecord::Label)
        .Field("Labels", &FRecord::Labels)
        .Field("Scores", &FRecord::Scores)
        .Field("Unsigned", &FRecord::Unsigned)
        .Field("Signed", &FRecord::Signed)
        .FieldVec3("Position", &FRecord::Position)
        .FieldGuid("Id", &FRecord::Id)
        .Field("Weight", &FRecord::Weight)
        .FieldEnum("Mode", &FRecord::Mode, {{"Idle", 0}, {"Run", 1}})
        .Field("Enabled", &FRecord::Enabled)
        .Field("Scratch", &FRecord::Scratch, transient)
        .Register(reflect));
    FRecord source{{"name\n\""}, {{"first"}, {"second"}}, {-10, 0, 5}, UINT64_MAX, INT64_MIN,
                   {0.1f, -1.5f, 4.0f}, {0x123, 0xdef}, 0.75, EMode::Run, true, 3};
    std::vector<std::byte> bytes;
    EXPECT(!archive.Serialize(source, EFormat::Binary, bytes).bSucceeded && bytes.empty());
    EXPECT(TReflectTypeBuilder<FLabel>("Label").Field("Name", &FLabel::Name).Register(reflect));
    for (auto format : {EFormat::Binary, EFormat::Json})
    {
        auto result = archive.Serialize(source, format, bytes);
        EXPECT(result.bSucceeded && result.ErrorMessage.empty() && result.FieldsRead == 10 &&
               result.SourceVersion == 7);
        FRecord target;
        target.Scratch = 100;
        result = archive.Deserialize(target, format, bytes);
        EXPECT(result.bSucceeded && result.FieldsRead == 10 && result.SourceVersion == 7 &&
               result.FieldsSkipped == 0 && target.Scratch == 100);
        target.Scratch = source.Scratch;
        EXPECT(target == source);
    }
    std::string json;
    EXPECT(archive.SerializeJson(source, json).bSucceeded);
    EXPECT(json.find("Scratch") == std::string::npos && json.find(R"("Mode": "Run")") != std::string::npos);
    const auto edited = archive.DeserializeJson(source,
        R"({"$version":1,"Retired":[1,{}],"Scratch":99,"Mode":0,"Label":{"Name":"\uD83C\uDF19"}})");
    EXPECT(edited.bSucceeded && edited.FieldsRead == 2 && edited.FieldsSkipped == 2 &&
           edited.SourceVersion == 1 && source.Mode == EMode::Idle && source.Scratch == 3 &&
           source.Enabled && source.Label.Name == "\xF0\x9F\x8C\x99");
    EXPECT(!archive.DeserializeJson(source, R"({"Enabled":false,"$type":"Other"})").bSucceeded && source.Enabled);
    EXPECT(!archive.DeserializeJson(source, R"({"Label":{"$type":"Record"}})").bSucceeded);
    EXPECT(!archive.DeserializeJson(source, R"({"Mode":257})").bSucceeded && source.Mode == EMode::Idle);
    EXPECT(!archive.DeserializeJson(source, R"({"Mode":-129})").bSucceeded && source.Mode == EMode::Idle);

    for (auto bad : {"", "[", "{} trailing", R"({"Signed":9223372036854775808})",
                     R"({"Unsigned":18446744073709551616})", R"({"Scores":[2.5]})",
                     R"({"$version":-1})", R"({"Position":[1,2,1e50]})",
                     R"({"Mode":"invalid"})", R"({"Label":{"Name":"\uD800"}})"})
    {
        const auto result = archive.DeserializeJson(source, bad);
        EXPECT(!result.bSucceeded && !result.ErrorMessage.empty());
    }
    EXPECT(!archive.DeserializeJson(source, std::string(80, '[') + std::string(80, ']')).bSucceeded);
    EXPECT(reflect.UnregisterType(TypeToken<FRecord>()));
    EXPECT(reflect.UnregisterType(TypeToken<FLabel>()));
    return true;
}

bool CheckException(IArchiveService& archive, IReflectRegistry& reflect)
{
    TReflectTypeBuilder<FRecord> builder("Record");
    auto desc = builder.Field("Scores", &FRecord::Scores).GetDesc();
    desc.Fields.front().ArrayOps.Resize = [](void*, std::size_t) { throw std::runtime_error("resize"); };
    EXPECT(reflect.RegisterType(desc));
    FRecord value;
    const auto result = archive.DeserializeJson(value, R"({"Scores":[1]})");
    EXPECT(!result.bSucceeded && !result.ErrorMessage.empty());
    EXPECT(reflect.UnregisterType(TypeToken<FRecord>()));
    return true;
}

bool Exercise(FModuleManager& manager, FServiceRegistry& services, IArchiveService& reserved)
{
    const auto directory = std::filesystem::current_path();
    EXPECT(services.Register<IArchiveService>(&reserved));
    const auto conflict = manager.InstallBatch(Plugins, directory);
    EXPECT(conflict.Status == EStatus::Failed && !manager.InstalledCount() && services.Count() == 1);
    EXPECT(services.Unregister<IArchiveService>(&reserved));
    EXPECT(manager.InstallBatch(Plugins, directory));
    EXPECT(!GetArchiveService() && !GetReflectRegistry());
    EXPECT(manager.Uninstall("Reflect").Status == EStatus::Failed);
    auto archive = GetArchiveService(services);
    auto reflect = GetReflectRegistry(services);
    EXPECT(archive && reflect);
    EXPECT(CheckWireFormat(*archive, *reflect));
    EXPECT(CheckObjects(*archive, *reflect));
    EXPECT(CheckException(*archive, *reflect));

    EXPECT(TReflectTypeBuilder<FCount>("Count").Field("X", &FCount::X).Register(*reflect));
    EXPECT(manager.BeginUninstall("Archive").IsPending());
    EXPECT(manager.WaitFor(0ms).TimedOut && !GetArchiveService(services));
    std::string json;
    EXPECT(archive->SerializeJson(FCount{4}, json).bSucceeded);
    archive.Reset();
    EXPECT(manager.Wait() && manager.IsInstalled("Reflect"));
    EXPECT(reflect->UnregisterType(TypeToken<FCount>()));
    return true;
}
} // namespace ArchiveTests

int main()
{
    using namespace ArchiveTests;
    FReservedArchive reserved;
    FServiceRegistry services;
    FModuleManager manager(services);
    bool passed = false;
    try { passed = Exercise(manager, services, reserved); }
    catch (...) { std::fprintf(stderr, "Unexpected exception in Archive test\n"); }
    if (manager.GetOperationStatus() == EStatus::Pending && !manager.Wait())
        passed = false;
    if (manager.GetOperationStatus() == EStatus::Blocked || !manager.UninstallAll())
    {
        std::fprintf(stderr, "Unable to safely unload Archive\n");
        std::_Exit(EXIT_FAILURE);
    }
    return passed && !services.Count() ? 0 : 1;
}
