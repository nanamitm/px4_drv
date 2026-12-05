// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <string>
#include <cwctype>
#include <vector>

namespace installer {
inline bool equal(const std::wstring& a, const std::wstring& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::towupper(a[i]) != std::towupper(b[i])) return false;
    return true;
}

// MI_00 を省略した親デバイスや、PID の部分一致を操作対象へ含めない。
inline bool matches(const std::vector<std::wstring>& ids, const std::wstring& exact)
{
    for (const auto& id : ids) if (equal(id, exact)) return true;
    return false;
}

inline bool oem_inf(const std::wstring& name)
{
    if (name.size() < 8 || !equal(name.substr(0, 3), L"oem") ||
        !equal(name.substr(name.size() - 4), L".inf")) return false;
    for (size_t i = 3; i < name.size() - 4; ++i)
        if (name[i] < L'0' || name[i] > L'9') return false;
    return true;
}

inline std::wstring quote(const std::wstring& arg)
{
    std::wstring result = L"\"";
    size_t slashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') { ++slashes; continue; }
        result.append(slashes * (c == L'"' ? 2 : 1), L'\\');
        slashes = 0;
        if (c == L'"') result += L'\\';
        result += c;
    }
    result.append(slashes * 2, L'\\');
    return result + L'"';
}
}
