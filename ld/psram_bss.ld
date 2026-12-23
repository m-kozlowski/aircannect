/* The SDK's dummy section ends on the first PSRAM page after flash data.
   Match packet and name buffers only. FreeRTOS task state stays internal. */
SECTIONS
{
  .ac_psram.bss ADDR(.ext_ram.dummy) + SIZEOF(.ext_ram.dummy) (NOLOAD) :
  {
    _ac_psram_bss_start = ABSOLUTE(.);
    *libespressif__mdns.a:mdns.c.obj(.bss.packet$* .bss.n$* .bss.buf$*)
    . = ALIGN(64);
    _ac_psram_bss_end = ABSOLUTE(.);
  }
  ASSERT(SIZEOF(.ac_psram.bss) > 0, "missing mDNS buffers in PSRAM")
}
INSERT AFTER .ext_ram.dummy;
