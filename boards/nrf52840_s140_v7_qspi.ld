/* Linker script for nRF52840 QSPI OTA repeater app (S140 v7).
 * Single internal slot one page after Stage0 at the SoftDevice end, to the
 * status page at 0xEC000. Stage0 owns the first page (0x27000) and jumps here.
 * The staged image lives in external QSPI flash, copied inward by Stage0. */

SEARCH_DIR(.)
GROUP(-lgcc -lc -lnosys)

MEMORY
{
  FLASH (rx)     : ORIGIN = 0x28000, LENGTH = 0xC4000

  RAM (rwx) :  ORIGIN = 0x20006000, LENGTH = 0x20040000 - 0x20006000
}

SECTIONS
{
  . = ALIGN(4);
  .svc_data :
  {
    PROVIDE(__start_svc_data = .);
    KEEP(*(.svc_data))
    PROVIDE(__stop_svc_data = .);
  } > RAM

  .fs_data :
  {
    PROVIDE(__start_fs_data = .);
    KEEP(*(.fs_data))
    PROVIDE(__stop_fs_data = .);
  } > RAM
} INSERT AFTER .data;

INCLUDE "nrf52_common.ld"

__app_base = 0x28000;
__flash_arduino_start = 0x28000;
__flash_arduino_end = 0xEC000;
