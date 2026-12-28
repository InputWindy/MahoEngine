// Copyright (c) 2026 Maho Engine contributors.
#include <ReplicationFeature/ReplicationSchema.h>

#include <Asset/AssetTypes.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace Maho::Gameplay
{
namespace
{
using E = EGameplayScalar;
using V = FGameplayValue;
using FBytes = std::vector<std::byte>;
using FInput = std::span<const std::byte>;
using FRange = std::optional<FReplicationQuantization>;
constexpr std::size_t TagBytes = 8;

static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);

bool ValidName(std::string_view Name)
{
    return !Name.empty() && Name.find('\0') == std::string_view::npos;
}

template<class T>
auto Locate(const std::vector<T>& Items, std::uint32_t Id)
{
    return std::lower_bound(Items.begin(), Items.end(), Id,
        [](const T& Item, std::uint32_t Key) { return Item.Id < Key; });
}

// Network byte order. Widths come solely from the validated local layout.
// Readers check the exact total size and tag before reading any fields.
void Put(FBytes& Out, std::uint64_t Value, unsigned Width)
{
    while (Width) Out.push_back(static_cast<std::byte>((Value >> (8 * --Width)) & 255));
}

std::uint64_t Take(FInput& In, unsigned Width)
{
    std::uint64_t Result = 0;
    for (auto Byte : In.first(Width)) Result = (Result << 8) | std::to_integer<unsigned>(Byte);
    In = In.subspan(Width);
    return Result;
}

void NameBytes(FBytes& Out, std::string_view Name)
{
    Put(Out, Name.size(), 8);
    for (unsigned char C : Name) Out.push_back(static_cast<std::byte>(C));
}

std::uint64_t Tag(const FBytes& Description)
{
    return ComputeAssetHash64(Description.data(), Description.size());
}

// Stable wire codes independent of enum ordinals. Fixed arrays are named
// leaves in FGameplaySchema. Only the vector kinds contain multiple lanes.
struct FFormat
{
    unsigned Code, Width, Lanes;
};

FFormat Format(E Kind)
{
    switch (Kind)
    {
    case E::Bool:       return {1, 1, 1};
    case E::Int:        return {2, 8, 1};
    case E::Int32:      return {3, 4, 1};
    case E::UInt32:     return {4, 4, 1};
    case E::UInt64:     return {5, 8, 1};
    case E::Number:     return {6, 8, 1};
    case E::Float:      return {7, 4, 1};
    case E::Float2:     return {8, 4, 2};
    case E::Float3:     return {9, 4, 3};
    case E::Float4:     return {10, 4, 4};
    case E::EntityGuid: return {11, 16, 1};
    case E::AssetGuid:  return {12, 16, 1};
    case E::Entity:     return {13, 12, 1};
    default:            return {};
    }
}

unsigned Levels(const FReplicationQuantization& Q) { return (1u << Q.Bits) - 1; }
unsigned Width(const FReplicationQuantization& Q) { return Q.Bits <= 8 ? 1 : 2; }

template<class T>
bool Normalize(FReplicationQuantization& Q)
{
    if (!Q.Bits || Q.Bits > 16 || !std::isfinite(Q.Min) || !std::isfinite(Q.Max) ||
        std::abs(Q.Min) > std::numeric_limits<T>::max() || std::abs(Q.Max) > std::numeric_limits<T>::max())
        return false;
    // Use the same endpoint precision as FGameplaySchema. A decoded endpoint
    // must be encodable again, and adjacent codes need distinct storage values.
    const T Low = static_cast<T>(Q.Min), High = static_cast<T>(Q.Max);
    Q.Min = Low == 0 ? 0 : Low;
    Q.Max = High == 0 ? 0 : High;
    const double Step = (Q.Max - Q.Min) / Levels(Q);
    return Low < High && std::isfinite(Step) &&
        Step >= std::max(std::nextafter(Low, High) - Q.Min, Q.Max - std::nextafter(High, Low));
}

bool ValidObject(FReplicationObject Id)
{
    if (!Id.Object) return !Id.Generation;
    return Id.Object >= (std::uint64_t{1} << 63) ? Id.Generation == 1 : Id.Generation != 0;
}

bool TakeObject(FInput& Bytes, FReplicationObject& Out)
{
    const auto Object = Take(Bytes, 8);
    const auto Generation = static_cast<std::uint32_t>(Take(Bytes, 4));
    if (!ValidObject({Object, Generation})) return false;
    Out = {Object, Generation};
    return true;
}

std::size_t Describe(FBytes& Out, const FGameplayField& Field, const FRange& Range = {},
    EReplicationReference Reference = EReplicationReference::None)
{
    const auto F = Format(Field.Kind);
    NameBytes(Out, Field.Name);
    Put(Out, Reference == EReplicationReference::Parent ? 14 : F.Code, 1);
    Put(Out, Field.Choices.size(), 8);
    for (auto Choice : Field.Choices) Put(Out, static_cast<std::uint32_t>(Choice), 4);
    Put(Out, Range ? Range->Bits : 0, 1);
    if (!Range) return F.Width * F.Lanes;
    Put(Out, std::bit_cast<std::uint64_t>(Range->Min), 8);
    Put(Out, std::bit_cast<std::uint64_t>(Range->Max), 8);
    return Width(*Range) * F.Lanes;
}

// Inputs are canonical values returned by FGameplaySchema::Read. Native getters
// can still report invalid enum members. Reject them on the publishing side too.
bool WriteValue(FBytes& Out, const FGameplayField& Field, const V& Value, const FRange& Range = {})
{
    if (Value.IsNull()) return false;
    if (!Field.Choices.empty() &&
        !std::binary_search(Field.Choices.begin(), Field.Choices.end(), Value.AsInt())) return false;
    const auto F = Format(Field.Kind);
    switch (Field.Kind)
    {
    case E::Bool: Put(Out, Value.AsBool(), 1); return true;
    case E::Int:
    case E::Int32:
    case E::UInt32: Put(Out, static_cast<std::uint64_t>(Value.AsInt()), F.Width); return true;
    case E::UInt64:
    case E::EntityGuid:
    case E::AssetGuid:
    {
        // Canonical lowercase hex, most significant digit first.
        const auto Text = Value.AsString();
        if (Text.size() != F.Width * 2) return false;
        const auto Digit = [](char C) { return C <= '9' ? C - '0' : C - 'a' + 10; };
        for (unsigned I = 0; I < F.Width; ++I)
            Out.push_back(static_cast<std::byte>(Digit(Text[2 * I]) * 16 + Digit(Text[2 * I + 1])));
        return true;
    }
    default: break;
    }
    for (unsigned Lane = 0; Lane < F.Lanes; ++Lane)
    {
        const auto X = (F.Lanes == 1 ? Value : (*Value.TryGetArray())[Lane]).AsDouble();
        if (Range)
        {
            const auto& Q = *Range;
            if (X < Q.Min || X > Q.Max) return false;
            const auto Code = std::round((X - Q.Min) / (Q.Max - Q.Min) * Levels(Q));
            Put(Out, static_cast<unsigned>(Code), Width(Q));
        }
        else if (F.Width == 4) Put(Out, std::bit_cast<std::uint32_t>(static_cast<float>(X)), 4);
        else Put(Out, std::bit_cast<std::uint64_t>(X), 8);
    }
    return true;
}

V ReadValue(FInput& In, E Kind, const FRange& Range = {})
{
    const auto F = Format(Kind);
    switch (Kind)
    {
    case E::Bool:
    {
        auto Flag = Take(In, 1);
        return Flag <= 1 ? V::MakeBool(Flag != 0) : V{};
    }
    case E::Int: return V::MakeInt(static_cast<std::int64_t>(Take(In, 8)));
    case E::Int32: return V::MakeInt(static_cast<std::int32_t>(Take(In, 4)));
    case E::UInt32: return V::MakeInt(static_cast<std::int64_t>(Take(In, 4)));
    case E::UInt64:
    case E::EntityGuid:
    case E::AssetGuid:
    {
        constexpr char Digits[] = "0123456789abcdef";
        std::string Text;
        Text.reserve(F.Width * 2);
        for (auto Byte : In.first(F.Width))
        {
            auto N = std::to_integer<unsigned>(Byte);
            Text.push_back(Digits[N >> 4]);
            Text.push_back(Digits[N & 15]);
        }
        In = In.subspan(F.Width);
        return V::MakeString(std::move(Text));
    }
    default: break;
    }
    FScriptArray Items;
    if (F.Lanes > 1) Items.reserve(F.Lanes);
    for (unsigned Lane = 0; Lane < F.Lanes; ++Lane)
    {
        double X;
        if (Range)
        {
            const auto& Q = *Range;
            const auto Code = static_cast<unsigned>(Take(In, Width(Q)));
            if (Code > Levels(Q)) return {};
            X = Code == Levels(Q) ? Q.Max :
                std::fma(Q.Max - Q.Min, static_cast<double>(Code) / Levels(Q), Q.Min);
        }
        else if (F.Width == 4) X = std::bit_cast<float>(static_cast<std::uint32_t>(Take(In, 4)));
        else X = std::bit_cast<double>(Take(In, 8));
        if (!std::isfinite(X)) return {};
        if (F.Lanes == 1) return V::MakeDouble(X);
        Items.push_back(V::MakeDouble(X));
    }
    return V::MakeArray(std::move(Items));
}

// Command inputs are mandatory. The scratch row still needs an initializer
// for every slot so that it can use the normal gameplay type conversions.
V Initial(const FGameplayField& Field)
{
    const auto F = Format(Field.Kind);
    if (Field.Kind == E::Bool) return V::MakeBool(false);
    if (Field.Kind == E::UInt64 || Field.Kind == E::EntityGuid || Field.Kind == E::AssetGuid)
        return V::MakeString(std::string(F.Width * 2, '0'));
    if (F.Lanes > 1) return V::MakeArray(FScriptArray(F.Lanes, V::MakeInt(0)));
    return V::MakeInt(Field.Choices.empty() ? 0 : Field.Choices.front());
}
} // namespace

const FReplicationDomain* FReplicationSchema::Domain(std::uint32_t Id) const noexcept
{
    auto It = Locate(Projections, Id);
    return It != Projections.end() && It->Id == Id ? &*It : nullptr;
}

const FReplicationCommand* FReplicationSchema::Command(std::uint32_t Id) const noexcept
{
    auto It = Locate(Actions, Id);
    return It != Actions.end() && It->Id == Id ? &*It : nullptr;
}

std::span<const std::size_t> FReplicationSchema::Indices(std::uint32_t Id) const noexcept
{
    if (const auto* D = Domain(Id)) return Layouts[D - Projections.data()].Fields;
    return {};
}

bool FReplicationSchema::AddDomain(FReplicationDomain D) noexcept
{
    LastError = {};
    if (IsSealed()) return Fail("replication schema is sealed");
    if (!D.Id || D.Id == UINT32_MAX || Domain(D.Id) || !ValidName(D.Name) || !D.Component ||
        !std::isfinite(D.Frequency) || D.Frequency < 0)
        return Fail("invalid or duplicate domain");
    using A = EReplicationAudience;
    if (D.Audience != A::Relevant && D.Audience != A::Owner && D.Audience != A::NonOwnerRelevant)
        return Fail("invalid audience");
    const auto& C = *D.Component;
    if (D.Fields.empty() != (C.Descriptor().Size == 0) || D.Fields.size() > C.Fields().size())
        return Fail("only tags have an empty projection");
    for (const auto& Other : Projections)
    {
        if (D.Component == Other.Component && D.Name == Other.Name)
            return Fail("duplicate domain name on component");
        if (D.Component != Other.Component && (C.Name() == Other.Component->Name() ||
            C.Descriptor().TypeId == Other.Component->Descriptor().TypeId))
            return Fail("ambiguous component identity");
    }
    try
    {
        FBytes Row(C.Descriptor().Size);
        if (!C.Initialize(Row.data())) return Fail("component cannot be initialized");
        FLayout Layout;
        Layout.Size = TagBytes;
        FBytes Description;
        Put(Description, D.Id, 4);
        NameBytes(Description, D.Name);
        Put(Description, D.Audience == A::Relevant ? 1 : D.Audience == A::Owner ? 2 : 3, 1);
        NameBytes(Description, C.Name());
        Put(Description, C.Version(), 4);
        bool HasEntity = false;
        std::optional<std::size_t> Parent;
        for (auto& Selection : D.Fields)
        {
            const auto Fields = C.Fields();
            const auto It = std::ranges::find(Fields, Selection.Name, &FGameplayField::Name);
            if (It == Fields.end() || !It->Writable || !Format(It->Kind).Code)
                return Fail("unknown, read-only or nonportable component field");
            const auto Index = static_cast<std::size_t>(It - Fields.begin());
            using Ref = EReplicationReference;
            if (It->Kind == E::Entity)
            {
                if ((Selection.Reference != Ref::Entity && Selection.Reference != Ref::Parent) ||
                    D.Frequency || C.Read(Row.data(), Index).AsInt(-1) != 0)
                    return Fail("entity references require explicit mode, a null default and full-rate sampling");
                HasEntity = true;
                Layout.ReferenceOffsets.emplace_back(Index, Layout.Size);
                if (Selection.Reference == Ref::Parent)
                {
                    if (Parent || HasParent() || D.Audience != A::Relevant)
                        return Fail("only one relevant parent field is allowed");
                    Parent = Index;
                }
            }
            else if (Selection.Reference != Ref::None) return Fail("a reference must be an Entity field");
            if (std::ranges::find(Layout.Fields, Index) != Layout.Fields.end())
                return Fail("duplicate field in domain");
            for (const auto& Other : Projections)
            {
                if (Other.Component != D.Component || (Other.Audience != D.Audience &&
                    Other.Audience != A::Relevant && D.Audience != A::Relevant)) continue;
                if (std::ranges::find(Other.Fields, Selection.Name, &FReplicationField::Name) != Other.Fields.end())
                    return Fail("field has overlapping audiences");
            }
            if (!C.Write(Row.data(), Index, C.Read(Row.data(), Index)))
                return Fail("field cannot restore its initial value");
            if (auto& Q = Selection.Quantization)
            {
                const auto K = It->Kind;
                const bool IsFloat = K == E::Float || K == E::Float2 || K == E::Float3 || K == E::Float4;
                if (!(K == E::Number ? Normalize<double>(*Q) : IsFloat && Normalize<float>(*Q)))
                    return Fail("invalid quantization");
            }
            Layout.Size += Describe(Description, *It, Selection.Quantization, Selection.Reference);
            Layout.Fields.push_back(Index);
        }
        Layout.Tag = Tag(Description);
        std::ranges::sort(Layout.ReferenceOffsets);
        if ((Parent || HasParent()) && (D.Id == UINT32_MAX - 1 || Domain(UINT32_MAX - 1)))
            return Fail("domain reserved for subobject root membership");
        const auto Position = Locate(Projections, D.Id) - Projections.begin();
        Layouts.reserve(Layouts.size() + 1);
        Projections.insert(Projections.begin() + Position, std::move(D));
        Layouts.insert(Layouts.begin() + Position, std::move(Layout));
        References |= HasEntity;
        if (Parent)
        {
            ParentDomain = Projections[Position].Id;
            ParentIndex = *Parent;
        }
        return true;
    }
    catch (...) { return Fail("domain allocation failed"); }
}

bool FReplicationSchema::AddCommand(FReplicationCommand C) noexcept
{
    LastError = {};
    if (IsSealed()) return Fail("replication schema is sealed");
    if (C.Direction > EReplicationDirection::AuthorityToObserver || !C.Id || !C.Version || !ValidName(C.Name) || Command(C.Id) ||
        std::ranges::find(Actions, C.Name, &FReplicationCommand::Name) != Actions.end())
        return Fail("invalid or duplicate command");
    try
    {
        std::ranges::sort(C.Fields, {}, &FGameplayField::Name);
        for (auto& Field : C.Fields)
        {
            if (!Field.Writable || !Format(Field.Kind).Code || Field.Kind == E::Entity)
                return Fail("read-only or nonportable command parameter");
            if (Field.Default.IsNull()) Field.Default = Initial(Field);
        }
        FParameters P;
        P.Schema = FGameplaySchema::Dynamic(C.Name, C.Version, std::move(C.Fields));
        if (!P.Schema) return Fail("invalid command fields or storage size");
        C.Fields.assign(P.Schema->Fields().begin(), P.Schema->Fields().end());
        FBytes Description;
        Put(Description, C.Id, 4);
        NameBytes(Description, C.Name);
        Put(Description, C.Version, 4);
        if (C.Direction != EReplicationDirection::OwnerToAuthority)
        {
            Put(Description, 0, 4); // zero-length field name is reserved
            Put(Description, static_cast<std::uint8_t>(C.Direction), 1);
        }
        P.Size = TagBytes;
        for (const auto& Field : C.Fields) P.Size += Describe(Description, Field);
        P.Tag = Tag(Description);
        const auto Position = Locate(Actions, C.Id) - Actions.begin();
        Parameters.reserve(Parameters.size() + 1);
        Actions.insert(Actions.begin() + Position, std::move(C));
        Parameters.insert(Parameters.begin() + Position, std::move(P));
        return true;
    }
    catch (...) { return Fail("command allocation failed"); }
}

bool FReplicationSchema::Seal() noexcept
{
    LastError = {};
    if (IsSealed()) return true;
    if (Projections.empty() && Actions.empty()) return Fail("empty replication schema");
    try
    {
        FBytes Description;
        NameBytes(Description, "Maho.Replication.1");
        Put(Description, Layouts.size(), 8);
        for (const auto& L : Layouts) Put(Description, L.Tag, 8);
        Put(Description, Parameters.size(), 8);
        for (const auto& P : Parameters) Put(Description, P.Tag, 8);
        const auto Whole = Tag(Description);
        // Bind every payload to the entire schema, its record kind and layout.
        // Reuse the capacity of the description so no further allocation occurs.
        Description.clear();
        Put(Description, Whole, 8);
        auto Bind = [&](auto& Records, unsigned Kind)
        {
            for (auto& R : Records)
            {
                Description.resize(8);
                Put(Description, Kind, 1);
                Put(Description, R.Tag, 8);
                R.Tag = Tag(Description);
            }
        };
        Bind(Layouts, 1);
        Bind(Parameters, 2);
        Contract = static_cast<std::uint32_t>(Whole ^ (Whole >> 32));
        if (!Contract) Contract = 1;
        return true;
    }
    catch (...) { return Fail("schema allocation failed"); }
}

bool FReplicationSchema::ReadReference(std::uint32_t Id, FInput Bytes,
    std::size_t Field, FReplicationObject& Out) const noexcept
{
    const auto* D = Domain(Id);
    if (!IsSealed() || !D) return false;
    const auto& L = Layouts[D - Projections.data()];
    if (Bytes.size() != L.Size || Take(Bytes, TagBytes) != L.Tag) return false;
    const auto It = std::ranges::lower_bound(L.ReferenceOffsets, std::pair{Field, std::size_t{0}});
    if (It == L.ReferenceOffsets.end() || It->first != Field) return false;
    Bytes = Bytes.subspan(It->second - TagBytes);
    return TakeObject(Bytes, Out);
}

bool FReplicationSchema::Encode(std::uint32_t Id, const void* Row, FBytes& Out,
    const FIdentify& Identify) const noexcept
{
    LastError = {};
    const auto* D = Domain(Id);
    if (!IsSealed() || !D || (!Row && D->Component->Descriptor().Size)) return Fail("invalid domain or row");
    const auto& L = Layouts[D - Projections.data()];
    try
    {
        FBytes Bytes;
        Bytes.reserve(L.Size);
        Put(Bytes, L.Tag, TagBytes);
        for (std::size_t I = 0; I < L.Fields.size(); ++I)
        {
            const auto Field = L.Fields[I];
            const auto Value = D->Component->Read(Row, Field);
            if (D->Fields[I].Reference != EReplicationReference::None)
            {
                if (!Value.IsInt() || (Value.AsInt() && !Identify)) return Fail("missing entity mapping");
                FReplicationObject Object;
                if (Value.AsInt()) Object = Identify(FEntity::Unpack(static_cast<std::uint64_t>(Value.AsInt())));
                if (!ValidObject(Object) ||
                    (D->Fields[I].Reference == EReplicationReference::Parent && Value.AsInt() && !Object.Object))
                    return Fail("invalid or inaccessible parent or entity identity");
                Put(Bytes, Object.Object, 8);
                Put(Bytes, Object.Generation, 4);
                continue;
            }
            if (!WriteValue(Bytes, D->Component->Fields()[Field], Value, D->Fields[I].Quantization))
                return Fail("unreadable or out-of-range field");
        }
        Out.swap(Bytes);
        return true;
    }
    catch (...) { return Fail("domain encoding failed"); }
}

bool FReplicationSchema::Decode(std::uint32_t Id, FInput Bytes, void* Row, const FResolve& Resolve) const noexcept
{
    return ReadDomain(Id, Bytes, Row, &Resolve);
}

bool FReplicationSchema::ValidatePayload(std::uint32_t Id, FInput Bytes) const noexcept
{
    return ReadDomain(Id, Bytes, nullptr, nullptr);
}

bool FReplicationSchema::ReadDomain(std::uint32_t Id, FInput Bytes, void* Row, const FResolve* Resolve) const noexcept
{
    LastError = {};
    const auto* D = Domain(Id);
    if (!IsSealed() || !D || (Resolve && !Row && D->Component->Descriptor().Size)) return Fail("invalid domain or row");
    const auto& L = Layouts[D - Projections.data()];
    if (Bytes.size() != L.Size || Take(Bytes, TagBytes) != L.Tag) return Fail("domain layout mismatch");
    try
    {
        FBytes Staged(Resolve ? D->Component->Descriptor().Size : 0);
        if (!Staged.empty()) std::memcpy(Staged.data(), Row, Staged.size());
        for (std::size_t I = 0; I < L.Fields.size(); ++I)
        {
            const auto Field = L.Fields[I];
            V Value;
            if (D->Fields[I].Reference != EReplicationReference::None)
            {
                FReplicationObject Object;
                if (!TakeObject(Bytes, Object)) return Fail("malformed entity identity");
                if (!Resolve) continue;
                if (Object.Object && !*Resolve) return Fail("missing entity mapping");
                const FEntity Target = Object.Object ? (*Resolve)(Object) : FEntity{};
                if (Object.Object && D->Fields[I].Reference == EReplicationReference::Parent && !Target.IsValid())
                    return Fail("missing subobject parent");
                Value = V::MakeInt(static_cast<std::int64_t>(Target.Pack()));
            }
            else Value = ReadValue(Bytes, D->Component->Fields()[Field].Kind, D->Fields[I].Quantization);
            if (!Resolve)
            {
                const auto& Choices = D->Component->Fields()[Field].Choices;
                if (Value.IsNull() || (!Choices.empty() &&
                    !std::binary_search(Choices.begin(), Choices.end(), Value.AsInt())))
                    return Fail("invalid domain value");
            }
            else if (!D->Component->Write(Staged.data(), Field, Value)) return Fail("invalid domain value");
        }
        if (!Staged.empty()) std::memcpy(Row, Staged.data(), Staged.size());
        return true;
    }
    catch (...) { return Fail("domain decoding failed"); }
}

bool FReplicationSchema::EncodeCommand(std::uint32_t Id, const V& Map, FBytes& Out) const noexcept
{
    LastError = {};
    const auto* C = Command(Id);
    if (!IsSealed() || !C) return Fail("invalid command");
    const auto* Entries = Map.TryGetMap();
    if (Entries ? Entries->size() != C->Fields.size() :
        !C->Fields.empty() || !Map.TryGetArray() || !Map.TryGetArray()->empty())
        return Fail("command argument list mismatch");
    const auto& P = Parameters[C - Actions.data()];
    try
    {
        FBytes Row(P.Schema->Descriptor().Size), Bytes;
        if (!P.Schema->Initialize(Row.data())) return Fail("command initialization failed");
        Bytes.reserve(P.Size);
        Put(Bytes, P.Tag, TagBytes);
        for (std::size_t I = 0; I < C->Fields.size(); ++I)
        {
            const auto& Field = C->Fields[I];
            const auto* Input = Map.FindMapValue(Field.Name);
            if (!Input || !P.Schema->Write(Row.data(), I, *Input) ||
                !WriteValue(Bytes, Field, P.Schema->Read(Row.data(), I)))
                return Fail("missing or invalid command argument");
        }
        Out.swap(Bytes);
        return true;
    }
    catch (...) { return Fail("command encoding failed"); }
}

bool FReplicationSchema::DecodeCommand(std::uint32_t Id, FInput Bytes, V& OutMap) const noexcept
{
    LastError = {};
    const auto* C = Command(Id);
    if (!IsSealed() || !C) return Fail("invalid command");
    const auto& P = Parameters[C - Actions.data()];
    if (Bytes.size() != P.Size || Take(Bytes, TagBytes) != P.Tag) return Fail("command layout mismatch");
    try
    {
        FScriptMap Map;
        Map.reserve(C->Fields.size());
        FBytes Row(P.Schema->Descriptor().Size);
        if (!P.Schema->Initialize(Row.data())) return Fail("command initialization failed");
        for (std::size_t I = 0; I < C->Fields.size(); ++I)
        {
            const auto& Field = C->Fields[I];
            auto Value = ReadValue(Bytes, Field.Kind);
            if (!P.Schema->Write(Row.data(), I, Value)) return Fail("invalid command argument");
            Map.push_back({Field.Name, std::move(Value)});
        }
        OutMap = V::MakeMap(std::move(Map));
        return true;
    }
    catch (...) { return Fail("command decoding failed"); }
}
} // namespace Maho::Gameplay
