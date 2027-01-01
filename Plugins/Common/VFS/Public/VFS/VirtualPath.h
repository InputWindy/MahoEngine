// Adapted from InputWindy/Maho2 (73e19235), Plugins/Common/VFS.
// Copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{
namespace VFSDetail
{
/// @brief Longest path the archive accepts, in bytes (a runaway TOC must not allocate forever).
inline constexpr std::size_t KPakMaxPathBytes = 1024u;

/// @brief Splits a path into `/`-or-`\`-separated segments and rejects everything unsafe.
///
/// Rejected: an empty input, an embedded NUL, a segment that is `.` or `..` (the traversal guard),
/// a segment containing `:` (a drive letter or a Windows alternate data stream), and an absurd length.
/// Empty segments (`//`, a leading `/`) are skipped, so `/a//b/` and `a/b` split identically.
/// @return `false` (leaving `OutSegments` unspecified) when the path is unsafe.
[[nodiscard]] inline bool SplitPathSegments(std::string_view In,
    std::vector<std::string_view>& OutSegments)
{
    OutSegments.clear();
    if (In.empty() || In.size() > KPakMaxPathBytes)
    {
        return false;
    }

    std::size_t Pos = 0;
    while (Pos <= In.size())
    {
        const std::size_t      Separator = In.find_first_of("/\\", Pos);
        const std::string_view Segment   = (Separator == std::string_view::npos)
            ? In.substr(Pos)
            : In.substr(Pos, Separator - Pos);

        if (!Segment.empty())
        {
            if (Segment == "." || Segment == "..")
            {
                return false; // the traversal attempt: refused before it can ever reach a backend
            }
            if (Segment.find(':') != std::string_view::npos
                || Segment.find('\0') != std::string_view::npos)
            {
                return false;
            }
            OutSegments.push_back(Segment);
        }

        if (Separator == std::string_view::npos)
        {
            break;
        }
        Pos = Separator + 1u;
    }
    return true;
}

} // namespace VFSDetail

/// @brief Canonicalizes a VIRTUAL path to `"/a/b/c"` (no trailing slash, no empty segment).
/// @return `false` for an empty path, for `"/"` alone, and for anything `SplitPathSegments` rejects.
[[nodiscard]] inline bool TryNormalizeVirtualPath(std::string_view In, std::string& Out)
{
    // Build a temporary first so an existing string can be normalized in place.
    std::string Path;
    std::vector<std::string_view> Segments;
    if (!VFSDetail::SplitPathSegments(In, Segments) || Segments.empty())
    {
        return false;
    }
    for (const std::string_view Segment : Segments)
    {
        Path.push_back('/');
        Path.append(Segment);
    }
    if (Path.size() > VFSDetail::KPakMaxPathBytes) { return false; }
    Out.swap(Path);
    return true;
}

} // namespace Maho
