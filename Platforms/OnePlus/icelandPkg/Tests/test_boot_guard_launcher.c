/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit test for boot_guard.h dual-slot wear/CRC recovery and BootHandoff.h launcher plan. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "BootHandoff.h"

static boot_guard_u8 g_slots[BOOT_GUARD_SLOTS][BOOT_GUARD_RECORD_BYTES];

static int mem_read(void *ctx, unsigned slot, boot_guard_u8 out[BOOT_GUARD_RECORD_BYTES]) {
    (void)ctx;
    if (slot >= BOOT_GUARD_SLOTS) return -1;
    memcpy(out, g_slots[slot], BOOT_GUARD_RECORD_BYTES);
    return 0;
}

static int mem_write(void *ctx, unsigned slot, const boot_guard_u8 in[BOOT_GUARD_RECORD_BYTES]) {
    (void)ctx;
    if (slot >= BOOT_GUARD_SLOTS) return -1;
    memcpy(g_slots[slot], in, BOOT_GUARD_RECORD_BYTES);
    return 0;
}

int main(void) {
    struct boot_guard_io io = { .read = mem_read, .write = mem_write, .ctx = NULL };
    struct boot_guard g;

    memset(g_slots, 0, sizeof(g_slots));
    boot_guard_read(&io, &g);
    assert(g.launcher == 0 && g.boot_bin == 0 && g.macos == 0 && g.linux_os == 0);

    /* Record 2 launcher failures across alternating slots */
    assert(boot_guard_note_launcher(&io) == 1);
    assert(boot_guard_note_launcher(&io) == 2);
    boot_guard_read(&io, &g);
    assert(g.launcher == 2);

    /* Corrupt the newer slot (slot 1); reader must fall back cleanly to valid slot 0 (launcher=1) */
    g_slots[1][10] ^= 0xFFU;
    boot_guard_read(&io, &g);
    assert(g.launcher == 1);

    /* Launcher fallback plan thresholds */
    struct boot_launcher_plan p0 = boot_launcher_plan_for(0);
    assert(p0.try_primary == 1 && p0.try_prev == 1 && p0.on_timeout == BOOT_LAUNCHER_COLD_RESET);
    struct boot_launcher_plan p1 = boot_launcher_plan_for(1);
    assert(p1.try_primary == 1 && p1.try_prev == 1 && p1.on_timeout == BOOT_LAUNCHER_TERMINAL);
    struct boot_launcher_plan p2 = boot_launcher_plan_for(2);
    assert(p2.try_primary == 0 && p2.try_prev == 1 && p2.on_timeout == BOOT_LAUNCHER_TERMINAL);
    struct boot_launcher_plan p4 = boot_launcher_plan_for(4);
    assert(p4.try_primary == 0 && p4.try_prev == 0 && p4.on_timeout == BOOT_LAUNCHER_TERMINAL);

    /* Clear launcher attempts leaves zero */
    assert(boot_guard_clear_launcher(&io) == 0);
    boot_guard_read(&io, &g);
    assert(g.launcher == 0);

    printf("PASS: test_boot_guard_launcher\n");
    return 0;
}
