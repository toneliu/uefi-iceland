/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit test for IcelandUfsWindows.h GPT matching & macos_nvram write boundary checks. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../Drivers/Opd2513UfsLogDxe/IcelandUfsWindows.h"

static void put_le64(iuw_u8 *p, iuw_u64 v) {
    for (int i = 0; i < 8; ++i) {
        p[i] = (iuw_u8)(v >> (i * 8));
    }
}

static void put_utf16(iuw_u8 *p, const char *s) {
    for (unsigned i = 0; s[i] != '\0'; ++i) {
        p[i * 2]     = (iuw_u8)s[i];
        p[i * 2 + 1] = 0U;
    }
}

static void make_entry(iuw_u8 *e, const iuw_u8 guid[16], iuw_u64 first, iuw_u64 last, const char *name) {
    memset(e, 0, 128);
    memcpy(e, guid, 16);
    put_le64(e + 32, first);
    put_le64(e + 40, last);
    put_utf16(e + 56, name);
}

int main(void) {
    static const iuw_u8 t_esp[16]   = ICELAND_GPT_TYPE_ESP;
    static const iuw_u8 t_linux[16] = ICELAND_GPT_TYPE_LINUX;
    static const iuw_u8 t_nvram[16] = ICELAND_GPT_TYPE_NVRAM;
    static const iuw_u8 t_other[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };

    iuw_u8 entries[6 * 128];
    memset(entries, 0, sizeof(entries));
    make_entry(entries + 0 * 128, t_esp,   1000, 263143, "macos_esp");
    make_entry(entries + 1 * 128, t_linux, 263144, 500000, "linux_rootfs");
    make_entry(entries + 2 * 128, t_nvram, 500001, 502048, "macos_nvram");
    /* Wrong type GUID with same name must NOT match */
    make_entry(entries + 3 * 128, t_other, 502049, 503000, "macos_esp");

    struct iceland_ufs_win_bounds w[ICELAND_WIN_COUNT];
    iuw_scan_gpt(entries, 6, 128, w);
    assert(w[ICELAND_WIN_ESP].found == 1 && w[ICELAND_WIN_ESP].invalid == 0);
    assert(w[ICELAND_WIN_ESP].first_lba == 1000 && w[ICELAND_WIN_ESP].last_lba == 263143);
    assert(w[ICELAND_WIN_LINUX_ROOTFS].found == 1 && w[ICELAND_WIN_LINUX_ROOTFS].invalid == 0);
    assert(w[ICELAND_WIN_LINUX_ROOTFS].first_lba == 263144 && w[ICELAND_WIN_LINUX_ROOTFS].last_lba == 500000);
    assert(w[ICELAND_WIN_NVRAM].found == 1 && w[ICELAND_WIN_NVRAM].invalid == 0);
    assert(w[ICELAND_WIN_NVRAM].first_lba == 500001 && w[ICELAND_WIN_NVRAM].last_lba == 502048);

    /* Duplicate valid macos_esp must mark invalid */
    make_entry(entries + 4 * 128, t_esp, 503001, 504000, "macos_esp");
    iuw_scan_gpt(entries, 6, 128, w);
    assert(w[ICELAND_WIN_ESP].invalid == 1);

    /* Write policy: only macos_nvram relative LBA 0..1 (8 KiB at 4096 B sectors) */
    assert(iuw_write_allowed(ICELAND_WIN_ESP,          0, 4096, 4096, 100) == 0);
    assert(iuw_write_allowed(ICELAND_WIN_LINUX_ROOTFS, 0, 4096, 4096, 100) == 0);
    assert(iuw_write_allowed(ICELAND_WIN_NVRAM,        0, 4096, 4096, 100) == 1);
    assert(iuw_write_allowed(ICELAND_WIN_NVRAM,        1, 4096, 4096, 100) == 1);
    assert(iuw_write_allowed(ICELAND_WIN_NVRAM,        0, 8192, 4096, 100) == 1);
    assert(iuw_write_allowed(ICELAND_WIN_NVRAM,        2, 4096, 4096, 100) == 0);
    assert(iuw_write_allowed(ICELAND_WIN_NVRAM,        1, 8192, 4096, 100) == 0);
    assert(iuw_write_allowed(ICELAND_WIN_NVRAM,        0, 2048, 4096, 100) == 0);
    assert(iuw_write_allowed(ICELAND_WIN_NVRAM,        0, 0,    4096, 100) == 0);
    assert(iuw_write_allowed(ICELAND_WIN_NVRAM,        1, 4096, 4096, 0)   == 0);

    printf("PASS: test_ufs_gpt_windows\n");
    return 0;
}
