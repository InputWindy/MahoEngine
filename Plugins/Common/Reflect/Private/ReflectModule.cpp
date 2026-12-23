// Adapted from InputWindy/Maho2 (73e19235), Plugins/Common/Reflect.
// Copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
#include <Reflect/IReflect.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <mutex>
#include <shared_mutex>

namespace
{
using namespace Maho;

// A bounded field alone is insufficient. A codec accesses the full width
// of its declared value even if a malformed descriptor claims fewer bytes.
bool ValidValue(EReflectFieldType type, std::size_t size, const void* subType) noexcept
{
    using enum EReflectFieldType;
    switch (type)
    {
    case Bool:   return size == sizeof(bool);
    case Int32:  return size == sizeof(std::int32_t);
    case UInt32: return size == sizeof(std::uint32_t);
    case Int64:  return size == sizeof(std::int64_t);
    case UInt64: return size == sizeof(std::uint64_t);
    case Float:  return size == sizeof(float);
    case Double: return size == sizeof(double);
    case String: return size == sizeof(std::string);
    case Vec2:   return size == 2 * sizeof(float);
    case Vec3:   return size == 3 * sizeof(float);
    case Vec4:   return size == 4 * sizeof(float);
    case Guid:   return size == 2 * sizeof(std::uint64_t);
    case Enum:   return size == 1 || size == 2 || size == 4 || size == 8;
    case Struct: return size != 0 && subType != nullptr;
    case Array:  return false; // Nested arrays have no second element descriptor.
    }
    return false;
}

bool ValidLayout(const FReflectTypeDesc& desc) noexcept
{
    if (!desc.TypeId || desc.TypeName.empty() || !desc.Size ||
        !std::has_single_bit(desc.Alignment) || desc.Size % desc.Alignment)
        return false;

    for (const auto& field : desc.Fields)
    {
        if (field.Name.empty() || !field.Size || field.Offset > desc.Size ||
            field.Size > desc.Size - field.Offset || desc.FindField(field.Name) != &field)
            return false;
        if (field.FieldType == EReflectFieldType::Array)
        {
            const auto& ops = field.ArrayOps;
            if (!ops.GetSize || !ops.Resize || !ops.GetElement || !ops.GetElementConst ||
                !ValidValue(field.ElementType, field.ElementSize, field.SubTypeId))
                return false;
        }
        else if (!ValidValue(field.FieldType, field.Size, field.SubTypeId))
            return false;
    }
    return true;
}

class FReflectModule final : public IModule, public IReflectRegistry
{
public:
    bool Startup(FModuleContext& context) override
    {
        auto log = GetLog(context.Services);
        if (!log)
            return false;
        if (!context.Services.Register<IReflectRegistry>(this))
        {
            log->Error("Reflect", "IReflectRegistry registration failed");
            return false;
        }
        return true;
    }

    void RequestStop(FModuleContext&) noexcept override
    {
        Stopping.store(true);
    }

    void Shutdown(FModuleContext&) noexcept override
    {
        // Leases have drained. Core removes the service before destruction.
        Types.clear();
    }

    bool RegisterType(FReflectTypeDesc desc) override
    {
        if (!ValidLayout(desc))
            return false;
        std::unique_lock lock(Mutex);
        if (Stopping.load() || std::any_of(Types.begin(), Types.end(), [&desc](const auto& entry) {
                return entry.TypeId == desc.TypeId || entry.TypeName == desc.TypeName;
            }))
            return false;

        Types.push_back(std::move(desc));
        return true;
    }

    bool UnregisterType(const void* typeId) override
    {
        std::unique_lock lock(Mutex);
        const auto it = std::find_if(Types.begin(), Types.end(),
            [typeId](const auto& entry) { return entry.TypeId == typeId; });
        if (it == Types.end())
            return false;
        Types.erase(it);
        return true;
    }

    bool GetTypeDesc(const void* typeId, FReflectTypeDesc& out) const override
    {
        return CopyType([typeId](const auto& entry) { return entry.TypeId == typeId; }, out);
    }

    bool GetTypeDescByName(std::string_view name, FReflectTypeDesc& out) const override
    {
        return CopyType([name](const auto& entry) { return entry.TypeName == name; }, out);
    }

    bool HasType(const void* typeId) const override
    {
        std::shared_lock lock(Mutex);
        return std::any_of(Types.begin(), Types.end(),
            [typeId](const auto& entry) { return entry.TypeId == typeId; });
    }

    std::vector<FReflectTypeDesc> ListTypes() const override
    {
        std::shared_lock lock(Mutex);
        return Types;
    }

    std::size_t GetTypeCount() const override
    {
        std::shared_lock lock(Mutex);
        return Types.size();
    }

private:
    template<class Predicate>
    bool CopyType(Predicate match, FReflectTypeDesc& out) const
    {
        std::shared_lock lock(Mutex);
        const auto it = std::find_if(Types.begin(), Types.end(), match);
        if (it == Types.end())
            return false;
        out = *it;
        return true;
    }

    mutable std::shared_mutex Mutex;
    std::vector<FReflectTypeDesc> Types; // Registration order is observable.
    std::atomic<bool> Stopping{false};
};

const char* const KReflectDependencies[] = {"Log", nullptr};
} // namespace

MAHO_IMPLEMENT_MODULE(FReflectModule, "Reflect", KReflectDependencies)
