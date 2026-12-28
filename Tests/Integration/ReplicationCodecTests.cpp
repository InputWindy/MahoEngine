// Copyright (c) 2026 Maho Engine contributors.
#include <ReplicationFeature/ReplicationSchema.h>
#include <GameplaySchema/GameplayFields.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <type_traits>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using E = EGameplayScalar;
using FVal = FGameplayValue;
using A = EReplicationAudience;
using Q = FReplicationQuantization;
using FBytes = std::vector<std::byte>;
using G = FGameplaySchema;

static_assert(!std::is_copy_assignable_v<FReplicationSchema> && !std::is_move_assignable_v<FReplicationSchema>);

#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr, "Codec line %d: %s\n", __LINE__, #__VA_ARGS__); return false; } } while (false)

struct FInventory
{
    std::int32_t First = 0;
    bool Active = false;
    std::uint64_t LocalOnly = 0;
    std::int32_t Second = 0;
};

bool CrossLayout()
{
    using namespace Maho::GameplayFields;
    const std::vector<TGameplayField<FInventory>> Fields{
        Input<FInventory>("Slots.1", &FInventory::First, 0, 99),
        Input<FInventory>("Active", &FInventory::Active),
        Input<FInventory>("Slots.2", &FInventory::Second),
        Published<FInventory>("LocalOnly", &FInventory::LocalOnly)};
    auto Native = G::Native<FInventory>("Inventory", Fields, true, 3);
    auto NoCreate = G::Native<FInventory>("Inventory", Fields);
    auto Dynamic = G::Dynamic("Inventory", 3, {
        {"Active", E::Bool, FVal::MakeBool(false)}, {"Slots.2", E::Int32, FVal::MakeInt(0)},
        {"Slots.1", E::Int32, FVal::MakeInt(0)}, {"Label", E::Int, FVal::MakeInt(77)}});
    auto Tag = G::Dynamic("Visible", 1, {});
    CHECK(Native && Dynamic && NoCreate && Tag);
    FReplicationSchema Tx, Rx;
    FReplicationDomain Inventory{9, "Public", Native.get(), {{"Slots.2"}, {"Active"}, {"Slots.1"}}};
    const FReplicationDomain Visible{2, "Flag", Tag.get(), {}};
    CHECK(!Tx.Seal() && !Tx.IsSealed() && !Tx.Version());
    CHECK(!Tx.AddDomain({1, "NoCreate", NoCreate.get(), {{"Active"}}}));
    CHECK(!Tx.AddDomain({1, "Readonly", Native.get(), {{"LocalOnly"}}}));
    CHECK(Tx.AddDomain(Inventory) && Tx.AddDomain(Visible) && Tx.Seal());
    Inventory.Component = Dynamic.get();
    Inventory.Frequency = 20;
    Inventory.Priority = 80;
    CHECK(Rx.AddDomain(Visible) && Rx.AddDomain(Inventory) && Rx.Seal());
    CHECK(Tx.Version() && Tx.Version() == Rx.Version() && Tx.IsSealed() && Tx.Seal());
    CHECK(Tx.Indices(9)[0] == 2 && Rx.Indices(9)[0] == 1 && Rx.Indices(404).empty());
    CHECK(!Tx.AddDomain(Visible) && !Tx.AddCommand({1, "Late", 1, {}}));
    FInventory Source{37, true, UINT64_MAX, -2};
    FBytes Wire, Copy, Target(Dynamic->Descriptor().Size);
    CHECK(Tx.Encode(9, &Source, Wire));
    // Stable version and full wire bytes, including the schema/record tag.
    const std::array<unsigned, 17> Expected{1, 41, 169, 130, 155, 222, 131, 248,
        255, 255, 255, 254, 1, 0, 0, 0, 37};
    CHECK(Tx.Version() == 0xc79aad86u && Wire.size() == Expected.size());
    for (std::size_t I = 0; I < Expected.size(); ++I)
        CHECK(std::to_integer<unsigned>(Wire[I]) == Expected[I]);
    Source.LocalOnly = 17;
    CHECK(Tx.Encode(9, &Source, Copy) && Wire == Copy);
    CHECK(Dynamic->Initialize(Target.data()) && Rx.Decode(9, Wire, Target.data()));
    CHECK(Dynamic->Read(Target.data(), 0).AsBool() && Dynamic->Read(Target.data(), 1).AsInt() == -2);
    CHECK(Dynamic->Read(Target.data(), 2).AsInt() == 37 && Dynamic->Read(Target.data(), 3).AsInt() == 77);
    CHECK(Rx.Encode(9, Target.data(), Copy) && Wire == Copy);
    FInventory Returned{1, false, 42, 3};
    CHECK(Tx.Decode(9, Copy, &Returned) && Returned.First == 37 && Returned.Second == -2 &&
        Returned.Active && Returned.LocalOnly == 42);

    // The last field fails native business validation after two valid writes.
    CHECK(Dynamic->Write(Target.data(), 0, FVal::MakeBool(false)));
    CHECK(Dynamic->Write(Target.data(), 1, FVal::MakeInt(85)));
    CHECK(Dynamic->Write(Target.data(), 2, FVal::MakeInt(100)));
    CHECK(Rx.Encode(9, Target.data(), Copy) && !Tx.Decode(9, Copy, &Returned));
    CHECK(Returned.First == 37 && Returned.Second == -2 && Returned.Active && Returned.LocalOnly == 42);
    const auto Before = Target;
    for (std::size_t N = 0; N < Wire.size(); ++N)
        CHECK(!Rx.Decode(9, std::span(Wire).first(N), Target.data()));
    Copy = Wire;
    Copy.push_back(std::byte{});
    CHECK(!Rx.Decode(9, Copy, Target.data()));
    Copy = Wire;
    Copy[12] = std::byte{2};
    CHECK(!Rx.Decode(9, Copy, Target.data()));
    CHECK(Target == Before && !Tx.Encode(9, nullptr, Copy) && !Rx.Decode(9, Wire, nullptr));
    CHECK(!Tx.Encode(3, &Source, Copy) && !Rx.Decode(3, Wire, Target.data()));
    CHECK(Tx.Encode(2, nullptr, Wire) && Wire.size() == 8 && Rx.Decode(2, Wire, nullptr));
    return true;
}

bool Definitions()
{
    auto Make = [](unsigned Version, E Kind = E::Int32, std::vector<std::int32_t> Choices = {0, 5})
    {
        return G::Dynamic("Stats", Version, {{"a", Kind, FVal::MakeInt(0)},
            {"b", E::Int32, FVal::MakeInt(0), true, Choices}, {"e", E::Entity, FVal::MakeInt(0)}});
    };
    auto C = Make(1), New = Make(2), OtherKind = Make(1, E::UInt32), OtherEnum = Make(1, E::Int32, {0, 1});
    CHECK(C && New && OtherKind && OtherEnum);
    FReplicationSchema S;
    const FReplicationDomain D{1, "Stats", C.get(), {{"a"}, {"b"}}};
    FBytes Row(C->Descriptor().Size), Wire;
    CHECK(C->Initialize(Row.data()) && !S.Encode(1, Row.data(), Wire) && !S.Error().empty());
    CHECK(!S.AddDomain({0, "Zero", C.get(), {{"a"}}}));
    CHECK(!S.AddDomain({UINT32_MAX, "Reserved", C.get(), {{"a"}}}));
    CHECK(!S.AddDomain({1, "", C.get(), {{"a"}}}));
    CHECK(!S.AddDomain({1, "Empty", C.get(), {}}));
    CHECK(!S.AddDomain({1, "Unknown", nullptr, {{"a"}}}));
    CHECK(!S.AddDomain({1, "Unknown", C.get(), {{"x"}}}));
    CHECK(!S.AddDomain({1, "Dup", C.get(), {{"a"}, {"a"}}}));
    CHECK(!S.AddDomain({1, "Local", C.get(), {{"e"}}}));
    CHECK(!S.AddDomain({1, "Integer", C.get(), {{"a", Q{0, 1, 8}}}}));
    CHECK(!S.AddDomain({1, "Rate", C.get(), {{"a"}}, A::Owner, 1, INFINITY}));
    CHECK(S.Domains().empty() && S.AddDomain(D));
    CHECK(!S.AddDomain(D) && !S.AddDomain({2, "Other", C.get(), {{"a"}}, A::Owner}));
    CHECK(S.Seal() && S.Encode(1, Row.data(), Wire) && S.Error().empty());
    for (const auto& Variant : std::vector<FReplicationDomain>{
        {1, "Stats", C.get(), {{"b"}, {"a"}}}, {1, "Stats", C.get(), {{"a"}, {"b"}}, A::Owner},
        {1, "Stats", New.get(), D.Fields}, {1, "Stats", OtherKind.get(), D.Fields},
        {1, "Stats", OtherEnum.get(), D.Fields}, {1, "Points", C.get(), D.Fields}})
    {
        FReplicationSchema Different;
        FBytes Dest(Variant.Component->Descriptor().Size);
        CHECK(Variant.Component->Initialize(Dest.data()));
        CHECK(Different.AddDomain(Variant) && Different.Seal() && Different.Version() != S.Version());
        CHECK(!Different.Decode(1, Wire, Dest.data()));
    }
    auto Tag = G::Dynamic("Badge", 1, {});
    FReplicationSchema Split;
    CHECK(Split.AddDomain({1, "Owner", C.get(), {{"a"}}, A::Owner}));
    CHECK(!Split.AddDomain({2, "Same", C.get(), {{"a"}}, A::Owner}));
    CHECK(!Split.AddDomain({2, "Alias", New.get(), {{"b"}}}));
    CHECK(Split.AddDomain({2, "Public", C.get(), {{"a"}}, A::NonOwnerRelevant}));
    CHECK(!Split.AddDomain({3, "Also", C.get(), {{"a"}}}));
    CHECK(!Split.AddDomain({3, "Public", C.get(), {{"b"}}}));
    CHECK(Split.AddDomain({3, "Public", Tag.get(), {}}) && Split.Seal());
    return true;
}

bool Scalars()
{
    const auto Id = FVal::MakeString("FEDCBA98765432100000000000000001");
    auto C = G::Dynamic("All", 1, {
        {"int", E::Int, FVal::MakeInt(INT64_MIN)}, {"signed", E::Int32, FVal::MakeInt(INT32_MIN)},
        {"unsigned", E::UInt32, FVal::MakeInt(UINT32_MAX)}, {"u64", E::UInt64, FVal::MakeString("FFFFFFFFFFFFFFFF")},
        {"entity", E::EntityGuid, Id}, {"asset", E::AssetGuid, Id},
        {"uv", E::Float2, FVal::MakeArray({FVal::MakeInt(1), FVal::MakeDouble(-0.25)})},
        {"color", E::Float4, FVal::MakeArray(FScriptArray(4, FVal::MakeInt(1)))},
        {"scale", E::Number, FVal::MakeDouble(-1.25)}, {"f", E::Float, FVal::MakeDouble(0.125)},
        {"mode", E::Int32, FVal::MakeInt(1), true, {2, 1}}});
    CHECK(C);
    FReplicationDomain D{1, "All", C.get(), {}};
    for (const auto& Field : C->Fields()) D.Fields.push_back({Field.Name});
    FReplicationSchema S;
    CHECK(S.AddDomain(D) && S.Seal());
    FBytes Row(C->Descriptor().Size), Wire, Copy;
    CHECK(C->Initialize(Row.data()) && S.Encode(1, Row.data(), Wire));
    CHECK(Wire.size() == 8 + 8 + 4 + 4 + 8 + 16 + 16 + 8 + 16 + 8 + 4 + 4);
    CHECK(Wire[8] == std::byte{128} && Wire[32] == std::byte{254} && Wire[47] == std::byte{1});
    const auto Initial = Row;
    std::fill(Row.begin(), Row.end(), std::byte{});
    CHECK(C->Write(Row.data(), 10, FVal::MakeInt(2)));
    const auto Before = Row;
    Copy = Wire;
    Copy.back() = std::byte{42};
    CHECK(!S.Decode(1, Copy, Row.data()) && Row == Before);
    Copy = Wire;
    std::fill(Copy.end() - 8, Copy.end() - 4, std::byte{255}); // NaN
    CHECK(!S.Decode(1, Copy, Row.data()) && Row == Before);
    CHECK(S.Decode(1, Wire, Row.data()) && Row == Initial);
    CHECK(S.Encode(1, Row.data(), Copy) && Copy == Wire);
    return true;
}

bool Quantization()
{
    auto C = G::Dynamic("Transform", 1, {
        {"t", E::Number, FVal::MakeDouble(65535)},
        {"p", E::Float3, FVal::MakeArray({FVal::MakeInt(-1), FVal::MakeInt(0), FVal::MakeInt(1)})},
        {"f", E::Float, FVal::MakeDouble(0.1)}});
    CHECK(C);
    FReplicationSchema S;
    for (Q Invalid : {Q{1, 1, 8}, Q{1, 0, 8}, Q{0, 1, 0}, Q{0, 1, 17}, Q{0, INFINITY, 3},
                      Q{NAN, 2, 5}, Q{1, 1.0000001, 16}})
        CHECK(!S.AddDomain({1, "Bad", C.get(), {{"f", Invalid}}}));
    const FReplicationDomain D{1, "Position", C.get(),
        {{"t", Q{0, 65535, 16}}, {"p", Q{-1, 1, 3}}, {"f", Q{0, 0.1, 8}}}};
    CHECK(S.AddDomain(D) && S.Seal());
    FBytes Row(C->Descriptor().Size), Wire, Copy;
    CHECK(C->Initialize(Row.data()) && S.Encode(1, Row.data(), Wire) && Wire.size() == 14);
    CHECK(Wire[8] == std::byte{255} && Wire[9] == std::byte{255} && Wire[10] == std::byte{0} &&
        Wire[11] == std::byte{4} && Wire[12] == std::byte{7} && Wire[13] == std::byte{255});
    CHECK(S.Decode(1, Wire, Row.data()));
    const auto Pos = C->Read(Row.data(), 1);
    CHECK(std::abs((*Pos.TryGetArray())[1].AsDouble() - 1.0 / 7) < 1e-6);
    CHECK(S.Encode(1, Row.data(), Copy) && Copy == Wire);
    Copy[12] = std::byte{8};
    const auto Before = Row;
    CHECK(!S.Decode(1, Copy, Row.data()) && Row == Before);
    CHECK(C->Write(Row.data(), 0, FVal::MakeInt(-1)));
    Copy = Wire;
    CHECK(!S.Encode(1, Row.data(), Copy) && Copy == Wire);
    auto Changed = D;
    Changed.Fields[1].Quantization->Bits = 4;
    FReplicationSchema Other;
    CHECK(Other.AddDomain(Changed) && Other.Seal() && !Other.Decode(1, Wire, Row.data()));
    return true;
}

bool Commands()
{
    FReplicationSchema Tx, Rx;
    CHECK(!Tx.AddCommand({0, "Use", 1, {}}) && !Tx.AddCommand({2, "Use", 0, {}}));
    CHECK(!Tx.AddCommand({1, "Local", 1, {{"e", E::Entity}}}));
    CHECK(!Tx.AddCommand({1, "Duplicate", 1, {{"id", E::Int32}, {"id", E::Float}}}));
    FReplicationCommand Select{3, "Select", 9,
        {{"slot", E::Int32, {}, true, {3, 1}}, {"amount", E::UInt32}, {"point", E::Float2}}};
    const FReplicationCommand Empty{1, "Jump", 1, {}};
    CHECK(Tx.AddCommand(Select) && Tx.AddCommand(Empty));
    CHECK(!Tx.AddCommand({2, "Jump", 1, {}}) && !Tx.AddCommand({1, "Run", 1, {}}));
    std::reverse(Select.Fields.begin(), Select.Fields.end());
    CHECK(Rx.AddCommand(Empty) && Rx.AddCommand(Select));
    CHECK(Tx.Seal() && Rx.Seal() && Tx.Version() == Rx.Version());
    CHECK(Tx.Commands()[0].Id == 1 && Tx.Command(3)->Fields[0].Name == "amount");
    const auto Point = FVal::MakeArray({FVal::MakeInt(4), FVal::MakeDouble(5.25)});
    const auto Map = FVal::MakeMap({{"point", Point}, {"slot", FVal::MakeInt(3)}, {"amount", FVal::MakeInt(12)}});
    FBytes Wire, Copy;
    FVal Decoded;
    CHECK(Tx.EncodeCommand(3, Map, Wire) && Rx.DecodeCommand(3, Wire, Decoded));
    CHECK(Decoded.FindMapValue("slot")->AsInt() == 3 && Decoded.FindMapValue("amount")->AsInt() == 12);
    CHECK(Rx.EncodeCommand(3, Decoded, Copy) && Copy == Wire);
    for (const auto& Bad : {FVal{}, FVal::MakeArray(), FVal::MakeMap({{"slot", FVal::MakeInt(3)}}),
        FVal::MakeMap({{"amount", FVal::MakeInt(1)}, {"point", Point}, {"amount", FVal::MakeInt(1)}}),
        FVal::MakeMap({{"amount", FVal::MakeInt(-1)}, {"point", Point}, {"slot", FVal::MakeInt(3)}}),
        FVal::MakeMap({{"amount", FVal::MakeInt(1)}, {"point", Point}, {"slot", FVal::MakeInt(4)}}),
        FVal::MakeMap({{"amount", FVal::MakeInt(1)}, {"point", FVal::MakeObjectRef({1, 2, 3})}, {"slot", FVal::MakeInt(1)}})})
        CHECK(!Tx.EncodeCommand(3, Bad, Copy) && Copy == Wire);
    Copy.back() = std::byte{9};
    CHECK(!Rx.DecodeCommand(3, Copy, Decoded) && Decoded.FindMapValue("slot")->AsInt() == 3);
    CHECK(!Rx.DecodeCommand(1, Wire, Decoded));
    CHECK(Tx.EncodeCommand(1, FVal::MakeArray(), Wire) && Rx.DecodeCommand(1, Wire, Decoded));
    CHECK(Decoded.TryGetMap() && Decoded.TryGetMap()->empty());
    FReplicationSchema New;
    ++Select.Version;
    CHECK(New.AddCommand(Empty) && New.AddCommand(Select) && New.Seal() && New.Version() != Tx.Version());
    CHECK(!New.DecodeCommand(1, Wire, Decoded));
    return true;
}
} // namespace

int main()
{
    return CrossLayout() && Definitions() && Scalars() && Quantization() && Commands() ? 0 : 1;
}
