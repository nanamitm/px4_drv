/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "mb86H/stream_input.h"
#if defined(_MSC_VER) && !defined(__clang__)
#define __attribute__(x)
#endif

static uint32_t *mmio(uint32_t address);
static void fifo_write(uint32_t word);
static uint32_t i2c_read(uint32_t address);
static void i2c_write(uint32_t address, uint32_t value);
static uint32_t card_read(uint32_t address);
static void card_write(uint32_t address, uint32_t value);
#define DTP_CARD_READ(address) card_read(address)
#define DTP_CARD_WRITE(address, value) card_write(address, value)
#define DTP_MMIO(address) (*mmio(address))
#define DTP_FIFO_WRITE(word) fifo_write(word)
#define DTP_I2C_READ(address) i2c_read(address)
#define DTP_I2C_WRITE(address, value) i2c_write(address, value)
/* 段から読む形も同じ試験で確かめる。要求の word 9 が 0 の間は、既定のビルドと同じリングの読み出し。 */
#ifndef DTP_PUMP_TEST_DEFAULT
#define DTP_STAGED
#endif
#include "../direct_pump.c"

static uint32_t ring[RING_SIZE / 4];
#ifdef DTP_STAGED
static uint32_t stage[STAGE_SLOTS * 512 / 4], stage_head, stage_tail_word;
static unsigned limit_writes;
#endif
static uint32_t producer, limit, select_reg, fifo_status, run = 0x02000000;
static uint8_t output[512 * 512];
static unsigned written;
static unsigned i2c_writes, i2c_stops, i2c_reads;
static uint32_t control, nack;

static uint32_t *mmio(uint32_t address)
{
    if (address >= RING_BASE && address < RING_BASE + RING_SIZE)
        return &ring[(address - RING_BASE) / 4];
#ifdef DTP_STAGED
    if (address >= STAGE_MAIN && address < STAGE_MAIN + sizeof(stage))
        return &stage[(address - STAGE_MAIN) / 4];
    if (address == STAGE_HEAD)
        return &stage_head;
    if (address == STAGE_TAIL)
        return &stage_tail_word;
    if (address == LIMIT)
        ++limit_writes;
#endif
    switch (address) {
    case PRODUCER: return &producer;
    case LIMIT: return &limit;
    case SELECTOR: return &select_reg;
    case FIFO_STATUS: return &fifo_status;
    case 0x01902010: return &run;
    default: assert(0); return NULL;
    }
}

static void fifo_write(uint32_t word)
{
    assert(written + 4 <= sizeof(output));
    for (unsigned i = 0; i < 4; ++i)
        output[written++] = (uint8_t)(word >> (24 - i * 8));
}

static uint32_t i2c_read(uint32_t address)
{
    switch (address) {
    case I2C_CONTROL: return control | 1;
    case I2C_STATUS: return nack;
    case I2C_DATA: return 0xa0 + i2c_reads++;
    default: assert(0); return 0;
    }
}

static void i2c_write(uint32_t address, uint32_t value)
{
    ++i2c_writes;
    if (address == I2C_CONTROL) {
        control = value;
        i2c_stops += value == 0x42;
    } else {
        assert(address == I2C_DATA);
    }
}

static uint8_t payload_byte(unsigned position)
{
    return position % 188 ? (uint8_t)(0x80 + position % 63) : 0x47;
}

static void populate(unsigned offset)
{
    memset(ring, 0, sizeof(ring));
    for (unsigned record = 0; record < RING_SIZE / 192; ++record) {
        for (unsigned b = 0; b < 192; ++b) {
            unsigned addr = (offset + record * 192 + b) % RING_SIZE;
            uint8_t value = b < 188 ? payload_byte(record * 188 + b) : 0xfe;
            ring[addr / 4] |= (uint32_t)value << (24 - (addr % 4) * 8);
        }
    }
}

static void compact_all_offsets(void)
{
    const unsigned payload_size = RING_SIZE / 192 * 188;
    for (unsigned offset = 0; offset < 192; ++offset) {
        populate(offset);
        uint32_t cursor = 0, state = UNALIGNED;
        unsigned delivered = 0;
        for (unsigned n = 0; n < 4; ++n) {
            uint32_t packet[16] = {0};
            packet[2] = 4;
            packet[6] = cursor;
            packet[7] = 100;
            packet[8] = state;
            producer = (cursor + 0x10000) % RING_SIZE;
            fifo_status = 4;
            select_reg = 15;
            written = 0;
            dtp_bulk_pump(packet);
            assert(packet[2] == 0x80000004 && packet[5] == 24 && !packet[10]);
            assert(packet[7] == 100 && written == 100 * 512 && select_reg == 15);
            for (unsigned b = 0; b < written; ++b)
                assert(output[b] == payload_byte((delivered + b) % payload_size));
            delivered += written;
            cursor = packet[6];
            state = packet[11];
            assert((state >> 8) == offset && (state & 255) == delivered % 188);
            assert(cursor == (offset + delivered + 4 * (delivered / 188)) % RING_SIZE);
            assert(limit == cursor / 192 * 192);
        }
    }
}

/* 1ブロック以上送った後にリングが尽きたら、上限を待たずに戻る。 */
static void returns_when_drained(void)
{
    populate(0);
    uint32_t packet[16] = {0};
    packet[2] = 4;
    packet[7] = 100;
    packet[8] = 0;
    producer = 3 * 512 + 3 * 192;
    fifo_status = 4;
    select_reg = 15;
    written = 0;
    dtp_bulk_pump(packet);
    assert(packet[2] == 0x80000004 && !packet[10]);
    assert(packet[7] > 0 && packet[7] < 100 && written == packet[7] * 512);
    assert(available(packet[6], producer) < 528);

    /* 送るものがないうちは待機の上限まで待ち、誤りにはしない。 */
    packet[2] = 4;
    packet[6] = 0;
    packet[7] = 100;
    packet[8] = 0;
    producer = 0;
    written = 0;
    dtp_bulk_pump(packet);
    assert(packet[2] == 0x80000004 && !packet[10] && !packet[7] && !written);
}

static unsigned packets;
static int received(void *ctx, const uint8_t *packet)
{
    (void)ctx;
    assert(packet[0] == 0x47);
    for (unsigned b = 1; b < 188; ++b)
        assert(packet[b] >= 0x80 && packet[b] < 0xbf);
    ++packets;
    return 0;
}

/* 実ファームウェアからホストのフレーマーまで通し、同期異常後の正常なTSを確認する。 */
static void sync_failure_recovers(void)
{
    populate(0);
    struct mb86H_stream_input input;
    assert(!mb86H_stream_input_init(&input, MB86H_STREAM_FORMAT_RAW_TS, 0, 188));
    packets = 0;
    uint32_t packet[16] = {0};
    packet[2] = 4;
    packet[7] = 1;
    producer = 64 * 192;
    fifo_status = 4;
    select_reg = 15;
    written = 0;
    dtp_bulk_pump(packet);
    assert(!packet[10] && packet[7] == 1);
    assert(!mb86H_stream_input_push(&input, 0, output, written, received, NULL));
    unsigned before = packets;
    ring[3 * 192 / 4] &= 0x00ffffff;
    packet[2] = 4;
    packet[7] = 4;
    packet[8] = packet[11];
    written = 0;
    dtp_bulk_pump(packet);
    assert(!packet[10] && packet[7] == 4 && written == 4 * 512);
    for (unsigned at = 0; at < written;) {
        unsigned size = written - at < 137 ? written - at : 137;
        assert(!mb86H_stream_input_push(&input, 0, output + at, size, received, NULL));
        at += size;
    }
    assert(packets > before && input.framer.desyncs == 1);

    /* 起動直後に壊れたレコードが続いても、後続の3個の同期で配置を確定する。 */
    populate(7);
    for (unsigned r = 0; r < 4; ++r)
        ring[(7 + r * 192) / 4] &= 0xffffff00;
    memset(packet, 0, sizeof(packet));
    packet[2] = 4; packet[7] = 1; packet[8] = UNALIGNED;
    written = 0;
    dtp_bulk_pump(packet);
    assert(!packet[10] && packet[7] == 1 && packet[11] >> 8 == 7);

    /* 同期がない間は送出せず、正常な入力が来た次の要求で開始できる。 */
    memset(ring, 0, sizeof(ring));
    memset(packet, 0, sizeof(packet));
    packet[2] = 4; packet[7] = 1; packet[8] = UNALIGNED;
    written = 0;
    dtp_bulk_pump(packet);
    assert(!packet[10] && !packet[7] && !written && packet[11] == UNALIGNED);
    populate(7);
    packet[2] = 4; packet[7] = 1; packet[8] = packet[11];
    dtp_bulk_pump(packet);
    assert(!packet[10] && packet[7] == 1);
}

static void i2c_batch(void)
{
    uint32_t packet[16] = {0};
    const uint8_t batch[] = {0x10, 2, 0, 0x0e, 0x77, 0x11, 1, 2, 0xbc};
    packet[2] = 3;
    packet[4] = sizeof(batch);
    memcpy(&packet[6], batch, sizeof(batch));
    dtp_bulk_pump(packet);
    const uint8_t *response = (const uint8_t *)&packet[8];
    assert(packet[2] == 0x80000003 && packet[5] == 10 && !packet[6] && packet[7] == 2);
    assert(response[0] == 0xa0 && response[1] == 0xa1 && i2c_stops == 2);

    packet[2] = 3;
    packet[4] = sizeof(batch);
    memcpy(&packet[6], batch, sizeof(batch));
    ((uint8_t *)&packet[6])[5] = 0x12;
    unsigned before = i2c_writes;
    dtp_bulk_pump(packet);
    assert(packet[6] == 1 && !packet[7] && i2c_writes == before);

    packet[2] = 3;
    packet[4] = sizeof(batch);
    memcpy(&packet[6], batch, sizeof(batch));
    nack = 0x10;
    dtp_bulk_pump(packet);
    assert(packet[6] == 4 && !packet[7] && i2c_stops == 3);
}

/* 受信FIFOは読み出すたびに1バイト進む。送信FIFOは書いた順に記録する。 */
static uint8_t card_rx[64], card_tx[64];
static unsigned card_rx_count, card_rx_reads, card_tx_count, card_accesses;

static uint32_t card_read(uint32_t address)
{
    ++card_accesses;
    if (address == CARD_FIFO)
        return (uint32_t)(card_rx_count - card_rx_reads) << 16 | 0x20;
    assert(address == CARD_RX && card_rx_reads < card_rx_count);
    const uint8_t value = card_rx[card_rx_reads++];
    return 0xffffff00u | value;
}

static void card_write(uint32_t address, uint32_t value)
{
    ++card_accesses;
    assert(address == CARD_TX && value <= 0xff && card_tx_count < sizeof(card_tx));
    card_tx[card_tx_count++] = (uint8_t)value;
}

static void card_request(uint32_t *packet, unsigned mode, unsigned size, const uint8_t *data)
{
    memset(packet, 0x5a, 64);
    packet[2] = 5;
    packet[4] = mode << 8 | size;
    memset(&packet[6], 0, 40);
    if (data)
        memcpy(&packet[6], data, size);
}

static void card_fifo(void)
{
    uint32_t packet[16];
    const uint8_t *payload = (const uint8_t *)&packet[6];
    for (unsigned i = 0; i < 40; ++i)
        card_rx[i] = (uint8_t)(0x30 + i);

    /* 溜まった数までに限り、要求を超えて読まない。 */
    card_rx_count = 5;
    card_request(packet, 1, 3, NULL);
    dtp_bulk_pump(packet);
    assert(packet[2] == 0x80000005 && !packet[3] && packet[4] == 1);
    assert(packet[5] == 11 && !packet[6] && packet[7] == 3 && card_rx_reads == 3);
    assert(payload[8] == 0x30 && payload[9] == 0x31 && payload[10] == 0x32 && !payload[11]);

    card_request(packet, 1, 32, NULL);
    dtp_bulk_pump(packet);
    assert(packet[5] == 10 && packet[7] == 2 && card_rx_reads == 5);
    assert(payload[8] == 0x33 && payload[9] == 0x34 && !payload[10]);

    /* 空のFIFOは読まず、受信位置を進めない。 */
    card_request(packet, 1, 32, NULL);
    unsigned before = card_accesses;
    dtp_bulk_pump(packet);
    assert(packet[5] == 8 && !packet[6] && !packet[7] && card_accesses == before + 1 && card_rx_reads == 5);

    /* 32バイトの上限まで1回で移す。 */
    card_rx_count = 5 + 40;
    card_request(packet, 1, 32, NULL);
    dtp_bulk_pump(packet);
    assert(packet[5] == 40 && packet[7] == 32 && card_rx_reads == 37 && payload[8 + 31] == 0x30 + 36);

    /* 送信FIFOへ要求の順に書き、応答に要求データを残さない。 */
    const uint8_t block[] = {0x00, 0x40, 0x05, 0x90, 0x30, 0x00, 0x00, 0x00, 0xe5};
    card_request(packet, 2, sizeof(block), block);
    dtp_bulk_pump(packet);
    assert(packet[2] == 0x80000005 && packet[5] == 8 && !packet[6] && packet[7] == sizeof(block));
    assert(card_tx_count == sizeof(block) && !memcmp(card_tx, block, sizeof(block)));
    /* 先頭8バイトは結果と移した数。以降に要求データを残さない。 */
    for (unsigned i = 8; i < 40; ++i)
        assert(!payload[i]);

    /* 不正な要求ではMMIOへ触れない。 */
    const uint32_t invalid[] = {1u << 8, 33u | 1u << 8, 3u << 8 | 4u, 0x10000u | 1u << 8 | 4u, 4u};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        card_request(packet, 0, 0, NULL);
        packet[4] = invalid[i];
        before = card_accesses;
        dtp_bulk_pump(packet);
        assert(packet[2] == 0x80000005 && packet[5] == 8 && packet[6] == 1 && !packet[7]);
        assert(card_accesses == before);
    }
}

#ifdef DTP_STAGED
/* 補助コアの先読みの模型: リングの塊 first から count 個を、塊の番号の下位 3 ビットの枠へ写す。 */
static void stage_fill(unsigned first, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        unsigned burst = (first + i) % RING_BURSTS;
        memcpy(&stage[(burst & (STAGE_SLOTS - 1)) * 128], &ring[burst * 128], 512);
    }
}

static void staged_request(uint32_t *packet, uint32_t cursor, uint32_t budget, uint32_t state)
{
    memset(packet, 0, 64);
    packet[2] = 4;
    packet[6] = cursor;
    packet[7] = budget;
    packet[8] = state;
    packet[9] = 1;
    fifo_status = 4;
    select_reg = 15;
    written = 0;
}

/* 段から読んでも、リングから読む場合と同じTSを出し、読み出し位置には触れない。 */
static void staged_matches_ring(void)
{
    const unsigned payload_size = RING_SIZE / 192 * 188;
    const unsigned offsets[] = {0, 1, 7, 61, 130, 191};
    for (unsigned k = 0; k < sizeof(offsets) / sizeof(*offsets); ++k) {
        populate(offsets[k]);
        memset(stage, 0, sizeof(stage));
        stage_head = stage_tail_word = 0;
        limit_writes = 0;
        uint32_t cursor = 0, state = UNALIGNED;
        unsigned delivered = 0;
        for (unsigned n = 0; n < 40; ++n) {
            /* 補助コアは空いた枠を埋め、段を 8 枠まで先に写す。 */
            stage_fill(stage_head, stage_tail_word + STAGE_SLOTS - stage_head);
            stage_head = stage_tail_word + STAGE_SLOTS;
            producer = (stage_head * 512 + 0x10000) % RING_SIZE;
            uint32_t packet[16];
            staged_request(packet, cursor, 4, state);
            dtp_bulk_pump(packet);
            assert(packet[2] == 0x80000004 && packet[5] == 24 && !packet[10]);
            assert(packet[7] > 0 && written == packet[7] * 512 && select_reg == 15);
            for (unsigned b = 0; b < written; ++b)
                assert(output[b] == payload_byte((delivered + b) % payload_size));
            delivered += written;
            cursor = packet[6];
            state = packet[11];
            /* 返した枠の数は、カーソルのある塊の番号と一致する (リングの位置 0 から始めた世代)。 */
            assert(stage_tail_word == cursor >> 9);
            assert(stage_head - stage_tail_word <= STAGE_SLOTS);
        }
        assert(delivered >= 40 * 512);
        assert(limit_writes == 0);
    }
}

/* 段が空なら送らず誤りにもしない。段の枠の数が 8 を超えるのは異常として断る。 */
static void staged_waits_and_rejects(void)
{
    populate(0);
    memset(stage, 0, sizeof(stage));
    stage_head = stage_tail_word = 0;
    producer = 0x10000;
    uint32_t packet[16];
    staged_request(packet, 0, 4, 0);
    dtp_bulk_pump(packet);
    assert(packet[2] == 0x80000004 && !packet[10] && !packet[7] && !written);

    /* 1 塊だけでは 512 バイトの送出と先読みの語に足りない。 */
    stage_fill(0, 1);
    stage_head = 1;
    staged_request(packet, 0, 4, 0);
    dtp_bulk_pump(packet);
    assert(!packet[10] && !packet[7] && !written);

    stage_head = STAGE_SLOTS + 1;
    staged_request(packet, 0, 4, 0);
    dtp_bulk_pump(packet);
    assert(packet[10] == 3 && !packet[7] && !written);
}

/* リングの終わりを越えても、枠の対応と返す枠の数は途切れない。 */
static void staged_wraps_at_the_ring_end(void)
{
    const unsigned payload_size = RING_SIZE / 192 * 188;
    populate(0);
    const unsigned record = RING_SIZE / 192 - 6;
    const uint32_t cursor = record * 192;
    const unsigned first = cursor >> 9;
    memset(stage, 0, sizeof(stage));
    stage_tail_word = 5000;
    stage_fill(first, STAGE_SLOTS);
    stage_head = stage_tail_word + STAGE_SLOTS;
    producer = 0x10000;
    limit_writes = 0;
    uint32_t packet[16];
    staged_request(packet, cursor, 4, 0);
    dtp_bulk_pump(packet);
    assert(!packet[10] && packet[7] == 4 && written == 4 * 512);
    for (unsigned b = 0; b < written; ++b)
        assert(output[b] == payload_byte((record * 188 + b) % payload_size));
    const unsigned last = packet[6] >> 9;
    const unsigned crossed = last >= first ? last - first : last + RING_BURSTS - first;
    assert(packet[6] < cursor && stage_tail_word == 5000 + crossed && limit_writes == 0);
}
#endif

int main(void)
{
    compact_all_offsets();
    returns_when_drained();
    sync_failure_recovers();
    i2c_batch();
    card_fifo();
#ifdef DTP_STAGED
    staged_matches_ring();
    staged_waits_and_rejects();
    staged_wraps_at_the_ring_end();
    puts("PASS direct PIF1 TS compaction, staged reads, I2C batch and card FIFO transfer");
#else
    puts("PASS direct PIF1 TS compaction, I2C batch and card FIFO transfer");
#endif
}
