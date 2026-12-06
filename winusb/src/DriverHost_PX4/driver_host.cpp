// driver_host.cpp

#include "driver_host.hpp"
#include "ipc_names.hpp"

#include <chrono>

#include <aclapi.h>

#include "security_attributes.hpp"
#include "notify_icon.hpp"

namespace px4 {

DriverHost::DriverHost()
	: mutex_(nullptr),
	running_event_(nullptr),
	startup_event_(nullptr)
{
	const std::wstring config_path = px4::util::path::GetFileBase() + L".ini";

	msg_info("DriverHost config: %ls\n", config_path.c_str());
	/* 読めない場合も既定値で起動を続けるが、機器定義がないことの原因をログから追えるようにする */
	if (!configs_.Load(config_path))
		msg_err("Cannot read DriverHost config: %ls\n", config_path.c_str());
	/* 短い待機を削る変更は既定へ入れず、機種ごとの比較測定用に明示設定する。 */
	const bool precise_wait = configs_.Exists(L"DriverHost_PX4") &&
		px4::util::wtob(configs_.Get(L"DriverHost_PX4").Get(L"HighPrecisionDeviceWait", L"false"));
	if (!SetEnvironmentVariableW(L"PX4_PRECISE_DEVICE_WAIT", precise_wait ? L"1" : L"0"))
		throw DriverHostError("Cannot configure device wait policy.");
	msg_info("HighPrecisionDeviceWait: %s\n", precise_wait ? "true" : "false");

	dev_defs_.Load(configs_);
}

DriverHost::~DriverHost()
{
	/* 例外で Run() を抜けた場合も、後続のホストとクライアントが稼働中と誤認しないよう先に閉じる */
	if (running_event_) {
		ResetEvent(running_event_);
		CloseHandle(running_event_);
	}

	card_server_.reset();
	card_readers_.reset();
	stream_server_.reset();
	ctrl_server_.reset();
	device_manager_.reset();

	if (startup_event_)
		CloseHandle(startup_event_);

	if (mutex_) {
		ReleaseMutex(mutex_);
		CloseHandle(mutex_);
	}
}

void DriverHost::Run()
{
	{
		SecurityAttributes sa(MUTEX_ALL_ACCESS);
		mutex_ = CreateMutexW(sa.Get(), FALSE, px4::ipc::Mutex);
	}

	if (!mutex_)
		throw DriverHostError("px4::DriverHost::Run: CreateMutexW() failed.");

	/*
	 * アイドル終了の途中にある旧ホストは、機器を閉じ終えるまでミューテックスを保持する。
	 * その間に起動された場合は多重起動として終了せず、解放を待って引き継ぐ。
	 * 通常稼働中のホストがあれば従来どおり終了し、旧ホストが期限内に終わらなければ起動を見送る
	 */
	const auto mutex_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (true) {
		const DWORD wait_result = WaitForSingleObject(mutex_, 50);
		if (wait_result == WAIT_OBJECT_0 || wait_result == WAIT_ABANDONED)
			break;

		if (wait_result != WAIT_TIMEOUT) {
			CloseHandle(mutex_);
			mutex_ = nullptr;
			throw DriverHostError("px4::DriverHost::Run: WaitForSingleObject() failed.");
		}

		/* 起動イベントはクライアントもハンドルを保持し得るため、ホストだけが開く稼働イベントで判定する */
		HANDLE existing_event = OpenEventW(SYNCHRONIZE, FALSE, px4::ipc::Running);
		if (existing_event) {
			const DWORD event_state = WaitForSingleObject(existing_event, 0);
			CloseHandle(existing_event);
			if (event_state == WAIT_OBJECT_0) {
				CloseHandle(mutex_);
				mutex_ = nullptr;
				return;
			}
		}

		if (std::chrono::steady_clock::now() >= mutex_deadline) {
			CloseHandle(mutex_);
			mutex_ = nullptr;
			return;
		}
	}

	{
		SecurityAttributes sa(EVENT_ALL_ACCESS);
		running_event_ = CreateEventW(sa.Get(), TRUE, FALSE, px4::ipc::Running);
	}

	if (!running_event_) {
		ReleaseMutex(mutex_);
		CloseHandle(mutex_);
		mutex_ = nullptr;
		throw DriverHostError("px4::DriverHost::Run: CreateEventW(\"DriverHost_PX4_RunningEvent\") failed.");
	}

	/* 旧ホストのイベントを誰かが開いたままなら既存のオブジェクトが返るため、稼働完了まで非シグナルにする */
	ResetEvent(running_event_);

	{
		SecurityAttributes sa(EVENT_ALL_ACCESS);
		startup_event_ = CreateEventW(sa.Get(), TRUE, FALSE, px4::ipc::Startup);
	}

	if (!startup_event_) {
		ResetEvent(running_event_);
		CloseHandle(running_event_);
		running_event_ = nullptr;
		ReleaseMutex(mutex_);
		CloseHandle(mutex_);
		mutex_ = nullptr;
		throw DriverHostError("px4::DriverHost::Run: CreateEventW() failed.");
	}

	/* 待機中のクライアントが旧ホストの起動イベントを保持している場合も、パイプの準備前に接続させない */
	ResetEvent(startup_event_);

	device_manager_.reset(new px4::DeviceManager(dev_defs_, receiver_manager_));

	ctrl_server_.reset(new px4::CtrlServer(receiver_manager_));
	stream_server_.reset(new px4::StreamServer(receiver_manager_));
	card_readers_.reset(new px4::DeviceManagerCardReaders(*device_manager_));
	card_server_.reset(new px4::CardServer(*card_readers_, receiver_manager_));

	if (!ctrl_server_->Start())
		throw DriverHostError("px4::DriverHost::Run: CtrlServer::Start() failed.");
	if (!stream_server_->Start())
		throw DriverHostError("px4::DriverHost::Run: StreamServer::Start() failed.");
	/* カード用パイプだけの障害で既存の TS 受信を停止させない */
	card_server_->Start();

	SetEvent(running_event_);
	SetEvent(startup_event_);

	{
		NotifyIcon ni(L"ICON1", L"PX4 Device Driver");
		int n = 0;

		while (true) {
			Sleep(5000);
			if (!ctrl_server_->GetActiveConnectionCount() &&
				!stream_server_->GetActiveConnectionCount() &&
				!card_server_->GetActiveConnectionCount())
				n++;
			else
				n = 0;

			if (n < 3)
				continue;

			/*
			 * 接続数の確認から終了までの間に届いた接続を切らないよう、各サーバーのロック下で
			 * 無接続の確認と新規接続の受理停止を同時に確定させる。1つでも接続があれば受理を戻して待機を続ける
			 */
			if (!ctrl_server_->BeginShutdownIfIdle()) {
				n = 0;
				continue;
			}
			if (!stream_server_->BeginShutdownIfIdle()) {
				ctrl_server_->CancelShutdown();
				n = 0;
				continue;
			}
			if (!card_server_->BeginShutdownIfIdle()) {
				stream_server_->CancelShutdown();
				ctrl_server_->CancelShutdown();
				n = 0;
				continue;
			}
			break;
		}

		/*
		 * 機器を閉じる前に稼働イベントと起動イベントを閉じる。終了処理の間に起動された後続のホストは
		 * ミューテックスの解放を待って引き継ぎ、クライアントは旧ホストを稼働中と誤認せずに再試行する
		 */
		ResetEvent(running_event_);
		CloseHandle(running_event_);
		running_event_ = nullptr;

		CloseHandle(startup_event_);
		startup_event_ = nullptr;

		card_server_.reset();
		card_readers_.reset();
		stream_server_.reset();
		ctrl_server_.reset();
		device_manager_.reset();
	}

	ReleaseMutex(mutex_);
	CloseHandle(mutex_);
	mutex_ = nullptr;
}

} // namespace px4
