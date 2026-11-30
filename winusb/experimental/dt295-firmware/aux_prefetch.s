/* SPDX-License-Identifier: GPL-2.0-only */
/* 補助コア (ユニット0x017 の FR コア) で動かす、取り込みのリングの先読み (診断用、未検証)。
   設計は aux-prefetch-design.md。リングに 512 バイト以上溜まっていて段に空きがあれば、
   リングの 512 バイトを補助コアの RAM の次の枠へ写し、取り込みの読み出し位置を進める。
   主CPUのポンプは、SDRAM の代わりに段から読んで EP の FIFO へ書き、送り終えた枠を TAIL で返す。

   補助コアは SDRAM、自分の RAM、取り込みの読み出し位置だけを読み書きする。0x00F1010C、
   I2C、カードの UART、USB のブロックには触れない。0x00F1010C の bit 3 で USB のブロックを
   補助コアへ渡すと、その間は主CPUの EP0 が止まる (smpn2/pix-dt295 の記載)。

   段の大きさ、空回り、メールボックスの 64 バイトおきの配置は、smpn2/pix-dt295 (MIT) の
   aux_prefetch の記載と同じ考え方による。命令列はこのリポジトリで独自に書いたもの。
   スタックと BSS を使わない。 */

        .ifndef RING_SIZE
        .equ RING_SIZE, 0x600000        /* ts_ring.py と DriverHost の RingSize と一致させる */
        .endif
        .ifndef RING_CPU
        .equ RING_CPU, 0x8138ec00       /* リングの CPU から見た番地 (物理 0x0138ec00) */
        .endif
        .equ RING_WRITE, 0x01902028     /* 取り込みが進める書き込み位置 */
        .equ RING_READ, 0x0190202c      /* この先読みが進める読み出し位置 */
        .equ BURST, 512                 /* EP の FIFO の 1 回の送出と同じ大きさ */

        /* 段: 512 バイト × 8 枠。主CPUからは 0x017a0000 から見える。 */
        .equ STAGE, 0x000a0000
        .equ STAGE_END, 0x000a1000
        .equ SLOTS, 8

        /* メールボックス。主CPUの書き込みが前後の語を少し前の値で書き戻すため、各語を 64 バイト離す。 */
        .equ PF_SIG, 0x000a3c00         /* この先読み: 入口で署名を書く */
        .equ PF_ALIVE, 0x000a3c40       /* この先読み: 周回ごとに加算 */
        .equ PF_RUN, 0x000a3c80         /* ホスト: 世代の番号、0 でリングに触れない */
        .equ PF_ACK, 0x000a3cc0         /* この先読み: 受け付けた世代 */
        .equ PF_HEAD, 0x000a3d00        /* この先読み: 写し終えた枠の数 (世代ごとに 0 から) */
        .equ PF_TAIL, 0x000a3d40        /* 主CPUのポンプ: 送り終えた枠の数 */
        .equ SIGNATURE, 0x50415031      /* "PAP1" */

        /* 写すものがないときの空回り。共有のバスで主CPUの読み出しを待たせないため。 */
        .equ PAUSE, 0x200

        .section .text
        .global dtp_aux_prefetch
dtp_aux_prefetch:
        /* r6: 受け付けた世代、r2: 写し終えた枠の数、r3: リングの読み出し位置、r13: 次の枠 */
        ldi:32 #PF_SIG,r4
        ldi:32 #SIGNATURE,r0
        st r0,@r4
        ldi:8 #0,r6
        ldi:8 #0,r2
        ldi:8 #0,r3
        ldi:32 #STAGE,r13
.Lpass:
        ldi:32 #PF_ALIVE,r4
        ld @r4,r0
        addn #1,r0
        st r0,@r4
        ldi:32 #PF_RUN,r4
        ld @r4,r0
        cmp r6,r0
        beq .Lsame
        /* 要求が変わった。0 なら止め、それ以外は新しい世代を段を空にして始める。 */
        mov r0,r6
        cmp #0,r0
        beq .Lanswer
        ldi:8 #0,r2
        ldi:32 #PF_HEAD,r4
        st r2,@r4
        ldi:32 #STAGE,r13
        ldi:32 #RING_READ,r4
        ld @r4,r3
.Lanswer:
        ldi:32 #PF_ACK,r4
        st r6,@r4
        bra .Lpass
.Lsame:
        cmp #0,r6
        beq .Lpause
        /* 段に空きがあるか: HEAD - TAIL < SLOTS */
        ldi:32 #PF_TAIL,r4
        ld @r4,r1
        mov r2,r0
        subn r1,r0
        ldi:8 #SLOTS,r4
        cmp r4,r0
        bnc .Lpause
        /* リングに 1 塊あるか: (W - R) mod RING_SIZE >= BURST */
        ldi:32 #RING_WRITE,r4
        ld @r4,r1
        cmp r3,r1
        bnc .Lheld
        ldi:32 #RING_SIZE,r4
        addn r4,r1
.Lheld:
        subn r3,r1
        ldi:20 #BURST,r4
        cmp r4,r1
        bc .Lpause
        /* リングの r3 から 512 バイトを r13 の枠へ写す。リング長は 512 の倍数で、塊は終わりをまたがない。 */
        ldi:32 #RING_CPU,r1
        addn r3,r1
        mov r13,r5
        ldi:8 #128,r7                   /* BURST の語数 (512 / 4) */
.Lcopy:
        ld @r1,r0
        st r0,@r5
        addn #4,r1
        addn #4,r5
        addn2 #-1,r7
        cmp #0,r7
        bne .Lcopy
        /* 読み出し位置を進めて取り込みへ返す。 */
        ldi:20 #BURST,r4
        addn r4,r3
        ldi:32 #RING_SIZE,r4
        cmp r4,r3
        bne .Lnowrap
        ldi:8 #0,r3
.Lnowrap:
        ldi:32 #RING_READ,r4
        st r3,@r4
        /* 次の枠へ進め、写し終えた数を公開する (枠の中身を書いた後に)。 */
        ldi:20 #BURST,r4
        addn r4,r13
        ldi:32 #STAGE_END,r4
        cmp r4,r13
        bne .Lslot
        ldi:32 #STAGE,r13
.Lslot:
        addn #1,r2
        ldi:32 #PF_HEAD,r4
        st r2,@r4
        bra .Lpass
.Lpause:
        ldi:20 #PAUSE,r1
.Lwait:
        addn2 #-1,r1
        cmp #0,r1
        bne .Lwait
        bra .Lpass
