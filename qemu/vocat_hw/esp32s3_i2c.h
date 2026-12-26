#pragma once

#include "hw/sysbus.h"
#include "hw/irq.h"
#include "qemu/fifo8.h"

#define TYPE_ESP32S3_I2C "esp32s3.i2c"
#define ESP32S3_I2C(obj) OBJECT_CHECK(ESP32S3I2CState, (obj), TYPE_ESP32S3_I2C)

typedef struct ESP32S3I2CState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;

    uint32_t regs[0x100 / 4];
    Fifo8 tx_fifo;
    Fifo8 rx_fifo;

    /* Active I2C transaction state */
    bool    trans_active;
    uint8_t cur_addr;
    bool    cur_is_read;
    bool    reg_ptr_set;
    uint8_t reg_ptr;
} ESP32S3I2CState;
