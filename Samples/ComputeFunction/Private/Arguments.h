// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeFunction/Charge.h>
#include <charconv>
#include <filesystem>

namespace Maho::Charge
{
template<class T>
bool Parse(std::string_view Text, T& Value)
{
    const auto End = Text.data() + Text.size();
    const auto R = std::from_chars(Text.data(), End, Value);
    return R.ec == std::errc{} && R.ptr == End;
}

inline bool ParseRecipe(const char* const* Args, FRecipe& R)
{
    return Parse(Args[2], R.First) && Parse(Args[3], R.Count) && Parse(Args[4], R.Step)
        && Parse(Args[5], R.Feed) && R.Valid();
}

inline std::filesystem::path Path(std::string_view Text)
{
    return std::filesystem::absolute(std::u8string(Text.begin(), Text.end()));
}
}
