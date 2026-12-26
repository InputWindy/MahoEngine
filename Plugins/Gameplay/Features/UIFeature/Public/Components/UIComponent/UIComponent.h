// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <cstdint>
#include <type_traits>

namespace Maho
{
/// Active entities enable matching views in their own world. Key zero has no effect.
/// Multiple visible owners may share a key. The last owner leaving hides the view.
struct FUIViewComponent
{
    std::uint64_t ViewKey = 0;
    bool bVisible = true;
};
static_assert(std::is_trivially_copyable_v<FUIViewComponent>);
} // namespace Maho
