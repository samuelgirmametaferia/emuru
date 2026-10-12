ENTRY(_start)

PHDRS
{
  text   PT_LOAD FLAGS(5);
  rodata PT_LOAD FLAGS(4);
  data   PT_LOAD FLAGS(6);
}

SECTIONS
{
  . = 0x0000400001000000;
  .text : ALIGN(4096) { *(.text .text.* .ltext .ltext.*) } :text

  . = ALIGN(4096);
  .rodata : { *(.rodata .rodata.* .lrodata .lrodata.*) } :rodata

  . = ALIGN(4096);
  .data : { *(.data .data.* .ldata .ldata.*) } :data
  .bss : { *(.bss .bss.* .lbss .lbss.* COMMON) } :data

  /DISCARD/ : { *(.comment .note* .eh_frame*) }
}
