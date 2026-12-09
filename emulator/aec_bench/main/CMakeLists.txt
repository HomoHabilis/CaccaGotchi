idf_component_register(SRCS "aec_bench.c" "qemu_fp_emu.c" "selftest.c"
                       PRIV_REQUIRES espressif__esp-sr esp_partition esp_timer spi_flash xtensa espressif__dl_fft)
