##
#  SPDX-License-Identifier: BSD-2-Clause-Patent
#  Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur, SM8850 / kaanapali)
##

[Defines]
  PLATFORM_NAME                  = baldur
  PLATFORM_GUID                  = 7A2E9C41-8B53-4D1F-9E20-5B323F000001
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/baldurPkg
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = RELEASE|DEBUG
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = baldurPkg/baldur.fdf
  # 0 = use open-source SimpleFbDxe on ABL's live splash framebuffer (0xFC800000, 1904x3040)
  USE_CUSTOM_DISPLAY_DRIVER      = 0
  # 2 = SM8850-1-AD (4.60 GHz)
  SOC_TYPE                       = 2
!ifndef BALDUR_RAM_GB
  # 16 = 13 GiB high DDR (0x8C0000000..0xC00000000); 12 = 9 GiB high DDR (0x8C0000000..0xB00000000)
  BALDUR_RAM_GB                  = 16
!endif

!include KaanapaliPkg/KaanapaliPkg.dsc.inc

[BuildOptions]
  *_*_AARCH64_CC_FLAGS = -DBALDUR_RAM_GB=$(BALDUR_RAM_GB)

[PcdsFixedAtBuild]
  # DDR Memory
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x80000000

  # UEFI Stack
  gArmPlatformTokenSpaceGuid.PcdCPUCoresStackBase|0xA760D000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x40000

  # SMBIOS
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemManufacturer|"Lenovo"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemModel|"Legion Tab Y700 5th Gen"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"baldur"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"TB323FU"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemBoardModel|"baldur"

  # Simple Frame Buffer (1904x3040 native portrait scanout @ 0xFC800000)
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferWidth|1904
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferHeight|3040
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferColorDepth|32

  # Platform PEI
  gQcomPkgTokenSpaceGuid.PcdPlatformType|"LA"

[LibraryClasses]
  MemoryMapLib|baldurPkg/Library/MemoryMapLib/MemoryMapLib.inf
  ConfigurationMapLib|baldurPkg/Library/ConfigurationMapLib/ConfigurationMapLib.inf
  UniXNULib|UniXNUPkg/Library/UniXNULib/UniXNULib.inf

[Components]
  aston/AcpiTables.inf
  MdeModulePkg/Universal/Disk/DiskIoDxe/DiskIoDxe.inf
  MdeModulePkg/Universal/Disk/PartitionDxe/PartitionDxe.inf
  UniXNUPkg/Application/UniXNU/UniXNU.inf
  UniXNUPkg/Driver/UniXNUDxe/UniXNUDxe.inf
  UniXNUPkg/Driver/UniXNURamDiskDxe/UniXNURamDiskDxe.inf
  baldurPkg/UfsEsp/UfsEspDxe.inf
  baldurPkg/Drivers/BaldurButtonsDxe/BaldurButtonsDxe.inf
  DarwinBootPkg/Driver/DarwinBoot.inf {
    <LibraryClasses>
      NULL|MdeModulePkg/Library/LzmaCustomDecompressLib/LzmaCustomDecompressLib.inf
      ExtractGuidedSectionLib|MdePkg/Library/DxeExtractGuidedSectionLib/DxeExtractGuidedSectionLib.inf
  }
