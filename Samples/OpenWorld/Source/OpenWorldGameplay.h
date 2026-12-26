// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/GameplayFramework.h>

namespace Maho::OpenWorld
{
// This project installs individual gameplay features only when requested.
struct FOpenWorldGameplayTraits : TGameplayTraits<ESpaceDimType::Space3D> {};

using FOpenWorldGameplay = TGameplayFramework<ESpaceDimType::Space3D, FOpenWorldGameplayTraits>;
} // namespace Maho::OpenWorld
