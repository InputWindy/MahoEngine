// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Zero-dependency UTF-8 JSON emitter and lightweight request-JSON parser private to `MahoInspect`.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iomanip>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>

namespace Maho::InspectDetail
{

[[nodiscard]] inline std::string EscapeJsonString(std::string_view Input)
{
	std::string Out;
	Out.reserve(Input.size() + 8u);
	for (const unsigned char Ch : Input)
	{
		switch (Ch)
		{
		case '"':  Out += "\\\""; break;
		case '\\': Out += "\\\\"; break;
		case '\b': Out += "\\b"; break;
		case '\f': Out += "\\f"; break;
		case '\n': Out += "\\n"; break;
		case '\r': Out += "\\r"; break;
		case '\t': Out += "\\t"; break;
		default:
			if (Ch < 0x20u)
			{
				char Buf[8];
				std::snprintf(Buf, sizeof(Buf), "\\u%04x", static_cast<unsigned>(Ch));
				Out += Buf;
			}
			else
			{
				Out.push_back(static_cast<char>(Ch));
			}
			break;
		}
	}
	return Out;
}

[[nodiscard]] inline std::string QuoteJson(std::string_view Input)
{
	std::string Out;
	Out.reserve(Input.size() + 2u);
	Out.push_back('"');
	Out += EscapeJsonString(Input);
	Out.push_back('"');
	return Out;
}

[[nodiscard]] inline std::string FormatJsonDouble(double V)
{
	if (!std::isfinite(V))
	{
		return "null";
	}
	char Buf[64];
	std::snprintf(Buf, sizeof(Buf), "%.4f", V);
	return std::string(Buf);
}

[[nodiscard]] inline std::string BytesToHex(const std::byte* Data, std::size_t Size, std::size_t MaxBytes = 64)
{
	static constexpr char KHex[] = "0123456789abcdef";
	const std::size_t Count = (Size < MaxBytes) ? Size : MaxBytes;
	std::string Out;
	Out.reserve(Count * 2u + 8u);
	for (std::size_t I = 0; I < Count; ++I)
	{
		const std::uint8_t B = static_cast<std::uint8_t>(Data[I]);
		Out.push_back(KHex[(B >> 4u) & 0xFu]);
		Out.push_back(KHex[B & 0xFu]);
	}
	if (Size > MaxBytes)
	{
		Out += "...";
	}
	return Out;
}

[[nodiscard]] inline std::string FormatHex64(std::uint64_t V)
{
	char Buf[24];
	std::snprintf(Buf, sizeof(Buf), "0x%016llx", static_cast<unsigned long long>(V));
	return std::string(Buf);
}

/// @brief Minimal string-field extractor for flat JSON IPC request envelopes (`{"id":"...","path":"...","body":"..."}`).
[[nodiscard]] inline bool ExtractJsonStringField(std::string_view Json, std::string_view FieldName,
	std::string& OutValue)
{
	OutValue.clear();
	std::string Pattern;
	Pattern.reserve(FieldName.size() + 3u);
	Pattern.push_back('"');
	Pattern.append(FieldName.data(), FieldName.size());
	Pattern.push_back('"');

	std::size_t Pos = 0;
	while ((Pos = Json.find(Pattern, Pos)) != std::string_view::npos)
	{
		std::size_t Cur = Pos + Pattern.size();
		while (Cur < Json.size() && (Json[Cur] == ' ' || Json[Cur] == '\t' || Json[Cur] == '\r' || Json[Cur] == '\n'))
		{
			++Cur;
		}
		if (Cur >= Json.size() || Json[Cur] != ':')
		{
			Pos += Pattern.size();
			continue;
		}
		++Cur;
		while (Cur < Json.size() && (Json[Cur] == ' ' || Json[Cur] == '\t' || Json[Cur] == '\r' || Json[Cur] == '\n'))
		{
			++Cur;
		}
		if (Cur >= Json.size() || Json[Cur] != '"')
		{
			return false;
		}
		++Cur;
		std::string Decoded;
		while (Cur < Json.size())
		{
			const char Ch = Json[Cur++];
			if (Ch == '"')
			{
				OutValue = std::move(Decoded);
				return true;
			}
			if (Ch == '\\' && Cur < Json.size())
			{
				const char Esc = Json[Cur++];
				switch (Esc)
				{
				case '"':  Decoded.push_back('"'); break;
				case '\\': Decoded.push_back('\\'); break;
				case '/':  Decoded.push_back('/'); break;
				case 'b':  Decoded.push_back('\b'); break;
				case 'f':  Decoded.push_back('\f'); break;
				case 'n':  Decoded.push_back('\n'); break;
				case 'r':  Decoded.push_back('\r'); break;
				case 't':  Decoded.push_back('\t'); break;
				default:   Decoded.push_back(Esc); break;
				}
			}
			else
			{
				Decoded.push_back(Ch);
			}
		}
		return false;
	}
	return false;
}

[[nodiscard]] inline std::string UrlDecode(std::string_view In)
{
	auto HexVal = [](char C) noexcept -> int
	{
		if (C >= '0' && C <= '9') return C - '0';
		if (C >= 'a' && C <= 'f') return 10 + (C - 'a');
		if (C >= 'A' && C <= 'F') return 10 + (C - 'A');
		return -1;
	};
	std::string Out;
	Out.reserve(In.size());
	for (std::size_t I = 0; I < In.size(); ++I)
	{
		if (In[I] == '%' && I + 2u < In.size())
		{
			const int Hi = HexVal(In[I + 1u]);
			const int Lo = HexVal(In[I + 2u]);
			if (Hi >= 0 && Lo >= 0)
			{
				Out.push_back(static_cast<char>((Hi << 4) | Lo));
				I += 2u;
				continue;
			}
		}
		else if (In[I] == '+')
		{
			Out.push_back(' ');
			continue;
		}
		Out.push_back(In[I]);
	}
	return Out;
}

inline void ParseUriIntoQuery(std::string_view Uri, std::string& OutPath,
	std::unordered_map<std::string, std::string>& OutParams)
{
	OutParams.clear();
	const std::size_t QPos = Uri.find('?');
	std::string_view RawPath = (QPos == std::string_view::npos) ? Uri : Uri.substr(0, QPos);
	while (RawPath.size() > 1u && RawPath.back() == '/')
	{
		RawPath.remove_suffix(1u);
	}
	if (RawPath.empty())
	{
		OutPath = "/";
	}
	else if (RawPath.front() != '/')
	{
		OutPath.assign(1u, '/');
		OutPath.append(RawPath.data(), RawPath.size());
	}
	else
	{
		OutPath.assign(RawPath.data(), RawPath.size());
	}

	if (QPos == std::string_view::npos)
	{
		return;
	}
	std::string_view QueryStr = Uri.substr(QPos + 1u);
	while (!QueryStr.empty())
	{
		const std::size_t Amp = QueryStr.find('&');
		const std::string_view Pair = (Amp == std::string_view::npos) ? QueryStr : QueryStr.substr(0, Amp);
		if (!Pair.empty())
		{
			const std::size_t Eq = Pair.find('=');
			if (Eq == std::string_view::npos)
			{
				OutParams[UrlDecode(Pair)] = "true";
			}
			else
			{
				OutParams[UrlDecode(Pair.substr(0, Eq))] = UrlDecode(Pair.substr(Eq + 1u));
			}
		}
		if (Amp == std::string_view::npos) { break; }
		QueryStr.remove_prefix(Amp + 1u);
	}
}

} // namespace Maho::InspectDetail
