/*
 * BaldurBootGui.efi — Freestanding AArch64 UEFI Graphical Dual-Boot Picker
 * Target: Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur)
 * Landscape (3040x1904 via sm8750-rotate=3 270° CW mapping on 1904x3040 GOP)
 *
 * Controls (via BaldurButtonsDxe.efi + any USB keyboard):
 *   Vol+ / Up / Left    : Previous option (pauses countdown)
 *   Vol- / Down / Right : Next option (pauses countdown)
 *   Power / Enter       : Confirm selected OS
 *   Vol+ & Vol- / Esc   : Flip screen 180° (if held inverted)
 *
 * Build UEFI .efi:
 *   clang -target aarch64-unknown-windows-msvc -ffreestanding -fno-stack-protector \
 *         -fno-builtin -mno-stack-arg-probe -mno-outline-atomics -fshort-wchar -O2 \
 *         -c baldur_boot_gui.c -o baldur_boot_gui.obj
 *   python3 coff2efi.py baldur_boot_gui.obj BaldurBootGui.efi
 *
 * Build Host Preview:
 *   clang -DHOST_PREVIEW -O2 baldur_boot_gui.c -o preview && ./preview preview.ppm
 */

#include <stdint.h>
#include <stddef.h>

/* ===================== Configuration ===================== */
#define COUNTDOWN_SECONDS  8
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

typedef struct {
    EFI_TABLE_HEADER Hdr;                 /* +0x00 */
    void *RaiseTPL;                       /* +0x18 */
    void *RestoreTPL;                     /* +0x20 */
    void *AllocatePages;                  /* +0x28 */
    void *FreePages;                      /* +0x30 */
    void *GetMemoryMap;                   /* +0x38 */
    void *AllocatePool;                   /* +0x40 */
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

static uint32_t mask_shift(uint32_t mask) {
    if (!mask) return 0;
    uint32_t s = 0;
    while ((mask & 1U) == 0) { mask >>= 1; s++; }
    return s;
}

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

static inline void put_px_raw(const Canvas *c, int lx, int ly, uint32_t packed) {
    if ((unsigned)lx >= (unsigned)c->log_w || (unsigned)ly >= (unsigned)c->log_h) return;
    uint32_t px, py;
    if (c->rot_mode == 1) {
        /* 270 deg CW (sm8750-rotate=3): matches Y700 Gen 5 standard landscape */
        px = (uint32_t)ly;
        py = (c->phys_h - 1U) - (uint32_t)lx;
    } else if (c->rot_mode == 2) {
        /* 90 deg CW (180 deg flip of rot_mode 1) */
        px = (c->phys_w - 1U) - (uint32_t)ly;
        py = (uint32_t)lx;
    } else {
        px = (uint32_t)lx;
        py = (uint32_t)ly;
    }
    c->fb[(uint64_t)py * c->stride + px] = packed;
}

static void fill_rect(const Canvas *c, int x, int y, int w, int h, uint32_t rgb) {
    if (w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = (x + w) > c->log_w ? c->log_w : (x + w);
    int y1 = (y + h) > c->log_h ? c->log_h : (y + h);
    uint32_t p = pack_rgb(c, rgb);

    if (c->rot_mode == 1) {
        /* Optimize sequential writes along physical X (= logical Y!) */
        for (int lx = x0; lx < x1; lx++) {
            uint32_t py = (c->phys_h - 1U) - (uint32_t)lx;
            volatile uint32_t *row = c->fb + (uint64_t)py * c->stride;
            for (int ly = y0; ly < y1; ly++) {
                row[ly] = p;
            }
        }
    } else if (c->rot_mode == 2) {
        for (int lx = x0; lx < x1; lx++) {
            volatile uint32_t *row = c->fb + (uint64_t)lx * c->stride;
            for (int ly = y0; ly < y1; ly++) {
                row[(c->phys_w - 1U) - (uint32_t)ly] = p;
            }
        }
    } else {
        for (int ly = y0; ly < y1; ly++) {
            volatile uint32_t *row = c->fb + (uint64_t)ly * c->stride;
            for (int lx = x0; lx < x1; lx++) {
                row[lx] = p;
            }
        }
    }
}

static void fill_rrect(const Canvas *c, int x, int y, int w, int h, int r, uint32_t rgb) {
    if (r <= 0) { fill_rect(c, x, y, w, h, rgb); return; }
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    /* Center horizontal band */
    fill_rect(c, x, y + r, w, h - 2 * r, rgb);
    /* Top and bottom rounded bands */
    int r2 = r * r;
    for (int dy = 0; dy < r; dy++) {
        int cy = r - 1 - dy;
        /* Find largest dx such that dx^2 + cy^2 <= r^2 */
        int dx = r;
        while (dx > 0 && (dx * dx + cy * cy) > r2) dx--;
        int inset = r - dx;
        fill_rect(c, x + inset, y + dy, w - 2 * inset, 1, rgb);
        fill_rect(c, x + inset, y + h - 1 - dy, w - 2 * inset, 1, rgb);
    }
}

static void fill_circle(const Canvas *c, int cx, int cy, int r, uint32_t rgb) {
    int r2 = r * r;
    for (int dy = -r; dy <= r; dy++) {
        int dx = r;
        while (dx > 0 && (dx * dx + dy * dy) > r2) dx--;
        fill_rect(c, cx - dx, cy + dy, 2 * dx + 1, 1, rgb);
    }
}

static void fill_semicircle_top(const Canvas *c, int cx, int cy, int r, uint32_t rgb) {
    int r2 = r * r;
    for (int dy = -r; dy <= 0; dy++) {
        int dx = r;
        while (dx > 0 && (dx * dx + dy * dy) > r2) dx--;
        fill_rect(c, cx - dx, cy + dy, 2 * dx + 1, 1, rgb);
    }
}

static void draw_thick_line(const Canvas *c, int x0, int y0, int x1, int y1, int rad, uint32_t rgb) {
    int dx = x1 - x0;
    int dy = y1 - y0;
    int steps = (dx < 0 ? -dx : dx);
    int ady = (dy < 0 ? -dy : dy);
    if (ady > steps) steps = ady;
    if (steps == 0) { fill_circle(c, x0, y0, rad, rgb); return; }
    for (int i = 0; i <= steps; i++) {
        int px = x0 + (dx * i) / steps;
        int py = y0 + (dy * i) / steps;
        fill_circle(c, px, py, rad, rgb);
    }
}

static void draw_ring(const Canvas *c, int cx, int cy, int r_out, int r_in, uint32_t rgb) {
    int ro2 = r_out * r_out;
    int ri2 = r_in * r_in;
    uint32_t p = pack_rgb(c, rgb);
    for (int dy = -r_out; dy <= r_out; dy++) {
        for (int dx = -r_out; dx <= r_out; dx++) {
            int d2 = dx * dx + dy * dy;
            if (d2 <= ro2 && d2 >= ri2) {
                put_px_raw(c, cx + dx, cy + dy, p);
            }
        }
    }
}

/* ===================== Compact 5x7 Crisp Bitmap Font (ASCII 32..126) ===================== */
static const uint8_t FONT5X7[95][5] = {
    {0x00,0x00,0x00,0x00,0x00}, /* ' ' */
    {0x00,0x00,0x5F,0x00,0x00}, /* '!' */
    {0x00,0x07,0x00,0x07,0x00}, /* '"' */
    {0x14,0x7F,0x14,0x7F,0x14}, /* '#' */
    {0x24,0x2A,0x7F,0x2A,0x12}, /* '$' */
    {0x23,0x13,0x08,0x64,0x62}, /* '%' */
    {0x36,0x49,0x55,0x22,0x50}, /* '&' */
    {0x00,0x05,0x03,0x00,0x00}, /* ''' */
    {0x00,0x1C,0x22,0x41,0x00}, /* '(' */
    {0x00,0x41,0x22,0x1C,0x00}, /* ')' */
    {0x14,0x08,0x3E,0x08,0x14}, /* '*' */
    {0x08,0x08,0x3E,0x08,0x08}, /* '+' */
    {0x00,0x50,0x30,0x00,0x00}, /* ',' */
    {0x08,0x08,0x08,0x08,0x08}, /* '-' */
    {0x00,0x60,0x60,0x00,0x00}, /* '.' */
    {0x20,0x10,0x08,0x04,0x02}, /* '/' */
    {0x3E,0x51,0x49,0x45,0x3E}, /* '0' */
    {0x00,0x42,0x7F,0x40,0x00}, /* '1' */
    {0x42,0x61,0x51,0x49,0x46}, /* '2' */
    {0x21,0x41,0x45,0x4B,0x31}, /* '3' */
    {0x18,0x14,0x12,0x7F,0x10}, /* '4' */
    {0x27,0x45,0x45,0x45,0x39}, /* '5' */
    {0x3C,0x4A,0x49,0x49,0x30}, /* '6' */
    {0x01,0x71,0x09,0x05,0x03}, /* '7' */
    {0x36,0x49,0x49,0x49,0x36}, /* '8' */
    {0x06,0x49,0x49,0x29,0x1E}, /* '9' */
    {0x00,0x36,0x36,0x00,0x00}, /* ':' */
    {0x00,0x56,0x36,0x00,0x00}, /* ';' */
    {0x08,0x14,0x22,0x41,0x00}, /* '<' */
    {0x14,0x14,0x14,0x14,0x14}, /* '=' */
    {0x00,0x41,0x22,0x14,0x08}, /* '>' */
    {0x02,0x01,0x51,0x09,0x06}, /* '?' */
    {0x32,0x49,0x79,0x41,0x3E}, /* '@' */
    {0x7E,0x11,0x11,0x11,0x7E}, /* 'A' */
    {0x7F,0x49,0x49,0x49,0x36}, /* 'B' */
    {0x3E,0x41,0x41,0x41,0x22}, /* 'C' */
    {0x7F,0x41,0x41,0x22,0x1C}, /* 'D' */
    {0x7F,0x49,0x49,0x49,0x41}, /* 'E' */
    {0x7F,0x09,0x09,0x09,0x01}, /* 'F' */
    {0x3E,0x41,0x49,0x49,0x7A}, /* 'G' */
    {0x7F,0x08,0x08,0x08,0x7F}, /* 'H' */
    {0x00,0x41,0x7F,0x41,0x00}, /* 'I' */
    {0x20,0x40,0x41,0x3F,0x01}, /* 'J' */
    {0x7F,0x08,0x14,0x22,0x41}, /* 'K' */
    {0x7F,0x40,0x40,0x40,0x40}, /* 'L' */
    {0x7F,0x02,0x0C,0x02,0x7F}, /* 'M' */
    {0x7F,0x04,0x08,0x10,0x7F}, /* 'N' */
    {0x3E,0x41,0x41,0x41,0x3E}, /* 'O' */
    {0x7F,0x09,0x09,0x09,0x06}, /* 'P' */
    {0x3E,0x41,0x51,0x21,0x5E}, /* 'Q' */
    {0x7F,0x09,0x19,0x29,0x46}, /* 'R' */
    {0x46,0x49,0x49,0x49,0x31}, /* 'S' */
    {0x01,0x01,0x7F,0x01,0x01}, /* 'T' */
    {0x3F,0x40,0x40,0x40,0x3F}, /* 'U' */
    {0x1F,0x20,0x40,0x20,0x1F}, /* 'V' */
    {0x3F,0x40,0x38,0x40,0x3F}, /* 'W' */
    {0x63,0x14,0x08,0x14,0x63}, /* 'X' */
    {0x07,0x08,0x70,0x08,0x07}, /* 'Y' */
    {0x61,0x51,0x49,0x45,0x43}, /* 'Z' */
    {0x00,0x7F,0x41,0x41,0x00}, /* '[' */
    {0x02,0x04,0x08,0x10,0x20}, /* '\' */
    {0x00,0x41,0x41,0x7F,0x00}, /* ']' */
    {0x04,0x02,0x01,0x02,0x04}, /* '^' */
    {0x40,0x40,0x40,0x40,0x40}, /* '_' */
    {0x00,0x01,0x02,0x04,0x00}, /* '`' */
    {0x20,0x54,0x54,0x54,0x78}, /* 'a' */
    {0x7F,0x48,0x44,0x44,0x38}, /* 'b' */
    {0x38,0x44,0x44,0x44,0x20}, /* 'c' */
    {0x38,0x44,0x44,0x48,0x7F}, /* 'd' */
    {0x38,0x54,0x54,0x54,0x18}, /* 'e' */
    {0x08,0x7E,0x09,0x01,0x02}, /* 'f' */
    {0x0C,0x52,0x52,0x52,0x3E}, /* 'g' */
    {0x7F,0x08,0x04,0x04,0x78}, /* 'h' */
    {0x00,0x44,0x7D,0x40,0x00}, /* 'i' */
    {0x20,0x40,0x44,0x3D,0x00}, /* 'j' */
    {0x7F,0x10,0x28,0x44,0x00}, /* 'k' */
    {0x00,0x41,0x7F,0x40,0x00}, /* 'l' */
    {0x7C,0x04,0x18,0x04,0x78}, /* 'm' */
    {0x7C,0x08,0x04,0x04,0x78}, /* 'n' */
    {0x38,0x44,0x44,0x44,0x38}, /* 'o' */
    {0x7C,0x14,0x14,0x14,0x08}, /* 'p' */
    {0x08,0x14,0x14,0x18,0x7C}, /* 'q' */
    {0x7C,0x08,0x04,0x04,0x08}, /* 'r' */
    {0x48,0x54,0x54,0x54,0x20}, /* 's' */
    {0x04,0x3F,0x44,0x40,0x20}, /* 't' */
    {0x3C,0x40,0x40,0x20,0x7C}, /* 'u' */
    {0x1C,0x20,0x40,0x20,0x1C}, /* 'v' */
    {0x3C,0x40,0x30,0x40,0x3C}, /* 'w' */
    {0x44,0x28,0x10,0x28,0x44}, /* 'x' */
    {0x0C,0x50,0x50,0x50,0x3C}, /* 'y' */
    {0x44,0x64,0x54,0x4C,0x44}, /* 'z' */
    {0x00,0x08,0x36,0x41,0x00}, /* '{' */
    {0x00,0x00,0x7F,0x00,0x00}, /* '|' */
    {0x00,0x41,0x36,0x08,0x00}, /* '}' */
    {0x08,0x04,0x08,0x10,0x08}, /* '~' */
};

static int str_len(const char *s) {
    int n = 0;
    while (s[n]) n++;
    return n;
}

static void draw_text(const Canvas *c, int x, int y, const char *s, int scale, uint32_t rgb) {
    int cx = x;
    while (*s) {
        unsigned char ch = (unsigned char)*s++;
        if (ch >= 32 && ch <= 126) {
            const uint8_t *glyph = FONT5X7[ch - 32];
            for (int col = 0; col < 5; col++) {
                uint8_t bits = glyph[col];
                for (int row = 0; row < 7; row++) {
                    if (bits & (1U << row)) {
                        fill_rect(c, cx + col * scale, y + row * scale, scale, scale, rgb);
                    }
                }
            }
        }
        cx += 6 * scale;
    }
}

static void draw_text_centered(const Canvas *c, int center_x, int y, const char *s, int scale, uint32_t rgb) {
    int n = str_len(s);
    int w = n > 0 ? (n * 6 - 1) * scale : 0;
    draw_text(c, center_x - w / 2, y, s, scale, rgb);
}

/* ===================== Vector OS Icons ===================== */
static void draw_android_icon(const Canvas *c, int cx, int cy, uint32_t fg, uint32_t eye_bg) {
    /* Antennas */
    draw_thick_line(c, cx - 58, cy - 88, cx - 96, cy - 148, 10, fg);
    draw_thick_line(c, cx + 58, cy - 88, cx + 96, cy - 148, 10, fg);
    /* Dome head */
    fill_semicircle_top(c, cx, cy + 16, 134, fg);
    /* Slight rounded chin strip */
    fill_rrect(c, cx - 134, cy + 4, 268, 28, 12, fg);
    /* Eyes */
    fill_circle(c, cx - 54, cy - 44, 16, eye_bg);
    fill_circle(c, cx + 54, cy - 44, 16, eye_bg);
    /* Subtle body bar underneath */
    fill_rrect(c, cx - 134, cy + 48, 268, 86, 26, fg);
    /* Side arms */
    fill_rrect(c, cx - 178, cy + 48, 30, 76, 15, fg);
    fill_rrect(c, cx + 148, cy + 48, 30, 76, 15, fg);
}

static void draw_macos_icon(const Canvas *c, int cx, int cy, int selected) {
    /* Classic macOS Finder-style rounded squircle icon */
    int sz = 256;
    int x = cx - sz / 2;
    int y = cy - sz / 2;
    uint32_t left_col  = selected ? 0x38BDF8U : 0x2563EBU;
    uint32_t right_col = selected ? 0xE0F2FEU : 0xBFDBFEU;
    uint32_t face_col  = 0x0F172AU;

    /* Base rounded square (right half bright) */
    fill_rrect(c, x, y, sz, sz, 56, right_col);
    /* Left half rich blue */
    fill_rrect(c, x, y, sz / 2 + 12, sz, 56, left_col);
    /* Clean center split contour */
    fill_rect(c, cx - 4, y + 8, 22, sz - 16, left_col);
    fill_rrect(c, cx - 22, cy - 10, 44, 34, 12, left_col);
    fill_rect(c, cx + 12, y, sz / 2 - 12 - 56, sz, right_col);
    fill_rect(c, cx + 12, y + 56, sz / 2 - 12, sz - 112, right_col);

    /* Center nose contour line */
    draw_thick_line(c, cx + 8, y + 20, cx - 10, cy + 16, 6, face_col);
    draw_thick_line(c, cx - 10, cy + 16, cx + 16, cy + 16, 6, face_col);
    draw_thick_line(c, cx + 14, cy + 16, cx + 8, y + sz - 20, 6, face_col);

    /* Eyes */
    fill_rrect(c, cx - 64, cy - 56, 18, 44, 9, face_col);
    fill_rrect(c, cx + 48, cy - 56, 18, 44, 9, face_col);

    /* Friendly smile arc */
    int sx0 = cx - 66, sx1 = cx + 66;
    for (int sx = sx0; sx <= sx1; sx++) {
        int dx = sx - cx;
        int sy = cy + 68 - (dx * dx) / 145;
        fill_circle(c, sx, sy, 7, face_col);
    }
}

static void draw_power_icon(const Canvas *c, int cx, int cy, uint32_t fg, uint32_t bg) {
    draw_ring(c, cx, cy, 24, 17, fg);
    /* Gap at top */
    fill_rect(c, cx - 11, cy - 28, 22, 18, bg);
    /* Vertical stem */
    fill_rrect(c, cx - 4, cy - 28, 8, 26, 4, fg);
}

/* ===================== UI Layout & Rendering ===================== */
#define BG_COLOR          0x0A0E17U
#define TEXT_PRIMARY      0xF8FAFCU
#define TEXT_MUTED        0x94A3B8U
#define TEXT_DIM          0x64748BU

#define CARD_Y            400
#define CARD_W            1020
#define CARD_H            820
#define CARD_LEFT_X       420
#define CARD_RIGHT_X      1600

#define SHUT_X            1240
#define SHUT_Y            1320
#define SHUT_W            560
#define SHUT_H            108

#define BAR_X             770
#define BAR_Y             1520
#define BAR_W             1500
#define BAR_H             22

static void draw_os_card(const Canvas *c, int item, int selected) {
    int x = (item == ITEM_ANDROID) ? CARD_LEFT_X : CARD_RIGHT_X;
    int y = CARD_Y;
    int cx = x + CARD_W / 2;

    uint32_t halo   = (item == ITEM_ANDROID) ? 0x064E3BU : 0x0C4A6EU;
    uint32_t border = selected
        ? ((item == ITEM_ANDROID) ? 0x10B981U : 0x38BDF8U)
        : 0x1E293BU;
    uint32_t fill   = selected
        ? ((item == ITEM_ANDROID) ? 0x0F1F24U : 0x0F1B2EU)
        : 0x111827U;
    uint32_t subcol = selected
        ? ((item == ITEM_ANDROID) ? 0x6EE7B7U : 0x7DD3FCU)
        : TEXT_MUTED;

    /* Clear outer halo region first to remove previous glow cleanly */
    fill_rect(c, x - 16, y - 16, CARD_W + 32, CARD_H + 32, BG_COLOR);

    if (selected) {
        fill_rrect(c, x - 12, y - 12, CARD_W + 24, CARD_H + 24, 54, halo);
    }
    fill_rrect(c, x, y, CARD_W, CARD_H, 44, border);
    int bw = selected ? 7 : 3;
    fill_rrect(c, x + bw, y + bw, CARD_W - 2 * bw, CARD_H - 2 * bw, 44 - bw, fill);

    /* Top badge */
    if (selected) {
        uint32_t pill_bg = (item == ITEM_ANDROID) ? 0x065F46U : 0x075985U;
        uint32_t pill_fg = (item == ITEM_ANDROID) ? 0xA7F3D0U : 0xBAE6FDU;
        fill_rrect(c, cx - 150, y + 44, 300, 56, 28, pill_bg);
        draw_text_centered(c, cx, y + 61, "SELECTED", 3, pill_fg);
    } else if (item == ITEM_ANDROID) {
        fill_rrect(c, cx - 130, y + 44, 260, 56, 28, 0x1E293BU);
        draw_text_centered(c, cx, y + 61, "DEFAULT", 3, TEXT_DIM);
    }

    /* OS Icon */
    int icon_cy = y + 320;
    if (item == ITEM_ANDROID) {
        draw_android_icon(c, cx, icon_cy, selected ? 0x3DDC84U : 0x2A9D62U, fill);
        draw_text_centered(c, cx, y + 540, "Android", 9, TEXT_PRIMARY);
        draw_text_centered(c, cx, y + 648, "ColorOS 16  (Slot A)", 4, subcol);
    } else {
        draw_macos_icon(c, cx, icon_cy, selected);
        draw_text_centered(c, cx, y + 540, "macOS", 9, TEXT_PRIMARY);
        draw_text_centered(c, cx, y + 648, "macOS 27.3  (Slot B)", 4, subcol);
    }
}

static void draw_shutdown_pill(const Canvas *c, int selected) {
    fill_rect(c, SHUT_X - 12, SHUT_Y - 12, SHUT_W + 24, SHUT_H + 24, BG_COLOR);
    if (selected) {
        fill_rrect(c, SHUT_X - 8, SHUT_Y - 8, SHUT_W + 16, SHUT_H + 16, 46, 0x450A0AU);
    }
    uint32_t border = selected ? 0xEF4444U : 0x1E293BU;
    uint32_t fill   = selected ? 0x2A1215U : 0x111827U;
    uint32_t fg     = selected ? 0xFCA5A5U : TEXT_MUTED;
    fill_rrect(c, SHUT_X, SHUT_Y, SHUT_W, SHUT_H, 40, border);
    int bw = selected ? 5 : 2;
    fill_rrect(c, SHUT_X + bw, SHUT_Y + bw, SHUT_W - 2 * bw, SHUT_H - 2 * bw, 40 - bw, fill);
    draw_power_icon(c, SHUT_X + 135, SHUT_Y + SHUT_H / 2, fg, fill);
    draw_text(c, SHUT_X + 190, SHUT_Y + 38, "Shutdown", 5, fg);
}

static void draw_countdown(const Canvas *c, int selected, int ticks_left, int paused) {
    /* Clear status text + bar zone */
    fill_rect(c, BAR_X - 40, BAR_Y - 68, BAR_W + 80, 120, BG_COLOR);

    if (paused) {
        draw_text_centered(c, CANVAS_W / 2, BAR_Y - 56, "Countdown paused  -  Press POWER to confirm", 4, 0xFBBF24U);
        fill_rrect(c, BAR_X, BAR_Y, BAR_W, BAR_H, 11, 0x1E293BU);
        return;
    }

    int secs = (ticks_left * TICK_MS + 999) / 1000;
    if (secs < 0) secs = 0;
    if (secs > 9) secs = 9;

    char buf[64];
    const char *prefix = (selected == ITEM_MACOS)
        ? "Auto-booting macOS in "
        : "Auto-booting Android in ";
    int idx = 0;
    while (prefix[idx]) { buf[idx] = prefix[idx]; idx++; }
    buf[idx++] = (char)('0' + secs);
    buf[idx++] = 's';
    buf[idx++] = '.';
    buf[idx++] = '.';
    buf[idx++] = '.';
    buf[idx]   = '\0';

    draw_text_centered(c, CANVAS_W / 2, BAR_Y - 56, buf, 4, TEXT_MUTED);

    /* Progress track */
    fill_rrect(c, BAR_X, BAR_Y, BAR_W, BAR_H, 11, 0x1E293BU);
    int fill_w = (BAR_W * ticks_left) / COUNTDOWN_TICKS;
    if (fill_w > 22) {
        uint32_t bar_col = (selected == ITEM_MACOS) ? 0x38BDF8U : 0x10B981U;
        fill_rrect(c, BAR_X, BAR_Y, fill_w, BAR_H, 11, bar_col);
    }
}

static void draw_status_banner(const Canvas *c, const char *msg, uint32_t color) {
    fill_rect(c, BAR_X - 80, BAR_Y - 76, BAR_W + 160, 140, BG_COLOR);
    draw_text_centered(c, CANVAS_W / 2, BAR_Y - 40, msg, 5, color);
}

static void draw_full_scene(const Canvas *c, int selected, int ticks_left, int paused) {
    fill_rect(c, 0, 0, CANVAS_W, CANVAS_H, BG_COLOR);

    /* Header */
    draw_text_centered(c, CANVAS_W / 2, 128, "LEGION Y700   DUAL BOOT", 8, TEXT_PRIMARY);
    draw_text_centered(c, CANVAS_W / 2, 226, "Select Operating System", 4, TEXT_MUTED);
    /* Subtle divider line */
    fill_rect(c, CANVAS_W / 2 - 220, 296, 440, 3, 0x1E293BU);

    /* Interactive items */
    draw_os_card(c, ITEM_ANDROID, selected == ITEM_ANDROID);
    draw_os_card(c, ITEM_MACOS,   selected == ITEM_MACOS);
    draw_shutdown_pill(c,         selected == ITEM_SHUTDOWN);

    /* Countdown */
    draw_countdown(c, selected, ticks_left, paused);

    /* Bottom controls legend */
    draw_text_centered(c, CANVAS_W / 2, 1730,
        "VOL+ / VOL- : Switch      |      POWER : Confirm      |      VOL+ & VOL- : Flip Screen",
        3, TEXT_DIM);
}

/* ===================== UEFI Entry Point ===================== */
#ifndef HOST_PREVIEW

static EFI_GUID gEfiGopGuid = {
    0x9042A9DEU, 0x23DCU, 0x4A38U, {0x96U, 0xFBU, 0x7AU, 0xDEU, 0xD0U, 0x80U, 0x51U, 0x6AU}
};
static EFI_GUID gEfiSimpleTextInputGuid = {
    0x387477C1U, 0x69C7U, 0x11D2U, {0x8EU, 0x39U, 0x00U, 0xA0U, 0xC9U, 0x69U, 0x72U, 0x3BU}
};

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
    (void)ImageHandle;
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

    if (cv.phys_w < cv.phys_h) {
        cv.rot_mode = 1; /* 270° CW landscape matching sm8750-rotate=3 */
        cv.log_w    = (int)cv.phys_h;
        cv.log_h    = (int)cv.phys_w;
    } else {
        cv.rot_mode = 0;
        cv.log_w    = (int)cv.phys_w;
        cv.log_h    = (int)cv.phys_h;
    }

    EFI_SIMPLE_TEXT_INPUT_PROTOCOL *inputs[MAX_INPUTS];
    int n_inputs = collect_inputs(SystemTable, inputs, MAX_INPUTS);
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

    int selected   = ITEM_ANDROID; /* Default: Android */
    int ticks_left = COUNTDOWN_TICKS;
    int paused     = 0;

    draw_full_scene(&cv, selected, ticks_left, paused);

    int chosen = -1;
    while (chosen < 0) {
        /* Wait 1 tick (50 ms) */
        if (has_timer) {
            UINTN ev_idx = 0;
            bs->WaitForEvent(1, &tick_ev, &ev_idx);
        } else if (bs->Stall) {
            bs->Stall((UINTN)TICK_MS * 1000U);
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
                /* Flip 180 deg in case tablet is held inverted */
                if (cv.rot_mode == 1) cv.rot_mode = 2;
                else if (cv.rot_mode == 2) cv.rot_mode = 1;
                paused = 1;
                draw_full_scene(&cv, selected, ticks_left, paused);
                continue;
            }

            if (selected != prev) {
                draw_os_card(&cv, ITEM_ANDROID, selected == ITEM_ANDROID);
                draw_os_card(&cv, ITEM_MACOS,   selected == ITEM_MACOS);
                draw_shutdown_pill(&cv,         selected == ITEM_SHUTDOWN);
                draw_countdown(&cv, selected, ticks_left, paused);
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
            draw_countdown(&cv, selected, ticks_left, paused);
        }
    }

    if (has_timer && tick_ev && bs->CloseEvent) {
        bs->CloseEvent(tick_ev);
    }

    if (chosen == ITEM_ANDROID) {
        draw_status_banner(&cv, "Rebooting to Android (ColorOS 16)...", 0x34D399U);
        if (bs->Stall) bs->Stall(150000U);
        if (rt && rt->ResetSystem) {
            rt->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
            rt->ResetSystem(EfiResetWarm, EFI_SUCCESS, 0, NULL);
        }
    } else if (chosen == ITEM_SHUTDOWN) {
        draw_status_banner(&cv, "Shutting down...", 0xF87171U);
        if (bs->Stall) bs->Stall(150000U);
        if (rt && rt->ResetSystem) {
            rt->ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0, NULL);
        }
    } else {
        /* ITEM_MACOS: ensure SM8850 USB30 GDSC + clocks are up, clear screen, return EFI_SUCCESS to UniXNU */
        int usb_rc = baldur_power_on_usb30(SystemTable);
        const char *msg = "Starting macOS 27.3...";
        if (usb_rc == 1)      msg = "Starting macOS 27.3 (USB30 ON)...";
        else if (usb_rc == 2) msg = "Starting macOS 27.3 (USB30 READY)...";
        else if (usb_rc < 0)  msg = "Starting macOS 27.3 (USB30 UNMAPPED)...";
        draw_status_banner(&cv, msg, 0x38BDF8U);
        if (bs->Stall) bs->Stall(400000U);
        fill_rect(&cv, 0, 0, CANVAS_W, CANVAS_H, 0x000000U);
    }

    return EFI_SUCCESS;
}

#else /* HOST_PREVIEW */
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    const char *out_path = (argc > 1) ? argv[1] : "preview.ppm";
    uint32_t *buf = (uint32_t *)calloc((size_t)CANVAS_W * CANVAS_H, sizeof(uint32_t));
    if (!buf) return 1;

    Canvas cv;
    cv.fb        = buf;
    cv.phys_w    = CANVAS_W;
    cv.phys_h    = CANVAS_H;
    cv.stride    = CANVAS_W;
    cv.pixel_fmt = 1; /* BGRR */
    cv.rot_mode  = 0; /* direct landscape for preview */
    cv.log_w     = CANVAS_W;
    cv.log_h     = CANVAS_H;

    draw_full_scene(&cv, ITEM_ANDROID, COUNTDOWN_TICKS * 3 / 4, 0);

    FILE *f = fopen(out_path, "wb");
    if (!f) { free(buf); return 1; }
    fprintf(f, "P6\n%d %d\n255\n", CANVAS_W, CANVAS_H);
    uint8_t *row = (uint8_t *)malloc((size_t)CANVAS_W * 3);
    for (int y = 0; y < CANVAS_H; y++) {
        for (int x = 0; x < CANVAS_W; x++) {
            uint32_t p = buf[y * CANVAS_W + x];
            row[x * 3 + 0] = (uint8_t)((p >> 16) & 0xFFU);
            row[x * 3 + 1] = (uint8_t)((p >> 8)  & 0xFFU);
            row[x * 3 + 2] = (uint8_t)(p & 0xFFU);
        }
        fwrite(row, 1, (size_t)CANVAS_W * 3, f);
    }
    fclose(f);
    free(row);
    free(buf);
    printf("Rendered %dx%d preview to %s\n", CANVAS_W, CANVAS_H, out_path);
    return 0;
}
#endif
