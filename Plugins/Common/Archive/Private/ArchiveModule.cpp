// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <Archive/IArchive.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Reflect/IReflect.h>

#include "BinaryCodec.h"
#include "JsonCodec.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

namespace
{

/// @brief How many fields a successful `SerializeRaw` wrote (a `bTransient` field is never written).
[[nodiscard]] std::uint32_t CountSerializedFields(const Maho::FReflectTypeDesc& Desc) noexcept
{
    std::uint32_t Count = 0;
    for (const Maho::FReflectFieldDesc& Field : Desc.Fields)
    {
        if (!Field.Meta.bTransient)
        {
            ++Count;
        }
    }
    return Count;
}

// The result itself remains usable if an allocation error prevents recording a reason.
[[nodiscard]] Maho::FArchiveResult UnexpectedFailure() noexcept
{
    Maho::FArchiveResult Result;
    try
    {
        Result.ErrorMessage = "archive: operation threw an exception";
    }
    catch (...) {}
    return Result;
}

class FArchiveModule final : public Maho::IModule, public Maho::IArchiveService
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        Services = &Context.Services;
        auto Reflect = Maho::GetReflectRegistry(*Services);
        auto Log = Maho::GetLog(*Services);
        if (!Reflect || !Log)
            return false;

        if (!Context.Services.Register<Maho::IArchiveService>(this))
        {
            Log->Error("Archive", "IArchiveService registration failed");
            return false;
        }
        return true;
    }

    // Core closes admission and releases the registration after outstanding leases drain.
    void Shutdown(Maho::FModuleContext&) noexcept override {}

    [[nodiscard]] Maho::FArchiveResult SerializeRaw(const void* Instance, const void* TypeId,
        Maho::EArchiveFormatType Format, std::vector<std::byte>& OutBytes) const noexcept override try
    {
        Maho::FArchiveResult Result;
        OutBytes.clear();

        auto Reflect = Maho::GetReflectRegistry(*Services);
        if (!Reflect)
        {
            Result.ErrorMessage = "archive: Reflect is unavailable";
            return Result;
        }

        Maho::FReflectTypeDesc Desc;
        if (!Reflect->GetTypeDesc(TypeId, Desc))
        {
            Result.ErrorMessage = "archive: the type is not registered with the reflection registry";
            return Result;
        }
        if (Instance == nullptr)
        {
            Result.ErrorMessage = "archive: the instance pointer is null";
            return Result;
        }

        Result.SourceVersion = Desc.SchemaVersion;

        if (Format == Maho::EArchiveFormatType::Binary)
        {
            std::string Error;
            if (!Maho::ArchiveDetail::WriteBinaryDocument(Desc, Instance, &*Reflect, 0, OutBytes, Error))
            {
                OutBytes.clear();
                Result.ErrorMessage = std::move(Error);
                return Result;
            }
        }
        else if (Format == Maho::EArchiveFormatType::Json)
        {
            std::string Json;
            std::string Error;
            if (!Maho::ArchiveDetail::WriteJsonDocument(Desc, Instance, &*Reflect, Json, Error))
            {
                Result.ErrorMessage = std::move(Error);
                return Result;
            }
            const auto* Begin = reinterpret_cast<const std::byte*>(Json.data());
            OutBytes.assign(Begin, Begin + Json.size());
        }
        else
        {
            Result.ErrorMessage = "archive: unknown archive format";
            return Result;
        }

        Result.bSucceeded = true;
        Result.FieldsRead = CountSerializedFields(Desc);
        return Result;
    }
    catch (...)
    {
        OutBytes.clear();
        return UnexpectedFailure();
    }

    [[nodiscard]] Maho::FArchiveResult DeserializeRaw(void* OutInstance, const void* TypeId,
        Maho::EArchiveFormatType Format, std::span<const std::byte> Bytes) const noexcept override try
    {
        Maho::FArchiveResult Result;

        auto Reflect = Maho::GetReflectRegistry(*Services);
        if (!Reflect)
        {
            Result.ErrorMessage = "archive: Reflect is unavailable";
            return Result;
        }

        Maho::FReflectTypeDesc Desc;
        if (!Reflect->GetTypeDesc(TypeId, Desc))
        {
            Result.ErrorMessage =
                "archive: the target type is not registered with the reflection registry";
            return Result;
        }
        if (OutInstance == nullptr)
        {
            Result.ErrorMessage = "archive: the destination instance pointer is null";
            return Result;
        }
        if (Bytes.empty())
        {
            Result.ErrorMessage = "archive: the input is empty";
            return Result;
        }

        if (Format == Maho::EArchiveFormatType::Binary)
        {
            std::string Error;
            if (!Maho::ArchiveDetail::ReadBinaryDocument(Desc, &*Reflect, OutInstance, Bytes, true, 0,
                    Result, Error))
            {
                Result.ErrorMessage = Error.empty() ? "binary: the stream could not be decoded" : Error;
                return Result;
            }
        }
        else if (Format == Maho::EArchiveFormatType::Json)
        {
            const std::string_view JsonText(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
            std::string            Error;
            if (!Maho::ArchiveDetail::ReadJsonDocument(Desc, &*Reflect, OutInstance, JsonText, Result,
                    Error))
            {
                Result.ErrorMessage = Error.empty() ? "json: the document could not be decoded" : Error;
                return Result;
            }
        }
        else
        {
            Result.ErrorMessage = "archive: unknown archive format";
            return Result;
        }

        Result.bSucceeded = true;
        return Result;
    }
    catch (...)
    {
        return UnexpectedFailure();
    }

private:
    const Maho::FServiceRegistry* Services = nullptr; // FModuleContext outlives this instance.
};

const char* const KArchiveDependencies[] = { "Reflect", "Log", nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FArchiveModule, "Archive", KArchiveDependencies)
