// Copyright (c) 2026 Maho Engine contributors.
#include <Asset/SceneAssetCodec.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <limits>

namespace
{
using namespace Maho;
using FBytes = std::vector<std::byte>;

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "SceneAssetCodec line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

FSceneAsset Door()
{
    FSceneAsset Scene;
    Scene.Guid = {9, 10};
    auto& Root = Scene.Nodes.emplace_back();
    Root.Key = 1;
    Root.Local.Position = {1000000000.125, -42.5, 1.25};
    Root.Local.Rotation = {0, 1, 0, 0};
    Root.Local.Scale = {2, 3, 4};
    Root.Local.Floor = -7;
    Root.HalfExtents = {.125f, .75f, 1.25f};
    Root.Components = {
        {"Logic", 2, {{"Locked", false}, {"Min", std::numeric_limits<std::int64_t>::min()},
                      {"Max", std::numeric_limits<std::int64_t>::max()}, {"Speed", .375},
                      {"Label", std::string("木门\0A", 8)}}},
        {"Art", 1, {{"Mesh", FAssetGuid{2, 3}}, {"Material", FAssetGuid{2, 1}},
                    {"Optional", FAssetGuid{}}}}};
    Root.Roles = {{"Panel", "Art", true}, {"Sound", "", false}};
    for (std::uint64_t Key : {2u, 3u})
    {
        auto& Mount = Scene.Nodes.emplace_back();
        Mount.Key = Key;
        Mount.Parent = 1;
        Mount.Prefab = {1, 9};
    }
    Scene.Bindings = {{{1}, "Panel", {2, 5}}};
    Scene.Overrides = {{{3, 5}, "Art", {"Material", FAssetGuid{2, 2}}},
                       {{3, 5}, "Art", {"Mesh", FAssetGuid{2, 3}}}};
    return Scene;
}

bool RoundTrip()
{
    FSceneAsset Empty;
    Empty.Guid = {0x0102030405060708ull, 0x090a0b0c0d0e0f10ull};
    // Independent v1 fixture, including wire order and the checksum of the first 36 bytes.
    constexpr std::uint8_t Wire[] = {
        'M','C','E','L', 1,0,0,0, 8,7,6,5,4,3,2,1, 16,15,14,13,12,11,10,9,
        0,0,0,0, 0,0,0,0, 0,0,0,0, 0x61,0x17,0x3f,0x64,0xdb,0x3a,0x03,0x9b};
    const auto Expected = std::as_bytes(std::span{Wire});
    FBytes Bytes;
    FSceneAsset Decoded;
    CHECK(SerializeSceneAsset(Empty, Bytes) && std::ranges::equal(Bytes, Expected));
    CHECK(DeserializeSceneAsset(Expected, Decoded) && Decoded == Empty);

    auto Scene = Door();
    FBytes Again;
    CHECK(SerializeSceneAsset(Scene, Bytes) && DeserializeSceneAsset(Bytes, Decoded) && Decoded == Scene);
    CHECK(SerializeSceneAsset(Decoded, Again) && Again == Bytes);
    const std::vector<FAssetGuid> Dependencies{{1, 9}, {2, 1}, {2, 2}, {2, 3}};
    std::vector<FAssetGuid> Collected;
    CHECK(CollectSceneAssetDependencies(Scene, Collected) && Collected == Dependencies);
    std::reverse(Scene.Nodes.begin(), Scene.Nodes.end());
    std::reverse(Scene.Overrides.begin(), Scene.Overrides.end());
    CHECK(CollectSceneAssetDependencies(Scene, Collected) && Collected == Dependencies);
    CHECK(SerializeSceneAsset(Scene, Again) && Again != Bytes);
    CHECK(DeserializeSceneAsset(Again, Decoded) && Decoded == Scene);
    return true;
}

bool Corruption()
{
    const auto Previous = Door();
    FSceneAsset Out = Previous;
    FBytes Bytes;
    CHECK(SerializeSceneAsset(Previous, Bytes));
    const auto Reject = [&](std::span<const std::byte> Invalid)
    {
        return !DeserializeSceneAsset(Invalid, Out) && Out == Previous;
    };
    for (std::size_t I = 0; I < Bytes.size(); ++I)
    {
        CHECK(Reject(std::span(Bytes).first(I)));
        Bytes[I] ^= std::byte{1};
        CHECK(Reject(Bytes));
        Bytes[I] ^= std::byte{1};
    }
    // Recompute the checksum to exercise the parser itself.
    const auto RejectBody = [&](FBytes Body)
    {
        FAssetBinaryWriter(Body).WriteU64(ComputeAssetHash64(Body.data(), Body.size()));
        return Reject(Body);
    };
    Bytes.resize(Bytes.size() - 8);
    for (std::size_t I = 0; I < Bytes.size(); ++I)
    {
        CHECK(RejectBody(FBytes(Bytes.begin(), Bytes.begin() + static_cast<std::ptrdiff_t>(I))));
    }
    Bytes.push_back(std::byte{0});
    CHECK(RejectBody(Bytes));

    FSceneAsset Minimal;
    Minimal.Guid = {1, 0};
    auto& Node = Minimal.Nodes.emplace_back();
    Node.Key = 1;
    Node.Components = {{"C", 1, {{"F", true}}}};
    Node.Roles = {{"R", "", true}};
    Minimal.Bindings = {{{1}, "R", {1}}};
    CHECK(SerializeSceneAsset(Minimal, Bytes));
    Bytes.resize(Bytes.size() - 8);
    const auto InvalidAt = [&](std::size_t Offset, std::uint8_t Value)
    {
        if (Offset >= Bytes.size() || Bytes[Offset] == std::byte{Value}) { return false; }
        auto Bad = Bytes;
        Bad[Offset] = std::byte{Value};
        return RejectBody(std::move(Bad));
    };
    CHECK(InvalidAt(0, 0) && InvalidAt(4, 2) && InvalidAt(8, 0)); // magic, version, GUID
    CHECK(InvalidAt(27, 255) && InvalidAt(28, 0)); // node count, key
    CHECK(InvalidAt(131, 255) && InvalidAt(135, 255)); // component count, name length
    CHECK(InvalidAt(137, 0) && InvalidAt(144, 255)); // version, field count
    CHECK(InvalidAt(150, 255) && InvalidAt(151, 2)); // value tag, bool
    CHECK(InvalidAt(165, 2) && InvalidAt(173, 255) && InvalidAt(174, 0)); // required, path count, key
    Bytes[66] = std::byte{0xf0};
    Bytes[67] = std::byte{0x7f}; // +infinity in Position[0]
    CHECK(RejectBody(Bytes));
    CHECK(SerializeSceneAsset(Minimal, Bytes) && DeserializeSceneAsset(Bytes, Out) && Out == Minimal);
    return true;
}

bool InvalidInputs()
{
    const FBytes Previous{std::byte{17}, std::byte{18}};
    auto Out = Previous;
    const auto Reject = [&](auto Edit)
    {
        auto Scene = Door();
        Edit(Scene);
        return !SerializeSceneAsset(Scene, Out) && Out == Previous;
    };
    CHECK(Reject([](auto& S) { S.Guid = {}; }));
    CHECK(Reject([](auto& S) { S.Nodes.back().Key = 0; }));
    CHECK(Reject([](auto& S) { S.Nodes[0].Local.Scale[2] = std::numeric_limits<float>::infinity(); }));
    CHECK(Reject([](auto& S) { S.Nodes[0].Components[0].Version = 0; }));
    CHECK(Reject([](auto& S) { S.Nodes[0].Roles[0].Name.clear(); }));
    CHECK(Reject([](auto& S) { S.Bindings[0].Source.clear(); }));
    CHECK(Reject([](auto& S) { S.Bindings[0].Target.resize(257, 1); }));
    CHECK(Reject([](auto& S) { S.Overrides[0].Target[0] = 0; }));
    CHECK(Reject([](auto& S) { S.Overrides[0].Type.assign(1025, 'T'); }));
    CHECK(Reject([](auto& S) { S.Overrides[0].Field.Value = std::string((1u << 20) + 1, 'A'); }));
    CHECK(Reject([](auto& S) { S.Overrides[0].Field.Value = std::numeric_limits<double>::quiet_NaN(); }));
    CHECK(!BuildSceneAssetFileImage(Door(), "", Out) && Out == Previous);

    FSceneAsset Many;
    Many.Guid = {3, 42};
    for (std::uint32_t I = 1; I <= KAssetMaxDependencies + 1; ++I)
    {
        auto& Node = Many.Nodes.emplace_back();
        Node.Key = I;
        Node.Prefab = {0, I};
    }
    std::vector<FAssetGuid> Dependencies{Many.Guid};
    CHECK(!CollectSceneAssetDependencies(Many, Dependencies));
    CHECK(Dependencies.size() == 1 && Dependencies.front() == Many.Guid);
    CHECK(!BuildSceneAssetFileImage(Many, "/Content/Large.masset", Out) && Out == Previous);
    Many.Nodes.pop_back();
    CHECK(CollectSceneAssetDependencies(Many, Dependencies) && Dependencies.size() == KAssetMaxDependencies);
    return true;
}

// Simulate the resident view after AssetIO has read and verified both chunks.
struct FResident final : IAssetObject
{
    FAssetHeader Header;
    std::vector<FAssetChunkData> Chunks;
    FAssetGuid GetGuid() const noexcept override { return Header.Guid; }
    EAssetType GetAssetType() const noexcept override { return Header.AssetType; }
    std::uint64_t GetMemoryFootprintBytes() const noexcept override { return 0; }
    const FAssetHeader& GetHeader() const noexcept override { return Header; }
    std::span<const FAssetChunkData> GetResidentChunks() const noexcept override { return Chunks; }
    const FAssetChunkData* FindChunk(EAssetChunkKind Kind, std::uint16_t Level) const noexcept override
    {
        for (const auto& C : Chunks) { if (C.Kind == Kind && C.LevelIndex == Level) { return &C; } }
        return nullptr;
    }
};

bool FileImage()
{
    auto Scene = Door();
    FBytes Image;
    FResident Object;
    auto& H = Object.Header;
    CHECK(BuildSceneAssetFileImage(Scene, "/Content/Door.masset", Image));
    CHECK(ParseAssetHeader(Image, H, Image.size()) && H.Guid == Scene.Guid && H.Chunks.size() == 2);
    CHECK(H.AssetType == EAssetType::WorldCell && H.VirtualPath == "/Content/Door.masset");
    CHECK(H.Dependencies.size() == 4 && H.SchemaVersion == 1);
    for (const auto& Desc : H.Chunks)
    {
        CHECK(Desc.Compression == EAssetCompressionType::None && Desc.CompressedSize == Desc.UncompressedSize);
        const auto Data = std::span(Image).subspan(static_cast<std::size_t>(Desc.FileOffset),
            static_cast<std::size_t>(Desc.UncompressedSize));
        CHECK(Desc.ContentHash64 == ComputeAssetHash64(Data.data(), Data.size()));
        Object.Chunks.push_back({Desc.Kind, Desc.LevelIndex, {Data.begin(), Data.end()}});
    }
    FSceneAsset Decoded;
    CHECK(ReadSceneAsset(Object, Decoded) && Decoded == Scene);
    const auto Reject = [&](auto Edit)
    {
        auto Invalid = Object;
        Edit(Invalid);
        return !ReadSceneAsset(Invalid, Decoded) && Decoded == Scene;
    };
    CHECK(Reject([](auto& O) { O.Header.AssetType = EAssetType::DataAsset; }));
    CHECK(Reject([](auto& O) { O.Header.Guid.Low++; }));
    CHECK(Reject([](auto& O) { O.Header.SchemaVersion++; }));
    CHECK(Reject([](auto& O) { O.Header.TypeTag.clear(); }));
    CHECK(Reject([](auto& O) { O.Header.Dependencies.pop_back(); }));
    CHECK(Reject([](auto& O) { O.Header.Chunks.push_back(O.Header.Chunks[1]); }));
    CHECK(Reject([](auto& O) { O.Header.Chunks[0] = O.Header.Chunks[1]; }));
    CHECK(Reject([](auto& O) { O.Header.Chunks[0].LevelIndex = 1; }));
    CHECK(Reject([](auto& O) { O.Header.Chunks[1].UncompressedSize++; }));
    CHECK(Reject([](auto& O) { O.Chunks[0].Bytes[0] = std::byte{1}; }));
    CHECK(Reject([](auto& O) { O.Chunks[0].Bytes[4] ^= std::byte{1}; }));
    CHECK(Reject([](auto& O) { O.Chunks[0].Bytes.push_back(std::byte{0}); O.Header.Chunks[0].UncompressedSize++; }));
    CHECK(Reject([](auto& O) { O.Chunks[1].Bytes.pop_back(); }));
    CHECK(Reject([](auto& O) { O.Chunks.pop_back(); }));
    std::reverse(H.Chunks.begin(), H.Chunks.end());
    CHECK(ReadSceneAsset(Object, Decoded) && Decoded == Scene);
    return true;
}

bool Stress()
{
    FSceneAsset Scene;
    Scene.Guid = {17, 50};
    Scene.Nodes.resize(65'536);
    std::uint64_t Key = 0;
    for (auto& Node : Scene.Nodes)
    {
        Node.Key = ++Key;
        Node.Prefab = {5, Key % 16};
        Node.Local.Position[0] = static_cast<double>(Key) / 128.0;
    }
    using FClock = std::chrono::steady_clock;
    using FMillis = std::chrono::duration<double, std::milli>;
    FBytes Bytes;
    FSceneAsset Decoded;
    std::vector<FAssetGuid> Dependencies;
    const auto Start = FClock::now();
    CHECK(SerializeSceneAsset(Scene, Bytes));
    const auto Encoded = FClock::now();
    CHECK(DeserializeSceneAsset(Bytes, Decoded));
    const auto End = FClock::now();
    CHECK(Decoded == Scene && Bytes.size() == 44u + Scene.Nodes.size() * 108u);
    CHECK(CollectSceneAssetDependencies(Decoded, Dependencies) && Dependencies.size() == 16);
    std::printf("Scene codec: %zu nodes, %zu bytes, encode %.3f ms, decode %.3f ms\n",
        Scene.Nodes.size(), Bytes.size(), FMillis(Encoded - Start).count(), FMillis(End - Encoded).count());
    return true;
}
} // namespace

int main()
{
    return RoundTrip() && Corruption() && InvalidInputs() && FileImage() && Stress() ? 0 : 1;
}
