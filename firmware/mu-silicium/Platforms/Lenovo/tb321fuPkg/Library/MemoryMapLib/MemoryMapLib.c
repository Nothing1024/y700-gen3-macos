// SPDX-License-Identifier: BSD-3-Clause
// Lenovo Legion Y700 Gen 3 (TB321FU / SM8650P / 16GB) real hardware memory map.
// Derived from TB321FU xbl_config_b_fdt_0.dts, live.dts /reserved-memory,
// /proc/iomem, and Stage 1A bare-metal handoff verification.
#include <Library/MemoryMapLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/FdtLib.h>
#include "Tb321fuMemoryMap.h"

STATIC EFI_MEMORY_REGION_DESCRIPTOR gMemoryDescriptor[] = {
  /* Hypervisor / XBL / AOP / SMEM / TZ low carveouts (no-map in live.dts) */
  {"gunyah-hyp@80000000",   0x80000000, 0x00E00000, HobOnlyNoCacheSetting, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},
  {"cpusys-vm@80e00000",    0x80E00000, 0x00400000, HobOnlyNoCacheSetting, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},
  {"RSRV0",                 0x81200000, 0x00800000, AddMem, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},
  {"xbl-aop-smem@81a00000", 0x81A00000, 0x00520000, AddMem, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},
  {"pvmfw-tz@824a0000",     0x824A0000, 0x00360000, HobOnlyNoCacheSetting, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},
  {"qdss-qlink@82800000",   0x82800000, 0x02200000, AddMem, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},
  {"mpss-pil@86b00000",     0x86B00000, 0x1B480000, HobOnlyNoCacheSetting, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},

  /* Ramoops persistent pstore log buffer (4 MiB, preserved across warm reboot) */
  {"ramoops@a2000000",      0xA2000000, 0x00400000, AddMem, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},
  {"Display Demura",        0xA3600000, 0x02B00000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_THROUGH_XN},
  {"DBI Dump",              0xA6100000, 0x00F00000, NoHob,  MMAP_IO, INITIALIZED, Conv,   UNCACHED_UNBUFFERED_XN},

  /* UEFI FD + Stack + Internal Tables (from xbl_config_b_fdt_0.dts) */
  {"FD Reserved",           0xA7000000, 0x00100000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
  {"UEFI FD",               0xA7100000, 0x00300000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
  {"UEFI FD Reserved",      0xA7400000, 0x00200000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
  {"CPU Vectors",           0xA7600000, 0x00001000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
  {"Info Blk",              0xA7601000, 0x00001000, AddMem, SYS_MEM, SYS_MEM_CAP, RtData, WRITE_BACK_XN},
  {"MMU PageTables",        0xA7602000, 0x00003000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN},
  {"Log Buffer",            0xA7605000, 0x00008000, AddMem, SYS_MEM, SYS_MEM_CAP, RtData, WRITE_BACK_XN},
  {"UEFI Stack",            0xA760D000, 0x00040000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN},
  {"SEC Heap",              0xA764D000, 0x0008C000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN},
  {"Sched Heap",            0xA76D9000, 0x00400000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN},
  {"FV Region",             0xA7AD9000, 0x00400000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN},
  {"UEFI RESV",             0xA7ED9000, 0x00127000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN},

  /* Kernel + ABL handoff (IMG 0xA8000000, FDT 0xB7408000, v4 vendor+FAT initrd 0xB7609000..0xBC000000) */
  {"Kernel",                0xA8000000, 0x14000000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK_XN},

  /* DXE Heap (304 MiB verified free in iomem.txt; leaves 74 MiB for v4 initrd and stays below 0xCFC00000) */
  {"DXE Heap",              0xBC000000, 0x13000000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},

  /* HWFence & Live ABL Continuous-Splash Framebuffer (verified 1600x2560 BGRA32 on TB321FU) */
  {"hwfence-shmem",         0xD4E23000, 0x002DD000, HobOnlyNoCacheSetting, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},
  {"Display Reserved",      0xD5100000, 0x02B00000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_THROUGH_XN},

  /* TZ & TrustUI / OEM VM / LLCC_LPI upper low-bank carveouts */
  {"tz-ta-region@d8000000", 0xD8000000, 0x0A400000, HobOnlyNoCacheSetting, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},
  {"vm-regions@f3800000",   0xF3800000, 0x09000000, HobOnlyNoCacheSetting, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},
  {"llcc-lpi@ff800000",     0xFF800000, 0x00600000, HobOnlyNoCacheSetting, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},

  /* Static fallback for 16 GB high RAM (dynamically refined from live FDT when available) */
  {"DRAM bank 1 low",       0x880000000, 0x2F000000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv, WRITE_BACK_XN},
  {"DRAM bank 1 high",      0x8C0000000, 0x200000000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv, WRITE_BACK_XN},

  /* SoC MMIO Peripherals (SM8650 / Lanai) */
  {"IMEM Base",             0x14680000, 0x0002A000, NoHob,  MMAP_IO, INITIALIZED, Conv, NS_DEVICE},
  {"IMEM Cookie Base",      0x146AA000, 0x00016000, AddDev, MMAP_IO, INITIALIZED, Conv, NS_DEVICE},
  {"IPC_ROUTER_TOP",        0x00400000, 0x00100000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
  {"SECURITY CONTROL",      0x00780000, 0x00007000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
  {"QUP",                   0x00800000, 0x00300000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
  {"PRNG_CFG_PRNG",         0x010C0000, 0x0000C000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
  {"UFS_CRYPTO",            0x01D80000, 0x00080000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
  {"CORE_TOP_CSR",          0x01F00000, 0x00100000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
  {"PERIPH_SS",             0x08800000, 0x00100000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
  {"USB",                   0x0A600000, 0x00200000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
  {"AOSS_SPMI",             0x0B000000, 0x04000000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
  {"TLMM",                  0x0F000000, 0x01000000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
  {"SMMU",                  0x15000000, 0x00200000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
  {"APSS_HM",               0x17000000, 0x02000000, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE},
};

#define TB_RANGE_LIMIT MAX_ARM_MEMORY_REGION_DESCRIPTOR_COUNT
#define TB_PAGE_MASK   0xfffULL

typedef struct { UINT64 Base; UINT64 End; } TB_RAM_RANGE;
STATIC EFI_MEMORY_REGION_DESCRIPTOR mPrepared[TB_RANGE_LIMIT];
STATIC UINTN mPreparedCount;

STATIC BOOLEAN
TbEnabled (CONST VOID *Fdt, INT32 Node)
{
  INT32 Length;
  CONST CHAR8 *Status = FdtGetProp (Fdt, Node, "status", &Length);
  return Status == NULL ||
    (Length == 3 && CompareMem (Status, "ok", 3) == 0) ||
    (Length == 5 && CompareMem (Status, "okay", 5) == 0);
}

STATIC BOOLEAN
TbRanges (CONST VOID *Fdt, INT32 Node, TB_RAM_RANGE *Ranges, UINTN *Count)
{
  INT32 Length;
  CONST UINT8 *Reg = FdtGetProp (Fdt, Node, "reg", &Length);
  if (Reg == NULL) { return TRUE; }
  if (Length < 0 || (Length % 16) != 0) { return FALSE; }
  for (INT32 At = 0; At < Length; At += 16) {
    UINT64 Base = Fdt64ToCpu (ReadUnaligned64 (Reg + At));
    UINT64 Size = Fdt64ToCpu (ReadUnaligned64 (Reg + At + 8));
    if (Size == 0) { continue; }
    if (Size > MAX_UINT64 - Base || *Count == TB_RANGE_LIMIT) { return FALSE; }
    Ranges[(*Count)++] = (TB_RAM_RANGE){Base, Base + Size};
  }
  return TRUE;
}

STATIC BOOLEAN
TbTwoCells (CONST VOID *Fdt, INT32 Node, CONST CHAR8 *Name)
{
  INT32 Length;
  CONST VOID *Value = FdtGetProp (Fdt, Node, Name, &Length);
  return Value != NULL && Length == 4 && Fdt32ToCpu (ReadUnaligned32 (Value)) == 2;
}

STATIC BOOLEAN
TbCut (TB_RAM_RANGE *Ranges, UINTN *Count, TB_RAM_RANGE Cut)
{
  TB_RAM_RANGE Out[TB_RANGE_LIMIT];
  UINTN Used = 0;
  for (UINTN I = 0; I < *Count; I++) {
    TB_RAM_RANGE R = Ranges[I];
    if (R.End <= Cut.Base || R.Base >= Cut.End) {
      if (Used == TB_RANGE_LIMIT) { return FALSE; }
      Out[Used++] = R;
    } else {
      if (R.Base < Cut.Base) {
        if (Used == TB_RANGE_LIMIT) { return FALSE; }
        Out[Used++] = (TB_RAM_RANGE){R.Base, Cut.Base};
      }
      if (R.End > Cut.End) {
        if (Used == TB_RANGE_LIMIT) { return FALSE; }
        Out[Used++] = (TB_RAM_RANGE){Cut.End, R.End};
      }
    }
  }
  CopyMem (Ranges, Out, Used * sizeof (*Out));
  *Count = Used;
  return TRUE;
}

STATIC BOOLEAN
TbAppend (EFI_MEMORY_REGION_DESCRIPTOR Descriptor, UINT64 Base, UINT64 End, UINTN *Count)
{
  if (End <= Base) { return TRUE; }
  if ((Base | End) & TB_PAGE_MASK) { return FALSE; }
  if (*Count > 0) {
    EFI_MEMORY_REGION_DESCRIPTOR *Prev = &mPrepared[*Count - 1];
    if (Prev->Address + Prev->Length == Base &&
        Prev->MemoryType == Conv && Descriptor.MemoryType == Conv &&
        Prev->ResourceType == Descriptor.ResourceType &&
        Prev->ResourceAttribute == Descriptor.ResourceAttribute &&
        Prev->HobOption == Descriptor.HobOption &&
        Prev->ArmAttributes == Descriptor.ArmAttributes) {
      Prev->Length += End - Base;
      return TRUE;
    }
  }
  if (*Count >= TB_RANGE_LIMIT - 1) { return FALSE; }
  Descriptor.Address = Base;
  Descriptor.Length = End - Base;
  mPrepared[(*Count)++] = Descriptor;
  return TRUE;
}

STATIC EFI_MEMORY_REGION_DESCRIPTOR
TbFreeDescriptor (VOID)
{
  EFI_MEMORY_REGION_DESCRIPTOR Result = {
    "FDT RAM", 0, 0, AddMem, SYS_MEM, SYS_MEM_CAP, Conv, WRITE_BACK_XN
  };
  return Result;
}

STATIC BOOLEAN
TbInitrd (CONST VOID *Fdt, TB_RAM_RANGE *Range)
{
  INT32 Chosen = FdtPathOffset (Fdt, "/chosen");
  INT32 StartLength, EndLength;
  if (Chosen < 0) { return FALSE; }
  CONST VOID *Start = FdtGetProp (Fdt, Chosen, "linux,initrd-start", &StartLength);
  CONST VOID *End = FdtGetProp (Fdt, Chosen, "linux,initrd-end", &EndLength);
  if (Start == NULL || End == NULL || (StartLength != 4 && StartLength != 8) ||
      (EndLength != 4 && EndLength != 8)) { return FALSE; }
  Range->Base = StartLength == 4 ? Fdt32ToCpu (ReadUnaligned32 (Start)) :
    Fdt64ToCpu (ReadUnaligned64 (Start));
  Range->End = EndLength == 4 ? Fdt32ToCpu (ReadUnaligned32 (End)) :
    Fdt64ToCpu (ReadUnaligned64 (End));
  return Range->Base < Range->End && Range->End <= MAX_UINT64 - TB_PAGE_MASK;
}

VOID
Tb321fuPrepareMemoryMap (IN CONST VOID *Fdt)
{
  TB_RAM_RANGE Free[TB_RANGE_LIMIT];
  TB_RAM_RANGE Reserved[TB_RANGE_LIMIT];
  TB_RAM_RANGE Inputs[2];
  UINTN FreeCount = 0, ReservedCount = 0, InputCount = 0, Count = 0;
  INT32 Root, Memory, Res;

  mPreparedCount = 0;
  if (Fdt == NULL || ((UINTN)Fdt & 3) || FdtCheckHeader (Fdt) != 0) { return; }
  Root = FdtPathOffset (Fdt, "/");
  Memory = FdtPathOffset (Fdt, "/memory");
  Res = FdtPathOffset (Fdt, "/reserved-memory");
  if (Root < 0 || Memory < 0 || Res < 0 ||
      !TbTwoCells (Fdt, Root, "#address-cells") || !TbTwoCells (Fdt, Root, "#size-cells") ||
      !TbTwoCells (Fdt, Res, "#address-cells") || !TbTwoCells (Fdt, Res, "#size-cells")) { return; }
  if (!TbEnabled (Fdt, Memory) || !TbRanges (Fdt, Memory, Free, &FreeCount) || FreeCount == 0) { return; }

  for (INT32 Node = FdtFirstSubnode (Fdt, Res); Node >= 0; Node = FdtNextSubnode (Fdt, Node)) {
    if (TbEnabled (Fdt, Node) && !TbRanges (Fdt, Node, Reserved, &ReservedCount)) { return; }
  }

  UINT32 Total = FdtTotalSize (Fdt);
  UINT32 Offset = Fdt32ToCpu (ReadUnaligned32 ((CONST UINT8 *)Fdt + 16));
  BOOLEAN Terminated = FALSE;
  if (Total < 40 || Total > SIZE_4MB || Offset < 40 || (Offset & 7)) { return; }
  while (Offset <= Total && Total - Offset >= 16) {
    UINT64 Base = Fdt64ToCpu (ReadUnaligned64 ((CONST UINT8 *)Fdt + Offset));
    UINT64 Size = Fdt64ToCpu (ReadUnaligned64 ((CONST UINT8 *)Fdt + Offset + 8));
    Offset += 16;
    if (Base == 0 && Size == 0) { Terminated = TRUE; break; }
    if (Size > MAX_UINT64 - Base || ReservedCount == TB_RANGE_LIMIT) { return; }
    Reserved[ReservedCount++] = (TB_RAM_RANGE){Base, Base + Size};
  }
  if (!Terminated) { return; }

  for (UINTN I = 0; I < ReservedCount; I++) {
    if (!TbCut (Free, &FreeCount, Reserved[I])) { return; }
  }

  /* Preserve incoming FDT and (if present) incoming initrd FAT payload */
  Inputs[InputCount++] = (TB_RAM_RANGE){
    (UINT64)(UINTN)Fdt & ~TB_PAGE_MASK,
    ((UINT64)(UINTN)Fdt + Total + TB_PAGE_MASK) & ~TB_PAGE_MASK
  };
  TB_RAM_RANGE Initrd;
  if (TbInitrd (Fdt, &Initrd)) {
    Initrd.Base &= ~TB_PAGE_MASK;
    Initrd.End = (Initrd.End + TB_PAGE_MASK) & ~TB_PAGE_MASK;
    Inputs[InputCount++] = Initrd;
  }
  for (UINTN I = 0; I < InputCount; I++) {
    if (!TbCut (Free, &FreeCount, Inputs[I])) { return; }
  }

  /* Copy static descriptors (filtering high-bank static fallback out so live FDT drives high RAM) */
  for (UINTN I = 0; I < ARRAY_SIZE (gMemoryDescriptor); I++) {
    EFI_MEMORY_REGION_DESCRIPTOR D = gMemoryDescriptor[I];
    if (D.Address >= 0x880000000ULL && D.MemoryType == Conv && D.ResourceType == SYS_MEM) {
      continue;
    }
    if (!TbAppend (D, D.Address, D.Address + D.Length, &Count)) { return; }
  }

  /* Ensure incoming FDT and initrd are mapped as AddMem Reserved if not already covered */
  for (UINTN I = 0; I < InputCount; I++) {
    TB_RAM_RANGE Missing[TB_RANGE_LIMIT] = { Inputs[I] };
    UINTN MissingCount = 1;
    for (UINTN J = 0; J < Count; J++) {
      if (!TbCut (Missing, &MissingCount, (TB_RAM_RANGE){
            mPrepared[J].Address, mPrepared[J].Address + mPrepared[J].Length})) { return; }
    }
    EFI_MEMORY_REGION_DESCRIPTOR Held = {
      "ABL input", 0, 0, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK_XN
    };
    for (UINTN J = 0; J < MissingCount; J++) {
      if (!TbAppend (Held, Missing[J].Base, Missing[J].End, &Count)) { return; }
    }
  }

  /* Add remaining free high-bank DRAM (cap at 0xBE0000000 to stay clear of top reserved pages in iomem.txt) */
  for (UINTN I = 0; I < Count; I++) {
    if (!TbCut (Free, &FreeCount, (TB_RAM_RANGE){
          mPrepared[I].Address, mPrepared[I].Address + mPrepared[I].Length})) { return; }
  }
  for (UINTN I = 0; I < FreeCount; I++) {
    UINT64 Base = (Free[I].Base + TB_PAGE_MASK) & ~TB_PAGE_MASK;
    UINT64 End  = Free[I].End & ~TB_PAGE_MASK;
    /* Keep low-bank < 4 GiB strictly on verified DXE Heap (0xBC000000..0xCF000000)
     * so we never touch unadvertised TZ/VM carveouts; expose verified high DRAM only. */
    if (Base < 0x880000000ULL) { continue; }
    if (End > 0xBE0000000ULL) {
      End = 0xBE0000000ULL;
    }
    if (End <= Base || (End - Base) < SIZE_1MB) { continue; }
    if (!TbAppend (TbFreeDescriptor (), Base, End, &Count)) { return; }
  }

  mPreparedCount = Count;
}

VOID
GetMemoryMap (
  OUT EFI_MEMORY_REGION_DESCRIPTOR **MemoryDescriptor,
  OUT UINT8                         *MemoryDescriptorCount
  )
{
  *MemoryDescriptor      = mPreparedCount ? mPrepared : gMemoryDescriptor;
  *MemoryDescriptorCount = mPreparedCount ? (UINT8)mPreparedCount : ARRAY_SIZE (gMemoryDescriptor);
}
