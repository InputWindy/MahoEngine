#pragma once

#include <windows.h>
#include <climits>
#include <string>
#include <string_view>
#include <system_error>

namespace Maho::HAL::Detail
{
inline std::wstring ToWide(std::string_view text, std::error_code& ec)
{
    ec.clear();
    if (text.empty())
        return {};
    if (text.size() > INT_MAX || text.find('\0') != text.npos)
    {
        ec = std::make_error_code(std::errc::invalid_argument);
        return {};
    }
    const auto length = static_cast<int>(text.size());
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, nullptr, 0);
    std::wstring result(size, L'\0');
    if (!size || !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, result.data(), size))
    {
        ec = std::make_error_code(std::errc::illegal_byte_sequence);
        return {};
    }
    return result;
}

inline std::string ToUtf8(std::wstring_view text, std::error_code& ec)
{
    ec.clear();
    if (text.empty())
        return {};
    if (text.size() > INT_MAX || text.find(L'\0') != text.npos)
    {
        ec = std::make_error_code(std::errc::invalid_argument);
        return {};
    }
    const auto length = static_cast<int>(text.size());
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length, nullptr, 0, nullptr, nullptr);
    std::string result(size, '\0');
    if (!size || !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length, result.data(), size, nullptr, nullptr))
    {
        ec = std::make_error_code(std::errc::illegal_byte_sequence);
        return {};
    }
    return result;
}
} // namespace Maho::HAL::Detail
