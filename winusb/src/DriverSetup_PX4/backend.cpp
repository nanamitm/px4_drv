// SPDX-License-Identifier: GPL-2.0-only
#include "backend.hpp"
#include "policy.hpp"
#include "package.hpp"
#include <setupapi.h>
#include <newdev.h>
#include <initguid.h>
#include <devpkey.h>
#include <cfgmgr32.h>
#include <wincrypt.h>
#include <sddl.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <bcrypt.h>
#include <algorithm>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <sstream>

namespace installer {
namespace {
[[noreturn]] void fail(const wchar_t* text, DWORD code = GetLastError())
{
    const auto message = error_text(text, code);
    int size = WideCharToMultiByte(CP_UTF8, 0, message.data(), static_cast<int>(message.size()), nullptr, 0, nullptr, nullptr);
    std::string utf8(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, message.data(), static_cast<int>(message.size()), utf8.data(), size, nullptr, nullptr);
    throw std::runtime_error(utf8);
}
void check(BOOL ok, const wchar_t* text) { if (!ok) fail(text); }
struct DevSet {
    HDEVINFO handle;
    explicit DevSet(HDEVINFO value) : handle(value) { if (value == INVALID_HANDLE_VALUE) fail(L"SetupAPI"); }
    ~DevSet() { SetupDiDestroyDeviceInfoList(handle); }
    DevSet(const DevSet&) = delete;
    DevSet& operator=(const DevSet&) = delete;
};
struct Handle {
    HANDLE value;
    explicit Handle(HANDLE h) : value(h) { if (h == INVALID_HANDLE_VALUE) fail(L"ファイルを開く"); }
    ~Handle() { CloseHandle(value); }
};
std::vector<wchar_t> property(HDEVINFO set, SP_DEVINFO_DATA& dev, DWORD key)
{
    DWORD bytes = 0, type = 0;
    SetupDiGetDeviceRegistryPropertyW(set, &dev, key, &type, nullptr, 0, &bytes);
    if (GetLastError() == ERROR_INVALID_DATA) return {};
    if (!bytes) return {};
    std::vector<wchar_t> value(bytes / sizeof(wchar_t) + 2, 0);
    check(SetupDiGetDeviceRegistryPropertyW(set, &dev, key, &type,
        reinterpret_cast<BYTE*>(value.data()), static_cast<DWORD>(value.size() * sizeof(wchar_t)), nullptr), L"デバイス情報の取得");
    return value;
}
std::wstring text_property(HDEVINFO set, SP_DEVINFO_DATA& dev, DWORD key)
{
    auto value = property(set, dev, key);
    return value.empty() ? L"" : value.data();
}
std::vector<std::wstring> hardware_ids(HDEVINFO set, SP_DEVINFO_DATA& dev)
{
    auto value = property(set, dev, SPDRP_HARDWAREID);
    std::vector<std::wstring> ids;
    for (size_t i = 0; i < value.size() && value[i];) {
        ids.emplace_back(value.data() + i);
        i += ids.back().size() + 1;
    }
    return ids;
}
std::wstring unified(HDEVINFO set, SP_DEVINFO_DATA& dev, const DEVPROPKEY& key)
{
    DEVPROPTYPE type = 0;
    DWORD size = 0;
    SetupDiGetDevicePropertyW(set, &dev, &key, &type, nullptr, 0, &size, 0);
    if (!size) return {};
    std::vector<wchar_t> value(size / sizeof(wchar_t) + 1);
    check(SetupDiGetDevicePropertyW(set, &dev, &key, &type,
        reinterpret_cast<BYTE*>(value.data()), static_cast<DWORD>(value.size() * sizeof(wchar_t)), nullptr, 0), L"ドライバー情報の取得");
    return type == DEVPROP_TYPE_STRING ? value.data() : L"";
}
std::wstring windows_inf(const std::wstring& name)
{
    wchar_t dir[MAX_PATH];
    UINT n = GetWindowsDirectoryW(dir, MAX_PATH);
    if (!n || n >= MAX_PATH) fail(L"Windowsディレクトリの取得");
    return (std::filesystem::path(dir) / L"INF" / std::filesystem::path(name).filename()).wstring();
}
std::string hash(const BYTE* data, DWORD size)
{
    BYTE digest[32];
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) fail(L"SHA256の初期化", ERROR_INVALID_DATA);
    const auto status = BCryptHash(algorithm, nullptr, 0, const_cast<BYTE*>(data), size, digest, sizeof(digest));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (status < 0) fail(L"SHA256の計算", ERROR_INVALID_DATA);
    const char digits[] = "0123456789abcdef";
    std::string result;
    for (BYTE b : digest) { result += digits[b >> 4]; result += digits[b & 15]; }
    return result;
}
std::vector<BYTE> resource(const Payload& p)
{
    HMODULE module = GetModuleHandleW(nullptr);
    HRSRC found = FindResourceW(module, MAKEINTRESOURCEW(p.id), RT_RCDATA);
    if (!found) fail(L"内蔵パッケージがありません");
    DWORD size = SizeofResource(module, found);
    HGLOBAL loaded = LoadResource(module, found);
    auto data = static_cast<const BYTE*>(LockResource(loaded));
    if (!data || !size || hash(data, size) != p.sha256) fail(L"内蔵パッケージの整合性エラー", ERROR_INVALID_DATA);
    return {data, data + size};
}
bool same_file(const std::wstring& file, const Payload& p)
{
    Handle handle(CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
    LARGE_INTEGER size;
    check(GetFileSizeEx(handle.value, &size), L"INFサイズの取得");
    if (size.QuadPart <= 0 || size.QuadPart > 1024 * 1024) return false;
    std::vector<BYTE> data(static_cast<size_t>(size.QuadPart)); DWORD read = 0;
    check(ReadFile(handle.value, data.data(), static_cast<DWORD>(data.size()), &read, nullptr), L"INFの読み取り");
    return read == data.size() && hash(data.data(), read) == p.sha256;
}
bool any_owned_inf(const std::wstring& path)
{
    for (const auto& model : models) if (same_file(path, payloads[model.payload])) return true;
    return false;
}
// パッケージ展開先は管理者とSYSTEMだけが書き込める新規ディレクトリに固定する。
// 一般ユーザーが検証後のINFや証明書を差し替える競合を避ける。
struct Staging {
    std::filesystem::path directory;
    std::vector<std::filesystem::path> files;
    Staging() {
        PWSTR base = nullptr;
        if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &base))) fail(L"ProgramDataの取得");
        std::filesystem::path parent(base); CoTaskMemFree(base);
        GUID guid; if (FAILED(CoCreateGuid(&guid))) fail(L"作業ディレクトリ名の生成");
        wchar_t id[40]; StringFromGUID2(guid, id, 40);
        directory = parent / (std::wstring(L"px4-driver-setup-") + id);
        PSECURITY_DESCRIPTOR security = nullptr;
        check(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:BAG:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)", SDDL_REVISION_1, &security, nullptr), L"作業ディレクトリの保護");
        SECURITY_ATTRIBUTES attrs{sizeof(attrs), security, FALSE};
        BOOL ok = CreateDirectoryW(directory.c_str(), &attrs); DWORD code = GetLastError(); LocalFree(security);
        if (!ok) fail(L"作業ディレクトリの作成", code);
    }
    std::wstring write(const Payload& p) {
        auto bytes = resource(p);
        auto path = directory / p.name;
        Handle handle(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        files.push_back(path); DWORD written = 0;
        check(WriteFile(handle.value, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr), L"パッケージの展開");
        if (written != bytes.size()) fail(L"パッケージの展開", ERROR_WRITE_FAULT);
        return path.wstring();
    }
    ~Staging() {
        // 自分が作成した既知のファイルだけを削除し、再帰削除は使わない。
        for (const auto& file : files) DeleteFileW(file.c_str());
        RemoveDirectoryW(directory.c_str());
    }
};
void trust_certificate(const Log& log)
{
    auto bytes = resource(payloads[certificate_index]);
    PCCERT_CONTEXT cert = CertCreateCertificateContext(X509_ASN_ENCODING, bytes.data(), static_cast<DWORD>(bytes.size()));
    if (!cert) fail(L"証明書の読み取り");
    struct Cleanup { PCCERT_CONTEXT cert; ~Cleanup() { CertFreeCertificateContext(cert); } } cleanup{cert};
    for (const wchar_t* name : {L"ROOT", L"TrustedPublisher"}) {
        HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
            CERT_SYSTEM_STORE_LOCAL_MACHINE | CERT_STORE_OPEN_EXISTING_FLAG, name);
        if (!store) fail(L"証明書ストアを開く");
        BOOL ok = CertAddCertificateContextToStore(store, cert, CERT_STORE_ADD_USE_EXISTING, nullptr);
        DWORD code = GetLastError(); CertCloseStore(store, 0);
        if (!ok) fail(L"証明書の信頼登録", code);
        log(std::wstring(L"証明書を確認・登録: LocalMachine\\") + name);
    }
}
void open_device(DevSet& set, SP_DEVINFO_DATA& dev, const Device& device)
{
    dev = {}; dev.cbSize = sizeof(dev);
    check(SetupDiOpenDeviceInfoW(set.handle, device.instance.c_str(), nullptr, 0, &dev), L"対象機器を開く");
    if (!matches(hardware_ids(set.handle, dev), models[device.model].hardware_id))
        fail(L"対象機器の識別情報が変わりました。一覧を更新してください", ERROR_INVALID_DATA);
    DEVINST present = 0;
    auto instance = device.instance;
    if (CM_Locate_DevNodeW(&present, instance.data(), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
        fail(L"対象機器が接続されていません", ERROR_DEVICE_NOT_CONNECTED);
}
struct DriverList {
    HDEVINFO set; SP_DEVINFO_DATA* dev;
    DriverList(HDEVINFO s, SP_DEVINFO_DATA& d, const std::wstring& inf = L"") : set(s), dev(&d) {
        SP_DEVINSTALL_PARAMS_W params{}; params.cbSize = sizeof(params);
        check(SetupDiGetDeviceInstallParamsW(set, dev, &params), L"インストール設定の取得");
        params.FlagsEx |= DI_FLAGSEX_ALLOWEXCLUDEDDRVS;
        if (!inf.empty()) {
            params.Flags |= DI_ENUMSINGLEINF;
            if (inf.size() >= MAX_PATH) fail(L"INFパスが長すぎます", ERROR_FILENAME_EXCED_RANGE);
            wcscpy_s(params.DriverPath, inf.c_str());
        }
        check(SetupDiSetDeviceInstallParamsW(set, dev, &params), L"インストール設定");
        check(SetupDiBuildDriverInfoList(set, dev, SPDIT_COMPATDRIVER), L"互換ドライバーの列挙");
    }
    ~DriverList() { SetupDiDestroyDriverInfoList(set, dev, SPDIT_COMPATDRIVER); }
};
std::wstring driver_inf(HDEVINFO set, SP_DEVINFO_DATA& dev, SP_DRVINFO_DATA_W& driver)
{
    DWORD bytes = 0;
    SetupDiGetDriverInfoDetailW(set, &dev, &driver, nullptr, 0, &bytes);
    std::vector<unsigned long long> storage((std::max<DWORD>(bytes, sizeof(SP_DRVINFO_DETAIL_DATA_W)) + 7) / 8);
    auto detail = reinterpret_cast<SP_DRVINFO_DETAIL_DATA_W*>(storage.data()); detail->cbSize = sizeof(*detail);
    check(SetupDiGetDriverInfoDetailW(set, &dev, &driver, detail, static_cast<DWORD>(storage.size() * 8), nullptr), L"ドライバーINFの取得");
    return detail->InfFileName;
}
bool apply(HDEVINFO set, SP_DEVINFO_DATA& dev, SP_DRVINFO_DATA_W& driver)
{
    check(SetupDiSetSelectedDriverW(set, &dev, &driver), L"ドライバーの選択");
    BOOL reboot = FALSE;
    check(DiInstallDevice(nullptr, set, &dev, &driver, 0, &reboot), L"ドライバーのインストール");
    return reboot != FALSE;
}
}

std::wstring error_text(const wchar_t* operation, DWORD code)
{
    wchar_t* buffer = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::wostringstream result; result << operation << L": " << (buffer ? buffer : L"Windows API エラー") << L" (0x" << std::hex << code << L")";
    if (buffer) LocalFree(buffer);
    return result.str();
}
bool elevated()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION value{}; DWORD size = 0;
    BOOL ok = GetTokenInformation(token, TokenElevation, &value, sizeof(value), &size); CloseHandle(token);
    return ok && value.TokenIsElevated;
}
bool native_architecture()
{
    SYSTEM_INFO info{}; GetNativeSystemInfo(&info);
#if defined(_M_X64)
    return info.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64;
#elif defined(_M_ARM64)
    return info.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64;
#else
    return info.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL;
#endif
}
void verify_payloads() { for (const auto& p : payloads) resource(p); }

std::vector<Device> devices(bool present_only)
{
    DevSet set(SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | (present_only ? DIGCF_PRESENT : 0)));
    std::vector<Device> result;
    for (DWORD i = 0;; ++i) {
        SP_DEVINFO_DATA dev{}; dev.cbSize = sizeof(dev);
        if (!SetupDiEnumDeviceInfo(set.handle, i, &dev)) {
            if (GetLastError() == ERROR_NO_MORE_ITEMS) break;
            fail(L"デバイスの列挙");
        }
        auto ids = hardware_ids(set.handle, dev);
        for (unsigned m = 0; m < std::size(models); ++m) {
            if (!matches(ids, models[m].hardware_id)) continue;
            wchar_t instance[MAX_DEVICE_ID_LEN];
            check(SetupDiGetDeviceInstanceIdW(set.handle, &dev, instance, MAX_DEVICE_ID_LEN, nullptr), L"個体IDの取得");
            Device d; d.model = m; d.instance = instance;
            d.location = text_property(set.handle, dev, SPDRP_LOCATION_INFORMATION);
            d.service = text_property(set.handle, dev, SPDRP_SERVICE);
            d.provider = unified(set.handle, dev, DEVPKEY_Device_DriverProvider);
            d.inf = unified(set.handle, dev, DEVPKEY_Device_DriverInfPath);
            DEVINST present = 0;
            d.present = CM_Locate_DevNodeW(&present, instance, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS;
            result.push_back(std::move(d)); break;
        }
    }
    return result;
}
bool owned(const Device& device)
{
    return oem_inf(device.inf) && same_file(windows_inf(device.inf), payloads[models[device.model].payload]);
}
std::vector<Candidate> alternatives(const Device& device)
{
    DevSet set(SetupDiCreateDeviceInfoList(nullptr, nullptr)); SP_DEVINFO_DATA dev{}; open_device(set, dev, device);
    DriverList list(set.handle, dev);
    std::vector<Candidate> result;
    for (DWORD i = 0;; ++i) {
        SP_DRVINFO_DATA_W driver{}; driver.cbSize = sizeof(driver);
        if (!SetupDiEnumDriverInfoW(set.handle, &dev, SPDIT_COMPATDRIVER, i, &driver)) {
            if (GetLastError() == ERROR_NO_MORE_ITEMS) break;
            fail(L"復元先の列挙");
        }
        auto inf = driver_inf(set.handle, dev, driver);
        // 過去版の自前INFも復元先には含めない。復元候補はユーザーが明示選択する。
        const std::wstring provider = driver.ProviderName;
        if (equal(provider, L"nns779") || provider.find(L"px4_drv") != std::wstring::npos ||
            equal(std::filesystem::path(inf).filename().wstring(), L"winusb.inf") || any_owned_inf(inf)) continue;
        if (equal(std::filesystem::path(inf).filename().wstring(), device.inf)) continue;
        bool duplicate = false;
        for (const auto& c : result) if (equal(c.inf, inf)) duplicate = true;
        if (!duplicate) result.push_back({inf, driver.Description, driver.ProviderName, driver.DriverVersion});
    }
    return result;
}

bool perform(Action action, const Device& selected, const std::wstring& restore_inf, const Log& log)
{
    if (!native_architecture()) fail(L"OSと同じアーキテクチャのDriverSetupを使用してください", ERROR_IN_WOW64);
    if (!elevated()) fail(L"管理者権限が必要です", ERROR_ACCESS_DENIED);
    // 昇格中の抜去・再接続に備え、表示時の状態をそのまま信用せず再列挙する。
    auto current = devices();
    auto found = std::find_if(current.begin(), current.end(), [&](const Device& d) { return equal(d.instance, selected.instance); });
    if (found == current.end() || found->model != selected.model) fail(L"対象機器を再確認できません。一覧を更新してください", ERROR_DEVICE_NOT_CONNECTED);
    const Device device = *found;
    log(L"対象: " + device.instance);
    DevSet set(SetupDiCreateDeviceInfoList(nullptr, nullptr)); SP_DEVINFO_DATA dev{}; open_device(set, dev, device);
    if (action == Action::Install) {
#if defined(_M_X64)
        constexpr unsigned platform = 2;
#elif defined(_M_ARM64)
        constexpr unsigned platform = 4;
#else
        constexpr unsigned platform = 1;
#endif
        if (!(models[device.model].platforms & platform)) fail(L"この機種のINFはOSのアーキテクチャに対応していません", ERROR_NOT_SUPPORTED);
        verify_payloads();
        Staging staging;
        auto inf = staging.write(payloads[models[device.model].payload]);
        staging.write(payloads[catalog_index]);
        trust_certificate(log);
        wchar_t published[MAX_PATH];
        check(SetupCopyOEMInfW(inf.c_str(), nullptr, SPOST_PATH, 0, published, MAX_PATH, nullptr, nullptr), L"ドライバーストアへの登録");
        log(std::wstring(L"パッケージ登録: ") + published);
        DriverList list(set.handle, dev, published);
        SP_DRVINFO_DATA_W driver{}; driver.cbSize = sizeof(driver);
        check(SetupDiEnumDriverInfoW(set.handle, &dev, SPDIT_COMPATDRIVER, 0, &driver), L"対応するドライバーがありません");
        if (!equal(std::filesystem::path(driver_inf(set.handle, dev, driver)).filename().wstring(),
            std::filesystem::path(published).filename().wstring()))
            fail(L"選択されたINFが登録したパッケージと一致しません", ERROR_INVALID_DATA);
        bool reboot = apply(set.handle, dev, driver);
        log(L"WinUSBドライバーをインストールしました。");
        return reboot;
    }
    if (action == Action::Restore) {
        // GUIから渡されたパスを任意のINFとして使わず、現時点の互換候補と照合する。
        auto candidates = alternatives(device);
        auto candidate = std::find_if(candidates.begin(), candidates.end(), [&](const Candidate& c) { return equal(c.inf, restore_inf); });
        if (candidate == candidates.end()) fail(L"指定された復元先は互換ドライバー一覧にありません", ERROR_NOT_FOUND);
        DriverList list(set.handle, dev);
        for (DWORD i = 0;; ++i) {
            SP_DRVINFO_DATA_W driver{}; driver.cbSize = sizeof(driver);
            if (!SetupDiEnumDriverInfoW(set.handle, &dev, SPDIT_COMPATDRIVER, i, &driver)) break;
            if (equal(driver_inf(set.handle, dev, driver), candidate->inf)) {
                log(L"復元先: " + candidate->provider + L" / " + candidate->inf);
                bool reboot = apply(set.handle, dev, driver);
                log(L"選択したドライバーへ復元しました。"); return reboot;
            }
        }
        fail(L"復元先が見つかりません", ERROR_NOT_FOUND);
    }
    if (!owned(device)) fail(L"削除できるのはこの配布物のINFが割り当てられた機器だけです", ERROR_ACCESS_DENIED);
    BOOL reboot = FALSE;
    check(DiUninstallDevice(nullptr, set.handle, &dev, 0, &reboot), L"デバイスのアンインストール");
    log(L"選択した個体のデバイス登録を削除しました。");
    bool in_use = false;
    for (const auto& d : devices(false)) if (equal(d.inf, device.inf)) in_use = true;
    if (in_use) log(L"同じINFを使用する個体があるため、パッケージを保持しました（未接続の個体を含む）。");
    else if (!SetupUninstallOEMInfW(device.inf.c_str(), 0, nullptr))
        log(error_text(L"デバイス登録の削除は完了しましたが、パッケージは保持されました", GetLastError()));
    else log(L"使用されていないパッケージをドライバーストアから削除しました。");
    log(L"共用証明書は保持しました。再接続時はWindowsがドライバーを再選択します。");
    return reboot != FALSE;
}
}
