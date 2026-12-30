/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit test for UiPicker layout geometry on OPD2513 3392x2400 dual-DSI panel. */
#include <assert.h>
#include <stdio.h>
#include "PickerLogic.h"

int main(void) {
    struct picker_layout lay;
    /* 7 entries: 4 OS cards (bits 0..3) + 3 utility pills (bits 4..6: reset/shutdown/fastboot) */
    const pkr_u32 util_mask_7 = (1U << 4) | (1U << 5) | (1U << 6);
    assert(picker_compute_layout(3392U, 2400U, 7U, util_mask_7, &lay) == 1);
    assert(lay.w == 3392U && lay.h == 2400U);
    assert(lay.os_count == 4U);
    assert(lay.count == 8U); /* 7 entries + language toggle pill */
    for (pkr_u32 i = 0; i < lay.count; ++i) {
        const struct picker_slot *s = &lay.slots[i];
        assert(s->w > 0U && s->h > 0U);
        assert(s->x + s->w <= lay.w);
        assert(s->y + s->h <= lay.h);
        int hit = picker_hit_test(&lay, s->x + s->w / 2U, s->y + s->h / 2U);
        assert(hit == (int)i);
    }
    assert(picker_hit_test(&lay, 0U, 0U) == -1);
    assert(picker_resolve_tap(0U, (int)lay.lang_slot, lay.lang_slot) == PICKER_TAP_LANG);
    assert(picker_resolve_tap(0U, 0, lay.lang_slot) == PICKER_TAP_ACTIVATE);
    assert(picker_resolve_tap(0U, 1, lay.lang_slot) == PICKER_TAP_SELECT);

    /* Phase 1A menu (macOS + Installer = 2 OS cards, Restart/Power off/Fastboot = 3 util pills) */
    const pkr_u32 util_mask_5 = (1U << 2) | (1U << 3) | (1U << 4);
    assert(picker_compute_layout(3392U, 2400U, 5U, util_mask_5, &lay) == 1);
    assert(lay.os_count == 2U && lay.count == 6U);

    printf("PASS: test_picker_logic\n");
    return 0;
}
