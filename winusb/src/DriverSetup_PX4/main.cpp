// SPDX-License-Identifier: GPL-2.0-only
#include "backend.hpp"
#include "policy.hpp"
#include "package.hpp"
#include "darkmode.hpp"
#include <commctrl.h>
#include <shellapi.h>
#include <windowsx.h>
#include <algorithm>
#include <filesystem>
#include <memory>
#include <thread>

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {
using namespace installer;
constexpr UINT msg_log = WM_APP + 1, msg_done = WM_APP + 2;
constexpr int id_list = 100, id_refresh = 101, id_install = 102, id_restore = 103, id_remove = 104;
constexpr int id_theme = 107;
HWND window, list, refresh_button, install_button, restore_button, remove_button, restore_combo, log_box, status_label, note_label;
HWND theme_combo;
HFONT font;
std::vector<Device> rows;
std::vector<Candidate> candidates;
std::thread worker;
HANDLE child = nullptr;
bool busy = false;
bool updating = false;
int exit_result = 0;
std::wstring pending_action, pending_device, pending_restore;

std::wstring from_utf8(const std::string& text)
{
    int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(length, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length);
    return result;
}
void stdout_text(const std::wstring& text)
{
    int length = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string utf8(length, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), utf8.data(), length, nullptr, nullptr);
    DWORD written; WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
}
void append(const std::wstring& text)
{
    int length = GetWindowTextLengthW(log_box);
    SendMessageW(log_box, EM_SETSEL, length, length);
    auto line = text + L"\r\n";
    SendMessageW(log_box, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(line.c_str()));
    SendMessageW(log_box, EM_SCROLLCARET, 0, 0);
}
void post_log(const std::wstring& text)
{
    auto message = std::make_unique<std::wstring>(text);
    if (PostMessageW(window, msg_log, 0, reinterpret_cast<LPARAM>(message.get()))) message.release();
}
int selected() { return ListView_GetNextItem(list, -1, LVNI_SELECTED); }
void update_buttons()
{
    const bool picked = selected() >= 0 && !busy;
    EnableWindow(list, !busy); EnableWindow(refresh_button, !busy);
    EnableWindow(install_button, picked);
    EnableWindow(restore_combo, picked && !candidates.empty());
    EnableWindow(restore_button, picked && !candidates.empty());
    bool removable = false;
    if (picked) {
        try { removable = owned(rows.at(selected())); }
        catch (const std::exception& e) { append(from_utf8(e.what())); }
    }
    EnableWindow(remove_button, removable);
}
void selection_changed()
{
    candidates.clear(); SendMessageW(restore_combo, CB_RESETCONTENT, 0, 0);
    int index = selected();
    if (index >= 0 && static_cast<size_t>(index) < rows.size()) {
        try {
            candidates = alternatives(rows[index]);
            for (const auto& c : candidates) {
                std::wstring text = c.provider + L" / " + c.description + L" / " + std::filesystem::path(c.inf).filename().wstring();
                SendMessageW(restore_combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
            }
            if (!candidates.empty()) SendMessageW(restore_combo, CB_SETCURSEL, 0, 0);
        } catch (const std::exception& e) { append(from_utf8(e.what())); }
    }
    update_buttons();
}
void refresh()
{
    if (busy) return;
    const int old = selected();
    std::wstring instance = old >= 0 && static_cast<size_t>(old) < rows.size() ? rows[old].instance : L"";
    try {
        auto found = devices();
        updating = true;
        ListView_DeleteAllItems(list); rows = std::move(found);
        for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
            auto& d = rows[i]; LVITEMW item{};
            item.mask = LVIF_TEXT; item.iItem = i; item.pszText = const_cast<wchar_t*>(models[d.model].name);
            ListView_InsertItem(list, &item);
            std::wstring state = owned(d) ? L"導入済み" :
                (equal(d.service, L"WinUSB") ? L"WinUSB（既存）" : (d.service.empty() ? L"未割り当て" : L"別ドライバー"));
            const wchar_t* values[] = {state.c_str(), d.instance.c_str(), d.service.c_str(), d.provider.c_str(), d.inf.c_str()};
            for (int column = 0; column < 5; ++column)
                ListView_SetItemText(list, i, column + 1, const_cast<wchar_t*>(values[column]));
        }
        int choose = -1;
        for (int i = 0; i < static_cast<int>(rows.size()); ++i) if (equal(rows[i].instance, instance)) choose = i;
        if (choose < 0 && !rows.empty()) choose = 0;
        if (choose >= 0) ListView_SetItemState(list, choose, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        updating = false;
        std::wstring status = std::to_wstring(rows.size()) + L" 個の対応USBデバイスを検出";
        if (!native_architecture()) status += L"（変更にはOSと同じアーキテクチャのEXEが必要）";
        SetWindowTextW(status_label, status.c_str());
        selection_changed();
    } catch (const std::exception& e) {
        updating = false;
        append(from_utf8(e.what())); SetWindowTextW(status_label, L"一覧の取得に失敗しました。");
    }
}
std::wstring executable()
{
    std::vector<wchar_t> path(32768);
    DWORD count = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!count || count >= path.size()) throw std::runtime_error("Cannot find installer executable");
    return path.data();
}
void launch_elevated(const std::wstring& action, const Device& d, const std::wstring& target)
{
    auto path = std::filesystem::path(executable());
    if (!native_architecture()) {
        SYSTEM_INFO info{}; GetNativeSystemInfo(&info);
        path = path.parent_path() / (info.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? L"DriverSetup_PX4-arm64.exe" : L"DriverSetup_PX4-x64.exe");
        if (!std::filesystem::exists(path)) {
            MessageBoxW(window, L"OSと同じアーキテクチャのDriverSetup_PX4を使用してください。64bit版のTVTestを使う必要はありません。", L"DriverSetup_PX4", MB_OK | MB_ICONINFORMATION);
            return;
        }
    }
    auto params = L"--action " + quote(action) + L" --device " + quote(d.instance);
    if (!target.empty()) params += L" --restore-inf " + quote(target);
    params += L" --theme " + std::to_wstring(static_cast<int>(installer_theme::mode()));
    SHELLEXECUTEINFOW shell{}; shell.cbSize = sizeof(shell);
    shell.fMask = SEE_MASK_NOCLOSEPROCESS; shell.hwnd = window; shell.lpVerb = L"runas";
    shell.lpFile = path.c_str(); shell.lpParameters = params.c_str(); shell.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&shell)) {
        DWORD code = GetLastError();
        append(code == ERROR_CANCELLED ? L"管理者権限の要求をキャンセルしました。" : error_text(L"管理者プロセスの起動", code));
        return;
    }
    child = shell.hProcess; busy = true; update_buttons();
    SetWindowTextW(status_label, L"管理者ウィンドウでの操作完了・終了を待っています。");
    SetTimer(window, 1, 300, nullptr);
}
void execute(const std::wstring& action, const std::wstring& requested_restore = L"")
{
    int index = selected();
    if (busy || index < 0 || static_cast<size_t>(index) >= rows.size()) return;
    Device device = rows[index];
    std::wstring target = requested_restore;
    if (action == L"restore" && target.empty()) {
        int c = static_cast<int>(SendMessageW(restore_combo, CB_GETCURSEL, 0, 0));
        if (c < 0 || static_cast<size_t>(c) >= candidates.size()) return;
        target = candidates[c].inf;
    }
    if (!elevated() || !native_architecture()) {
        try { launch_elevated(action, device, target); }
        catch (const std::exception& e) { append(from_utf8(e.what())); }
        return;
    }
    Action operation = Action::Install;
    std::wstring prompt = L"選択した個体にWinUSBドライバーをインストールします。\n共用証明書をPC全体の信頼ストアへ登録します。";
    if (action == L"restore") { operation = Action::Restore; prompt = L"選択した個体を次のドライバーへ戻します。\n" + target; }
    else if (action == L"remove") { operation = Action::Remove; prompt = L"選択した個体のデバイス登録を削除します。\n使用者がいない場合だけパッケージも削除します。\n共用証明書は保持します。"; }
    prompt += L"\n\n" + device.instance + L"\n\nTVTest・録画ソフトなど、この機器を使うアプリを終了してから実行してください。";
    if (MessageBoxW(window, prompt.c_str(), L"ドライバー操作の確認", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) {
        exit_result = ERROR_CANCELLED; append(L"操作をキャンセルしました。ドライバーの変更はありません。"); return;
    }
    busy = true; update_buttons(); SetWindowTextW(status_label, L"処理中… 完了するまで本体を接続したままお待ちください。");
    if (worker.joinable()) worker.join();
    worker = std::thread([operation, device, target] {
        int result = 1;
        try {
            bool reboot = perform(operation, device, target, post_log);
            post_log(reboot ? L"完了しました。Windowsの再起動が必要です。" : L"完了しました。一覧を更新します。");
            result = reboot ? 3010 : 0;
        } catch (const std::exception& e) { post_log(from_utf8(e.what())); }
        PostMessageW(window, msg_done, result, 0);
    });
}
HWND control(const wchar_t* type, const wchar_t* text, DWORD style, int id = 0, DWORD extended = 0)
{
    HWND h = CreateWindowExW(extended, type, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0,
        window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    return h;
}
void layout()
{
    RECT rc; GetClientRect(window, &rc);
    const UINT dpi = GetDpiForWindow(window);
    auto px = [dpi](int n) { return MulDiv(n, dpi, 96); };
    int width = rc.right, height = rc.bottom, margin = px(16), gap = px(8), button = px(136), line = px(30);
    MoveWindow(status_label, margin, margin, width - 2 * margin - button * 2 - gap * 2, line, TRUE);
    MoveWindow(theme_combo, width - margin - button * 2 - gap, margin, button, px(180), TRUE);
    MoveWindow(refresh_button, width - margin - button, margin, button, line, TRUE);
    int top = margin + line + gap;
    int list_height = std::max(px(120), height * 45 / 100 - top);
    MoveWindow(list, margin, top, width - 2 * margin, list_height, TRUE);
    top += list_height + gap;
    MoveWindow(install_button, margin, top, button, line, TRUE);
    MoveWindow(remove_button, margin + button + gap, top, button, line, TRUE);
    top += line + gap;
    MoveWindow(restore_combo, margin, top, width - 2 * margin - button - gap, px(220), TRUE);
    MoveWindow(restore_button, width - margin - button, top, button, line, TRUE);
    top += line + gap;
    MoveWindow(note_label, margin, top, width - 2 * margin, px(42), TRUE);
    top += px(42) + gap;
    MoveWindow(log_box, margin, top, width - 2 * margin, std::max(px(50), height - top - margin), TRUE);
}
LRESULT CALLBACK wndproc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp)
{
    switch (message) {
    case WM_CREATE: {
        window = hwnd;
        NONCLIENTMETRICSW metrics{}; metrics.cbSize = sizeof(metrics);
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0);
        font = CreateFontIndirectW(&metrics.lfMessageFont);
        status_label = control(L"STATIC", L"接続機器を確認しています…", SS_LEFT);
        refresh_button = control(L"BUTTON", L"一覧を更新", WS_TABSTOP | BS_PUSHBUTTON, id_refresh);
        theme_combo = control(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST, id_theme);
        for (const wchar_t* theme : {L"ライト", L"ダーク", L"システムに従う"})
            SendMessageW(theme_combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(theme));
        SendMessageW(theme_combo, CB_SETCURSEL, static_cast<WPARAM>(installer_theme::mode()), 0);
        list = control(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS, id_list, WS_EX_CLIENTEDGE);
        ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
        const wchar_t* titles[] = {L"機種", L"状態", L"個体ID", L"サービス", L"提供元", L"INF"};
        const int widths[] = {290, 100, 320, 120, 120, 110};
        for (int i = 0; i < 6; ++i) {
            LVCOLUMNW column{}; column.mask = LVCF_TEXT | LVCF_WIDTH;
            column.pszText = const_cast<wchar_t*>(titles[i]); column.cx = MulDiv(widths[i], GetDpiForWindow(hwnd), 96);
            ListView_InsertColumn(list, i, &column);
        }
        install_button = control(L"BUTTON", L"インストール", WS_TABSTOP | BS_PUSHBUTTON, id_install);
        remove_button = control(L"BUTTON", L"アンインストール", WS_TABSTOP | BS_PUSHBUTTON, id_remove);
        restore_combo = control(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 105);
        restore_button = control(L"BUTTON", L"選択先へ戻す", WS_TABSTOP | BS_PUSHBUTTON, id_restore);
        log_box = control(L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_TABSTOP, 106, WS_EX_CLIENTEDGE);
        SendMessageW(log_box, EM_SETLIMITTEXT, 1024 * 1024, 0);
        note_label = control(L"STATIC", L"機種と個体IDを確認して操作してください。復元先はPCに保存されている互換ドライバーです。\nアンインストール後も他の個体が使うパッケージと共用証明書は保持されます。", SS_LEFT);
        for (HWND h : {install_button, remove_button, restore_button})
            SendMessageW(h, BCM_SETSHIELD, 0, !elevated());
        append(L"DriverSetup_PX4 — 既存の署名済みINF/CATを使用します。");
        installer_theme::apply(hwnd);
        PostMessageW(hwnd, WM_COMMAND, id_refresh, 0);
        return 0;
    }
    case WM_SIZE: layout(); return 0;
    case WM_GETMINMAXINFO: {
        auto limits = reinterpret_cast<MINMAXINFO*>(lp);
        limits->ptMinTrackSize = {MulDiv(760, GetDpiForWindow(hwnd), 96), MulDiv(600, GetDpiForWindow(hwnd), 96)};
        return 0;
    }
    case WM_DPICHANGED: {
        RECT rect = *reinterpret_cast<RECT*>(lp);
        SetWindowPos(hwnd, nullptr, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_NOTIFY:
        if (reinterpret_cast<NMHDR*>(lp)->idFrom == id_list && reinterpret_cast<NMHDR*>(lp)->code == LVN_ITEMCHANGED && !busy && !updating)
            selection_changed();
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) == id_theme && HIWORD(wp) == CBN_SELCHANGE) {
            auto mode = SendMessageW(theme_combo, CB_GETCURSEL, 0, 0);
            if (mode >= 0 && mode <= 2) installer_theme::set_mode(static_cast<installer_theme::Mode>(mode));
            return 0;
        }
        switch (LOWORD(wp)) {
        case id_refresh:
            refresh();
            if (!pending_action.empty()) {
                auto action = pending_action; pending_action.clear();
                int found = -1;
                for (int i = 0; i < static_cast<int>(rows.size()); ++i) if (equal(rows[i].instance, pending_device)) found = i;
                if (found < 0) { exit_result = 1; append(L"指定された個体が接続されていません。操作は実行されませんでした。"); }
                else { ListView_SetItemState(list, -1, 0, LVIS_SELECTED); ListView_SetItemState(list, found, LVIS_SELECTED, LVIS_SELECTED); execute(action, pending_restore); }
            }
            return 0;
        case id_install: execute(L"install"); return 0;
        case id_restore: execute(L"restore"); return 0;
        case id_remove: execute(L"remove"); return 0;
        }
        break;
    case msg_log: {
        std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lp)); append(*text); return 0;
    }
    case msg_done:
        if (worker.joinable()) worker.join();
        exit_result = static_cast<int>(wp); busy = false; refresh();
        if (wp == 3010) SetWindowTextW(status_label, L"Windowsの再起動が必要です。録画予定を確認して再起動してください。");
        else if (wp != 0) SetWindowTextW(status_label, L"操作に失敗しました。詳細は下のログを確認してください。");
        return 0;
    case WM_TIMER:
        if (child && WaitForSingleObject(child, 0) == WAIT_OBJECT_0) {
            DWORD code = 0; GetExitCodeProcess(child, &code); CloseHandle(child); child = nullptr;
            KillTimer(hwnd, 1); busy = false;
            append(L"管理者ウィンドウを終了しました。終了コード: " + std::to_wstring(code)); refresh();
        }
        return 0;
    case WM_CLOSE:
        if (busy) { MessageBoxW(hwnd, L"処理中です。操作が完了し、管理者ウィンドウがある場合はそのウィンドウを閉じてから終了してください。", L"DriverSetup_PX4", MB_OK); return 0; }
        DestroyWindow(hwnd); return 0;
    case WM_DESTROY: DeleteObject(font); PostQuitMessage(exit_result); return 0;
    }
    return DefWindowProcW(hwnd, message, wp, lp);
}

int self_test()
{
    auto require = [](bool ok) { if (!ok) throw std::runtime_error("Policy test failed"); };
    require(matches({L"usb\\vid_0bda&pid_2838&mi_00"}, L"USB\\VID_0BDA&PID_2838&MI_00"));
    require(!matches({L"USB\\VID_0BDA&PID_2838"}, L"USB\\VID_0BDA&PID_2838&MI_00"));
    require(!matches({L"USB\\VID_0BDA&PID_2838&MI_01"}, L"USB\\VID_0BDA&PID_2838&MI_00"));
    require(!matches({L"USB\\VID_06B8&PID_103B1"}, L"USB\\VID_06B8&PID_103B"));
    require(oem_inf(L"oem0.inf") && oem_inf(L"OEM123.INF"));
    for (const auto* invalid : {L"winusb.inf", L"oem.inf", L"oem../1.inf", L"C:\\oem1.inf", L"oem1.inf.bak"}) require(!oem_inf(invalid));
    for (const std::wstring arg : {L"", L"abc", L"with spaces", L"quote\"here", L"end\\", L"\\\""}) {
        auto command = L"setup.exe " + quote(arg); int count = 0;
        LPWSTR* parsed = CommandLineToArgvW(command.c_str(), &count);
        bool ok = parsed && count == 2 && parsed[1] == arg;
        if (parsed) LocalFree(parsed); require(ok);
    }
    verify_payloads();
    require(std::size(models) == 24);
    stdout_text(L"PASS: exact hardware IDs, composite interface isolation, command quoting, all embedded package hashes\n");
    return 0;
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show)
{
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    int count = 0; LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!argv) return 1;
    std::vector<std::wstring> args(argv + 1, argv + count); LocalFree(argv);
    try {
        auto theme = installer_theme::Mode::System;
        if (args.size() >= 2 && args[args.size() - 2] == L"--theme") {
            const auto value = args.back();
            if (value != L"0" && value != L"1" && value != L"2") return 2;
            theme = static_cast<installer_theme::Mode>(value[0] - L'0');
            args.resize(args.size() - 2);
        }
        if (args.size() == 1 && args[0] == L"--self-test") return self_test();
        if (args.size() == 1 && args[0] == L"--verify-package") { verify_payloads(); stdout_text(L"PASS: embedded package integrity\n"); return 0; }
        if (args.size() == 1 && args[0] == L"--list") {
            for (const auto& d : devices()) stdout_text(std::wstring(models[d.model].name) + L"\t" + d.instance + L"\t" + d.service + L"\t" + d.inf + L"\n");
            return 0;
        }
        if (!args.empty()) {
            if ((args.size() != 4 && args.size() != 6) || args[0] != L"--action" || args[2] != L"--device" ||
                (args[1] != L"install" && args[1] != L"restore" && args[1] != L"remove") ||
                (args.size() == 6 && (args[4] != L"--restore-inf" || args[1] != L"restore")) ||
                (args[1] == L"restore" && args.size() != 6)) return 2;
            pending_action = args[1]; pending_device = args[3];
            if (args.size() == 6) pending_restore = args[5];
        }
        INITCOMMONCONTROLSEX common{sizeof(common), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES}; InitCommonControlsEx(&common);
        installer_theme::initialize(theme);
        struct ThemeCleanup { ~ThemeCleanup() { installer_theme::shutdown(); } } theme_cleanup;
        WNDCLASSEXW cls{}; cls.cbSize = sizeof(cls); cls.hInstance = instance; cls.lpfnWndProc = wndproc;
        cls.lpszClassName = L"PX4DriverSetup"; cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        cls.hIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON,
            GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_SHARED));
        cls.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
        cls.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        if (!RegisterClassExW(&cls)) return 1;
        HWND hwnd = CreateWindowExW(WS_EX_CONTROLPARENT, cls.lpszClassName, elevated() ? L"PX4 ドライバー管理（管理者）" : L"PX4 ドライバー管理",
            WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1100, 760, nullptr, nullptr, instance, nullptr);
        if (!hwnd) return 1;
        ShowWindow(hwnd, show); UpdateWindow(hwnd);
        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            if (!IsDialogMessageW(hwnd, &message)) { TranslateMessage(&message); DispatchMessageW(&message); }
        }
        if (worker.joinable()) worker.join();
        return static_cast<int>(message.wParam);
    } catch (const std::exception& e) {
        stdout_text(from_utf8(e.what()) + L"\n");
        if (args.empty()) MessageBoxW(nullptr, from_utf8(e.what()).c_str(), L"DriverSetup_PX4", MB_OK | MB_ICONERROR);
        return 1;
    }
}
