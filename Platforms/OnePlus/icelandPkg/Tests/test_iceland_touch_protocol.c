/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit test for SM8850P NT36536 protocol decoding, TLMM safety invariant, and coord transform. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "IcelandNvtProtocol.h"
#include "IcelandTouchCoord.h"

/* Enforce SM8850P TZ/XPU invariant: NEVER use 0x0F000000! */
_Static_assert(ICELAND_TOUCH_TLMM_BASE == 0x0F100000ULL, "TLMM base must be 0x0F100000 on SM8850P");

static int fake_xfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len) {
    (void)ctx;
    (void)tx;
    if (rx != NULL) {
        memset(rx, 0, len);
        /* Simulated 2-byte SPI read header + 6-byte finger 1 packet at offset 2 */
        /* id=1, status=1 (down) => 0x09; raw X = 0x1000 (4096), raw Y = 0x4000 (16384) */
        if (len == NVT_COORD_BUF_LEN + 2U) {
            rx[2 + 0] = (1U << 3) | 1U;
            rx[2 + 1] = 0x10U; rx[2 + 2] = 0x00U;
            rx[2 + 3] = 0x40U; rx[2 + 4] = 0x00U;
            rx[2 + 5] = 42U;
        }
    }
    return 0;
}

static void fake_delay(void *ctx, unsigned ms) {
    (void)ctx; (void)ms;
}

int main(void) {
    /* 1. Invalid firmware MUST be rejected cleanly */
    struct nvt_fw fw;
    uint8_t bogus[64];
    memset(bogus, 0xAA, sizeof(bogus));
    assert(nvt_fw_parse_nt36536(&fw, bogus, sizeof(bogus)) != 0);
    assert(nvt_fw_parse_nt36536(&fw, NULL, 0) != 0);

    /* 2. CRC32 word helper sanity (zero buffer => deterministic value) */
    uint8_t zeros[16] = { 0 };
    uint32_t c1 = nvt_crc32_words(zeros, sizeof(zeros), sizeof(zeros));
    uint32_t c2 = nvt_crc32_words(zeros, sizeof(zeros), sizeof(zeros));
    assert(c1 == c2);

    /* 3. Landscape transform bounds & orientation */
    unsigned lx = 0, ly = 0;
    iceland_touch_to_landscape(0U, 0U, &lx, &ly);
    assert(lx == 0U && ly == ICELAND_PANEL_HEIGHT - 1U);
    iceland_touch_to_landscape(ICELAND_RAW_X_MAX - 1U, ICELAND_RAW_Y_MAX - 1U, &lx, &ly);
    assert(lx == ICELAND_PANEL_WIDTH - 1U && ly == 0U);
    iceland_touch_to_landscape(99999U, 99999U, &lx, &ly);
    assert(lx == ICELAND_PANEL_WIDTH - 1U && ly == 0U);

    /* 4. High-res 6-byte coordinate packet decode through nvt_read_coords_nt36536 */
    struct nvt_bus bus = { .ctx = NULL, .xfer = fake_xfer, .delay_ms = fake_delay };
    static uint8_t scratch[NVT_TRANSFER_LEN + 16U];
    static uint8_t rxbuf[NVT_READ_MAX + 16U];
    struct nvt_chip chip;
    memset(&chip, 0, sizeof(chip));
    chip.bus = &bus;
    chip.scratch = scratch;
    chip.rxbuf = rxbuf;
    chip.event_buf_addr = 0x22000U;

    struct nvt_finger f[NVT_MAX_FINGERS];
    uint8_t raw[NVT_COORD_BUF_LEN];
    unsigned count = 0;
    assert(nvt_read_coords_nt36536(&chip, f, &count, raw) == 0);
    assert(count == 1U);
    assert(f[0].id == 1U && f[0].x == 0x1000U && f[0].y == 0x4000U && f[0].area == 42U);

    printf("PASS: test_iceland_touch_protocol\n");
    return 0;
}
