// SPDX-License-Identifier: GPL-2.0-only
#include "usb_port.hpp"
#include "msg.h"
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <unistd.h>

namespace px4::cuse {
namespace {
bool ReadText(const std::string &path, std::string &text)
{
    std::ifstream in(path);
    if (!std::getline(in, text))
        return false;
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
        text.pop_back();
    return true;
}

bool ReadNumber(const std::string &path, int base, unsigned long &value)
{
    std::string text;
    if (!ReadText(path, text) || text.empty())
        return false;
    char *end = nullptr;
    errno = 0;
    value = std::strtoul(text.c_str(), &end, base);
    return !errno && end && !*end;
}

// sysfs の属性は 1 回の write で値を受け取る。部分的な書き込みは失敗として扱う。
int WriteText(const std::string &path, const char *text)
{
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    const std::size_t size = std::strlen(text);
    const ssize_t written = ::write(fd, text, size);
    const int error = written < 0 ? -errno : static_cast<std::size_t>(written) != size ? -EIO : 0;
    ::close(fd);
    return error;
}

bool Digits(const std::string &text)
{
    return !text.empty() && text.find_first_not_of("0123456789") == std::string::npos;
}
}

std::string UsbPortDisablePath(const std::string &sysfs, const std::string &port)
{
    const auto dash = port.find('-');
    if (dash == std::string::npos || !Digits(port.substr(0, dash)))
        return {};
    const std::string bus = port.substr(0, dash);
    // ポートの経路の各段が数字であることを確かめ、"1-1./2" のような名前でディレクトリをたどらない。
    const std::string path = port.substr(dash + 1);
    for (std::size_t start = 0;;) {
        const auto next = path.find('.', start);
        if (!Digits(path.substr(start, next == std::string::npos ? std::string::npos : next - start)))
            return {};
        if (next == std::string::npos)
            break;
        start = next + 1;
    }
    // 経路の最後の段がハブのポートの番号。段が 1 つならルートハブのポート。
    const auto dot = port.rfind('.');
    const bool root = dot == std::string::npos;
    const std::string number = port.substr((root ? dash : dot) + 1);
    // ハブの名前 (port のディレクトリの接頭辞) と、ポートのディレクトリを持つハブの interface。
    const std::string hub = root ? "usb" + bus : port.substr(0, dot);
    const std::string hub_device = root ? bus + "-0" : hub;
    unsigned long configuration = 1;
    if (!ReadNumber(sysfs + "/bus/usb/devices/" + hub + "/bConfigurationValue", 10, configuration) || !configuration)
        configuration = 1;
    return sysfs + "/bus/usb/devices/" + hub_device + ":" + std::to_string(configuration) + ".0/" + hub + "-port" +
        number + "/disable";
}

int PowerCycleUsbPort(const std::string &sysfs, const UsbPortIdentity &identity, const std::string &label)
{
    const std::string disable = UsbPortDisablePath(sysfs, identity.port);
    if (disable.empty()) {
        msg_err("%s: port power cycle skipped: unexpected port path %s\n", label.c_str(), identity.port.c_str());
        return -EINVAL;
    }
    // 開いた後に抜かれて別の機器が同じポートへ挿された場合に、その機器の電源を切らない。
    const std::string device = sysfs + "/bus/usb/devices/" + identity.port + "/";
    unsigned long bus = 0, address = 0, vendor = 0, product = 0;
    if (!ReadNumber(device + "busnum", 10, bus) || !ReadNumber(device + "devnum", 10, address) ||
        !ReadNumber(device + "idVendor", 16, vendor) || !ReadNumber(device + "idProduct", 16, product)) {
        msg_err("%s: port power cycle skipped: %s is not readable\n", label.c_str(), device.c_str());
        return -ENOENT;
    }
    if (bus != identity.bus || address != identity.address || vendor != identity.vendor ||
        product != identity.product) {
        msg_info("%s: port power cycle skipped: port %s now has %03lu:%03lu %04lx:%04lx\n", label.c_str(),
                 identity.port.c_str(), bus, address, vendor, product);
        return -ESTALE;
    }
    if (const int rc = WriteText(disable, "1")) {
        // コンテナの中など、/sys が読み取り専用 (-EROFS) や、disable の無い古いカーネル (-ENOENT)。
        msg_err("%s: port power cycle failed: cannot write 1 to %s (%s)\n", label.c_str(), disable.c_str(),
                std::strerror(-rc));
        return rc;
    }
    if (const int rc = WriteText(disable, "0")) {
        msg_err("%s: port %s left disabled: cannot write 0 to %s (%s); reconnect USB\n", label.c_str(),
                identity.port.c_str(), disable.c_str(), std::strerror(-rc));
        return rc;
    }
    msg_info("%s: port %s power cycled\n", label.c_str(), identity.port.c_str());
    return 0;
}
}
