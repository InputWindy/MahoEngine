// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeDunes/Dunes.h>
#include <charconv>
#include <string_view>

namespace Maho::ComputeDunes
{
template<class T>
bool Number(std::string_view Text, T& Value)
{
    const auto End = Text.data() + Text.size();
    const auto Result = std::from_chars(Text.data(), End, Value);
    return Result.ec == std::errc{} && Result.ptr == End;
}

inline bool ParseRecipe(const char* const* Args, FRecipe& Recipe)
{
    return Number(Args[2], Recipe.Crest) && Number(Args[3], Recipe.WetPercent) && Valid(Recipe);
}
}
