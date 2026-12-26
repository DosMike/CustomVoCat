/*
 * ESP32-S3 GP-SPI2 + Virtual ST77916 QSPI Display (360x360 RGB565)
 * for ESP-VoCat v1.2 QEMU emulation.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "sysemu/dma.h"
#include "hw/ssi/esp32s3_gpspi.h"
#include "hw/misc/vocat_bridge.h"

/* ESP32-S3 GP-SPI2 Register Offsets (from ESP-IDF v5.5 spi_reg.h) */
#define R_SPI_CMD          0x00
#define R_SPI_ADDR         0x04
#define R_SPI_CTRL         0x08
#define R_SPI_CLOCK        0x0C
#define R_SPI_USER         0x10
#define R_SPI_USER1        0x14
#define R_SPI_USER2        0x18
#define R_SPI_MS_DLEN      0x1C
#define R_SPI_MISC         0x20
#define R_SPI_DMA_CONF     0x30
#define R_SPI_DMA_INT_ENA  0x34
#define R_SPI_DMA_INT_CLR  0x38
#define R_SPI_DMA_INT_RAW  0x3C
#define R_SPI_DMA_INT_ST   0x40
#define R_SPI_W0           0x98
#define R_SPI_W15          0xD4

#define SPI_CMD_USR        (1U << 24)
#define SPI_CMD_UPDATE     (1U << 23)
#define SPI_USER_MOSI      (1U << 27)
#define SPI_USER_MISO      (1U << 28)
#define SPI_USER_ADDR      (1U << 30)
#define SPI_USER_COMMAND   (1U << 31)
#define SPI_DMA_TX_ENA     (1U << 28)
#define SPI_DMA_RX_ENA     (1U << 27)
#define SPI_INT_TRANS_DONE (1U << 12)

typedef struct {
    uint32_t size   : 12;
    uint32_t length : 12;
    uint32_t rsvd24 : 4;
    uint32_t err_eof: 1;
    uint32_t rsvd29 : 1;
    uint32_t suc_eof: 1;
    uint32_t owner  : 1;
    uint32_t buf_addr;
    uint32_t next_addr;
} s3_gdma_desc_t;

static void gpspi_update_irq(ESP32S3GpSpiState *s)
{
    uint32_t raw = s->regs[R_SPI_DMA_INT_RAW / 4];
    uint32_t ena = s->regs[R_SPI_DMA_INT_ENA / 4];
    uint32_t st  = raw & ena;
    s->regs[R_SPI_DMA_INT_ST / 4] = st;
    qemu_set_irq(s->irq, st != 0 ? 1 : 0);
}

static void st77916_write_pixel(ESP32S3GpSpiState *s, uint16_t rgb565)
{
    uint16_t *fb = vocat_bridge_fb();
    uint16_t px = s->cur_x;
    uint16_t py = s->cur_y;

    /* Apply MADCTL orientation flags (MV=bit5, MX=bit6, MY=bit7) */
    if (s->madctl & 0x20) {
        uint16_t tmp = px;
        px = py;
        py = tmp;
    }
    if (s->madctl & 0x40) {
        px = (VOCAT_SHM_DISP_W - 1) - px;
    }
    if (s->madctl & 0x80) {
        py = (VOCAT_SHM_DISP_H - 1) - py;
    }

    if (px < VOCAT_SHM_DISP_W && py < VOCAT_SHM_DISP_H) {
        fb[py * VOCAT_SHM_DISP_W + px] = rgb565;
    }

    if (s->cur_x < s->col_end) {
        s->cur_x++;
    } else {
        s->cur_x = s->col_start;
        if (s->cur_y < s->row_end) {
            s->cur_y++;
        } else {
            s->cur_y = s->row_start;
        }
    }
}

static void st77916_feed_pixels(ESP32S3GpSpiState *s, const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        if (!s->has_hi_byte) {
            s->hi_byte = buf[i];
            s->has_hi_byte = true;
        } else {
            /* ST77916 receives RGB565 big-endian on wire -> store host native uint16_t */
            uint16_t rgb565 = ((uint16_t)s->hi_byte << 8) | (uint16_t)buf[i];
            s->has_hi_byte = false;
            st77916_write_pixel(s, rgb565);
        }
    }
    if (len > 0) {
        vocat_bridge_commit_frame();
    }
}

static void st77916_handle_bytes(ESP32S3GpSpiState *s, const uint8_t *buf, size_t len)
{
    if (len == 0) {
        return;
    }

    /* Check for 4-byte ST77916 QSPI command header:
     *   0x02 0x00 <CMD> 0x00  (LCD_OPCODE_WRITE_CMD)
     *   0x32 0x00 <CMD> 0x00  (LCD_OPCODE_WRITE_COLOR)
     * Note: ESP-IDF spi_master with DMA enabled transfers even 4-byte commands via GDMA!
     */
    if (s->st_expect_param == 0 && len == 4 &&
        (buf[0] == 0x02 || buf[0] == 0x32) && buf[1] == 0x00 && buf[3] == 0x00) {
        uint8_t opcode = buf[0];
        uint8_t cmd    = buf[2];
        s->st_cmd = cmd;
        s->has_hi_byte = false;

        if (opcode == 0x32 || cmd == 0x2C) {
            /* RAMWR: enter pixel streaming mode at start of window */
            s->st_in_ramwr = true;
            s->cur_x = s->col_start;
            s->cur_y = s->row_start;
            return;
        }

        s->st_in_ramwr = false;
        switch (cmd) {
        case 0x2A: /* CASET */
        case 0x2B: /* RASET */
            s->st_expect_param = 4;
            break;
        case 0x36: /* MADCTL */
            s->st_expect_param = 1;
            break;
        default:
            s->st_expect_param = 0;
            break;
        }
        return;
    }

    if (s->st_expect_param > 0) {
        if (s->st_cmd == 0x2A && len >= 4) {
            s->col_start = ((uint16_t)buf[0] << 8) | buf[1];
            s->col_end   = ((uint16_t)buf[2] << 8) | buf[3];
            if (s->col_end >= VOCAT_SHM_DISP_W) s->col_end = VOCAT_SHM_DISP_W - 1;
            if (s->col_start > s->col_end) s->col_start = 0;
            s->cur_x = s->col_start;
        } else if (s->st_cmd == 0x2B && len >= 4) {
            s->row_start = ((uint16_t)buf[0] << 8) | buf[1];
            s->row_end   = ((uint16_t)buf[2] << 8) | buf[3];
            if (s->row_end >= VOCAT_SHM_DISP_H) s->row_end = VOCAT_SHM_DISP_H - 1;
            if (s->row_start > s->row_end) s->row_start = 0;
            s->cur_y = s->row_start;
        } else if (s->st_cmd == 0x36 && len >= 1) {
            s->madctl = buf[0];
        }
        s->st_expect_param = 0;
        return;
    }

    if (s->st_in_ramwr) {
        st77916_feed_pixels(s, buf, len);
    }
}

/* Strictly match GDMA channel bound to GDMA_SPI2 (fixes || bug in esp_gdma_get_channel_periph) */
static bool gpspi_find_gdma_chan(ESPGdmaState *gdma, int dir, uint32_t *out_chan)
{
    if (!gdma) {
        return false;
    }
    const ESPGdmaClass *cls = ESP_GDMA_GET_CLASS(gdma);
    uint32_t sel = cls->periph_sel ? cls->periph_sel(GDMA_SPI2) : GDMA_SPI2;
    for (uint32_t i = 0; i < cls->m_channel_count; ++i) {
        DmaConfigState *st = &gdma->ch_conf[dir][i];
        uint32_t peri = FIELD_EX32(st->peripheral, GDMA_PERI_SEL, PERI_SEL);
        if (peri == sel) {
            *out_chan = i;
            return true;
        }
    }
    return false;
}

static void gpspi_run_dma_tx(ESP32S3GpSpiState *s, size_t total_bytes)
{
    uint32_t chan = 0;
    if (!gpspi_find_gdma_chan(s->gdma, ESP_GDMA_OUT_IDX, &chan)) {
        return;
    }

    uint8_t *tmp = g_malloc(total_bytes);
    if (esp_gdma_read_channel(s->gdma, chan, tmp, (uint32_t)total_bytes)) {
        st77916_handle_bytes(s, tmp, total_bytes);
    }
    g_free(tmp);
}

static void gpspi_execute_transaction(ESP32S3GpSpiState *s)
{
    uint32_t user     = s->regs[R_SPI_USER / 4];
    uint32_t dma_conf = s->regs[R_SPI_DMA_CONF / 4];
    uint32_t bitlen   = (s->regs[R_SPI_MS_DLEN / 4] & 0x3FFFFU) + 1U;
    size_t   nbytes   = (bitlen + 7U) / 8U;

    /* Also handle command/address phases if software uses HW CMD/ADDR instead of MOSI */
    if ((user & SPI_USER_COMMAND) && !(user & SPI_USER_MOSI)) {
        uint32_t u2 = s->regs[R_SPI_USER2 / 4];
        uint8_t cmd_byte = (uint8_t)(u2 & 0xFFU);
        uint32_t addr = s->regs[R_SPI_ADDR / 4];
        if (cmd_byte == 0x02 || cmd_byte == 0x32) {
            uint8_t hdr[4] = {
                cmd_byte,
                (uint8_t)((addr >> 24) & 0xFFU),
                (uint8_t)((addr >> 16) & 0xFFU),
                (uint8_t)((addr >> 8) & 0xFFU),
            };
            st77916_handle_bytes(s, hdr, 4);
        }
    }

    if (user & SPI_USER_MOSI) {
        if ((dma_conf & SPI_DMA_TX_ENA) && s->gdma != NULL) {
            gpspi_run_dma_tx(s, nbytes);
        } else {
            uint8_t fifo_bytes[64];
            size_t copy_n = nbytes > 64 ? 64 : nbytes;
            for (size_t i = 0; i < copy_n; ++i) {
                uint32_t w = s->regs[(R_SPI_W0 / 4) + (i / 4)];
                fifo_bytes[i] = (uint8_t)((w >> ((i % 4) * 8)) & 0xFFU);
            }
            st77916_handle_bytes(s, fifo_bytes, copy_n);
        }
    }

    /* Mark transaction complete */
    s->regs[R_SPI_CMD / 4] &= ~SPI_CMD_USR;
    s->regs[R_SPI_DMA_INT_RAW / 4] |= SPI_INT_TRANS_DONE;
    gpspi_update_irq(s);
}

static uint64_t gpspi_read(void *opaque, hwaddr addr, unsigned int size)
{
    ESP32S3GpSpiState *s = ESP32S3_GPSPI(opaque);
    if (addr >= sizeof(s->regs)) {
        return 0;
    }
    return s->regs[addr / 4];
}

static void gpspi_write(void *opaque, hwaddr addr, uint64_t value, unsigned int size)
{
    ESP32S3GpSpiState *s = ESP32S3_GPSPI(opaque);
    uint32_t val = (uint32_t)value;

    if (addr >= sizeof(s->regs)) {
        return;
    }

    switch (addr) {
    case R_SPI_CMD:
        /* SPI_UPDATE is self-clearing */
        s->regs[R_SPI_CMD / 4] = val & ~SPI_CMD_UPDATE;
        if (val & SPI_CMD_USR) {
            gpspi_execute_transaction(s);
        }
        break;
    case R_SPI_DMA_INT_CLR:
        s->regs[R_SPI_DMA_INT_RAW / 4] &= ~val;
        gpspi_update_irq(s);
        break;
    case R_SPI_DMA_INT_ENA:
        s->regs[R_SPI_DMA_INT_ENA / 4] = val;
        gpspi_update_irq(s);
        break;
    default:
        s->regs[addr / 4] = val;
        break;
    }
}

static const MemoryRegionOps gpspi_ops = {
    .read = gpspi_read,
    .write = gpspi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void gpspi_reset_hold(Object *obj, ResetType type)
{
    ESP32S3GpSpiState *s = ESP32S3_GPSPI(obj);
    memset(s->regs, 0, sizeof(s->regs));
    s->st_cmd = 0;
    s->st_expect_param = 0;
    s->st_in_ramwr = false;
    s->col_start = 0;
    s->col_end = VOCAT_SHM_DISP_W - 1;
    s->row_start = 0;
    s->row_end = VOCAT_SHM_DISP_H - 1;
    s->cur_x = 0;
    s->cur_y = 0;
    s->madctl = 0;
    s->has_hi_byte = false;
}

static void gpspi_init(Object *obj)
{
    ESP32S3GpSpiState *s = ESP32S3_GPSPI(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &gpspi_ops, s, TYPE_ESP32S3_GPSPI, 0x1000);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
}

static void gpspi_class_init(ObjectClass *klass, void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    rc->phases.hold = gpspi_reset_hold;
}

static const TypeInfo gpspi_info = {
    .name = TYPE_ESP32S3_GPSPI,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ESP32S3GpSpiState),
    .instance_init = gpspi_init,
    .class_init = gpspi_class_init,
};

static void gpspi_register_types(void)
{
    type_register_static(&gpspi_info);
}

type_init(gpspi_register_types)
