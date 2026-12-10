// pipe.cpp - POSIX UNIX-domain-socket implementation of px4::Pipe
// (replaces Windows overlapped-I/O version)

#include "pipe.hpp"

#include <cerrno>
#include <cstdint>
#include <cstring>

#include <fcntl.h>
#include <sys/socket.h>
#include <poll.h>

#include "misc_posix.h"   /* for _px4_event_fd */

namespace px4 {

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static inline int get_fd(HANDLE h)
{
	return static_cast<int>(reinterpret_cast<intptr_t>(h) - 1);
}

// ---------------------------------------------------------------------------
// Constructors / Destructor
// ---------------------------------------------------------------------------

Pipe::Pipe(HANDLE handle) noexcept
	: handle_(handle),
	  ol_event_{}
{
}

Pipe::~Pipe()
{
	if (!IsConnected())
		return;

	::close(get_fd(handle_));
	handle_ = INVALID_HANDLE_VALUE;
	/* ol_event_[0/1] are always null on macOS – nothing to close */
}

// ---------------------------------------------------------------------------
// Read (without / with cancel)
// ---------------------------------------------------------------------------

bool Pipe::Read(void *buf, std::size_t size, std::size_t &return_size) noexcept
{
	return Read(buf, size, return_size, nullptr);
}

bool Pipe::Read(void *buf, std::size_t size, std::size_t &return_size,
		HANDLE cancel_event) noexcept
{
	if (!IsConnected()) {
		error_.assign(EBADF, std::generic_category());
		return false;
	}

	int fd         = get_fd(handle_);
	int cancel_fd  = _px4_event_fd(cancel_event);

	for (;;) {
		struct pollfd pfds[2];
		pfds[0].fd      = fd;
		pfds[0].events  = POLLIN;
		pfds[0].revents = 0;
		int nfds = 1;

		if (cancel_fd >= 0) {
			pfds[1].fd      = cancel_fd;
			pfds[1].events  = POLLIN;
			pfds[1].revents = 0;
			nfds = 2;
		}

		int r = ::poll(pfds, nfds, -1);
		if (r < 0) {
			if (errno == EINTR) continue;
			error_.assign(errno, std::generic_category());
			return false;
		}

		if (nfds == 2 && (pfds[1].revents & POLLIN)) {
			error_.assign(ECANCELED, std::generic_category());
			return false;
		}

		if (pfds[0].revents & (POLLERR | POLLNVAL)) {
			error_.assign(EIO, std::generic_category());
			return false;
		}
		if (pfds[0].revents & (POLLIN | POLLHUP)) {
			ssize_t n = ::recv(fd, buf, size, MSG_DONTWAIT);
			if (n < 0) {
				if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
				error_.assign(errno, std::generic_category());
				return false;
			}
			if (n == 0) {
				error_.assign(ECONNRESET, std::generic_category());
				return false;
			}
			return_size = static_cast<std::size_t>(n);
			return true;
		}
	}
}

// ---------------------------------------------------------------------------
// Write (without / with cancel)
// ---------------------------------------------------------------------------

bool Pipe::Write(const void *buf, std::size_t size,
		 std::size_t &return_size) noexcept
{
	return Write(buf, size, return_size, nullptr);
}

bool Pipe::Write(const void *buf, std::size_t size, std::size_t &return_size,
		 HANDLE cancel_event) noexcept
{
	if (!IsConnected()) {
		error_.assign(EBADF, std::generic_category());
		return false;
	}

	int fd        = get_fd(handle_);
	int cancel_fd = _px4_event_fd(cancel_event);

	/* macOS の AF_UNIX は MSG_DONTWAIT を指定しても、空き容量を超える send() が
	 * 待機を続けることがある。読み出しの止まった相手で取り消しが効かなくなるため、
	 * 記述子自体を非ブロッキングにする。受信側も poll() と MSG_DONTWAIT で待つため影響しない */
	int flags = ::fcntl(fd, F_GETFL);
	if (flags < 0 || (!(flags & O_NONBLOCK) && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)) {
		error_.assign(errno, std::generic_category());
		return false;
	}

	const char *p     = static_cast<const char *>(buf);
	std::size_t left  = size;
	return_size       = 0;

	while (left > 0) {
		struct pollfd pfds[2];
		pfds[0].fd      = fd;
		pfds[0].events  = POLLOUT;
		pfds[0].revents = 0;
		int nfds = 1;

		if (cancel_fd >= 0) {
			pfds[1].fd      = cancel_fd;
			pfds[1].events  = POLLIN;
			pfds[1].revents = 0;
			nfds = 2;
		}

		int r = ::poll(pfds, nfds, -1);
		if (r < 0) {
			if (errno == EINTR) continue;
			error_.assign(errno, std::generic_category());
			return false;
		}

		if (nfds == 2 && (pfds[1].revents & POLLIN)) {
			error_.assign(ECANCELED, std::generic_category());
			return false;
		}

		/* poll() 後も send() 自体が待機しないようにし、毎回キャンセルを確認する */
		if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
			error_.assign(EPIPE, std::generic_category());
			return false;
		}
		if (pfds[0].revents & POLLOUT) {
			ssize_t n = ::send(fd, p, left, MSG_NOSIGNAL | MSG_DONTWAIT);
			if (n < 0) {
				if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
				error_.assign(errno, std::generic_category());
				return false;
			}
			if (n == 0) {
				error_.assign(EPIPE, std::generic_category());
				return false;
			}
			p           += n;
			left        -= static_cast<std::size_t>(n);
			return_size += static_cast<std::size_t>(n);
		}
	}

	return true;
}

// ---------------------------------------------------------------------------
// Call helpers
// ---------------------------------------------------------------------------

bool Pipe::Call(void *buf, std::size_t size) noexcept
{
	return Call(buf, size, buf, size);
}

bool Pipe::Call(const void *buf_in, std::size_t size_in,
		void *buf_out, std::size_t size_out) noexcept
{
	std::size_t ret_size;

	if (!Write(buf_in, size_in, ret_size) || ret_size != size_in)
		return false;

	/* 応答側も SOCK_STREAM の分割を吸収し、要求した長さだけ消費する */
	auto *out = static_cast<std::uint8_t *>(buf_out);
	while (size_out) {
		if (!Read(out, size_out, ret_size) || !ret_size)
			return false;
		out += ret_size;
		size_out -= ret_size;
	}

	return true;
}

} // namespace px4
