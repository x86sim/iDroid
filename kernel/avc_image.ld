/* avc_image.cpp at vm::kAvcImage: the entries, code and constants, then one page of data at the end */
SECTIONS {
  . = 0xFFFFE0000;
  .text : { KEEP(*(.entries)) *(.text .text.* .rodata .rodata.* .data.rel.ro .data.rel.ro.*) }
  . = 0xFFFFEC000;
  .data : { *(.data .data.* .bss .bss.* COMMON) }
  ASSERT(SIZEOF(.data) <= 0x4000, "avc_image: more than a page of data")
  /DISCARD/ : { *(.comment .note* .eh_frame* .ARM.*) }
}
