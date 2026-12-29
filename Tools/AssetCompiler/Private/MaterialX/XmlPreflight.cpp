// Copyright (c) 2026 Maho Engine contributors.
#include "XmlPreflight.h"

#include <MaterialXFormat/External/PugiXML/pugixml.hpp>

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <string>

namespace Maho::AssetCompiler::Detail
{
namespace
{
constexpr std::size_t MaxBytes = 4 * 1024 * 1024;
constexpr std::size_t MaxElements = 32 * 1024;
constexpr unsigned MaxDepth = 64;

[[noreturn]] void Invalid(std::ptrdiff_t Offset, const std::string& Reason)
{
    throw std::runtime_error("MaterialX XML at byte " + std::to_string(Offset) + ": " + Reason);
}

bool IsXmlCharacter(std::uint32_t Code)
{
    return Code == '\t' || Code == '\n' || Code == '\r' ||
        (Code >= 0x20 && Code <= 0xd7ff) || (Code >= 0xe000 && Code <= 0xfffd) ||
        (Code >= 0x10000 && Code <= 0x10ffff);
}

// Pugixml accepts unknown entities literally and decodes &#0; to a string
// terminator. Check references before inspecting decoded names and attributes.
bool ValidReference(std::string_view Name)
{
    if (!Name.starts_with('#'))
        return Name == "amp" || Name == "lt" || Name == "gt" || Name == "quot" || Name == "apos";
    const bool Hex = Name.starts_with("#x");
    const char* End = Name.data() + Name.size();
    std::uint32_t Code = 0;
    const auto Result = std::from_chars(Name.data() + (Hex ? 2 : 1), End, Code, Hex ? 16 : 10);
    return Result.ec == std::errc{} && Result.ptr == End && IsXmlCharacter(Code);
}

void CheckCharacters(std::string_view Xml)
{
    bool InComment = false;
    char Quote = 0;
    for (std::size_t I = 0; I < Xml.size(); ++I)
    {
        const auto Byte = static_cast<unsigned char>(Xml[I]);
        if (Byte >= 0x80)
        {
            const unsigned Count = Byte < 0xe0 ? 1 : Byte < 0xf0 ? 2 : 3;
            if (Byte < 0xc2 || Byte > 0xf4 || Xml.size() - I <= Count)
                Invalid(I, "invalid UTF-8");
            std::uint32_t Code = Byte & (0x3fu >> Count);
            for (unsigned J = 0; J < Count; ++J)
            {
                const auto Next = static_cast<unsigned char>(Xml[++I]);
                if ((Next & 0xc0) != 0x80)
                    Invalid(I, "invalid UTF-8 continuation");
                Code = (Code << 6) | (Next & 0x3f);
            }
            if ((Count == 2 && Code < 0x800) || (Count == 3 && Code < 0x10000) || !IsXmlCharacter(Code))
                Invalid(I - Count, "invalid UTF-8 XML character");
        }
        else if (Byte < 0x20 && !IsXmlCharacter(Byte))
            Invalid(I, "invalid control character");
        else if (InComment)
        {
            if (Byte == '-' && Xml.substr(I).starts_with("-->"))
                InComment = false;
        }
        else if (Byte == '<')
        {
            if (Quote)
                Invalid(I, "unescaped '<' in attribute");
            InComment = Xml.substr(I).starts_with("<!--");
        }
        else if (Byte == '\'' || Byte == '"')
        {
            if (!Quote || Quote == Xml[I])
                Quote = Quote ? 0 : Xml[I];
        }
        else if (Byte == '&')
        {
            const auto End = Xml.find(';', I + 1);
            if (End == Xml.npos || !ValidReference(Xml.substr(I + 1, End - I - 1)))
                Invalid(I, "unknown or invalid XML entity");
            I = End;
        }
    }
}

void CheckDeclaration(pugi::xml_node Node)
{
    auto Field = Node.first_attribute();
    if (std::string_view(Node.name()) != "xml" || std::string_view(Field.name()) != "version" ||
        std::string_view(Field.value()) != "1.0")
        Invalid(Node.offset_debug(), "expected an XML 1.0 declaration");
    Field = Field.next_attribute();
    if (std::string_view(Field.name()) == "encoding")
    {
        const std::string_view Encoding = Field.value();
        if (Encoding.size() != 5 || (Encoding[0] != 'u' && Encoding[0] != 'U') ||
            (Encoding[1] != 't' && Encoding[1] != 'T') || (Encoding[2] != 'f' && Encoding[2] != 'F') ||
            !Encoding.ends_with("-8"))
            Invalid(Node.offset_debug(), "expected UTF-8 encoding");
        Field = Field.next_attribute();
    }
    if (std::string_view(Field.name()) == "standalone" &&
        (std::string_view(Field.value()) == "yes" || std::string_view(Field.value()) == "no"))
        Field = Field.next_attribute();
    if (Field)
        Invalid(Node.offset_debug(), "invalid XML declaration");
}

void CheckAttributes(pugi::xml_node Node)
{
    std::set<std::string_view> Attributes;
    for (const auto Attribute : Node.attributes())
    {
        const std::string_view Key = Attribute.name();
        if (!Attributes.insert(Key).second)
            Invalid(Node.offset_debug(), "duplicate attribute '" + std::string(Key) + "'");
        if (Key == "href" || Key.ends_with(":href") || Key == "xml:base")
            Invalid(Node.offset_debug(), "external XML references are unsupported");
    }
}

void CheckChildren(pugi::xml_node Parent, unsigned Depth, std::size_t& Count)
{
    std::set<std::string_view> Names;
    for (const auto Child : Parent.children())
    {
        if (Child.type() == pugi::node_comment)
        {
            const std::string_view Text = Child.value();
            if (Text.find("--") != Text.npos || Text.ends_with('-'))
                Invalid(Child.offset_debug(), "invalid XML comment");
            continue;
        }
        if (Child.type() == pugi::node_declaration && Depth == 0 && Child == Parent.first_child())
        {
            CheckDeclaration(Child);
            continue;
        }
        if (Child.type() == pugi::node_doctype)
            Invalid(Child.offset_debug(), "DTD is unsupported");
        if (Child.type() != pugi::node_element)
            Invalid(Child.offset_debug(), "unexpected text or processing instruction");
        if (Depth == MaxDepth)
            Invalid(Child.offset_debug(), "element depth exceeds 64");
        if (++Count > MaxElements)
            Invalid(Child.offset_debug(), "element count exceeds 32768");

        const std::string_view Tag = Child.name();
        if (Tag == "include" || Tag == "xinclude" || Tag.ends_with(":include"))
            Invalid(Child.offset_debug(), "XInclude is unsupported");
        CheckAttributes(Child);
        if (Depth == 0)
        {
            if (Count != 1 || Tag != "materialx")
                Invalid(Child.offset_debug(), "expected a single <materialx> root");
        }
        else
        {
            const std::string_view Name = Child.attribute("name").value();
            if (Name.empty())
                Invalid(Child.offset_debug(), "missing child name on <" + std::string(Tag) + ">");
            if (!Names.insert(Name).second)
                Invalid(Child.offset_debug(), "duplicate child name '" + std::string(Name) + "'");
        }
        CheckChildren(Child, Depth + 1, Count);
    }
}
} // namespace

void CheckMaterialXXml(std::string_view Xml)
{
    if (Xml.size() > MaxBytes)
        throw std::runtime_error("MaterialX XML exceeds 4 MiB");
    CheckCharacters(Xml);
    pugi::xml_document Document;
    // Fragment mode preserves stray text outside the root for explicit rejection.
    const auto Result = Document.load_buffer(Xml.data(), Xml.size(),
        pugi::parse_full | pugi::parse_fragment, pugi::encoding_utf8);
    if (!Result)
        Invalid(Result.offset, Result.description());
    if (Document.first_child().type() == pugi::node_declaration &&
        !Xml.starts_with("<?xml") && !Xml.starts_with("\xef\xbb\xbf<?xml"))
        Invalid(0, "XML declaration must appear first");
    std::size_t Count = 0;
    CheckChildren(Document, 0, Count);
    if (!Count)
        Invalid(0, "missing <materialx> root");
}
} // namespace Maho::AssetCompiler::Detail
