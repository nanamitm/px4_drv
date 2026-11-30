/* SPDX-License-Identifier: GPL-2.0-only */
/* ユニット0x016のFRコアで動かすTSフィーダー (診断用、未検証)。
   取り込みリングの192バイトのレコードを1つずつ、ユニットの読み出し器2でユニットの
   バッファーへ読み、エンジンで出力ブロックへ送り、リングの読み出し位置を進める。
   出力ブロックの先は、ホストが設定したストリームのチャネル0とDMAモードのEP 0x81で、
   主CPUはTSを写さない。USBのレジスターには触れない。

   ユニットのレジスターの位置、値、メールボックスの配置は、smpn2/pix-dt295 (MIT) の
   docs/device.md と docs/raw-ts.md に記載された同氏の実機確認による。
   このファイルの命令列は、その記載から独自に書いたもの。

   スタックとBSSを使わないため、入口でスタックを設定しない。
   メールボックスの各語は64バイトずつ離す。主CPUの書き込みが前後の語を少し前の値で
   書き戻すためで、2つのコアが書く語を同じ64バイトに置かない (smpn2/pix-dt295 の記載)。 */

        .ifndef RING_SIZE
        .equ RING_SIZE, 0x600000        /* ts_ring.pyのRING_SIZEと一致させる */
        .endif
        .equ RING_WRITE, 0x01902028     /* 取り込みが進める書き込み位置 */
        .equ RING_READ, 0x0190202c      /* フィーダーが進める読み出し位置 */
        .equ RECORD, 192                /* 188バイトのTS + 4バイトの付加部 */

        /* メールボックス (ユニット側の番地。主CPU側はユニットの基点 + この値) */
        .equ FEEDER_GO, 0x000a3f00      /* ホスト: 世代番号で送出、0で停止 */
        .equ FEEDER_SENT, 0x000a3f40    /* フィーダー: 世代ごとの送出レコード数 */
        .equ FEEDER_STOPPED, 0x000a3f80 /* フィーダー: GOが0のとき1 */
        .equ FEEDER_ALIVE, 0x000a3fc0   /* フィーダー: 周回ごとに加算 */

        /* ユニットのレジスター (ユニット側では基点0から見える) */
        .equ RD2_BASE, 0x1018           /* 読み出し器2の基点 (物理アドレス) */
        .equ RD2_START, 0x1048
        .equ RD2_END, 0x1038
        .equ RD2_LEN, 0x1078
        .equ RD2_GO, 0x1068             /* 0x01000000で開始、bit 25-24が動作中 */
        .equ BUF2_WRITE, 0x00010058     /* バッファー領域2の書き込み位置 (読み出し器2) */
        .equ BUF2_READ, 0x00010068      /* バッファー領域2の読み出し位置 (エンジン) */
        .equ ENG_LEN, 0x2004            /* 長さ - 1 */
        .equ ENG_CMD, 0x2000            /* bit 2-0が動作中 */
        .equ ENG_SEND, 0x0d000041       /* バッファー領域2から出力ブロックへ1件 */

        /* 送るものが無いときの空回り。ポーリングがバスを占有しないようにする。 */
        .equ PAUSE, 0x100

        .section .text
        .global dtp_unit_feeder
dtp_unit_feeder:
        /* r6: 送出中の世代、r2: 読み出し位置、r3: 世代内の送出数
           r8-r12: 定数。r13はレコードの格納先。 */
        ldi:32 #FEEDER_GO,r8
        ldi:32 #FEEDER_STOPPED,r9
        ldi:32 #FEEDER_SENT,r10
        ldi:32 #RING_SIZE,r11
        ldi:32 #FEEDER_ALIVE,r12
        ldi:8 #0,r6
        ldi:8 #0,r2
        ldi:8 #0,r3
        .ifdef MARKER_BASE
        /* 診断用 (build_unit_feeder.py --marker)。ホストが送出を始めさせたら、リングのレコードの前に、
           ホストがリングの外 (MARKER_BASE) に置いた目印のレコードを1件だけ送る。ユニットより先の
           FIFO に前のストリームの終わりが残り、次のストリームの先頭に出る (Rev.01 の実機) ため、
           ホストは目印までを捨てる。フィーダーはストリームごとに読み込み直すので、送るのは入口の1回。 */
.Lmarker_wait:
        ld @r12,r0
        addn #1,r0
        st r0,@r12
        ld @r8,r0
        cmp #0,r0
        beq .Lmarker_wait
        ldi:32 #BUF2_WRITE,r4
        ld @r4,r13
        ldi:20 #RD2_BASE,r4
        ldi:32 #MARKER_BASE,r1
        st r1,@r4
        ldi:20 #RD2_START,r4
        ldi:8 #0,r1
        st r1,@r4
        ldi:8 #RECORD,r0
        ldi:20 #RD2_END,r4
        st r0,@r4
        ldi:20 #RD2_LEN,r4
        st r0,@r4
        ldi:20 #RD2_GO,r4
        ldi:32 #0x01000000,r1
        st r1,@r4
        ldi:32 #0x03000000,r7
.Lmarker_reading:
        ld @r4,r1
        and r7,r1
        bne .Lmarker_reading
        ldi:32 #BUF2_READ,r4
        st r13,@r4
        ldi:20 #ENG_LEN,r4
        ldi:8 #(RECORD - 1),r1
        st r1,@r4
        ldi:20 #ENG_CMD,r4
        ldi:32 #ENG_SEND,r1
        st r1,@r4
        ldi:8 #7,r7
.Lmarker_sending:
        ld @r4,r1
        and r7,r1
        bne .Lmarker_sending
        /* 読み出し器2の基点をリングへ戻す (ホストが set_up_unit で書いた値と同じ)。 */
        ldi:20 #RD2_BASE,r4
        ldi:32 #RING_BASE,r1
        st r1,@r4
        .endif
.Lpass:
        ld @r12,r0
        addn #1,r0
        st r0,@r12
        ld @r8,r0
        cmp #0,r0
        bne .Lgo
        /* 停止中: 応答を書き、次の世代はリングの読み出し位置から始める。 */
        ldi:8 #1,r1
        st r1,@r9
        ldi:8 #0,r6
        bra .Lpause
.Lgo:
        cmp r6,r0
        beq .Lfeed
        /* 新しい世代: ホストが設定した読み出し位置から送る。 */
        mov r0,r6
        ldi:32 #RING_READ,r4
        ld @r4,r2
        ldi:8 #0,r3
        st r3,@r10
.Lfeed:
        /* r1 = 書き込み位置 - 読み出し位置 (リング長で折り返す) */
        ldi:32 #RING_WRITE,r4
        ld @r4,r1
        cmp r2,r1
        bnc .Lheld
        addn r11,r1
.Lheld:
        subn r2,r1
        ldi:8 #RECORD,r0
        cmp r0,r1
        bc .Lpause
        /* 読み出し器2: リングのレコード1件をバッファー領域2へ */
        ldi:32 #BUF2_WRITE,r4
        ld @r4,r13
        ldi:20 #RD2_START,r4
        st r2,@r4
        mov r2,r5
        addn r0,r5
        cmp r11,r5
        bc .Lend
        subn r11,r5
.Lend:
        /* r5 = レコードの終わり = 次の読み出し位置 */
        ldi:20 #RD2_END,r4
        st r5,@r4
        ldi:20 #RD2_LEN,r4
        st r0,@r4
        ldi:20 #RD2_GO,r4
        ldi:32 #0x01000000,r1
        st r1,@r4
        ldi:32 #0x03000000,r7
.Lreading:
        ld @r4,r1
        and r7,r1
        bne .Lreading
        /* エンジン: 格納先の先頭から1件を出力ブロックへ */
        ldi:32 #BUF2_READ,r4
        st r13,@r4
        ldi:20 #ENG_LEN,r4
        ldi:8 #(RECORD - 1),r1
        st r1,@r4
        ldi:20 #ENG_CMD,r4
        ldi:32 #ENG_SEND,r1
        st r1,@r4
        ldi:8 #7,r7
.Lsending:
        ld @r4,r1
        and r7,r1
        bne .Lsending
        /* 送り終えたレコードの分だけ取り込みへ領域を返す。 */
        mov r5,r2
        ldi:32 #RING_READ,r4
        st r2,@r4
        addn #1,r3
        st r3,@r10
        bra .Lpass
.Lpause:
        ldi:20 #PAUSE,r1
.Lwait:
        addn2 #-1,r1
        cmp #0,r1
        bne .Lwait
        bra .Lpass
