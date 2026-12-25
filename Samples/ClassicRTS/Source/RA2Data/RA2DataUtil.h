// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Shared, dependency-free text / encoding / Base64 helpers used by the RA2 native data
///        parsers (`RA2IniParser.h`, `RA2CsfParser.h`, `RA2MapParser.h`).
///
/// R0 note: pure C++20 standard library only. No platform APIs, no third-party libraries and
///          no mutable global state. Every helper is an inline function.
#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ClassicRTS::RA2::Data::Detail
{

// ── ASCII helpers (RA2 INI keys and registry names are ASCII) ───────────────────────────────────

[[nodiscard]] inline bool IsAsciiSpace(char Ch) noexcept
{
    return Ch == ' ' || Ch == '\t' || Ch == '\r' || Ch == '\n' || Ch == '\f' || Ch == '\v';
}

[[nodiscard]] inline std::string_view TrimAscii(std::string_view Text) noexcept
{
    while (!Text.empty() && IsAsciiSpace(Text.front()))
    {
        Text.remove_prefix(1);
    }
    while (!Text.empty() && IsAsciiSpace(Text.back()))
    {
        Text.remove_suffix(1);
    }
    return Text;
}

[[nodiscard]] inline std::string ToLowerAscii(std::string_view Text)
{
    std::string Out;
    Out.resize(Text.size());
    for (std::size_t I = 0; I < Text.size(); ++I)
    {
        const unsigned char Ch = static_cast<unsigned char>(Text[I]);
        Out[I] = static_cast<char>((Ch >= 'A' && Ch <= 'Z') ? (Ch - 'A' + 'a') : Ch);
    }
    return Out;
}

[[nodiscard]] inline bool EqualsIgnoreCaseAscii(std::string_view A, std::string_view B) noexcept
{
    if (A.size() != B.size())
    {
        return false;
    }
    for (std::size_t I = 0; I < A.size(); ++I)
    {
        const auto Ca = static_cast<unsigned char>(A[I]);
        const auto Cb = static_cast<unsigned char>(B[I]);
        const auto La = (Ca >= 'A' && Ca <= 'Z') ? static_cast<unsigned char>(Ca - 'A' + 'a') : Ca;
        const auto Lb = (Cb >= 'A' && Cb <= 'Z') ? static_cast<unsigned char>(Cb - 'A' + 'a') : Cb;
        if (La != Lb)
        {
            return false;
        }
    }
    return true;
}

/// @brief Splits a Westwood comma list. Empty elements are dropped by default (RA2 tolerates
///        trailing commas and `a, b ,c` whitespace).
[[nodiscard]] inline std::vector<std::string> SplitCsv(std::string_view Text, bool bTrimElements = true,
    bool bDropEmpty = true)
{
    std::vector<std::string> Out;
    std::size_t Start = 0;
    while (Start <= Text.size())
    {
        const std::size_t Comma = Text.find(',', Start);
        const std::size_t End   = (Comma == std::string_view::npos) ? Text.size() : Comma;
        std::string_view Field  = Text.substr(Start, End - Start);
        if (bTrimElements)
        {
            Field = TrimAscii(Field);
        }
        if (!bDropEmpty || !Field.empty())
        {
            Out.emplace_back(Field);
        }
        if (Comma == std::string_view::npos)
        {
            break;
        }
        Start = Comma + 1u;
    }
    return Out;
}

/// @brief Splits a CSV without dropping empty fields, preserving the exact field count.
[[nodiscard]] inline std::vector<std::string> SplitCsvKeepEmpty(std::string_view Text, bool bTrimElements = true)
{
    std::vector<std::string> Out;
    std::size_t Start = 0;
    while (true)
    {
        const std::size_t Comma = Text.find(',', Start);
        const std::size_t End   = (Comma == std::string_view::npos) ? Text.size() : Comma;
        std::string_view Field  = Text.substr(Start, End - Start);
        if (bTrimElements)
        {
            Field = TrimAscii(Field);
        }
        Out.emplace_back(Field);
        if (Comma == std::string_view::npos)
        {
            break;
        }
        Start = Comma + 1u;
    }
    return Out;
}

// ── Numeric parsing (locale independent) ────────────────────────────────────────────────────────

namespace NumericDetail
{

[[nodiscard]] inline bool StartsWithSignOrDigit(std::string_view Text) noexcept
{
    if (Text.empty())
    {
        return false;
    }
    const char Ch = Text.front();
    return (Ch >= '0' && Ch <= '9') || Ch == '-' || Ch == '+' || Ch == '.';
}

} // namespace NumericDetail

[[nodiscard]] inline bool TryParseInt64(std::string_view Text, std::int64_t& Out) noexcept
{
    Text = TrimAscii(Text);
    if (Text.empty())
    {
        return false;
    }
    if (Text.front() == '+')
    {
        Text.remove_prefix(1);
    }
    std::int64_t Value = 0;
    const auto Res = std::from_chars(Text.data(), Text.data() + Text.size(), Value);
    if (Res.ec != std::errc{} || Res.ptr != Text.data() + Text.size())
    {
        return false;
    }
    Out = Value;
    return true;
}

[[nodiscard]] inline bool TryParseDouble(std::string_view Text, double& Out) noexcept
{
    Text = TrimAscii(Text);
    if (!NumericDetail::StartsWithSignOrDigit(Text))
    {
        return false;
    }
    if (Text.front() == '+')
    {
        Text.remove_prefix(1);
    }
    // charconv accepts "-.5" but ".5" needs a leading zero on some standard libraries; normalise.
    std::string Normalized;
    if (!Text.empty() && Text.front() == '.')
    {
        Normalized.reserve(Text.size() + 1u);
        Normalized.push_back('0');
        Normalized.append(Text);
        Text = Normalized;
    }
    double Value = 0.0;
    const auto Res = std::from_chars(Text.data(), Text.data() + Text.size(), Value);
    if (Res.ec != std::errc{} || Res.ptr != Text.data() + Text.size())
    {
        return false;
    }
    Out = Value;
    return true;
}

/// @brief RA2 rule for multiplier / percentage fields: `100%` == 1.0, `.5` == 0.5, `1.0` == 1.0.
[[nodiscard]] inline bool TryParsePercent(std::string_view Text, double& Out) noexcept
{
    Text = TrimAscii(Text);
    if (Text.empty())
    {
        return false;
    }
    bool bPercent = false;
    if (Text.back() == '%')
    {
        bPercent = true;
        Text.remove_suffix(1);
        Text = TrimAscii(Text);
    }
    double Value = 0.0;
    if (!TryParseDouble(Text, Value))
    {
        return false;
    }
    Out = bPercent ? (Value * 0.01) : Value;
    return true;
}

[[nodiscard]] inline bool TryParseBool(std::string_view Text, bool& Out) noexcept
{
    Text = TrimAscii(Text);
    if (Text.empty())
    {
        return false;
    }
    if (EqualsIgnoreCaseAscii(Text, "yes") || EqualsIgnoreCaseAscii(Text, "true") ||
        EqualsIgnoreCaseAscii(Text, "on") || Text == "1")
    {
        Out = true;
        return true;
    }
    if (EqualsIgnoreCaseAscii(Text, "no") || EqualsIgnoreCaseAscii(Text, "false") ||
        EqualsIgnoreCaseAscii(Text, "off") || Text == "0")
    {
        Out = false;
        return true;
    }
    return false;
}

// ── UTF-8 encoding helpers (no platform APIs) ───────────────────────────────────────────────────

inline void AppendUtf8(std::string& Out, std::uint32_t CodePoint)
{
    if (CodePoint <= 0x7Fu)
    {
        Out.push_back(static_cast<char>(CodePoint));
    }
    else if (CodePoint <= 0x7FFu)
    {
        Out.push_back(static_cast<char>(0xC0u | (CodePoint >> 6)));
        Out.push_back(static_cast<char>(0x80u | (CodePoint & 0x3Fu)));
    }
    else if (CodePoint <= 0xFFFFu)
    {
        Out.push_back(static_cast<char>(0xE0u | (CodePoint >> 12)));
        Out.push_back(static_cast<char>(0x80u | ((CodePoint >> 6) & 0x3Fu)));
        Out.push_back(static_cast<char>(0x80u | (CodePoint & 0x3Fu)));
    }
    else
    {
        Out.push_back(static_cast<char>(0xF0u | (CodePoint >> 18)));
        Out.push_back(static_cast<char>(0x80u | ((CodePoint >> 12) & 0x3Fu)));
        Out.push_back(static_cast<char>(0x80u | ((CodePoint >> 6) & 0x3Fu)));
        Out.push_back(static_cast<char>(0x80u | (CodePoint & 0x3Fu)));
    }
}

inline constexpr std::uint32_t KReplacementCharacter = 0xFFFDu;

/// @brief UTF-16 code units -> UTF-8. Unpaired surrogates become U+FFFD.
inline void AppendUtf16AsUtf8(std::string& Out, std::uint16_t A, std::uint16_t B, bool bHaveB)
{
    if (A >= 0xD800u && A <= 0xDBFFu)
    {
        if (bHaveB && B >= 0xDC00u && B <= 0xDFFFu)
        {
            const std::uint32_t CodePoint = 0x10000u + ((static_cast<std::uint32_t>(A) - 0xD800u) << 10) +
                (static_cast<std::uint32_t>(B) - 0xDC00u);
            AppendUtf8(Out, CodePoint);
            return;
        }
        AppendUtf8(Out, KReplacementCharacter);
        if (bHaveB)
        {
            AppendUtf8(Out, B);
        }
        return;
    }
    if (A >= 0xDC00u && A <= 0xDFFFu)
    {
        AppendUtf8(Out, KReplacementCharacter);
        if (bHaveB)
        {
            AppendUtf8(Out, B);
        }
        return;
    }
    AppendUtf8(Out, A);
    if (bHaveB)
    {
        AppendUtf8(Out, B);
    }
}

/// @brief Decodes `Count` UTF-16 little-endian code units. Each byte may optionally be XORed with
///        0xFF (CSF's `~byte` obfuscation).
[[nodiscard]] inline std::string Utf16LeToUtf8(const std::uint8_t* Bytes, std::size_t Count, bool bXorWithFf)
{
    std::string Out;
    Out.reserve(Count + Count / 2u);
    for (std::size_t I = 0; I < Count; ++I)
    {
        const std::uint8_t Lo = static_cast<std::uint8_t>(bXorWithFf ? (Bytes[I * 2u] ^ 0xFFu) : Bytes[I * 2u]);
        const std::uint8_t Hi = static_cast<std::uint8_t>(bXorWithFf ? (Bytes[I * 2u + 1u] ^ 0xFFu) : Bytes[I * 2u + 1u]);
        const std::uint16_t Unit = static_cast<std::uint16_t>(Lo | (static_cast<std::uint16_t>(Hi) << 8u));
        if (Unit >= 0xD800u && Unit <= 0xDBFFu && I + 1u < Count)
        {
            const std::uint8_t Lo2 = static_cast<std::uint8_t>(bXorWithFf ? (Bytes[(I + 1u) * 2u] ^ 0xFFu) : Bytes[(I + 1u) * 2u]);
            const std::uint8_t Hi2 = static_cast<std::uint8_t>(bXorWithFf ? (Bytes[(I + 1u) * 2u + 1u] ^ 0xFFu) : Bytes[(I + 1u) * 2u + 1u]);
            const std::uint16_t Unit2 = static_cast<std::uint16_t>(Lo2 | (static_cast<std::uint16_t>(Hi2) << 8u));
            if (Unit2 >= 0xDC00u && Unit2 <= 0xDFFFu)
            {
                const std::uint32_t CodePoint = 0x10000u + ((static_cast<std::uint32_t>(Unit) - 0xD800u) << 10) +
                    (static_cast<std::uint32_t>(Unit2) - 0xDC00u);
                AppendUtf8(Out, CodePoint);
                ++I;
                continue;
            }
        }
        if (Unit >= 0xDC00u && Unit <= 0xDFFFu)
        {
            AppendUtf8(Out, KReplacementCharacter);
        }
        else
        {
            AppendUtf8(Out, Unit);
        }
    }
    return Out;
}

[[nodiscard]] inline std::string Utf16LeBytesToUtf8(const std::uint8_t* Bytes, std::size_t ByteCount, bool bXorWithFf)
{
    return Utf16LeToUtf8(Bytes, ByteCount / 2u, bXorWithFf);
}

enum class ETextEncoding : std::uint8_t
{
    Auto = 0,
    Utf8,
    Utf16LE,
    Utf16BE,
};

/// @brief Converts raw INI / text bytes into UTF-8. Auto-detects UTF-8 BOM and UTF-16 BOMs; without a
///        BOM the bytes are preserved verbatim (RA2 files are ASCII/UTF-8 compatible).
[[nodiscard]] inline std::string DecodeTextToUtf8(std::string_view Raw, ETextEncoding Encoding = ETextEncoding::Auto)
{
    const auto* Ptr = reinterpret_cast<const std::uint8_t*>(Raw.data());
    const std::size_t Size = Raw.size();

    bool bUtf16Le = (Encoding == ETextEncoding::Utf16LE);
    bool bUtf16Be = (Encoding == ETextEncoding::Utf16BE);
    std::size_t Offset = 0;

    if (Encoding == ETextEncoding::Auto)
    {
        if (Size >= 3u && Ptr[0] == 0xEFu && Ptr[1] == 0xBBu && Ptr[2] == 0xBFu)
        {
            return std::string(Raw.substr(3u));
        }
        if (Size >= 2u && Ptr[0] == 0xFFu && Ptr[1] == 0xFEu)
        {
            bUtf16Le = true;
            Offset = 2u;
        }
        else if (Size >= 2u && Ptr[0] == 0xFEu && Ptr[1] == 0xFFu)
        {
            bUtf16Be = true;
            Offset = 2u;
        }
        else
        {
            return std::string(Raw);
        }
    }
    else if (Encoding == ETextEncoding::Utf8)
    {
        if (Size >= 3u && Ptr[0] == 0xEFu && Ptr[1] == 0xBBu && Ptr[2] == 0xBFu)
        {
            return std::string(Raw.substr(3u));
        }
        return std::string(Raw);
    }
    else if (Size >= 2u && ((bUtf16Le && Ptr[0] == 0xFFu && Ptr[1] == 0xFEu) ||
                            (bUtf16Be && Ptr[0] == 0xFEu && Ptr[1] == 0xFFu)))
    {
        Offset = 2u;
    }

    if (!bUtf16Le && !bUtf16Be)
    {
        return std::string(Raw);
    }

    const std::size_t UnitCount = (Size - Offset) / 2u;
    std::string Out;
    Out.reserve(UnitCount + UnitCount / 2u);
    for (std::size_t I = 0; I < UnitCount; ++I)
    {
        const std::uint8_t B0 = Ptr[Offset + I * 2u];
        const std::uint8_t B1 = Ptr[Offset + I * 2u + 1u];
        const std::uint16_t Unit = bUtf16Le ? static_cast<std::uint16_t>(B0 | (static_cast<std::uint16_t>(B1) << 8u))
                                            : static_cast<std::uint16_t>(B1 | (static_cast<std::uint16_t>(B0) << 8u));
        if (Unit >= 0xD800u && Unit <= 0xDBFFu && I + 1u < UnitCount)
        {
            const std::uint8_t C0 = Ptr[Offset + (I + 1u) * 2u];
            const std::uint8_t C1 = Ptr[Offset + (I + 1u) * 2u + 1u];
            const std::uint16_t Unit2 = bUtf16Le ? static_cast<std::uint16_t>(C0 | (static_cast<std::uint16_t>(C1) << 8u))
                                                 : static_cast<std::uint16_t>(C1 | (static_cast<std::uint16_t>(C0) << 8u));
            if (Unit2 >= 0xDC00u && Unit2 <= 0xDFFFu)
            {
                const std::uint32_t CodePoint = 0x10000u + ((static_cast<std::uint32_t>(Unit) - 0xD800u) << 10) +
                    (static_cast<std::uint32_t>(Unit2) - 0xDC00u);
                AppendUtf8(Out, CodePoint);
                ++I;
                continue;
            }
        }
        if (Unit >= 0xDC00u && Unit <= 0xDFFFu)
        {
            AppendUtf8(Out, KReplacementCharacter);
        }
        else
        {
            AppendUtf8(Out, Unit);
        }
    }
    return Out;
}

// ── Base64 (standard alphabet; whitespace tolerated) ───────────────────────────────────────────

[[nodiscard]] inline int Base64Digit(char Ch) noexcept
{
    if (Ch >= 'A' && Ch <= 'Z') { return Ch - 'A'; }
    if (Ch >= 'a' && Ch <= 'z') { return Ch - 'a' + 26; }
    if (Ch >= '0' && Ch <= '9') { return Ch - '0' + 52; }
    if (Ch == '+') { return 62; }
    if (Ch == '/') { return 63; }
    return -1;
}

/// @brief Strict standard Base64 decode. Whitespace (including line separators) is ignored, which
///        matches RA2's numbered Base64 map-pack lines. Returns false on invalid input.
inline bool DecodeBase64(std::string_view Text, std::vector<std::uint8_t>& Out)
{
    Out.clear();
    Out.reserve((Text.size() / 4u) * 3u);
    std::uint32_t Accumulator = 0;
    int Bits = 0;
    bool bSawPad = false;
    for (const char Ch : Text)
    {
        if (IsAsciiSpace(Ch))
        {
            continue;
        }
        if (Ch == '=')
        {
            bSawPad = true;
            continue;
        }
        const int Digit = Base64Digit(Ch);
        if (Digit < 0 || bSawPad)
        {
            return false;
        }
        Accumulator = (Accumulator << 6u) | static_cast<std::uint32_t>(Digit);
        Bits += 6;
        if (Bits >= 8)
        {
            Bits -= 8;
            Out.push_back(static_cast<std::uint8_t>((Accumulator >> static_cast<unsigned>(Bits)) & 0xFFu));
        }
    }
    // A single dangling sextet cannot encode a byte; other leftover bits are padding bits.
    return Bits < 6;
}

[[nodiscard]] inline bool IsPrintableAscii(std::string_view Text) noexcept
{
    for (const char Ch : Text)
    {
        const auto U = static_cast<unsigned char>(Ch);
        if (U != '\0' && (U < 0x20u || U > 0x7Eu))
        {
            return false;
        }
    }
    return true;
}

} // namespace ClassicRTS::RA2::Data::Detail
