#pragma once

#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/dma/esp_gdma.h"

#define TYPE_ESP32S3_GPSPI "esp32s3.gpspi"
#define ESP32S3_GPSPI(obj) OBJECT_CHECK(ESP32S3GpSpiState, (obj), TYPE_ESP32S3_GPSPI)

typedef struct ESP32S3GpSpiState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    ESPGdmaState *gdma;

    /* Raw SPI2 register bank (0x00 .. 0x100) */
    uint32_t regs[0x100 / 4];

    /* Virtual ST77916 QSPI Display Controller state */
    uint8_t  st_cmd;
    int      st_expect_param;
    bool     st_in_ramwr;
    uint16_t col_start;
    uint16_t col_end;
    uint16_t row_start;
    uint16_t row_end;
    uint16_t cur_x;
    uint16_t cur_y;
    uint8_t  madctl;
    bool     has_hi_byte;
    uint8_t  hi_byte;
} ESP32S3GpSpiState;
