#!/usr/bin/env python3
"""
Apply ESP-VoCat v1.2 hardware emulation models into qemu/src (idempotent).

Installs our tracked C files from qemu/vocat_hw/ into qemu/src/hw/ and
wires SPI2 (ST77916 QSPI), LEDC (Backlight), I2C0/I2C1 (CST816S, ES8311,
ES7210, BQ27220, BMI270), I2S0/I2S1 (GDMA Audio), SENS (Touch V2 Pads),
and GPIO43 (Green Status LED) into esp32s3.c & meson.build.
"""

import pathlib
import shutil

ROOT = pathlib.Path(__file__).resolve().parent
HW_DIR = ROOT / "vocat_hw"
QEMU_SRC = ROOT / "src"

FILE_MAP = [
    ("vocat_shm.h",     "include/hw/misc/vocat_shm.h"),
    ("vocat_bridge.h",  "include/hw/misc/vocat_bridge.h"),
    ("vocat_bridge.c",  "hw/misc/vocat_bridge.c"),
    ("esp32s3_gpspi.h", "include/hw/ssi/esp32s3_gpspi.h"),
    ("esp32s3_gpspi.c", "hw/ssi/esp32s3_gpspi.c"),
    ("esp32s3_ledc.h",  "include/hw/misc/esp32s3_ledc.h"),
    ("esp32s3_ledc.c",  "hw/misc/esp32s3_ledc.c"),
    ("esp32s3_i2c.h",   "include/hw/i2c/esp32s3_i2c.h"),
    ("esp32s3_i2c.c",   "hw/i2c/esp32s3_i2c.c"),
    ("esp32s3_sens.h",  "include/hw/misc/esp32s3_sens.h"),
    ("esp32s3_sens.c",  "hw/misc/esp32s3_sens.c"),
    ("esp32s3_i2s.h",   "include/hw/audio/esp32s3_i2s.h"),
    ("esp32s3_i2s.c",   "hw/audio/esp32s3_i2s.c"),
    ("esp32s3_vocat_gpio.c", "hw/gpio/esp32s3_gpio.c"),
    ("esp32c3_vocat_jtag.c", "hw/misc/esp32c3_jtag.c"),
]


def patch_once(path: pathlib.Path, marker: str, anchor: str, insertion: str) -> None:
    text = path.read_text()
    if marker in text:
        return
    if anchor not in text:
        raise RuntimeError(f"Anchor not found in {path}:\n{anchor}")
    path.write_text(text.replace(anchor, anchor + insertion, 1))
    print(f"Patched {path.relative_to(QEMU_SRC)} ({marker})")


def replace_once(path: pathlib.Path, marker: str, old: str, new: str) -> None:
    text = path.read_text()
    if marker in text:
        return
    if old not in text:
        raise RuntimeError(f"Target not found in {path}:\n{old}")
    path.write_text(text.replace(old, new, 1))
    print(f"Replaced {path.relative_to(QEMU_SRC)} ({marker})")


def main() -> None:
    if not QEMU_SRC.exists():
        raise SystemExit(f"QEMU source not found at {QEMU_SRC}")

    # 1. Copy all vocat_hw files into QEMU tree
    for src_name, dst_rel in FILE_MAP:
        dst = QEMU_SRC / dst_rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(HW_DIR / src_name, dst)

    # 2. Register new C files in meson.build files
    patch_once(
        QEMU_SRC / "hw/misc/meson.build",
        "vocat_bridge.c",
        "system_ss.add(when: 'CONFIG_XTENSA_ESP32S3', if_true: files(",
        "\n  'vocat_bridge.c',\n  'esp32s3_ledc.c',\n  'esp32s3_sens.c',",
    )
    patch_once(
        QEMU_SRC / "hw/ssi/meson.build",
        "esp32s3_gpspi.c",
        "system_ss.add(when: 'CONFIG_XTENSA_ESP32S3', if_true: files('esp32s3_spi.c'",
        ", 'esp32s3_gpspi.c'",
    )
    patch_once(
        QEMU_SRC / "hw/i2c/meson.build",
        "esp32s3_i2c.c",
        "i2c_ss.add(when: 'CONFIG_XTENSA_ESP32S3', if_true: files('esp32_i2c.c'))",
        "\ni2c_ss.add(when: 'CONFIG_XTENSA_ESP32S3', if_true: files('esp32s3_i2c.c'))",
    )
    patch_once(
        QEMU_SRC / "hw/audio/meson.build",
        "esp32s3_i2s.c",
        "system_ss.add(when: 'CONFIG_AC97', if_true: files('ac97.c'))",
        "\nsystem_ss.add(when: 'CONFIG_XTENSA_ESP32S3', if_true: files('esp32s3_i2s.c'))",
    )

    # 3. Wire GPIO43 (GPIO_OUT1 bit 11, active-LOW) in esp32_gpio.c for VoCat status LED
    gpio_c = QEMU_SRC / "hw/gpio/esp32_gpio.c"
    patch_once(
        gpio_c,
        "vocat_bridge.h",
        '#include "hw/gpio/esp32_gpio.h"',
        '\n#include "hw/misc/vocat_bridge.h"',
    )
    patch_once(
        gpio_c,
        "VOCAT_GPIO43_LED_HOOK",
        """    } else if (s->enable_w1tc_off && addr == s->enable_w1tc_off) {
        s->gpio_enable &= ~(uint32_t)value;
    }""",
        """
    /* VOCAT_GPIO43_LED_HOOK: Track ESP32-S3 GPIO_OUT1 (0x10/0x14/0x18) for MicBoard Green LED (GPIO43, active-LOW) */
    {
        static uint32_t s_gpio_out1 = (1U << 11); /* default LED off (HIGH) */
        if (addr == 0x10) {
            s_gpio_out1 = (uint32_t)value;
            vocat_bridge_set_led((s_gpio_out1 & (1U << 11)) == 0);
        } else if (addr == 0x14) {
            s_gpio_out1 |= (uint32_t)value;
            vocat_bridge_set_led((s_gpio_out1 & (1U << 11)) == 0);
        } else if (addr == 0x18) {
            s_gpio_out1 &= ~(uint32_t)value;
            vocat_bridge_set_led((s_gpio_out1 & (1U << 11)) == 0);
        }
    }""",
    )

    # 3. Fix upstream espressif/qemu bug in esp32s3_cache.c:
    #    EXTMEM_DCACHE_CTRL1 / ICACHE_CTRL1 are bus-shutdown registers (0 = enabled),
    #    NOT aliases of DCACHE_CTRL / ICACHE_CTRL! Writing 0 to CTRL1 was wiping
    #    s->dcache_enable / s->icache_enable to 0, breaking spi_flash_cache_enabled()
    #    for PSRAM SPI DMA (e.g. official ESP-VoCat voice_chat firmware).
    cache_c = QEMU_SRC / "hw/misc/esp32s3_cache.c"
    cache_txt = cache_c.read_text()
    if "VOCAT_CACHE_CTRL1_SEPARATE" not in cache_txt:
        # Reset cache_c first if an earlier patch touched it, then apply clean fix
        cache_txt = cache_txt.replace(
            """        case A_EXTMEM_DCACHE_CTRL1:
            /* VOCAT_DCACHE_CTRL1_FIX: bits 0..1 are SHUT_CORE0/1_BUS (0 = enabled) */
            r = s->dcache_enable ? 0 : 0x3;
            break;""",
            """        case A_EXTMEM_DCACHE_CTRL1:
            /* VOCAT_CACHE_CTRL1_SEPARATE */
            r = s->regs[index];
            break;""",
        ).replace(
            """        case A_EXTMEM_ICACHE_CTRL1:
            /* VOCAT_ICACHE_CTRL1_FIX: bits 0..1 are SHUT_CORE0/1_BUS (0 = enabled) */
            r = s->icache_enable ? 0 : 0x3;
            break;""",
            """        case A_EXTMEM_ICACHE_CTRL1:
            r = s->regs[index];
            break;""",
        ).replace(
            """        case A_EXTMEM_DCACHE_CTRL1:
            r = s->dcache_enable;
            break;""",
            """        case A_EXTMEM_DCACHE_CTRL1:
            /* VOCAT_CACHE_CTRL1_SEPARATE */
            r = s->regs[index];
            break;""",
        ).replace(
            """        case A_EXTMEM_ICACHE_CTRL1:
            r = s->icache_enable;
            break;""",
            """        case A_EXTMEM_ICACHE_CTRL1:
            r = s->regs[index];
            break;""",
        ).replace(
            """            case A_EXTMEM_DCACHE_CTRL1:
                s->dcache_enable = value & 1;
                break;""",
            """            case A_EXTMEM_DCACHE_CTRL1:
                s->regs[index] = value;
                break;""",
        ).replace(
            """            case A_EXTMEM_ICACHE_CTRL1:
                s->icache_enable = value & 1;
                break;""",
            """            case A_EXTMEM_ICACHE_CTRL1:
                s->regs[index] = value;
                break;""",
        )
        cache_c.write_text(cache_txt)
        print("Patched hw/misc/esp32s3_cache.c (VOCAT_CACHE_CTRL1_SEPARATE)")

    # 4. Wire VoCat peripherals into hw/xtensa/esp32s3.c
    s3_c = QEMU_SRC / "hw/xtensa/esp32s3.c"
    patch_once(
        s3_c,
        "esp32s3_gpspi.h",
        '#include "hw/display/esp_rgb.h"',
        '\n#include "hw/ssi/esp32s3_gpspi.h"'
        '\n#include "hw/i2c/esp32s3_i2c.h"'
        '\n#include "hw/audio/esp32s3_i2s.h"'
        '\n#include "hw/misc/esp32s3_ledc.h"'
        '\n#include "hw/misc/esp32s3_sens.h"'
        '\n#include "hw/misc/vocat_bridge.h"',
    )
    patch_once(
        s3_c,
        "ESP32S3GpSpiState spi2;",
        "    ESPRgbState rgb;",
        "\n    ESP32S3GpSpiState spi2;"
        "\n    ESP32S3I2CState i2c[2];"
        "\n    ESP32S3I2SState i2s[2];"
        "\n    ESP32S3LedcState ledc;"
        "\n    ESP32S3SensState sens;",
    )
    patch_once(
        s3_c,
        'object_initialize_child(OBJECT(ss), "spi2"',
        '    object_initialize_child(OBJECT(ss), "rgb", &ss->rgb, TYPE_ESP_RGB);',
        '\n    object_initialize_child(OBJECT(ss), "spi2", &ss->spi2, TYPE_ESP32S3_GPSPI);'
        '\n    object_initialize_child(OBJECT(ss), "i2c0", &ss->i2c[0], TYPE_ESP32S3_I2C);'
        '\n    object_initialize_child(OBJECT(ss), "i2c1", &ss->i2c[1], TYPE_ESP32S3_I2C);'
        '\n    object_initialize_child(OBJECT(ss), "i2s0", &ss->i2s[0], TYPE_ESP32S3_I2S);'
        '\n    object_initialize_child(OBJECT(ss), "i2s1", &ss->i2s[1], TYPE_ESP32S3_I2S);'
        '\n    object_initialize_child(OBJECT(ss), "ledc", &ss->ledc, TYPE_ESP32S3_LEDC);'
        '\n    object_initialize_child(OBJECT(ss), "sens", &ss->sens, TYPE_ESP32S3_SENS);',
    )
    patch_once(
        s3_c,
        "/* ESP-VoCat Peripherals Realization */",
        '    esp32s3_soc_add_unimp_device(sys_mem, "esp32s3.iomux", DR_REG_IO_MUX_BASE, 0x2000);',
        """

    /* ESP-VoCat Peripherals Realization */
    {
        vocat_bridge_get();

        /* Connect ESP32-S3 GPIO IRQ (needed for CST816S Touch INT on GPIO10) */
        sysbus_connect_irq(SYS_BUS_DEVICE(&ss->gpio), 0,
            qdev_get_gpio_in(intmatrix_dev, ETS_GPIO_INTR_SOURCE));

        /* GP-SPI2 + Virtual ST77916 QSPI Display */
        ss->spi2.gdma = ESP_GDMA(&ss->gdma);
        sysbus_realize(SYS_BUS_DEVICE(&ss->spi2), &error_fatal);
        memory_region_add_subregion_overlap(sys_mem, DR_REG_SPI2_BASE,
            sysbus_mmio_get_region(SYS_BUS_DEVICE(&ss->spi2), 0), 0);
        sysbus_connect_irq(SYS_BUS_DEVICE(&ss->spi2), 0,
            qdev_get_gpio_in(intmatrix_dev, ETS_SPI2_INTR_SOURCE));

        /* I2C0 & I2C1 (CST816S, ES8311, ES7210, BQ27220, BMI270) */
        const hwaddr i2c_bases[2] = { DR_REG_I2C_EXT_BASE, DR_REG_I2C1_EXT_BASE };
        const int i2c_irqs[2] = { ETS_I2C_EXT0_INTR_SOURCE, ETS_I2C_EXT1_INTR_SOURCE };
        for (int i = 0; i < 2; i++) {
            sysbus_realize(SYS_BUS_DEVICE(&ss->i2c[i]), &error_fatal);
            memory_region_add_subregion_overlap(sys_mem, i2c_bases[i],
                sysbus_mmio_get_region(SYS_BUS_DEVICE(&ss->i2c[i]), 0), 0);
            sysbus_connect_irq(SYS_BUS_DEVICE(&ss->i2c[i]), 0,
                qdev_get_gpio_in(intmatrix_dev, i2c_irqs[i]));
        }

        /* I2S0 & I2S1 + GDMA Audio Streaming */
        const hwaddr i2s_bases[2] = { DR_REG_I2S_BASE, DR_REG_I2S1_BASE };
        const int i2s_irqs[2] = { ETS_I2S0_INTR_SOURCE, ETS_I2S1_INTR_SOURCE };
        for (int i = 0; i < 2; i++) {
            ss->i2s[i].gdma = ESP_GDMA(&ss->gdma);
            ss->i2s[i].port_num = i;
            sysbus_realize(SYS_BUS_DEVICE(&ss->i2s[i]), &error_fatal);
            memory_region_add_subregion_overlap(sys_mem, i2s_bases[i],
                sysbus_mmio_get_region(SYS_BUS_DEVICE(&ss->i2s[i]), 0), 0);
            sysbus_connect_irq(SYS_BUS_DEVICE(&ss->i2s[i]), 0,
                qdev_get_gpio_in(intmatrix_dev, i2s_irqs[i]));
        }

        /* LEDC PWM Backlight */
        sysbus_realize(SYS_BUS_DEVICE(&ss->ledc), &error_fatal);
        memory_region_add_subregion_overlap(sys_mem, DR_REG_LEDC_BASE,
            sysbus_mmio_get_region(SYS_BUS_DEVICE(&ss->ledc), 0), 0);

        /* SENS Touch Sensor V2 (TOUCH_PAD1 / TOUCH_PAD2) */
        sysbus_realize(SYS_BUS_DEVICE(&ss->sens), &error_fatal);
        memory_region_add_subregion_overlap(sys_mem, DR_REG_SENS_BASE,
            sysbus_mmio_get_region(SYS_BUS_DEVICE(&ss->sens), 0), 0);
    }""",
    )

    # 6. Fix upstream espressif/qemu bug in hw/dma/esp_gdma.c:
    # esp_gdma_get_channel_periph() used `||` instead of `&&` when matching
    # peripheral selector + link START bit, causing AES/SHA GDMA lookups to
    # accidentally steal SPI2/I2S1 channels whenever another GDMA channel was active!
    gdma_c = QEMU_SRC / "hw" / "dma" / "esp_gdma.c"
    if gdma_c.exists():
        replace_once(
            gdma_c,
            "VOCAT_GDMA_PERIPH_AND_FIX",
            """        if ( FIELD_EX32(s->ch_conf[dir][i].peripheral, GDMA_PERI_SEL, PERI_SEL) == sel ||
             FIELD_EX32(s->ch_conf[dir][i].link, GDMA_OUT_LINK, START)) {""",
            """        /* VOCAT_GDMA_PERIPH_AND_FIX: match peripheral AND direction-specific START bit */
        const uint32_t start_mask = (dir == ESP_GDMA_IN_IDX) ? R_GDMA_IN_LINK_START_MASK : R_GDMA_OUT_LINK_START_MASK;
        if ( FIELD_EX32(s->ch_conf[dir][i].peripheral, GDMA_PERI_SEL, PERI_SEL) == sel &&
             (s->ch_conf[dir][i].link & start_mask)) {""",
        )

    print("ESP-VoCat hardware models applied cleanly.")


if __name__ == "__main__":
    main()
