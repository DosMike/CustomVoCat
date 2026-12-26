/*
 * ESP32-S3 SENS (Touch Sensor V2 for ESP-VoCat TOUCH_PAD1=CH6 & TOUCH_PAD2=CH7)
 */

#include "qemu/osdep.h"
#include "hw/misc/esp32s3_sens.h"
#include "hw/misc/vocat_bridge.h"

#define R_SENS_SAR_TOUCH_CHN_ST  0x9C
#define R_SENS_SAR_TOUCH_STATUS0 0xA0
#define R_SENS_SAR_TOUCH_STATUS6 0xB8
#define R_SENS_SAR_TOUCH_STATUS7 0xBC
#define R_SENS_SAR_TOUCH_STATUS14 0xD8

static uint64_t sens_read(void *opaque, hwaddr addr, unsigned int size)
{
    ESP32S3SensState *s = ESP32S3_SENS(opaque);

    if (addr == R_SENS_SAR_TOUCH_CHN_ST) {
        uint32_t st = (1U << 31); /* SENS_TOUCH_MEAS_DONE = 1 */
        if (vocat_bridge_get_pad(0)) {
            st |= (1U << 6);
        }
        if (vocat_bridge_get_pad(1)) {
            st |= (1U << 7);
        }
        return st;
    }

    if (addr == R_SENS_SAR_TOUCH_STATUS6) {
        /* CH6 = TOUCH_PAD1 (baseline 20000, +30% when pressed -> 26000) */
        return vocat_bridge_get_pad(0) ? 26000U : 20000U;
    }
    if (addr == R_SENS_SAR_TOUCH_STATUS7) {
        /* CH7 = TOUCH_PAD2 */
        return vocat_bridge_get_pad(1) ? 26000U : 20000U;
    }
    if (addr >= R_SENS_SAR_TOUCH_STATUS0 && addr <= R_SENS_SAR_TOUCH_STATUS14) {
        return 20000U;
    }

    if (addr < sizeof(s->regs)) {
        return s->regs[addr / 4];
    }
    return 0;
}

static void sens_write(void *opaque, hwaddr addr, uint64_t value, unsigned int size)
{
    ESP32S3SensState *s = ESP32S3_SENS(opaque);
    if (addr < sizeof(s->regs)) {
        s->regs[addr / 4] = (uint32_t)value;
    }
}

static const MemoryRegionOps sens_ops = {
    .read = sens_read,
    .write = sens_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void sens_reset_hold(Object *obj, ResetType type)
{
    ESP32S3SensState *s = ESP32S3_SENS(obj);
    memset(s->regs, 0, sizeof(s->regs));
}

static void sens_init(Object *obj)
{
    ESP32S3SensState *s = ESP32S3_SENS(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &sens_ops, s, TYPE_ESP32S3_SENS, 0x400);
    sysbus_init_mmio(sbd, &s->iomem);
}

static void sens_class_init(ObjectClass *klass, void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    rc->phases.hold = sens_reset_hold;
}

static const TypeInfo sens_info = {
    .name = TYPE_ESP32S3_SENS,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ESP32S3SensState),
    .instance_init = sens_init,
    .class_init = sens_class_init,
};

static void sens_register_types(void)
{
    type_register_static(&sens_info);
}

type_init(sens_register_types)
