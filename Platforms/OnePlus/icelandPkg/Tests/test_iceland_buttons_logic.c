/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit test for OPD2513 (SM8850P) physical button decode & debounce logic. */
#include <assert.h>
#include <stdio.h>
#include "../Drivers/IcelandButtonsDxe/ButtonsLogic.h"

int main(void) {
    /* Verified from UniXNU-iceland/package/power/IcelandButtonsProbe.cpp:
     *   pmk8850@0 pon_hlos (PPID 0x013): bit7 Power (active-high), bit6 VolUp (active-high)
     *   pmh0101@1 gpio6    (PPID 0x18d): bit0 VolDown (active-low)
     */
    const struct erhai_btn_board board = { 0x80U, 0x40U, 0x00U, 0x01U, 0x00U };
    struct erhai_btn_state st;

    /* Idle: PON=0x00, GPIO=0x01 (bit0 high -> not pressed) */
    assert(erhai_buttons_decode(0x00U, 0x01U, &board) == 0U);
    assert(erhai_buttons_decode(0x80U, 0x01U, &board) == ERHAI_BTN_POWER);
    assert(erhai_buttons_decode(0x40U, 0x01U, &board) == ERHAI_BTN_VOL_UP);
    assert(erhai_buttons_decode(0x00U, 0x00U, &board) == ERHAI_BTN_VOL_DOWN);
    assert(erhai_buttons_decode(0x40U, 0x00U, &board) == ERHAI_BTN_VOL_BOTH);
    assert(erhai_buttons_decode(0xC0U, 0x00U, &board) == (ERHAI_BTN_POWER | ERHAI_BTN_VOL_BOTH));

    /* Boot with Power already held must NOT emit Enter on release */
    erhai_buttons_init(&st, ERHAI_BTN_POWER);
    assert(erhai_buttons_step(&st, 0U) == ERHAI_BTN_EVENT_NONE);
    assert(erhai_buttons_step(&st, 0U) == ERHAI_BTN_EVENT_NONE);

    /* VolUp press requires 2 consecutive samples (40 ms debounce) */
    erhai_buttons_init(&st, 0U);
    assert(erhai_buttons_step(&st, ERHAI_BTN_VOL_UP) == ERHAI_BTN_EVENT_NONE);
    assert(erhai_buttons_step(&st, ERHAI_BTN_VOL_UP) == ERHAI_BTN_EVENT_UP);
    assert(erhai_buttons_step(&st, 0U) == ERHAI_BTN_EVENT_NONE);
    assert(erhai_buttons_step(&st, 0U) == ERHAI_BTN_EVENT_NONE);

    /* VolDown press (active-low GPIO) */
    btn_u8 vd = erhai_buttons_decode(0x00U, 0x00U, &board);
    assert(erhai_buttons_step(&st, vd) == ERHAI_BTN_EVENT_NONE);
    assert(erhai_buttons_step(&st, vd) == ERHAI_BTN_EVENT_DOWN);
    assert(erhai_buttons_step(&st, 0U) == ERHAI_BTN_EVENT_NONE);
    assert(erhai_buttons_step(&st, 0U) == ERHAI_BTN_EVENT_NONE);

    /* Short Power press+release emits ENTER */
    assert(erhai_buttons_step(&st, ERHAI_BTN_POWER) == ERHAI_BTN_EVENT_NONE);
    assert(erhai_buttons_step(&st, ERHAI_BTN_POWER) == ERHAI_BTN_EVENT_NONE);
    assert(erhai_buttons_step(&st, 0U) == ERHAI_BTN_EVENT_NONE);
    assert(erhai_buttons_step(&st, 0U) == ERHAI_BTN_EVENT_ENTER);

    /* Long Power hold (>= 50 ticks) suppresses ENTER */
    assert(erhai_buttons_step(&st, ERHAI_BTN_POWER) == ERHAI_BTN_EVENT_NONE);
    assert(erhai_buttons_step(&st, ERHAI_BTN_POWER) == ERHAI_BTN_EVENT_NONE);
    for (int i = 0; i < (int)ERHAI_BTN_POWER_HOLD_TICKS; ++i) {
        assert(erhai_buttons_step(&st, ERHAI_BTN_POWER) == ERHAI_BTN_EVENT_NONE);
    }
    assert(erhai_buttons_step(&st, 0U) == ERHAI_BTN_EVENT_NONE);
    assert(erhai_buttons_step(&st, 0U) == ERHAI_BTN_EVENT_NONE);

    /* Both volume buttons emit ESC */
    assert(erhai_buttons_step(&st, ERHAI_BTN_VOL_BOTH) == ERHAI_BTN_EVENT_NONE);
    assert(erhai_buttons_step(&st, ERHAI_BTN_VOL_BOTH) == ERHAI_BTN_EVENT_ESC);

    printf("PASS: test_iceland_buttons_logic\n");
    return 0;
}
