/* SPDX-License-Identifier: GPL-2.0-only */
/* Main-CPU PIF1 I2C and selectable TS transport. */
#include <stdint.h>

#ifndef DTP_MMIO
#define DTP_MMIO(address) (*(volatile uint32_t *)(uintptr_t)(address))
#endif

#ifndef DTP_FIFO_WRITE
#define DTP_FIFO_WRITE(value) (DTP_MMIO(FIFO_DATA) = (value))
#endif
#ifndef DTP_I2C_READ
#define DTP_I2C_READ(address) DTP_MMIO(address)
#define DTP_I2C_WRITE(address, value) (DTP_MMIO(address) = (value))
#endif
#ifndef DTP_CARD_READ
#define DTP_CARD_READ(address) DTP_MMIO(address)
#define DTP_CARD_WRITE(address, value) (DTP_MMIO(address) = (value))
#endif

#ifdef DTP_RAW_TS
void dtp_raw_pump(uint32_t *packet);
#endif

#ifndef DTP_RAW_TS
/* torneと同じ6 MiB。192バイトのレコードと512バイトの送出単位の倍数。
   DriverHostのsource_firmware.cppのRingSizeと一致させる。 */
#define RING_SIZE 0x600000u
#define RING_BASE 0x8138ec00u
#define PRODUCER 0x01902028u
#define LIMIT 0x0190202cu
#define FIFO_STATUS 0x00fdbd0cu
#define FIFO_DATA 0x00fdbd84u
#define SELECTOR 0x00fd814cu
#endif
#define I2C_STATUS 0x00fd8fe0u
#define I2C_CONTROL 0x00fd8fe4u
#define I2C_DATA 0x00fd8ff0u
#define CARD_FIFO 0x00fea014u
#define CARD_TX 0x00fea028u
#define CARD_RX 0x00fea02cu
#define CARD_CHUNK 32u
#ifndef DTP_RAW_TS
#define UNALIGNED 0xffffffffu

static unsigned advance(unsigned cursor, unsigned bytes)
{
    cursor += bytes;
    return cursor < RING_SIZE ? cursor : cursor - RING_SIZE;
}

static unsigned available(unsigned from, unsigned to)
{
    return to >= from ? to - from : RING_SIZE - from + to;
}

#ifdef DTP_STAGED
/* 補助コアの先読みの段 (aux-prefetch-design.md)。補助コアがリングを 512 バイトずつ 8 枠へ写し、
   主CPUからは 0x017a0000 から見える。リング長は 4 KiB の倍数のため、リングの位置の塊の番号の
   下位 3 ビットがそのまま枠の番号になる (世代はリングの位置 0 から始まる)。 */
#define STAGE_MAIN 0x017a0000u
#define STAGE_HEAD 0x017a3d00u
#define STAGE_TAIL 0x017a3d40u
#define STAGE_SLOTS 8u
#define RING_BURSTS (RING_SIZE / 512u)
/* 常駐コアは BSS を使えないため、段から読むかは引数で渡す。 */
#define STAGED_PARAM , unsigned staged
#define STAGED_ARG , staged
#define SOURCE_WORD(offset) (staged ? DTP_MMIO(STAGE_MAIN + (((offset) >> 9 & (STAGE_SLOTS - 1)) << 9) +                                                ((offset) & 511u))                                     : DTP_MMIO(RING_BASE + (offset)))
#else
#define SOURCE_WORD(offset) DTP_MMIO(RING_BASE + (offset))
#define STAGED_PARAM
#define STAGED_ARG
#endif

static uint32_t ring_word(unsigned cursor STAGED_PARAM)
{
    unsigned aligned = cursor & ~3u;
    uint32_t first = SOURCE_WORD(aligned);
    unsigned shift = (cursor & 3u) * 8;
    if (!shift)
        return first;
    return (first << shift) | (SOURCE_WORD(advance(aligned, 4)) >> (32 - shift));
}

static unsigned sync_at(unsigned cursor STAGED_PARAM)
{
    return ring_word(cursor STAGED_ARG) >> 24 == 0x47;
}

__attribute__((noinline)) static void pump(uint32_t *packet)
{
    unsigned cursor = packet[6], budget = packet[7], state = packet[8];
    unsigned phase = state & 255, offset = state >> 8;
    unsigned sent = 0, error = 0, producer = 0;
#ifdef DTP_STAGED
    /* 要求の word 9 の bit 0 で段から読む。0 なら今までどおりリングから読む。
       段を使う間は、取り込みの読み出し位置は補助コアが進めるため、ここでは書かない。 */
    unsigned staged = packet[9] & 1;
    unsigned stage_tail = staged ? DTP_MMIO(STAGE_TAIL) : 0, stage_burst = cursor >> 9;
#endif
    /* 1回の要求で最大2048ブロック (1 MiB) を送る。要求と応答の往復の間は送出が止まるため、
       512ブロックではCSのレコードの生成量に届かなかった。待機の上限もブロック数に合わせて広げる。 */
    if (cursor >= RING_SIZE || !budget || budget > 2048 ||
        (state != UNALIGNED && (phase >= 188 || (phase & 3) || offset >= 192)) ||
        (state == UNALIGNED && cursor != 0) ||
        DTP_MMIO(0x01902010u) != 0x02000000u ||
        DTP_MMIO(SELECTOR) != 15) {
        error = 1;
        goto reply;
    }
    for (unsigned polls = 0; polls < 256000 && sent < budget; ++polls) {
        producer = DTP_MMIO(PRODUCER);
        if (producer >= RING_SIZE) {
            error = 2;
            break;
        }
        unsigned pending = available(cursor, producer);
#ifdef DTP_STAGED
        if (staged) {
            /* 送れるのは段に写された分だけ。カーソルは枠 stage_tail の塊の中にある。 */
            unsigned held = DTP_MMIO(STAGE_HEAD) - stage_tail;
            if (held > STAGE_SLOTS) {
                error = 3;
                break;
            }
            held *= 512u;
            pending = held > (cursor & 511u) ? held - (cursor & 511u) : 0;
        }
#endif
        if (state == UNALIGNED) {
            if (pending < 3 * 192)
                continue;
            /* 起動時の壊れたレコードで配置の確定を諦めない。見つけた位置を192で割った
               余りだけ使い、先頭からのTSをホストへ渡して既存フレーマーに同期を回復させる。 */
            unsigned at;
            for (at = 0, offset = 0; at + 3 * 192 <= pending; ++at) {
                if (sync_at(at STAGED_ARG) && sync_at(at + 192 STAGED_ARG) && sync_at(at + 384 STAGED_ARG))
                    break;
                if (++offset == 192)
                    offset = 0;
            }
            if (at + 3 * 192 > pending)
                break;
            cursor = offset;
            phase = 0;
            state = offset << 8;
            pending -= offset;
        }
        /* 512バイトのTSがまたぐ最大3個の4バイト付加部と先読みの語を確保する。
           1ブロック以上送った後にリングが尽きたら戻る。上限まで待つとSERVICEが未送信量に
           関係なく長くなり、同じ制御ロックを使うカード通信とCNの読み出しが毎回待たされるため。 */
        if (pending < 528) {
            if (sent)
                break;
            continue;
        }
        if (!(DTP_MMIO(FIFO_STATUS) & 4))
            continue;
        /* DMAのレコード長は同期バイトの値によらず192バイト。同期異常もそのまま転送し、
           ホストの188バイトフレーマーで回復する。単発の破損で録画全体を停止させない。 */
        for (unsigned word = 0; word < 128; ++word) {
            DTP_FIFO_WRITE(ring_word(cursor STAGED_ARG));
            phase += 4;
            if (phase == 188) {
                cursor = advance(cursor, 8);
                phase = 0;
            } else {
                cursor = advance(cursor, 4);
            }
        }
        DTP_MMIO(SELECTOR) = 8;
        DTP_MMIO(FIFO_STATUS) = 4;
        DTP_MMIO(SELECTOR) = 15;
#ifdef DTP_STAGED
        if (staged) {
            /* カーソルが越えた塊の枠を補助コアへ返す。 */
            unsigned burst = cursor >> 9;
            stage_tail += burst >= stage_burst ? burst - stage_burst : burst + RING_BURSTS - stage_burst;
            stage_burst = burst;
            DTP_MMIO(STAGE_TAIL) = stage_tail;
        } else
#endif
        {
            unsigned tail = offset + phase;
            if (tail >= 192)
                tail -= 192;
            DTP_MMIO(LIMIT) = cursor >= tail ? cursor - tail : RING_SIZE + cursor - tail;
        }
        state = (offset << 8) | phase;
        ++sent;
    }
reply:
    packet[5] = 24;
    packet[6] = cursor;
    packet[7] = sent;
    packet[8] = producer;
    packet[9] = DTP_MMIO(FIFO_STATUS);
    packet[10] = error;
    packet[11] = state;
    for (unsigned i = 12; i < 16; ++i)
        packet[i] = 0;
}

#endif

static unsigned wait_byte(uint32_t *control)
{
    for (unsigned n = 0; n < 64000; ++n) {
        *control = DTP_I2C_READ(I2C_CONTROL);
        if (*control & 0x80)
            return 3;
        if (*control & 1)
            return 0;
    }
    return 2;
}

static unsigned ack(void)
{
    return DTP_I2C_READ(I2C_STATUS) & 0x10 ? 4 : 0;
}

__attribute__((noinline)) static unsigned transfer(unsigned address, const uint8_t *tx, unsigned tx_size,
                         uint8_t *rx, unsigned rx_size)
{
    uint32_t control = 0;
    unsigned polls = 0;
    while (DTP_I2C_READ(I2C_STATUS) & 0x80)
        if (++polls == 64000)
            return 2;

    DTP_I2C_WRITE(I2C_DATA, address * 2 + !tx_size);
    DTP_I2C_WRITE(I2C_CONTROL, 0x52);
    unsigned result = wait_byte(&control);
    if (!result)
        result = ack();
    for (unsigned i = 0; !result && i < tx_size; ++i) {
        DTP_I2C_WRITE(I2C_DATA, tx[i]);
        DTP_I2C_WRITE(I2C_CONTROL, control & ~1u);
        result = wait_byte(&control);
        if (!result)
            result = ack();
    }
    if (!result && tx_size && rx_size) {
        DTP_I2C_WRITE(I2C_DATA, address * 2 + 1);
        DTP_I2C_WRITE(I2C_CONTROL, (control & ~1u) | 0x20);
        result = wait_byte(&control);
        if (!result)
            result = ack();
    }
    for (unsigned i = 0; !result && i < rx_size; ++i) {
        DTP_I2C_WRITE(I2C_CONTROL, (control & ~9u) | (i + 1 < rx_size ? 8u : 0u));
        result = wait_byte(&control);
        if (!result)
            rx[i] = (uint8_t)DTP_I2C_READ(I2C_DATA);
    }
    DTP_I2C_WRITE(I2C_CONTROL, 0x42);
    polls = 0;
    while (DTP_I2C_READ(I2C_STATUS) & 0x80)
        if (++polls == 64000)
            return 2;
    return result;
}

__attribute__((noinline)) static void i2c(uint32_t *packet)
{
    uint8_t *payload = (uint8_t *)&packet[6], read[32];
    unsigned size = packet[4], at = 0, total = 0, error = 0, index = 0;
    if (!size || size > 40) {
        error = 1;
        goto reply;
    }
    /* 不正な操作列は先頭の転送から実行しない。 */
    while (at < size) {
        if (size - at < 3) {
            error = 1;
            goto reply;
        }
        unsigned address = payload[at++], tx = payload[at++], rx = payload[at++];
        if ((address != 0x10 && address != 0x11) || tx > 8 || rx > 8 ||
            (!tx && !rx) || tx > size - at || rx > sizeof(read) - total) {
            error = 1;
            goto reply;
        }
        total += rx;
        at += tx;
    }
    total = 0;
    for (at = 0; at < size; ++index) {
        unsigned address = payload[at++], tx = payload[at++], rx = payload[at++];
        error = transfer(address, payload + at, tx, read + total, rx);
        if (error)
            break;
        at += tx;
        total += rx;
    }
reply:
    if (error)
        total = 0;
    for (unsigned i = 0; i < 40; ++i)
        payload[i] = 0;
    packet[5] = 8 + total;
    packet[6] = error;
    packet[7] = index;
    for (unsigned i = 0; i < total; ++i)
        payload[8 + i] = read[i];
}

/*
 * 操作5: 内蔵カードUARTのFIFOを1回の要求で最大32バイト移す。
 * ホストのBC制御転送は1回約3 msかかり、1バイトごとの転送ではTSの取り出しを圧迫するため。
 * 要求のword 4はbit 8〜15が方向 (1=受信FIFOの読出し、2=送信FIFOへの書込み)、bit 0〜7がバイト数。
 * 読出しは受信FIFOに溜まった数までに限り、空読みでFIFOを進めない。
 * 送信の開始と制御レジスターの設定はホストが行う。応答はword 6が結果、word 7が移したバイト数。
 */
__attribute__((noinline)) static void card(uint32_t *packet)
{
    uint8_t *payload = (uint8_t *)&packet[6], data[CARD_CHUNK];
    unsigned mode = packet[4] >> 8, size = packet[4] & 255, moved = 0, error = 0;
    if (packet[4] >> 16 || !size || size > CARD_CHUNK || (mode != 1 && mode != 2)) {
        error = 1;
        mode = 0;
    } else if (mode == 2) {
        for (unsigned i = 0; i < size; ++i)
            data[i] = payload[i];
        for (; moved < size; ++moved)
            DTP_CARD_WRITE(CARD_TX, data[moved]);
    } else {
        unsigned available = DTP_CARD_READ(CARD_FIFO) >> 16;
        if (size > available)
            size = available;
        for (; moved < size; ++moved)
            data[moved] = (uint8_t)DTP_CARD_READ(CARD_RX);
    }
    for (unsigned i = 0; i < 40; ++i)
        payload[i] = 0;
    packet[5] = 8 + (mode == 1 ? moved : 0);
    packet[6] = error;
    packet[7] = moved;
    if (mode == 1)
        for (unsigned i = 0; i < moved; ++i)
            payload[8 + i] = data[i];
}

void dtp_bulk_pump(uint32_t *packet)
{
    if (packet[2] == 3)
        i2c(packet);
    else if (packet[2] == 5)
        card(packet);
    else {
#ifdef DTP_RAW_TS
        dtp_raw_pump(packet);
        return;
#else
        pump(packet);
#endif
    }
    packet[2] |= 0x80000000u;
    packet[3] = 0;
    packet[4] = 1;
}
