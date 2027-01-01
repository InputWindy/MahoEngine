// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeBake/Bake.h>

#include <cstring>
#include <utility>

namespace Maho::ComputeBake
{
namespace
{
namespace Fs = std::filesystem;
using namespace ComputeField;

bool Bake(FHeightKey Requested, const FSnapshot& Completed, std::shared_ptr<const FQuery> Query,
          const FCheckpoint* From, std::string_view Name, const Fs::path& Root, const Fs::path& Cache,
          FProduct& Product, std::string& Error)
{
    if (!Requested.Digest || (!Query && !Matches(Completed, Requested)))
    {
        Error = "Invalid water inputs or unconfirmed height sample";
        return false;
    }
    if (From && (!Query || !Matches(*From, IdentifyCheckpoint(*Query, From->Key.Step))))
    {
        Error = "Invalid water checkpoint or mismatched simulation prefix";
        return false;
    }
    FProduct Next{};
    Next.Key = Requested;
    FDataCodec Codec;
    Codec.TypeTag = "ComputeField.Height";
    Codec.MaxBytes = std::size_t{Requested.Width} * Requested.Height * sizeof(float) + 1024u;
    Codec.Accept = [&](std::span<const std::byte> Bytes)
    {
        FSnapshot Loaded;
        return Decode(Bytes, Requested, EDemand::Sample, Loaded)
            && (!Completed || std::memcmp(Loaded->Samples.data(), Completed->Samples.data(),
                                          Completed->Samples.size() * sizeof(float)) == 0);
    };
    Codec.Encode = [&](std::vector<std::byte>& Out, std::string& Reason)
    {
        if (Completed) return Encode(Completed, Requested, Out);
        FSampleResult Result;
        if (From)
        {
            if (!Resume(Query, *From, 0, Result, Reason)) return false;
        }
        else if (!Sample(Query, {}, false, 0, Result, Reason)) return false;
        Next.Executed = Result.Executed;
        Next.AdvancedSteps = Result.AdvancedSteps;
        return Encode(Result.Height, Requested, Out);
    };
    if (!CookData(Codec, Name, Root, Cache, Next, Error)) return false;
    Product = std::move(Next);
    return true;
}
}

bool Cook(std::shared_ptr<const ComputeField::FQuery> Query, std::string_view Name,
          const Fs::path& Root, const Fs::path& Cache, FProduct& Product, std::string& Error)
{
    const auto Key = Query ? ComputeField::Identify(*Query) : ComputeField::FHeightKey{};
    return Bake(Key, {}, std::move(Query), nullptr, Name, Root, Cache, Product, Error);
}

bool Cook(std::shared_ptr<const ComputeField::FQuery> Query, const ComputeField::FCheckpoint& From,
          std::string_view Name, const Fs::path& Root, const Fs::path& Cache, FProduct& Product,
          std::string& Error)
{
    const auto Key = Query ? ComputeField::Identify(*Query) : ComputeField::FHeightKey{};
    return Bake(Key, {}, std::move(Query), &From, Name, Root, Cache, Product, Error);
}

bool CookCheckpoint(std::shared_ptr<const ComputeField::FQuery> Query, std::string_view Name,
                    const Fs::path& Root, const Fs::path& Cache, FCheckpointProduct& Product,
                    std::string& Error)
{
    const auto Key = Query ? ComputeField::IdentifyCheckpoint(*Query, Query->TargetStep)
                           : ComputeField::FCheckpointKey{};
    if (!Key.Digest)
    {
        Error = "Invalid water checkpoint inputs";
        return false;
    }
    FCheckpointProduct Next{};
    Next.Key = Key;
    FDataCodec Codec;
    Codec.TypeTag = "ComputeField.Checkpoint";
    Codec.MaxBytes = std::size_t{Key.Width} * Key.Height * sizeof(ComputeField::FCell) + 1024u;
    Codec.Accept = [&](std::span<const std::byte> Bytes)
    {
        ComputeField::FCheckpoint Loaded;
        return DecodeCheckpoint(Bytes, Key, Loaded);
    };
    Codec.Encode = [&](std::vector<std::byte>& Out, std::string& Reason)
    {
        ComputeField::FCheckpoint Completed;
        if (!CaptureCheckpoint(Query, Completed, Next.Executed, Reason)) return false;
        Next.AdvancedSteps = Completed.State->Step - Query->Initial.Step;
        return EncodeCheckpoint(Completed, Key, Out);
    };
    if (!CookData(Codec, Name, Root, Cache, Next, Error)) return false;
    Product = std::move(Next);
    return true;
}

bool CookHeight(ComputeField::FHeightKey Requested, const ComputeField::FSnapshot& Completed,
                std::string_view Name, const Fs::path& Root, const Fs::path& Cache, FProduct& Product,
                std::string& Error)
{
    return Bake(Requested, Completed, {}, nullptr, Name, Root, Cache, Product, Error);
}
}
