/*
 * bootx64.c
 *
 * Änderung: Bildschirm wird sofort nach Lesen der GOP-Framebuffer-Infos
 * vollständig weiß gefüllt. Nach erfolgreichem ExitBootServices wird der
 * Bildschirm auf blau gewechselt (virtuelles Mapping).
 *
 * Hinweis: Dieses File ersetzt deine vorherige efi_main-Implementierung.
 * Passe Pixel-Format (RGB/BGR) an, falls nötig.
 */

#include <stdint.h>

#define EFIAPI __attribute__((ms_abi))
#define VIRTUAL_FB 0xFFFF800000000000ULL
#define PRESENT_WRITE 0x3ULL
#define MSR_IA32_CR_PAT 0x277

typedef void* EFI_HANDLE;
typedef uint64_t EFI_STATUS;
typedef uint64_t UINTN;
typedef uint16_t CHAR16;
typedef uint64_t EFI_PHYSICAL_ADDRESS;
typedef uint64_t EFI_VIRTUAL_ADDRESS;

typedef struct {
    uint32_t Type;
    EFI_PHYSICAL_ADDRESS PhysicalStart;
    EFI_VIRTUAL_ADDRESS VirtualStart;
    uint64_t NumberOfPages;
    uint64_t Attribute;
} EFI_MEMORY_DESCRIPTOR;

typedef struct {
    uint32_t Version;
    uint32_t HorizontalResolution;
    uint32_t VerticalResolution;
    uint32_t PixelFormat;
    uint32_t PixelInformation[4];
    uint32_t PixelsPerScanLine;
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct {
    uint32_t MaxMode;
    uint32_t Mode;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info;
    UINTN SizeOfInfo;
    EFI_PHYSICAL_ADDRESS FrameBufferBase;
    UINTN FrameBufferSize;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef struct {
    void* QueryMode;
    void* SetMode;
    void* Blt;
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *Mode;
} EFI_GRAPHICS_OUTPUT_PROTOCOL;

typedef struct {
    char _p1[24];
    EFI_STATUS (EFIAPI *GetMemoryMap)(UINTN*, EFI_MEMORY_DESCRIPTOR*, UINTN*, UINTN*, uint32_t*);
    EFI_STATUS (EFIAPI *AllocatePages)(int, int, UINTN, EFI_PHYSICAL_ADDRESS*);
    char _p2[16];
    EFI_STATUS (EFIAPI *AllocatePool)(int, UINTN, void**);
    char _p3[40];
    EFI_STATUS (EFIAPI *ExitBootServices)(EFI_HANDLE, UINTN);
    char _p4[72];
    EFI_STATUS (EFIAPI *LocateProtocol)(void*, void*, void**);
} EFI_BOOT_SERVICES;

typedef struct {
    char _p1[68];
    EFI_BOOT_SERVICES *BootServices;
} EFI_SYSTEM_TABLE;

/* minimal font and drawing helpers (only what's needed for this example) */
static const uint8_t font[10][8] = {
    {0x3E,0x61,0x61,0x61,0x3E,0x00,0x00,0x00},{0x00,0x42,0x7F,0x40,0x00,0x00,0x00,0x00},
    {0x62,0x51,0x51,0x51,0x4E,0x00,0x00,0x00},{0x22,0x41,0x49,0x49,0x36,0x00,0x00,0x00},
    {0x18,0x14,0x12,0x7F,0x10,0x00,0x00,0x00},{0x27,0x45,0x45,0x45,0x39,0x00,0x00,0x00},
    {0x3E,0x49,0x49,0x49,0x30,0x00,0x00,0x00},{0x01,0x71,0x09,0x05,0x03,0x00,0x00,0x00},
    {0x36,0x49,0x49,0x49,0x36,0x00,0x00,0x00},{0x06,0x49,0x49,0x49,0x3E,0x00,0x00,0x00}
};

/* ----------------------------- memset_asm (x86_64, no SSE) -----------------------------
   Implements: void *memset_asm(void *dest, int c, size_t n)
   Uses: rep stosb (no SSE instructions)
   Returns original dest pointer.
*/
void *memset_(void *dest, int c, unsigned long n) {
    if (n == 0) return dest;
    unsigned char *d = (unsigned char *)dest;
    /* Use GCC extended asm with register constraints:
       - "D" -> rdi (destination)
       - "c" -> rcx (count)
       - "a" -> rax (value in al)
       rep stosb will write AL to [RDI] RCX times and advance RDI.
       We mark memory clobber so compiler doesn't optimize around it.
    */
    __asm__ __volatile__ (
        "rep stosb"
        : "+D"(d), "+c"(n)
        : "a"((unsigned char)c)
        : "memory"
    );
    return dest;
}

static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ __volatile__ ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* einfache Rechteck-Füller */
static void fill_rect(uint32_t *fb, uint32_t stride, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
    if (!fb || w == 0 || h == 0) return;
    for (uint32_t yy = 0; yy < h; ++yy) {
        uint32_t row = (y + yy) * stride;
        for (uint32_t xx = 0; xx < w; ++xx) {
            fb[row + x + xx] = color;
        }
    }
}

/* Bildschirm komplett füllen */
static void fill_screen(uint32_t *fb, uint32_t stride, uint32_t res_x, uint32_t res_y, uint32_t color) {
    if (!fb) return;
    for (uint32_t y = 0; y < res_y; ++y) {
        uint32_t row = y * stride;
        for (uint32_t x = 0; x < res_x; ++x) {
            fb[row + x] = color;
        }
    }
}

/* Zeichne eine Ziffer (5x8) skaliert 2x2 */
void d_char(uint32_t* fb, uint32_t s, char c, int x, int y, uint32_t color) {
    if (c < '0' || c > '9') return;
    const uint8_t* g = font[c - '0'];
    for (int r = 0; r < 8; r++) {
        for (int col = 0; col < 8; col++) {
            if ((g[r] >> (7 - col)) & 1) {
                for(int i=0; i<2; i++) for(int j=0; j<2; j++) {
                    uint32_t yy = (uint32_t)(y + r*2 + i);
                    uint32_t xx = (uint32_t)(x + col*2 + j);
                    fb[yy * s + xx] = color;
                }
            }
        }
    }
}

/* Zeichne eine Zahl (nur Ziffern) */
void d_num(uint32_t* fb, uint32_t s, uint64_t n, int x, int y, uint32_t color) {
    char b[32]; int i = 0;
    if (n == 0) { d_char(fb, s, '0', x, y, color); return; }
    while (n > 0 && i < (int)sizeof(b)-1) { b[i++] = (n % 10) + '0'; n /= 10; }
    while (i > 0) { d_char(fb, s, b[--i], x, y, color); x += 16; }
}

/* einfache busy-wait Verzögerung */
static void short_delay(void) {
    for (volatile uint64_t i = 0; i < 2000000ULL; ++i) { __asm__ __volatile__("" ::: "memory"); }
}

static inline int check_pat(void) {
    uint32_t eax, ebx, ecx, edx;
    __asm__ __volatile__("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1));
    return (edx >> 16) & 1;
}

static inline void set_pat(void) {
    uint32_t l, h;
    __asm__ __volatile__("rdmsr" : "=a"(l), "=d"(h) : "c"(MSR_IA32_CR_PAT));
    uint64_t val = ((uint64_t)h << 32) | l;
    val &= ~0xFFULL;
    val |= 0x01ULL;
    l = (uint32_t)(val & 0xFFFFFFFF);
    h = (uint32_t)(val >> 32);
    __asm__ __volatile__("wrmsr" : : "a"(l), "d"(h), "c"(MSR_IA32_CR_PAT));
}

void d_bar(uint32_t *fb, int x, int y, int w, int h, uint32_t color, uint32_t s) {
    fill_rect(fb, s, x, y, (uint32_t)w, (uint32_t)h, color);
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE img, EFI_SYSTEM_TABLE *st) {
    if (!st || !st->BootServices) return (EFI_STATUS)1;
    EFI_BOOT_SERVICES *bs = st->BootServices;
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = NULL;
    uint8_t guid[16] = {0xde,0xa9,0x42,0x90,0xdc,0x23,0x38,0x4a,0x96,0xfb,0x7a,0xde,0xd0,0x80,0x51,0x6a};
    UINTN msz = 0, mk = 0, dsz = 0;
    uint32_t dv = 0;

    /* GOP lokalisieren */
    if (bs->LocateProtocol((void*)guid, NULL, (void**)&gop) != 0) return (EFI_STATUS)1;
    if (!gop || !gop->Mode || !gop->Mode->Info) return (EFI_STATUS)1;

    /* Framebuffer-Infos lesen */
    uint64_t ph_fb = gop->Mode->FrameBufferBase;
    uint64_t fsz = gop->Mode->FrameBufferSize;
    uint32_t stride = gop->Mode->Info->PixelsPerScanLine;
    uint32_t res_x = gop->Mode->Info->HorizontalResolution;
    uint32_t res_y = gop->Mode->Info->VerticalResolution;

    if (fsz == 0 || stride == 0 || res_x == 0 || res_y == 0) return (EFI_STATUS)1;

    /* --- SO FRÜH WIE MÖGLICH: Bildschirm komplett WEISS füllen (physisch) --- */
    uint32_t *fb_phys = (uint32_t*)(uintptr_t)ph_fb;
    if (fb_phys) {
        const uint32_t WHITE = 0x00FFFFFF; /* 0x00RRGGBB */
        fill_screen(fb_phys, stride, res_x, res_y, WHITE);
        /* kurz warten, damit man die weiße Anzeige sieht */
        short_delay();
    }

    /* Page-Tables alloziieren */
    EFI_PHYSICAL_ADDRESS p[4] = {0};
    for (int i = 0; i < 4; ++i) {
        EFI_STATUS r = bs->AllocatePages(0, 2, 1, &p[i]);
        if (r != 0) return r;
    }

    uint64_t *pml4 = (uint64_t*)(uintptr_t)p[0];
    uint64_t *pdpt_h = (uint64_t*)(uintptr_t)p[1];
    uint64_t *pd_h = (uint64_t*)(uintptr_t)p[2];
    uint64_t *id = (uint64_t*)(uintptr_t)p[3];

    for (int i = 0; i < 512; ++i) pml4[i] = pdpt_h[i] = pd_h[i] = id[i] = 0;

    pml4[(VIRTUAL_FB >> 39) & 0x1FF] = (uint64_t)pdpt_h | PRESENT_WRITE;
    pdpt_h[(VIRTUAL_FB >> 30) & 0x1FF] = (uint64_t)pd_h | PRESENT_WRITE;

    uint64_t pages_2mb = (fsz + 0x1FFFFFULL) >> 21;
    uint64_t pd_index = (VIRTUAL_FB >> 21) & 0x1FF;
    for (uint64_t i = 0; i < pages_2mb; ++i) {
        pd_h[pd_index + i] = (ph_fb + i * 0x200000ULL) | PRESENT_WRITE | (1ULL << 7) | (1ULL << 12);
    }

    pml4[0] = (uint64_t)id | PRESENT_WRITE;
    for (int i = 0; i < 4; ++i) {
        id[i] = (uint64_t)(i * 0x40000000ULL) | PRESENT_WRITE | (1ULL << 7) | (1ULL << 12);
    }

    /* MemoryMap + Pool */
    EFI_STATUS r = bs->GetMemoryMap(&msz, NULL, &mk, &dsz, &dv);
    msz += 2 * dsz;
    void *mm = NULL;
    r = bs->AllocatePool(2, msz, &mm);
    if (r != 0 || mm == NULL) return r;
    r = bs->GetMemoryMap(&msz, (EFI_MEMORY_DESCRIPTOR*)mm, &mk, &dsz, &dv);
    if (r != 0) return r;

    if (check_pat()) set_pat();

    /* CR3 setzen (Page-Table-Switch) */
    __asm__ __volatile__ ("mov %0, %%cr3" :: "r"((uint64_t)pml4) : "memory");

    /* ExitBootServices */
    r = bs->ExitBootServices(img, mk);
    if (r != 0) {
        /* Falls ExitBootServices fehlschlägt, zeige roten Bildschirm (Fehler) */
        if (fb_phys) fill_screen(fb_phys, stride, res_x, res_y, 0x00FF0000);
        return r;
    }

    /* --- NACH ExitBootServices: Bildschirm komplett BLAU füllen (virtuell) --- */
    uint32_t *fb_v = (uint32_t*)(uintptr_t)VIRTUAL_FB;
    const uint32_t BLUE = 0x000000FF; /* 0x00RRGGBB */
    if (fb_v) {
        fill_screen(fb_v, stride, res_x, res_y, BLUE);
    } else if (fb_phys) {
        /* Falls virtuelles Mapping nicht vorhanden, versuche physisch weiter */
        fill_screen(fb_phys, stride, res_x, res_y, BLUE);
    }

    /* Beispiel-Hauptloop: einfache Anzeige und Benchmark (optional) */
    uint64_t pc = fsz / 4;
    uint32_t max_w = (res_x > 450) ? (res_x - 450) : 0;

    while (1) {
        uint64_t t1 = rdtsc();
        for (uint64_t i = 0; i < pc; ++i) {
            if (fb_v) fb_v[i] = 0x003300;
            else fb_phys[i] = 0x003300;
        }
        uint64_t d1 = rdtsc() - t1;

        uint64_t t2 = rdtsc();
        for (uint64_t i = 0; i < pc; ++i) {
            if (fb_v) fb_v[i] = 0;
            else fb_phys[i] = 0;
        }
        uint64_t d2 = rdtsc() - t2;

        uint32_t w2 = (d1 > 0) ? (uint32_t)((d2 * max_w) / d1) : 0;
        if (w2 > max_w) w2 = max_w;

        /* Zeichne Balken und Zahlen auf virtuellem FB falls vorhanden */
        uint32_t *fb_draw = fb_v ? fb_v : fb_phys;
        d_bar(fb_draw, 50, 150, (int)max_w, 40, 0x00FF0000, stride);
        d_num(fb_draw, stride, d1, 60 + (int)max_w, 160, 0x00FFFFFF);
        d_bar(fb_draw, 50, 250, (int)w2, 40, 0x0000FF00, stride);
        d_num(fb_draw, stride, d2, 60 + (int)w2, 260, 0x00FFFFFF);

        short_delay();
    }

    return 0;
}
