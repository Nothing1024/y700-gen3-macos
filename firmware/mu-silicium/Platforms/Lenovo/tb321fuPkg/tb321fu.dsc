##
# Lenovo Legion Y700 Gen 3 (TB321FU / kirby / SM8650P) Mu-Silicium Platform DSC
# Pure open-source Mu-Silicium + UniXNU + DarwinBoot + Gunyah BootGuard build
# (Zero proprietary vendor UEFI DXE binaries required for Stage 1!)
##
[Defines]
  PLATFORM_NAME                  = tb321fu
  PLATFORM_GUID                  = 7B321F00-8650-4C45-8E4E-4F564F593730
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/tb321fuPkg
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = RELEASE|DEBUG
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = tb321fuPkg/tb321fu.fdf
  USE_CUSTOM_DISPLAY_DRIVER      = 0
  SOC_TYPE                       = 2

!ifndef TB321FU_BOOT_GUARD
  DEFINE TB321FU_BOOT_GUARD      = 1
!endif

!ifndef ENABLE_SECUREBOOT
  DEFINE ENABLE_SECUREBOOT       = 0
!endif

!include LanaiPkg/LanaiPkg.dsc.inc

[PcdsFixedAtBuild]
  # DDR base
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x80000000

  # UEFI Stack (verified in xbl_config_b_fdt_0.dts)
  gArmPlatformTokenSpaceGuid.PcdCPUCoresStackBase|0xA760D000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x40000

  # SMBIOS
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemManufacturer|"Lenovo"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemModel|"Legion Y700 Gen 3 (TB321FU)"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"TB321FU"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"TB321FU_PRC"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemBoardModel|"kirby"

  # Verified live ABL continuous-splash framebuffer:
  # 0xD5100000 (0x2B00000 bytes), 1600x2560, 32bpp BGRA8888 (stride=6400)
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferWidth|1600
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferHeight|2560
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferColorDepth|32
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferFontScale|2
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferDelay|0

  # Platform PEI (pure Mu-Silicium without vendor XBL HOB scan)
  gQcomPkgTokenSpaceGuid.PcdPlatformType|"LA"
  gQcomPkgTokenSpaceGuid.PcdBuildXblHobs|FALSE

[LibraryClasses]
  PlatformSecLib|tb321fuPkg/Library/PlatformSecLib/PlatformSecLib.inf
  MemoryMapLib|tb321fuPkg/Library/MemoryMapLib/MemoryMapLib.inf
  ConfigurationMapLib|tb321fuPkg/Library/ConfigurationMapLib/ConfigurationMapLib.inf
  UniXNULib|UniXNUPkg/Library/UniXNULib/UniXNULib.inf
  FdtLib|MdePkg/Library/BaseFdtLib/BaseFdtLib.inf

[Components]
!if $(TB321FU_BOOT_GUARD) == 1
  tb321fuPkg/Drivers/Tb321fuBootGuardDxe/Tb321fuBootGuardDxe.inf
!endif
  tb321fuPkg/Drivers/Tb321fuKeyInputDxe/Tb321fuKeyInputDxe.inf
  UniXNUPkg/Application/UniXNU/UniXNU.inf
  UniXNUPkg/Driver/UniXNUDxe/UniXNUDxe.inf
  tb321fuPkg/Drivers/Tb321fuRamDiskDxe/Tb321fuRamDiskDxe.inf
  DarwinBootPkg/Driver/DarwinBoot.inf
