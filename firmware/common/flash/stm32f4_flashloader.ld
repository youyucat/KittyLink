/* Linker script for the KittyFlash STM32F4 SRAM flashloader.
 * The whole image is copied to 0x20000060 and the debugger starts at exactly
 * 0x20000060, so .entry (kitty_flashloader_entry) must be the first bytes of the
 * binary; helper functions and literal pools follow it. */
ENTRY(kitty_flashloader_entry)

SECTIONS
{
  . = 0x20000060;
  .text : {
    KEEP(*(.entry))
    *(.text .text.*)
    *(.rodata .rodata.*)
  }
  /DISCARD/ : {
    *(.comment)
    *(.ARM.attributes)
    *(.note*)
    *(.eh_frame*)
  }
}
