/*
 * PIX-DT295 の長時間受信の実機試験。BonDriver から 1 つのチャンネルを指定した時間受信し、
 * その間に一定の間隔で信号レベル (C/N) を求める。旧 source-fr (DTP2) は CS ND06 を C/N の 250 ms ごとの
 * 読み出しと合わせて受信すると 26.8 分で止まったため、補助コアを使う方式はこの条件で確かめる
 * (experimental/dt295-firmware/aux-prefetch-design.md の試験 2)。
 *
 * 同期、TEI、CC の検査は channel_switch_stress と同じ。1 分ごとに累計を出し、TS が 10 秒途切れたら
 * 停止として終了する。
 *
 * 使い方: dt295_long_rx.exe <BonDriver.dll> <space> <channel> <minutes> <signal-interval-ms>
 * 終了コード: 0 は停止も異常もなし、1 は停止か異常あり、2 以上は起動や選局の失敗。
 */
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cwchar>

#include <windows.h>

#include "IBonDriver2.h"

namespace {

using Clock = std::chrono::steady_clock;

struct Counts final {
	std::uint64_t packets = 0;
	std::uint64_t minute_packets = 0;
	std::uint64_t sync_errors = 0;
	std::uint64_t transport_errors = 0;
	std::uint64_t continuity_errors = 0;
};

/* 188 バイト単位で検査する。adaptation field の長さを確かめてから discontinuity を読む。 */
void Inspect(const BYTE *buffer, DWORD size, Counts &counts, std::array<int, 8192> &last)
{
	for (DWORD offset = 0; offset + 188 <= size; offset += 188) {
		const BYTE *packet = buffer + offset;
		counts.packets++;
		counts.minute_packets++;
		if (packet[0] != 0x47) {
			counts.sync_errors++;
			continue;
		}
		if (packet[1] & 0x80)
			counts.transport_errors++;
		const unsigned pid = static_cast<unsigned>(packet[1] & 0x1f) << 8 | packet[2];
		const unsigned adaptation = (packet[3] >> 4) & 0x03;
		const unsigned counter = packet[3] & 0x0f;
		if (!adaptation || ((adaptation & 0x02) && packet[4] >= 184)) {
			counts.sync_errors++;
			continue;
		}
		if ((adaptation & 0x02) && packet[4] >= 1 && (packet[5] & 0x80))
			last[pid] = -1;
		if ((adaptation & 0x01) && pid != 0x1fff) {
			if (last[pid] >= 0 && counter != ((static_cast<unsigned>(last[pid]) + 1) & 0x0f)) {
				counts.continuity_errors++;
				std::fprintf(stderr, "continuity error: pid=0x%04x previous=%d current=%u packet=%llu\n",
					pid, last[pid], counter, static_cast<unsigned long long>(counts.packets));
			}
			last[pid] = static_cast<int>(counter);
		}
	}
}

double Minutes(Clock::duration elapsed)
{
	return std::chrono::duration<double, std::ratio<60>>(elapsed).count();
}

} // namespace

int wmain(int argc, wchar_t **argv)
{
	if (argc != 6) {
		std::fprintf(stderr,
			"Usage: dt295_long_rx.exe <BonDriver.dll> <space> <channel> <minutes> <signal-interval-ms>\n");
		return 2;
	}
	HMODULE module = LoadLibraryW(argv[1]);
	if (!module) {
		std::fprintf(stderr, "Failed to load BonDriver. error: %lu\n", GetLastError());
		return 3;
	}
	auto create_bon_driver = reinterpret_cast<IBonDriver *(*)()>(GetProcAddress(module, "CreateBonDriver"));
	auto *bon_driver = create_bon_driver ? static_cast<IBonDriver2 *>(create_bon_driver()) : nullptr;
	if (!bon_driver || !bon_driver->OpenTuner()) {
		std::fprintf(stderr, "Failed to open tuner.\n");
		if (bon_driver)
			bon_driver->Release();
		FreeLibrary(module);
		return 4;
	}
	const DWORD space = std::wcstoul(argv[2], nullptr, 10);
	const DWORD channel = std::wcstoul(argv[3], nullptr, 10);
	const auto duration = std::chrono::minutes(std::wcstoul(argv[4], nullptr, 10));
	const auto interval = std::chrono::milliseconds(std::wcstoul(argv[5], nullptr, 10));
	if (!bon_driver->SetChannel(space, channel)) {
		std::fprintf(stderr, "Failed to tune. space: %lu, channel: %lu\n", space, channel);
		bon_driver->CloseTuner();
		bon_driver->Release();
		FreeLibrary(module);
		return 5;
	}
	bon_driver->PurgeTsStream();

	Counts counts;
	std::array<int, 8192> last;
	last.fill(-1);
	std::uint64_t signal_calls = 0;
	double signal_min = 1e9, signal_max = -1e9, signal_call_max_ms = 0;
	bool stalled = false;
	const auto start = Clock::now();
	auto next_signal = start;
	auto next_report = start + std::chrono::minutes(1);
	auto last_data = start;

	while (Clock::now() - start < duration) {
		const auto now = Clock::now();
		/* 信号レベルは受信と同じスレッドで求める。アプリの受信ループと同じく、取得の間は TS を読まない。 */
		if (now >= next_signal) {
			const auto before = Clock::now();
			const double level = bon_driver->GetSignalLevel();
			const double ms = std::chrono::duration<double, std::milli>(Clock::now() - before).count();
			signal_call_max_ms = ms > signal_call_max_ms ? ms : signal_call_max_ms;
			if (level > 0) {
				signal_min = level < signal_min ? level : signal_min;
				signal_max = level > signal_max ? level : signal_max;
			}
			signal_calls++;
			next_signal += interval;
		}
		if (now >= next_report) {
			std::printf("minute=%.0f packets=%llu minute_packets=%llu sync_errors=%llu transport_errors=%llu "
				"continuity_errors=%llu signal=%.2f..%.2f signal_calls=%llu signal_call_max_ms=%.1f\n",
				Minutes(now - start), static_cast<unsigned long long>(counts.packets),
				static_cast<unsigned long long>(counts.minute_packets),
				static_cast<unsigned long long>(counts.sync_errors),
				static_cast<unsigned long long>(counts.transport_errors),
				static_cast<unsigned long long>(counts.continuity_errors), signal_min, signal_max,
				static_cast<unsigned long long>(signal_calls), signal_call_max_ms);
			std::fflush(stdout);
			counts.minute_packets = 0;
			next_report += std::chrono::minutes(1);
		}
		/* 旧 DTP2 の停止では TS が途切れたまま戻らなかった。10 秒で停止として記録し、時刻を残す。 */
		if (now - last_data > std::chrono::seconds(10)) {
			std::printf("STALL no TS for 10 s at %.1f min\n", Minutes(now - start));
			stalled = true;
			break;
		}
		bon_driver->WaitTsStream(50);
		while (bon_driver->GetReadyCount()) {
			BYTE *buffer = nullptr;
			DWORD size = 0;
			DWORD remain = 0;
			if (!bon_driver->GetTsStream(&buffer, &size, &remain) || !buffer)
				break;
			if (size)
				last_data = Clock::now();
			Inspect(buffer, size, counts, last);
		}
	}

	std::printf("total minutes=%.1f packets=%llu sync_errors=%llu transport_errors=%llu continuity_errors=%llu "
		"signal=%.2f..%.2f signal_calls=%llu signal_call_max_ms=%.1f stalled=%d\n",
		Minutes(Clock::now() - start), static_cast<unsigned long long>(counts.packets),
		static_cast<unsigned long long>(counts.sync_errors),
		static_cast<unsigned long long>(counts.transport_errors),
		static_cast<unsigned long long>(counts.continuity_errors), signal_min, signal_max,
		static_cast<unsigned long long>(signal_calls), signal_call_max_ms, stalled ? 1 : 0);
	bon_driver->CloseTuner();
	bon_driver->Release();
	FreeLibrary(module);
	return stalled || counts.sync_errors || counts.transport_errors || counts.continuity_errors ? 1 : 0;
}
