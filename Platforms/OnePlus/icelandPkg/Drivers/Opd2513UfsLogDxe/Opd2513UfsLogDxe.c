/** @file
  OnePlus Pad 3 Pro (OPD2513 / SM8850P) UFS 4.1 Persistent Log Writer & Auto-Return DXE.

  Hardware addresses verified from live Phase 0 capture (evidence/phase0/live.dts & iomem.txt):
    - UFSHCI (ufshc@1d84000): 0x01D84000 (size 0x3000)
    - apps-SMMU (apps-smmu@15000000): 0x15000000 (size 0x100000), UFS Stream ID = 0x60
    - LUN 0 (sda): 4096 B sectors, 124444672 total sectors
    - Owner-approved bounded log region: Partition 11 ("rawdump"), first 8 MiB:
        LOG_FIRST_LBA   = 49736
        LOG_MAX_SECTORS = 2048  (LBA 49736 .. 51783 inclusive)

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/EventGroup.h>
#include <Protocol/AdvancedLogger.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/IcelandMenuWdt.h>
#include "UfsGpt.h"
#include "IcelandUfsWindows.h"
#include <Library/AdvancedLoggerAccessLib.h>
#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

#define UFSHC_BASE          0x01D84000ULL
#define APPS_SMMU_BASE      0x15000000ULL
#define UFS_SMMU_STREAM_ID  0x0060U

#define REG_CAP             0x00
#define REG_VER             0x08
#define REG_IS              0x20
#define REG_IE              0x24
#define REG_HCS             0x30
#define REG_HCE             0x34
#define REG_UTRLBA          0x50
#define REG_UTRLBAU         0x54
#define REG_UTRLDBR         0x58
#define REG_UTRLRSR         0x60
#define REG_UICCMD          0x90
#define REG_UCMDARG1        0x94
#define REG_UCMDARG2        0x98
#define REG_UCMDARG3        0x9C
#define REG_MEM_CFG         0x300

#define HCS_DP              BIT0
#define HCS_UTRLRDY         BIT1
#define HCS_UCRDY           BIT3
#define IS_UTRCS            BIT0
#define IS_UHXS             BIT5
#define IS_UHES             BIT6
#define IS_UCCS             BIT10
#define UIC_DME_HIBER_EXIT  0x18
#define WLUN_UFS_DEVICE     0xD0U

#define UFS_SECTOR_SIZE     4096U
#define LOG_FIRST_LBA       49736ULL
#define LOG_MAX_SECTORS     2048ULL  /* 8 MiB hard upper limit inside rawdump (49736..115271) */
#define RAWDUMP_LAST_LBA    115271ULL
#define MAX_XFER_SECTORS    64U      /* 256 KiB per single SCSI READ/WRITE(10) */

#define UTRD_DIR_NONE       0U
#define UTRD_DIR_WRITE      1U
#define UTRD_DIR_READ       2U

#pragma pack(1)
typedef struct {
  CHAR8   Magic[16];       /* "OPD2513LOG01\0\0\0\0" */
  UINT32  Version;         /* 1 */
  UINT32  Stage;           /* 1 = UEFI */
  UINT32  StatusCode;      /* 0 = OK */
  UINT32  Flags;           /* bit1 = ufs_rw_ok */
  UINT64  BootSeq;
  UINT64  LogBytes;
  UINT64  PanicBytes;
  UINT64  FirstLba;
  UINT64  MaxSectors;
  CHAR8   Tag[64];
  CHAR8   UfsInfo[128];
  CHAR8   Checkpoints[UFS_SECTOR_SIZE - 264];
} OPD2513_LOG_HEADER;
#pragma pack()

STATIC UINT8   *mUtrlBuf = NULL;
STATIC UINT8   *mUcdBuf  = NULL;
STATIC UINT8   *mDataBuf = NULL;
STATIC UINT8   *mSectorBuf = NULL;
STATIC UINT8   *mChunkBuf  = NULL;
STATIC UINT64   mSavedUtrlba = 0;
STATIC UINT32   mSavedUtrlrsr = 0;
STATIC BOOLEAN  mUseOwnList = FALSE;
STATIC BOOLEAN  mGptRawdumpVerified = FALSE;
STATIC CHAR8    mUfsSummary[128];
STATIC UINT32   mCap = 0, mVer = 0, mHcs = 0;
STATIC UINT64   mTotalBlocks = 0;
STATIC UINT32   mBlockSize = 0;
STATIC EFI_EVENT mWdtTimerEvent __attribute__((unused)) = NULL;
STATIC EFI_EVENT mEbsEvent __attribute__((unused)) = NULL;
STATIC BOOLEAN   mLogWriteOk = FALSE;
STATIC BOOLEAN   mEbsRegistered = FALSE;

/* Embedded FAT payload published as read-only BlockIo when appended after SILICIUM_UEFI.fd */
#define OPD2513_PAYLOAD_COOKIE_ADDR 0xC6C00000ULL
#define OPD2513_PAYLOAD_MAGIC       0x4F50443235313350ULL /* "OPD2513P" */
#define OPD2513_BLK_SIZE            512U

#pragma pack(1)
typedef struct {
  VENDOR_DEVICE_PATH        Vendor;
  EFI_DEVICE_PATH_PROTOCOL  End;
} OPD2513_RAMDISK_DP;
#pragma pack()

STATIC OPD2513_RAMDISK_DP mPayloadDp = {
  {
    { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { (UINT8)sizeof (VENDOR_DEVICE_PATH), (UINT8)(sizeof (VENDOR_DEVICE_PATH) >> 8) } },
    { 0x4F504432, 0x2513, 0x4885, { 0xA0, 0x02, 0x50, 0x41, 0x59, 0x4C, 0x4F, 0x44 } }
  },
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

STATIC UINT8              *mPayloadBase = NULL;
STATIC EFI_BLOCK_IO_MEDIA  mPayloadMedia;

STATIC EFI_STATUS EFIAPI PayloadBlkReset (IN EFI_BLOCK_IO_PROTOCOL *This, IN BOOLEAN ExtendedVerification)
{
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI PayloadBlkRead (
  IN  EFI_BLOCK_IO_PROTOCOL  *This,
  IN  UINT32                  MediaId,
  IN  EFI_LBA                 Lba,
  IN  UINTN                   BufferSize,
  OUT VOID                   *Buffer
  )
{
  if ((Buffer == NULL) || (mPayloadBase == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  if (MediaId != mPayloadMedia.MediaId) {
    return EFI_MEDIA_CHANGED;
  }
  if (BufferSize == 0) {
    return EFI_SUCCESS;
  }
  if ((BufferSize % OPD2513_BLK_SIZE) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }
  UINT64 Blocks = BufferSize / OPD2513_BLK_SIZE;
  if ((Lba > mPayloadMedia.LastBlock) || (Blocks > mPayloadMedia.LastBlock - Lba + 1)) {
    return EFI_INVALID_PARAMETER;
  }
  CopyMem (Buffer, mPayloadBase + (Lba * OPD2513_BLK_SIZE), BufferSize);
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI PayloadBlkWrite (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                  MediaId,
  IN EFI_LBA                 Lba,
  IN UINTN                   BufferSize,
  IN VOID                   *Buffer
  )
{
  return EFI_WRITE_PROTECTED;
}

STATIC EFI_STATUS EFIAPI PayloadBlkFlush (IN EFI_BLOCK_IO_PROTOCOL *This)
{
  return EFI_SUCCESS;
}

STATIC EFI_BLOCK_IO_PROTOCOL mPayloadBlkIo = {
  EFI_BLOCK_IO_PROTOCOL_REVISION,
  &mPayloadMedia,
  PayloadBlkReset,
  PayloadBlkRead,
  PayloadBlkWrite,
  PayloadBlkFlush
};

STATIC
VOID
PublishEmbeddedPayload (
  VOID
  )
{
  UINT64      HdrAddr;
  BOOLEAN     InMappedRam;
  UINT64      Magic;
  UINT64      Size;
  EFI_HANDLE  Handle;
  EFI_STATUS  Status;

  HdrAddr = *(volatile UINT64 *)(UINTN)OPD2513_PAYLOAD_COOKIE_ADDR;
  DEBUG ((EFI_D_WARN, "OPD2513PAYLOAD: BootShim trailer addr=0x%016llx\n", HdrAddr));

  InMappedRam =
    ((HdrAddr >= 0x82800000ULL) && (HdrAddr < 0x8AA00000ULL)) ||
    ((HdrAddr >= 0xB00F0000ULL) && (HdrAddr < 0xD7800000ULL)) ||
    ((HdrAddr >= 0x8C0000000ULL) && (HdrAddr < 0xBC0000000ULL));
  if (!InMappedRam) {
    DEBUG ((EFI_D_WARN, "OPD2513PAYLOAD: trailer addr outside mapped RAM, skipping\n"));
    return;
  }

  Magic = *(CONST UINT64 *)(UINTN)HdrAddr;
  Size  = *(CONST UINT64 *)(UINTN)(HdrAddr + 8);
  DEBUG ((EFI_D_WARN, "OPD2513PAYLOAD: header magic=0x%016llx size=0x%llx\n", Magic, Size));
  if ((Magic != OPD2513_PAYLOAD_MAGIC) || (Size < OPD2513_BLK_SIZE) ||
      (Size > 512ULL * 1024 * 1024) || ((Size % OPD2513_BLK_SIZE) != 0))
  {
    return;
  }

  mPayloadBase                   = (UINT8 *)(UINTN)(HdrAddr + 16);
  mPayloadMedia.MediaId          = 1;
  mPayloadMedia.RemovableMedia   = FALSE;
  mPayloadMedia.MediaPresent     = TRUE;
  mPayloadMedia.LogicalPartition = FALSE;
  mPayloadMedia.ReadOnly         = TRUE;
  mPayloadMedia.WriteCaching     = FALSE;
  mPayloadMedia.BlockSize        = OPD2513_BLK_SIZE;
  mPayloadMedia.IoAlign          = 1;
  mPayloadMedia.LastBlock        = (Size / OPD2513_BLK_SIZE) - 1;

  Handle = NULL;
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiDevicePathProtocolGuid,
                  &mPayloadDp,
                  &gEfiBlockIoProtocolGuid,
                  &mPayloadBlkIo,
                  NULL
                  );
  DEBUG ((EFI_D_WARN, "OPD2513PAYLOAD: published BlockIo at 0x%llx (%llu MiB) -> %r\n",
          (UINT64)(UINTN)mPayloadBase, Size >> 20, Status));
}

STATIC
inline
UINT32
UfsRd (
  IN UINT32  Off
  )
{
  return MmioRead32 (UFSHC_BASE + Off);
}

STATIC
inline
VOID
UfsWr (
  IN UINT32  Off,
  IN UINT32  Val
  )
{
  MmioWrite32 (UFSHC_BASE + Off, Val);
  ArmDataMemoryBarrier ();
}

#if 0
/*
 * NOTE: On SM8850P (canoe/kaanapali) under Gunyah EL2, touching apps-smmu@15000000
 * global registers traps / resets the SoC. ABL leaves UFS DMA Stream 0x60 directly
 * usable with physical addresses, matching UniXNU-iceland (SM8850P).
 */
STATIC
inline
UINT32
SmmuRd (
  IN UINT32  Off
  )
{
  return MmioRead32 (APPS_SMMU_BASE + Off);
}

STATIC
inline
VOID
SmmuWr (
  IN UINT32  Off,
  IN UINT32  Val
  )
{
  MmioWrite32 (APPS_SMMU_BASE + Off, Val);
  ArmDataSynchronizationBarrier ();
}
#endif

STATIC
VOID
PutBe16 (
  OUT UINT8   *P,
  IN  UINT16  V
  )
{
  P[0] = (UINT8)(V >> 8);
  P[1] = (UINT8)(V & 0xFF);
}

STATIC
VOID
PutBe32 (
  OUT UINT8   *P,
  IN  UINT32  V
  )
{
  P[0] = (UINT8)(V >> 24);
  P[1] = (UINT8)(V >> 16);
  P[2] = (UINT8)(V >> 8);
  P[3] = (UINT8)(V & 0xFF);
}

STATIC
UINT32
GetBe32 (
  IN CONST UINT8  *P
  )
{
  return ((UINT32)P[0] << 24) | ((UINT32)P[1] << 16) | ((UINT32)P[2] << 8) | (UINT32)P[3];
}

STATIC
UINT64
GetBe64 (
  IN CONST UINT8  *P
  )
{
  return ((UINT64)GetBe32 (P) << 32) | (UINT64)GetBe32 (P + 4);
}

#if 0
STATIC
EFI_STATUS
EnsureUfsSmmuBypass (
  OUT CHAR8  *Summary,
  IN  UINTN  SummarySize
  )
{
  UINT32  Idr0;
  UINT32  Idr1;
  UINT32  Count;
  UINT32  Banks;
  UINT32  Pages;
  UINT32  Idx;
  UINT32  FreeSlot;
  UINT32  Smr;
  UINT32  S2cr;

  Idr0  = SmmuRd (0x20);
  Idr1  = SmmuRd (0x24);
  Count = Idr0 & 0xFFU;
  Banks = Idr1 & 0xFFU;
  Pages = 1U << (((Idr1 >> 28) & 7U) + 1U);

  if ((Count == 0) || (Count > 128U) || (Banks < 2U) || (Banks > 128U)) {
    AsciiSPrint (Summary, SummarySize, "SMMU(bad idr0=%08x idr1=%08x)", Idr0, Idr1);
    return EFI_UNSUPPORTED;
  }

  FreeSlot = 0xFFFFFFFFU;
  for (Idx = 0; Idx < Count; Idx++) {
    Smr = SmmuRd (0x800 + 4U * Idx);
    if ((Smr & 0x80000000U) == 0) {
      if (FreeSlot == 0xFFFFFFFFU) {
        FreeSlot = Idx;
      }
      continue;
    }

    UINT32 Mask = (Smr >> 16) & 0x7FFFU;
    if ((((Smr ^ UFS_SMMU_STREAM_ID) & 0xFFFFU) & ~Mask) == 0) {
      S2cr = SmmuRd (0xC00 + 4U * Idx);
      UINT32 Type = (S2cr >> 16) & 3U;
      UINT32 Bank = S2cr & 0xFFU;
      UINT32 CbOff = (Pages + Bank) * 4096U;
      UINT32 Sctlr = (Type == 0 && Bank < Banks) ? SmmuRd (CbOff) : 0xDEADU;
      AsciiSPrint (
        Summary,
        SummarySize,
        "SMMU(hit slot=%u smr=%08x s2cr=%08x type=%u cb=%u sctlr=%08x)",
        Idx, Smr, S2cr, Type, Bank, Sctlr
        );
      /* If already bypass (type==1) or translation disabled (type==0 && !(sctlr&1)), keep as-is! */
      if ((Type == 1U) || ((Type == 0U) && ((Sctlr & 1U) == 0))) {
        return EFI_SUCCESS;
      }
      /* Translation active on our stream: leave untouched unless we switch cleanly */
      return EFI_SUCCESS;
    }
  }

  /* Not matched: if a free slot and top bypass bank exist, program VA64 bypass just like ShengUfs */
  if (FreeSlot != 0xFFFFFFFFU) {
    UINT32 Bank = Banks - 1U;
    UINT32 CbOff = (Pages + Bank) * 4096U;
    if ((SmmuRd (CbOff) & 1U) == 0) {
      SmmuWr (CbOff, 0);
      SmmuWr (0x1800 + 4U * Bank, 1U);
      SmmuWr (0x1000 + 4U * Bank, 0x10000U);
      SmmuWr (0xC00 + 4U * FreeSlot, Bank);
      SmmuWr (0x800 + 4U * FreeSlot, 0x80000000U | UFS_SMMU_STREAM_ID);
      AsciiSPrint (Summary, SummarySize, "SMMU(prog slot=%u cb=%u sid=0x60)", FreeSlot, Bank);
      return EFI_SUCCESS;
    }
  }

  AsciiSPrint (Summary, SummarySize, "SMMU(unmapped idr0=%08x idr1=%08x)", Idr0, Idr1);
  return EFI_SUCCESS;
}
#endif

STATIC
VOID
UfsTryHiberExit (
  VOID
  )
{
  UINT32  Hcs;
  UINTN   Timeout;

  Hcs = UfsRd (REG_HCS);
  if ((Hcs & HCS_UCRDY) == 0) {
    return;
  }

  UfsWr (REG_IS, IS_UCCS | IS_UHXS);
  UfsWr (REG_UCMDARG1, 0);
  UfsWr (REG_UCMDARG2, 0);
  UfsWr (REG_UCMDARG3, 0);
  UfsWr (REG_UICCMD, UIC_DME_HIBER_EXIT);

  for (Timeout = 0; Timeout < 2000; Timeout++) {
    UINT32 Is = UfsRd (REG_IS);
    if ((Is & IS_UCCS) != 0) {
      UfsWr (REG_IS, IS_UCCS | IS_UHXS);
      break;
    }
    gBS->Stall (100);
  }
}

STATIC
EFI_STATUS
UfsExecScsi (
  IN     UINT8        Lun,
  IN     CONST UINT8  *Cdb,
  IN     UINTN        CdbLen,
  IN     UINT32       Dir,
  IN OUT VOID         *Data,
  IN     UINT32       DataLen,
  OUT    UINT8        *OutOcs,
  OUT    UINT8        *OutResp,
  OUT    UINT8        *OutScsiStatus
  )
{
  UINT32  *Utrd;
  UINT8   *Ucd;
  UINT8   *Upiu;
  UINT32  *Prdt;
  UINT64   UcdPa;
  UINT64   DataPa;
  UINT32   PrdtCount;
  UINT32   Remaining;
  UINT32   Offset;
  UINTN    Timeout;
  UINT8    Ocs;
  UINT8    Resp;
  UINT8    ScsiSt;

  if ((Cdb == NULL) || (CdbLen == 0) || (CdbLen > 16)) {
    return EFI_INVALID_PARAMETER;
  }

  /* HARD SAFETY GUARD: Reject ANY WRITE(10) outside owner-approved rawdump [49736..51783] */
  if (Dir == UTRD_DIR_WRITE) {
    if (!mGptRawdumpVerified || (Lun != 0) || (Cdb[0] != 0x2A)) {
      DEBUG ((EFI_D_ERROR, "OPD2513UFSLOG: BLOCKED unauthorized write op=0x%02x lun=%u\n", Cdb[0], Lun));
      return EFI_ACCESS_DENIED;
    }
    UINT32 Wlba = GetBe32 (Cdb + 2);
    UINT16 Wcnt = ((UINT16)Cdb[7] << 8) | Cdb[8];
    if ((Wcnt == 0) ||
        ((UINT64)Wlba < LOG_FIRST_LBA) ||
        ((UINT64)Wlba + (UINT64)Wcnt > LOG_FIRST_LBA + LOG_MAX_SECTORS) ||
        (DataLen != (UINT32)Wcnt * UFS_SECTOR_SIZE))
    {
      DEBUG ((EFI_D_ERROR, "OPD2513UFSLOG: BLOCKED out-of-bounds write lba=%u cnt=%u len=%u\n", Wlba, Wcnt, DataLen));
      return EFI_ACCESS_DENIED;
    }
  }

  if ((UfsRd (REG_UTRLDBR) & 1U) != 0) {
    return EFI_DEVICE_ERROR;
  }

  Utrd = (UINT32 *)mUtrlBuf;
  Ucd  = mUcdBuf;
  ZeroMem (Utrd, 32);
  ZeroMem (Ucd, 4096);

  Upiu = Ucd;
  Upiu[0] = 0x01; /* COMMAND UPIU */
  Upiu[1] = (Dir == UTRD_DIR_READ) ? 0x40 : ((Dir == UTRD_DIR_WRITE) ? 0x20 : 0x00);
  Upiu[2] = Lun;
  Upiu[3] = 0;    /* Task tag 0 */
  PutBe32 (Upiu + 12, DataLen);
  CopyMem (Upiu + 16, Cdb, CdbLen);

  PrdtCount = 0;
  if ((DataLen > 0) && (Data != NULL)) {
    Prdt      = (UINT32 *)(Ucd + 1024);
    DataPa    = (UINT64)(UINTN)Data;
    Remaining = DataLen;
    Offset    = 0;
    while (Remaining > 0 && PrdtCount < 128U) {
      UINT32 Chunk = (Remaining > UFS_SECTOR_SIZE) ? UFS_SECTOR_SIZE : Remaining;
      UINT64 Addr  = DataPa + Offset;
      Prdt[PrdtCount * 4 + 0] = (UINT32)(Addr & 0xFFFFFFFFULL);
      Prdt[PrdtCount * 4 + 1] = (UINT32)(Addr >> 32);
      Prdt[PrdtCount * 4 + 2] = 0;
      Prdt[PrdtCount * 4 + 3] = Chunk - 1U;
      Remaining -= Chunk;
      Offset    += Chunk;
      PrdtCount++;
    }
    if (Remaining != 0) {
      return EFI_BAD_BUFFER_SIZE;
    }
    if (Dir == UTRD_DIR_WRITE) {
      WriteBackDataCacheRange (Data, DataLen);
    } else {
      WriteBackInvalidateDataCacheRange (Data, DataLen);
    }
  }

  UcdPa = (UINT64)(UINTN)Ucd;
  Utrd[0] = (1U << 28) | (Dir << 25) | (1U << 24); /* Command Type = UFS Storage (1), Dir, Interrupt */
  Utrd[2] = 0x0FU;                                 /* OCS = invalid before completion */
  Utrd[4] = (UINT32)(UcdPa & 0xFFFFFFFFULL);
  Utrd[5] = (UINT32)(UcdPa >> 32);
  /* JESD223E UTRD DW6: [31:16]=RUO (512/4), [15:0]=RUL (512/4) */
  Utrd[6] = ((512U / 4U) << 16) | (512U / 4U);
  /* JESD223E UTRD DW7: [31:16]=PRDTO (1024/4), [15:0]=PRDTL (PrdtCount) */
  Utrd[7] = ((1024U / 4U) << 16) | (PrdtCount & 0xFFFFU);

  WriteBackInvalidateDataCacheRange (Ucd, 4096);
  WriteBackInvalidateDataCacheRange (Utrd, 64);
  ArmDataSynchronizationBarrier ();

  UfsWr (REG_IS, IS_UTRCS);
  UfsWr (REG_UTRLDBR, 1U);

  for (Timeout = 0; Timeout < 50000; Timeout++) {
    if ((UfsRd (REG_UTRLDBR) & 1U) == 0) {
      break;
    }
    gBS->Stall (50);
  }

  if ((UfsRd (REG_UTRLDBR) & 1U) != 0) {
    return EFI_TIMEOUT;
  }

  UfsWr (REG_IS, IS_UTRCS);
  InvalidateDataCacheRange (Utrd, 64);
  InvalidateDataCacheRange (Ucd + 512, 512);
  if ((Dir == UTRD_DIR_READ) && (Data != NULL) && (DataLen > 0)) {
    InvalidateDataCacheRange (Data, DataLen);
  }
  ArmDataSynchronizationBarrier ();

  Ocs    = (UINT8)(Utrd[2] & 0xFFU);
  Resp   = Ucd[512 + 6];
  ScsiSt = Ucd[512 + 7];
  if (OutOcs != NULL) {
    *OutOcs = Ocs;
  }
  if (OutResp != NULL) {
    *OutResp = Resp;
  }
  if (OutScsiStatus != NULL) {
    *OutScsiStatus = ScsiSt;
  }

  if ((Ocs != 0) || (Resp != 0) || (ScsiSt != 0)) {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
UfsReadBlocks (
  IN  UINT64  Lba,
  IN  UINT32  Count,
  OUT VOID    *Dst
  )
{
  UINT8       Cdb[10];
  UINT8       Ocs, Resp, Scsi;
  EFI_STATUS  Status;

  if ((Count == 0) || (Count > MAX_XFER_SECTORS)) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (Cdb, sizeof (Cdb));
  Cdb[0] = 0x28; /* READ(10) */
  PutBe32 (Cdb + 2, (UINT32)Lba);
  PutBe16 (Cdb + 7, (UINT16)Count);

  Status = UfsExecScsi (0, Cdb, sizeof (Cdb), UTRD_DIR_READ, mDataBuf, Count * UFS_SECTOR_SIZE, &Ocs, &Resp, &Scsi);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "OPD2513UFSLOG: READ10 lba=%llu cnt=%u failed %r (ocs=%x resp=%x scsi=%x)\n", Lba, Count, Status, Ocs, Resp, Scsi));
    return Status;
  }

  CopyMem (Dst, mDataBuf, Count * UFS_SECTOR_SIZE);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
UfsWriteBlocksBounded (
  IN UINT64      Lba,
  IN UINT32      Count,
  IN CONST VOID  *Src
  )
{
  UINT8       Cdb[10];
  UINT8       Ocs, Resp, Scsi;
  EFI_STATUS  Status;

  if (!mGptRawdumpVerified || (Count == 0) || (Count > MAX_XFER_SECTORS) ||
      (Lba < LOG_FIRST_LBA) || (Lba + Count > LOG_FIRST_LBA + LOG_MAX_SECTORS))
  {
    return EFI_ACCESS_DENIED;
  }

  CopyMem (mDataBuf, Src, Count * UFS_SECTOR_SIZE);
  ZeroMem (Cdb, sizeof (Cdb));
  Cdb[0] = 0x2A; /* WRITE(10) */
  Cdb[1] = 0x08; /* FUA = 1 (Force Unit Access to media) */
  PutBe32 (Cdb + 2, (UINT32)Lba);
  PutBe16 (Cdb + 7, (UINT16)Count);

  Status = UfsExecScsi (0, Cdb, sizeof (Cdb), UTRD_DIR_WRITE, mDataBuf, Count * UFS_SECTOR_SIZE, &Ocs, &Resp, &Scsi);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "OPD2513UFSLOG: WRITE10 lba=%llu cnt=%u failed %r (ocs=%x resp=%x scsi=%x)\n", Lba, Count, Status, Ocs, Resp, Scsi));
  }
  return Status;
}

STATIC
VOID
UfsSyncCache (
  VOID
  )
{
  UINT8  Cdb[10];
  UINT8  Ocs, Resp, Scsi;

  ZeroMem (Cdb, sizeof (Cdb));
  Cdb[0] = 0x35; /* SYNCHRONIZE CACHE(10) */
  (VOID)UfsExecScsi (0, Cdb, sizeof (Cdb), UTRD_DIR_NONE, NULL, 0, &Ocs, &Resp, &Scsi);
}

/* GPT partition windows published on top of the verified SM8850P UFS 4.1 engine:
 *   0: macos_esp     (read-only, ConnectController triggers DiskIoDxe + Fat.inf)
 *   1: linux_rootfs  (read-only)
 *   2: macos_nvram   (writable strictly within relative LBA 0..1 / first 8 KiB, FUA=1)
 */
#pragma pack(1)
typedef struct {
  VENDOR_DEVICE_PATH        Vendor;
  EFI_DEVICE_PATH_PROTOCOL  End;
} ICELAND_WIN_DP;
#pragma pack()

typedef struct {
  UINT32                       Index;
  EFI_LBA                      FirstLba;
  EFI_LBA                      LastLba;
  EFI_HANDLE                   Handle;
  EFI_BLOCK_IO_MEDIA           Media;
  EFI_BLOCK_IO_PROTOCOL        BlockIo;
  EFI_PARTITION_INFO_PROTOCOL  PartInfo;
  ICELAND_WIN_DP               Dp;
} ICELAND_UFS_WINDOW;

STATIC ICELAND_UFS_WINDOW mUfsWindows[ICELAND_WIN_COUNT] = {
  {
    .Index = ICELAND_WIN_ESP,
    .Dp = {
      { { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { (UINT8)sizeof (VENDOR_DEVICE_PATH), (UINT8)(sizeof (VENDOR_DEVICE_PATH) >> 8) } },
        { 0x2513e590, 0x8850, 0x4467, { 0xa6, 0x87, 0x69, 0x63, 0x65, 0x65, 0x73, 0x70 } } },
      { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
    }
  },
  {
    .Index = ICELAND_WIN_LINUX_ROOTFS,
    .Dp = {
      { { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { (UINT8)sizeof (VENDOR_DEVICE_PATH), (UINT8)(sizeof (VENDOR_DEVICE_PATH) >> 8) } },
        { 0x2513e591, 0x8850, 0x4467, { 0xa6, 0x87, 0x69, 0x63, 0x65, 0x6c, 0x6e, 0x78 } } },
      { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
    }
  },
  {
    .Index = ICELAND_WIN_NVRAM,
    .Dp = {
      { { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { (UINT8)sizeof (VENDOR_DEVICE_PATH), (UINT8)(sizeof (VENDOR_DEVICE_PATH) >> 8) } },
        { 0x2513e592, 0x8850, 0x4467, { 0xa6, 0x87, 0x69, 0x63, 0x65, 0x6e, 0x76, 0x72 } } },
      { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
    }
  }
};

STATIC
VOID
UfsAcquireOwnList (
  OUT UINT64  *SavedBa,
  OUT UINT32  *SavedRsr
  )
{
  *SavedBa  = ((UINT64)UfsRd (REG_UTRLBAU) << 32) | (UINT64)UfsRd (REG_UTRLBA);
  *SavedRsr = UfsRd (REG_UTRLRSR);
  if ((*SavedRsr & 1U) != 0U) {
    UfsWr (REG_UTRLRSR, 0);
    for (UINTN T = 0; T < 1000 && (UfsRd (REG_UTRLRSR) & 1U) != 0U; T++) {
      gBS->Stall (10);
    }
  }
  UfsWr (REG_UTRLBA, (UINT32)((UINT64)(UINTN)mUtrlBuf & 0xFFFFFFFFULL));
  UfsWr (REG_UTRLBAU, (UINT32)((UINT64)(UINTN)mUtrlBuf >> 32));
  UfsWr (REG_UTRLRSR, 1U);
  gBS->Stall (500);
}

STATIC
VOID
UfsReleaseOwnList (
  IN UINT64  SavedBa,
  IN UINT32  SavedRsr
  )
{
  UfsWr (REG_UTRLRSR, 0);
  if (SavedBa != 0ULL) {
    UfsWr (REG_UTRLBA, (UINT32)(SavedBa & 0xFFFFFFFFULL));
    UfsWr (REG_UTRLBAU, (UINT32)(SavedBa >> 32));
    if (SavedRsr != 0U) {
      UfsWr (REG_UTRLRSR, SavedRsr);
    }
  }
}

STATIC
ICELAND_UFS_WINDOW *
FindWindowByBlockIo (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  for (UINTN i = 0; i < ICELAND_WIN_COUNT; ++i) {
    if (&mUfsWindows[i].BlockIo == This) {
      return &mUfsWindows[i];
    }
  }
  return NULL;
}

STATIC
EFI_STATUS
EFIAPI
WinBlkReset (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN BOOLEAN                 ExtendedVerification
  )
{
  (VOID)This;
  (VOID)ExtendedVerification;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
WinBlkFlush (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  (VOID)This;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
WinBlkTransfer (
  IN     EFI_BLOCK_IO_PROTOCOL  *This,
  IN     UINT32                  MediaId,
  IN     EFI_LBA                 Lba,
  IN     UINTN                   BufferSize,
  IN OUT VOID                   *Buffer,
  IN     BOOLEAN                 Write
  )
{
  ICELAND_UFS_WINDOW  *Win = FindWindowByBlockIo (This);
  UINT64               SavedBa = 0;
  UINT32               SavedRsr = 0;
  EFI_STATUS           Status = EFI_SUCCESS;

  if ((Win == NULL) || (Buffer == NULL) || (mUtrlBuf == NULL) || (mDataBuf == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  if (!Win->Media.MediaPresent) {
    return EFI_NO_MEDIA;
  }
  if (MediaId != Win->Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }
  if ((BufferSize % Win->Media.BlockSize) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }
  if (BufferSize == 0) {
    return EFI_SUCCESS;
  }
  if (Write) {
    if (Win->Index != ICELAND_WIN_NVRAM) {
      return EFI_WRITE_PROTECTED;
    }
    if (!iuw_write_allowed (Win->Index, Lba, BufferSize, Win->Media.BlockSize, Win->Media.LastBlock)) {
      return EFI_ACCESS_DENIED;
    }
  }

  UINT64 Remaining = BufferSize / Win->Media.BlockSize;
  if ((Lba > Win->Media.LastBlock) || ((Remaining - 1ULL) > (Win->Media.LastBlock - Lba))) {
    return EFI_INVALID_PARAMETER;
  }

  UINT8 *Ptr = (UINT8 *)Buffer;
  EFI_TPL OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  UfsAcquireOwnList (&SavedBa, &SavedRsr);
  while (Remaining > 0ULL) {
    UINT32 Chunk = (UINT32)MIN (Remaining, (UINT64)MAX_XFER_SECTORS);
    UINT64 AbsLba = Win->FirstLba + Lba;
    if (Write) {
      UINT8 Cdb[10];
      UINT8 Ocs, Resp, Scsi;
      CopyMem (mDataBuf, Ptr, Chunk * UFS_SECTOR_SIZE);
      ZeroMem (Cdb, sizeof (Cdb));
      Cdb[0] = 0x2A; /* WRITE(10) */
      Cdb[1] = 0x08; /* FUA=1 */
      PutBe32 (Cdb + 2, (UINT32)AbsLba);
      PutBe16 (Cdb + 7, (UINT16)Chunk);
      Status = UfsExecScsi (0, Cdb, sizeof (Cdb), UTRD_DIR_WRITE, mDataBuf, Chunk * UFS_SECTOR_SIZE, &Ocs, &Resp, &Scsi);
    } else {
      Status = UfsReadBlocks (AbsLba, Chunk, Ptr);
    }
    if (EFI_ERROR (Status)) {
      break;
    }
    Remaining -= Chunk;
    Lba       += Chunk;
    Ptr       += (UINTN)Chunk * UFS_SECTOR_SIZE;
  }
  if (Write && !EFI_ERROR (Status)) {
    UfsSyncCache ();
  }
  UfsReleaseOwnList (SavedBa, SavedRsr);
  gBS->RestoreTPL (OldTpl);
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
WinBlkRead (
  IN  EFI_BLOCK_IO_PROTOCOL  *This,
  IN  UINT32                  MediaId,
  IN  EFI_LBA                 Lba,
  IN  UINTN                   BufferSize,
  OUT VOID                   *Buffer
  )
{
  return WinBlkTransfer (This, MediaId, Lba, BufferSize, Buffer, FALSE);
}

STATIC
EFI_STATUS
EFIAPI
WinBlkWrite (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                  MediaId,
  IN EFI_LBA                 Lba,
  IN UINTN                   BufferSize,
  IN VOID                   *Buffer
  )
{
  return WinBlkTransfer (This, MediaId, Lba, BufferSize, Buffer, TRUE);
}

STATIC
VOID
PublishGptWindows (
  IN UINT64  TotalBlocks,
  IN UINT32  BlockSize
  )
{
  UFS_GPT_HEADER                 Hdr;
  UINT8                         *Entries = NULL;
  struct iceland_ufs_win_bounds  Bounds[ICELAND_WIN_COUNT];
  EFI_STATUS                     Status;
  UINTN                          Active = 0;

  if ((BlockSize != UFS_SECTOR_SIZE) || (TotalBlocks < 3ULL)) {
    return;
  }
  Status = UfsReadBlocks (1, 1, mSectorBuf);
  if (EFI_ERROR (Status)) {
    return;
  }
  Status = UfsGptParseHeader (mSectorBuf, BlockSize, TotalBlocks - 1ULL, BlockSize, &Hdr);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_WARN, "OPD2513UFSWIN: GPT header check failed: %r\n", Status));
    return;
  }
  UINTN EntryBlocks = (Hdr.ArrayBytes + BlockSize - 1U) / BlockSize;
  Entries = AllocateZeroPool (EntryBlocks * BlockSize);
  if (Entries == NULL) {
    return;
  }
  for (UINTN Off = 0; Off < EntryBlocks; ) {
    UINT32 Chunk = (UINT32)MIN (EntryBlocks - Off, (UINTN)MAX_XFER_SECTORS);
    Status = UfsReadBlocks (Hdr.EntryLba + Off, Chunk, Entries + Off * BlockSize);
    if (EFI_ERROR (Status)) {
      FreePool (Entries);
      return;
    }
    Off += Chunk;
  }
  Status = UfsGptCheckEntries (Entries, Hdr.ArrayBytes, &Hdr, &Active);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_WARN, "OPD2513UFSWIN: GPT entries CRC/overlap check failed: %r\n", Status));
    FreePool (Entries);
    return;
  }
  iuw_scan_gpt (Entries, Hdr.Entries, Hdr.EntryBytes, Bounds);

  for (UINTN i = 0; i < ICELAND_WIN_COUNT; ++i) {
    if (!Bounds[i].found || Bounds[i].invalid) {
      continue;
    }
    ICELAND_UFS_WINDOW *Win = &mUfsWindows[i];
    Win->FirstLba = Bounds[i].first_lba;
    Win->LastLba  = Bounds[i].last_lba;
    Win->Media.MediaId          = (UINT32)(i + 1U);
    Win->Media.RemovableMedia   = FALSE;
    Win->Media.MediaPresent     = TRUE;
    Win->Media.LogicalPartition = TRUE;
    Win->Media.ReadOnly         = (i != ICELAND_WIN_NVRAM);
    Win->Media.WriteCaching     = FALSE;
    Win->Media.BlockSize        = BlockSize;
    Win->Media.IoAlign          = 1;
    Win->Media.LastBlock        = Win->LastLba - Win->FirstLba;

    Win->BlockIo.Revision    = EFI_BLOCK_IO_PROTOCOL_REVISION;
    Win->BlockIo.Media       = &Win->Media;
    Win->BlockIo.Reset       = WinBlkReset;
    Win->BlockIo.ReadBlocks  = WinBlkRead;
    Win->BlockIo.WriteBlocks = WinBlkWrite;
    Win->BlockIo.FlushBlocks = WinBlkFlush;

    /* Copy exact GPT entry matching this window. */
    Win->PartInfo.Revision = EFI_PARTITION_INFO_PROTOCOL_REVISION;
    Win->PartInfo.Type     = PARTITION_TYPE_GPT;
    Win->PartInfo.System   = (i == ICELAND_WIN_ESP) ? 1 : 0;
    for (UINT32 e = 0; e < Hdr.Entries; ++e) {
      CONST UINT8 *Ent = Entries + (UINTN)e * Hdr.EntryBytes;
      if ((iuw_le64 (Ent + 32) == Win->FirstLba) && (iuw_le64 (Ent + 40) == Win->LastLba)) {
        CopyMem (&Win->PartInfo.Info.Gpt, Ent, sizeof (Win->PartInfo.Info.Gpt));
        break;
      }
    }

    Win->Handle = NULL;
    Status = gBS->InstallMultipleProtocolInterfaces (
                    &Win->Handle,
                    &gEfiBlockIoProtocolGuid, &Win->BlockIo,
                    &gEfiDevicePathProtocolGuid, &Win->Dp,
                    &gEfiPartitionInfoProtocolGuid, &Win->PartInfo,
                    NULL
                    );
    DEBUG ((
      EFI_D_WARN,
      "OPD2513UFSWIN: win[%u] lba=%llu..%llu ro=%u status=%r\n",
      (UINT32)i, Win->FirstLba, Win->LastLba, (UINT32)Win->Media.ReadOnly, Status
      ));
    if (!EFI_ERROR (Status) && (i == ICELAND_WIN_ESP)) {
      gBS->ConnectController (Win->Handle, NULL, NULL, TRUE);
    }
  }
  FreePool (Entries);
}

STATIC
CHAR8 *
CollectAdvancedLog (
  OUT UINTN  *OutLen
  )
{
  ADVANCED_LOGGER_ACCESS_MESSAGE_LINE_ENTRY  Line;
  EFI_STATUS                                 Status;
  CHAR8                                      *Buf;
  CHAR8                                      *NewBuf;
  UINTN                                      Len;
  UINTN                                      Cap;
  UINTN                                      MaxLogBytes;

  Buf         = NULL;
  Len         = 0;
  Cap         = 0;
  MaxLogBytes = (UINTN)((LOG_MAX_SECTORS - 1ULL) * UFS_SECTOR_SIZE);
  ZeroMem (&Line, sizeof (Line));

  for (;;) {
    Status = AdvancedLoggerAccessLibGetNextFormattedLine (&Line);
    if ((Status == EFI_END_OF_FILE) || EFI_ERROR (Status) || (Line.MessageLen == 0)) {
      break;
    }
    if (Len + Line.MessageLen >= MaxLogBytes) {
      break;
    }
    if (Len + Line.MessageLen + 1 > Cap) {
      UINTN NewCap = MAX (Len + Line.MessageLen + 1, MAX (Cap * 2, (UINTN)16384));
      NewBuf = (Buf == NULL) ? AllocatePool (NewCap) : ReallocatePool (Cap, NewCap, Buf);
      if (NewBuf == NULL) {
        break;
      }
      Buf = NewBuf;
      Cap = NewCap;
    }
    CopyMem (Buf + Len, Line.Message, Line.MessageLen);
    Len += Line.MessageLen;
  }

  AdvancedLoggerAccessLibReset (&Line);
  *OutLen = Len;
  return Buf;
}

STATIC
BOOLEAN
CheckUtf16NameEq (
  IN CONST UINT16  *Name,
  IN CONST CHAR8   *Ascii
  )
{
  UINTN  Idx;

  for (Idx = 0; Ascii[Idx] != '\0'; Idx++) {
    if (Name[Idx] != (UINT16)(UINT8)Ascii[Idx]) {
      return FALSE;
    }
  }
  return (Name[Idx] == 0);
}

STATIC
BOOLEAN
FlushLogNow (
  IN CONST CHAR8  *Tag,
  IN BOOLEAN       UseOwnListNow
  )
{
  UINTN               LogLen = 0;
  CHAR8              *LogText;
  OPD2513_LOG_HEADER *Hdr;
  EFI_STATUS          BodySt = EFI_SUCCESS;
  EFI_STATUS          Status;
  BOOLEAN             Ok = FALSE;
  UINT64              SavedBa = 0;
  UINT32              SavedRsr = 0;

  if (!mGptRawdumpVerified || (mSectorBuf == NULL) || (mChunkBuf == NULL) || (mUtrlBuf == NULL)) {
    return FALSE;
  }

  if (UseOwnListNow) {
    SavedBa  = ((UINT64)UfsRd (REG_UTRLBAU) << 32) | (UINT64)UfsRd (REG_UTRLBA);
    SavedRsr = UfsRd (REG_UTRLRSR);
    if ((SavedRsr & 1U) != 0) {
      UfsWr (REG_UTRLRSR, 0);
      for (UINTN T = 0; T < 1000 && (UfsRd (REG_UTRLRSR) & 1U) != 0; T++) {
        gBS->Stall (10);
      }
    }
    UfsWr (REG_UTRLBA, (UINT32)((UINT64)(UINTN)mUtrlBuf & 0xFFFFFFFFULL));
    UfsWr (REG_UTRLBAU, (UINT32)((UINT64)(UINTN)mUtrlBuf >> 32));
    UfsWr (REG_UTRLRSR, 1U);
    gBS->Stall (500);
  }

  LogText = CollectAdvancedLog (&LogLen);
  Hdr     = (OPD2513_LOG_HEADER *)mSectorBuf;

  ZeroMem (Hdr, sizeof (*Hdr));
  CopyMem (Hdr->Magic, "OPD2513LOG01\0\0\0\0", 16);
  Hdr->Version    = 1;
  Hdr->Stage      = 1;
  Hdr->StatusCode = 0;
  Hdr->Flags      = BIT1;
  Hdr->BootSeq    = 1;
  Hdr->LogBytes   = (UINT64)LogLen;
  Hdr->PanicBytes = 0;
  Hdr->FirstLba   = LOG_FIRST_LBA;
  Hdr->MaxSectors = LOG_MAX_SECTORS;
  AsciiStrCpyS (Hdr->Tag, sizeof (Hdr->Tag), Tag);
  AsciiStrCpyS (Hdr->UfsInfo, sizeof (Hdr->UfsInfo), mUfsSummary);
  AsciiSPrint (
    Hdr->Checkpoints,
    sizeof (Hdr->Checkpoints),
    "stage=UEFI\ntag=%a\nufs_cap=0x%08x\nufs_ver=0x%08x\nufs_hcs=0x%08x\nufs_blocks=%llu\nsector_bytes=%u\nrawdump_verified=1\nlog_bytes=%u\n",
    Tag, mCap, mVer, mHcs, mTotalBlocks, mBlockSize, (UINT32)LogLen
    );

  if ((LogText != NULL) && (LogLen > 0)) {
    UINT64 CurLba = LOG_FIRST_LBA + 1ULL;
    UINTN  Off = 0;
    while (Off < LogLen) {
      UINTN  Take = MIN (LogLen - Off, (UINTN)(MAX_XFER_SECTORS * UFS_SECTOR_SIZE));
      UINT32 Secs = (UINT32)((Take + UFS_SECTOR_SIZE - 1U) / UFS_SECTOR_SIZE);
      if (CurLba + Secs > LOG_FIRST_LBA + LOG_MAX_SECTORS) {
        break;
      }
      ZeroMem (mChunkBuf, Secs * UFS_SECTOR_SIZE);
      CopyMem (mChunkBuf, LogText + Off, Take);
      BodySt = UfsWriteBlocksBounded (CurLba, Secs, mChunkBuf);
      if (EFI_ERROR (BodySt)) {
        break;
      }
      CurLba += Secs;
      Off    += Take;
    }
  }

  if (!EFI_ERROR (BodySt)) {
    Status = UfsWriteBlocksBounded (LOG_FIRST_LBA, 1, Hdr);
    if (!EFI_ERROR (Status)) {
      UfsSyncCache ();
      ZeroMem (mSectorBuf, UFS_SECTOR_SIZE);
      Status = UfsReadBlocks (LOG_FIRST_LBA, 1, mSectorBuf);
      if (!EFI_ERROR (Status) && (CompareMem (mSectorBuf, "OPD2513LOG01\0\0\0\0", 16) == 0)) {
        Ok = TRUE;
      }
    }
  }

  if (LogText != NULL) {
    FreePool (LogText);
  }

  if (UseOwnListNow) {
    UfsWr (REG_UTRLRSR, 0);
    if (SavedBa != 0) {
      UfsWr (REG_UTRLBA, (UINT32)(SavedBa & 0xFFFFFFFFULL));
      UfsWr (REG_UTRLBAU, (UINT32)(SavedBa >> 32));
      if (SavedRsr != 0) {
        UfsWr (REG_UTRLRSR, SavedRsr);
      }
    }
  }

  return Ok;
}

/* Qualcomm Gunyah EL2 Hardware Watchdog SMC IDs (verified in UniXNU-sheng BootResetCore.h) */
#define GH_WDT_CONTROL     0x86000005ULL
#define GH_WDT_STATUS      0x86000006ULL
#define GH_WDT_PING        0x86000007ULL
#define GH_WDT_SET_TIME    0x86000008ULL
#define GH_WDT_ENABLE      3ULL
#define GH_WDT_DISABLE     2ULL
#define GH_WDT_BITE_MS     20000ULL
#define PSCI_SYSTEM_RESET  0x84000009ULL

/* Qualcomm SMCCC v1.1 SIP atomic calls for clearing TCSR_BOOT_MISC_DETECT (live.dts: 0x01fc0000 + 0x19000) */
#define QCOM_SCM_IO_READ          0xC2000501ULL
#define QCOM_SCM_IO_WRITE         0xC2000502ULL
#define QCOM_SCM_BOOT_SET_DLOAD   0xC2000110ULL
#define QCOM_TCSR_DLOAD_ADDR      0x01FD9000ULL
#define QCOM_DLOAD_MASK           0x30ULL

/* Local single-file toggle: 0 = hand off cleanly to XNU without Gunyah WDT (OPLUS XBL routes WDT bite to 900E) */
#define OPD2513_LOCAL_WDT_TEST    0
#define OPD2513_ENABLE_GUNYAH_WDT 0

/* Fallback SM8850P APSS qcom,msm-watchdog MMIO (live.dts: qcom,wdt@17600000, 32768 Hz sleep clk) */
#define QCOM_WDT_BASE      0x17600000ULL

STATIC INT64 mHwWdtStatus = -1;

STATIC
UINT64
ReadCntPct (
  VOID
  )
{
  UINT64  Val;
  __asm__ volatile ("isb\n\tmrs %0, cntpct_el0" : "=r" (Val));
  return Val;
}

STATIC
UINT64
ReadCntFrq (
  VOID
  )
{
  UINT64  Val;
  __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (Val));
  return (Val != 0) ? Val : 19200000ULL;
}

STATIC
__attribute__((unused))
VOID
SpinDelayMs (
  IN UINT64  Ms
  )
{
  UINT64  Start = ReadCntPct ();
  UINT64  Ticks = (ReadCntFrq () / 1000ULL) * Ms;
  while ((ReadCntPct () - Start) < Ticks) {
    __asm__ volatile ("yield");
  }
}

STATIC
INT64
GunyahWdtSmcEx (
  IN  UINT64   Func,
  IN  UINT64   Arg1,
  IN  UINT64   Arg2,
  OUT UINT64  *OutX1 OPTIONAL,
  OUT UINT64  *OutX2 OPTIONAL,
  OUT UINT64  *OutX3 OPTIONAL
  )
{
  register UINT64 X0 __asm__("x0") = Func;
  register UINT64 X1 __asm__("x1") = Arg1;
  register UINT64 X2 __asm__("x2") = Arg2;
  register UINT64 X3 __asm__("x3") = 0;

  __asm__ volatile (
    "smc #0"
    : "+r" (X0), "+r" (X1), "+r" (X2), "+r" (X3)
    :
    : "memory", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
      "x12", "x13", "x14", "x15", "x16", "x17"
  );
  if (OutX1 != NULL) { *OutX1 = X1; }
  if (OutX2 != NULL) { *OutX2 = X2; }
  if (OutX3 != NULL) { *OutX3 = X3; }
  return (INT64)X0;
}

STATIC
INT64
GunyahWdtSmc (
  IN UINT64  Func,
  IN UINT64  Arg1,
  IN UINT64  Arg2
  )
{
  return GunyahWdtSmcEx (Func, Arg1, Arg2, NULL, NULL, NULL);
}

STATIC
INT64
QcomScmSmc4 (
  IN  UINT64   Func,
  IN  UINT64   Arg1,
  IN  UINT64   Arg2,
  IN  UINT64   Arg3,
  OUT UINT64  *OutX1 OPTIONAL
  )
{
  register UINT64 X0 __asm__("x0") = Func;
  register UINT64 X1 __asm__("x1") = Arg1;
  register UINT64 X2 __asm__("x2") = Arg2;
  register UINT64 X3 __asm__("x3") = Arg3;
  register UINT64 X6 __asm__("x6") = 0;

  __asm__ volatile (
    "smc #0"
    : "+r" (X0), "+r" (X1), "+r" (X2), "+r" (X3), "+r" (X6)
    :
    : "memory", "x4", "x5", "x7", "x8", "x9", "x10", "x11",
      "x12", "x13", "x14", "x15", "x16", "x17"
  );
  if (OutX1 != NULL) { *OutX1 = X1; }
  return (INT64)X0;
}

STATIC
VOID
ClearQcomDloadCookie (
  VOID
  )
{
  UINT64  Before = 0, After = 0;
  INT64   Rd0, Wr, Rd1, BootDload;

  Rd0       = QcomScmSmc4 (QCOM_SCM_IO_READ, 1ULL, QCOM_TCSR_DLOAD_ADDR, 0ULL, &Before);
  Wr        = QcomScmSmc4 (QCOM_SCM_IO_WRITE, 2ULL, QCOM_TCSR_DLOAD_ADDR, Before & ~QCOM_DLOAD_MASK, NULL);
  Rd1       = QcomScmSmc4 (QCOM_SCM_IO_READ, 1ULL, QCOM_TCSR_DLOAD_ADDR, 0ULL, &After);
  BootDload = QcomScmSmc4 (QCOM_SCM_BOOT_SET_DLOAD, 2ULL, 0ULL, 0ULL, NULL);
  DEBUG ((
    EFI_D_WARN,
    "OPD2513WDT: ClearDload 0x%llx: rd0=%lld before=0x%llx wr=%lld rd1=%lld after=0x%llx boot_dload=%lld\n",
    QCOM_TCSR_DLOAD_ADDR, Rd0, Before, Wr, Rd1, After, BootDload
    ));
}

STATIC
__attribute__((unused))
VOID
ArmHardwareWatchdogForHandoff (
  IN UINT64  TimeoutMs
  )
{
  UINT64  St0X1 = 0, St0X2 = 0, St0X3 = 0;
  UINT64  St1X1 = 0, St1X2 = 0, St1X3 = 0;
  INT64   StDis = -1, StTime = -1, StEn = -1, StPing = -1;
  INT64   St0 = -1, St1 = -1;

  ClearQcomDloadCookie ();

  if (mHwWdtStatus == 0) {
    StDis  = GunyahWdtSmc (GH_WDT_CONTROL, GH_WDT_DISABLE, 0);
    StTime = GunyahWdtSmc (GH_WDT_SET_TIME, TimeoutMs, TimeoutMs);
    StEn   = GunyahWdtSmc (GH_WDT_CONTROL, GH_WDT_ENABLE, 0);
    StPing = GunyahWdtSmc (GH_WDT_PING, 0, 0);
    St0    = GunyahWdtSmcEx (GH_WDT_STATUS, 0, 0, &St0X1, &St0X2, &St0X3);
    SpinDelayMs (500);
    St1    = GunyahWdtSmcEx (GH_WDT_STATUS, 0, 0, &St1X1, &St1X2, &St1X3);
    DEBUG ((
      EFI_D_WARN,
      "OPD2513WDT: Gunyah(%llums) dis=%lld set=%lld en=%lld ping=%lld | st0=(%lld,x1=%llx,x2=%llu,x3=%llx) st1=(%lld,x1=%llx,x2=%llu,x3=%llx)\n",
      TimeoutMs, StDis, StTime, StEn, StPing, St0, St0X1, St0X2, St0X3, St1, St1X1, St1X2, St1X3
      ));
  } else {
    DEBUG ((EFI_D_WARN, "OPD2513WDT: Gunyah SMC WDT unavailable (init status=%lld)\n", mHwWdtStatus));
  }
}

#define PSCI_CPU_OFF_ID         0x84000002ULL
#define PSCI_CPU_ON_64_ID       0xC4000003ULL
#define PSCI_AFFINITY_INFO_64   0xC4000004ULL
#define PSCI_SYSTEM_RESET_ID    0x84000009ULL

/* Dedicated 8 KiB Core-5 PSCI Guardian Watchdog window inside Low_Kernel_RAM (0x82800000..0x8AA00000) */
#define GUARDIAN_CODE_PA        0x82920000ULL
#define GUARDIAN_CTRL_PA        0x82921000ULL
#define GUARDIAN_MAGIC          0x4752444E32353133ULL /* "GRDN2513" */
#define GUARDIAN_ALIVE_MARKER   0x414C495645303521ULL /* "ALIVE05!" */
#define GUARDIAN_TIMEOUT_SEC    25ULL

typedef struct {
  volatile UINT64  Magic;
  volatile UINT64  TimeoutTicks;
  volatile UINT64  Command;
  volatile UINT64  Heartbeat;
  volatile UINT64  AliveMarker;
  volatile UINT64  StartTick;
  volatile UINT64  LastTick;
  volatile UINT64  FiredMarker;
} GUARDIAN_CTRL;

/* Assembled and objdump-verified 50-instruction position-independent ARM64 Core-5 PSCI Guardian */
STATIC CONST UINT32 mGuardianCode[] = {
  0xD5034FDFU, 0xAA0003F3U, 0xD286A421U, 0xF2A8A601U,
  0xF2C92AC1U, 0xF2E82981U, 0xF9001261U, 0xD5033FDFU,
  0xD53BE022U, 0xF9001662U, 0xF9001A62U, 0xD5033F9FU,
  0xF9400674U, 0xF9400E75U, 0x8B140056U, 0xF9400A61U,
  0xB5000241U, 0xD5033FDFU, 0xD53BE022U, 0xF9001A62U,
  0xD5033F9FU, 0xF9400E63U, 0xEB15007FU, 0x540000A0U,
  0xAA0303F5U, 0xF9400674U, 0x8B140056U, 0x14000003U,
  0xEB16005FU, 0x54000142U, 0x52880001U, 0x71000421U,
  0x54FFFFE1U, 0x17FFFFEEU, 0x52800040U, 0x72B08000U,
  0xD4000003U, 0xD503205FU, 0x17FFFFFFU, 0xD286A421U,
  0xF2A88601U, 0xF2CA48A1U, 0xF2E8C921U, 0xF9001E61U,
  0xD5033F9FU, 0x52800120U, 0x72B08000U, 0xD4000003U,
  0xD503205FU, 0x17FFFFFFU,
};

STATIC
INT64
PsciSmc4 (
  IN UINT64  Func,
  IN UINT64  Arg1,
  IN UINT64  Arg2,
  IN UINT64  Arg3
  )
{
  register UINT64 X0 __asm__("x0") = Func;
  register UINT64 X1 __asm__("x1") = Arg1;
  register UINT64 X2 __asm__("x2") = Arg2;
  register UINT64 X3 __asm__("x3") = Arg3;

  __asm__ volatile (
    "smc #0"
    : "+r" (X0), "+r" (X1), "+r" (X2), "+r" (X3)
    :
    : "memory", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
      "x12", "x13", "x14", "x15", "x16", "x17"
  );
  return (INT64)X0;
}

STATIC
BOOLEAN
ArmCore5PsciGuardian (
  IN UINT64  TimeoutSec
  )
{
  STATIC CONST UINT64  Candidates[] = { 0x500ULL, 0x400ULL, 0x300ULL, 0x200ULL, 0x100ULL };
  GUARDIAN_CTRL       *Ctrl = (GUARDIAN_CTRL *)(UINTN)GUARDIAN_CTRL_PA;
  UINT64               Freq = ReadCntFrq ();
  UINT64               TimeoutTicks = Freq * TimeoutSec;

  /* Stage Guardian code and control block into clean Low_Kernel_RAM pages and push to PoC */
  ZeroMem ((VOID *)(UINTN)GUARDIAN_CODE_PA, 4096);
  CopyMem ((VOID *)(UINTN)GUARDIAN_CODE_PA, mGuardianCode, sizeof (mGuardianCode));
  ZeroMem ((VOID *)(UINTN)GUARDIAN_CTRL_PA, 4096);
  Ctrl->Magic        = GUARDIAN_MAGIC;
  Ctrl->TimeoutTicks = TimeoutTicks;
  Ctrl->Command      = 0ULL;
  Ctrl->Heartbeat    = 0ULL;
  Ctrl->AliveMarker  = 0ULL;
  Ctrl->StartTick    = 0ULL;
  Ctrl->LastTick     = 0ULL;
  Ctrl->FiredMarker  = 0ULL;

  WriteBackDataCacheRange ((VOID *)(UINTN)GUARDIAN_CODE_PA, 4096);
  WriteBackDataCacheRange ((VOID *)(UINTN)GUARDIAN_CTRL_PA, 4096);
  InvalidateInstructionCacheRange ((VOID *)(UINTN)GUARDIAN_CODE_PA, 4096);
  __asm__ volatile ("dsb sy\n\tisb" ::: "memory");

  for (UINTN i = 0; i < (sizeof (Candidates) / sizeof (Candidates[0])); i++) {
    UINT64 Mpidr = Candidates[i];
    INT64  Aff   = PsciSmc4 (PSCI_AFFINITY_INFO_64, Mpidr, 0ULL, 0ULL);
    INT64  Ret   = PsciSmc4 (PSCI_CPU_ON_64_ID, Mpidr, GUARDIAN_CODE_PA, GUARDIAN_CTRL_PA);
    DEBUG ((
      EFI_D_WARN,
      "OPD2513GUARDIAN: try mpidr=0x%llx aff=%lld cpu_on=%lld timeout=%llus (freq=%llu)\n",
      Mpidr, Aff, Ret, TimeoutSec, Freq
      ));
    if (Ret != 0) {
      continue;
    }

    UINT64 Alive = 0, T0 = 0, T1 = 0;
    for (UINTN Poll = 0; Poll < 50; Poll++) {
      SpinDelayMs (5);
      InvalidateDataCacheRange ((VOID *)(UINTN)GUARDIAN_CTRL_PA, 128);
      __asm__ volatile ("dsb sy" ::: "memory");
      Alive = Ctrl->AliveMarker;
      T0    = Ctrl->StartTick;
      T1    = Ctrl->LastTick;
      if ((Alive == GUARDIAN_ALIVE_MARKER) && (T1 > T0)) {
        DEBUG ((
          EFI_D_WARN,
          "OPD2513GUARDIAN: ARMED & VERIFIED! mpidr=0x%llx alive=0x%016llx t0=%llu t1=%llu dt=%llu\n",
          Mpidr, Alive, T0, T1, (T1 - T0)
          ));
        return TRUE;
      }
    }
    DEBUG ((
      EFI_D_ERROR,
      "OPD2513GUARDIAN: mpidr=0x%llx did not verify (alive=0x%016llx t0=%llu t1=%llu)\n",
      Mpidr, Alive, T0, T1
      ));
  }

  return FALSE;
}

STATIC
EFI_STATUS
EFIAPI
MenuWdtCancelBdsTimer (
  VOID
  )
{
  if (mWdtTimerEvent != NULL) {
    (VOID)gBS->SetTimer (mWdtTimerEvent, TimerCancel, 0);
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
MenuWdtKickGunyah (
  VOID
  )
{
  if (mHwWdtStatus == 0) {
    (VOID)GunyahWdtSmc (GH_WDT_PING, 0, 0);
  }
  return EFI_SUCCESS;
}

STATIC ICELAND_MENU_WDT_PROTOCOL mMenuWdtProtocol = {
  ICELAND_MENU_WDT_REVISION,
  MenuWdtCancelBdsTimer,
  MenuWdtKickGunyah
};

STATIC
__attribute__((unused))
VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  BOOLEAN  GuardianOk;

  if (mWdtTimerEvent != NULL) {
    gBS->SetTimer (mWdtTimerEvent, TimerCancel, 0);
  }
  DEBUG ((
    EFI_D_WARN,
    "OPD2513UFSLOG: ExitBootServices -> arming %llus Core-5 PSCI Guardian watchdog (ZERO 900E)!\n",
    GUARDIAN_TIMEOUT_SEC
    ));
  GuardianOk = ArmCore5PsciGuardian (GUARDIAN_TIMEOUT_SEC);
  if (!GuardianOk) {
    DEBUG ((EFI_D_ERROR, "OPD2513GUARDIAN: SAFETY GATE! Guardian failed to arm -> refusing XNU entry and resetting to Android!\n"));
    if (mLogWriteOk) {
      (VOID)FlushLogNow ("uefi-guard-fail", TRUE);
    }
    (VOID)PsciSmc4 (PSCI_SYSTEM_RESET_ID, 0ULL, 0ULL, 0ULL);
    for (;;) { __asm__ volatile ("wfe"); }
  }
  if (mLogWriteOk) {
    (VOID)FlushLogNow ("uefi-ebs-v7", TRUE);
  }
}

STATIC
__attribute__((unused))
VOID
EFIAPI
OnBdsWatchdogTimeout (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  DEBUG ((EFI_D_WARN, "OPD2513UFSLOG: BDS 25s watchdog fired -> flushing log and resetting to Android!\n"));
  (VOID)FlushLogNow ("uefi-bds-wdt", TRUE);
  gBS->Stall (500000);
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
}

EFI_STATUS
EFIAPI
Opd2513UfsLogEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  UINT32      Cap, Ver, Hcs, Hce, Utrlrsr, McqCfg;
  UINT64      Utrlba;
  CHAR8       SmmuSummary[96];
  UINT8       Cdb[16];
  UINT8       Ocs, Resp, Scsi;
  EFI_STATUS  Status;
  UINT64      TotalBlocks;
  UINT32      BlockSize;
  BOOLEAN     WriteOk;

  /* Probe Qualcomm Gunyah EL2 Hardware Watchdog SMC availability */
  mHwWdtStatus = GunyahWdtSmc (GH_WDT_STATUS, 0, 0);
  DEBUG ((EFI_D_WARN, "OPD2513WDT: Gunyah SMC WDT status=%lld\n", mHwWdtStatus));

  /* Export watchdog coordination protocol so the interactive boot menu can cancel the 25s BDS timer and kick WDT */
  (VOID)gBS->InstallMultipleProtocolInterfaces (
               &ImageHandle,
               &gIcelandMenuWdtProtocolGuid,
               &mMenuWdtProtocol,
               NULL
               );

#if !(defined(OPD2513_GUARDIAN_SELFTEST) && (OPD2513_GUARDIAN_SELFTEST == 1)) && \
    !(defined(OPD2513_UFS_AUTOREBOOT) && (OPD2513_UFS_AUTOREBOOT == 1))
  /* Register the ExitBootServices Guardian callback unconditionally BEFORE optional UFS probing (uefi-iceland#1). */
  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  OnExitBootServices,
                  NULL,
                  &gEfiEventExitBootServicesGuid,
                  &mEbsEvent
                  );
  mEbsRegistered = !EFI_ERROR (Status);
  if (!mEbsRegistered) {
    DEBUG ((EFI_D_ERROR, "OPD2513GUARDIAN: Failed to register ExitBootServices event: %r\n", Status));
  }
#endif

  /* Publish optional embedded FAT payload appended after SILICIUM_UEFI.fd (Android 16 v4 ABL) */
  PublishEmbeddedPayload ();

  Cap     = UfsRd (REG_CAP);
  Ver     = UfsRd (REG_VER);
  Hcs     = UfsRd (REG_HCS);
  Hce     = UfsRd (REG_HCE);
  Utrlba  = ((UINT64)UfsRd (REG_UTRLBAU) << 32) | (UINT64)UfsRd (REG_UTRLBA);
  Utrlrsr = UfsRd (REG_UTRLRSR);
  McqCfg  = (Ver >= 0x400U) ? UfsRd (REG_MEM_CFG) : 0U;

  DEBUG ((
    EFI_D_WARN,
    "OPD2513UFSLOG: CAP=%08x VER=%08x HCS=%08x HCE=%08x UTRLBA=%016llx RSR=%x MCQ=%08x\n",
    Cap, Ver, Hcs, Hce, Utrlba, Utrlrsr, McqCfg
    ));

  AsciiSPrint (SmmuSummary, sizeof (SmmuSummary), "SMMU(bypass-by-ABL)");

  if (((Hce & 1U) == 0) || ((Hcs & HCS_DP) == 0)) {
    DEBUG ((EFI_D_ERROR, "OPD2513UFSLOG: UFS host not enabled or device not present (HCE=%x HCS=%x)\n", Hce, Hcs));
    return EFI_SUCCESS;
  }

  if ((McqCfg & 1U) != 0) {
    DEBUG ((EFI_D_ERROR, "OPD2513UFSLOG: UFS MCQ mode active (MEM_CFG=%08x), skipping legacy doorbell\n", McqCfg));
    return EFI_SUCCESS;
  }

  /* Allocate 4 KiB-aligned DMA structures in DXE memory */
  mUtrlBuf   = AllocatePages (1);
  mUcdBuf    = AllocatePages (1);
  mDataBuf   = AllocatePages (MAX_XFER_SECTORS);
  mSectorBuf = AllocatePages (1);
  mChunkBuf  = AllocateZeroPool (MAX_XFER_SECTORS * UFS_SECTOR_SIZE);
  if ((mUtrlBuf == NULL) || (mUcdBuf == NULL) || (mDataBuf == NULL) || (mSectorBuf == NULL) || (mChunkBuf == NULL)) {
    DEBUG ((EFI_D_ERROR, "OPD2513UFSLOG: DMA buffer allocation failed\n"));
    return EFI_SUCCESS;
  }

  /* Program our own 1-slot UTRL list cleanly (saving ABL's registers) */
  mSavedUtrlba  = Utrlba;
  mSavedUtrlrsr = Utrlrsr;
  mUseOwnList   = TRUE;

  if (Utrlrsr != 0) {
    UfsWr (REG_UTRLRSR, 0);
    for (UINTN T = 0; T < 1000 && (UfsRd (REG_UTRLRSR) & 1U) != 0; T++) {
      gBS->Stall (10);
    }
  }
  UfsWr (REG_UTRLBA, (UINT32)((UINT64)(UINTN)mUtrlBuf & 0xFFFFFFFFULL));
  UfsWr (REG_UTRLBAU, (UINT32)((UINT64)(UINTN)mUtrlBuf >> 32));
  UfsWr (REG_UTRLRSR, 1U);
  gBS->Stall (500);

  /* Stage 2: Wake link if asleep (HIBERN8 + START STOP UNIT ACTIVE to W-LU 0xD0), then TEST UNIT READY */
  UINT32 InitIs = UfsRd (REG_IS);
  if (((InitIs & IS_UHES) != 0) && ((InitIs & IS_UHXS) == 0)) {
    DEBUG ((EFI_D_WARN, "OPD2513UFSLOG: Link in HIBERN8 (IS=%08x), waking...\n", InitIs));
    UfsTryHiberExit ();
    gBS->Stall (2000);
    ZeroMem (Cdb, sizeof (Cdb));
    Cdb[0] = 0x1B; /* START STOP UNIT */
    Cdb[4] = 0x10; /* POWER CONDITION = ACTIVE (1 << 4) */
    for (UINTN Try = 0; Try < 3; Try++) {
      Status = UfsExecScsi (WLUN_UFS_DEVICE, Cdb, 6, UTRD_DIR_NONE, NULL, 0, &Ocs, &Resp, &Scsi);
      if (!EFI_ERROR (Status)) {
        break;
      }
      gBS->Stall (10000);
    }
    DEBUG ((EFI_D_WARN, "OPD2513UFSLOG: SSU(0xD0) status=%r (ocs=%x resp=%x scsi=%x)\n", Status, Ocs, Resp, Scsi));
  }

  ZeroMem (Cdb, sizeof (Cdb));
  Cdb[0] = 0x00; /* TEST UNIT READY */
  Status = UfsExecScsi (0, Cdb, 6, UTRD_DIR_NONE, NULL, 0, &Ocs, &Resp, &Scsi);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_WARN, "OPD2513UFSLOG: TUR #1 %r (ocs=%x resp=%x scsi=%x), trying wake sequence\n", Status, Ocs, Resp, Scsi));
    UfsTryHiberExit ();
    gBS->Stall (2000);
    ZeroMem (Cdb, sizeof (Cdb));
    Cdb[0] = 0x1B;
    Cdb[4] = 0x10;
    (VOID)UfsExecScsi (WLUN_UFS_DEVICE, Cdb, 6, UTRD_DIR_NONE, NULL, 0, &Ocs, &Resp, &Scsi);
    ZeroMem (Cdb, sizeof (Cdb));
    Cdb[0] = 0x00;
    for (UINTN Try = 0; Try < 5; Try++) {
      gBS->Stall (20000);
      Status = UfsExecScsi (0, Cdb, 6, UTRD_DIR_NONE, NULL, 0, &Ocs, &Resp, &Scsi);
      if (!EFI_ERROR (Status)) {
        break;
      }
    }
  }
  DEBUG ((EFI_D_WARN, "OPD2513UFSLOG: TUR status=%r (ocs=%x resp=%x scsi=%x)\n", Status, Ocs, Resp, Scsi));

  /* INQUIRY (36 bytes) */
  ZeroMem (Cdb, sizeof (Cdb));
  Cdb[0] = 0x12;
  Cdb[4] = 36;
  ZeroMem (mDataBuf, 64);
  Status = UfsExecScsi (0, Cdb, 6, UTRD_DIR_READ, mDataBuf, 36, &Ocs, &Resp, &Scsi);
  CHAR8 Vendor[9], Product[17];
  ZeroMem (Vendor, sizeof (Vendor));
  ZeroMem (Product, sizeof (Product));
  if (!EFI_ERROR (Status)) {
    CopyMem (Vendor, mDataBuf + 8, 8);
    CopyMem (Product, mDataBuf + 16, 16);
    DEBUG ((EFI_D_WARN, "OPD2513UFSLOG: INQUIRY vendor=[%a] product=[%a]\n", Vendor, Product));
  }

  /* READ CAPACITY(16) */
  TotalBlocks = 0;
  BlockSize   = 0;
  ZeroMem (Cdb, sizeof (Cdb));
  Cdb[0] = 0x9E; /* SERVICE ACTION IN (16) */
  Cdb[1] = 0x10; /* READ CAPACITY (16) */
  PutBe32 (Cdb + 10, 32);
  ZeroMem (mDataBuf, 64);
  Status = UfsExecScsi (0, Cdb, 16, UTRD_DIR_READ, mDataBuf, 32, &Ocs, &Resp, &Scsi);
  if (!EFI_ERROR (Status)) {
    TotalBlocks = GetBe64 (mDataBuf) + 1ULL;
    BlockSize   = GetBe32 (mDataBuf + 8);
    DEBUG ((EFI_D_WARN, "OPD2513UFSLOG: CAP16 blocks=%llu sector=%u\n", TotalBlocks, BlockSize));
  }

  /* Stage 3: Verify GPT header at LBA 1 and rawdump entry at LBA 2 */
  mGptRawdumpVerified = FALSE;
  if ((BlockSize == UFS_SECTOR_SIZE) && (TotalBlocks > RAWDUMP_LAST_LBA)) {
    Status = UfsReadBlocks (1, 1, mSectorBuf);
    if (!EFI_ERROR (Status) && (CompareMem (mSectorBuf, "EFI PART", 8) == 0)) {
      Status = UfsReadBlocks (2, 1, mSectorBuf);
      if (!EFI_ERROR (Status)) {
        /* Partition 11 is index 10 (entry size 128 bytes) */
        UINT8   *Ent      = mSectorBuf + (10 * 128);
        UINT64   FirstLba = *(UINT64 *)(Ent + 32);
        UINT64   LastLba  = *(UINT64 *)(Ent + 40);
        UINT16  *Name16   = (UINT16 *)(Ent + 56);
        DEBUG ((EFI_D_WARN, "OPD2513UFSLOG: GPT[11] first=%llu last=%llu rawdump=%u\n", FirstLba, LastLba, CheckUtf16NameEq (Name16, "rawdump")));
        if ((FirstLba == LOG_FIRST_LBA) && (LastLba == RAWDUMP_LAST_LBA) && CheckUtf16NameEq (Name16, "rawdump")) {
          mGptRawdumpVerified = TRUE;
        }
      }
    }
  }

  /* Stage 3b: Publish macos_esp (RO), linux_rootfs (RO), and macos_nvram (RW first 8 KiB) if present in CRC-verified GPT */
  PublishGptWindows (TotalBlocks, BlockSize);

  mCap         = Cap;
  mVer         = Ver;
  mHcs         = Hcs;
  mTotalBlocks = TotalBlocks;
  mBlockSize   = BlockSize;
  AsciiSPrint (
    mUfsSummary,
    sizeof (mUfsSummary),
    "VER=%08x CAP=%08x %a/%a blk=%llu*%u %a",
    Ver, Cap, Vendor, Product, TotalBlocks, BlockSize, SmmuSummary
    );

  /* Stage 4: Bounded write of OPD2513LOG01 header + full AdvancedLogger log into rawdump LBA 49736.. */
  WriteOk = FALSE;
  if (mGptRawdumpVerified) {
    WriteOk = FlushLogNow ("uefi-ufs-v3", FALSE);
    if (WriteOk) {
      DEBUG ((EFI_D_WARN, "OPD2513UFSLOG: PASS! Persisted DXE log to rawdump LBA %llu!\n", LOG_FIRST_LBA));
    }
  } else {
    DEBUG ((EFI_D_ERROR, "OPD2513UFSLOG: GPT/rawdump verification failed; refusing any UFS write.\n"));
  }
  mLogWriteOk = WriteOk;

  /* Restore ABL UTRLBA before continuing or resetting */
  if (mUseOwnList) {
    UfsWr (REG_UTRLRSR, 0);
    if (mSavedUtrlba != 0) {
      UfsWr (REG_UTRLBA, (UINT32)(mSavedUtrlba & 0xFFFFFFFFULL));
      UfsWr (REG_UTRLBAU, (UINT32)(mSavedUtrlba >> 32));
      if (mSavedUtrlrsr != 0) {
        UfsWr (REG_UTRLRSR, mSavedUtrlrsr);
      }
    }
  }

#if defined(OPD2513_GUARDIAN_SELFTEST) && (OPD2513_GUARDIAN_SELFTEST == 1)
  {
    BOOLEAN  GuardianOk;
    DEBUG ((EFI_D_WARN, "OPD2513GUARDIAN: [SELFTEST] Arming 4s Core-5 PSCI Guardian, then freezing Core 0 (DAIF=0xf) for 12s!\n"));
    GuardianOk = ArmCore5PsciGuardian (4ULL);
    if (WriteOk) {
      (VOID)FlushLogNow (GuardianOk ? "uefi-guard-ok" : "uefi-guard-fail", TRUE);
    }
    if (GuardianOk) {
      /* Simulate total Core-0 freeze with all interrupts masked; Core 5 MUST reset at ~4s (well before 12s fallback) */
      __asm__ volatile ("msr daifset, #0xf" ::: "memory");
      SpinDelayMs (12000ULL);
      /* Should NEVER reach here if Core 5 fired at 4s */
      DEBUG ((EFI_D_ERROR, "OPD2513GUARDIAN: [SELFTEST] 12s elapsed without Core-5 reset -> Core-0 fallback PSCI reset!\n"));
      if (WriteOk) {
        (VOID)FlushLogNow ("uefi-guard-miss", TRUE);
      }
    }
    (VOID)PsciSmc4 (PSCI_SYSTEM_RESET_ID, 0ULL, 0ULL, 0ULL);
    for (;;) { __asm__ volatile ("wfe"); }
  }
#elif defined(OPD2513_UFS_AUTOREBOOT) && (OPD2513_UFS_AUTOREBOOT == 1)
  if (WriteOk) {
    DEBUG ((EFI_D_WARN, "OPD2513UFSLOG: Auto-rebooting back to Android (_b) in 2s...\n"));
    gBS->Stall (2000000);
    gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  }
#else
  /* Schedule the 25s BDS fallback watchdog only when both log flushing and ExitBootServices cancellation are available. */
  if (mLogWriteOk && mEbsRegistered) {
    if (!EFI_ERROR (gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnBdsWatchdogTimeout, NULL, &mWdtTimerEvent))) {
      /* 25 seconds (in 100ns ticks) fallback watchdog if BDS/DarwinBoot stalls before ExitBootServices */
      (VOID)gBS->SetTimer (mWdtTimerEvent, TimerRelative, 250000000ULL);
    }
  }
#endif

  return EFI_SUCCESS;
}
