// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Implementation of named template substitution and `#line` -> `(Section, Line)` mapping.

#include "MaterialTemplate.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::MaterialDetail
{

namespace
{

[[nodiscard]] bool MatchesAt(std::string_view Text, std::size_t Offset, std::string_view Prefix) noexcept
{
	if (Offset + Prefix.size() > Text.size())
	{
		return false;
	}
	for (std::size_t I = 0; I < Prefix.size(); ++I)
	{
		if (Text[Offset + I] != Prefix[I])
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] constexpr bool IsAsciiDigit(char Ch) noexcept
{
	return Ch >= '0' && Ch <= '9';
}

} // namespace

std::vector<FCodeBlockLineAnchor> BuildCodeBlockAnchors(const FMaterialAsset& Master)
{
	std::vector<std::string> Names;
	Names.reserve(Master.CodeBlocks.size());
	for (const FMaterialCodeBlock& Block : Master.CodeBlocks)
	{
		if (!Block.Name.empty())
		{
			Names.push_back(Block.Name);
		}
	}
	std::sort(Names.begin(), Names.end());
	Names.erase(std::unique(Names.begin(), Names.end()), Names.end());

	std::vector<FCodeBlockLineAnchor> Anchors;
	Anchors.reserve(Names.size());
	for (std::uint32_t I = 0; I < static_cast<std::uint32_t>(Names.size()); ++I)
	{
		Anchors.push_back(FCodeBlockLineAnchor{ std::move(Names[I]), GetCodeBlockLineBase(I) });
	}
	return Anchors;
}

bool ApplyNamedTemplate(std::string_view TemplateText,
	const std::vector<std::pair<std::string, std::string>>& Params,
	std::string& OutText, std::string& OutError)
{
	OutText.clear();
	OutError.clear();
	OutText.reserve(TemplateText.size() + 256u);

	std::size_t Cursor = 0;
	while (Cursor < TemplateText.size())
	{
		const char Ch = TemplateText[Cursor];
		if (Ch != '%')
		{
			OutText.push_back(Ch);
			++Cursor;
			continue;
		}
		if (MatchesAt(TemplateText, Cursor, "%%"))
		{
			OutText.push_back('%');
			Cursor += 2u;
			continue;
		}
		if (MatchesAt(TemplateText, Cursor, "%{"))
		{
			const std::size_t NameBegin = Cursor + 2u;
			const std::size_t NameEnd   = TemplateText.find('}', NameBegin);
			if (NameEnd == std::string_view::npos)
			{
				OutError = "unterminated %{ placeholder";
				return false;
			}
			const std::string_view Name = TemplateText.substr(NameBegin, NameEnd - NameBegin);
			const std::string*     Repl = nullptr;
			for (const auto& Entry : Params)
			{
				if (Entry.first == Name)
				{
					Repl = &Entry.second;
					break;
				}
			}
			if (Repl == nullptr)
			{
				OutError = "unknown template placeholder %{" + std::string(Name) + "}";
				return false;
			}
			OutText.append(*Repl);
			Cursor = NameEnd + 1u;
			continue;
		}
		OutText.push_back('%');
		++Cursor;
	}
	return true;
}

bool MapCompilerDiagnostics(const std::vector<FCodeBlockLineAnchor>& Anchors,
	std::string_view RawLog, std::string_view ShaderName,
	FMaterialCompileDiagnostic& OutDiag)
{
	OutDiag.bSuccess = false;
	OutDiag.Section  = KTemplateSection;
	OutDiag.Line     = 0;
	OutDiag.Column   = 0;
	OutDiag.Message.clear();
	OutDiag.RawCompilerLog.assign(RawLog.data(), RawLog.size());

	std::size_t LineBegin = 0;
	while (LineBegin <= RawLog.size())
	{
		std::size_t LineEnd = RawLog.find('\n', LineBegin);
		if (LineEnd == std::string_view::npos)
		{
			LineEnd = RawLog.size();
		}
		std::string_view LogLine = RawLog.substr(LineBegin, (LineEnd > LineBegin) ? (LineEnd - LineBegin) : 0u);
		while (!LogLine.empty() && (LogLine.back() == '\r' || LogLine.back() == '\n'))
		{
			LogLine.remove_suffix(1u);
		}

		if (!LogLine.empty() && !ShaderName.empty())
		{
			std::size_t SearchFrom = 0;
			while (SearchFrom < LogLine.size())
			{
				const std::size_t NamePos = LogLine.find(ShaderName, SearchFrom);
				if (NamePos == std::string_view::npos)
				{
					break;
				}
				std::size_t Cursor = NamePos + ShaderName.size();
				if (Cursor >= LogLine.size() || LogLine[Cursor] != ':')
				{
					SearchFrom = NamePos + 1u;
					continue;
				}
				++Cursor;

				std::uint32_t Number     = 0;
				bool          bHasDigits = false;
				while (Cursor < LogLine.size() && IsAsciiDigit(LogLine[Cursor]))
				{
					Number     = Number * 10u + static_cast<std::uint32_t>(LogLine[Cursor] - '0');
					bHasDigits = true;
					++Cursor;
				}
				if (!bHasDigits)
				{
					SearchFrom = NamePos + 1u;
					continue;
				}

				std::uint32_t Column     = 0;
				bool          bHasColumn = false;
				if (Cursor < LogLine.size() && LogLine[Cursor] == ':')
				{
					std::size_t ColCursor = Cursor + 1u;
					while (ColCursor < LogLine.size() && IsAsciiDigit(LogLine[ColCursor]))
					{
						Column     = Column * 10u + static_cast<std::uint32_t>(LogLine[ColCursor] - '0');
						bHasColumn = true;
						++ColCursor;
					}
				}

				std::string   Section      = KTemplateSection;
				std::uint32_t RelativeLine = 0;
				bool          bAttributed  = false;
				for (const FCodeBlockLineAnchor& Anchor : Anchors)
				{
					if (Number >= Anchor.LineBase && Number < (Anchor.LineBase + KMaterialMaxBlockLines))
					{
						Section      = Anchor.Name;
						RelativeLine = Number - Anchor.LineBase + 1u;
						bAttributed  = true;
						break;
					}
				}

				std::string_view Msg = LogLine;
				for (const char* Marker : { "error: ", "warning: " })
				{
					const std::size_t MarkerPos = LogLine.find(Marker);
					if (MarkerPos != std::string_view::npos)
					{
						Msg = LogLine.substr(MarkerPos + std::string_view(Marker).size());
						break;
					}
				}

				OutDiag.Section = std::move(Section);
				OutDiag.Line    = RelativeLine;
				OutDiag.Column  = bHasColumn ? Column : 0u;
				OutDiag.Message.assign(Msg.data(), Msg.size());
				return bAttributed;
			}
		}

		if (LineEnd >= RawLog.size())
		{
			break;
		}
		LineBegin = LineEnd + 1u;
	}

	OutDiag.Message = RawLog.empty()
		? std::string("GLSL compiler failed without diagnostic output")
		: std::string(RawLog.substr(0, RawLog.find('\n')));
	return false;
}

} // namespace Maho::MaterialDetail
