#pragma once

#include "lkvm/net_win_util.hpp"

#include <filesystem>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace obs_lkvm {

inline std::string get_plugin_directory_utf8() {
    HMODULE self_mod = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&get_plugin_directory_utf8),
            &self_mod)) {
        return {};
    }
    wchar_t path_buf[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(self_mod, path_buf, static_cast<DWORD>(std::size(path_buf)));
    if (len == 0 || len >= std::size(path_buf)) {
        return {};
    }
    const std::wstring dir = std::filesystem::path(path_buf).parent_path().wstring();
    return lkvm::detail::wide_to_utf8(dir.c_str(), static_cast<int>(dir.size()));
}

} // namespace obs_lkvm
