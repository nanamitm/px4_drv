// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <sys/ioctl.h>
#include "ptx_ioctl.h"

namespace px4::cuse {
// PTX_SET_CHANNEL の freq_no と slot を、PIX-DT295 の選局の引数へ換算する。
// 換算式は driver/ptx_chrdev.c の ptx_chrdev_set_channel() と同じ。
struct Tune {
    bool satellite = false;
    // 衛星で slot が相対 TS 番号 (0〜7) のとき true。SourceFirmware::Tune() が TMCC から TSID を求める。
    bool relative = false;
    std::uint32_t khz = 0, tsid = 0;
};

// 衛星の slot が 8 未満なら相対 TS 番号、それ以上なら TSID として扱う (px4_chrdev_set_stream_id_s() と同じ)。
constexpr std::uint32_t RelativeStreamCount = 8;

inline int ChannelToTune(std::uint32_t system, const ptx_freq &freq, Tune &tune)
{
    tune = Tune{};
    if (system == PTX_UNSPECIFIED_SYSTEM)
        system = (freq.freq_no >= 0 && freq.freq_no < 24) ? PTX_ISDB_S_SYSTEM : PTX_ISDB_T_SYSTEM;
    if (system == PTX_ISDB_S_SYSTEM) {
        if (freq.freq_no < 0 || freq.freq_no >= 24 || freq.slot < 0)
            return -EINVAL;
        tune.satellite = true;
        tune.khz = freq.freq_no < 12 ? 1049480 + 38360 * freq.freq_no : 1613000 + 40000 * (freq.freq_no - 12);
        tune.relative = static_cast<std::uint32_t>(freq.slot) < RelativeStreamCount;
        tune.tsid = static_cast<std::uint32_t>(freq.slot);
        return 0;
    }
    if (system != PTX_ISDB_T_SYSTEM)
        return -EINVAL;
    std::int64_t khz = 0;
    if ((freq.freq_no >= 3 && freq.freq_no <= 12) || (freq.freq_no >= 22 && freq.freq_no <= 62))
        khz = 93143LL + static_cast<std::int64_t>(freq.freq_no) * 6000LL + static_cast<std::int64_t>(freq.slot) + (freq.freq_no == 12 ? 2000LL : 0LL);
    else if (freq.freq_no >= 63 && freq.freq_no <= 112)
        khz = 95143LL + static_cast<std::int64_t>(freq.freq_no) * 6000LL + static_cast<std::int64_t>(freq.slot);
    else
        return -EINVAL;
    if (khz <= 0 || khz > 0xffffffffLL)
        return -EINVAL;
    tune.khz = static_cast<std::uint32_t>(khz);
    return 0;
}

// recpt1 などが PTX_GET_CNR の地デジの値 (TC90522 の CNDAT) を dB へ換算する式。
inline double CndatToDb(double cndat)
{
    const double p = std::log10(5505024.0 / cndat) * 10;
    return 0.000024 * p * p * p * p - 0.0016 * p * p * p + 0.0398 * p * p + 0.5491 * p + 3.0965;
}

// C/N を dB で返す復調器 (torne の DiB8000) の値を、上の式で同じ dB になる CNDAT へ換算する。
// CXD2856ER の機種 (driver/cxd2856er_cnr.c) と同じく、利用者の換算式を変えずに dB を表示させるため。
// 式は P (= 10 log10(5505024 / CNDAT)) が 0〜40 の範囲で単調に増えるため、P を二分法で求める。
// 範囲外の値は端の値に揃える (P = 0 は約 3.1 dB、P = 40 は約 47.8 dB)。
inline std::uint32_t DbToCndat(double db)
{
    double low = 0, high = 40;
    const auto db_of = [](double p) {
        return 0.000024 * p * p * p * p - 0.0016 * p * p * p + 0.0398 * p * p + 0.5491 * p + 3.0965;
    };
    if (!(db > db_of(low)))
        return 5505024;
    if (db >= db_of(high))
        low = high;
    else
        for (int i = 0; i < 60; ++i) {
            const double mid = (low + high) / 2;
            (db_of(mid) < db ? low : high) = mid;
        }
    return static_cast<std::uint32_t>(std::lround(5505024.0 / std::pow(10.0, low / 10)));
}
}
