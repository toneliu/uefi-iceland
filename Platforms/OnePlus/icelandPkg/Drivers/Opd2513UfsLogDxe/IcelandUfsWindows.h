/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure GPT window matching and write-boundary policy for OPD2513 UFS 4.1.
 * Shared by Opd2513UfsLogDxe and host unit tests.
 */
#ifndef ICELAND_UFS_WINDOWS_H_
#define ICELAND_UFS_WINDOWS_H_

#ifdef __UINT8_TYPE__
typedef __UINT8_TYPE__   iuw_u8;
typedef __UINT16_TYPE__  iuw_u16;
typedef __UINT32_TYPE__  iuw_u32;
typedef __UINT64_TYPE__  iuw_u64;
#else
typedef unsigned char       iuw_u8;
typedef unsigned short      iuw_u16;
typedef unsigned int        iuw_u32;
typedef unsigned long long  iuw_u64;
#endif

#define ICELAND_WIN_ESP           0U
#define ICELAND_WIN_LINUX_ROOTFS  1U
#define ICELAND_WIN_NVRAM         2U
#define ICELAND_WIN_COUNT         3U

#define ICELAND_ESP_NAME          "macos_esp"
#define ICELAND_LINUX_ROOTFS_NAME "linux_rootfs"
#define ICELAND_NVRAM_NAME        "macos_nvram"

/* Only the first 8 KiB (two 4 KiB boot_guard slots) of macos_nvram are writable. */
#define ICELAND_NVRAM_WRITABLE_BYTES  8192ULL

/* GPT Type GUIDs in on-disk little-endian byte order. */
#define ICELAND_GPT_TYPE_ESP \
  { 0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11, 0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b }
#define ICELAND_GPT_TYPE_LINUX \
  { 0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47, 0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4 }
#define ICELAND_GPT_TYPE_NVRAM \
  { 0xa9, 0x56, 0x00, 0x7e, 0xbc, 0xc6, 0x77, 0x4a, 0xbd, 0xba, 0xd5, 0x53, 0x5f, 0x1c, 0x82, 0x7b }

struct iceland_ufs_win_bounds {
  iuw_u64 first_lba;
  iuw_u64 last_lba;
  int     found;
  int     invalid;
};

static inline iuw_u64 iuw_le64(const iuw_u8 *p) {
  return (iuw_u64)p[0]
       | ((iuw_u64)p[1] << 8)
       | ((iuw_u64)p[2] << 16)
       | ((iuw_u64)p[3] << 24)
       | ((iuw_u64)p[4] << 32)
       | ((iuw_u64)p[5] << 40)
       | ((iuw_u64)p[6] << 48)
       | ((iuw_u64)p[7] << 56);
}

static inline int iuw_mem_eq(const iuw_u8 *a, const iuw_u8 *b, unsigned n) {
  for (unsigned i = 0U; i < n; ++i) {
    if (a[i] != b[i]) {
      return 0;
    }
  }
  return 1;
}

static inline int iuw_name_eq(const iuw_u8 *name_utf16le, const char *ascii) {
  unsigned i = 0U;
  while (ascii[i] != '\0' && i < 36U) {
    iuw_u16 ch = (iuw_u16)name_utf16le[i * 2U] | ((iuw_u16)name_utf16le[i * 2U + 1U] << 8);
    if (ch != (iuw_u16)(iuw_u8)ascii[i]) {
      return 0;
    }
    ++i;
  }
  if (ascii[i] != '\0') {
    return 0;
  }
  if (i == 36U) {
    return 1;
  }
  return name_utf16le[i * 2U] == 0U && name_utf16le[i * 2U + 1U] == 0U;
}

static inline void iuw_record(struct iceland_ufs_win_bounds *w, const iuw_u8 *entry) {
  iuw_u64 first = iuw_le64(entry + 32);
  iuw_u64 last  = iuw_le64(entry + 40);
  if (w->found || first == 0ULL || last < first || last > 0xFFFFFFFFULL) {
    w->invalid = 1;
    return;
  }
  w->first_lba = first;
  w->last_lba  = last;
  w->found     = 1;
}

/* Scan a CRC-verified GPT entry array for macos_esp, linux_rootfs, and macos_nvram. */
static inline void iuw_scan_gpt(
  const iuw_u8 *entries,
  iuw_u32       entry_count,
  iuw_u32       entry_bytes,
  struct iceland_ufs_win_bounds out[ICELAND_WIN_COUNT]
) {
  static const iuw_u8 type_esp[16]   = ICELAND_GPT_TYPE_ESP;
  static const iuw_u8 type_linux[16] = ICELAND_GPT_TYPE_LINUX;
  static const iuw_u8 type_nvram[16] = ICELAND_GPT_TYPE_NVRAM;

  for (unsigned i = 0U; i < ICELAND_WIN_COUNT; ++i) {
    out[i].first_lba = 0ULL;
    out[i].last_lba  = 0ULL;
    out[i].found     = 0;
    out[i].invalid   = 0;
  }
  if (!entries || entry_bytes < 128U) {
    return;
  }
  for (iuw_u32 i = 0U; i < entry_count; ++i) {
    const iuw_u8 *e = entries + (iuw_u64)i * entry_bytes;
    if (iuw_mem_eq(e, type_esp, 16U) && iuw_name_eq(e + 56, ICELAND_ESP_NAME)) {
      iuw_record(&out[ICELAND_WIN_ESP], e);
    } else if (iuw_mem_eq(e, type_linux, 16U) && iuw_name_eq(e + 56, ICELAND_LINUX_ROOTFS_NAME)) {
      iuw_record(&out[ICELAND_WIN_LINUX_ROOTFS], e);
    } else if (iuw_mem_eq(e, type_nvram, 16U) && iuw_name_eq(e + 56, ICELAND_NVRAM_NAME)) {
      iuw_record(&out[ICELAND_WIN_NVRAM], e);
    }
  }
}

/* Check whether a BlockIo write to window `win_idx` is permitted.
 * Only macos_nvram relative LBA 0..1 (first 8 KiB) may ever be written.
 */
static inline int iuw_write_allowed(
  unsigned win_idx,
  iuw_u64  rel_lba,
  iuw_u64  bytes,
  iuw_u32  block_bytes,
  iuw_u64  part_last_rel_lba
) {
  if (win_idx != ICELAND_WIN_NVRAM || block_bytes == 0U || bytes == 0ULL) {
    return 0;
  }
  if ((bytes % block_bytes) != 0ULL) {
    return 0;
  }
  if ((ICELAND_NVRAM_WRITABLE_BYTES % block_bytes) != 0ULL) {
    return 0;
  }
  iuw_u64 max_blocks = ICELAND_NVRAM_WRITABLE_BYTES / block_bytes;
  iuw_u64 blocks     = bytes / block_bytes;
  if (rel_lba > part_last_rel_lba || (blocks - 1ULL) > (part_last_rel_lba - rel_lba)) {
    return 0;
  }
  if (rel_lba >= max_blocks || blocks > (max_blocks - rel_lba)) {
    return 0;
  }
  return 1;
}

#endif /* ICELAND_UFS_WINDOWS_H_ */
