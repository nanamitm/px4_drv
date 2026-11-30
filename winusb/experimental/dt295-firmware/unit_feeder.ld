/* SPDX-License-Identifier: GPL-2.0-only */
OUTPUT_FORMAT("elf32-fr30")
OUTPUT_ARCH(fr30)
ENTRY(dtp_unit_feeder)
SECTIONS
{
    /* ユニット側の番地。主CPU側からはユニット0x016の基点 + この値 (0x016a2d00) に書く。
       0x000a3f00からはメールボックスのため、コードはその手前で終わる。 */
    . = 0x000a2d00;
    .text : { *(.text*) }
    .rodata : { *(.rodata*) }
    .data : { *(.data*) }
    .bss (NOLOAD) : { *(.bss*) *(COMMON) }
    ASSERT(SIZEOF(.rodata) == 0 && SIZEOF(.data) == 0 && SIZEOF(.bss) == 0,
           "unit feeder must not require data initialization")
    ASSERT(. <= 0x000a3f00, "unit feeder overlaps its mailbox")
}
