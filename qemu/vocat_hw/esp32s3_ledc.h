#pragma once

#include "hw/sysbus.h"

#define TYPE_ESP32S3_LEDC "esp32s3.ledc"
#define ESP32S3_LEDC(obj) OBJECT_CHECK(ESP32S3LedcState, (obj), TYPE_ESP32S3_LEDC)

typedef struct ESP32S3LedcState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t regs[0x100 / 4];
} ESP32S3LedcState;
