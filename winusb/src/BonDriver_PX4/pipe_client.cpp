// pipe_client.cpp

#include "pipe_client.hpp"

#include <chrono>
#include <system_error>

namespace px4 {

PipeClient::PipeClient() noexcept
	: Pipe()
{

}

PipeClient::~PipeClient()
{

}

bool PipeClient::Connect(const std::wstring &name, const PipeClientConfig &config, HANDLE cancel_event) noexcept
{
	std::wstring path = L"\\\\.\\pipe\\" + name;
	HANDLE pipe_handle;
	/* 他のクライアントとの競合で ERROR_PIPE_BUSY を繰り返しても、全体の待機が timeout を超えないようにする */
	const auto connect_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(config.timeout);
	bool first_attempt = true;

	while (true) {
		DWORD mode;
		DWORD wait_timeout = config.timeout;

		/* 0 はサーバー既定の待機 (NMPWAIT_USE_DEFAULT_WAIT) を表すため、期限の計算から外す */
		if (config.timeout > 0) {
			if (first_attempt) {
				first_attempt = false;
			} else {
				const auto now = std::chrono::steady_clock::now();
				if (now >= connect_deadline) {
					error_.assign(ERROR_SEM_TIMEOUT, std::system_category());
					return false;
				}
				const auto remain_us = std::chrono::duration_cast<std::chrono::microseconds>(connect_deadline - now).count();
				wait_timeout = static_cast<DWORD>((remain_us + 999) / 1000);
			}
		}

		if (!WaitNamedPipeW(path.c_str(), wait_timeout)) {
			error_.assign(GetLastError(), std::system_category());
			return false;
		}

		pipe_handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
		if (pipe_handle == INVALID_HANDLE_VALUE) {
			DWORD ec = GetLastError();

			if (ec == ERROR_PIPE_BUSY)
				continue;

			error_.assign(ec, std::system_category());
			return false;
		}

		mode = ((config.stream_read) ? PIPE_READMODE_BYTE : PIPE_READMODE_MESSAGE) | PIPE_WAIT;

		if (!SetNamedPipeHandleState(pipe_handle, &mode, nullptr, nullptr)) {
			CloseHandle(pipe_handle);
			error_.assign(GetLastError(), std::system_category());
			return false;
		}

		SetHandle(pipe_handle);

		break;
	}

	return true;
}

} // namespace px4
