// device_manager.cpp

#include "device_manager.hpp"

#include <algorithm>
#include <chrono>
#include <system_error>

#include <windows.h>
#include <setupapi.h>

#include "util.hpp"
#include "msg.h"
#include "px4_device.hpp"
#include "pxmlt_device.hpp"
#include "isdb2056_device.hpp"
#include "isdbt2071_device.hpp"
#include "xit_sqr100_device.hpp"
#include "torne/experimental_device.hpp"
#include "pxbcud/device.hpp"
#include "rtlsdr/device.hpp"
#include "msi2500/device.hpp"
#include "siano/device.hpp"
#include "xz3/device.hpp"
#include "dt295/device.hpp"

namespace px4 {

void DeviceManager::NotifyHandler::Handle(px4::DeviceNotifyType type, const GUID &interface_guid, const wchar_t *path) noexcept
{
	try {
		std::wstring path_lower = path;

		std::transform(path_lower.cbegin(), path_lower.cend(), path_lower.begin(), tolower);

		switch (type) {
		case px4::DeviceNotifyType::ARRIVAL:
			parent_.Add(path_lower, parent_.device_map_.at(interface_guid));
			break;

		case px4::DeviceNotifyType::REMOVE:
			parent_.Remove(path_lower);
			break;
		}
	} catch (const std::out_of_range &) {}
}

DeviceManager::DeviceManager(const px4::DeviceDefinitionSet &device_defs, px4::ReceiverManager &receiver_manager)
	: device_map_(),
	receiver_manager_(receiver_manager),
	mtx_(),
	index_(0),
	card_reader_generation_(1),
	handler_(*this)
{
	auto &all_devs = device_defs.GetAll();

	for (auto it = all_devs.cbegin(); it != all_devs.cend(); ++it) {
		DeviceType type = DeviceType::UNKNOWN;

		if (it->first == L"PX4")
			type = DeviceType::PX4;
		else if (it->first == L"PXMLT")
			type = DeviceType::PXMLT;
		else if (it->first == L"ISDB2056")
			type = DeviceType::ISDB2056;
		else if (it->first == L"ISDBT2071")
			type = DeviceType::ISDBT2071;
		else if (it->first == L"CECHZD1J")
			type = DeviceType::CECHZD1J;
		else if (it->first == L"PXBCUD")
			type = DeviceType::PXBCUD;
		else if (it->first == L"SIANO")
			type = DeviceType::SIANO;
		else if (it->first == L"GVMVPXZ3")
			type = DeviceType::GVMVPXZ3;
		else if (it->first == L"PIXDT295")
			type = DeviceType::PIXDT295;
		else if (it->first == L"XITSQR100")
			type = DeviceType::XITSQR100;
		else if (it->first == L"RTLSDR")
			type = DeviceType::RTLSDR;
		else if (it->first == L"MSI2500")
			type = DeviceType::MSI2500;

		if (type == DeviceType::UNKNOWN)
			continue;

		auto &devs = it->second;

		for (auto it2 = devs.begin(); it2 != devs.end(); ++it2)
			device_map_.emplace(it2->device_interface_guid, std::move(std::pair<DeviceType, px4::DeviceDefinition>(type, *it2)));
	}

	notifier_.reset(new px4::DeviceNotifier(&handler_));

	for (auto it = device_map_.cbegin(); it != device_map_.cend(); ++it)
		Search(it->first, it->second);

	/*
	 * 機器を1台も検出しない原因が、INI からの定義の読み込みと機器の列挙のどちらにあるかをログから区別できるよう、起動時の件数を残す
	 * 到着通知の処理は既に動いているため、検出台数は Add() と同じロックの下で読む
	 */
	std::size_t definitions = 0;

	for (auto it = all_devs.cbegin(); it != all_devs.cend(); ++it)
		definitions += it->second.size();

	{
		std::lock_guard<std::mutex> lock(mtx_);

		msg_info("Device definitions: %zu (supported interfaces: %zu), devices found: %zu\n",
			 definitions, device_map_.size(), devices_.size());
	}

	if (device_map_.empty())
		msg_warn("No supported device definition was loaded. Check DriverHost_PX4.ini.\n");
}

DeviceManager::~DeviceManager()
{
	notifier_.reset();

	/* 抜去した機器の破棄の完了を待つ。DriverHost は先にサーバーを止めて受信機を閉じているため、待ちは終わる */
	removed_devices_.clear();
}

void DeviceManager::Search(const GUID &guid, const std::pair<DeviceType, px4::DeviceDefinition> &def)
{
	HDEVINFO dev_info;

	dev_info = SetupDiGetClassDevsW(&guid, nullptr, nullptr, DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
	if (dev_info == INVALID_HANDLE_VALUE)
		throw DeviceManagerError("px4::DeviceManager::Search: SetupDiGetClassDevsW() failed.");

	SP_DEVICE_INTERFACE_DATA intf_data;

	intf_data.cbSize = sizeof(intf_data);

	/* 途中で読み飛ばす場合も列挙位置を進めるため、増分を for 文へ持たせる */
	for (DWORD i = 0; SetupDiEnumDeviceInterfaces(dev_info, nullptr, &guid, i, &intf_data); i++) {
		DWORD detail_size = 0;
		SP_DEVICE_INTERFACE_DETAIL_DATA_W *detail_data;

		/*
		 * サイズ問い合わせは必ず失敗し、必要な長さは ERROR_INSUFFICIENT_BUFFER のときだけ返る
		 * 列挙直後の抜去などで別のエラーになった場合は長さが更新されないため、その機器を飛ばす
		 */
		SetupDiGetDeviceInterfaceDetailW(dev_info, &intf_data, nullptr, 0, &detail_size, nullptr);
		if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || !detail_size)
			continue;

		detail_data = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W *>(new std::uint8_t[detail_size]);
		detail_data->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

		if (SetupDiGetDeviceInterfaceDetailW(dev_info, &intf_data, detail_data, detail_size, nullptr, nullptr)) {
			std::wstring path_lower = detail_data->DevicePath;

			std::transform(path_lower.cbegin(), path_lower.cend(), path_lower.begin(), tolower);
			Add(path_lower, def);
		}

		delete[] reinterpret_cast<std::uint8_t *>(detail_data);
	}

	SetupDiDestroyDeviceInfoList(dev_info);
}


void DeviceManager::Add(const std::wstring &path, const std::pair<DeviceType, px4::DeviceDefinition> &def)
{
	std::lock_guard<std::mutex> lock(mtx_);

	if (Exists(path))
		return;

	/*
	 * DeviceBase のコンストラクタは機器を開けない場合に DeviceError を送出する
	 * 到着通知の Handle() は noexcept のため、ここで捕まえないと1台の初期化失敗で
	 * DriverHost_PX4 全体が終了し、進行中の受信も巻き添えになる
	 */
	try {

	/* 機種追加時に型と DeviceType の対応をこの場で確認できるよう生成分岐を明示する */
	switch (def.first) {
	case px4::DeviceType::GVMVPXZ3:
	{
		// Zadig用の旧設定も使えるため、共通GUIDのときも対象USB IDだけを開く。
		if (path.rfind(L"\\\\?\\usb#vid_04bb&pid_0530#", 0) != 0)
			break;
		auto dev = std::make_shared<px4::xz3::Device>(path, def.second, ++index_, receiver_manager_);
		const int ret = dev->Init();
		if (!ret) {
			if (dev->HasCardReader())
				card_reader_generation_.fetch_add(1);
			devices_.emplace(path, std::move(dev));
		} else msg_err("GV-MVP/XZ3: device initialization failed ret=%d\n", ret);
		break;
	}
	case px4::DeviceType::PIXDT295:
	{
		auto dev = std::make_shared<px4::dt295::Device>(path, def.second, ++index_, receiver_manager_);
		const int ret = dev->Init();
		if (!ret) {
			if (dev->HasCardReader()) card_reader_generation_.fetch_add(1);
			devices_.emplace(path, std::move(dev));
		}
		else msg_err("PIX-DT295: device initialization failed ret=%d\n", ret);
		break;
	}
	case px4::DeviceType::SIANO:
	{
		auto dev = std::make_shared<px4::siano::Device>(path, def.second, ++index_, receiver_manager_);
		const int ret = dev->Init();
		if (!ret) devices_.emplace(path, std::move(dev));
		else msg_err("PX-S1UD: device initialization failed ret=%d\n", ret);
		break;
	}
	case px4::DeviceType::RTLSDR:
	{
		auto dev = std::make_shared<px4::rtlsdr::Device>(path, def.second, ++index_, receiver_manager_);
		const int ret = dev->Init();
		if (!ret) devices_.emplace(path, std::move(dev));
		else msg_err("RTL-SDR: device initialization failed ret=%d\n", ret);
		break;
	}
	case px4::DeviceType::MSI2500:
	{
		auto dev = std::make_shared<px4::msi2500::Device>(path, def.second, ++index_, receiver_manager_);
		const int ret = dev->Init();
		if (!ret) devices_.emplace(path, std::move(dev));
		else msg_err("MSi2500: device initialization failed ret=%d\n", ret);
		break;
	}
	case px4::DeviceType::PXBCUD:
	{
		auto dev = std::make_shared<px4::pxbcud::Device>(path, def.second, ++index_, receiver_manager_);
		const int ret = dev->Init();
		if (!ret) devices_.emplace(path, std::move(dev));
		else msg_err("PX-BCUD: device initialization failed ret=%d\n", ret);
		break;
	}
	case px4::DeviceType::CECHZD1J:
	{
		if (px4::util::wtob(def.second.configs.Get(L"ResidentFirmware", L"false")))
			msg_warn("torne: ResidentFirmware is no longer supported; using the configured I2C backend.\n");
		// torneだけの初期化失敗を局所化し、既存機種の到着処理を維持する。
		try {
			auto dev = std::make_shared<px4::torne::ExperimentalDevice>(path, def.second, ++index_, receiver_manager_);
			if (!dev->Init()) {
				if (dev->HasCardReader()) card_reader_generation_.fetch_add(1);
				devices_.emplace(path, std::move(dev));
			}
		} catch (const std::exception &ex) {
			msg_err("px4::DeviceManager::Add(CECHZD1J): %s\n", ex.what());
		}
		break;
	}
	case px4::DeviceType::PX4:
	{
		auto dev = std::make_shared<Px4Device>(path, def.second, ++index_, receiver_manager_);

		if (!dev->Init()) {
			if (dev->HasCardReader())
				card_reader_generation_.fetch_add(1);
			devices_.emplace(path, std::move(dev));
		}

		break;
	}

	case px4::DeviceType::PXMLT:
	{
		auto dev = std::make_shared<PxMltDevice>(path, def.second, ++index_, receiver_manager_);

		if (!dev->Init()) {
			if (dev->HasCardReader())
				card_reader_generation_.fetch_add(1);
			devices_.emplace(path, std::move(dev));
		}

		break;
	}

	case px4::DeviceType::ISDB2056:
	{
		auto dev = std::make_shared<Isdb2056Device>(path, def.second, ++index_, receiver_manager_);

		if (!dev->Init()) {
			if (dev->HasCardReader())
				card_reader_generation_.fetch_add(1);
			devices_.emplace(path, std::move(dev));
		}

		break;
	}

	case px4::DeviceType::ISDBT2071:
	{
		auto dev = std::make_shared<Isdbt2071Device>(path, def.second, ++index_, receiver_manager_);

		if (!dev->Init()) {
			if (dev->HasCardReader())
				card_reader_generation_.fetch_add(1);
			devices_.emplace(path, std::move(dev));
		}

		break;
	}

	case px4::DeviceType::XITSQR100:
	{
		auto dev = std::make_shared<XitSqr100Device>(path, def.second, ++index_, receiver_manager_);

		if (!dev->Init()) {
			if (dev->HasCardReader())
				card_reader_generation_.fetch_add(1);
			devices_.emplace(path, std::move(dev));
		}

		break;
	}

	default:
		break;
	}

	} catch (const DeviceError &ex) {
		/* 失敗した1台だけを登録対象から外し、他の機器の列挙と受信は継続する */
		msg_err("px4::DeviceManager::Add: %s\n", ex.what());
	}

	return;
}

void DeviceManager::Remove(const std::wstring &path)
{
	std::shared_ptr<DeviceBase> device;

	{
		std::lock_guard<std::mutex> lock(mtx_);

		if (!Exists(path))
			return;

		device = devices_.at(path);
		device->SetAvailability(false);
		/* 開いたままの接続が新しい機器へつなぎ直せるよう、古い受信機での失敗を抜去として区別させる */
		receiver_manager_.MarkRemoved(path);
		if (device->HasCardReader())
			card_reader_generation_.fetch_add(1);
		devices_.erase(path);
	}

	/*
	 * 機器の破棄は開いている受信機が閉じるまで待つため、一覧のロックを解いてから行う
	 * ロックを保持したまま待つと、カードリーダーの列挙と検索も巻き添えで止まる
	 *
	 * この関数は機器の到着と抜去の通知を処理するスレッドで呼ばれる。ここで破棄を待つと、受信中に抜き差しした機器の
	 * 到着の通知が利用側の終了まで処理されず、挿し直した機器を登録できない (XIT-SQR100 の実機のログで確認)
	 * そのため最後の参照を別のスレッドへ渡して破棄させ、DeviceManager の破棄の時点で完了を待つ
	 * スレッドを作れない場合は、std::async の例外とともに参照がこのスレッドで解放され、従来と同じく破棄を待つ
	 * 通知の処理は noexcept のため、例外はここで止める
	 */
	std::future<void> teardown;

	try {
		teardown = std::async(std::launch::async, [device = std::move(device)]() mutable {
			device.reset();
		});
	} catch (const std::system_error &ex) {
		msg_err("px4::DeviceManager::Remove: %s\n", ex.what());
		return;
	}

	std::lock_guard<std::mutex> lock(mtx_);

	for (auto it = removed_devices_.begin(); it != removed_devices_.end();) {
		if (it->wait_for(std::chrono::seconds(0)) == std::future_status::ready)
			it = removed_devices_.erase(it);
		else
			++it;
	}

	removed_devices_.emplace_back(std::move(teardown));
}

bool DeviceManager::Exists(const std::wstring &path) const
{
	return !!devices_.count(path);
}

std::vector<std::wstring> DeviceManager::ListCardReaders() const
{
	std::vector<std::wstring> readers;
	std::lock_guard<std::mutex> lock(mtx_);

	/* ホットプラグ中に消えるデバイス名を呼び出し元へ公開しない */
	for (const auto &entry : devices_) {
		if (entry.second->HasCardReader())
			readers.emplace_back(entry.second->GetCardReaderName());
	}

	std::sort(readers.begin(), readers.end());
	return readers;
}

std::shared_ptr<DeviceBase> DeviceManager::FindCardReader(const std::wstring &name) const
{
	std::lock_guard<std::mutex> lock(mtx_);

	for (const auto &entry : devices_) {
		if (entry.second->HasCardReader() && entry.second->GetCardReaderName() == name)
			return entry.second;
	}

	return nullptr;
}

std::uint64_t DeviceManager::GetCardReaderGeneration() const noexcept
{
	return card_reader_generation_.load();
}

} // namespace px4
