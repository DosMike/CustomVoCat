/*
 * ESP32-S3 LEDC PWM Controller (Backlight Brightness -> VoCat SHM)
 */

#include "qemu/osdep.h"
#include "hw/misc/esp32s3_ledc.h"
#include "hw/misc/vocat_bridge.h"

#define LEDC_CH_STRIDE   0x14
#define LEDC_CH_COUNT    8
#define LEDC_TIMER_BASE  0xA0
#define LEDC_TIMER_STRIDE 0x08

static void ledc_update_channel(ESP32S3LedcState *s, int ch)
{
    uint32_t base = (uint32_t)(ch * LEDC_CH_STRIDE);
    uint32_t conf0 = s->regs[(base + 0x00) / 4];
    uint32_t duty_reg = s->regs[(base + 0x08) / 4];
    int timer_idx = (int)(conf0 & 0x3U);
    uint32_t timer_conf = s->regs[(LEDC_TIMER_BASE + timer_idx * LEDC_TIMER_STRIDE) / 4];
    uint32_t duty_res = timer_conf & 0xFU;
    if (duty_res == 0 || duty_res > 14) {
        duty_res = 10;
    }

    uint32_t duty_val = (duty_reg >> 4) & 0xFFFFFU;
    uint32_t max_duty = (1U << duty_res) - 1U;
    uint32_t pct = max_duty ? (duty_val * 100U + max_duty / 2U) / max_duty : 0U;
    if (pct > 100U) pct = 100U;

    /* Update current duty readback register (LSCHn_DUTY_R) */
    s->regs[(base + 0x10) / 4] = duty_reg;

    /* ESP-VoCat BSP uses LEDC channel 1 (or any configured backlight channel) */
    if (ch == 1 || ch == 0) {
        vocat_bridge_set_brightness(pct);
    }
}

static uint64_t ledc_read(void *opaque, hwaddr addr, unsigned int size)
{
    ESP32S3LedcState *s = ESP32S3_LEDC(opaque);
    if (addr >= sizeof(s->regs)) {
        return 0;
    }
    return s->regs[addr / 4];
}

static void ledc_write(void *opaque, hwaddr addr, uint64_t value, unsigned int size)
{
    ESP32S3LedcState *s = ESP32S3_LEDC(opaque);
    if (addr >= sizeof(s->regs)) {
        return;
    }
    uint32_t val = (uint32_t)value;
    s->regs[addr / 4] = val;

    if (addr < LEDC_CH_COUNT * LEDC_CH_STRIDE) {
        int ch = (int)(addr / LEDC_CH_STRIDE);
        int off = (int)(addr % LEDC_CH_STRIDE);
        if (off == 0x00 || off == 0x08 || off == 0x0C) {
            /* Clear self-clearing PARA_UP / DUTY_START bits */
            if (off == 0x00) {
                s->regs[addr / 4] &= ~(1U << 4);
            } else if (off == 0x0C) {
                s->regs[addr / 4] &= ~(1U << 31);
            }
            ledc_update_channel(s, ch);
        }
    } else if (addr >= LEDC_TIMER_BASE && addr < LEDC_TIMER_BASE + 4 * LEDC_TIMER_STRIDE) {
        /* Clear self-clearing LSTIMERn_PARA_UP (bit 25) */
        if (((addr - LEDC_TIMER_BASE) % LEDC_TIMER_STRIDE) == 0) {
            s->regs[addr / 4] &= ~(1U << 25);
        }
    }
}

static const MemoryRegionOps ledc_ops = {
    .read = ledc_read,
    .write = ledc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void ledc_reset_hold(Object *obj, ResetType type)
{
    ESP32S3LedcState *s = ESP32S3_LEDC(obj);
    memset(s->regs, 0, sizeof(s->regs));
}

static void ledc_init(Object *obj)
{
    ESP32S3LedcState *s = ESP32S3_LEDC(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &ledc_ops, s, TYPE_ESP32S3_LEDC, 0x1000);
    sysbus_init_mmio(sbd, &s->iomem);
}

static void ledc_class_init(ObjectClass *klass, void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    rc->phases.hold = ledc_reset_hold;
}

static const TypeInfo ledc_info = {
    .name = TYPE_ESP32S3_LEDC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ESP32S3LedcState),
    .instance_init = ledc_init,
    .class_init = ledc_class_init,
};

static void ledc_register_types(void)
{
    type_register_static(&ledc_info);
}

type_init(ledc_register_types)
