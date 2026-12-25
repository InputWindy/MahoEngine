// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Native RA2/YR `.csf` (localized string table) parser.
///
/// Binary format (verified byte-for-byte against `ra2.csf`, version 3, 4,473 labels):
///   - header: ` FSC`, version, label count, string count, reserved, language;
///   - per label: ` LBL`, string count, label length, ASCII label;
///   - per string: ` RTS` or `WRTS`, UTF-16LE code-unit count, `~byte` (XOR 0xFF) UTF-16LE text;
///   - `WRTS` strings carry an ExtraString (EVA/voice WAV filename). The shipped RA2 files store
///     the ExtraString as a byte count followed by raw ASCII; UTF-16 ExtraStrings are detected too.
///
/// R0 note: pure C++20 standard library; no platform APIs and no mutable globals.
#pragma once

#include "RA2DataUtil.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ClassicRTS::RA2::Data
{

struct FRA2CsfEntry
{
    std::string Key;
    std::string Value;
    std::string ExtraString; ///< Voice / WAV filename from a `WRTS` extra string.
    bool        bHasExtraString = false;
};

class FRA2CsfDocument
{
public:
    void Clear()
    {
        Entries.clear();
        ExactIndex.clear();
        FoldIndex.clear();
        Version = 0;
        Language = 0;
        DeclaredLabelCount = 0;
        DeclaredStringCount = 0;
    }

    [[nodiscard]] bool Empty() const noexcept { return Entries.empty(); }
    [[nodiscard]] std::size_t Count() const noexcept { return Entries.size(); }
    [[nodiscard]] std::uint32_t GetVersion() const noexcept { return Version; }
    [[nodiscard]] std::uint32_t GetLanguage() const noexcept { return Language; }
    [[nodiscard]] std::uint32_t GetDeclaredLabelCount() const noexcept { return DeclaredLabelCount; }
    [[nodiscard]] std::uint32_t GetDeclaredStringCount() const noexcept { return DeclaredStringCount; }
    [[nodiscard]] const std::vector<FRA2CsfEntry>& GetEntries() const noexcept { return Entries; }

    /// @brief Exact match first, then case-insensitive ASCII fallback (`NAME:` vs `Name:` both exist
    ///        in the shipped tables, so exact match must win).
    [[nodiscard]] const FRA2CsfEntry* Find(std::string_view Key) const;

    [[nodiscard]] bool Has(std::string_view Key) const { return Find(Key) != nullptr; }

    /// @brief Localization lookup: returns the exact/case-insensitive value, else `Fallback`.
    [[nodiscard]] std::string_view Lookup(std::string_view Key, std::string_view Fallback = {}) const;

    /// @brief Parses raw `.csf` bytes. `OutError` receives a diagnostic on failure.
    bool Parse(std::string_view RawBytes, std::string* OutError = nullptr);

    bool ParseBytes(std::span<const std::byte> RawBytes, std::string* OutError = nullptr)
    {
        return Parse(std::string_view(reinterpret_cast<const char*>(RawBytes.data()), RawBytes.size()), OutError);
    }

private:
    bool InsertEntry(FRA2CsfEntry&& Entry);

    std::vector<FRA2CsfEntry>                  Entries;
    std::unordered_map<std::string, std::size_t> ExactIndex;
    std::unordered_map<std::string, std::size_t> FoldIndex; ///< ASCII lower-case fallback
    std::uint32_t Version = 0;
    std::uint32_t Language = 0;
    std::uint32_t DeclaredLabelCount = 0;
    std::uint32_t DeclaredStringCount = 0;
};

namespace CsfDetail
{

[[nodiscard]] inline bool LooksLikeMagicAt(const std::uint8_t* Bytes, std::size_t Size, std::size_t Offset) noexcept
{
    if (Offset == Size)
    {
        return true; // end of file
    }
    if (Offset > Size || Size - Offset < 4u)
    {
        return false;
    }
    const std::uint8_t* P = Bytes + Offset;
    return (P[0] == ' ' && P[1] == 'L' && P[2] == 'B' && P[3] == 'L') ||
           (P[0] == ' ' && P[1] == 'R' && P[2] == 'T' && P[3] == 'S') ||
           (P[0] == 'W' && P[1] == 'R' && P[2] == 'T' && P[3] == 'S');
}

[[nodiscard]] inline bool AllZero(const std::uint8_t* Bytes, std::size_t Count) noexcept
{
    for (std::size_t I = 0; I < Count; ++I)
    {
        if (Bytes[I] != 0u)
        {
            return false;
        }
    }
    return true;
}

} // namespace CsfDetail

inline bool FRA2CsfDocument::InsertEntry(FRA2CsfEntry&& Entry)
{
    const std::string Folded = Detail::ToLowerAscii(Entry.Key);
    const std::size_t Index = Entries.size();
    if (ExactIndex.find(Entry.Key) == ExactIndex.end())
    {
        ExactIndex.emplace(Entry.Key, Index);
    }
    FoldIndex.try_emplace(Folded, Index);
    Entries.push_back(std::move(Entry));
    return true;
}

inline const FRA2CsfEntry* FRA2CsfDocument::Find(std::string_view Key) const
{
    const auto Exact = ExactIndex.find(std::string(Key));
    if (Exact != ExactIndex.end())
    {
        return &Entries[Exact->second];
    }
    const auto Fold = FoldIndex.find(Detail::ToLowerAscii(Key));
    if (Fold != FoldIndex.end())
    {
        return &Entries[Fold->second];
    }
    return nullptr;
}

inline std::string_view FRA2CsfDocument::Lookup(std::string_view Key, std::string_view Fallback) const
{
    const FRA2CsfEntry* Entry = Find(Key);
    return (Entry == nullptr) ? Fallback : std::string_view(Entry->Value);
}

inline bool FRA2CsfDocument::Parse(std::string_view RawBytes, std::string* OutError)
{
    Clear();

    auto Fail = [&](const char* Message) -> bool
    {
        Entries.clear();
        ExactIndex.clear();
        FoldIndex.clear();
        if (OutError != nullptr)
        {
            *OutError = Message;
        }
        return false;
    };

    const auto* D = reinterpret_cast<const std::uint8_t*>(RawBytes.data());
    const std::size_t N = RawBytes.size();
    std::size_t Pos = 0;

    auto Need = [&](std::size_t Count) -> bool { return Pos <= N && Count <= N - Pos; };
    auto ReadU32 = [&]() -> std::uint32_t
    {
        std::uint32_t Value = static_cast<std::uint32_t>(D[Pos]) |
            (static_cast<std::uint32_t>(D[Pos + 1u]) << 8u) |
            (static_cast<std::uint32_t>(D[Pos + 2u]) << 16u) |
            (static_cast<std::uint32_t>(D[Pos + 3u]) << 24u);
        Pos += 4u;
        return Value;
    };

    if (!Need(24u))
    {
        return Fail("truncated CSF header");
    }
    if (!(D[0] == ' ' && D[1] == 'F' && D[2] == 'S' && D[3] == 'C'))
    {
        return Fail("invalid CSF signature");
    }
    Pos = 4u;
    Version = ReadU32();
    DeclaredLabelCount = ReadU32();
    DeclaredStringCount = ReadU32();
    (void)ReadU32(); // reserved
    Language = ReadU32();

    if (DeclaredLabelCount > 1000000u || DeclaredStringCount > 4000000u)
    {
        return Fail("CSF count out of range");
    }

    Entries.reserve(DeclaredLabelCount);

    for (std::uint32_t LabelIndex = 0; LabelIndex < DeclaredLabelCount; ++LabelIndex)
    {
        if (!Need(8u))
        {
            return Fail("truncated CSF label header");
        }
        if (!(D[Pos] == ' ' && D[Pos + 1u] == 'L' && D[Pos + 2u] == 'B' && D[Pos + 3u] == 'L'))
        {
            return Fail("invalid CSF label magic");
        }
        Pos += 4u;
        const std::uint32_t StringCount = ReadU32();
        if (StringCount > 10000u)
        {
            return Fail("CSF string count out of range");
        }
        if (!Need(4u))
        {
            return Fail("truncated CSF label length");
        }
        const std::uint32_t LabelLength = ReadU32();
        if (!Need(LabelLength))
        {
            return Fail("truncated CSF label");
        }
        std::string Label(reinterpret_cast<const char*>(D + Pos), LabelLength);
        Pos += LabelLength;

        FRA2CsfEntry Entry;
        Entry.Key = std::move(Label);

        for (std::uint32_t StringIndex = 0; StringIndex < StringCount; ++StringIndex)
        {
            if (!Need(4u))
            {
                return Fail("truncated CSF string magic");
            }
            const bool bExtraString = (D[Pos] == 'W' && D[Pos + 1u] == 'R' && D[Pos + 2u] == 'T' && D[Pos + 3u] == 'S');
            const bool bPlainString = (D[Pos] == ' ' && D[Pos + 1u] == 'R' && D[Pos + 2u] == 'T' && D[Pos + 3u] == 'S');
            if (!bExtraString && !bPlainString)
            {
                return Fail("invalid CSF string magic");
            }
            Pos += 4u;
            if (!Need(4u))
            {
                return Fail("truncated CSF string length");
            }
            const std::uint32_t CodeUnits = ReadU32();
            if (static_cast<std::uint64_t>(CodeUnits) * 2u > (N - Pos))
            {
                return Fail("truncated CSF string data");
            }
            // UTF-16LE, every byte bitwise-inverted (~byte).
            std::string Value = Detail::Utf16LeToUtf8(D + Pos, CodeUnits, true);
            Pos += static_cast<std::size_t>(CodeUnits) * 2u;

            if (StringIndex == 0u)
            {
                Entry.Value = std::move(Value);
            }

            if (bExtraString)
            {
                if (!Need(4u))
                {
                    return Fail("truncated CSF extra-string length");
                }
                const std::uint32_t ExtraLength = ReadU32();
                const std::size_t AsciiEnd = Pos + ExtraLength;
                const std::size_t Utf16End = Pos + static_cast<std::size_t>(ExtraLength) * 2u;
                const bool bAsciiCandidate = (ExtraLength <= (N - Pos)) &&
                    CsfDetail::LooksLikeMagicAt(D, N, AsciiEnd);
                const bool bUtf16Candidate = (static_cast<std::uint64_t>(ExtraLength) * 2u <= (N - Pos)) &&
                    CsfDetail::LooksLikeMagicAt(D, N, Utf16End);

                std::string Extra;
                if (bAsciiCandidate)
                {
                    const std::string_view Raw(reinterpret_cast<const char*>(D + Pos), ExtraLength);
                    if (Detail::IsPrintableAscii(Raw))
                    {
                        Extra.assign(Raw);
                    }
                    else if ((ExtraLength % 2u) == 0u)
                    {
                        Extra = Detail::Utf16LeToUtf8(D + Pos, ExtraLength / 2u, true);
                    }
                    else
                    {
                        Extra.assign(Raw);
                    }
                    Pos = AsciiEnd;
                }
                else if (bUtf16Candidate)
                {
                    Extra = Detail::Utf16LeToUtf8(D + Pos, ExtraLength, true);
                    Pos = Utf16End;
                }
                else
                {
                    // Last record or unknown variant: consume the byte-count form when it fits.
                    if (ExtraLength > (N - Pos))
                    {
                        return Fail("truncated CSF extra string");
                    }
                    const std::string_view Raw(reinterpret_cast<const char*>(D + Pos), ExtraLength);
                    if (Detail::IsPrintableAscii(Raw))
                    {
                        Extra.assign(Raw);
                    }
                    else if ((ExtraLength % 2u) == 0u)
                    {
                        Extra = Detail::Utf16LeToUtf8(D + Pos, ExtraLength / 2u, true);
                    }
                    else
                    {
                        Extra.assign(Raw);
                    }
                    Pos = AsciiEnd;
                }
                if (StringIndex == 0u)
                {
                    Entry.ExtraString = std::move(Extra);
                    Entry.bHasExtraString = true;
                }
            }
        }

        InsertEntry(std::move(Entry));
    }

    // Tolerate only zero padding after the declared labels.
    if (Pos != N && !CsfDetail::AllZero(D + Pos, N - Pos))
    {
        return Fail("trailing bytes after CSF labels");
    }
    if (OutError != nullptr)
    {
        OutError->clear();
    }
    return true;
}

} // namespace ClassicRTS::RA2::Data
