// SPDX-License-Identifier: GPL-2.0-only
// PIX-DT295 の direct-fr-prefetch (補助コアの先読み) を、模擬の USB 機器で確かめる。USB は開かない。
// 起動、世代の受け渡し、取り込みの停止、終了時の復元、補助コアが応答しない場合の直接読み出しへの切り替えを、
// SourceFirmware の実装をそのまま使って確かめる。補助コアの命令列そのものは tests/test_aux_prefetch.py の
// 命令モデルで確かめているため、ここでの補助コアはメールボックスの契約だけを真似る。
//
// 引数: dt295-direct-prefetch.bin (DTP5) と dt295-direct-fr.bin (DTP3)。
// ブート ROM の内容は持たないため、模擬の platform::Sha256 はブート領域の大きさのときだけ既知の値を返す。
#include "../src/DriverHost_PX4/dt295/source_firmware.hpp"
#include "../src/DriverHost_PX4/dt295/platform.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

using px4::dt295::SourceFirmware;
using Bytes = std::vector<std::uint8_t>;

namespace {
std::string logged;
Bytes prefetch_bundle, direct_bundle;
}

extern "C" int msg_printf(const char *format, ...)
{
    char line[1024];
    va_list args;
    va_start(args, format);
    const int n = std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    logged += line;
    return n;
}

namespace px4::dt295::platform {
bool EmbeddedBundle(bool direct, const std::uint8_t *&data, std::size_t &size)
{
    data = direct ? direct_bundle.data() : nullptr;
    size = direct ? direct_bundle.size() : 0;
    return data != nullptr;
}

bool EmbeddedPrefetchBundle(const std::uint8_t *&data, std::size_t &size)
{
    data = prefetch_bundle.data();
    size = prefetch_bundle.size();
    return !prefetch_bundle.empty();
}

bool Sha256(const std::uint8_t *, std::size_t size, std::array<std::uint8_t, 32> &digest)
{
    // source_firmware.cpp の BootDigest。ブート領域 (0x3910 バイト) の照合だけに使われる。
    constexpr char boot[] = "0bdf3af8c2d4ab49edd69740bd751e698e337e2df542ac4cedcbe4ba99c3e9b0";
    if (size != 0x3910)
        return false;
    for (size_t i = 0; i < digest.size(); ++i)
        digest[i] = static_cast<std::uint8_t>(std::stoul(std::string(boot + i * 2, 2), nullptr, 16));
    return true;
}
}

namespace {
int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

constexpr std::uint32_t Stage = 0xc4620, ReadWindow = 0xe9ebc, WriteWindow = 0xea3d8, Aperture = 0x80000;
constexpr std::uint32_t Run = 0x01902010, Cluster = 0x01700000, Vector = 0x017ffffc, AuxRam = 0x017a0000;
constexpr std::uint32_t Sig = 0x017a3c00, Alive = 0x017a3c40, RunWord = 0x017a3c80, Ack = 0x017a3cc0,
    Head = 0x017a3d00, Tail = 0x017a3d40;
constexpr std::uint32_t Signature = 0x50415031;

// BC の制御転送 (要求 0xbc) と、メモリー窓の先のチップの番地を真似る機器。
class MockDevice {
public:
    // 補助コアの振る舞い。starts: 放すと動き出す。answers: RUN の世代に ACK で応答する。
    // releases: RUN=0 に ACK=0 で応答する。holds: 保持で周回が止まる。
    bool starts = true, answers = true, releases = true, holds = true;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> chip_writes; // (番地, 4 バイトの値)
    std::vector<std::pair<std::uint32_t, std::uint32_t>> bc_writes;   // (番地, バイト数)
    std::vector<std::uint32_t> service_words;                         // SERVICE の要求の word 9
    Bytes aux_image;
    std::uint32_t now = 0;

    MockDevice()
    {
        bc_.assign(1u << 24, 0);
        for (std::uint32_t i = 0; i < 0x3910; ++i)
            bc_[0xe9000 + i] = static_cast<std::uint8_t>(i * 7 + 3);
        Set(ReadWindow, {0x00, 0xf0, 0x00, 0x00});
        Set(WriteWindow, {0x00, 0xf0, 0x00, 0x00});
        Set(0x82008, {0, 0});
        Set(0xf10014, {0, 0});
        Set(0xf10018, {0, 0});
        Set(0xf10118, {0x90, 0});
        Set(0xf1011c, {0x47, 0x9f});
        Set(0xf001f0, {0, 0, 0, 0});
        Set(0xf10004, {0x08, 0x00});
        Set(0xfd814c, {0, 0, 0, 15});
        PutChip(0x01600000, 0x000200ff);
        PutChip(0x01600004, 0x01000000);
        PutChip(Cluster, 0x000200ff);
        PutChip(Cluster + 4, 0x0d8f7ff3);
        for (std::uint32_t i = 0; i < 0x4000; ++i)
            chip_[AuxRam + i] = static_cast<std::uint8_t>(i * 13 + 1);
        boot_ = Region(0xe9000, 0x3910);
        aux_ram_ = ChipRegion(AuxRam, 0x4000);
    }

    dt295_io Io() { return {Control, Now, Delay, nullptr, this, nullptr, nullptr}; }
    std::uint32_t GetChip(std::uint32_t address) const
    {
        std::uint32_t value = 0;
        for (std::uint32_t i = 0; i < 4; ++i)
            value = value << 8 | ChipByte(address + i);
        return value;
    }
    void PutChip(std::uint32_t address, std::uint32_t value)
    {
        for (std::uint32_t i = 0; i < 4; ++i)
            chip_[address + i] = static_cast<std::uint8_t>(value >> (24 - 8 * i));
    }
    Bytes ChipRegion(std::uint32_t address, std::uint32_t size) const
    {
        Bytes bytes(size);
        for (std::uint32_t i = 0; i < size; ++i)
            bytes[i] = ChipByte(address + i);
        return bytes;
    }
    bool BootRestored() const { return Region(0xe9000, 0x3910) == boot_; }
    bool AuxRestored() const
    {
        return ChipRegion(AuxRam, 0x4000) == aux_ram_ && GetChip(Vector) == 0 &&
            GetChip(Cluster) == 0x000200ff && GetChip(Cluster + 4) == 0x0d8f7ff3;
    }
    bool Running() const { return running_; }
    bool TouchedAux() const
    {
        return std::any_of(chip_writes.begin(), chip_writes.end(),
                           [](const auto &write) { return write.first >= 0x01700000 && write.first < 0x01800000; });
    }
    // from 以降の書き込みの記録で、(番地, 値) が最初に現れる位置。なければ -1。
    long Index(std::uint32_t address, std::uint32_t value, size_t from = 0) const
    {
        for (size_t i = from; i < chip_writes.size(); ++i)
            if (chip_writes[i] == std::pair{address, value})
                return static_cast<long>(i);
        return -1;
    }

private:
    Bytes bc_;
    std::unordered_map<std::uint32_t, std::uint8_t> chip_;
    Bytes boot_, aux_ram_;
    bool running_ = false;
    std::uint32_t generation_ = 0;

    void Set(std::uint32_t address, std::initializer_list<std::uint8_t> bytes)
    {
        std::copy(bytes.begin(), bytes.end(), bc_.begin() + address);
    }
    Bytes Region(std::uint32_t address, std::uint32_t size) const
    {
        return Bytes(bc_.begin() + address, bc_.begin() + address + size);
    }
    std::uint8_t ChipByte(std::uint32_t address) const
    {
        const auto i = chip_.find(address);
        return i == chip_.end() ? 0 : i->second;
    }
    std::uint32_t Be(std::uint32_t address) const
    {
        return std::uint32_t(bc_[address]) << 24 | std::uint32_t(bc_[address + 1]) << 16 |
            std::uint32_t(bc_[address + 2]) << 8 | bc_[address + 3];
    }

    // 補助コアの周回。転送 1 回ごとに 1 周以上進む実機を、転送 1 回で 1 周として真似る。
    void Tick()
    {
        if (!running_)
            return;
        PutChip(Alive, GetChip(Alive) + 1);
        const auto run = GetChip(RunWord);
        if (run == generation_ || (run ? !answers : !releases))
            return;
        generation_ = run;
        if (run)
            PutChip(Head, 0);
        PutChip(Ack, run);
    }

    void ChipWritten(std::uint32_t address, std::uint32_t value)
    {
        chip_writes.emplace_back(address, value);
        if (address == Run && value == 0x04000000)
            PutChip(Run, 0); // 取り込みの停止はすぐに完了する。
        if ((address == Cluster || address == Cluster + 4) && value == 0xffffffff && holds)
            running_ = false;
        if (address == Cluster && value == 0xfffcffff && starts && GetChip(Vector) == 0x000a1000 &&
            ChipRegion(AuxRam + 0x1000, static_cast<std::uint32_t>(aux_image.size())) == aux_image) {
            running_ = true;
            generation_ = 0;
            PutChip(Sig, Signature);
        }
    }

    void Pif1()
    {
        Bytes reply(64);
        const auto op = Be(Stage + 8), sequence = Be(Stage + 4);
        Bytes data;
        if (op == 1) {
            data = {0,0,0,1, 0,0,0,40, 0,0,0,40, 0x06,0xb8,0x10,0x3b};
        } else if (op == 3) {
            // I2C の一括: アドレス、送信数、受信数、送信データの並び。受信は地デジのロック判定を満たす値を返す。
            const auto size = Be(Stage + 16);
            std::uint32_t count = 0, at = Stage + 24;
            Bytes rx;
            while (at < Stage + 24 + size) {
                const auto tx = bc_[at + 1], n = bc_[at + 2], first = bc_[at + 3];
                for (unsigned i = 0; i < n; ++i)
                    rx.push_back(first == 0xb0 ? 0x0f : 0);
                at += 3 + tx;
                ++count;
            }
            data = {0,0,0,0, 0,0,0,static_cast<std::uint8_t>(count)};
            data.insert(data.end(), rx.begin(), rx.end());
        } else if (op == 4) {
            // SERVICE。送るものがない応答 (同期の位置が未確定のまま)。word 9 を記録する。
            service_words.push_back(Be(Stage + 36));
            data = {0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,4, 0,0,0,0, 0xff,0xff,0xff,0xff};
        }
        const std::uint32_t header[] = {0x50494631, sequence, op | 0x80000000u, 0, 1,
                                        static_cast<std::uint32_t>(data.size())};
        for (size_t i = 0; i < 6; ++i)
            for (size_t b = 0; b < 4; ++b)
                reply[i * 4 + b] = static_cast<std::uint8_t>(header[i] >> (24 - 8 * b));
        std::copy(data.begin(), data.end(), reply.begin() + 24);
        std::copy(reply.begin(), reply.end(), bc_.begin() + Stage);
    }

    static int Control(void *ctx, std::uint8_t type, std::uint8_t request, std::uint16_t value, std::uint16_t index,
                       void *data, std::uint16_t size, unsigned)
    {
        auto &self = *static_cast<MockDevice *>(ctx);
        if (request != 0xbc)
            return -EINVAL;
        ++self.now;
        self.Tick();
        const std::uint32_t address = std::uint32_t(value & 0xff00) << 8 | index;
        auto *bytes = static_cast<std::uint8_t *>(data);
        const bool aperture = address >= Aperture && address < Aperture + 0x20000;
        if (type & 0x80) {
            for (std::uint16_t i = 0; i < size; ++i)
                bytes[i] = aperture ? self.ChipByte(self.Be(ReadWindow) + address - Aperture + i) : self.bc_[address + i];
            return 0;
        }
        if ((value & 0xff) == 0x7e && address == Stage) {
            std::copy(bytes, bytes + size, self.bc_.begin() + Stage);
            self.Pif1();
            return 0;
        }
        if (!aperture) {
            self.bc_writes.emplace_back(address, size);
            std::copy(bytes, bytes + size, self.bc_.begin() + address);
            return 0;
        }
        const auto base = self.Be(WriteWindow) + address - Aperture;
        for (std::uint16_t i = 0; i < size; ++i)
            self.chip_[base + i] = bytes[i];
        for (std::uint16_t i = 0; i + 4 <= size; i += 4)
            self.ChipWritten(base + i, self.GetChip(base + i));
        return 0;
    }
    static std::uint32_t Now(void *ctx) { return static_cast<MockDevice *>(ctx)->now; }
    static void Delay(void *ctx, unsigned ms) { static_cast<MockDevice *>(ctx)->now += ms; }
};

Bytes AuxImage()
{
    // DTP5 の 4 番目の区分 (補助コアのイメージ)。SourceFirmware と同じく 4 バイトの倍数へ詰める。
    std::uint32_t sizes[4];
    for (int i = 0; i < 4; ++i)
        sizes[i] = std::uint32_t(prefetch_bundle[4 + i * 4]) << 24 | std::uint32_t(prefetch_bundle[5 + i * 4]) << 16 |
            std::uint32_t(prefetch_bundle[6 + i * 4]) << 8 | prefetch_bundle[7 + i * 4];
    const size_t offset = 20 + sizes[0] + sizes[1] + sizes[2];
    Bytes image(prefetch_bundle.begin() + offset, prefetch_bundle.begin() + offset + sizes[3]);
    image.resize((image.size() + 3) & ~size_t(3));
    return image;
}

struct Session {
    MockDevice device;
    SourceFirmware source;
    explicit Session(bool prefetch) : source(true, prefetch) { device.aux_image = AuxImage(); }
    int Open()
    {
        logged.clear();
        int rc = source.LoadEmbedded();
        if (!rc)
            rc = source.Start(device.Io());
        if (!rc)
            rc = source.Tune(false, 557143, 0);
        return rc;
    }
    bool NoUsbHandover() const
    {
        // 0x00F1010C の bit 3 は USB のブロックを補助コアへ渡し、主CPUの EP0 を止める。この方式は書かない。
        return std::none_of(device.bc_writes.begin(), device.bc_writes.end(), [](const auto &write) {
            return write.first < 0xf1010e && write.first + write.second > 0xf1010c;
        });
    }
};

void TestStagedSession()
{
    Session s(true);
    CHECK(s.Open() == 0);
    CHECK(s.device.Running());
    CHECK(s.device.GetChip(Sig) == Signature);
    CHECK(logged.find("auxiliary core prefetch running") != std::string::npos);
    CHECK(s.device.ChipRegion(AuxRam + 0x1000, static_cast<std::uint32_t>(s.device.aux_image.size())) == s.device.aux_image);

    // 1 回目: 読み出し位置の初期化の後に TAIL=0、RUN=1 を書き、ACK を待ってから取り込みを始める。
    const auto before = s.device.chip_writes.size();
    CHECK(s.source.Capture(true) == 0);
    CHECK(s.source.Staged());
    const auto read = s.device.Index(0x0190202c, 0, before), tail = s.device.Index(Tail, 0, before),
        run = s.device.Index(RunWord, 1, before), start = s.device.Index(Run, 0x02000000, before);
    CHECK(read >= 0 && tail > read && run > tail && start > run);
    CHECK(s.device.GetChip(Ack) == 1);
    CHECK(s.source.Service() == 0 && s.source.Service() == 0);
    CHECK(s.device.service_words.size() == 2 && s.device.service_words[0] == 1 && s.device.service_words[1] == 1);

    // 停止: RUN=0 と ACK=0 を、取り込みの停止 (Run に 0x04000000) より前に行う。コアは動いたまま次の世代を待つ。
    const auto stop_from = s.device.chip_writes.size();
    CHECK(s.source.Capture(false) == 0);
    CHECK(!s.source.Staged());
    const auto release = s.device.Index(RunWord, 0, stop_from), stop = s.device.Index(Run, 0x04000000, stop_from);
    CHECK(release >= 0 && stop > release);
    CHECK(s.device.GetChip(Ack) == 0 && s.device.Running());

    // 2 回目 (選局のやり直し): 新しい世代を渡す。
    CHECK(s.source.Tune(false, 563143, 0) == 0);
    CHECK(s.source.Capture(true) == 0);
    CHECK(s.source.Staged() && s.device.GetChip(Ack) == 2);
    CHECK(s.source.Service() == 0 && s.device.service_words.back() == 1);

    // 受信中の終了: リングを取り戻し、コアを保持して前像へ戻してから、取り込みを止める。
    const auto close_from = s.device.chip_writes.size();
    CHECK(s.source.Close() == 0);
    CHECK(!s.device.Running());
    const auto released = s.device.Index(RunWord, 0, close_from), held = s.device.Index(Cluster, 0xffffffff, close_from),
        clock = s.device.Index(Cluster + 4, 0x0d8f7ff3, close_from), stopped = s.device.Index(Run, 0x04000000, close_from);
    CHECK(released >= 0 && held > released && clock > held && stopped > clock);
    CHECK(s.device.AuxRestored() && s.device.BootRestored());
    CHECK(logged.find("restoration verified") != std::string::npos);
    CHECK(s.NoUsbHandover());
}

void TestDefaultUnchanged()
{
    // direct-fr (DTP3) は補助コアに触れず、SERVICE の word 9 は今までどおり 0。
    Session s(false);
    CHECK(s.Open() == 0);
    CHECK(s.source.Capture(true) == 0 && !s.source.Staged());
    CHECK(s.source.Service() == 0);
    CHECK(s.device.service_words.size() == 1 && s.device.service_words[0] == 0);
    CHECK(s.source.Close() == 0);
    CHECK(!s.device.TouchedAux() && s.device.AuxRestored() && s.device.BootRestored());
    CHECK(s.NoUsbHandover());
}

void TestNotPowerOn()
{
    // 補助コアの語が電源投入直後の値でなければ、何も書かずに直接の読み出しで続ける。
    Session s(true);
    s.device.PutChip(Cluster, 0x000000ff);
    CHECK(s.Open() == 0);
    CHECK(logged.find("not in its power-on state") != std::string::npos);
    CHECK(!s.device.TouchedAux());
    CHECK(s.source.Capture(true) == 0 && !s.source.Staged());
    CHECK(s.source.Service() == 0 && s.device.service_words.back() == 0);
    CHECK(s.source.Close() == 0 && !s.device.TouchedAux() && s.device.BootRestored());
}

void TestStartFailure()
{
    // コアを放しても署名が現れない。コアを保持して前像へ戻し、このセッションは直接の読み出しで続ける。
    Session s(true);
    s.device.starts = false;
    CHECK(s.Open() == 0);
    CHECK(logged.find("auxiliary core start failed at signature") != std::string::npos);
    CHECK(s.device.AuxRestored());
    const auto from = s.device.chip_writes.size();
    CHECK(s.source.Capture(true) == 0 && !s.source.Staged());
    CHECK(s.device.Index(RunWord, 1, from) < 0);
    CHECK(s.source.Service() == 0 && s.device.service_words.back() == 0);
    CHECK(s.source.Capture(false) == 0);
    CHECK(s.source.Close() == 0 && s.device.AuxRestored() && s.device.BootRestored());
}

void TestGenerationNotAccepted()
{
    // 世代に応答しない。コアを保持し、そのストリームと以後のストリームはリングから直接読む。
    Session s(true);
    s.device.answers = false;
    CHECK(s.Open() == 0 && s.device.Running());
    CHECK(s.source.Capture(true) == 0);
    CHECK(!s.source.Staged() && !s.device.Running());
    CHECK(logged.find("did not accept generation 1") != std::string::npos);
    CHECK(s.source.Service() == 0 && s.device.service_words.back() == 0);
    CHECK(s.source.Capture(false) == 0);
    const auto from = s.device.chip_writes.size();
    CHECK(s.source.Capture(true) == 0 && !s.source.Staged());
    CHECK(s.device.Index(RunWord, 2, from) < 0);
    CHECK(s.source.Close() == 0 && s.device.AuxRestored() && s.device.BootRestored());
}

void TestReleaseNotAnswered()
{
    // 停止の要求に応答しない。コアを保持してから取り込みを止める。
    Session s(true);
    s.device.releases = false;
    CHECK(s.Open() == 0);
    CHECK(s.source.Capture(true) == 0 && s.source.Staged());
    const auto from = s.device.chip_writes.size();
    CHECK(s.source.Capture(false) == 0);
    CHECK(logged.find("did not release the TS ring") != std::string::npos);
    const auto held = s.device.Index(Cluster, 0xffffffff, from), stop = s.device.Index(Run, 0x04000000, from);
    CHECK(held >= 0 && stop > held && !s.device.Running());
    CHECK(s.source.Capture(true) == 0 && !s.source.Staged());
    CHECK(s.source.Close() == 0 && s.device.AuxRestored() && s.device.BootRestored());
}

void TestHoldUnverified()
{
    // 保持しても周回が止まらない。終了は失敗として報告し (USB の電源の入れ直しが必要)、残りの復元は続ける。
    Session s(true);
    s.device.holds = false;
    CHECK(s.Open() == 0);
    CHECK(s.source.Capture(true) == 0 && s.source.Staged());
    CHECK(s.source.Close() != 0);
    CHECK(logged.find("hold unverified") != std::string::npos);
    CHECK(logged.find("USB power cycle required") != std::string::npos);
    CHECK(s.device.BootRestored());
}

bool Load(const char *path, Bytes &bytes)
{
    std::ifstream file(path, std::ios::binary);
    bytes.assign(std::istreambuf_iterator<char>(file), {});
    return !bytes.empty();
}
}

int main(int argc, char **argv)
{
    if (argc != 3 || !Load(argv[1], prefetch_bundle) || !Load(argv[2], direct_bundle) ||
        prefetch_bundle.size() < 20 || std::string(prefetch_bundle.begin(), prefetch_bundle.begin() + 4) != "DTP5") {
        std::printf("usage: dt295_prefetch_test dt295-direct-prefetch.bin dt295-direct-fr.bin\n");
        return 2;
    }
    TestStagedSession();
    TestDefaultUnchanged();
    TestNotPowerOn();
    TestStartFailure();
    TestGenerationNotAccepted();
    TestReleaseNotAnswered();
    TestHoldUnverified();
    if (failures) {
        std::printf("%d failure(s)\n%s", failures, logged.c_str());
        return 1;
    }
    std::printf("PASS dt295 prefetch (start, generation hand-over, stop, restore, fallback)\n");
    return 0;
}
