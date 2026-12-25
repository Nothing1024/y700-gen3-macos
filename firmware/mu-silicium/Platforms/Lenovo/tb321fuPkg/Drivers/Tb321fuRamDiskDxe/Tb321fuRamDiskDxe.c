/** @file
  Publish the FAT (or UNXNFAT1 packed) initrd from Mu-Silicium FDT handoff
  as a read-only UEFI BlockIo device.

  Supports BOTH:
    - Android Boot Image v0/v2 (FAT/UNXNFAT1 at offset 0 of linux,initrd-start)
    - Android Boot Image v3/v4 (ABL concatenates vendor_boot ramdisk first,
      followed by boot.img's FAT/UNXNFAT1 payload inside linux,initrd-start..end)

  SPDX-License-Identifier: BSD-2-Clause
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/Decompress.h>

STATIC CONST EFI_GUID mEntryArgHobGuid = {
  0xDAEE82E6, 0x8090, 0x4E72, { 0xBF, 0xB9, 0x78, 0xC1, 0x3C, 0xD4, 0xE3, 0x59 }
};

STATIC
UINT64
ReadCells (
  IN CONST VOID  *Data,
  IN UINT32      Cells
  )
{
  if (Cells == 2) {
    return Fdt64ToCpu (ReadUnaligned64 (Data));
  }
  return Fdt32ToCpu (ReadUnaligned32 (Data));
}

#define RAM_BLOCK_SIZE            512
#define PACKED_HEADER_SIZE        24
#define PACKED_CHUNK_SIZE         (1024 * 1024)
#define KERNEL_EMBED_PAYLOAD_PA   0xA8301000ULL
#define KERNEL_EMBED_PAYLOAD_MAX  0x0ECFF000ULL  /* 0xA8301000..0xB7000000 */

#pragma pack(1)
typedef struct {
  VENDOR_DEVICE_PATH          Vendor;
  EFI_DEVICE_PATH_PROTOCOL    End;
} RAM_BLOCK_DEVICE_PATH;
#pragma pack()

STATIC RAM_BLOCK_DEVICE_PATH  mDevicePath = {
  {
    { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { (UINT8)sizeof (VENDOR_DEVICE_PATH), (UINT8)(sizeof (VENDOR_DEVICE_PATH) >> 8) } },
    { 0xA9C6827C, 0x1BD8, 0x410C, { 0x88, 0x5A, 0xC4, 0x65, 0x00, 0xF7, 0xD8, 0x36 } }
  },
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

STATIC UINT8                    *mRamBase;
STATIC EFI_BLOCK_IO_MEDIA       mMedia;
STATIC EFI_DECOMPRESS_PROTOCOL  *mDecompress;
STATIC UINTN                    mSourceBytes;
STATIC UINT64                   mLogicalBytes;
STATIC UINT32                   mChunkCount;
STATIC UINT8                    *mChunkCache;
STATIC VOID                     *mScratch;
STATIC UINT32                   mScratchBytes;
STATIC UINT32                   mCachedChunk = MAX_UINT32;

STATIC
BOOLEAN
IsFatBootSector (
  IN CONST UINT8  *P,
  IN UINTN        Avail
  )
{
  UINT16  BytesPerSec;

  if (Avail < 512) {
    return FALSE;
  }
  if ((P[510] != 0x55) || (P[511] != 0xAA)) {
    return FALSE;
  }
  if ((P[0] != 0xEB) && (P[0] != 0xE9)) {
    return FALSE;
  }
  BytesPerSec = ReadUnaligned16 ((CONST UINT16 *)(P + 11));
  if (BytesPerSec != 512) {
    return FALSE;
  }
  if ((CompareMem (P + 54, "FAT", 3) == 0) || (CompareMem (P + 82, "FAT", 3) == 0)) {
    return TRUE;
  }
  return FALSE;
}

STATIC
EFI_STATUS
ReadPackedChunk (
  IN UINT32  Index
  )
{
  EFI_STATUS  Status;
  UINT32      Offset;
  UINT32      Length;
  UINT32      DestinationBytes;
  UINT32      ScratchBytes;
  UINT32      Expected;

  if (Index == mCachedChunk) {
    return EFI_SUCCESS;
  }
  if (Index >= mChunkCount) {
    return EFI_INVALID_PARAMETER;
  }
  Offset = ReadUnaligned32 ((CONST UINT32 *)(mRamBase + PACKED_HEADER_SIZE + Index * 8));
  Length = ReadUnaligned32 ((CONST UINT32 *)(mRamBase + PACKED_HEADER_SIZE + Index * 8 + 4));
  if ((Offset < PACKED_HEADER_SIZE + mChunkCount * 8) || (Length < 8) ||
      ((UINT64)Offset + Length > mSourceBytes)) {
    return EFI_COMPROMISED_DATA;
  }
  Status = mDecompress->GetInfo (mDecompress, mRamBase + Offset, Length,
                               &DestinationBytes, &ScratchBytes);
  Expected = (UINT32)MIN ((UINT64)PACKED_CHUNK_SIZE, mLogicalBytes - (UINT64)Index * PACKED_CHUNK_SIZE);
  if (EFI_ERROR (Status) || (DestinationBytes != Expected)) {
    return EFI_COMPROMISED_DATA;
  }
  if (ScratchBytes > mScratchBytes) {
    if (mScratch != NULL) {
      FreePool (mScratch);
    }
    mScratch = AllocatePool (ScratchBytes);
    mScratchBytes = mScratch == NULL ? 0 : ScratchBytes;
    if (mScratch == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }
  }
  Status = mDecompress->Decompress (mDecompress, mRamBase + Offset, Length,
                                  mChunkCache, DestinationBytes, mScratch, ScratchBytes);
  if (!EFI_ERROR (Status)) {
    mCachedChunk = Index;
  }
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
RamBlockReset (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN BOOLEAN                ExtendedVerification
  )
{
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
RamBlockRead (
  IN  EFI_BLOCK_IO_PROTOCOL  *This,
  IN  UINT32                 MediaId,
  IN  EFI_LBA                Lba,
  IN  UINTN                  BufferSize,
  OUT VOID                   *Buffer
  )
{
  UINT64  Offset;

  if (MediaId != mMedia.MediaId) {
    return EFI_MEDIA_CHANGED;
  }
  if (Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if (BufferSize == 0) {
    return EFI_SUCCESS;
  }
  if ((BufferSize % RAM_BLOCK_SIZE) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }
  if ((Lba > mMedia.LastBlock) || ((BufferSize / RAM_BLOCK_SIZE) > (mMedia.LastBlock - Lba + 1))) {
    return EFI_INVALID_PARAMETER;
  }

  Offset = Lba * RAM_BLOCK_SIZE;
  if (mChunkCount == 0) {
    CopyMem (Buffer, mRamBase + Offset, BufferSize);
    return EFI_SUCCESS;
  }

  UINT8  *Out = (UINT8 *)Buffer;
  UINTN  Left = BufferSize;
  while (Left > 0) {
    UINT32      Chunk = (UINT32)(Offset / PACKED_CHUNK_SIZE);
    UINTN       InChunk = (UINTN)(Offset % PACKED_CHUNK_SIZE);
    UINTN       Take = MIN (Left, (UINTN)(PACKED_CHUNK_SIZE - InChunk));
    EFI_STATUS  Status = ReadPackedChunk (Chunk);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    CopyMem (Out, mChunkCache + InChunk, Take);
    Out    += Take;
    Offset += Take;
    Left   -= Take;
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
RamBlockWrite (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  )
{
  return EFI_WRITE_PROTECTED;
}

STATIC
EFI_STATUS
EFIAPI
RamBlockFlush (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  return EFI_SUCCESS;
}

STATIC EFI_BLOCK_IO_PROTOCOL  mBlockIo = {
  EFI_BLOCK_IO_PROTOCOL_REVISION,
  &mMedia,
  RamBlockReset,
  RamBlockRead,
  RamBlockWrite,
  RamBlockFlush
};

STATIC
VOID
PublishInitrd (
  IN CONST VOID  *Fdt
  )
{
  EFI_STATUS  Status;
  INT32       Chosen;
  CONST VOID  *StartProp;
  CONST VOID  *EndProp;
  INT32       StartLength;
  INT32       EndLength;
  UINT64      Start;
  UINT64      End;
  EFI_HANDLE  Handle;

  Chosen = FdtPathOffset (Fdt, "/chosen");
  if (Chosen < 0) {
    DEBUG ((DEBUG_ERROR, "TB321FURAMDISK: no /chosen\n"));
    return;
  }

  StartProp = FdtGetProp (Fdt, Chosen, "linux,initrd-start", &StartLength);
  EndProp   = FdtGetProp (Fdt, Chosen, "linux,initrd-end", &EndLength);
  if ((StartProp == NULL) || (EndProp == NULL) ||
      ((StartLength != 4) && (StartLength != 8)) || ((EndLength != 4) && (EndLength != 8)))
  {
    DEBUG ((DEBUG_ERROR, "TB321FURAMDISK: no initrd in /chosen\n"));
    return;
  }

  Start = ReadCells (StartProp, StartLength / 4);
  End   = ReadCells (EndProp, EndLength / 4);
  if (End <= Start) {
    DEBUG ((DEBUG_ERROR, "TB321FURAMDISK: empty initrd 0x%lx-0x%lx\n", Start, End));
    return;
  }

  UINT8  *RawBase  = (UINT8 *)(UINTN)Start;
  UINTN   RawBytes = (UINTN)(End - Start);
  UINTN   FoundOff = 0;

  /*
   * If booted via Android Boot Image v4, ABL prepends vendor_boot's ramdisk
   * before boot.img's ramdisk. If offset 0 is neither UNXNFAT1 nor a FAT BPB,
   * scan forward on 4-byte boundaries (vendor_boot ramdisk ends on page/4-byte
   * boundary) to locate the embedded FAT volume or UNXNFAT1 payload.
   */
  if (!((RawBytes >= PACKED_HEADER_SIZE) && (CompareMem (RawBase, "UNXNFAT1", 8) == 0)) &&
      !IsFatBootSector (RawBase, RawBytes))
  {
    BOOLEAN  Found = FALSE;
    for (UINTN Off = 4; Off + 512 <= RawBytes; Off += 4) {
      if ((Off + PACKED_HEADER_SIZE <= RawBytes) && (CompareMem (RawBase + Off, "UNXNFAT1", 8) == 0)) {
        FoundOff = Off;
        Found    = TRUE;
        break;
      }
      if (IsFatBootSector (RawBase + Off, RawBytes - Off)) {
        FoundOff = Off;
        Found    = TRUE;
        break;
      }
    }
    if (Found) {
      DEBUG ((DEBUG_ERROR, "TB321FURAMDISK: found v4 initrd payload at +0x%lx (PA 0x%lx)\n",
              (UINT64)FoundOff, Start + FoundOff));
      Start += FoundOff;
    } else {
      /*
       * On Android GKI v4 (TB321FU), ABL ignores boot.img's ramdisk field and
       * keeps only vendor_boot+init_boot in linux,initrd-start. Check the
       * kernel-embedded payload right after BootShim+FD at 0xA8301000.
       */
      CONST UINT8  *Embed = (CONST UINT8 *)(UINTN)KERNEL_EMBED_PAYLOAD_PA;
      if ((CompareMem (Embed, "UNXNFAT1", 8) == 0) || IsFatBootSector (Embed, 512)) {
        DEBUG ((DEBUG_ERROR, "TB321FURAMDISK: found kernel-embedded payload at PA 0x%lx\n",
                KERNEL_EMBED_PAYLOAD_PA));
        Start = KERNEL_EMBED_PAYLOAD_PA;
        End   = KERNEL_EMBED_PAYLOAD_PA + KERNEL_EMBED_PAYLOAD_MAX;
      } else {
        DEBUG ((DEBUG_ERROR, "TB321FURAMDISK: no FAT/UNXNFAT1 in initrd or 0x%lx\n",
                KERNEL_EMBED_PAYLOAD_PA));
        return;
      }
    }
  }

  mRamBase      = (UINT8 *)(UINTN)Start;
  mSourceBytes  = (UINTN)(End - Start);
  mLogicalBytes = End - Start;

  if ((mSourceBytes >= PACKED_HEADER_SIZE) && (CompareMem (mRamBase, "UNXNFAT1", 8) == 0)) {
    UINT32 ChunkSize = ReadUnaligned32 ((CONST UINT32 *)(mRamBase + 16));
    mLogicalBytes = ReadUnaligned64 ((CONST UINT64 *)(mRamBase + 8));
    mChunkCount   = ReadUnaligned32 ((CONST UINT32 *)(mRamBase + 20));
    if ((ChunkSize != PACKED_CHUNK_SIZE) || (mLogicalBytes == 0) ||
        (mLogicalBytes > 1024ULL * 1024 * 1024) || ((mLogicalBytes % RAM_BLOCK_SIZE) != 0) ||
        (mChunkCount != (mLogicalBytes + PACKED_CHUNK_SIZE - 1) / PACKED_CHUNK_SIZE) ||
        ((UINT64)PACKED_HEADER_SIZE + (UINT64)mChunkCount * 8 > mSourceBytes)) {
      DEBUG ((DEBUG_ERROR, "TB321FURAMDISK: invalid packed geometry\n"));
      return;
    }
    Status = gBS->LocateProtocol (&gEfiDecompressProtocolGuid, NULL, (VOID **)&mDecompress);
    if (EFI_ERROR (Status)) {
      return;
    }
    mChunkCache = AllocatePool (PACKED_CHUNK_SIZE);
    if (mChunkCache == NULL) {
      return;
    }
    if (EFI_ERROR (ReadPackedChunk (0))) {
      return;
    }
  } else if (IsFatBootSector (mRamBase, mSourceBytes)) {
    /* Respect exact FAT BPB total-sector count if bootconfig trails the FAT image */
    UINT16  TotSec16 = ReadUnaligned16 ((CONST UINT16 *)(mRamBase + 19));
    UINT32  TotSec32 = ReadUnaligned32 ((CONST UINT32 *)(mRamBase + 32));
    UINT64  FatBytes = (UINT64)(TotSec16 ? TotSec16 : TotSec32) * RAM_BLOCK_SIZE;
    if ((FatBytes >= 4096) && (FatBytes <= mLogicalBytes)) {
      mLogicalBytes = FatBytes;
    }
  }

  if ((mLogicalBytes % RAM_BLOCK_SIZE) != 0) {
    mLogicalBytes = (mLogicalBytes + RAM_BLOCK_SIZE - 1) / RAM_BLOCK_SIZE * RAM_BLOCK_SIZE;
  }

  mMedia.MediaId          = 1;
  mMedia.RemovableMedia   = FALSE;
  mMedia.MediaPresent     = TRUE;
  mMedia.LogicalPartition = FALSE;
  mMedia.ReadOnly         = TRUE;
  mMedia.WriteCaching     = FALSE;
  mMedia.BlockSize        = RAM_BLOCK_SIZE;
  mMedia.IoAlign          = 1;
  mMedia.LastBlock        = mLogicalBytes / RAM_BLOCK_SIZE - 1;

  Handle = NULL;
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiDevicePathProtocolGuid,
                  &mDevicePath,
                  &gEfiBlockIoProtocolGuid,
                  &mBlockIo,
                  NULL
                  );
  DEBUG ((DEBUG_ERROR, "UNIXNURAMDISK: initrd block device 0x%lx size 0x%lx %r\n",
          Start, mLogicalBytes, Status));
}

EFI_STATUS
EFIAPI
Tb321fuRamDiskDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_HOB_GUID_TYPE  *Hob;
  UINT64             Dtb;

  Hob = GetFirstGuidHob (&mEntryArgHobGuid);
  if (Hob == NULL) {
    DEBUG ((DEBUG_ERROR, "TB321FURAMDISK: no entry argument HOB\n"));
    return EFI_SUCCESS;
  }
  if (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (UINT64)) {
    return EFI_COMPROMISED_DATA;
  }

  Dtb = ReadUnaligned64 ((CONST UINT64 *)GET_GUID_HOB_DATA (Hob));
  if ((Dtb == 0) || ((Dtb & 3) != 0) || (FdtCheckHeader ((VOID *)(UINTN)Dtb) != 0)) {
    DEBUG ((DEBUG_ERROR, "TB321FURAMDISK: x0 0x%lx is not a device tree\n", Dtb));
    return EFI_SUCCESS;
  }

  PublishInitrd ((VOID *)(UINTN)Dtb);
  return EFI_SUCCESS;
}
