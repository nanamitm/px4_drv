/* SPDX-License-Identifier: GPL-2.0-only */
OUTPUT_FORMAT("elf32-fr30")
OUTPUT_ARCH(fr30)
ENTRY(dtp_aux_prefetch)
SECTIONS
{
    /* 補助コアの番地。主CPUからは 0x017a1000 に書く。0x000a0000〜0x000a0fff は段、
       0x000a3c00 からはメールボックスのため、コードはその間に収める。 */
    . = 0x000a1000;
    .text : { *(.text*) }
    .rodata : { *(.rodata*) }
    .data : { *(.data*) }
    .bss (NOLOAD) : { *(.bss*) *(COMMON) }
    ASSERT(SIZEOF(.rodata) == 0 && SIZEOF(.data) == 0 && SIZEOF(.bss) == 0,
           "aux prefetch must not require data initialization")
    ASSERT(. <= 0x000a3000, "aux prefetch exceeds its code window")
}
