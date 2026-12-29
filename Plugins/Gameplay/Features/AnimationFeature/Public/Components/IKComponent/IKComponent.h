// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/AssetTypes.h>
#include <IK/IKTypes.h>
#include <type_traits>

namespace Maho
{
/// Add to an animated entity. Set Mesh only to drive the same entity's
/// skeletal mesh Pose/Revision. Empty Mesh keeps the result gameplay-only.
struct FIKTargetComponent
{
    FAssetGuid Skeleton{};
    FIKGoal Goal{};
    FAssetGuid Mesh{};
    bool operator==(const FIKTargetComponent&) const noexcept = default;
};

static_assert(std::is_trivially_copyable_v<FIKTargetComponent>);
} // namespace Maho
