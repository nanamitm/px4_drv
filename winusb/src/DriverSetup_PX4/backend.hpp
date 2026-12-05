// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <windows.h>
#include <functional>
#include <string>
#include <vector>

namespace installer {
struct Device {
    std::wstring instance, location, service, provider, inf;
    unsigned model = 0;
    bool present = false;
};
struct Candidate {
    std::wstring inf, description, provider;
    unsigned long long version = 0;
};
enum class Action { Install, Restore, Remove };
using Log = std::function<void(const std::wstring&)>;
std::vector<Device> devices(bool present_only = true);
std::vector<Candidate> alternatives(const Device& device);
bool native_architecture();
bool elevated();
void verify_payloads();
bool owned(const Device& device);
bool perform(Action action, const Device& device, const std::wstring& restore_inf, const Log& log);
std::wstring error_text(const wchar_t* operation, DWORD code);
}
