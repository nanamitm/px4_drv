// SPDX-License-Identifier: GPL-2.0-only
// USB 機器をつないだハブのポートの電源を入れ直す。
//
// ハブのポートの sysfs の disable (/sys/bus/usb/devices/<ハブの interface>/<ハブ>-port<N>/disable) に
// 1 を書いてから 0 を書くと、カーネルはそのポートの機器を切断し、つなぎ直して列挙し直す。
// 機器の authorized を書き換えるだけでは機器の中の状態は戻らないため、ポートの側を操作する。
// 切断と再接続は、ほかの抜き差しと同じく libusb のホットプラグの通知で届く。
#pragma once

#include <cstdint>
#include <string>

namespace px4::cuse {
struct UsbPortIdentity {
    std::string port; // sysfs と同じ "バス番号-ポートの経路" (例 1-1.3)。UsbPortPath() の値
    unsigned bus, address;
    std::uint16_t vendor, product;
};

// port の機器をつないだハブのポートの disable のパスを求める。port の形が違うときは空を返す。
// ハブがルートハブのときは "usb<バス番号>-port<N>" (例 1-3 は usb1 の interface 1-0:1.0 の下)。
std::string UsbPortDisablePath(const std::string &sysfs, const std::string &port);

// sysfs の port の機器が identity と同じ (バス番号、アドレス、VID、PID) ことを確かめてから、
// ハブのポートの disable に 1、0 の順に書く。成功は 0、失敗は負の errno を返し、理由をログへ残す。
// 機器が入れ替わっていたら -ESTALE を返し、ポートへは書かない。sysfs は通常 "/sys"。
int PowerCycleUsbPort(const std::string &sysfs, const UsbPortIdentity &identity, const std::string &label);
}
