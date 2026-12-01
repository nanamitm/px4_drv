// SPDX-License-Identifier: GPL-2.0-only
// ハブのポートの電源の入れ直し (cuse/src/usb_port.cpp) のパスの組み立て、機器の照合、書き込みを確認する。
// /sys の代わりに一時ディレクトリへ同じ形のファイルを作るため、root も機器も不要。
// 通常のファイルは書いた値が残るだけなので、カーネルの disable の動作 (切断と再接続) は確かめない。
#include "usb_port.hpp"
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

using px4::cuse::PowerCycleUsbPort;
using px4::cuse::UsbPortDisablePath;
using px4::cuse::UsbPortIdentity;

namespace {
int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

void Mkdirs(const std::string &path)
{
    for (std::size_t i = 1; i <= path.size(); ++i)
        if (i == path.size() || path[i] == '/')
            ::mkdir(path.substr(0, i).c_str(), 0755);
}

void Put(const std::string &path, const std::string &text)
{
    Mkdirs(path.substr(0, path.rfind('/')));
    std::ofstream(path) << text;
}

std::string Read(const std::string &path)
{
    std::ifstream in(path);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

// sysfs と同じ形の機器 (port) と、そのハブのポートの disable を作る。
void Device(const std::string &sysfs, const std::string &port, const char *bus, const char *devnum,
            const char *vendor, const char *product)
{
    const std::string dir = sysfs + "/bus/usb/devices/" + port + "/";
    Put(dir + "busnum", std::string(bus) + "\n");
    Put(dir + "devnum", std::string(devnum) + "\n");
    Put(dir + "idVendor", std::string(vendor) + "\n");
    Put(dir + "idProduct", std::string(product) + "\n");
    Put(UsbPortDisablePath(sysfs, port), "x\n");
}
}

int main()
{
    char temp[] = "/tmp/px4-usb-port-XXXXXX";
    if (!::mkdtemp(temp)) {
        std::perror("mkdtemp");
        return 1;
    }
    const std::string sysfs = temp;

    // ハブの先 (1-1.3 は、ハブ 1-1 の interface 1-1:1.0 の下の 1-1-port3)。
    CHECK(UsbPortDisablePath(sysfs, "1-1.3") == sysfs + "/bus/usb/devices/1-1:1.0/1-1-port3/disable");
    // 2 段のハブの先。
    CHECK(UsbPortDisablePath(sysfs, "3-2.1.4") == sysfs + "/bus/usb/devices/3-2.1:1.0/3-2.1-port4/disable");
    // ルートハブのポート (1-3 は、usb1 の interface 1-0:1.0 の下の usb1-port3)。
    CHECK(UsbPortDisablePath(sysfs, "1-3") == sysfs + "/bus/usb/devices/1-0:1.0/usb1-port3/disable");
    // 2 桁の番号。
    CHECK(UsbPortDisablePath(sysfs, "12-10.11") == sysfs + "/bus/usb/devices/12-10:1.0/12-10-port11/disable");
    // ハブの構成の番号が 1 以外なら、その番号の interface の下。
    Put(sysfs + "/bus/usb/devices/2-4/bConfigurationValue", "2\n");
    CHECK(UsbPortDisablePath(sysfs, "2-4.1") == sysfs + "/bus/usb/devices/2-4:2.0/2-4-port1/disable");
    // 形の違う経路では、ディレクトリをたどらない。
    for (const char *bad : {"", "1", "-1", "a-1", "1-", "1-1.", "1-.1", "1-1..2", "1-1/../2", "1-x", "1-1.2a"})
        CHECK(UsbPortDisablePath(sysfs, bad).empty());

    // 同じ機器なら 1、0 の順に書き、最後に 0 が残る (sysfs と同じく切り詰めずに先頭へ書くため、改行は元のまま)。
    Device(sysfs, "1-1.3", "1", "7", "06b8", "103b");
    const std::string disable = UsbPortDisablePath(sysfs, "1-1.3");
    CHECK(PowerCycleUsbPort(sysfs, UsbPortIdentity{"1-1.3", 1, 7, 0x06b8, 0x103b}, "test") == 0);
    CHECK(Read(disable) == "0\n");

    // 別の機器へ入れ替わっていたら (アドレス、PID、バスの違い)、ポートへは書かない。
    Put(disable, "x\n");
    CHECK(PowerCycleUsbPort(sysfs, UsbPortIdentity{"1-1.3", 1, 8, 0x06b8, 0x103b}, "test") == -ESTALE);
    CHECK(PowerCycleUsbPort(sysfs, UsbPortIdentity{"1-1.3", 1, 7, 0x06b8, 0x103c}, "test") == -ESTALE);
    CHECK(PowerCycleUsbPort(sysfs, UsbPortIdentity{"1-1.3", 2, 7, 0x06b8, 0x103b}, "test") == -ESTALE);
    CHECK(Read(disable) == "x\n");

    // 機器が無い (抜かれた) なら書かない。
    CHECK(PowerCycleUsbPort(sysfs, UsbPortIdentity{"1-1.4", 1, 9, 0x06b8, 0x103b}, "test") == -ENOENT);

    // disable の無いカーネルでは失敗を返す。
    Device(sysfs, "1-2", "1", "3", "06b8", "103b");
    ::unlink(UsbPortDisablePath(sysfs, "1-2").c_str());
    CHECK(PowerCycleUsbPort(sysfs, UsbPortIdentity{"1-2", 1, 3, 0x06b8, 0x103b}, "test") == -ENOENT);

    // 書き込めない disable (読み取り専用の /sys に相当)。root は権限で失敗しないため確かめない。
    if (::geteuid() != 0) {
        Device(sysfs, "1-1.5", "1", "4", "06b8", "103b");
        ::chmod(UsbPortDisablePath(sysfs, "1-1.5").c_str(), 0444);
        CHECK(PowerCycleUsbPort(sysfs, UsbPortIdentity{"1-1.5", 1, 4, 0x06b8, 0x103b}, "test") == -EACCES);
        CHECK(Read(UsbPortDisablePath(sysfs, "1-1.5")) == "x\n");
    }

    if (std::system(("rm -rf " + sysfs).c_str()) != 0)
        std::printf("note: %s was not removed\n", sysfs.c_str());
    if (failures)
        return 1;
    std::printf("PASS usb_port_test\n");
    return 0;
}
