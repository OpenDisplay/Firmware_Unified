// Diagnostic experiment. Keep physical reads independent of XIP, avoid DMA,
// and mask interrupts only during one short ROM transaction at a time.
__attribute__((section(".ram_code"), noinline)) static void
read_slice(OM_SF_Type *sf, uint32_t cs, uint32_t addr, void *data, unsigned len) {
    drv_sfb_rw_params_t cmd = {{{0x03000000u | addr, 0}}, 32, data, len};
    uint32_t saved_mask = __get_PRIMASK();
    __disable_irq();
    drv_sfb_read_nodma(sf, cs, &cmd);
    __set_PRIMASK(saved_mask);
}
void fetch(uint32_t addr, void *buf, unsigned n) {
    uint8_t *dst = buf;
    while (n) {
        unsigned len = n > 32 ? 32 : n;
        read_slice(drv_sfs_cur_obj(), (uint32_t)drv_sfs_located(), addr, dst, len);
        addr += len;
        dst += len;
        n -= len;
    }
}
