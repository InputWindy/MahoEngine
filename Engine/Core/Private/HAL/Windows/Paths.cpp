#include "../PathsInternal.h"
#include <windows.h>
#include <shlobj.h>
#include <memory>
#include <string>

namespace Maho::HAL
{
std::filesystem::path GetExecutablePath(std::error_code& ec)
{
    ec.clear();
    std::wstring path(MAX_PATH, L'\0');
    for (;;)
    {
        const auto count = ::GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (!count)
        {
            ec = std::error_code(static_cast<int>(::GetLastError()), std::system_category());
            return {};
        }
        if (count < path.size())
        {
            path.resize(count);
            return path;
        }
        path.resize(path.size() * 2);
    }
}

std::filesystem::path Detail::GetApplicationRoot(EApplicationDirectory, std::error_code& ec)
{
    PWSTR raw = nullptr;
    const auto hr = ::SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, nullptr, &raw);
    std::unique_ptr<wchar_t, decltype(&::CoTaskMemFree)> folder(raw, ::CoTaskMemFree);
    if (FAILED(hr))
    {
        ec = std::error_code(HRESULT_FACILITY(hr) == FACILITY_WIN32 ? HRESULT_CODE(hr) : hr,
                             std::system_category());
        return {};
    }
    return raw ? std::filesystem::path(raw) : std::filesystem::path{};
}
} // namespace Maho::HAL
