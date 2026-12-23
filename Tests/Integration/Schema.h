#pragma once

#include <Name/IName.h>

#include <string>
#include <vector>

namespace Test
{
struct FDocument
{
    std::string Title;
    std::vector<std::string> Tags;
    bool operator==(const FDocument&) const = default;
};

// A lease protects the DLL that supplied the vector accessors to Reflect.
struct ISchema
{
    virtual Maho::FName DocumentName() const noexcept = 0;
protected:
    virtual ~ISchema() = default;
};
} // namespace Test
