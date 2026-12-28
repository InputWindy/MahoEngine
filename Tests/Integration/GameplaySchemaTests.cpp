// Copyright (c) 2026 Maho Engine contributors.
#include <ScriptFeature/GameplaySchema.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <limits>

namespace
{
using namespace Maho;
using EKind = EGameplayScalar;
using FValue = FScriptValue;
using FSchema = FGameplaySchema;

#define CHECK(C) do { if (!(C)) { std::fprintf(stderr, "Gameplay schema failed, line %d: %s\n", __LINE__, #C); return false; } } while (false)

static_assert(!std::is_move_constructible_v<FSchema> && !std::is_copy_constructible_v<FSchema>);

bool TestDefinitions()
{
    const FGameplayField Count{"count", EKind::Int, FValue::MakeInt(0)};
    CHECK(!FSchema::Dynamic("", 1, {Count}));
    CHECK(!FSchema::Dynamic("Counter", 0, {Count}));
    CHECK(!FSchema::Dynamic("Counter", 1, {Count, Count}));
    CHECK(!FSchema::Dynamic("Counter", 1, {{"", EKind::Int, FValue::MakeInt(0)}}));
    CHECK(!FSchema::Dynamic("Counter", 1, {{std::string("a\0b", 3), EKind::Bool, FValue::MakeBool(true)}}));
    CHECK(!FSchema::Dynamic("Counter", 1, {{"value", EKind::Int, {}}}));
    CHECK(!FSchema::Dynamic("Counter", 1, {{"value", EKind::Bool, FValue::MakeInt(0)}}));
    CHECK(!FSchema::Dynamic("Counter", 1, {{"value", EKind::Number, FValue::MakeDouble(INFINITY)}}));
    CHECK(!FSchema::Dynamic("Counter", 1, {{"value", EKind::Float3, FValue::MakeArray()}}));
    std::vector<FGameplayField> Large;
    for (std::size_t I = 0; I <= KChunkBytes / 2 / sizeof(double); ++I)
        Large.push_back({std::to_string(I), EKind::Number, FValue::MakeInt(1)});
    CHECK(!FSchema::Dynamic("Large", 1, std::move(Large)));
    auto Tag = FSchema::Dynamic("Chosen", 1, {});
    CHECK(Tag && Tag->Descriptor().Size == 0 && Tag->Descriptor().Alignment == 1);
    CHECK(Tag->Initialize(nullptr) && Tag->Read(nullptr, 0).IsNull());
    return true;
}

bool TestDynamic()
{
    auto Schema = FSchema::Dynamic("Combat", 9, {
        {"active", EKind::Bool, FValue::MakeBool(true)},
        {"cooldown", EKind::Number, FValue::MakeInt(2)},
        {"owner", EKind::Entity, FValue::MakeInt(0)},
        {"count", EKind::Int, FValue::MakeInt(-4)},
        {"locked", EKind::Bool, FValue::MakeBool(false), false}
    });
    CHECK(Schema && Schema->IsDynamic() && Schema->Name() == "Combat" && Schema->Version() == 9);
    const auto& Desc = Schema->Descriptor();
    CHECK(Desc.Name == Schema->Name() && Desc.TypeId == Schema.get());
    CHECK(Desc.Size % Desc.Alignment == 0 && Desc.Alignment >= alignof(double));
    CHECK(Schema->Fields().size() == 5 && Schema->Fields()[1].Default.IsDouble());
    const auto Other = FSchema::Dynamic("Combat", 9, {Schema->Fields().begin(), Schema->Fields().end()});
    CHECK(Other && Other->Descriptor().TypeId != Desc.TypeId);
    std::vector<std::byte> Rows(2 * Desc.Size, std::byte{0xbc});
    auto* A = Rows.data();
    auto* B = A + Desc.Size;
    CHECK(!Schema->Initialize(nullptr) && Schema->Initialize(A) && Other->Initialize(B));
    CHECK(std::memcmp(A, B, Desc.Size) == 0);
    CHECK(Schema->Read(A, 0).AsBool() && Schema->Read(A, 1).AsDouble() == 2);
    CHECK(Schema->Read(A, 2).AsInt(-1) == 0 && Schema->Read(A, 3).AsInt() == -4);
    CHECK(Schema->Read(A, 5).IsNull() && Schema->Read(nullptr, 1).IsNull());
    const auto Initial = Rows;
    CHECK(!Schema->Write(nullptr, 0, FValue::MakeBool(false)));
    CHECK(!Schema->Write(A, 5, FValue::MakeInt(1)));
    CHECK(!Schema->Write(A, 4, FValue::MakeBool(true)));
    CHECK(!Schema->Write(A, 3, FValue::MakeDouble(2.5)));
    CHECK(!Schema->Write(A, 2, FValue::MakeInt(1)));
    CHECK(!Schema->Write(A, 1, FValue::MakeDouble(std::numeric_limits<double>::quiet_NaN())));
    CHECK(!Schema->Write(A, 1, FValue::MakeInt(std::numeric_limits<std::int64_t>::max())));
    CHECK(!Schema->Write(A, 1, FValue::MakeInt((1LL << 53) + 1)));
    CHECK(Rows == Initial);
    const auto Packed = std::bit_cast<std::int64_t>(FEntity{17, 0x80000000u}.Pack());
    CHECK(Schema->Write(A, 2, FValue::MakeInt(Packed)) && Schema->Read(A, 2).AsInt() == Packed);
    CHECK(Schema->Write(A, 1, FValue::MakeInt(1LL << 56)) && Schema->Read(A, 1).AsDouble() == 0x1p56);
    CHECK(Schema->Write(A, 0, FValue::MakeBool(false)) && !Schema->Read(A, 0).AsBool(true));
    CHECK(std::memcmp(B, Initial.data(), Desc.Size) == 0);
    return true;
}

bool TestScalars()
{
    auto Vec = FValue::MakeArray({FValue::MakeInt(1), FValue::MakeDouble(2.5)});
    const auto Id = FValue::MakeString("FEDCBA98765432100000000000000001");
    auto Schema = FSchema::Dynamic("Target", 1, {
        {"mask", EKind::UInt64, FValue::MakeString("FFFFFFFFFFFFFFFF")},
        {"score", EKind::Int32, FValue::MakeInt(INT32_MIN)},
        {"count", EKind::UInt32, FValue::MakeInt(UINT32_MAX)},
        {"speed", EKind::Float, FValue::MakeDouble(1.25)},
        {"uv", EKind::Float2, Vec},
        {"position", EKind::Float3, FValue::MakeArray({FValue::MakeInt(1), FValue::MakeInt(2), FValue::MakeInt(3)})},
        {"color", EKind::Float4, FValue::MakeArray(std::vector<FValue>(4, FValue::MakeInt(1)))},
        {"asset", EKind::AssetGuid, Id},
        {"object", EKind::EntityGuid, Id}
    });
    CHECK(Schema);
    Vec.TryGetMutableArray()->clear();
    std::vector<std::byte> Row(Schema->Descriptor().Size);
    auto* Data = Row.data();
    CHECK(Schema->Initialize(Data));
    CHECK(Schema->Read(Data, 0).AsString() == "ffffffffffffffff");
    CHECK(Schema->Read(Data, 1).AsInt() == INT32_MIN && Schema->Read(Data, 2).AsInt() == UINT32_MAX);
    CHECK(Schema->Read(Data, 3).AsDouble() == 1.25);
    for (std::size_t I = 4; I <= 6; ++I)
    {
        const auto Result = Schema->Read(Data, I);
        const auto* Items = Result.TryGetArray();
        CHECK(Items && Items->size() == I - 2 && Items->front().AsDouble() == 1);
    }
    CHECK(Schema->Read(Data, 7).AsString() == "fedcba98765432100000000000000001");
    CHECK(Schema->Read(Data, 8).AsString() == "fedcba98765432100000000000000001");
    const auto Initial = Row;
    CHECK(!Schema->Write(Data, 0, FValue::MakeString("000000000000000g")));
    CHECK(!Schema->Write(Data, 1, FValue::MakeInt(INT32_MAX + 1LL)));
    CHECK(!Schema->Write(Data, 2, FValue::MakeInt(-1)));
    CHECK(!Schema->Write(Data, 3, FValue::MakeDouble(1e100)));
    CHECK(!Schema->Write(Data, 3, FValue::MakeInt((1 << 24) + 1)));
    CHECK(!Schema->Write(Data, 4, FValue::MakeArray({FValue::MakeInt(4), FValue::MakeDouble(INFINITY)})));
    CHECK(!Schema->Write(Data, 5, Schema->Read(Data, 6)));
    CHECK(!Schema->Write(Data, 7, FValue::MakeString("bad")));
    CHECK(!Schema->Write(Data, 8, FValue::MakeString("abc0000000000000000000000000000!")));
    CHECK(Row == Initial);
    CHECK(Schema->Write(Data, 0, FValue::MakeString("000000000000000A")));
    CHECK(Schema->Read(Data, 0).AsString() == "000000000000000a");
    return true;
}

struct FHealth
{
    int Current = 40;
    int Max = 80;
};

bool TestNative()
{
    const auto Read = [](const FHealth& H) { return FValue::MakeInt(H.Current); };
    const auto Write = [](FHealth& H, const FValue& V)
    {
        H.Current = static_cast<int>(V.AsInt());
        if (H.Current == -1) throw 1;
        return H.Current >= 0 && H.Current <= H.Max;
    };
    const std::vector<TGameplayField<FHealth>> Fields{
        {{"current", EKind::Int32}, Read, Write},
        {{"max", EKind::Int32}, [](const FHealth& H) { return FValue::MakeInt(H.Max); }},
        {{"reported", EKind::Int32, {}, false}, Read, Write},
        {{"invalid", EKind::Int32}, [](const FHealth&) { return FValue::MakeBool(true); }},
        {{"failure", EKind::Int32}, [](const FHealth&) -> FValue { throw 1; }}
    };
    CHECK(!FSchema::Native<FHealth>("Health", {{{"missing", EKind::Int32}, {}, Write}}));
    auto Schema = FSchema::Native<FHealth>("Health", Fields);
    CHECK(Schema && !Schema->IsDynamic() && Schema->Descriptor().TypeId == TypeToken<FHealth>());
    CHECK(!Schema->Fields()[1].Writable && !Schema->Fields()[2].Writable);
    std::array<std::byte, sizeof(FHealth) + 1> Buffer{};
    auto* Data = Buffer.data() + 1;
    CHECK(!Schema->Initialize(Data));
    auto Creator = FSchema::Native<FHealth>("Health", Fields, true);
    CHECK(Creator && Creator->Initialize(Data));
    CHECK(Schema->Read(Data, 0).AsInt() == 40 && Schema->Read(Data, 1).AsInt() == 80);
    CHECK(Schema->Read(Data, 3).IsNull() && Schema->Read(Data, 4).IsNull());
    CHECK(!Schema->Write(Data, 0, FValue::MakeInt(100)));
    CHECK(!Schema->Write(Data, 0, FValue::MakeInt(-1)));
    CHECK(!Schema->Write(Data, 0, FValue::MakeInt((1LL << 32) + 1)));
    CHECK(!Schema->Write(Data, 1, FValue::MakeInt(2)) && !Schema->Write(Data, 2, FValue::MakeInt(2)));
    CHECK(Schema->Read(Data, 0).AsInt() == 40);
    CHECK(Schema->Write(Data, 0, FValue::MakeInt(33)) && Schema->Read(Data, 0).AsInt() == 33);
    CHECK(Schema->Read(Data, 1).AsInt() == 80);
    return true;
}

#undef CHECK
} // namespace

bool TestGameplaySchema()
{
    return TestDefinitions() && TestDynamic() && TestScalars() && TestNative();
}
