// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief RA2 INI parser (`rules.ini`, `expand01`, `art.ini`, `ai.ini`, `sound.ini`, `eva.ini`,
///        `theme.ini`, theater INIs, keyboard.ini and map-inline INI).
///
/// Supported syntax (validated against the shipped 1,191-section `ra2/local/rules.ini`):
///   - `;` line and inline comments, leading `//` comment lines;
///   - duplicate sections merged, duplicate keys last-wins (case-insensitive);
///   - inheritance / override layers (`rules.ini` -> `expand01/rules.ini` -> map inline INI);
///   - comma lists, yes/no/true/false/on/off/1/0, percentage `100%`, floats and integers;
///   - case-insensitive ASCII keys. Values are not rewritten as extra sections.
///
/// R0 note: no platform APIs, no third-party libraries, no mutable global state. Parsing can read
///          from `Maho::IVirtualFileSystem` or from an in-memory `std::string_view`.
#pragma once

#include "RA2DataUtil.h"

#include <VFS/IVFS.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ClassicRTS::RA2::Data
{

enum class EIniTextEncoding : std::uint8_t
{
    Auto = 0,
    Utf8,
    Utf16LE,
    Utf16BE,
};

struct FRA2IniParseOptions
{
    EIniTextEncoding Encoding         = EIniTextEncoding::Auto;
};

struct FRA2IniEntry
{
    std::string Key;
    std::string Value;
};

/// @brief One merged INI section. Key lookup is case-insensitive and O(1). The stored spelling is
///        the spelling of the winning (last) layer.
struct FRA2IniSection
{
    std::string                         Name;
    std::vector<FRA2IniEntry>           Entries;
    std::unordered_map<std::string, std::size_t> KeyIndex; ///< lower-case key -> Entries index

    [[nodiscard]] const FRA2IniEntry* Find(std::string_view Key) const
    {
        const auto It = KeyIndex.find(Detail::ToLowerAscii(Key));
        return (It == KeyIndex.end()) ? nullptr : &Entries[It->second];
    }

    [[nodiscard]] bool Has(std::string_view Key) const { return Find(Key) != nullptr; }
};

/// @brief Ordered, case-insensitive, layered RA2 INI document.
class FRA2IniDocument
{
public:
    struct FLayer
    {
        std::string SourceName; ///< Diagnostic only (e.g. "ra2/local/rules.ini").
        std::string Text;       ///< Raw file bytes.
    };

    FRA2IniDocument() = default;

    void Clear()
    {
        Sections.clear();
        SectionIndex.clear();
    }

    [[nodiscard]] bool Empty() const noexcept { return Sections.empty(); }
    [[nodiscard]] std::size_t SectionCount() const noexcept { return Sections.size(); }
    [[nodiscard]] std::size_t EntryCount() const noexcept;

    // ── Parsing ────────────────────────────────────────────────────────────────────────────────

    static bool Parse(std::string_view Text, FRA2IniDocument& Out, const FRA2IniParseOptions& Options = {},
        std::string* OutError = nullptr);

    static bool ParseBytes(std::span<const std::byte> Bytes, FRA2IniDocument& Out,
        const FRA2IniParseOptions& Options = {}, std::string* OutError = nullptr);

    /// @brief Parses each layer in order and merges them last-wins.
    static bool ParseLayers(std::span<const FLayer> Layers, FRA2IniDocument& Out,
        const FRA2IniParseOptions& Options = {}, std::string* OutError = nullptr);

    /// @brief Applies `Overlay` on top of this document: sections are merged, keys are last-wins.
    void MergeFrom(const FRA2IniDocument& Overlay);

    // ── Reading ────────────────────────────────────────────────────────────────────────────────

    [[nodiscard]] const FRA2IniSection* FindSection(std::string_view Name) const;
    [[nodiscard]] FRA2IniSection*       FindSectionMutable(std::string_view Name);
    [[nodiscard]] const std::vector<FRA2IniSection>& GetSections() const noexcept { return Sections; }

    [[nodiscard]] const FRA2IniEntry* FindEntry(std::string_view Section, std::string_view Key) const;
    [[nodiscard]] const std::string*  GetValue(std::string_view Section, std::string_view Key) const;

    [[nodiscard]] bool HasSection(std::string_view Section) const { return FindSection(Section) != nullptr; }
    [[nodiscard]] bool HasKey(std::string_view Section, std::string_view Key) const { return FindEntry(Section, Key) != nullptr; }

    [[nodiscard]] std::string GetString(std::string_view Section, std::string_view Key,
        std::string_view Default = {}) const;

    [[nodiscard]] std::int64_t GetInt(std::string_view Section, std::string_view Key, std::int64_t Default = 0) const;
    [[nodiscard]] double GetDouble(std::string_view Section, std::string_view Key, double Default = 0.0) const;
    [[nodiscard]] float GetFloat(std::string_view Section, std::string_view Key, float Default = 0.0f) const;
    [[nodiscard]] bool GetBool(std::string_view Section, std::string_view Key, bool Default = false) const;
    /// @brief Multiplier/percentage field: `100%` -> 1.0, `.5` -> 0.5, `1.0` -> 1.0.
    [[nodiscard]] double GetPercent(std::string_view Section, std::string_view Key, double Default = 0.0) const;

    [[nodiscard]] std::vector<std::string> GetList(std::string_view Section, std::string_view Key,
        bool bDropEmpty = true) const;

    [[nodiscard]] bool GetRgb(std::string_view Section, std::string_view Key, std::uint8_t& OutR,
        std::uint8_t& OutG, std::uint8_t& OutB) const;

    // ── VFS helpers (Maho public VFS only; zero platform calls) ────────────────────────────────

    [[nodiscard]] static bool ReadFileText(Maho::IVirtualFileSystem& Vfs, std::string_view VirtualPath,
        std::string& OutText);

    [[nodiscard]] static bool ReadFileBytes(Maho::IVirtualFileSystem& Vfs, std::string_view VirtualPath,
        std::vector<std::byte>& OutBytes);

    // ── Construction helpers used by parsers / tests ───────────────────────────────────────────

    std::size_t GetOrCreateSection(std::string_view Name);
    void SetEntry(std::size_t SectionIndexValue, std::string_view Key, std::string_view Value);

private:
    friend class FRA2IniDocumentAccess;

    std::vector<FRA2IniSection>                          Sections;
    std::unordered_map<std::string, std::size_t>         SectionIndex; ///< lower-case name -> index
};

// ── Implementation ──────────────────────────────────────────────────────────────────────────────

inline std::size_t FRA2IniDocument::EntryCount() const noexcept
{
    std::size_t Total = 0;
    for (const FRA2IniSection& Section : Sections)
    {
        Total += Section.Entries.size();
    }
    return Total;
}

inline std::size_t FRA2IniDocument::GetOrCreateSection(std::string_view Name)
{
    const std::string Key = Detail::ToLowerAscii(Detail::TrimAscii(Name));
    const auto It = SectionIndex.find(Key);
    if (It != SectionIndex.end())
    {
        return It->second;
    }
    const std::size_t Index = Sections.size();
    FRA2IniSection Section;
    Section.Name = std::string(Detail::TrimAscii(Name));
    Sections.push_back(std::move(Section));
    SectionIndex.emplace(Key, Index);
    return Index;
}

inline void FRA2IniDocument::SetEntry(std::size_t SectionIndexValue, std::string_view Key, std::string_view Value)
{
    if (SectionIndexValue >= Sections.size())
    {
        return;
    }
    FRA2IniSection& Section = Sections[SectionIndexValue];
    const std::string LowerKey = Detail::ToLowerAscii(Detail::TrimAscii(Key));
    if (LowerKey.empty())
    {
        return;
    }
    const auto It = Section.KeyIndex.find(LowerKey);
    if (It != Section.KeyIndex.end())
    {
        FRA2IniEntry& Entry = Section.Entries[It->second];
        Entry.Key   = std::string(Detail::TrimAscii(Key));
        Entry.Value = std::string(Detail::TrimAscii(Value));
        return;
    }
    FRA2IniEntry Entry;
    Entry.Key   = std::string(Detail::TrimAscii(Key));
    Entry.Value = std::string(Detail::TrimAscii(Value));
    Section.KeyIndex.emplace(LowerKey, Section.Entries.size());
    Section.Entries.push_back(std::move(Entry));
}

inline const FRA2IniSection* FRA2IniDocument::FindSection(std::string_view Name) const
{
    const auto It = SectionIndex.find(Detail::ToLowerAscii(Detail::TrimAscii(Name)));
    return (It == SectionIndex.end()) ? nullptr : &Sections[It->second];
}

inline FRA2IniSection* FRA2IniDocument::FindSectionMutable(std::string_view Name)
{
    const auto It = SectionIndex.find(Detail::ToLowerAscii(Detail::TrimAscii(Name)));
    return (It == SectionIndex.end()) ? nullptr : &Sections[It->second];
}

inline const FRA2IniEntry* FRA2IniDocument::FindEntry(std::string_view Section, std::string_view Key) const
{
    const FRA2IniSection* Found = FindSection(Section);
    return (Found == nullptr) ? nullptr : Found->Find(Key);
}

inline const std::string* FRA2IniDocument::GetValue(std::string_view Section, std::string_view Key) const
{
    const FRA2IniEntry* Entry = FindEntry(Section, Key);
    return (Entry == nullptr) ? nullptr : &Entry->Value;
}

inline std::string FRA2IniDocument::GetString(std::string_view Section, std::string_view Key,
    std::string_view Default) const
{
    const FRA2IniEntry* Entry = FindEntry(Section, Key);
    return (Entry == nullptr) ? std::string(Default) : Entry->Value;
}

inline std::int64_t FRA2IniDocument::GetInt(std::string_view Section, std::string_view Key, std::int64_t Default) const
{
    const FRA2IniEntry* Entry = FindEntry(Section, Key);
    std::int64_t Value = 0;
    if (Entry != nullptr && Detail::TryParseInt64(Entry->Value, Value))
    {
        return Value;
    }
    return Default;
}

inline double FRA2IniDocument::GetDouble(std::string_view Section, std::string_view Key, double Default) const
{
    const FRA2IniEntry* Entry = FindEntry(Section, Key);
    double Value = 0.0;
    if (Entry != nullptr && Detail::TryParseDouble(Entry->Value, Value))
    {
        return Value;
    }
    return Default;
}

inline float FRA2IniDocument::GetFloat(std::string_view Section, std::string_view Key, float Default) const
{
    return static_cast<float>(GetDouble(Section, Key, static_cast<double>(Default)));
}

inline bool FRA2IniDocument::GetBool(std::string_view Section, std::string_view Key, bool Default) const
{
    const FRA2IniEntry* Entry = FindEntry(Section, Key);
    bool Value = false;
    if (Entry != nullptr && Detail::TryParseBool(Entry->Value, Value))
    {
        return Value;
    }
    return Default;
}

inline double FRA2IniDocument::GetPercent(std::string_view Section, std::string_view Key, double Default) const
{
    const FRA2IniEntry* Entry = FindEntry(Section, Key);
    double Value = 0.0;
    if (Entry != nullptr && Detail::TryParsePercent(Entry->Value, Value))
    {
        return Value;
    }
    return Default;
}

inline std::vector<std::string> FRA2IniDocument::GetList(std::string_view Section, std::string_view Key,
    bool bDropEmpty) const
{
    const FRA2IniEntry* Entry = FindEntry(Section, Key);
    return (Entry == nullptr) ? std::vector<std::string>{} : Detail::SplitCsv(Entry->Value, true, bDropEmpty);
}

inline bool FRA2IniDocument::GetRgb(std::string_view Section, std::string_view Key, std::uint8_t& OutR,
    std::uint8_t& OutG, std::uint8_t& OutB) const
{
    const FRA2IniEntry* Entry = FindEntry(Section, Key);
    if (Entry == nullptr)
    {
        return false;
    }
    const std::vector<std::string> Parts = Detail::SplitCsv(Entry->Value, true, false);
    if (Parts.size() < 3u)
    {
        return false;
    }
    std::int64_t R = 0, G = 0, B = 0;
    if (!Detail::TryParseInt64(Parts[0], R) || !Detail::TryParseInt64(Parts[1], G) ||
        !Detail::TryParseInt64(Parts[2], B))
    {
        return false;
    }
    OutR = static_cast<std::uint8_t>(std::clamp<std::int64_t>(R, 0, 255));
    OutG = static_cast<std::uint8_t>(std::clamp<std::int64_t>(G, 0, 255));
    OutB = static_cast<std::uint8_t>(std::clamp<std::int64_t>(B, 0, 255));
    return true;
}

inline void FRA2IniDocument::MergeFrom(const FRA2IniDocument& Overlay)
{
    for (const FRA2IniSection& OverlaySection : Overlay.Sections)
    {
        const std::size_t TargetIndex = GetOrCreateSection(OverlaySection.Name);
        for (const FRA2IniEntry& Entry : OverlaySection.Entries)
        {
            SetEntry(TargetIndex, Entry.Key, Entry.Value);
        }
    }
}

inline bool FRA2IniDocument::Parse(std::string_view Text, FRA2IniDocument& Out,
    const FRA2IniParseOptions& Options, std::string* OutError)
{
    Out.Clear();

    std::string Decoded = Detail::DecodeTextToUtf8(Text, static_cast<Detail::ETextEncoding>(Options.Encoding));
    std::string_view View(Decoded);
    if (View.size() >= 3u && static_cast<unsigned char>(View[0]) == 0xEFu &&
        static_cast<unsigned char>(View[1]) == 0xBBu && static_cast<unsigned char>(View[2]) == 0xBFu)
    {
        View.remove_prefix(3u);
    }

    constexpr std::size_t KNoSection = static_cast<std::size_t>(-1);
    std::size_t CurrentSection = KNoSection;

    std::size_t Position = 0;
    while (Position <= View.size())
    {
        if (Position == View.size())
        {
            break;
        }
        const std::size_t Newline = View.find('\n', Position);
        std::string_view Line = View.substr(Position, (Newline == std::string_view::npos) ? std::string_view::npos
                                                                                          : (Newline - Position));
        Position = (Newline == std::string_view::npos) ? View.size() : (Newline + 1u);

        if (!Line.empty() && Line.back() == '\r')
        {
            Line.remove_suffix(1);
        }

        // `;` line/inline comment and `//` comment lines.
        {
            std::string_view Leading = Detail::TrimAscii(Line);
            if (Leading.size() >= 2u && Leading[0] == '/' && Leading[1] == '/')
            {
                continue;
            }
            const std::size_t Semicolon = Line.find(';');
            if (Semicolon != std::string_view::npos)
            {
                Line = Line.substr(0, Semicolon);
            }
            Line = Detail::TrimAscii(Line);
        }
        if (Line.empty())
        {
            continue;
        }

        if (Line.front() == '[' && Line.back() == ']')
        {
            const auto Inner = Detail::TrimAscii(Line.substr(1u, Line.size() - 2u));
            if (!Inner.empty())
            {
                CurrentSection = Out.GetOrCreateSection(Inner);
            }
            continue;
        }

        const std::size_t Equals = Line.find('=');
        if (Equals == std::string_view::npos || CurrentSection == KNoSection)
        {
            continue;
        }
        const std::string_view Key   = Detail::TrimAscii(Line.substr(0, Equals));
        const std::string_view Value = Detail::TrimAscii(Line.substr(Equals + 1u));
        if (!Key.empty())
        {
            Out.SetEntry(CurrentSection, Key, Value);
        }
    }

    if (OutError != nullptr)
    {
        OutError->clear();
    }
    return true;
}

inline bool FRA2IniDocument::ParseBytes(std::span<const std::byte> Bytes, FRA2IniDocument& Out,
    const FRA2IniParseOptions& Options, std::string* OutError)
{
    const std::string_view Text(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
    return Parse(Text, Out, Options, OutError);
}

inline bool FRA2IniDocument::ParseLayers(std::span<const FLayer> Layers, FRA2IniDocument& Out,
    const FRA2IniParseOptions& Options, std::string* OutError)
{
    Out.Clear();
    for (const FLayer& Layer : Layers)
    {
        FRA2IniDocument Parsed;
        std::string LayerError;
        if (!Parse(Layer.Text, Parsed, Options, &LayerError))
        {
            if (OutError != nullptr)
            {
                *OutError = "INI layer '" + Layer.SourceName + "': " + LayerError;
            }
            return false;
        }
        Out.MergeFrom(Parsed);
    }
    if (OutError != nullptr)
    {
        OutError->clear();
    }
    return true;
}

inline bool FRA2IniDocument::ReadFileText(Maho::IVirtualFileSystem& Vfs, std::string_view VirtualPath,
    std::string& OutText)
{
    std::string Text;
    if (!Vfs.ReadTextFile(VirtualPath, Text))
    {
        return false;
    }
    OutText = std::move(Text);
    return true;
}

inline bool FRA2IniDocument::ReadFileBytes(Maho::IVirtualFileSystem& Vfs, std::string_view VirtualPath,
    std::vector<std::byte>& OutBytes)
{
    std::vector<std::byte> Bytes;
    if (!Vfs.ReadFile(VirtualPath, Bytes))
    {
        return false;
    }
    OutBytes = std::move(Bytes);
    return true;
}

} // namespace ClassicRTS::RA2::Data
