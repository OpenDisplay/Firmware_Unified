bool bbep_dma_failed;

static inline void bbepCheckSubmission(esp_err_t err)
{
    // A rejected row has no completion callback. Keep the error across later rows.
    if (err != ESP_OK) {
        bbep_dma_failed = true;
        if (bSlowSPH) gpio_set_level(u8SPH, 1);
        dma_is_done = true;
    }
}
