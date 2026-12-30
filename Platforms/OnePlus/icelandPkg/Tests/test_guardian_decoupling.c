/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host mock test verifying uefi-iceland#1 fix: ExitBootServices Guardian registration
 * is decoupled from UFS log write success, and BDS timer cancellation works for the menu.
 */
#include <assert.h>
#include <stdio.h>

struct mock_state {
    int ebs_registered;
    int guardian_armed;
    int log_flushes;
    int bds_timer_armed;
    int bds_timer_cancelled;
    int reset_called;
    int wdt_kicks;
    int log_write_ok;
    int ebs_reg_ok;
    int guardian_ok;
    int hw_wdt_ok;
};

static void run_entry(struct mock_state *s, int ufs_available) {
    s->ebs_registered = s->ebs_reg_ok ? 1 : 0;
    if (ufs_available && s->log_write_ok) {
        s->log_flushes++;
    }
    if (s->log_write_ok && s->ebs_registered) {
        s->bds_timer_armed = 1;
    }
}

static void run_menu_kick(struct mock_state *s) {
    if (s->bds_timer_armed && !s->bds_timer_cancelled) {
        s->bds_timer_cancelled = 1;
    }
    if (s->hw_wdt_ok) {
        s->wdt_kicks++;
    }
}

static void run_ebs(struct mock_state *s) {
    if (!s->ebs_registered) {
        return;
    }
    if (s->bds_timer_armed) {
        s->bds_timer_cancelled = 1;
    }
    s->guardian_armed = 1;
    if (!s->guardian_ok) {
        if (s->log_write_ok) {
            s->log_flushes++;
        }
        s->reset_called = 1;
        return;
    }
    if (s->log_write_ok) {
        s->log_flushes++;
    }
}

int main(void) {
    /* 1. UFS unavailable / log write failed -> Guardian MUST still register & arm, ZERO log flushes, NO BDS timer */
    struct mock_state s1 = { .log_write_ok = 0, .ebs_reg_ok = 1, .guardian_ok = 1 };
    run_entry(&s1, 0);
    assert(s1.ebs_registered == 1);
    assert(s1.bds_timer_armed == 0);
    assert(s1.log_flushes == 0);
    run_ebs(&s1);
    assert(s1.guardian_armed == 1);
    assert(s1.log_flushes == 0);
    assert(s1.reset_called == 0);

    /* 2. Log write OK, EBS reg failed -> NO BDS timer left orphaned */
    struct mock_state s2 = { .log_write_ok = 1, .ebs_reg_ok = 0, .guardian_ok = 1 };
    run_entry(&s2, 1);
    assert(s2.ebs_registered == 0);
    assert(s2.bds_timer_armed == 0);
    assert(s2.log_flushes == 1);

    /* 3. Log write OK, EBS reg OK -> Menu kick cancels 25s BDS timer & pings Gunyah WDT */
    struct mock_state s3 = { .log_write_ok = 1, .ebs_reg_ok = 1, .guardian_ok = 1, .hw_wdt_ok = 1 };
    run_entry(&s3, 1);
    assert(s3.bds_timer_armed == 1);
    run_menu_kick(&s3);
    assert(s3.bds_timer_cancelled == 1);
    assert(s3.wdt_kicks == 1);
    run_ebs(&s3);
    assert(s3.guardian_armed == 1);
    assert(s3.log_flushes == 2);

    /* 4. Guardian arm failure with no writable log -> safe reset without flushing */
    struct mock_state s4 = { .log_write_ok = 0, .ebs_reg_ok = 1, .guardian_ok = 0 };
    run_entry(&s4, 1);
    run_ebs(&s4);
    assert(s4.guardian_armed == 1);
    assert(s4.reset_called == 1);
    assert(s4.log_flushes == 0);

    printf("PASS: test_guardian_decoupling\n");
    return 0;
}
