/* Linker script for UEFI applications */
OUTPUT_FORMAT("elf64-x86-64")
OUTPUT_ARCH(i386:x86-64)

/* efi/reloc.c: applies .rela, then calls efi_main */
ENTRY(ba_efi_start)

SECTIONS
{
    /* Linked at 0: a pointer's value is its RVA until efi/reloc.c adds the load address */
    . = 0;
    ImageBase = .;

    /* Start after PE headers (SectionAlignment = 0x1000) */
    . = 0x1000;

    .text : {
        _text = .;
        *(.text .text.*)
        _text_end = .;
    }

    . = ALIGN(0x1000);

    .data : {
        _data = .;
        *(.data .data.*)
        *(.rodata .rodata.*)
        *(.sdata .sdata.*)
        *(.got .got.*)
        *(.got.plt)
        _data_end = .;
    }

    . = ALIGN(0x1000);

    .bss : {
        _bss = .;
        *(.bss .bss.*)
        *(COMMON)
        _bss_end = .;
    }

    . = ALIGN(0x1000);

    /* The dynamic relocations efi/reloc.c applies at entry (in the PE image: objcopy -j .rela) */
    .rela : {
        *(.rela.dyn)
        *(.rela.*)
    }

    . = ALIGN(0x1000);

    /* Dummy .reloc section — UEFI PE loader requires this */
    .reloc : {
        *(.reloc)
    }

    . = ALIGN(0x1000);

    _end = .;

    /DISCARD/ : {
        *(.comment)
        *(.note*)
        *(.eh_frame*)
        *(.gnu*)
        *(.debug*)
    }
}
