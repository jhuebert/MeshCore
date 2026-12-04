/* Linker script for nRF52 OTA Stage0 loader (S140 v6, SD end 0x26000). */

MEMORY
{
  FLASH (rx) : ORIGIN = 0x26000, LENGTH = 0x1000
  RAM (rwx) : ORIGIN = 0x20006000, LENGTH = 0x3FA000
}

ENTRY(Reset_Handler)

SECTIONS
{
  .text : {
    KEEP(*(.isr_vector))
    *(.text*)
    *(.rodata*)
  } > FLASH
  .ARM.exidx : { *(.ARM.exidx* .gnu.linkonce.armexidx.*) } > FLASH
  __etext = .;
  .data : AT(__etext) {
    *(.data*)
  } > RAM
  .bss : { *(.bss*) } > RAM
  PROVIDE(__StackTop = ORIGIN(RAM) + LENGTH(RAM));
  PROVIDE(__stack = __StackTop);
}

/* QSPI app entry: one page after Stage0. Dual builds ignore this (they jump
 * to Slot A). */
__app_base_stage0 = 0x27000;
