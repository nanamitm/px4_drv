// SPDX-License-Identifier: GPL-2.0-only
#include "darkmode.hpp"
#include <commctrl.h>
#include <Darkmodelib.h>

namespace installer_theme {
namespace {
HHOOK dialog_hook = nullptr;
DWORD ui_thread = 0;
Mode current_mode = Mode::System;
constexpr wchar_t themed_property[] = L"PX4.DriverSetup.DarkMode";
constexpr UINT_PTR subclass_id = 1;

bool message_box(HWND window)
{
    wchar_t name[32]{};
    GetClassNameW(window, name, 32);
    if (lstrcmpW(name, L"#32770") || (GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD)) return false;
    bool text = false, button = false;
    for (HWND child = GetWindow(window, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        GetClassNameW(child, name, 32);
        if (!lstrcmpiW(name, L"Static")) text |= GetDlgCtrlID(child) == 0xffff;
        else if (!lstrcmpiW(name, L"Button") && GetDlgCtrlID(child) >= IDOK && GetDlgCtrlID(child) <= IDCONTINUE) button = true;
        else return false;
    }
    return text && button;
}

void configure(Mode mode)
{
    current_mode = mode;
    // Systemはライブラリの予約値2ではなく、OS追従用のAPIで設定する。
    if (mode == Mode::System) dmlib::setDarkModeConfig();
    else dmlib::setDarkModeConfigEx(static_cast<UINT>(mode == Mode::Dark ? dmlib::DarkModeType::dark : dmlib::DarkModeType::light));
    dmlib::setDefaultColors(true);
}

BOOL CALLBACK refresh_window(HWND window, LPARAM)
{
    if (GetPropW(window, themed_property)) apply(window);
    return TRUE;
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR is_message_box)
{
    if (message == WM_SETTINGCHANGE && current_mode == Mode::System && dmlib::handleSettingChange(lp)) {
        set_mode(Mode::System);
    } else if (message == WM_PAINT && is_message_box && dmlib::isEnabled()) {
        // ネイティブMessageBoxのボタン下部も本文と同じ背景で描く。
        PAINTSTRUCT paint{}; RECT rect{};
        GetClientRect(window, &rect);
        HDC dc = BeginPaint(window, &paint);
        FillRect(dc, &rect, dmlib::getDlgBackgroundBrush());
        EndPaint(window, &paint);
        return 0;
    } else if (message == WM_NCDESTROY) {
        RemovePropW(window, themed_property);
        RemoveWindowSubclass(window, window_proc, id);
    }
    return DefSubclassProc(window, message, wp, lp);
}

LRESULT CALLBACK dialog_proc(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION) {
        const auto* message = reinterpret_cast<const CWPRETSTRUCT*>(lp);
        if (message->message == WM_INITDIALOG) apply(message->hwnd);
    }
    return CallNextHookEx(dialog_hook, code, wp, lp);
}
}

void initialize(Mode mode)
{
    ui_thread = GetCurrentThreadId();
    dmlib::initDarkMode();
    configure(mode);
    // UIスレッド内だけをフックし、確認ダイアログにも同じテーマを適用する。
    dialog_hook = SetWindowsHookExW(WH_CALLWNDPROCRET, dialog_proc, nullptr, ui_thread);
}

void shutdown()
{
    if (dialog_hook) UnhookWindowsHookEx(dialog_hook);
    dialog_hook = nullptr;
}

void apply(HWND window)
{
    if (!window) return;
    SetPropW(window, themed_property, reinterpret_cast<HANDLE>(1));
    SetWindowSubclass(window, window_proc, subclass_id, message_box(window));
    if (dmlib::isEnabled()) {
        dmlib::setDarkWndNotifySafe(window);
        dmlib::setWindowEraseBgSubclass(window);
    } else dmlib::setChildCtrlsTheme(window);
    dmlib::setDarkTitleBar(window);
    RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME);
}

void set_mode(Mode mode)
{
    configure(mode);
    EnumThreadWindows(ui_thread, refresh_window, 0);
}

Mode mode() { return current_mode; }
}
