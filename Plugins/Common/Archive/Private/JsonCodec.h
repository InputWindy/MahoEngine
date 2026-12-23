// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief The private RFC-8259 JSON codec: a hand-written writer (2-space indented, diff-able, human and
///        AI readable) and a hand-written recursive-descent parser. Zero third-party libraries.
///
/// Document shape (one object; `$`-prefixed keys are META, everything else is a reflected field):
///
/// ```json
/// {
///   "$type": "FMaterialAsset",
///   "$version": 2,
///   "Name": "M_Hub",
///   "BaseColor": [0.25, 0.5, 0.75, 1],
///   "AlbedoTextureGuid": "0123456789abcdef0123456789abcdef"
/// }
/// ```
///
/// Vocabulary the reader is deliberately liberal about (and the writer is strict about):
///   - `Enum` is written as its NAME (`"Green"`) and read from a name OR an integer;
///   - `Guid` is 32 lowercase hex characters (`High` then `Low`); `-` separators are accepted on read;
///   - `Vec2/3/4` are JSON arrays of numbers;
///   - `NaN` / `±Infinity` (which RFC-8259 has no literal for) are written as the JSON STRINGS
///     `"NaN"` / `"Infinity"` / `"-Infinity"` and accepted back, so a float round-trips exactly;
///   - a number is re-parsed from its literal text with `std::from_chars`, so a round trip is bit-exact
///     instead of "close enough".
///
/// Robustness (this parser reads files a user or an agent may have hand-edited):
///   - every cursor move is bounds-checked; a truncated document is a `false` + a message, never a crash;
///   - nesting depth is capped, so `[[[[...` cannot overflow the stack;
///   - unknown keys (of ANY JSON type) are skipped whole and counted in `FieldsSkipped`;
///   - a UTF-8 BOM is tolerated, raw control characters inside a string are not (RFC 8259 forbids them).
#pragma once

#include <Archive/IArchive.h>
#include <Reflect/IReflect.h>

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <locale>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::ArchiveDetail
{

/// @brief Spaces per nesting level (2 is the engine's house style for JSON dumps).
inline constexpr int KJsonIndentWidth = 2;

/// @brief Nesting cap for both parser and writer (a hostile `[[[[...` must not overflow the stack).
inline constexpr int KJsonMaxDepth = 64;

// ── Small text helpers ───────────────────────────────────────────────────────────────────────

/// @brief Appends `Depth * KJsonIndentWidth` spaces.
inline void AppendJsonIndent(std::string& Out, int Depth)
{
    Out.append(static_cast<std::size_t>(Depth) * static_cast<std::size_t>(KJsonIndentWidth), ' ');
}

/// @brief Appends `Text` as a quoted, escaped JSON string (UTF-8 bytes pass through untouched).
inline void AppendJsonString(std::string& Out, std::string_view Text)
{
    Out.push_back('"');
    for (const char Character : Text)
    {
        switch (Character)
        {
        case '"': Out.append("\\\""); break;
        case '\\': Out.append("\\\\"); break;
        case '\b': Out.append("\\b"); break;
        case '\f': Out.append("\\f"); break;
        case '\n': Out.append("\\n"); break;
        case '\r': Out.append("\\r"); break;
        case '\t': Out.append("\\t"); break;
        default:
            if (static_cast<unsigned char>(Character) < 0x20u)
            {
                char Buffer[8] = {};
                std::snprintf(Buffer, sizeof(Buffer), "\\u%04x",
                    static_cast<unsigned int>(static_cast<unsigned char>(Character)));
                Out.append(Buffer);
            }
            else
            {
                Out.push_back(Character);
            }
            break;
        }
    }
    Out.push_back('"');
}

/// @brief Use the shortest round-trip representation where supported by the standard library.
template<class Float>
inline void AppendJsonFloat(std::string& Out, Float Value)
{
    if (std::isnan(Value))
    {
        Out.append("\"NaN\"");
        return;
    }
    if (std::isinf(Value))
    {
        Out.append(Value > 0 ? "\"Infinity\"" : "\"-Infinity\"");
        return;
    }

    char Buffer[48] = {};
    if constexpr (requires { std::to_chars(Buffer, Buffer + sizeof(Buffer), Value); })
    {
        const auto Result = std::to_chars(Buffer, Buffer + sizeof(Buffer), Value);
        if (Result.ec == std::errc{})
        {
            Out.append(Buffer, Result.ptr);
            return;
        }
    }

    // Older libc++ versions may only support integral charconv overloads.
    std::ostringstream Stream;
    Stream.exceptions(std::ios::badbit | std::ios::failbit);
    Stream.imbue(std::locale::classic());
    Stream.precision(std::numeric_limits<Float>::max_digits10);
    Stream << Value;
    Out.append(Stream.str());
}

/// @brief Formats a guid as 32 lowercase hex characters (`High` first, then `Low`).
inline std::string FormatJsonGuid(const void* Value)
{
    static constexpr char KDigits[] = "0123456789abcdef";
    const auto*           Raw      = static_cast<const std::byte*>(Value);
    std::string           Text;
    Text.reserve(32);
    for (const std::size_t Half : { std::size_t{ 0 }, std::size_t{ 8 } })
    {
        std::uint64_t Bits = 0;
        std::memcpy(&Bits, Raw + Half, 8);
        for (int Shift = 60; Shift >= 0; Shift -= 4)
        {
            Text.push_back(KDigits[(Bits >> Shift) & 0x0Fu]);
        }
    }
    return Text;
}

/// @brief Parses 32 hex characters (`-` separators tolerated) into a 16-byte guid, `false` otherwise.
inline bool ParseJsonGuid(std::string_view Text, void* OutValue) noexcept
{
    std::uint64_t Halves[2] = { 0, 0 };
    std::size_t   Digits    = 0;
    for (const char Character : Text)
    {
        if (Character == '-')
        {
            continue;
        }
        std::uint64_t Nibble = 0;
        if (Character >= '0' && Character <= '9')
        {
            Nibble = static_cast<std::uint64_t>(Character - '0');
        }
        else if (Character >= 'a' && Character <= 'f')
        {
            Nibble = static_cast<std::uint64_t>(Character - 'a') + 10u;
        }
        else if (Character >= 'A' && Character <= 'F')
        {
            Nibble = static_cast<std::uint64_t>(Character - 'A') + 10u;
        }
        else
        {
            return false;
        }
        if (Digits >= 32)
        {
            return false;
        }
        Halves[Digits / 16] = (Halves[Digits / 16] << 4) | Nibble;
        ++Digits;
    }
    if (Digits != 32)
    {
        return false;
    }
    auto* Raw = static_cast<std::byte*>(OutValue);
    std::memcpy(Raw, &Halves[0], 8);
    std::memcpy(Raw + 8, &Halves[1], 8);
    return true;
}

/// @brief Reads an enum field's raw bytes as a sign-extended 64-bit value.
[[nodiscard]] inline std::int64_t LoadEnumBits(const void* Value, std::size_t Size) noexcept
{
    const auto* Raw = static_cast<const std::byte*>(Value);
    switch (Size)
    {
    case 1:
    {
        std::int8_t Narrow = 0;
        std::memcpy(&Narrow, Raw, 1);
        return static_cast<std::int64_t>(Narrow);
    }
    case 2:
    {
        std::int16_t Narrow = 0;
        std::memcpy(&Narrow, Raw, 2);
        return static_cast<std::int64_t>(Narrow);
    }
    case 4:
    {
        std::int32_t Narrow = 0;
        std::memcpy(&Narrow, Raw, 4);
        return static_cast<std::int64_t>(Narrow);
    }
    case 8:
    {
        std::int64_t Wide = 0;
        std::memcpy(&Wide, Raw, 8);
        return Wide;
    }
    default:
        return 0;
    }
}

// Reflect records the width without a signedness bit. Accept representations
// that fit a signed or unsigned underlying type of exactly that width.
[[nodiscard]] inline bool FitsEnum(std::int64_t Number, std::size_t Size) noexcept
{
    switch (Size)
    {
    case 1: return Number >= INT8_MIN && Number <= UINT8_MAX;
    case 2: return Number >= INT16_MIN && Number <= UINT16_MAX;
    case 4: return Number >= INT32_MIN && Number <= UINT32_MAX;
    case 8: return true;
    default: return false;
    }
}

/// @brief Writes a 64-bit value back into an enum field's `Size` bytes.
inline void StoreEnumBits(void* Value, std::size_t Size, std::int64_t Bits) noexcept
{
    auto* Raw = static_cast<std::byte*>(Value);
    switch (Size)
    {
    case 1:
    {
        const auto Narrow = static_cast<std::int8_t>(Bits);
        std::memcpy(Raw, &Narrow, 1);
        break;
    }
    case 2:
    {
        const auto Narrow = static_cast<std::int16_t>(Bits);
        std::memcpy(Raw, &Narrow, 2);
        break;
    }
    case 4:
    {
        const auto Narrow = static_cast<std::int32_t>(Bits);
        std::memcpy(Raw, &Narrow, 4);
        break;
    }
    case 8:
        std::memcpy(Raw, &Bits, 8);
        break;
    default:
        break;
    }
}

// ── A minimal JSON value tree (the parser's output, the reader's input) ───────────────────────

/// @brief Which JSON production a `FJsonValue` holds.
enum class EJsonValueType : std::uint8_t
{
    Null   = 0,
    Bool   = 1,
    Number = 2,
    String = 3,
    Array  = 4,
    Object = 5,
};

/// @brief Keep the literal text until the target type is known, including for 64-bit integers.
struct FJsonValue
{
    EJsonValueType Type      = EJsonValueType::Null;
    bool           bBool     = false;             ///< Bool payload
    std::string    Text;                          ///< String payload / raw number literal
    std::vector<FJsonValue>                        Array;   ///< Array payload
    std::vector<std::pair<std::string, FJsonValue>> Object;  ///< Object payload, in document order
};

// ── Parser ───────────────────────────────────────────────────────────────────────────────────

/// @brief Recursive-descent RFC-8259 parser over one `string_view` (no allocation beyond the tree).
class FJsonParser
{
public:
    /// @brief Wraps `InText` (borrowed for the duration of `Parse`).
    explicit FJsonParser(std::string_view InText) noexcept
        : Text(InText)
    {
    }

    /// @brief Parses exactly one value, then requires end-of-input (whitespace aside).
    /// @param OutError Receives a human-readable reason when this returns `false`.
    bool Parse(FJsonValue& OutValue, std::string& OutError)
    {
        Pos   = 0;
        Error.clear();
        SkipBom();
        SkipWhitespace();
        if (!ParseValue(OutValue, 0))
        {
            OutError = Error.empty() ? std::string("syntax error") : Error;
            return false;
        }
        SkipWhitespace();
        if (Pos != Text.size())
        {
            OutError = "trailing characters after the root value";
            return false;
        }
        return true;
    }

private:
    [[nodiscard]] bool AtEnd() const noexcept { return Pos >= Text.size(); }
    [[nodiscard]] char Peek() const noexcept { return AtEnd() ? '\0' : Text[Pos]; }

    bool Fail(std::string_view Message)
    {
        if (Error.empty())
        {
            Error.assign(Message);
            Error.append(" (at byte ");
            Error.append(std::to_string(Pos));
            Error.push_back(')');
        }
        return false;
    }

    void SkipBom() noexcept
    {
        if (Text.size() >= 3 && static_cast<unsigned char>(Text[0]) == 0xEFu
            && static_cast<unsigned char>(Text[1]) == 0xBBu
            && static_cast<unsigned char>(Text[2]) == 0xBFu)
        {
            Pos = 3;
        }
    }

    void SkipWhitespace() noexcept
    {
        while (!AtEnd())
        {
            const char Character = Text[Pos];
            if (Character != ' ' && Character != '\t' && Character != '\n' && Character != '\r')
            {
                break;
            }
            ++Pos;
        }
    }

    bool Expect(std::string_view Literal)
    {
        if (Text.size() - Pos < Literal.size() || Text.compare(Pos, Literal.size(), Literal) != 0)
        {
            return Fail(std::string("expected '").append(Literal) + "'");
        }
        Pos += Literal.size();
        return true;
    }

    bool ParseValue(FJsonValue& OutValue, int Depth)
    {
        if (Depth > KJsonMaxDepth)
        {
            return Fail("nesting is deeper than the supported limit");
        }
        SkipWhitespace();
        if (AtEnd())
        {
            return Fail("unexpected end of input");
        }

        switch (Peek())
        {
        case '{':
            return ParseObject(OutValue, Depth);
        case '[':
            return ParseArray(OutValue, Depth);
        case '"':
            OutValue.Type = EJsonValueType::String;
            return ParseString(OutValue.Text);
        case 't':
            OutValue.Type  = EJsonValueType::Bool;
            OutValue.bBool = true;
            return Expect("true");
        case 'f':
            OutValue.Type  = EJsonValueType::Bool;
            OutValue.bBool = false;
            return Expect("false");
        case 'n':
            OutValue.Type = EJsonValueType::Null;
            return Expect("null");
        default:
            return ParseNumber(OutValue);
        }
    }

    bool ParseObject(FJsonValue& OutValue, int Depth)
    {
        OutValue.Type = EJsonValueType::Object;
        OutValue.Object.clear();
        ++Pos; // '{'
        SkipWhitespace();
        if (Peek() == '}')
        {
            ++Pos;
            return true;
        }

        for (;;)
        {
            SkipWhitespace();
            if (Peek() != '"')
            {
                return Fail("expected an object key");
            }
            std::string Key;
            if (!ParseString(Key))
            {
                return false;
            }
            SkipWhitespace();
            if (Peek() != ':')
            {
                return Fail("expected ':' after an object key");
            }
            ++Pos;

            FJsonValue Member;
            if (!ParseValue(Member, Depth + 1))
            {
                return false;
            }
            OutValue.Object.emplace_back(std::move(Key), std::move(Member));

            SkipWhitespace();
            if (Peek() == ',')
            {
                ++Pos;
                continue;
            }
            if (Peek() == '}')
            {
                ++Pos;
                return true;
            }
            return Fail("expected ',' or '}' in an object");
        }
    }

    bool ParseArray(FJsonValue& OutValue, int Depth)
    {
        OutValue.Type = EJsonValueType::Array;
        OutValue.Array.clear();
        ++Pos; // '['
        SkipWhitespace();
        if (Peek() == ']')
        {
            ++Pos;
            return true;
        }

        for (;;)
        {
            FJsonValue Element;
            if (!ParseValue(Element, Depth + 1))
            {
                return false;
            }
            OutValue.Array.push_back(std::move(Element));

            SkipWhitespace();
            if (Peek() == ',')
            {
                ++Pos;
                continue;
            }
            if (Peek() == ']')
            {
                ++Pos;
                return true;
            }
            return Fail("expected ',' or ']' in an array");
        }
    }

    bool ParseString(std::string& OutText)
    {
        OutText.clear();
        ++Pos; // opening quote
        while (!AtEnd())
        {
            const char Character = Text[Pos];
            if (Character == '"')
            {
                ++Pos;
                return true;
            }
            if (Character == '\\')
            {
                ++Pos;
                if (AtEnd())
                {
                    return Fail("unterminated escape sequence");
                }
                const char Escape = Text[Pos++];
                switch (Escape)
                {
                case '"': OutText.push_back('"'); break;
                case '\\': OutText.push_back('\\'); break;
                case '/': OutText.push_back('/'); break;
                case 'b': OutText.push_back('\b'); break;
                case 'f': OutText.push_back('\f'); break;
                case 'n': OutText.push_back('\n'); break;
                case 'r': OutText.push_back('\r'); break;
                case 't': OutText.push_back('\t'); break;
                case 'u':
                {
                    std::uint32_t CodePoint = 0;
                    if (!ParseHex4(CodePoint))
                    {
                        return false;
                    }
                    if (CodePoint >= 0xD800u && CodePoint <= 0xDBFFu)
                    {
                        // A UTF-16 high surrogate must be followed by `\uDC00..\uDFFF`.
                        if (Pos + 1 >= Text.size() || Text[Pos] != '\\' || Text[Pos + 1] != 'u')
                        {
                            return Fail("a high surrogate is not followed by a low surrogate");
                        }
                        Pos += 2;
                        std::uint32_t LowSurrogate = 0;
                        if (!ParseHex4(LowSurrogate) || LowSurrogate < 0xDC00u || LowSurrogate > 0xDFFFu)
                        {
                            return Fail("invalid low surrogate");
                        }
                        CodePoint = 0x10000u + ((CodePoint - 0xD800u) << 10)
                            + (LowSurrogate - 0xDC00u);
                    }
                    else if (CodePoint >= 0xDC00u && CodePoint <= 0xDFFFu)
                    {
                        return Fail("unexpected low surrogate");
                    }
                    AppendUtf8(OutText, CodePoint);
                    break;
                }
                default:
                    return Fail("unknown escape sequence");
                }
                continue;
            }
            if (static_cast<unsigned char>(Character) < 0x20u)
            {
                return Fail("a raw control character is not allowed inside a JSON string");
            }
            OutText.push_back(Character);
            ++Pos;
        }
        return Fail("unterminated string");
    }

    bool ParseHex4(std::uint32_t& OutValue)
    {
        if (Text.size() - Pos < 4)
        {
            return Fail("truncated \\u escape");
        }
        OutValue = 0;
        for (int Index = 0; Index < 4; ++Index)
        {
            const char Character = Text[Pos + static_cast<std::size_t>(Index)];
            std::uint32_t Nibble = 0;
            if (Character >= '0' && Character <= '9')
            {
                Nibble = static_cast<std::uint32_t>(Character - '0');
            }
            else if (Character >= 'a' && Character <= 'f')
            {
                Nibble = static_cast<std::uint32_t>(Character - 'a') + 10u;
            }
            else if (Character >= 'A' && Character <= 'F')
            {
                Nibble = static_cast<std::uint32_t>(Character - 'A') + 10u;
            }
            else
            {
                return Fail("a \\u escape contains a non-hex character");
            }
            OutValue = (OutValue << 4) | Nibble;
        }
        Pos += 4;
        return true;
    }

    static void AppendUtf8(std::string& OutText, std::uint32_t CodePoint)
    {
        if (CodePoint <= 0x7Fu)
        {
            OutText.push_back(static_cast<char>(CodePoint));
        }
        else if (CodePoint <= 0x7FFu)
        {
            OutText.push_back(static_cast<char>(0xC0u | (CodePoint >> 6)));
            OutText.push_back(static_cast<char>(0x80u | (CodePoint & 0x3Fu)));
        }
        else if (CodePoint <= 0xFFFFu)
        {
            OutText.push_back(static_cast<char>(0xE0u | (CodePoint >> 12)));
            OutText.push_back(static_cast<char>(0x80u | ((CodePoint >> 6) & 0x3Fu)));
            OutText.push_back(static_cast<char>(0x80u | (CodePoint & 0x3Fu)));
        }
        else
        {
            OutText.push_back(static_cast<char>(0xF0u | (CodePoint >> 18)));
            OutText.push_back(static_cast<char>(0x80u | ((CodePoint >> 12) & 0x3Fu)));
            OutText.push_back(static_cast<char>(0x80u | ((CodePoint >> 6) & 0x3Fu)));
            OutText.push_back(static_cast<char>(0x80u | (CodePoint & 0x3Fu)));
        }
    }

    bool ParseNumber(FJsonValue& OutValue)
    {
        const std::size_t Start   = Pos;
        if (Peek() == '-')
        {
            ++Pos;
        }
        if (AtEnd() || Peek() < '0' || Peek() > '9')
        {
            return Fail("expected a number");
        }

        // Integer part: RFC 8259 forbids a leading zero unless the number IS zero.
        if (Peek() == '0')
        {
            ++Pos;
        }
        else
        {
            while (!AtEnd() && Peek() >= '0' && Peek() <= '9')
            {
                ++Pos;
            }
        }

        if (Peek() == '.')
        {
            ++Pos;
            if (AtEnd() || Peek() < '0' || Peek() > '9')
            {
                return Fail("a fraction needs at least one digit");
            }
            while (!AtEnd() && Peek() >= '0' && Peek() <= '9')
            {
                ++Pos;
            }
        }
        if (Peek() == 'e' || Peek() == 'E')
        {
            ++Pos;
            if (Peek() == '+' || Peek() == '-')
            {
                ++Pos;
            }
            if (AtEnd() || Peek() < '0' || Peek() > '9')
            {
                return Fail("an exponent needs at least one digit");
            }
            while (!AtEnd() && Peek() >= '0' && Peek() <= '9')
            {
                ++Pos;
            }
        }

        OutValue.Type      = EJsonValueType::Number;
        OutValue.Text      = std::string(Text.substr(Start, Pos - Start));
        return true;
    }

    std::string_view Text;
    std::size_t      Pos = 0;
    std::string      Error;
};

// ── Number conversion helpers (shared by the reader) ─────────────────────────────────────────

/// @brief Parse the literal directly as its destination type. Never cast a rounded
/// double to an integer (UINT64_MAX, for example, rounds up to 2^64).
template<class Number>
[[nodiscard]] inline bool ParseJsonNumber(const FJsonValue& Value, Number& OutValue)
{
    if (Value.Type != EJsonValueType::Number)
        return false;

    const char* Begin = Value.Text.data();
    const char* End = Begin + Value.Text.size();
    if constexpr (requires { std::from_chars(Begin, End, OutValue); })
    {
        const auto Result = std::from_chars(Begin, End, OutValue);
        return Result.ec == std::errc{} && Result.ptr == End;
    }
    else
    {
        // As in Config, use the classic locale where floating from_chars is absent.
        std::istringstream Stream(Value.Text);
        Stream.imbue(std::locale::classic());
        return (Stream >> OutValue) && Stream.eof() && std::isfinite(OutValue);
    }
}

template<class Float>
[[nodiscard]] inline bool JsonToFloat(const FJsonValue& Value, Float& OutValue)
{
    if (Value.Type != EJsonValueType::String)
        return ParseJsonNumber(Value, OutValue);

    if (Value.Text == "NaN")
        OutValue = std::numeric_limits<Float>::quiet_NaN();
    else if (Value.Text == "Infinity")
        OutValue = std::numeric_limits<Float>::infinity();
    else if (Value.Text == "-Infinity")
        OutValue = -std::numeric_limits<Float>::infinity();
    else
        return false;
    return true;
}

// ── Writer ───────────────────────────────────────────────────────────────────────────────────

/// @brief Writes ONE value (scalar, string, guid, nested struct or array) as JSON text.
inline bool WriteJsonValue(const FReflectFieldDesc& Field, const void* Value, IReflectRegistry* Registry,
    int Depth, std::string& Out, std::string& OutError);

/// @brief Writes a whole object (`{ ... }`) for `Desc`, at indentation `Depth`.
inline bool WriteJsonObjectBody(const FReflectTypeDesc& Desc, const void* Instance,
    IReflectRegistry* Registry, int Depth, std::string& Out, std::string& OutError)
{
    if (Depth >= KJsonMaxDepth)
    {
        OutError = "json: nesting is deeper than the supported limit";
        return false;
    }
    if (Instance == nullptr)
    {
        OutError = "json: the instance pointer is null";
        return false;
    }

    Out.push_back('{');
    Out.push_back('\n');
    AppendJsonIndent(Out, Depth + 1);
    Out.append("\"$type\": ");
    AppendJsonString(Out, Desc.TypeName);
    Out.append(",\n");
    AppendJsonIndent(Out, Depth + 1);
    Out.append("\"$version\": ");
    Out.append(std::to_string(Desc.SchemaVersion));

    for (const FReflectFieldDesc& Field : Desc.Fields)
    {
        if (Field.Meta.bTransient)
        {
            continue; // runtime-only: never written, never read back
        }
        if (Field.Name.starts_with('$'))
        {
            OutError = "json: '$' is reserved for metadata";
            return false;
        }
        Out.append(",\n");
        AppendJsonIndent(Out, Depth + 1);
        AppendJsonString(Out, Field.Name);
        Out.append(": ");
        const auto* Address = static_cast<const std::byte*>(Instance) + Field.Offset;
        if (!WriteJsonValue(Field, Address, Registry, Depth + 1, Out, OutError))
        {
            return false;
        }
    }

    Out.push_back('\n');
    AppendJsonIndent(Out, Depth);
    Out.push_back('}');
    return true;
}

/// @brief The implementation of `WriteJsonValue` (see the declaration above).
inline bool WriteJsonValue(const FReflectFieldDesc& Field, const void* Value, IReflectRegistry* Registry,
    int Depth, std::string& Out, std::string& OutError)
{
    if (Depth > KJsonMaxDepth ||
        (Depth == KJsonMaxDepth && (Field.FieldType == EReflectFieldType::Vec2 ||
                                    Field.FieldType == EReflectFieldType::Vec3 ||
                                    Field.FieldType == EReflectFieldType::Vec4)))
    {
        OutError = "json: nesting is deeper than the supported limit";
        return false;
    }
    if (Value == nullptr)
    {
        OutError = "json: a field address is null";
        return false;
    }

    switch (Field.FieldType)
    {
    case EReflectFieldType::Bool:
    {
        std::uint8_t Raw = 0;
        std::memcpy(&Raw, Value, 1);
        Out.append(Raw == 0 ? "false" : "true");
        return true;
    }
    case EReflectFieldType::Int32:
    {
        std::int32_t Raw = 0;
        std::memcpy(&Raw, Value, 4);
        Out.append(std::to_string(Raw));
        return true;
    }
    case EReflectFieldType::UInt32:
    {
        std::uint32_t Raw = 0;
        std::memcpy(&Raw, Value, 4);
        Out.append(std::to_string(Raw));
        return true;
    }
    case EReflectFieldType::Int64:
    {
        std::int64_t Raw = 0;
        std::memcpy(&Raw, Value, 8);
        Out.append(std::to_string(Raw));
        return true;
    }
    case EReflectFieldType::UInt64:
    {
        std::uint64_t Raw = 0;
        std::memcpy(&Raw, Value, 8);
        Out.append(std::to_string(Raw));
        return true;
    }
    case EReflectFieldType::Float:
    {
        float Raw = 0.0f;
        std::memcpy(&Raw, Value, 4);
        AppendJsonFloat(Out, Raw);
        return true;
    }
    case EReflectFieldType::Double:
    {
        double Raw = 0.0;
        std::memcpy(&Raw, Value, 8);
        AppendJsonFloat(Out, Raw);
        return true;
    }
    case EReflectFieldType::String:
    {
        AppendJsonString(Out, *static_cast<const std::string*>(Value));
        return true;
    }
    case EReflectFieldType::Vec2:
    case EReflectFieldType::Vec3:
    case EReflectFieldType::Vec4:
    {
        const std::size_t Expected = (Field.FieldType == EReflectFieldType::Vec2) ? 8u
            : (Field.FieldType == EReflectFieldType::Vec3)                         ? 12u
                                                                                   : 16u;
        if (Field.Size != Expected)
        {
            OutError = "json: a Vec2/Vec3/Vec4 field has an unexpected size";
            return false;
        }
        Out.push_back('[');
        const auto* Raw = static_cast<const std::byte*>(Value);
        for (std::size_t Offset = 0; Offset < Expected; Offset += 4)
        {
            float Component = 0.0f;
            std::memcpy(&Component, Raw + Offset, 4);
            if (Offset > 0)
            {
                Out.append(", ");
            }
            AppendJsonFloat(Out, Component);
        }
        Out.push_back(']');
        return true;
    }
    case EReflectFieldType::Guid:
    {
        if (Field.Size != 16)
        {
            OutError = "json: a Guid field is not 16 bytes";
            return false;
        }
        AppendJsonString(Out, FormatJsonGuid(Value));
        return true;
    }
    case EReflectFieldType::Enum:
    {
        const std::int64_t Bits = LoadEnumBits(Value, Field.Size);
        for (const FReflectEnumEntry& Entry : Field.EnumEntries)
        {
            if (FitsEnum(Entry.Value, Field.Size) &&
                (Entry.Value == Bits || (Bits < 0 && Field.Size < 8 &&
                    Entry.Value == Bits + (std::int64_t{1} << (Field.Size * 8)))))
            {
                AppendJsonString(Out, Entry.Name);
                return true;
            }
        }
        Out.append(std::to_string(Bits)); // unlisted value: still round-trips as an integer
        return true;
    }
    case EReflectFieldType::Struct:
    {
        if (Field.SubTypeId == nullptr)
        {
            OutError = "json: a nested struct field carries no SubTypeId";
            return false;
        }
        FReflectTypeDesc SubDesc;
        if (Registry == nullptr || !Registry->GetTypeDesc(Field.SubTypeId, SubDesc)
            || SubDesc.Size != Field.Size)
        {
            OutError = "json: a nested struct registration is missing or has a different size";
            return false;
        }
        return WriteJsonObjectBody(SubDesc, Value, Registry, Depth, Out, OutError);
    }
    case EReflectFieldType::Array:
    {
        if (Field.ArrayOps.GetSize == nullptr || Field.ArrayOps.GetElementConst == nullptr)
        {
            OutError = "json: an array field carries no ArrayOps";
            return false;
        }
        const std::size_t Count = Field.ArrayOps.GetSize(Value);
        if (Count == 0)
        {
            Out.append("[]");
            return true;
        }

        FReflectFieldDesc ElementField;
        ElementField.FieldType   = Field.ElementType;
        ElementField.ElementSize = Field.ElementSize;
        ElementField.SubTypeId   = Field.SubTypeId;
        ElementField.Size        = Field.ElementSize;

        Out.append("[\n");
        for (std::size_t Index = 0; Index < Count; ++Index)
        {
            const void* Element = Field.ArrayOps.GetElementConst(Value, Index);
            if (Element == nullptr)
            {
                OutError = "json: an array element could not be addressed";
                return false;
            }
            AppendJsonIndent(Out, Depth + 1);
            if (!WriteJsonValue(ElementField, Element, Registry, Depth + 1, Out, OutError))
            {
                return false;
            }
            Out.append(Index + 1 < Count ? ",\n" : "\n");
        }
        AppendJsonIndent(Out, Depth);
        Out.push_back(']');
        return true;
    }
    default:
        OutError = "json: unknown field type";
        return false;
    }
}

/// @brief Serializes `Desc` / `Instance` into an indented JSON document (with a trailing newline).
inline bool WriteJsonDocument(const FReflectTypeDesc& Desc, const void* Instance,
    IReflectRegistry* Registry, std::string& Out, std::string& OutError)
{
    Out.clear();
    if (!WriteJsonObjectBody(Desc, Instance, Registry, 0, Out, OutError))
    {
        Out.clear();
        return false;
    }
    Out.push_back('\n');
    return true;
}

// ── Reader (applies a parsed tree onto an instance) ─────────────────────────────────────────

/// @brief Applies ONE parsed value onto one field / element destination.
inline bool ApplyJsonValue(const FReflectFieldDesc& Field, const FJsonValue& Value, void* Destination,
    IReflectRegistry* Registry, int Depth, std::string& OutError);

/// @brief Applies every recognized key of `Object` onto `Instance` (unknown keys are skipped whole).
inline bool ApplyJsonObject(const FReflectTypeDesc& Desc, void* Instance, const FJsonValue& Object,
    IReflectRegistry* Registry, bool bCountStats, FArchiveResult& Result, int Depth,
    std::string& OutError)
{
    if (Depth > KJsonMaxDepth)
    {
        OutError = "json: nesting is deeper than the supported limit";
        return false;
    }
    if (Object.Type != EJsonValueType::Object)
    {
        OutError = "json: expected an object for type '" + Desc.TypeName + "'";
        return false;
    }

    // Check all metadata before touching fields, even when it comes last.
    for (const auto& [Key, Meta] : Object.Object)
    {
        if (Key == "$type" && (Meta.Type != EJsonValueType::String || Meta.Text != Desc.TypeName))
        {
            OutError = "json: unexpected '$type'";
            return false;
        }
        if (Key == "$version")
        {
            std::uint32_t Version = 0;
            if (!ParseJsonNumber(Meta, Version))
            {
                OutError = "json: '$version' must be a 32-bit unsigned integer";
                return false;
            }
            if (bCountStats)
                Result.SourceVersion = Version;
        }
    }

    for (const auto& Member : Object.Object)
    {
        // `$type` / `$version` (and any future `$`-prefixed metadata) are not schema fields.
        if (!Member.first.empty() && Member.first.front() == '$')
        {
            continue;
        }

        const FReflectFieldDesc* Target = Desc.FindField(Member.first);
        if (Target == nullptr || Target->Meta.bTransient)
        {
            if (bCountStats)
            {
                ++Result.FieldsSkipped; // unknown / retired / runtime-only: skipped, never applied
            }
            continue;
        }

        auto* Destination = static_cast<std::byte*>(Instance) + Target->Offset;
        if (!ApplyJsonValue(*Target, Member.second, Destination, Registry, Depth + 1, OutError))
        {
            return false;
        }
        if (bCountStats)
        {
            ++Result.FieldsRead;
        }
    }
    return true;
}

/// @brief The implementation of `ApplyJsonValue` (see the declaration above).
inline bool ApplyJsonValue(const FReflectFieldDesc& Field, const FJsonValue& Value, void* Destination,
    IReflectRegistry* Registry, int Depth, std::string& OutError)
{
    const auto Fail = [&OutError, &Field](std::string_view Expectation)
    {
        OutError = "json: field '" + Field.Name + "' expects " + std::string(Expectation);
        return false;
    };

    switch (Field.FieldType)
    {
    case EReflectFieldType::Bool:
    {
        if (Value.Type != EJsonValueType::Bool)
        {
            return Fail("a boolean");
        }
        const bool Decoded = Value.bBool;
        std::memcpy(Destination, &Decoded, 1);
        return true;
    }
    case EReflectFieldType::Int32:
    {
        std::int64_t Number = 0;
        if (!ParseJsonNumber(Value, Number))
        {
            return Fail("a 32-bit signed integer");
        }
        if (Number < -2147483648ll || Number > 2147483647ll)
        {
            return Fail("a 32-bit signed integer (the value is out of range)");
        }
        const auto Narrow = static_cast<std::int32_t>(Number);
        std::memcpy(Destination, &Narrow, 4);
        return true;
    }
    case EReflectFieldType::UInt32:
    {
        std::uint64_t Number = 0;
        if (!ParseJsonNumber(Value, Number) || Number > 4294967295ull)
        {
            return Fail("a 32-bit unsigned integer");
        }
        const auto Narrow = static_cast<std::uint32_t>(Number);
        std::memcpy(Destination, &Narrow, 4);
        return true;
    }
    case EReflectFieldType::Int64:
    {
        std::int64_t Number = 0;
        if (!ParseJsonNumber(Value, Number))
        {
            return Fail("a 64-bit signed integer");
        }
        std::memcpy(Destination, &Number, 8);
        return true;
    }
    case EReflectFieldType::UInt64:
    {
        std::uint64_t Number = 0;
        if (!ParseJsonNumber(Value, Number))
        {
            return Fail("a 64-bit unsigned integer");
        }
        std::memcpy(Destination, &Number, 8);
        return true;
    }
    case EReflectFieldType::Float:
    {
        float Number = 0.0f;
        if (!JsonToFloat(Value, Number))
        {
            return Fail("a number");
        }
        std::memcpy(Destination, &Number, 4);
        return true;
    }
    case EReflectFieldType::Double:
    {
        double Number = 0.0;
        if (!JsonToFloat(Value, Number))
        {
            return Fail("a number");
        }
        std::memcpy(Destination, &Number, 8);
        return true;
    }
    case EReflectFieldType::String:
    {
        if (Value.Type != EJsonValueType::String)
        {
            return Fail("a string");
        }
        *static_cast<std::string*>(Destination) = Value.Text;
        return true;
    }
    case EReflectFieldType::Vec2:
    case EReflectFieldType::Vec3:
    case EReflectFieldType::Vec4:
    {
        const std::size_t Components = (Field.FieldType == EReflectFieldType::Vec2) ? 2u
            : (Field.FieldType == EReflectFieldType::Vec3)                           ? 3u
                                                                                     : 4u;
        if (Field.Size != Components * sizeof(float))
        {
            return Fail("a vector of the reflected size");
        }
        if (Value.Type != EJsonValueType::Array || Value.Array.size() != Components)
        {
            return Fail("an array of the vector's component count");
        }
        auto* Raw = static_cast<std::byte*>(Destination);
        for (std::size_t Index = 0; Index < Components; ++Index)
        {
            float Component = 0.0f;
            if (!JsonToFloat(Value.Array[Index], Component))
            {
                return Fail("only numbers inside a vector");
            }
            std::memcpy(Raw + Index * 4, &Component, 4);
        }
        return true;
    }
    case EReflectFieldType::Guid:
    {
        if (Field.Size != 16)
        {
            return Fail("a 16-byte guid");
        }
        if (Value.Type != EJsonValueType::String || !ParseJsonGuid(Value.Text, Destination))
        {
            return Fail("32 hex characters");
        }
        return true;
    }
    case EReflectFieldType::Enum:
    {
        if (Value.Type == EJsonValueType::String)
        {
            for (const FReflectEnumEntry& Entry : Field.EnumEntries)
            {
                if (Entry.Name == Value.Text && FitsEnum(Entry.Value, Field.Size))
                {
                    StoreEnumBits(Destination, Field.Size, Entry.Value);
                    return true;
                }
            }
            return Fail("a known enumerator name (or an integer)");
        }
        std::int64_t Number = 0;
        if (!ParseJsonNumber(Value, Number) || !FitsEnum(Number, Field.Size))
        {
            return Fail("an enumerator name or an in-range integer");
        }
        StoreEnumBits(Destination, Field.Size, Number);
        return true;
    }
    case EReflectFieldType::Struct:
    {
        if (Field.SubTypeId == nullptr)
        {
            return Fail("a nested struct, but the descriptor carries no SubTypeId");
        }
        FReflectTypeDesc SubDesc;
        if (Registry == nullptr || !Registry->GetTypeDesc(Field.SubTypeId, SubDesc)
            || SubDesc.Size != Field.Size)
        {
            return Fail("a registered nested struct of matching size");
        }
        if (Value.Type != EJsonValueType::Object)
        {
            return Fail("an object");
        }
        FArchiveResult Ignored;
        return ApplyJsonObject(SubDesc, Destination, Value, Registry, false, Ignored, Depth,
            OutError);
    }
    case EReflectFieldType::Array:
    {
        if (Field.ArrayOps.Resize == nullptr || Field.ArrayOps.GetElement == nullptr)
        {
            return Fail("an array, but the descriptor carries no ArrayOps");
        }
        if (Value.Type != EJsonValueType::Array)
        {
            return Fail("an array");
        }

        FReflectFieldDesc ElementField;
        ElementField.FieldType   = Field.ElementType;
        ElementField.ElementSize = Field.ElementSize;
        ElementField.SubTypeId   = Field.SubTypeId;
        ElementField.Size        = Field.ElementSize;

        Field.ArrayOps.Resize(Destination, Value.Array.size());
        for (std::size_t Index = 0; Index < Value.Array.size(); ++Index)
        {
            void* Element = Field.ArrayOps.GetElement(Destination, Index);
            if (Element == nullptr)
            {
                return Fail("an addressable array element");
            }
            if (!ApplyJsonValue(ElementField, Value.Array[Index], Element, Registry, Depth + 1,
                    OutError))
            {
                return false;
            }
        }
        return true;
    }
    default:
        return Fail("a supported field type");
    }
}

/// @brief Parses `JsonText` and applies it onto `Instance` (absent fields keep their C++ values).
/// @note Records `SourceVersion` from `"$version"` and the top-level `FieldsRead` / `FieldsSkipped`.
inline bool ReadJsonDocument(const FReflectTypeDesc& Desc, IReflectRegistry* Registry, void* Instance,
    std::string_view JsonText, FArchiveResult& Result, std::string& OutError)
{
    FJsonValue               Root;
    std::string              ParseError;
    FJsonParser              Parser(JsonText);
    if (!Parser.Parse(Root, ParseError))
    {
        OutError = "json: " + ParseError;
        return false;
    }
    if (Root.Type != EJsonValueType::Object)
    {
        OutError = "json: the root value must be an object";
        return false;
    }

    Result.SourceVersion = 0;
    return ApplyJsonObject(Desc, Instance, Root, Registry, true, Result, 0, OutError);
}

} // namespace Maho::ArchiveDetail
