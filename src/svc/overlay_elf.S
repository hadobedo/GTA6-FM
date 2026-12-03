/* Embed the compiled overlay ELF as _overlay_elf / _overlay_elf_len */
    .section .rodata,"a",@progbits
    .global _overlay_elf
    .global _overlay_elf_len
    .balign 16
_overlay_elf:
    .incbin "shellui_overlay.elf"
_overlay_elf_end:
    .balign 4
_overlay_elf_len:
    .int _overlay_elf_end - _overlay_elf
