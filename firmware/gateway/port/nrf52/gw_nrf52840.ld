/*
 * nRF52840 (1 MB flash, 256 KB RAM) with SoftDevice S140 v7.2.0
 * (nRF52840 DK, PCA10056: make BOARD=pca10056).
 * FLASH: S140 uses 0x00000-0x26FFF; the app starts at 0x27000. FDS takes
 * the last 4 pages below 0x100000 at run time.
 * RAM: the SoftDevice's share grows with the link count and MTU. At boot the
 * firmware prints "needs app RAM from 0x2000xxxx"; set ORIGIN to that value
 * (LENGTH = 0x20040000 - ORIGIN). If the RAM is too small the boot stops
 * with "SoftDevice needs app RAM to start at ...". See
 * docs/gateway/nrf52840-dk.md ("RAM 与 Flash").
 */
SEARCH_DIR(.)
GROUP(-lgcc -lc -lnosys)

MEMORY
{
  /* 64 KB for the SoftDevice is far more than 20 central links need (the
   * boot log prints the real figure); the app keeps 192 KB. */
  FLASH (rx) : ORIGIN = 0x27000, LENGTH = 0xd9000
  RAM (rwx) :  ORIGIN = 0x20010000, LENGTH = 0x30000
}

SECTIONS
{
  . = ALIGN(4);
  .mem_section_dummy_ram :
  {
  }
  .fs_data :
  {
    PROVIDE(__start_fs_data = .);
    KEEP(*(.fs_data))
    PROVIDE(__stop_fs_data = .);
  } > RAM
} INSERT AFTER .data;

SECTIONS
{
  .mem_section_dummy_rom :
  {
  }
  .sdh_soc_observers :
  {
    PROVIDE(__start_sdh_soc_observers = .);
    KEEP(*(SORT(.sdh_soc_observers*)))
    PROVIDE(__stop_sdh_soc_observers = .);
  } > FLASH
  .sdh_ble_observers :
  {
    PROVIDE(__start_sdh_ble_observers = .);
    KEEP(*(SORT(.sdh_ble_observers*)))
    PROVIDE(__stop_sdh_ble_observers = .);
  } > FLASH
  .sdh_req_observers :
  {
    PROVIDE(__start_sdh_req_observers = .);
    KEEP(*(SORT(.sdh_req_observers*)))
    PROVIDE(__stop_sdh_req_observers = .);
  } > FLASH
  .sdh_state_observers :
  {
    PROVIDE(__start_sdh_state_observers = .);
    KEEP(*(SORT(.sdh_state_observers*)))
    PROVIDE(__stop_sdh_state_observers = .);
  } > FLASH
  .sdh_stack_observers :
  {
    PROVIDE(__start_sdh_stack_observers = .);
    KEEP(*(SORT(.sdh_stack_observers*)))
    PROVIDE(__stop_sdh_stack_observers = .);
  } > FLASH
} INSERT AFTER .text

INCLUDE "nrf_common.ld"
