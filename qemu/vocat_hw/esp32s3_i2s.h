#pragma once

#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/dma/esp_gdma.h"
#include "qemu/timer.h"

#define TYPE_ESP32S3_I2S "esp32s3.i2s"
#define ESP32S3_I2S(obj) OBJECT_CHECK(ESP32S3I2SState, (obj), TYPE_ESP32S3_I2S)

typedef struct ESP32S3I2SState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    ESPGdmaState *gdma;
    int port_num; /* 0 = I2S0 (GDMA_I2S0), 1 = I2S1 (GDMA_I2S1) */

    uint32_t regs[0x100 / 4];

    /* Active circular GDMA ring pointers */
    QEMUTimer *tx_timer;
    QEMUTimer *rx_timer;
    bool       tx_running;
    bool       rx_running;
    uint32_t   tx_desc_addr;
    uint32_t   rx_desc_addr;
    uint32_t   sample_rate;
    uint32_t   channels;
} ESP32S3I2SState;
