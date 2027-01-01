/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * BaldurBootGui.efi — Freestanding AArch64 UEFI Graphical Dual-Boot Picker
 * Target: Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur)
 * Landscape (3040x1904 via sm8750-rotate=3 270° CW mapping on 1904x3040 GOP)
 *
 * Controls (via BaldurButtonsDxe.efi + any USB keyboard):
 *   Vol+ / Up / Left    : Previous option (pauses countdown)
 *   Vol- / Down / Right : Next option (pauses countdown)
 *   Power / Enter       : Confirm and remember the OS for the next boot
 *   Vol+ & Vol- / Esc   : Flip screen 180° (if held inverted)
 *
 * To regenerate the bundled menu_assets.h and menu_assets.rgb:
 *   python3 render_assets.py  (Pillow + NumPy, Noto Sans SC Medium and Bold)
 * Build UEFI .efi:
 *   clang -target aarch64-unknown-windows-msvc -ffreestanding -fno-stack-protector \
 *         -fno-builtin -mno-stack-arg-probe -mno-outline-atomics -fshort-wchar -fno-zero-initialized-in-bss -O2 \
 *         -c baldur_boot_gui.c -o baldur_boot_gui.obj
 *   python3 coff2efi.py baldur_boot_gui.obj BaldurBootGui.efi
 *   Install BaldurBootGui.efi and menu_assets.rgb together in EFI/UniXNU/Drivers/.
 *   Only on a verified TB323FU, EFI/UniXNU/baldur_pref.cfg containing exactly
 *   "TB323FU-SDAM2-v1\n" selects the cross-reset store on a read-only ESP.
 *
 * Build Host Preview:
 *   clang -DHOST_PREVIEW -O2 baldur_boot_gui.c -o preview && ./preview preview.ppm
 */

#include <stdint.h>
#include <stddef.h>

/* ===================== Configuration ===================== */
#ifndef COUNTDOWN_SECONDS
#define COUNTDOWN_SECONDS  8
#endif
#define TICK_MS            50
#define COUNTDOWN_TICKS    ((COUNTDOWN_SECONDS) * 1000 / (TICK_MS))

#define ITEM_ANDROID       0
#define ITEM_MACOS         1
#define ITEM_SHUTDOWN      2
#define ITEM_COUNT         3

/* Logical landscape canvas (native 1904x3040 rotated 90 deg) */
#define CANVAS_W           3040
#define CANVAS_H           1904

/* ===================== Minimal Freestanding Helpers ===================== */
#ifndef HOST_PREVIEW
void *memset(void *dst, int c, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    while (n--) *p++ = (uint8_t)c;
    return dst;
}
void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}
#endif

/* ===================== UEFI ABI Definitions (UEFI 2.10 AArch64) ===================== */
typedef uint64_t EFI_STATUS;
typedef void *EFI_HANDLE;
typedef void *EFI_EVENT;
typedef uint64_t EFI_TPL;
typedef uint64_t EFI_PHYSICAL_ADDRESS;
typedef uint64_t UINTN;
typedef uint16_t CHAR16;
typedef uint8_t  BOOLEAN;

#define EFI_SUCCESS           0ULL
#define EFI_ERROR_BIT         0x8000000000000000ULL
#define EFI_ERROR(s)          (((s) & EFI_ERROR_BIT) != 0)

#define EVT_TIMER             0x80000000U
#define TPL_APPLICATION       4U
#define TimerPeriodic         1U
#define ByProtocol            2U

#define EfiResetCold          0U
#define EfiResetWarm          1U
#define EfiResetShutdown      2U

#define SCAN_UP               0x0001U
#define SCAN_DOWN             0x0002U
#define SCAN_RIGHT            0x0003U
#define SCAN_LEFT             0x0004U
#define SCAN_ESC              0x0017U

typedef struct {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
} EFI_GUID;

typedef struct {
    uint64_t Signature;
    uint32_t Revision;
    uint32_t HeaderSize;
    uint32_t CRC32;
    uint32_t Reserved;
} EFI_TABLE_HEADER;

typedef struct {
    uint16_t ScanCode;
    CHAR16   UnicodeChar;
} EFI_INPUT_KEY;

typedef struct _EFI_SIMPLE_TEXT_INPUT_PROTOCOL EFI_SIMPLE_TEXT_INPUT_PROTOCOL;
struct _EFI_SIMPLE_TEXT_INPUT_PROTOCOL {
    EFI_STATUS (*Reset)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *This, BOOLEAN ExtendedVerification);
    EFI_STATUS (*ReadKeyStroke)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *This, EFI_INPUT_KEY *Key);
    EFI_EVENT  WaitForKey;
};

typedef struct {
    uint32_t RedMask;
    uint32_t GreenMask;
    uint32_t BlueMask;
    uint32_t ReservedMask;
} EFI_PIXEL_BITMASK;

typedef struct {
    uint32_t          Version;
    uint32_t          HorizontalResolution;
    uint32_t          VerticalResolution;
    uint32_t          PixelFormat; /* 0=RGBR, 1=BGRR, 2=BitMask, 3=BltOnly */
    EFI_PIXEL_BITMASK PixelInformation;
    uint32_t          PixelsPerScanLine;
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct {
    uint32_t                              MaxMode;
    uint32_t                              Mode;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info;
    UINTN                                 SizeOfInfo;
    EFI_PHYSICAL_ADDRESS                  FrameBufferBase;
    UINTN                                 FrameBufferSize;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef struct _EFI_GRAPHICS_OUTPUT_PROTOCOL {
    void *QueryMode;
    void *SetMode;
    void *Blt;
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *Mode;
} EFI_GRAPHICS_OUTPUT_PROTOCOL;

#define EFI_FILE_MODE_READ    0x0000000000000001ULL
#define EFI_FILE_MODE_WRITE   0x0000000000000002ULL
#define EFI_FILE_MODE_CREATE  0x8000000000000000ULL

typedef struct _EFI_FILE_PROTOCOL EFI_FILE_PROTOCOL;
struct _EFI_FILE_PROTOCOL {
    uint64_t Revision;
    EFI_STATUS (*Open)(EFI_FILE_PROTOCOL *This, EFI_FILE_PROTOCOL **NewHandle, CHAR16 *FileName, uint64_t OpenMode, uint64_t Attributes);
    EFI_STATUS (*Close)(EFI_FILE_PROTOCOL *This);
    EFI_STATUS (*Delete)(EFI_FILE_PROTOCOL *This);
    EFI_STATUS (*Read)(EFI_FILE_PROTOCOL *This, UINTN *BufferSize, void *Buffer);
    EFI_STATUS (*Write)(EFI_FILE_PROTOCOL *This, UINTN *BufferSize, void *Buffer);
    EFI_STATUS (*GetPosition)(EFI_FILE_PROTOCOL *This, uint64_t *Position);
    EFI_STATUS (*SetPosition)(EFI_FILE_PROTOCOL *This, uint64_t Position);
    void *GetInfo;
    void *SetInfo;
    EFI_STATUS (*Flush)(EFI_FILE_PROTOCOL *This);
};

typedef struct _EFI_SIMPLE_FILE_SYSTEM_PROTOCOL EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;
struct _EFI_SIMPLE_FILE_SYSTEM_PROTOCOL {
    uint64_t Revision;
    EFI_STATUS (*OpenVolume)(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *This, EFI_FILE_PROTOCOL **Root);
};

typedef struct {
    uint32_t          Revision;
    uint32_t          _pad;
    EFI_HANDLE        ParentHandle;
    void             *SystemTable;
    EFI_HANDLE        DeviceHandle;
} EFI_LOADED_IMAGE_PROTOCOL;

typedef struct _UNIXNU_LOADER_PROTOCOL UNIXNU_LOADER_PROTOCOL;
typedef struct {
    EFI_HANDLE    Volume;
    const CHAR16 *KernelPath;
    const CHAR16 *BootArgs;
    void         *DeviceTree;
    UINTN         DeviceTreeSize;
    void         *Ramdisk;
    UINTN         RamdiskSize;
    const void   *Kexts;
    UINTN         KextCount;
} UNIXNU_LOADER_BOOT_REQUEST;

struct _UNIXNU_LOADER_PROTOCOL {
    uint32_t Revision;
    uint32_t _pad;
    EFI_STATUS (*Boot)(UNIXNU_LOADER_PROTOCOL *This, const UNIXNU_LOADER_BOOT_REQUEST *Request);
};

typedef struct {
    EFI_TABLE_HEADER Hdr;                 /* +0x00 */
    void *RaiseTPL;                       /* +0x18 */
    void *RestoreTPL;                     /* +0x20 */
    void *AllocatePages;                  /* +0x28 */
    void *FreePages;                      /* +0x30 */
    void *GetMemoryMap;                   /* +0x38 */
    EFI_STATUS (*AllocatePool)(uint32_t PoolType, UINTN Size, void **Buffer); /* +0x40 */
    EFI_STATUS (*FreePool)(void *Buffer); /* +0x48 */
    EFI_STATUS (*CreateEvent)(uint32_t Type, EFI_TPL NotifyTpl, void *NotifyFn, void *NotifyCtx, EFI_EVENT *Event); /* +0x50 */
    EFI_STATUS (*SetTimer)(EFI_EVENT Event, uint32_t Type, uint64_t TriggerTime); /* +0x58 */
    EFI_STATUS (*WaitForEvent)(UINTN NumberOfEvents, EFI_EVENT *Event, UINTN *Index); /* +0x60 */
    void *SignalEvent;                    /* +0x68 */
    EFI_STATUS (*CloseEvent)(EFI_EVENT Event); /* +0x70 */
    void *CheckEvent;                     /* +0x78 */
    void *InstallProtocolInterface;       /* +0x80 */
    void *ReinstallProtocolInterface;     /* +0x88 */
    void *UninstallProtocolInterface;     /* +0x90 */
    EFI_STATUS (*HandleProtocol)(EFI_HANDLE Handle, EFI_GUID *Protocol, void **Interface); /* +0x98 */
    void *Reserved;                       /* +0xA0 */
    void *RegisterProtocolNotify;         /* +0xA8 */
    void *LocateHandle;                   /* +0xB0 */
    void *LocateDevicePath;               /* +0xB8 */
    void *InstallConfigurationTable;      /* +0xC0 */
    void *LoadImage;                      /* +0xC8 */
    void *StartImage;                     /* +0xD0 */
    void *Exit;                           /* +0xD8 */
    void *UnloadImage;                    /* +0xE0 */
    void *ExitBootServices;               /* +0xE8 */
    void *GetNextMonotonicCount;          /* +0xF0 */
    EFI_STATUS (*Stall)(UINTN Microseconds); /* +0xF8 */
    EFI_STATUS (*SetWatchdogTimer)(UINTN Timeout, uint64_t WatchdogCode, UINTN DataSize, CHAR16 *WatchdogData); /* +0x100 */
    void *ConnectController;              /* +0x108 */
    void *DisconnectController;           /* +0x110 */
    void *OpenProtocol;                   /* +0x118 */
    void *CloseProtocol;                  /* +0x120 */
    void *OpenProtocolInformation;        /* +0x128 */
    void *ProtocolsPerHandle;             /* +0x130 */
    EFI_STATUS (*LocateHandleBuffer)(uint32_t SearchType, EFI_GUID *Protocol, void *SearchKey, UINTN *NoHandles, EFI_HANDLE **Buffer); /* +0x138 */
    EFI_STATUS (*LocateProtocol)(EFI_GUID *Protocol, void *Registration, void **Interface); /* +0x140 */
} EFI_BOOT_SERVICES;

typedef struct {
    EFI_TABLE_HEADER Hdr;                 /* +0x00 */
    void *GetTime;                        /* +0x18 */
    void *SetTime;                        /* +0x20 */
    void *GetWakeupTime;                  /* +0x28 */
    void *SetWakeupTime;                  /* +0x30 */
    void *SetVirtualAddressMap;           /* +0x38 */
    void *ConvertPointer;                 /* +0x40 */
    void *GetVariable;                    /* +0x48 */
    void *GetNextVariableName;            /* +0x50 */
    void *SetVariable;                    /* +0x58 */
    void *GetNextHighMonotonicCount;      /* +0x60 */
    void (*ResetSystem)(uint32_t ResetType, EFI_STATUS ResetStatus, UINTN DataSize, void *ResetData); /* +0x68 */
} EFI_RUNTIME_SERVICES;

typedef struct {
    EFI_GUID VendorGuid;
    void    *VendorTable;
} EFI_CONFIGURATION_TABLE;

typedef struct {
    EFI_TABLE_HEADER Hdr;                 /* +0x00 */
    EFI_STATUS (*AddMemorySpace)(uint32_t GcdMemoryType, EFI_PHYSICAL_ADDRESS BaseAddress, uint64_t Length, uint64_t Capabilities); /* +0x18 */
    void *AllocateMemorySpace;            /* +0x20 */
    void *FreeMemorySpace;                /* +0x28 */
    void *RemoveMemorySpace;              /* +0x30 */
    void *GetMemorySpaceDescriptor;       /* +0x38 */
    EFI_STATUS (*SetMemorySpaceAttributes)(EFI_PHYSICAL_ADDRESS BaseAddress, uint64_t Length, uint64_t Attributes); /* +0x40 */
} EFI_DXE_SERVICES;

typedef struct {
    void *FlushDataCache;                 /* +0x00 */
    void *EnableInterrupt;                /* +0x08 */
    void *DisableInterrupt;               /* +0x10 */
    void *GetInterruptState;              /* +0x18 */
    void *Init;                           /* +0x20 */
    void *RegisterInterruptHandler;       /* +0x28 */
    void *GetTimerValue;                  /* +0x30 */
    EFI_STATUS (*SetMemoryAttributes)(void *This, EFI_PHYSICAL_ADDRESS BaseAddress, uint64_t Length, uint64_t Attributes); /* +0x38 */
} EFI_CPU_ARCH_PROTOCOL;

typedef struct {
    EFI_TABLE_HEADER Hdr;                 /* +0x00 */
    CHAR16           *FirmwareVendor;     /* +0x18 */
    uint32_t         FirmwareRevision;    /* +0x20 */
    uint32_t         _pad;                /* +0x24 */
    EFI_HANDLE       ConsoleInHandle;     /* +0x28 */
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL *ConIn;/* +0x30 */
    EFI_HANDLE       ConsoleOutHandle;    /* +0x38 */
    void             *ConOut;             /* +0x40 */
    EFI_HANDLE       StandardErrorHandle; /* +0x48 */
    void             *StdErr;             /* +0x50 */
    EFI_RUNTIME_SERVICES *RuntimeServices;/* +0x58 */
    EFI_BOOT_SERVICES    *BootServices;   /* +0x60 */
    UINTN                NumberOfTableEntries; /* +0x68 */
    EFI_CONFIGURATION_TABLE *ConfigurationTable; /* +0x70 */
} EFI_SYSTEM_TABLE;

/* ===================== Graphics Canvas Abstraction ===================== */
typedef struct {
    volatile uint32_t *fb;
    uint32_t phys_w;
    uint32_t phys_h;
    uint32_t stride;      /* PixelsPerScanLine */
    uint32_t pixel_fmt;   /* 0=RGBR, 1=BGRR, 2=BitMask */
    uint32_t r_shift, g_shift, b_shift;
    int      rot_mode;    /* 0=direct, 1=270CW (sm8750-rotate=3), 2=90CW (flipped 180) */
    int      log_w;
    int      log_h;
} Canvas;

#ifndef HOST_PREVIEW
static uint32_t mask_shift(uint32_t mask) {
    if (!mask) return 0;
    uint32_t s = 0;
    while ((mask & 1U) == 0) { mask >>= 1; s++; }
    return s;
}
#endif

static inline uint32_t pack_rgb(const Canvas *c, uint32_t rgb) {
    uint32_t r = (rgb >> 16) & 0xFFU;
    uint32_t g = (rgb >> 8)  & 0xFFU;
    uint32_t b =  rgb        & 0xFFU;
    if (c->pixel_fmt == 0U) {
        /* PixelRedGreenBlueReserved8BitPerColor: byte0=R, byte1=G, byte2=B */
        return r | (g << 8) | (b << 16) | 0xFF000000U;
    } else if (c->pixel_fmt == 2U) {
        return (r << c->r_shift) | (g << c->g_shift) | (b << c->b_shift) | 0xFF000000U;
    }
    /* PixelBlueGreenRedReserved8BitPerColor (default on Qualcomm / x8r8g8b8): byte0=B, byte1=G, byte2=R */
    return b | (g << 8) | (r << 16) | 0xFF000000U;
}

/* ===================== Glass menu rendering ===================== */
#include "menu_assets.h"

/* The desktop preview reads the same RGB888 file as the firmware. */
#ifdef HOST_PREVIEW
static uint8_t *menu_rgb;

static const uint8_t *asset_column(const Tile *tile, UINTN within, UINTN bytes) {
    (void)bytes;
    return menu_rgb + tile->offset + within;
}
#else
/* A resident driver must leave the contiguous DarwinBoot window available.
 * Keep only a read-ahead block and the frequently redrawn tip in one pool. */
#define ASSET_POOL_BYTES (256U * 1024U)
static struct {
    EFI_FILE_PROTOCOL *file;
    uint8_t *buffer;
    UINTN start;
    UINTN end;
    int failed;
} art;

static UINTN tip_bytes(void) {
    return 3U * moving_tip.w * moving_tip.h;
}

static int read_asset_block(UINTN offset, UINTN length, uint8_t *dest) {
    UINTN count = length;
    return !EFI_ERROR(art.file->SetPosition(art.file, offset)) &&
           !EFI_ERROR(art.file->Read(art.file, &count, dest)) && count == length;
}

static const uint8_t *asset_column(const Tile *tile, UINTN within, UINTN bytes) {
    if (art.failed) return NULL;
    UINTN capacity = ASSET_POOL_BYTES - tip_bytes();
    if (tile == &moving_tip) {
        return art.buffer + capacity + within;
    }
    UINTN offset = tile->offset + within;
    if (offset < art.start || offset + bytes > art.end) {
        /* Keep a whole banner cached while the progress bar shrinks right to left. */
        UINTN size = 3U * tile->w * tile->h;
        UINTN start = size <= capacity ? tile->offset : offset;
        UINTN length = tile->offset + size - start;
        if (length > capacity) length = capacity;
        if (length < bytes || !read_asset_block(start, length, art.buffer)) {
            art.failed = 1;
            return NULL;
        }
        art.start = start;
        art.end = start + length;
    }
    return art.buffer + (offset - art.start);
}
#endif

_Static_assert(sizeof(highlight) / sizeof(highlight[0]) == ITEM_COUNT, "Missing highlight");
_Static_assert(sizeof(banner) / sizeof(banner[0]) > STATUS_COUNTDOWN + COUNTDOWN_SECONDS,
               "Missing countdown banner");

/* Source coordinates are relative to the tile. Destination is logical landscape. */
static void draw_slice(const Canvas *c, const Tile *tile, int sx, int sy,
                       int w, int h, int x, int y) {
    if (sx < 0 || sy < 0 || sx + w > tile->w || sy + h > tile->h) return;
    if (x < 0 || y < 0 || x >= c->log_w || y >= c->log_h) return;
    if (x + w > c->log_w) w = c->log_w - x;
    if (y + h > c->log_h) h = c->log_h - y;

    for (int col = 0; col < w; col++) {
        UINTN within = 3U * ((sx + col) * tile->h + sy);
        const uint8_t *src = asset_column(tile, within, 3U * h);
        if (!src) return;
        int lx = x + col;
        volatile uint32_t *dst;
        int step;
        if (c->rot_mode == 1) {
            dst = c->fb + (size_t)(c->phys_h - 1U - lx) * c->stride + y;
            step = 1;
        } else if (c->rot_mode == 2) {
            dst = c->fb + (size_t)lx * c->stride + (c->phys_w - 1U - y);
            step = -1;
        } else {
            dst = c->fb + (size_t)y * c->stride + lx;
            step = (int)c->stride;
        }
        for (int row = 0; row < h; row++, src += 3) {
            uint32_t rgb = ((uint32_t)src[0] << 16) | ((uint32_t)src[1] << 8) | src[2];
            dst[row * step] = pack_rgb(c, rgb);
        }
    }
}

static void draw_tile(const Canvas *c, const Tile *tile) {
    draw_slice(c, tile, 0, 0, tile->w, tile->h, tile->x, tile->y);
}

static void draw_full_scene(const Canvas *c, int selected) {
    draw_tile(c, &backdrop);
    draw_tile(c, &highlight[selected]);
}

static void change_selection(const Canvas *c, int previous, int selected) {
    const Tile *old = &highlight[previous];
    draw_slice(c, &backdrop, old->x, old->y, old->w, old->h, old->x, old->y);
    draw_tile(c, &highlight[selected]);
    draw_tile(c, &banner[STATUS_PAUSED]);
}

static int countdown_width(int ticks) {
    if (ticks == 0) return 0;
    int width = progress.w * ticks / COUNTDOWN_TICKS;
    return width < progress.h ? progress.h : width;
}

/* The last confirmed OS auto-boots. Selection or screen rotation pauses the timer.
 * Between whole seconds just move the rounded tip and expose the track behind it. */
static void draw_countdown(const Canvas *c, int ticks_left) {
    int seconds = (ticks_left * TICK_MS + 999) / 1000;
    const Tile *status = &banner[STATUS_COUNTDOWN + seconds];
    int width = countdown_width(ticks_left);
    int cap = moving_tip.w;
    int tip_x = progress.x + width - cap;
    if (ticks_left == COUNTDOWN_TICKS || (ticks_left * TICK_MS) % 1000 == 0) {
        draw_tile(c, status);
        if (width == 0) return;
        if (width == progress.w) {
            draw_tile(c, &progress);
            return;
        }
        draw_slice(c, &progress, 0, 0, width - cap, progress.h, progress.x, progress.y);
    } else {
        int old_width = countdown_width(ticks_left + 1);
        if (old_width == width) return;
        int tail_x = progress.x + width;
        draw_slice(c, status, tail_x - status->x, progress.y - status->y,
                   old_width - width, progress.h, tail_x, progress.y);
    }
    draw_slice(c, &moving_tip, 0, 0, cap, progress.h, tip_x, progress.y);
}

/* ===================== UEFI Entry Point ===================== */
#ifndef HOST_PREVIEW

static EFI_GUID gEfiGopGuid = {
    0x9042A9DEU, 0x23DCU, 0x4A38U, {0x96U, 0xFBU, 0x7AU, 0xDEU, 0xD0U, 0x80U, 0x51U, 0x6AU}
};
static EFI_GUID gEfiSimpleTextInputGuid = {
    0x387477C1U, 0x69C7U, 0x11D2U, {0x8EU, 0x39U, 0x00U, 0xA0U, 0xC9U, 0x69U, 0x72U, 0x3BU}
};
static EFI_GUID gEfiLoadedImageGuid = {
    0x5B1B31A1U, 0x9562U, 0x11D2U, {0x8EU, 0x3FU, 0x00U, 0xA0U, 0xC9U, 0x69U, 0x72U, 0x3BU}
};
static EFI_GUID gEfiSimpleFileSystemGuid = {
    0x964E5B22U, 0x6459U, 0x11D2U, {0x8EU, 0x39U, 0x00U, 0xA0U, 0xC9U, 0x69U, 0x72U, 0x3BU}
};
static EFI_GUID gUniXNULoaderProtocolGuid = {
    0x0F0A492EU, 0x5A6AU, 0x49F6U, {0xA1U, 0xBFU, 0x74U, 0x3CU, 0x87U, 0xABU, 0x1CU, 0xFEU}
};

static CHAR16 kRotCfgPath[] = {
    '\\','E','F','I','\\','U','n','i','X','N','U','\\','b','a','l','d','u','r','_','g','u','i','.','c','f','g', 0
};
static CHAR16 kOsCfgPath[] = {
    '\\','E','F','I','\\','U','n','i','X','N','U','\\','b','a','l','d','u','r','_','o','s','.','c','f','g', 0
};
static CHAR16 kUniXnuTomlPath[] = {
    '\\','E','F','I','\\','U','n','i','X','N','U','\\','u','n','i','x','n','u','.','t','o','m','l', 0
};
static CHAR16 kAssetPath[] = L"\\EFI\\UniXNU\\Drivers\\menu_assets.rgb";
static CHAR16 kPrefPath[] = L"\\EFI\\UniXNU\\baldur_pref.cfg";

static EFI_FILE_PROTOCOL *open_esp_root_with_handle(EFI_HANDLE img, EFI_SYSTEM_TABLE *st, EFI_HANDLE *out_vol) {
    if (out_vol) *out_vol = NULL;
    if (!st || !st->BootServices) return NULL;
    EFI_BOOT_SERVICES *bs = st->BootServices;

    /* 1. Fast path: ImageHandle -> LoadedImage -> DeviceHandle -> SimpleFileSystem */
    if (img && bs->HandleProtocol) {
        EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
        if (!EFI_ERROR(bs->HandleProtocol(img, &gEfiLoadedImageGuid, (void **)&li)) &&
            li && li->DeviceHandle) {
            EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;
            if (!EFI_ERROR(bs->HandleProtocol(li->DeviceHandle, &gEfiSimpleFileSystemGuid, (void **)&sfs)) &&
                sfs && sfs->OpenVolume) {
                EFI_FILE_PROTOCOL *root = NULL;
                if (!EFI_ERROR(sfs->OpenVolume(sfs, &root)) && root) {
                    if (out_vol) *out_vol = li->DeviceHandle;
                    return root;
                }
            }
        }
    }

    /* 2. Fallback: scan all SimpleFileSystem volumes for \EFI\UniXNU\unixnu.toml */
    if (bs->LocateHandleBuffer && bs->HandleProtocol) {
        EFI_HANDLE *handles = NULL;
        UINTN count = 0;
        if (!EFI_ERROR(bs->LocateHandleBuffer(ByProtocol, &gEfiSimpleFileSystemGuid, NULL, &count, &handles)) && handles) {
            EFI_FILE_PROTOCOL *found = NULL;
            EFI_HANDLE found_vol = NULL;
            for (UINTN i = 0; i < count; i++) {
                EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;
                if (EFI_ERROR(bs->HandleProtocol(handles[i], &gEfiSimpleFileSystemGuid, (void **)&sfs)) || !sfs || !sfs->OpenVolume) {
                    continue;
                }
                EFI_FILE_PROTOCOL *root = NULL;
                if (EFI_ERROR(sfs->OpenVolume(sfs, &root)) || !root || !root->Open) {
                    continue;
                }
                EFI_FILE_PROTOCOL *probe = NULL;
                if (!EFI_ERROR(root->Open(root, &probe, kUniXnuTomlPath, EFI_FILE_MODE_READ, 0)) && probe) {
                    if (probe->Close) probe->Close(probe);
                    found = root;
                    found_vol = handles[i];
                    break;
                }
                if (root->Close) root->Close(root);
            }
            if (bs->FreePool) bs->FreePool(handles);
            if (found) {
                if (out_vol) *out_vol = found_vol;
                return found;
            }
        }
    }
    return NULL;
}

static EFI_FILE_PROTOCOL *open_esp_root(EFI_HANDLE img, EFI_SYSTEM_TABLE *st) {
    return open_esp_root_with_handle(img, st, NULL);
}

static void close_assets(EFI_BOOT_SERVICES *bs) {
    if (art.file) art.file->Close(art.file);
    if (art.buffer) bs->FreePool(art.buffer);
    memset(&art, 0, sizeof(art));
}

static int open_assets(EFI_HANDLE img, EFI_SYSTEM_TABLE *st) {
    EFI_BOOT_SERVICES *bs = st->BootServices;
    if (!bs->AllocatePool || !bs->FreePool || tip_bytes() >= ASSET_POOL_BYTES) return 0;
    EFI_FILE_PROTOCOL *root = open_esp_root(img, st);
    if (!root) return 0;
    EFI_FILE_PROTOCOL *file = NULL;
    int opened = root->Open &&
                 !EFI_ERROR(root->Open(root, &file, kAssetPath, EFI_FILE_MODE_READ, 0));
    root->Close(root);
    if (!opened || !file) return 0;
    art.file = file;
    void *pool = NULL;
    if (!file->Read || !file->SetPosition ||
        EFI_ERROR(bs->AllocatePool(2U, ASSET_POOL_BYTES, &pool)) || !pool) {
        close_assets(bs);
        return 0;
    }
    art.buffer = pool;
    /* The tip ends the file. Check it before drawing anything on a short read. */
    if (!read_asset_block(moving_tip.offset, tip_bytes(),
                          art.buffer + ASSET_POOL_BYTES - tip_bytes())) {
        close_assets(bs);
        return 0;
    }
    return 1;
}

static UINTN read_config(EFI_HANDLE img, EFI_SYSTEM_TABLE *st, CHAR16 *path, char *buf, UINTN cap) {
    EFI_FILE_PROTOCOL *root = open_esp_root(img, st);
    if (!root) return 0;

    UINTN sz = 0;
    EFI_FILE_PROTOCOL *f = NULL;
    if (root->Open && !EFI_ERROR(root->Open(root, &f, path, EFI_FILE_MODE_READ, 0)) && f) {
        sz = cap;
        if (!f->Read || EFI_ERROR(f->Read(f, &sz, buf))) sz = 0;
        if (f->Close) f->Close(f);
    }
    if (root->Close) root->Close(root);
    return sz;
}

/* Each preference has its own file. Older menus read and write only rot=N. */
static char load_setting(EFI_HANDLE img, EFI_SYSTEM_TABLE *st, CHAR16 *path, const char *key) {
    char buf[6];
    UINTN sz = read_config(img, st, path, buf, sizeof(buf));
    if (sz < 5 || buf[0] != key[0] || buf[1] != key[1] || buf[2] != key[2] || buf[3] != '=') return 0;
    if (path == kOsCfgPath && (sz != sizeof(buf) || buf[5] != '\n')) return 0;
    return buf[4];
}

static int save_setting(EFI_HANDLE img, EFI_SYSTEM_TABLE *st, CHAR16 *path, const char *key, char value) {
    EFI_FILE_PROTOCOL *root = open_esp_root(img, st);
    if (!root) return 0;

    int ok = 0;
    EFI_FILE_PROTOCOL *f = NULL;
    if (root->Open &&
        !EFI_ERROR(root->Open(root, &f, path,
                              EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0)) && f) {
        char data[6] = { key[0], key[1], key[2], '=', value, '\n' };
        UINTN sz = sizeof(data);
        ok = (!f->SetPosition || !EFI_ERROR(f->SetPosition(f, 0))) &&
             f->Write && !EFI_ERROR(f->Write(f, &sz, data)) && sz == sizeof(data) &&
             (!f->Flush || !EFI_ERROR(f->Flush(f)));
        if (f->Close && EFI_ERROR(f->Close(f))) ok = 0;
    }
    if (ok && root->Flush) (void)root->Flush(root);
    if (root->Close) root->Close(root);
    return ok;
}

static int parse_toml_quoted_value(const char *toml, UINTN toml_len, const char *key, char *out, UINTN out_cap) {
    UINTN klen = 0;
    while (key[klen]) klen++;
    int in_macos = 0;
    UINTN pos = 0;
    while (pos < toml_len) {
        UINTN line_start = pos;
        while (pos < toml_len && toml[pos] != '\n' && toml[pos] != '\r') pos++;
        UINTN line_end = pos;
        while (pos < toml_len && (toml[pos] == '\n' || toml[pos] == '\r')) pos++;

        while (line_start < line_end && (toml[line_start] == ' ' || toml[line_start] == '\t')) line_start++;
        UINTN llen = line_end - line_start;
        if (llen == 0 || toml[line_start] == '#') continue;

        if (toml[line_start] == '[') {
            /* New section header */
            if (in_macos) break;
            continue;
        }

        /* Check for id = "macos" */
        if (!in_macos) {
            if (llen >= 2 && toml[line_start] == 'i' && toml[line_start + 1] == 'd') {
                UINTN p = line_start + 2;
                while (p < line_end && (toml[p] == ' ' || toml[p] == '\t')) p++;
                if (p < line_end && toml[p] == '=') {
                    p++;
                    while (p < line_end && (toml[p] == ' ' || toml[p] == '\t')) p++;
                    if (p + 7 <= line_end &&
                        toml[p] == '"' && toml[p+1] == 'm' && toml[p+2] == 'a' &&
                        toml[p+3] == 'c' && toml[p+4] == 'o' && toml[p+5] == 's' && toml[p+6] == '"') {
                        in_macos = 1;
                    }
                }
            }
            continue;
        }

        /* Inside [[entry]] id = "macos": match key = "..." */
        if (llen > klen) {
            int match = 1;
            for (UINTN i = 0; i < klen; i++) {
                if (toml[line_start + i] != key[i]) { match = 0; break; }
            }
            if (!match) continue;
            UINTN p = line_start + klen;
            while (p < line_end && (toml[p] == ' ' || toml[p] == '\t')) p++;
            if (p >= line_end || toml[p] != '=') continue;
            p++;
            while (p < line_end && (toml[p] == ' ' || toml[p] == '\t')) p++;
            if (p >= line_end || toml[p] != '"') continue;
            p++;
            UINTN o = 0;
            while (p < line_end && toml[p] != '"') {
                char ch = toml[p++];
                if (ch == '\\' && p < line_end) ch = toml[p++];
                if (o + 1 < out_cap) out[o++] = ch;
            }
            out[o] = '\0';
            return 1;
        }
    }
    return 0;
}

static void build_esp_path16(const char *rel_or_abs, CHAR16 *out, UINTN out_cap) {
    UINTN o = 0;
    if (rel_or_abs[0] != '\\' && rel_or_abs[0] != '/') {
        const char *pfx = "\\EFI\\UniXNU\\";
        for (UINTN i = 0; pfx[i] && o + 1 < out_cap; i++) out[o++] = (CHAR16)pfx[i];
    }
    for (UINTN i = 0; rel_or_abs[i] && o + 1 < out_cap; i++) {
        char c = rel_or_abs[i];
        out[o++] = (CHAR16)(c == '/' ? '\\' : c);
    }
    out[o] = 0;
}

/*
 * Directly invoke DarwinBoot via UNIXNU_LOADER_PROTOCOL so UniXNU's built-in
 * Menu.c never draws or runs after BaldurBootGui.efi. Returns only on error
 * (in which case EfiMain falls back cleanly to UniXNU).
 */
static void try_direct_boot_macos(EFI_HANDLE img, EFI_SYSTEM_TABLE *st) {
    if (!st || !st->BootServices || !st->BootServices->LocateProtocol) return;
    EFI_BOOT_SERVICES *bs = st->BootServices;

    UNIXNU_LOADER_PROTOCOL *loader = NULL;
    if (EFI_ERROR(bs->LocateProtocol(&gUniXNULoaderProtocolGuid, NULL, (void **)&loader)) ||
        !loader || !loader->Boot) {
        return;
    }

    EFI_HANDLE vol_handle = NULL;
    EFI_FILE_PROTOCOL *root = open_esp_root_with_handle(img, st, &vol_handle);
    if (!root || !vol_handle) {
        if (root && root->Close) root->Close(root);
        return;
    }

    static char toml_buf[4096];
    UINTN toml_sz = sizeof(toml_buf) - 1;
    int have_toml = 0;
    EFI_FILE_PROTOCOL *tf = NULL;
    if (root->Open && !EFI_ERROR(root->Open(root, &tf, kUniXnuTomlPath, EFI_FILE_MODE_READ, 0)) && tf) {
        if (tf->Read && !EFI_ERROR(tf->Read(tf, &toml_sz, toml_buf)) && toml_sz > 0) {
            toml_buf[toml_sz] = '\0';
            have_toml = 1;
        }
        if (tf->Close) tf->Close(tf);
    }

    static char kpath_a[256], initrd_a[256], args_a[1024];
    static CHAR16 kpath_w[256], initrd_w[256], args_w[1024];
    int has_kpath  = have_toml && parse_toml_quoted_value(toml_buf, toml_sz, "path",   kpath_a,  sizeof(kpath_a));
    int has_initrd = have_toml && parse_toml_quoted_value(toml_buf, toml_sz, "initrd", initrd_a, sizeof(initrd_a));
    int has_args   = have_toml && parse_toml_quoted_value(toml_buf, toml_sz, "args",   args_a,   sizeof(args_a));

    if (has_kpath) {
        build_esp_path16(kpath_a, kpath_w, 256);
    } else {
        build_esp_path16("Payloads/kernel.macho", kpath_w, 256);
    }

    if (has_args) {
        UINTN i = 0;
        for (; args_a[i] && i + 1 < 1024; i++) args_w[i] = (CHAR16)(uint8_t)args_a[i];
        args_w[i] = 0;
    }

    void *ramdisk_buf = NULL;
    UINTN ramdisk_sz = 0;
    if (has_initrd && initrd_a[0] != '\0' && bs->AllocatePool) {
        build_esp_path16(initrd_a, initrd_w, 256);
        EFI_FILE_PROTOCOL *rf = NULL;
        if (root->Open && !EFI_ERROR(root->Open(root, &rf, initrd_w, EFI_FILE_MODE_READ, 0)) && rf) {
            UINTN cap = 0;
            uint64_t file_sz = 0;
            if (rf->SetPosition && rf->GetPosition &&
                !EFI_ERROR(rf->SetPosition(rf, ~0ULL)) &&
                !EFI_ERROR(rf->GetPosition(rf, &file_sz)) &&
                !EFI_ERROR(rf->SetPosition(rf, 0)) &&
                file_sz > 0 && file_sz <= (64ULL * 1024ULL * 1024ULL)) {
                cap = (UINTN)file_sz;
            } else if (!rf->SetPosition || !rf->GetPosition) {
                cap = 65536;
            }
            if (cap > 0 && !EFI_ERROR(bs->AllocatePool(2U, cap, &ramdisk_buf)) && ramdisk_buf) {
                UINTN got = 0;
                int ok = 1;
                while (got < cap) {
                    UINTN chunk = cap - got;
                    if (!rf->Read || EFI_ERROR(rf->Read(rf, &chunk, (uint8_t *)ramdisk_buf + got))) {
                        ok = 0;
                        break;
                    }
                    if (chunk == 0) break;
                    got += chunk;
                }
                if (ok && got > 0 && (file_sz == 0 || got == cap)) {
                    ramdisk_sz = got;
                } else {
                    if (bs->FreePool) bs->FreePool(ramdisk_buf);
                    ramdisk_buf = NULL;
                }
            }
            if (rf->Close) rf->Close(rf);
        }
    }

    if (root->Close) root->Close(root);

    UNIXNU_LOADER_BOOT_REQUEST req;
    memset(&req, 0, sizeof(req));
    req.Volume      = vol_handle;
    req.KernelPath  = kpath_w;
    req.BootArgs    = has_args ? args_w : NULL;
    req.Ramdisk     = ramdisk_buf;
    req.RamdiskSize = ramdisk_sz;

    /* On success, DarwinBoot calls ExitBootServices() and jumps straight into XNU (never returns). */
    (void)loader->Boot(loader, &req);

    if (ramdisk_buf && bs->FreePool) {
        bs->FreePool(ramdisk_buf);
    }
}

#define MAX_INPUTS 16

static int collect_inputs(EFI_SYSTEM_TABLE *st, EFI_SIMPLE_TEXT_INPUT_PROTOCOL **out, int max_n) {
    int n = 0;
    if (st->ConIn && n < max_n) {
        out[n++] = st->ConIn;
    }
    EFI_HANDLE *handles = NULL;
    UINTN count = 0;
    if (st->BootServices && st->BootServices->LocateHandleBuffer &&
        !EFI_ERROR(st->BootServices->LocateHandleBuffer(ByProtocol, &gEfiSimpleTextInputGuid, NULL, &count, &handles))) {
        for (UINTN i = 0; i < count && n < max_n; i++) {
            EFI_SIMPLE_TEXT_INPUT_PROTOCOL *proto = NULL;
            if (!EFI_ERROR(st->BootServices->HandleProtocol(handles[i], &gEfiSimpleTextInputGuid, (void **)&proto)) && proto) {
                int dup = 0;
                for (int j = 0; j < n; j++) {
                    if (out[j] == proto) { dup = 1; break; }
                }
                if (!dup) out[n++] = proto;
            }
        }
        if (handles && st->BootServices->FreePool) {
            st->BootServices->FreePool(handles);
        }
    }
    return n;
}

static void drain_inputs(EFI_SIMPLE_TEXT_INPUT_PROTOCOL **inputs, int n) {
    EFI_INPUT_KEY k;
    for (int i = 0; i < n; i++) {
        if (!inputs[i] || !inputs[i]->ReadKeyStroke) continue;
        for (int limit = 0; limit < 32; limit++) {
            if (EFI_ERROR(inputs[i]->ReadKeyStroke(inputs[i], &k))) break;
        }
    }
}

static int poll_key(EFI_SIMPLE_TEXT_INPUT_PROTOCOL **inputs, int n, EFI_INPUT_KEY *out) {
    for (int i = 0; i < n; i++) {
        if (!inputs[i] || !inputs[i]->ReadKeyStroke) continue;
        if (!EFI_ERROR(inputs[i]->ReadKeyStroke(inputs[i], out))) {
            return 1;
        }
    }
    return 0;
}

/*
 * SM8850 (kaanapali / TB323FU) USB30 GDSC + clock cold-start before entering macOS.
 * Fixes Sm8750UsbHost "baldur boot start FAILED (the core is not powered/clocked)"
 * when booting untethered from ColorOS (where UEFI leaves GCC_USB30_PRIM_GDSC
 * collapsed at 0x0222f801). Register offsets verified from TB323FU live.dts / BaldurUsbBoard.h.
 *
 * IMPORTANT: boot_b MemoryMapLib only maps UFS_GCC (0x00177000), NOT USB30 GCC (0x00139000).
 * We MUST dynamically map 0x00139000 via EFI_DXE_SERVICES / EFI_CPU_ARCH_PROTOCOL and
 * hardware-verify translation with AT S1E1R + PAR_EL1 before any MMIO access so we can NEVER
 * trigger an ArmCpuDxe Synchronous Exception!
 */
static inline uint32_t mmio_rd32(uint64_t pa) {
    uint32_t v;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(pa) : "memory");
    return v;
}

static inline void mmio_wr32(uint64_t pa, uint32_t v) {
    __asm__ volatile("str %w0, [%1]\n dsb sy" : : "r"(v), "r"(pa) : "memory");
}

static int is_va_mapped_el1(uint64_t addr) {
    uint64_t cur_el = 0;
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(cur_el));
    if (((cur_el >> 2) & 3ULL) != 1ULL) {
        return 0;
    }
    uint64_t sctlr = 0;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    if ((sctlr & 1ULL) == 0ULL) {
        return 1; /* MMU off => flat physical */
    }
    uint64_t par = 1ULL;
    __asm__ volatile(
        "at s1e1r, %1\n"
        "isb\n"
        "mrs %0, par_el1\n"
        : "=r"(par)
        : "r"(addr)
        : "memory"
    );
    return (par & 1ULL) == 0ULL;
}

/* PMK8850 SDAM2 on TB323FU. The v8 arbiter and its channels are already in
 * the firmware's AOSS map. Never create mappings to probe other hardware.
 * The board-specific opt-in file is required before any SPMI access here. */
#define SPMI_CORE       0x0C400000ULL
#define SPMI_MAP        0x0C403000ULL
#define SPMI_OWNER      0x0C42A000ULL
#define SPMI_OBSERVER   0x0C4C0000ULL
#define SPMI_CHANNELS   0x0C900000ULL
#define SPMI_BUS0_MAX_APIDS 2048U
#define SPMI_MAX_APIDS  8192U
#define SDAM2_PPID      0x071U
#define SDAM2_PREF      0xB8U
#define PREF_TAG        0xD4U

typedef struct {
    char rot;
    char os;
    int use_sdam;
    int readable;
    uint16_t record;
} MenuPrefs;

static int spmi_done(uint64_t base, EFI_BOOT_SERVICES *bs) {
    for (unsigned us = 0; us < 1000; us++) {
        uint32_t status = mmio_rd32(base + 0x08);
        if (status & 1U) return (status & 0x0EU) == 0;
        if (!bs->Stall || EFI_ERROR(bs->Stall(1))) break;
    }
    return 0;
}

static int spmi_read_pair(uint64_t base, unsigned reg, EFI_BOOT_SERVICES *bs, uint16_t *out) {
    mmio_wr32(base, (1U << 27) | (reg << 4) | 1U); /* ExtReadL, two bytes */
    if (!spmi_done(base, bs)) return 0;
    *out = (uint16_t)mmio_rd32(base + 0x18);
    return 1;
}

/* Resolve the EE0 channel again before every write, including the TYPE /
 * SUBTYPE cross-check used by the board's RTC driver. */
static int sdam_channels(EFI_BOOT_SERVICES *bs, uint64_t *observer, uint64_t *channel) {
    if (!is_va_mapped_el1(SPMI_CORE) || (mmio_rd32(SPMI_CORE) >> 28) != 8) return 0;
    uint32_t count = mmio_rd32(SPMI_CORE + 4) & 0x1FFFU;
    uint32_t bus1 = mmio_rd32(SPMI_CORE + 8) & 0x1FFFU;
    if (!count || count > SPMI_BUS0_MAX_APIDS || count + bus1 > SPMI_MAX_APIDS) return 0;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t map = SPMI_MAP + 4ULL * i;
        if ((map & 0xFFFU) == 0 && !is_va_mapped_el1(map)) return 0;
        if ((mmio_rd32(map) & 0x1FFFU) != SDAM2_PPID) continue;
        uint64_t owner = SPMI_OWNER + 4ULL * i;
        if (!is_va_mapped_el1(owner) || (mmio_rd32(owner) & 7U) != 0) continue;
        uint64_t obs = SPMI_OBSERVER + 0x20ULL * i;
        uint64_t chn = SPMI_CHANNELS + 0x200ULL * i;
        if (!is_va_mapped_el1(obs) || !is_va_mapped_el1(chn)) continue;
        uint16_t kind, checked, header;
        if (spmi_read_pair(obs, 0x04, bs, &kind) && (kind & 0xFFU) && kind != 0xFFFFU &&
            spmi_read_pair(chn, 0x04, bs, &checked) && checked == kind &&
            spmi_read_pair(obs, 0x44, bs, &header) && (header & 0xFFU) == 4) {
            *observer = obs;
            *channel = chn;
            return 1;
        }
    }
    return 0;
}

/* Two bytes in one transaction. Accept only blank storage or a tagged value
 * with its complement. An unexpected or changed record belongs to someone else. */
static int sdam_read_prefs(EFI_BOOT_SERVICES *bs, uint16_t *record, uint64_t *observer, uint64_t *channel) {
    if (!sdam_channels(bs, observer, channel) ||
        !spmi_read_pair(*observer, SDAM2_PREF, bs, record)) return 0;
    uint8_t tag = (uint8_t)*record;
    return *record == 0 || ((tag & 0xFCU) == PREF_TAG && (*record >> 8) == (tag ^ 0xFFU));
}

static MenuPrefs load_prefs(EFI_HANDLE img, EFI_SYSTEM_TABLE *st) {
    MenuPrefs prefs = {0};
    prefs.rot = load_setting(img, st, kRotCfgPath, "rot");
    prefs.os = load_setting(img, st, kOsCfgPath, "sys");
    static const char marker[] = "TB323FU-SDAM2-v1\n";
    char buf[sizeof(marker)];
    if (read_config(img, st, kPrefPath, buf, sizeof(buf)) != sizeof(marker) - 1) return prefs;
    for (UINTN i = 0; i < sizeof(marker) - 1; ++i) {
        if (buf[i] != marker[i]) return prefs;
    }
    prefs.use_sdam = 1;
    uint64_t observer, channel;
    prefs.readable = sdam_read_prefs(st->BootServices, &prefs.record, &observer, &channel);
    if (prefs.readable && prefs.record) {
        prefs.rot = (prefs.record & 1U) ? '2' : '1';
        prefs.os = (prefs.record & 2U) ? 'B' : 'A';
    }
    return prefs;
}

static int save_prefs(EFI_HANDLE img, EFI_SYSTEM_TABLE *st, MenuPrefs *prefs, char rot, char os) {
    if (prefs->use_sdam) {
        uint64_t observer, channel;
        uint16_t before, after;
        EFI_BOOT_SERVICES *bs = st->BootServices;
        if (!prefs->readable || !sdam_read_prefs(bs, &before, &observer, &channel) ||
            before != prefs->record) return 0;
        uint8_t tag = PREF_TAG | (rot == '2' ? 1U : 0U) | (os == 'B' ? 2U : 0U);
        uint16_t next = tag | ((tag ^ 0xFFU) << 8);
        if (next != before) {
            mmio_wr32(channel + 0x10, next);
            mmio_wr32(channel, (SDAM2_PREF << 4) | 1U); /* ExtWriteL, two bytes */
            if (!spmi_done(channel, bs) || !spmi_read_pair(observer, SDAM2_PREF, bs, &after) ||
                after != next) return 0;
            prefs->record = after;
        }
    } else {
        if (rot != prefs->rot && !save_setting(img, st, kRotCfgPath, "rot", rot)) return 0;
        if (os != prefs->os && !save_setting(img, st, kOsCfgPath, "sys", os)) return 0;
    }
    prefs->rot = rot;
    prefs->os = os;
    return 1;
}

static int guid_eq(const EFI_GUID *a, const EFI_GUID *b) {
    if (a->Data1 != b->Data1 || a->Data2 != b->Data2 || a->Data3 != b->Data3) return 0;
    for (int i = 0; i < 8; i++) {
        if (a->Data4[i] != b->Data4[i]) return 0;
    }
    return 1;
}

static int ensure_mmio_page_mapped(EFI_SYSTEM_TABLE *st, uint64_t pa) {
    uint64_t page = pa & ~0xFFFULL;
    if (is_va_mapped_el1(page)) return 1;

    /* 1. Try EFI_DXE_SERVICES: AddMemorySpace(MMIO) + SetMemorySpaceAttributes(UC) */
    if (st && st->ConfigurationTable && st->NumberOfTableEntries > 0) {
        EFI_GUID dxe_guid = { 0x05AD34BAU, 0x6F02U, 0x4214U, { 0x95U, 0x2EU, 0x4DU, 0xA0U, 0x39U, 0x8EU, 0x2BU, 0xB9U } };
        EFI_DXE_SERVICES *dxe = NULL;
        for (UINTN i = 0; i < st->NumberOfTableEntries; i++) {
            if (guid_eq(&st->ConfigurationTable[i].VendorGuid, &dxe_guid)) {
                dxe = (EFI_DXE_SERVICES *)st->ConfigurationTable[i].VendorTable;
                break;
            }
        }
        if (dxe && dxe->Hdr.Signature == 0x565245535F455844ULL) {
            if (dxe->AddMemorySpace) {
                /* EfiGcdMemoryTypeMemoryMappedIo = 3, EFI_MEMORY_UC = 1 */
                (void)dxe->AddMemorySpace(3U, page, 0x1000ULL, 0x1ULL);
            }
            if (dxe->SetMemorySpaceAttributes) {
                (void)dxe->SetMemorySpaceAttributes(page, 0x1000ULL, 0x1ULL);
            }
        }
    }
    if (is_va_mapped_el1(page)) return 1;

    /* 2. Fallback: EFI_CPU_ARCH_PROTOCOL->SetMemoryAttributes(UC | XP) */
    if (st && st->BootServices && st->BootServices->LocateProtocol) {
        EFI_GUID cpu_guid = { 0x26BACCB1U, 0x6F42U, 0x11D4U, { 0xBCU, 0xE7U, 0x00U, 0x80U, 0xC7U, 0x3CU, 0x88U, 0x81U } };
        EFI_CPU_ARCH_PROTOCOL *cpu = NULL;
        if (!EFI_ERROR(st->BootServices->LocateProtocol(&cpu_guid, NULL, (void **)&cpu)) &&
            cpu && cpu->SetMemoryAttributes) {
            (void)cpu->SetMemoryAttributes(cpu, page, 0x1000ULL, 0x1ULL);
            if (!is_va_mapped_el1(page)) {
                (void)cpu->SetMemoryAttributes(cpu, page, 0x1000ULL, 0x4001ULL); /* UC | XP */
            }
        }
    }

    return is_va_mapped_el1(page);
}

/* Returns: 2=already on, 1=powered on now, -1=unmapped (skipped safely), 0=hw skip/fail */
static int baldur_power_on_usb30(EFI_SYSTEM_TABLE *st) {
    EFI_BOOT_SERVICES *bs = st ? st->BootServices : NULL;

    /* Verify TCSR + GCC_USB30 pages are hardware-mapped before touching any MMIO */
    if (!ensure_mmio_page_mapped(st, 0x01FC6000ULL) ||
        !ensure_mmio_page_mapped(st, 0x01FD5000ULL) ||
        !ensure_mmio_page_mapped(st, 0x00139000ULL)) {
        return -1;
    }

    if (mmio_rd32(0x01FC6000ULL) != 0xFU) return 0;

    const uint64_t gcc = 0x00139000ULL;
    const uint64_t tcsr_hs = 0x01FD505CULL;

    uint32_t gdsc = mmio_rd32(gcc + 0x04ULL);
    if (!(gdsc & 1U) && (gdsc & (1U << 31))) {
        /* Already powered on */
        return 2;
    }

    /* 1. Un-collapse USB30_PRIM GDSC (clear SW_COLLAPSE bit 0) */
    mmio_wr32(gcc + 0x04ULL, gdsc & ~1U);
    int gdsc_ok = 0;
    for (int i = 0; i < 500; i++) {
        if ((mmio_rd32(gcc + 0x08ULL) & (1U << 16)) || (mmio_rd32(gcc + 0x04ULL) & (1U << 31))) {
            gdsc_ok = 1;
            break;
        }
        if (bs && bs->Stall) bs->Stall(10U);
    }
    if (!gdsc_ok) return 0;

    /* 2. Brief USB30_PRIM BCR reset (20 us assert, 20 us deassert) */
    mmio_wr32(gcc + 0x00ULL, mmio_rd32(gcc + 0x00ULL) | 1U);
    if (bs && bs->Stall) bs->Stall(20U);
    mmio_wr32(gcc + 0x00ULL, mmio_rd32(gcc + 0x00ULL) & ~1U);
    if (bs && bs->Stall) bs->Stall(20U);

    /* 3. Enable SM8850 USB30 branch clocks: CfgNoc, Aggre, Master, Sleep, Utmi */
    static const uint32_t kBranches[5] = { 0x90U, 0x94U, 0x18U, 0x28U, 0x2CU };
    for (int b = 0; b < 5; b++) {
        uint64_t reg = gcc + (uint64_t)kBranches[b];
        mmio_wr32(reg, mmio_rd32(reg) | 1U);
        if (!(mmio_rd32(reg) & 2U)) {
            for (int w = 0; w < 1000; w++) {
                if (!(mmio_rd32(reg) & (1U << 31))) break;
                if (bs && bs->Stall) bs->Stall(10U);
            }
        }
    }

    /* 4. Ensure Master RCG (0x34/0x38 -> 200 MHz = 0x105) and UTMI RCG (0x4C/0x50 -> TCXO = 0) */
    {
        uint32_t cfg = mmio_rd32(gcc + 0x38ULL);
        if ((cfg & 0x71FU) != 0x105U) {
            mmio_wr32(gcc + 0x38ULL, (cfg & ~0x71FU) | 0x105U);
            mmio_wr32(gcc + 0x34ULL, mmio_rd32(gcc + 0x34ULL) | 1U);
            for (int w = 0; w < 100; w++) {
                if (!(mmio_rd32(gcc + 0x34ULL) & 1U)) break;
                if (bs && bs->Stall) bs->Stall(5U);
            }
        }
    }
    {
        uint32_t cfg = mmio_rd32(gcc + 0x50ULL);
        if ((cfg & 0x71FU) != 0U && (cfg & 0x71FU) != 1U) {
            mmio_wr32(gcc + 0x50ULL, cfg & ~0x71FU);
            mmio_wr32(gcc + 0x4CULL, mmio_rd32(gcc + 0x4CULL) | 1U);
            for (int w = 0; w < 100; w++) {
                if (!(mmio_rd32(gcc + 0x4CULL) & 1U)) break;
                if (bs && bs->Stall) bs->Stall(5U);
            }
        }
    }

    /* 5. Enable SM8850 TCSR USB2 refclk (0x01fd505c bit 0) */
    mmio_wr32(tcsr_hs, mmio_rd32(tcsr_hs) | 1U);
    if (bs && bs->Stall) bs->Stall(2000U);

    return (mmio_rd32(gcc + 0x04ULL) & (1U << 31)) ? 1 : 0;
}

EFI_STATUS EfiMain(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    if (!SystemTable || !SystemTable->BootServices) {
        return EFI_SUCCESS;
    }

    EFI_BOOT_SERVICES *bs = SystemTable->BootServices;
    EFI_RUNTIME_SERVICES *rt = SystemTable->RuntimeServices;

    /* Disable UEFI watchdog timer while in boot picker */
    if (bs->SetWatchdogTimer) {
        bs->SetWatchdogTimer(0, 0, 0, NULL);
    }

    /* Locate Graphics Output Protocol */
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = NULL;
    if (!bs->LocateProtocol || EFI_ERROR(bs->LocateProtocol(&gEfiGopGuid, NULL, (void **)&gop)) ||
        !gop || !gop->Mode || !gop->Mode->Info || !gop->Mode->FrameBufferBase) {
        /* Defensive fallback: never hang if GOP is absent */
        return EFI_SUCCESS;
    }

    Canvas cv;
    cv.fb        = (volatile uint32_t *)(uintptr_t)gop->Mode->FrameBufferBase;
    cv.phys_w    = gop->Mode->Info->HorizontalResolution;
    cv.phys_h    = gop->Mode->Info->VerticalResolution;
    cv.stride    = gop->Mode->Info->PixelsPerScanLine;
    cv.pixel_fmt = gop->Mode->Info->PixelFormat;
    cv.r_shift   = mask_shift(gop->Mode->Info->PixelInformation.RedMask);
    cv.g_shift   = mask_shift(gop->Mode->Info->PixelInformation.GreenMask);
    cv.b_shift   = mask_shift(gop->Mode->Info->PixelInformation.BlueMask);

    MenuPrefs prefs = load_prefs(ImageHandle, SystemTable);
    if (cv.phys_w < cv.phys_h) {
        cv.rot_mode = prefs.rot == '2' ? 2 : 1;
        cv.log_w    = (int)cv.phys_h;
        cv.log_h    = (int)cv.phys_w;
    } else {
        cv.rot_mode = 0;
        cv.log_w    = (int)cv.phys_w;
        cv.log_h    = (int)cv.phys_h;
    }

    int selected = prefs.os == 'B' ? ITEM_MACOS : ITEM_ANDROID;
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL *inputs[MAX_INPUTS];
    int n_inputs = collect_inputs(SystemTable, inputs, MAX_INPUTS);

    /* Lazy ConIn can print a BDS warning on its first read. Paint over it. */
    drain_inputs(inputs, n_inputs);
    if (!open_assets(ImageHandle, SystemTable)) return EFI_SUCCESS;

    /* Give the user the full countdown after the glass background is visible. */
    int ticks_left = COUNTDOWN_TICKS;
    int paused = 0;
    draw_full_scene(&cv, selected);
    draw_countdown(&cv, ticks_left);
    if (art.failed) {
        close_assets(bs);
        return EFI_SUCCESS;
    }
    drain_inputs(inputs, n_inputs);

    /* Create 50 ms periodic timer so UEFI dispatches BaldurButtonsDxe polling cleanly */
    EFI_EVENT tick_ev = NULL;
    int has_timer = 0;
    if (bs->CreateEvent && bs->SetTimer && bs->WaitForEvent) {
        if (!EFI_ERROR(bs->CreateEvent(EVT_TIMER, TPL_APPLICATION, NULL, NULL, &tick_ev))) {
            if (!EFI_ERROR(bs->SetTimer(tick_ev, TimerPeriodic, (uint64_t)TICK_MS * 10000ULL))) {
                has_timer = 1;
            } else if (bs->CloseEvent) {
                bs->CloseEvent(tick_ev);
                tick_ev = NULL;
            }
        }
    }

    int chosen = -1;
    while (chosen < 0 && !art.failed) {
        /* A failed wait is not an elapsed tick. Fall back to a timed stall. */
        if (has_timer) {
            UINTN ev_idx = 0;
            if (EFI_ERROR(bs->WaitForEvent(1, &tick_ev, &ev_idx))) {
                if (bs->CloseEvent) bs->CloseEvent(tick_ev);
                has_timer = 0;
            }
        }
        if (!has_timer && (!bs->Stall || EFI_ERROR(bs->Stall((UINTN)TICK_MS * 1000U)))) {
            if (!paused) draw_tile(&cv, &banner[STATUS_PAUSED]);
            paused = 1;
        }

        /* Re-discover inputs lazily if none found yet */
        if (n_inputs == 0) {
            n_inputs = collect_inputs(SystemTable, inputs, MAX_INPUTS);
        }

        EFI_INPUT_KEY key;
        while (poll_key(inputs, n_inputs, &key)) {
            int prev = selected;
            if (key.ScanCode == SCAN_UP || key.ScanCode == SCAN_LEFT) {
                selected = (selected + ITEM_COUNT - 1) % ITEM_COUNT;
                paused = 1;
            } else if (key.ScanCode == SCAN_DOWN || key.ScanCode == SCAN_RIGHT) {
                selected = (selected + 1) % ITEM_COUNT;
                paused = 1;
            } else if (key.UnicodeChar == 0x000DU || key.UnicodeChar == 0x000AU || key.UnicodeChar == (CHAR16)' ') {
                chosen = selected;
                break;
            } else if (key.ScanCode == SCAN_ESC) {
                /* Flipping must never persist a highlighted but unconfirmed OS. */
                if (cv.rot_mode == 1) cv.rot_mode = 2;
                else if (cv.rot_mode == 2) cv.rot_mode = 1;
                int saved = cv.rot_mode != 0 &&
                            save_prefs(ImageHandle, SystemTable, &prefs, '0' + cv.rot_mode, prefs.os);
                paused = 1;
                draw_full_scene(&cv, selected);
                int status = cv.rot_mode == 2 ? STATUS_FLIPPED : STATUS_RESTORED;
                draw_tile(&cv, &banner[saved ? status : STATUS_FLIP_FAILED]);
                continue;
            }

            if (selected != prev) {
                change_selection(&cv, prev, selected);
            }
        }

        if (chosen >= 0) break;

        if (!paused) {
            ticks_left--;
            if (ticks_left <= 0) {
                chosen = selected;
                break;
            }
            /* Update smooth countdown bar every tick */
            draw_countdown(&cv, ticks_left);
        }
    }

    if (has_timer && tick_ev && bs->CloseEvent) {
        bs->CloseEvent(tick_ev);
    }
    if (art.failed) {
        close_assets(bs);
        return EFI_SUCCESS;
    }

    /* Only an explicit OS confirmation changes the preference. A read-only
     * ESP must not block boot, and shutdown must never become a default. */
    if (ticks_left > 0 && (chosen == ITEM_ANDROID || chosen == ITEM_MACOS)) {
        char next_os = chosen == ITEM_MACOS ? 'B' : 'A';
        if (next_os != prefs.os) {
            (void)save_prefs(ImageHandle, SystemTable, &prefs, prefs.rot, next_os);
        }
    }

    int status = chosen == ITEM_ANDROID ? STATUS_ANDROID : STATUS_OFF;
    if (chosen == ITEM_MACOS) {
        int usb_rc = baldur_power_on_usb30(SystemTable);
        status = STATUS_MACOS;
        if (usb_rc == 1) status = STATUS_USB_ON;
        if (usb_rc == 2) status = STATUS_USB_READY;
    }
    draw_tile(&cv, &banner[status]);
    close_assets(bs);
    if (chosen == ITEM_MACOS) {
        if (bs->Stall) bs->Stall(400000U);
        for (uint32_t y = 0; y < cv.phys_h; y++) {
            volatile uint32_t *row = cv.fb + (size_t)y * cv.stride;
            for (uint32_t x = 0; x < cv.phys_w; x++) row[x] = 0xFF000000U;
        }
        /* Boot macOS directly via DarwinBoot (skips UniXNU's built-in menu completely); falls back if Boot() fails. */
        try_direct_boot_macos(ImageHandle, SystemTable);
    } else if (rt && rt->ResetSystem) {
        if (bs->Stall) bs->Stall(150000U);
        if (chosen == ITEM_SHUTDOWN) {
            rt->ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0, NULL);
        } else {
            rt->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
            rt->ResetSystem(EfiResetWarm, EFI_SUCCESS, 0, NULL);
        }
    }

    return EFI_SUCCESS;
}

#else /* HOST_PREVIEW */
#include <stdio.h>
#include <stdlib.h>

static int preview_arg(const char *text, int maximum) {
    char *end;
    long value = strtol(text, &end, 10);
    return end == text || *end || value < 0 || value > maximum ? -1 : (int)value;
}

int main(int argc, char **argv) {
    const char *out_path = (argc > 1) ? argv[1] : "preview.ppm";
    int selected = argc > 2 ? preview_arg(argv[2], ITEM_COUNT - 1) : ITEM_ANDROID;
    int ticks = argc > 3 ? preview_arg(argv[3], COUNTDOWN_TICKS) : COUNTDOWN_TICKS * 3 / 4;
    int paused = argc > 4 ? preview_arg(argv[4], 1) : selected != ITEM_ANDROID;
    int rotation = argc > 5 ? preview_arg(argv[5], 2) : 0;
    if (argc > 6 || selected < 0 || ticks < 0 || paused < 0 || rotation < 0 ||
        (selected == ITEM_SHUTDOWN && !paused)) {
        fprintf(stderr, "Usage: %s output.ppm [selection 0-2] [ticks 0-%d] [paused 0-1] [rotation 0-2]\n"
                        "Shutdown (selection 2) requires a paused countdown.\n", argv[0], COUNTDOWN_TICKS);
        return 2;
    }

    FILE *assets = fopen("menu_assets.rgb", "rb");
    if (!assets) {
        perror("menu_assets.rgb");
        return 1;
    }
    size_t size = moving_tip.offset + 3U * moving_tip.w * moving_tip.h;
    menu_rgb = malloc(size);
    int valid = menu_rgb && fread(menu_rgb, 1, size, assets) == size &&
                fgetc(assets) == EOF && !ferror(assets);
    fclose(assets);
    if (!valid) {
        fprintf(stderr, "Expected %zu bytes in menu_assets.rgb\n", size);
        free(menu_rgb);
        return 1;
    }
    uint32_t *buf = calloc((size_t)CANVAS_W * CANVAS_H, sizeof(*buf));
    if (!buf) { free(menu_rgb); return 1; }
    Canvas cv = {0};
    cv.fb        = buf;
    cv.phys_w    = rotation ? CANVAS_H : CANVAS_W;
    cv.phys_h    = rotation ? CANVAS_W : CANVAS_H;
    cv.stride    = cv.phys_w;
    cv.pixel_fmt = 1; /* BGRR */
    cv.rot_mode  = rotation;
    cv.log_w     = CANVAS_W;
    cv.log_h     = CANVAS_H;

    /* Exercise the same incremental updates as a real boot. */
    int initial = paused ? ITEM_ANDROID : selected;
    draw_full_scene(&cv, initial);
    for (int t = COUNTDOWN_TICKS; t >= ticks; t--) draw_countdown(&cv, t);
    if (selected != initial) change_selection(&cv, initial, selected);
    else if (paused) draw_tile(&cv, &banner[STATUS_PAUSED]);
    free(menu_rgb);

    FILE *f = fopen(out_path, "wb");
    if (!f) { free(buf); return 1; }
    fprintf(f, "P6\n%u %u\n255\n", cv.phys_w, cv.phys_h);
    uint8_t row[CANVAS_W * 3];
    for (uint32_t y = 0; y < cv.phys_h; y++) {
        for (uint32_t x = 0; x < cv.phys_w; x++) {
            uint32_t p = buf[y * cv.stride + x];
            row[x * 3 + 0] = (uint8_t)(p >> 16);
            row[x * 3 + 1] = (uint8_t)(p >> 8);
            row[x * 3 + 2] = (uint8_t)p;
        }
        if (fwrite(row, 3, cv.phys_w, f) != cv.phys_w) break;
    }
    free(buf);
    int failed = ferror(f);
    if (fclose(f) || failed) return 1;
    printf("Rendered %ux%u preview to %s\n", cv.phys_w, cv.phys_h, out_path);
    return 0;
}
#endif
