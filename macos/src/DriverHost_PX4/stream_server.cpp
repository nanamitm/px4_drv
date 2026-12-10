// stream_server.cpp - macOS version (identical logic to Windows, included for completeness)

#define msg_prefix "px4_libusb"

#include "stream_server.hpp"

#include <thread>

#include "msg.h"
#include "command.hpp"
#include "command_reader.hpp"
#include "stream_frame.hpp"
#include "misc_posix.h"

namespace px4 {

StreamServer::StreamServer(px4::ReceiverManager &receiver_manager) noexcept
	: ServerBase(L"px4_data_pipe", receiver_manager)
{
	pipe_config_.in_buffer_size  = 512;
	pipe_config_.out_buffer_size = 188 * 4096;
	pipe_config_.stream_pipe     = false;
	pipe_config_.stream_read     = false;
	pipe_config_.default_timeout = 2000;
}

px4::ServerBase::Connection *
StreamServer::CreateConnection(std::unique_ptr<px4::PipeServer> &pipe)
{
	return new StreamConnection(*this, pipe);
}

StreamServer::StreamConnection::StreamConnection(
	ServerBase &parent, std::unique_ptr<px4::PipeServer> &pipe) noexcept
	: Connection(parent, pipe),
	stream_quit_event_(CreateEventW(nullptr, TRUE, FALSE, nullptr))
{
}

void StreamServer::StreamConnection::Worker() noexcept
{
	if (!stream_quit_event_) {
		delete this;
		return;
	}
	std::size_t size = config_.in_buffer_size;
	std::unique_ptr<std::uint8_t[]> buf(new std::uint8_t[size]);
	std::shared_ptr<px4::ReceiverBase::StreamBuffer> stream_buf;
	std::unique_ptr<std::thread> stream_th;

	while (true) {
		/* データ接続にもコマンド全体が揃うまで待ち、次のコマンドを読み込まない */
		if (!px4::ReadExact(*conn_, buf.get(), sizeof(px4::command::DataCmd), quit_event_))
			break;

		int ret = true;
		auto *cmd = reinterpret_cast<px4::command::DataCmd *>(buf.get());

		switch (cmd->cmd) {
		case px4::command::DataCmdCode::SET_DATA_ID:
		case px4::command::DataCmdCode::SET_DATA_ID_FRAMED:
			if (stream_buf) break;

			/* 受信機ではなくバッファを保持し、受信機の解放後も参照先を残す */
			stream_buf = receiver_manager_.BindStream(cmd->data_id);
			if (!stream_buf) { ret = false; break; }

			stream_buf->PrepareRead();
			try {
				stream_th.reset(new std::thread(
					&px4::StreamServer::StreamConnection::StreamWorker,
					this,
					stream_buf,
					cmd->cmd == px4::command::DataCmdCode::SET_DATA_ID_FRAMED));
			} catch (...) {
				ret = false;
			}
			break;

		case px4::command::DataCmdCode::PURGE:
			if (!stream_buf) break;

			/* 初期化を諦めた場合は前チャンネルの TS が残るため、記録に残す */
			if (!stream_buf->Purge())
				msg_err("px4::StreamServer::StreamConnection::Worker: Purge() failed.\n");
			break;

		default:
			ret = false;
			break;
		}

		if (!ret) break;
	}

	/* 接続終了時はホスト全体の停止を待たず、詰まった送信も取り消す */
	SetEvent(stream_quit_event_);
	if (stream_th) {
		stream_buf->StopRequest();
		stream_th->join();
		stream_th.reset();
	}

	delete this;
}

void StreamServer::StreamConnection::StreamWorker(
	std::shared_ptr<px4::ReceiverBase::StreamBuffer> stream_buf, bool framed) noexcept
{
	msg_dbg("px4::StreamServer::StreamConnection::StreamWorker\n");

	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

	stream_buf->HandleReadWithEpoch(
		config_.out_buffer_size / 4,
		[this, framed](const void *buf, std::size_t size, std::uint32_t epoch) {
			if (framed) {
				if (!size || size > px4::StreamFrameMax) return false;
				const px4::StreamFrameHeader header{px4::StreamFrameMagic, epoch, static_cast<std::uint32_t>(size)};
				std::size_t written = 0;
				if (!conn_->Write(&header, sizeof(header), written, stream_quit_event_) || written != sizeof(header))
					return false;
			}
			return conn_->Write(buf, size, size, stream_quit_event_);
		});

	msg_dbg("px4::StreamServer::StreamConnection::StreamWorker: exit\n");
}

} // namespace px4
