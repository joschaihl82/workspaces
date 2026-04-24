/* emu.c
   Gemini KVM Pro - amalgamated and renamed
   - vmm_init: robust reset and firmware mapping
   - copy_host_cpuid_to_vcpu
   - full segment registers and safe stack
   - bochs/dispi ports (0x1CE/0x1CF) + MMIO (DISPI_MMIO_GPA)
   - minimal i8042, PIC, CMOS/RTC, fw_cfg selector behavior
   - Local APIC MMIO stub, APIC timer emulation with KVM_INTERRUPT
   - IOAPIC stub
   - SDL2 framebuffer
   - verbose logging via EMU_VERBOSE=1
*/

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <linux/kvm.h>
#include <SDL2/SDL.h>
#include <time.h>
#include <stdarg.h>

#define GUEST_MEM_SIZE (512ULL * 1024 * 1024)
#define FIRMWARE_GPA   0xFFF00000ULL
#define RESET_VECTOR_PHYS 0xFFFFFFF0ULL
#define RESET_VECTOR_OFFSET 0xFFF0ULL

/* DISPI/MMIO moved away from IOAPIC to avoid collision */
#define DISPI_MMIO_GPA 0xE0000000ULL
#define DISPI_MMIO_SIZE 0x1000

#define FB_DEFAULT_GPA 0x00E00000ULL
#define FB_DEFAULT_WIDTH 800
#define FB_DEFAULT_HEIGHT 600
#define FB_DEFAULT_BPP 32

#define I8042_DATA_PORT 0x60
#define I8042_STATUS_PORT 0x64

/* Local APIC range */
#define APIC_GPA 0xFEE00000ULL
#define APIC_SIZE 0x1000

/* IOAPIC range (simple stub) */
#define IOAPIC_GPA 0xFEC00000ULL
#define IOAPIC_SIZE 0x20

/* Bochs VBE ports */
#define BOCHS_VBE_INDEX_PORT 0x1CE
#define BOCHS_VBE_DATA_PORT  0x1CF

/* Logging tuning */
static int verbose = 1;
#define LOG_SNAPSHOT_INTERVAL 50 /* log CPU snapshot every N exits when verbose */

static void die(const char *msg) { perror(msg); exit(1); }

/* vmm state (renamed and consolidated) */
struct vmm_state {
    int kvm_fd;
    int vm_fd;
    int vcpu_fd;
    void *mem_area;               /* guest memory mapping */
    struct kvm_run *cpu_ctrl;     /* kvm_run mmap */
    int vcpu_mmap_size;

    uint64_t fb_gpa;
    uint32_t fb_width;
    uint32_t fb_height;
    uint32_t fb_bpp;
    int fb_enabled;

    uint32_t dispi_index;
    uint32_t dispi_data;

    uint8_t i8042_outbuf;
    uint8_t i8042_status;
    uint8_t i8042_break_pending;

    void *fw_userspace;
    size_t fw_map_size;
} vmm;

/* dispi register IDs */
#define DISPI_INDEX_ID           0x00
#define DISPI_INDEX_XRES         0x01
#define DISPI_INDEX_YRES         0x02
#define DISPI_INDEX_BPP          0x03
#define DISPI_INDEX_ENABLE       0x04
#define DISPI_INDEX_BANK         0x05
#define DISPI_INDEX_VIRT_WIDTH   0x06
#define DISPI_INDEX_VIRT_HEIGHT  0x07
#define DISPI_INDEX_X_OFFSET     0x08
#define DISPI_INDEX_Y_OFFSET     0x09
#define DISPI_INDEX_FB_START     0x0A
#define DISPI_INDEX_FB_START_HIGH 0x0B

/* helper logging */
static void log_time_prefix(void) {
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    char buf[32];
    strftime(buf, sizeof(buf), "%H:%M:%S", &tm);
    printf("[%s] ", buf);
}

static void vlog(const char *fmt, ...) {
    if (!verbose) return;
    va_list ap;
    va_start(ap, fmt);
    log_time_prefix();
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

static void hexdump(const void *buf, size_t len, uint64_t base_addr) {
    const uint8_t *b = buf;
    for (size_t i = 0; i < len; i += 16) {
        printf("  %08llx: ", (unsigned long long)(base_addr + i));
        for (size_t j = 0; j < 16; ++j) {
            if (i + j < len) printf("%02x ", b[i + j]);
            else printf("   ");
        }
        printf(" ");
        for (size_t j = 0; j < 16 && i + j < len; ++j) {
            uint8_t c = b[i + j];
            printf("%c", (c >= 32 && c < 127) ? c : '.');
        }
        printf("\n");
    }
}

/* inline hex dump into string (no newlines) */
static void hexdump_inline(const uint8_t *buf, int len, char *out, int outlen) {
    int pos = 0;
    for (int i = 0; i < len && pos + 3 < outlen; ++i) {
        int n = snprintf(out + pos, outlen - pos, "%02x", buf[i]);
        pos += n;
        if (i + 1 < len && pos + 1 < outlen) out[pos++] = ' ';
    }
    if (pos < outlen) out[pos] = '\0';
}

/* compact CPU snapshot for periodic logging */
static void log_cpu_snapshot(void) {
    struct kvm_regs regs;
    struct kvm_sregs sregs;
    if (ioctl(vmm.vcpu_fd, KVM_GET_REGS, &regs) < 0) return;
    if (ioctl(vmm.vcpu_fd, KVM_GET_SREGS, &sregs) < 0) return;
    log_time_prefix();
    printf("CPU SNAP: RIP=0x%llx RFLAGS=0x%llx RAX=0x%llx RBX=0x%llx RCX=0x%llx RDX=0x%llx\n",
           (unsigned long long)regs.rip, (unsigned long long)regs.rflags,
           (unsigned long long)regs.rax, (unsigned long long)regs.rbx,
           (unsigned long long)regs.rcx, (unsigned long long)regs.rdx);
    log_time_prefix();
    printf("          RSI=0x%llx RDI=0x%llx RBP=0x%llx RSP=0x%llx CS.base=0x%llx CR0=0x%llx EFER=0x%llx\n",
           (unsigned long long)regs.rsi, (unsigned long long)regs.rdi,
           (unsigned long long)regs.rbp, (unsigned long long)regs.rsp,
           (unsigned long long)sregs.cs.base, (unsigned long long)sregs.cr0,
           (unsigned long long)sregs.efer);
}

/* minimal PS/2 mapping */
static uint8_t sdl_to_ps2_make(SDL_Keycode k) {
    switch (k) {
        case SDLK_a: return 0x1C; case SDLK_b: return 0x32; case SDLK_c: return 0x21;
        case SDLK_d: return 0x23; case SDLK_e: return 0x24; case SDLK_f: return 0x2B;
        case SDLK_g: return 0x34; case SDLK_h: return 0x33; case SDLK_i: return 0x43;
        case SDLK_j: return 0x3B; case SDLK_k: return 0x42; case SDLK_l: return 0x4B;
        case SDLK_m: return 0x3A; case SDLK_n: return 0x31; case SDLK_o: return 0x44;
        case SDLK_p: return 0x4D; case SDLK_q: return 0x15; case SDLK_r: return 0x2D;
        case SDLK_s: return 0x1B; case SDLK_t: return 0x2C; case SDLK_u: return 0x3C;
        case SDLK_v: return 0x2A; case SDLK_w: return 0x1D; case SDLK_x: return 0x22;
        case SDLK_y: return 0x35; case SDLK_z: return 0x1A; case SDLK_RETURN: return 0x5A;
        case SDLK_SPACE: return 0x29; case SDLK_BACKSPACE: return 0x66; case SDLK_TAB: return 0x0D;
        case SDLK_ESCAPE: return 0x76; case SDLK_LEFT: return 0x6B; case SDLK_RIGHT: return 0x74;
        case SDLK_UP: return 0x75; case SDLK_DOWN: return 0x72;
        default: return 0;
    }
}

static void i8042_inject_scancode(uint8_t sc, int is_break) {
    if (is_break) {
        vmm.i8042_outbuf = 0xF0;
        vmm.i8042_status |= 1;
        vmm.i8042_break_pending = sc;
        vlog("i8042: inject BREAK sc=0x%02x", sc);
    } else {
        vmm.i8042_outbuf = sc;
        vmm.i8042_status |= 1;
        vmm.i8042_break_pending = 0;
        vlog("i8042: inject MAKE sc=0x%02x", sc);
    }
}

static uint8_t i8042_read_data(void) {
    uint8_t v = vmm.i8042_outbuf;
    if (v == 0xF0 && vmm.i8042_break_pending) {
        vmm.i8042_outbuf = vmm.i8042_break_pending;
        vmm.i8042_break_pending = 0;
    } else {
        vmm.i8042_outbuf = 0;
        vmm.i8042_status &= ~1;
    }
    vlog("i8042: read_data -> 0x%02x status=0x%02x", v, vmm.i8042_status);
    return v;
}

/* PIC 8259A stub state */
static uint8_t pic1_mask = 0xFF;
static uint8_t pic2_mask = 0xFF;

/* CMOS/RTC stub */
static uint8_t cmos_ram[128];
static uint8_t cmos_index = 0;

/* fw_cfg selector-based stub */
static uint32_t fw_cfg_selector = 0;
static size_t   fw_cfg_offset = 0;
static uint8_t  fw_cfg_sig[4] = { 'Q', 'E', 'M', 'U' };
static uint8_t  fw_cfg_id[2]  = { 0x00, 0x01 }; /* arbitrary ID */
static uint8_t  fw_cfg_ram[8]; /* big-endian RAM size */

/* Local APIC registers (simple array of 32-bit registers) */
static uint32_t apic_regs[APIC_SIZE / 4];

/* APIC timer state */
static uint64_t apic_timer_initial = 0; /* initial count */
static uint64_t apic_timer_current = 0; /* current count */
static uint32_t apic_timer_divide = 0;  /* divide config */
static uint64_t apic_timer_last_ns = 0; /* last host time in ns */
static uint32_t apic_lvt_timer = 0;     /* LVT Timer register value */

/* IOAPIC stub (very small) */
static uint32_t ioapic_regs[IOAPIC_SIZE / 4];

void apic_mmio_read(uint64_t off, uint8_t *data, int len);
void apic_mmio_write(uint64_t off, uint8_t *data, int len);
void ioapic_mmio_read(uint64_t off, uint8_t *data, int len);
void ioapic_mmio_write(uint64_t off, uint8_t *data, int len);

/* dispi handlers (MMIO) */
static void handle_mmio_write(uint64_t phys, uint8_t *data, int len) {
    if (phys >= DISPI_MMIO_GPA && phys < DISPI_MMIO_GPA + DISPI_MMIO_SIZE) {
        uint64_t off = phys - DISPI_MMIO_GPA;
        if (off == 0x0 && len == 4) {
            vmm.dispi_index = *(uint32_t*)data;
            vlog("MMIO: set index = 0x%x", vmm.dispi_index);
            return;
        }
        if (off == 0x4 && len == 4) {
            uint32_t val = *(uint32_t*)data;
            vlog("MMIO: write data=0x%x to index=0x%x", val, vmm.dispi_index);
            switch (vmm.dispi_index) {
                case DISPI_INDEX_XRES: vmm.fb_width = val; vlog("DISPI: XRES=%u", vmm.fb_width); break;
                case DISPI_INDEX_YRES: vmm.fb_height = val; vlog("DISPI: YRES=%u", vmm.fb_height); break;
                case DISPI_INDEX_BPP: vmm.fb_bpp = val; vlog("DISPI: BPP=%u", vmm.fb_bpp); break;
                case DISPI_INDEX_ENABLE: vmm.fb_enabled = (val != 0); vlog("DISPI: ENABLE=%u", vmm.fb_enabled); break;
                case DISPI_INDEX_FB_START: vmm.fb_gpa = (vmm.fb_gpa & 0xFFFFFFFF00000000ULL) | (uint64_t)val; vlog("DISPI: FB_START low=0x%x", val); break;
                case DISPI_INDEX_FB_START_HIGH: vmm.fb_gpa = ((uint64_t)val << 32) | (vmm.fb_gpa & 0xFFFFFFFFULL); vlog("DISPI: FB_START high=0x%x", val); break;
                default: vlog("DISPI: write to unknown index 0x%x", vmm.dispi_index); break;
            }
            return;
        }
        vlog("MMIO: write at off 0x%llx len %d ignored", (unsigned long long)off, len);
        return;
    }

    /* APIC MMIO */
    if (phys >= APIC_GPA && phys < APIC_GPA + APIC_SIZE) {
        uint64_t off = phys - APIC_GPA;
        apic_mmio_write(off, data, len);
        return;
    }

    /* IOAPIC MMIO */
    if (phys >= IOAPIC_GPA && phys < IOAPIC_GPA + IOAPIC_SIZE) {
        uint64_t off = phys - IOAPIC_GPA;
        ioapic_mmio_write(off, data, len);
        return;
    }

    vlog("MMIO WRITE at phys 0x%llx len %d ignored", (unsigned long long)phys, len);
}

static void handle_mmio_read(uint64_t phys, uint8_t *data, int len) {
    if (phys >= DISPI_MMIO_GPA && phys < DISPI_MMIO_GPA + DISPI_MMIO_SIZE) {
        uint64_t off = phys - DISPI_MMIO_GPA;
        if (off == 0x0 && len == 4) { *(uint32_t*)data = vmm.dispi_index; vlog("MMIO: read index -> 0x%x", vmm.dispi_index); return; }
        if (off == 0x4 && len == 4) {
            uint32_t val = 0;
            switch (vmm.dispi_index) {
                case DISPI_INDEX_ID: val = 0xB0C5; break;
                case DISPI_INDEX_XRES: val = vmm.fb_width; break;
                case DISPI_INDEX_YRES: val = vmm.fb_height; break;
                case DISPI_INDEX_BPP: val = vmm.fb_bpp; break;
                case DISPI_INDEX_ENABLE: val = vmm.fb_enabled; break;
                case DISPI_INDEX_FB_START: val = (uint32_t)(vmm.fb_gpa & 0xFFFFFFFFULL); break;
                case DISPI_INDEX_FB_START_HIGH: val = (uint32_t)(vmm.fb_gpa >> 32); break;
                default: val = 0; break;
            }
            *(uint32_t*)data = val;
            vlog("MMIO: read index=0x%x -> 0x%x", vmm.dispi_index, val);
            return;
        }
        memset(data, 0, len);
        return;
    }

    /* APIC MMIO */
    if (phys >= APIC_GPA && phys < APIC_GPA + APIC_SIZE) {
        uint64_t off = phys - APIC_GPA;
        apic_mmio_read(off, data, len);
        return;
    }

    /* IOAPIC MMIO */
    if (phys >= IOAPIC_GPA && phys < IOAPIC_GPA + IOAPIC_SIZE) {
        uint64_t off = phys - IOAPIC_GPA;
        ioapic_mmio_read(off, data, len);
        return;
    }

    memset(data, 0, len);
}

/* APIC MMIO handlers (very small stub) */
void apic_mmio_read(uint64_t off, uint8_t *data, int len) {
    if (off < APIC_SIZE) {
        uint32_t val = apic_regs[off / 4];
        memcpy(data, &val, len);
        vlog("APIC READ off=0x%llx val=0x%08x", (unsigned long long)off, val);
    } else {
        memset(data, 0, len);
        vlog("APIC READ off out of range 0x%llx", (unsigned long long)off);
    }
}

void apic_mmio_write(uint64_t off, uint8_t *data, int len) {
    if (off < APIC_SIZE) {
        uint32_t val = 0;
        memcpy(&val, data, len);
        apic_regs[off / 4] = val;
        vlog("APIC WRITE off=0x%llx val=0x%08x", (unsigned long long)off, val);

        /* Track timer registers */
        if (off == 0x320) { /* LVT Timer */
            apic_lvt_timer = val;
            vlog("APIC: LVT Timer set = 0x%08x", apic_lvt_timer);
        } else if (off == 0x380) { /* Initial Count */
            apic_timer_initial = val;
            apic_timer_current = apic_timer_initial;
            apic_timer_last_ns = 0; /* reset timing baseline */
            vlog("APIC: Timer Initial Count set = %llu", (unsigned long long)apic_timer_initial);
        } else if (off == 0x3E0) { /* Divide Configuration (example offset) */
            apic_timer_divide = val & 0xF;
            vlog("APIC: Timer Divide set = 0x%x", apic_timer_divide);
        } else if (off == 0xF0) { /* Spurious */
            /* set APIC enabled bit if needed */
        }
    } else {
        vlog("APIC WRITE off out of range 0x%llx", (unsigned long long)off);
    }
}

/* IOAPIC minimal stub */
void ioapic_mmio_read(uint64_t off, uint8_t *data, int len) {
    if (off < IOAPIC_SIZE) {
        uint32_t val = ioapic_regs[off / 4];
        memcpy(data, &val, len);
        vlog("IOAPIC READ off=0x%llx val=0x%08x", (unsigned long long)off, val);
    } else {
        memset(data, 0, len);
        vlog("IOAPIC READ out of range 0x%llx", (unsigned long long)off);
    }
}

void ioapic_mmio_write(uint64_t off, uint8_t *data, int len) {
    if (off < IOAPIC_SIZE) {
        uint32_t val = 0;
        memcpy(&val, data, len);
        ioapic_regs[off / 4] = val;
        vlog("IOAPIC WRITE off=0x%llx val=0x%08x", (unsigned long long)off, val);
    } else {
        vlog("IOAPIC WRITE out of range 0x%llx", (unsigned long long)off);
    }
}

/* fw_cfg initialization: prepare RAM size big-endian */
static void fw_cfg_init(void) {
    uint64_t ram_bytes = GUEST_MEM_SIZE;
    for (int i = 0; i < 8; ++i) {
        fw_cfg_ram[7 - i] = (uint8_t)(ram_bytes & 0xFF);
        ram_bytes >>= 8;
    }
    vlog("fw_cfg: initialized: sig, id, ram_size=%llu bytes", (unsigned long long)GUEST_MEM_SIZE);
}

/* Helper: copy host supported CPUID to vcpu (improves firmware compatibility) */
static void copy_host_cpuid_to_vcpu(int kvm_fd, int vcpu_fd) {
    int entries = 100;
    size_t cpuid2_size = sizeof(struct kvm_cpuid2) + entries * sizeof(struct kvm_cpuid_entry2);
    struct kvm_cpuid2 *cpuid2 = malloc(cpuid2_size);
    if (!cpuid2) return;
    memset(cpuid2, 0, cpuid2_size);
    cpuid2->nent = entries;
    if (ioctl(kvm_fd, KVM_GET_SUPPORTED_CPUID, cpuid2) == 0) {
        if (ioctl(vcpu_fd, KVM_SET_CPUID2, cpuid2) < 0) {
            vlog("KVM_SET_CPUID2 failed: %s", strerror(errno));
        } else {
            vlog("Copied host supported CPUID to VCPU");
        }
    } else {
        vlog("KVM_GET_SUPPORTED_CPUID failed: %s", strerror(errno));
    }
    free(cpuid2);
}

/* APIC timer update: called periodically (before KVM_RUN) */
static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

/* Convert divide config to divisor (approximate) */
static uint32_t apic_divisor_from_cfg(uint32_t cfg) {
    /* Simplified mapping; real APIC divide uses specific encodings */
    switch (cfg & 0x3) {
        case 0: return 2;
        case 1: return 4;
        case 2: return 8;
        case 3: return 16;
        default: return 2;
    }
}

/* Update APIC timer; if expired, inject interrupt via KVM_INTERRUPT */
static void apic_timer_update(void) {
    if (apic_timer_initial == 0) return; /* timer not configured */

    uint64_t now = now_ns();
    if (apic_timer_last_ns == 0) {
        apic_timer_last_ns = now;
        return;
    }
    uint64_t elapsed_ns = now - apic_timer_last_ns;
    if (elapsed_ns == 0) return;

    /* For simplicity: treat initial/current counts as microsecond ticks */
    uint32_t div = apic_divisor_from_cfg(apic_timer_divide);
    uint64_t elapsed_us = elapsed_ns / 1000ULL;
    uint64_t dec = elapsed_us / div;
    if (dec == 0) return;

    if (apic_timer_current > dec) {
        apic_timer_current -= dec;
    } else {
        apic_timer_current = 0;
    }
    apic_timer_last_ns = now;

    /* Write current count into APIC register at 0x390 (index 0x390/4) */
    apic_regs[0x390 / 4] = (uint32_t)apic_timer_current;

    if (apic_timer_current == 0) {
        /* Timer expired: inject interrupt with vector from LVT Timer (low 8 bits) */
        uint32_t vec = apic_lvt_timer & 0xFF;
        if (vec == 0) vec = 0x20; /* fallback */
        struct kvm_interrupt kint;
        memset(&kint, 0, sizeof(kint));
        kint.irq = vec;
        if (ioctl(vmm.vm_fd, KVM_INTERRUPT, &kint) == 0) {
            vlog("APIC TIMER: injected vector 0x%02x via KVM_INTERRUPT", vec);
        } else {
            vlog("APIC TIMER: KVM_INTERRUPT failed: %s", strerror(errno));
        }

        /* If periodic bit set (bit 17 in LVT Timer), reload initial count */
        if (apic_lvt_timer & (1 << 17)) {
            apic_timer_current = apic_timer_initial;
            apic_regs[0x390 / 4] = (uint32_t)apic_timer_current;
            vlog("APIC TIMER: periodic -> reloaded to %llu", (unsigned long long)apic_timer_initial);
        } else {
            vlog("APIC TIMER: one-shot expired");
        }
    }
}

/* vmm initialization (was vm_init) */
static void vmm_init(const char *fw_path) {
    vmm.kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (vmm.kvm_fd < 0) die("open /dev/kvm");

    vmm.vm_fd = ioctl(vmm.kvm_fd, KVM_CREATE_VM, (unsigned long)0);
    if (vmm.vm_fd < 0) die("KVM_CREATE_VM");

    vmm.mem_area = mmap(NULL, GUEST_MEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (vmm.mem_area == MAP_FAILED) die("mmap mem_area");

    struct kvm_userspace_memory_region memreg = {
        .slot = 0,
        .guest_phys_addr = 0x0,
        .memory_size = GUEST_MEM_SIZE,
        .userspace_addr = (uint64_t)vmm.mem_area,
    };
    if (ioctl(vmm.vm_fd, KVM_SET_USER_MEMORY_REGION, &memreg) < 0) die("KVM_SET_USER_MEMORY_REGION");

    int ffd = open(fw_path, O_RDONLY);
    if (ffd < 0) die("open firmware");
    struct stat st;
    if (fstat(ffd, &st) < 0) die("fstat firmware");
    size_t fsize = st.st_size;

    /* place firmware high so reset vector 0xFFFFFFF0 is inside image */
    uint64_t fw_gpa = 0x100000000ULL - fsize;
    size_t pagesz = sysconf(_SC_PAGESIZE);
    size_t map_size = (fsize + pagesz - 1) & ~(pagesz - 1);

    void *fw_userspace = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (fw_userspace == MAP_FAILED) die("mmap fw_userspace");
    if (read(ffd, fw_userspace, fsize) != (ssize_t)fsize) die("read firmware");
    close(ffd);

    struct kvm_userspace_memory_region fw_region = {
        .slot = 1,
        .guest_phys_addr = fw_gpa,
        .memory_size = map_size,
        .userspace_addr = (uint64_t)fw_userspace,
    };
    if (ioctl(vmm.vm_fd, KVM_SET_USER_MEMORY_REGION, &fw_region) < 0) die("KVM_SET_USER_MEMORY_REGION fw");

    vmm.fw_userspace = fw_userspace;
    vmm.fw_map_size = map_size;

    log_time_prefix();
    printf("INIT: FW loaded. Size: 0x%zx, GPA: 0x%llx, End: 0x%llx\n", fsize, (unsigned long long)fw_gpa, (unsigned long long)fw_gpa + fsize);
    log_time_prefix();
    printf("INIT: Reset Vector (0xFFFFFFF0) content: ");
    uint8_t *rv_ptr = (uint8_t *)fw_userspace + (fsize - 16);
    for(int i=0; i<16; i++) printf("%02x ", rv_ptr[i]);
    printf("\n");

    vmm.vcpu_fd = ioctl(vmm.vm_fd, KVM_CREATE_VCPU, (unsigned long)0);
    if (vmm.vcpu_fd < 0) die("KVM_CREATE_VCPU");

    vmm.vcpu_mmap_size = ioctl(vmm.kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
    if (vmm.vcpu_mmap_size <= 0) die("KVM_GET_VCPU_MMAP_SIZE");

    vmm.cpu_ctrl = mmap(NULL, vmm.vcpu_mmap_size, PROT_READ | PROT_WRITE, MAP_SHARED, vmm.vcpu_fd, 0);
    if (vmm.cpu_ctrl == MAP_FAILED) die("mmap kvm_run");

    copy_host_cpuid_to_vcpu(vmm.kvm_fd, vmm.vcpu_fd);

    struct kvm_sregs sregs;
    if (ioctl(vmm.vcpu_fd, KVM_GET_SREGS, &sregs) < 0) die("KVM_GET_SREGS");

    sregs.cs.selector = 0xf000;
    sregs.cs.base     = 0xffff0000ULL;
    sregs.cs.limit    = 0xffff;
    sregs.cs.present  = 1;
    sregs.cs.type     = 0xb;
    sregs.cs.s        = 1;
    sregs.cs.g        = 0;
    sregs.cs.db       = 0;

    sregs.ds.selector = sregs.es.selector = sregs.ss.selector = 0;
    sregs.ds.base = sregs.es.base = sregs.ss.base = 0;
    sregs.ds.limit = sregs.es.limit = sregs.ss.limit = 0xffff;
    sregs.ds.present = sregs.es.present = sregs.ss.present = 1;

    sregs.cr0 = 0x60000010;
    sregs.efer = 0;

    if (ioctl(vmm.vcpu_fd, KVM_SET_SREGS, &sregs) < 0) die("KVM_SET_SREGS");

    struct kvm_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.rip = 0xfff0;
    regs.rflags = 0x2;

    if (ioctl(vmm.vcpu_fd, KVM_SET_REGS, &regs) < 0) die("KVM_SET_REGS");

    log_time_prefix();
    printf("INIT: VCPU entry point set to CS:IP = 0xf000:0xfff0 (Phys: 0xfffffff0)\n");

    vmm.fb_gpa = FB_DEFAULT_GPA;
    vmm.fb_width = FB_DEFAULT_WIDTH;
    vmm.fb_height = FB_DEFAULT_HEIGHT;
    vmm.fb_bpp = FB_DEFAULT_BPP;
    vmm.fb_enabled = 1;
    vmm.dispi_index = 0;
    vmm.i8042_outbuf = 0;
    vmm.i8042_status = 0;
    vmm.i8042_break_pending = 0;

    /* initialize stubs */
    memset(apic_regs, 0, sizeof(apic_regs));
    memset(ioapic_regs, 0, sizeof(ioapic_regs));
    memset(cmos_ram, 0, sizeof(cmos_ram));
    cmos_ram[0x0A] = 0x26; /* status register A default */
    cmos_ram[0x0B] = 0x02; /* status register B default */
    fw_cfg_init();
}

/* dump helper */
static void dump_regs_and_memory(void) {
    struct kvm_regs regs;
    struct kvm_sregs sregs;
    if (ioctl(vmm.vcpu_fd, KVM_GET_REGS, &regs) < 0) { perror("KVM_GET_REGS"); return; }
    if (ioctl(vmm.vcpu_fd, KVM_GET_SREGS, &sregs) < 0) { perror("KVM_GET_SREGS"); return; }

    log_time_prefix();
    printf("=== CPU REGISTERS ===\n");
    printf("RIP=0x%llx RFLAGS=0x%llx\n", (unsigned long long)regs.rip, (unsigned long long)regs.rflags);
    printf("RAX=0x%llx RBX=0x%llx RCX=0x%llx RDX=0x%llx\n",
           (unsigned long long)regs.rax, (unsigned long long)regs.rbx,
           (unsigned long long)regs.rcx, (unsigned long long)regs.rdx);
    printf("RSI=0x%llx RDI=0x%llx RBP=0x%llx RSP=0x%llx\n",
           (unsigned long long)regs.rsi, (unsigned long long)regs.rdi,
           (unsigned long long)regs.rbp, (unsigned long long)regs.rsp);
    printf("CS.base=0x%llx CR0=0x%llx EFER=0x%llx\n",
           (unsigned long long)sregs.cs.base,
           (unsigned long long)sregs.cr0,
           (unsigned long long)sregs.efer);

    uint64_t phys = regs.rip;
    if (sregs.cs.base) phys = sregs.cs.base + regs.rip;
    log_time_prefix();
    printf("Dumping guest memory around phys 0x%llx (64 bytes)\n", (unsigned long long)phys);
    if (phys < GUEST_MEM_SIZE) {
        hexdump((uint8_t*)vmm.mem_area + phys, 64, phys);
    } else if (phys >= FIRMWARE_GPA && phys < FIRMWARE_GPA + vmm.fw_map_size) {
        uint64_t off = phys - FIRMWARE_GPA;
        size_t to_dump = (off + 64 <= vmm.fw_map_size) ? 64 : (vmm.fw_map_size - off);
        hexdump((uint8_t*)vmm.fw_userspace + off, to_dump, phys);
    } else {
        printf("  phys 0x%llx outside mem_area and firmware mapping\n", (unsigned long long)phys);
    }
}

/* Main: KVM run loop and IO/MMIO handling */
int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "Usage: %s OVMF.fd\n", argv[0]); return 1; }
    if (getenv("EMU_VERBOSE")) verbose = 1;

    vmm_init(argv[1]);

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) die("SDL_Init");

    SDL_Window *win = SDL_CreateWindow("Gemini KVM Pro - OVMF Boot",
                                       SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       vmm.fb_width, vmm.fb_height, SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE);
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                                         SDL_TEXTUREACCESS_STREAMING,
                                         2048, 2048); // large texture for resolution changes

    int running = 1;
    uint32_t last_gui_update = SDL_GetTicks();

    log_time_prefix(); printf("VCPU started. Press ESC in terminal to abort.\n");

    /* exit counter for periodic logging */
    int exit_counter = 0;

    while (running) {
        /* Update APIC timer before entering KVM so timer progresses while guest runs */
        apic_timer_update();

        /* Optional: periodic snapshot logging */
        if (verbose && (exit_counter % LOG_SNAPSHOT_INTERVAL) == 0) {
            log_cpu_snapshot();
        }

        vlog("ENTER KVM_RUN (exit_count=%d)", exit_counter);

        int kvm_ret = ioctl(vmm.vcpu_fd, KVM_RUN, 0);

        if (kvm_ret < 0) {
            if (errno == EINTR) { if (verbose) { log_time_prefix(); printf("KVM_RUN interrupted by signal\n"); } continue; }
            log_time_prefix(); printf("KVM_RUN fatal error: %s (%d)\n", strerror(errno), errno);
            break;
        }

        exit_counter++;
        if (verbose) {
            log_time_prefix();
            printf("KVM_RUN returned, exit_reason=%u\n", vmm.cpu_ctrl->exit_reason);
        }

        /* 2. EXIT HANDLING */
        switch (vmm.cpu_ctrl->exit_reason) {
            case KVM_EXIT_IO: {
                uint16_t port = vmm.cpu_ctrl->io.port;
                uint8_t  dir  = vmm.cpu_ctrl->io.direction;
                uint32_t size = vmm.cpu_ctrl->io.size;
                uint8_t *data = (uint8_t*)vmm.cpu_ctrl + vmm.cpu_ctrl->io.data_offset;
                uint32_t count = vmm.cpu_ctrl->io.count;

                if (verbose) {
                    char bufhex[128];
                    int bytes = count * size;
                    if (bytes > 64) bytes = 64;
                    hexdump_inline(data, bytes, bufhex, sizeof(bufhex));
                    log_time_prefix();
                    printf("IO EXIT: port=0x%04x dir=%s size=%u count=%u data(first)=%s",
                           port, dir ? "OUT" : "IN", size, count, bufhex);
                }

                for (uint32_t i = 0; i < count; i++) {
                    uint8_t *ptr = data + i * size;
                    if (dir == 1) { // GUEST OUT
                        char b[64]; hexdump_inline(ptr, size, b, sizeof(b));
                        vlog("GUEST OUT port=0x%04x data=%s", port, b);
                        switch (port) {
                            case 0x402: putchar(*ptr); fflush(stdout); vlog("Debug port 0x402 wrote 0x%02x", *ptr); break;
                            case 0x80:  if(verbose) { log_time_prefix(); printf("[POST] 0x%02x\n", *ptr); } break;
                            case 0xCF8: vlog("PCI CONFIG ADDR write ignored"); break; // PCI Addr
                            case 0x64:  // Keyboard Controller Command
                                if (*ptr == 0xFE) { // Pulse Reset
                                    log_time_prefix(); printf("Guest requested Reset via i8042.\n");
                                    dump_regs_and_memory();
                                    running = 0;
                                } else {
                                    vlog("i8042 command 0x%02x", *ptr);
                                }
                                break;
                            case 0x510: /* fw_cfg selector (16-bit possible) */
                                if (size >= 2) {
                                    fw_cfg_selector = (uint32_t)(ptr[0] | (ptr[1] << 8));
                                } else {
                                    fw_cfg_selector = ptr[0];
                                }
                                fw_cfg_offset = 0;
                                vlog("fw_cfg selector write 0x%04x", fw_cfg_selector);
                                break;
                            case 0x60: /* i8042 data port write (host->kbd) - ignore */
                                vlog("i8042 host->kbd write 0x%02x", *ptr);
                                break;
                            case 0x21: /* PIC1 data (mask) */
                                pic1_mask = *ptr;
                                vlog("PIC1 mask set to 0x%02x", pic1_mask);
                                break;
                            case 0xA1: /* PIC2 data (mask) */
                                pic2_mask = *ptr;
                                vlog("PIC2 mask set to 0x%02x", pic2_mask);
                                break;
                            case 0x70: /* CMOS index */
                                cmos_index = *ptr;
                                vlog("CMOS index set to 0x%02x", cmos_index);
                                break;
                            case 0x71: /* CMOS write */
                                cmos_ram[cmos_index & 0x7F] = *ptr;
                                vlog("CMOS write idx=0x%02x val=0x%02x", cmos_index, *ptr);
                                break;
                            case BOCHS_VBE_INDEX_PORT: /* Bochs VBE index */
                                if (size >= 2) vmm.dispi_index = *(uint16_t*)ptr;
                                else vmm.dispi_index = *ptr;
                                vlog("BOCHS VBE: index=0x%x", vmm.dispi_index);
                                break;
                            case BOCHS_VBE_DATA_PORT: { /* Bochs VBE data */
                                uint32_t val = 0;
                                memcpy(&val, ptr, size);
                                vlog("BOCHS VBE: write data=0x%x to index=0x%x", val, vmm.dispi_index);
                                switch (vmm.dispi_index) {
                                    case DISPI_INDEX_XRES: vmm.fb_width  = val; break;
                                    case DISPI_INDEX_YRES: vmm.fb_height = val; break;
                                    case DISPI_INDEX_BPP:  vmm.fb_bpp    = val; break;
                                    case DISPI_INDEX_ENABLE: vmm.fb_enabled = (val != 0); break;
                                    case DISPI_INDEX_FB_START: vmm.fb_gpa = (vmm.fb_gpa & 0xFFFFFFFF00000000ULL) | (uint64_t)val; break;
                                    case DISPI_INDEX_FB_START_HIGH: vmm.fb_gpa = ((uint64_t)val << 32) | (vmm.fb_gpa & 0xFFFFFFFFULL); break;
                                    default: break;
                                }
                                break;
                            }
                            default:
                                vlog("Unhandled GUEST OUT port=0x%04x data=0x%02x", port, *ptr);
                                break;
                        }
                    } else { // GUEST IN
                        switch (port) {
                            case 0x511: { /* fw_cfg data (reads selector-dependent bytes) */
                                for (uint32_t j = 0; j < size; ++j) {
                                    uint8_t v = 0;
                                    switch (fw_cfg_selector) {
                                        case 0:
                                            if (fw_cfg_offset < sizeof(fw_cfg_sig)) v = fw_cfg_sig[fw_cfg_offset++];
                                            else v = 0;
                                            break;
                                        case 1:
                                            if (fw_cfg_offset < sizeof(fw_cfg_id)) v = fw_cfg_id[fw_cfg_offset++];
                                            else v = 0;
                                            break;
                                        case 3:
                                            if (fw_cfg_offset < sizeof(fw_cfg_ram)) v = fw_cfg_ram[fw_cfg_offset++];
                                            else v = 0;
                                            break;
                                        default:
                                            v = 0;
                                            break;
                                    }
                                    ptr[j] = v;
                                }
                                { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN fw_cfg data -> %s (sel=0x%04x)", b, fw_cfg_selector); }
                                break;
                            }
                            case 0xCF8: case 0xCFC: memset(ptr, 0xFF, size); { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN PCI read -> %s", b); } break;
                            case I8042_DATA_PORT:   *ptr = i8042_read_data(); { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN i8042 data -> %s", b); } break;
                            case I8042_STATUS_PORT: *ptr = vmm.i8042_status | 0x02; { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN i8042 status -> %s", b); } break;
                            case 0x21: /* PIC1 read (mask) */
                                *ptr = pic1_mask;
                                { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN PIC1 mask -> %s", b); }
                                break;
                            case 0xA1: /* PIC2 read (mask) */
                                *ptr = pic2_mask;
                                { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN PIC2 mask -> %s", b); }
                                break;
                            case 0x70: /* CMOS index read */
                                *ptr = cmos_index;
                                { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN CMOS index -> %s", b); }
                                break;
                            case 0x71: /* CMOS read */
                                *ptr = cmos_ram[cmos_index & 0x7F];
                                { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN CMOS read idx=0x%02x -> %s", cmos_index, b); }
                                break;
                            case BOCHS_VBE_INDEX_PORT: { /* Bochs index read */
                                uint16_t v = (uint16_t)vmm.dispi_index;
                                memcpy(ptr, &v, size);
                                char b[64]; hexdump_inline(ptr, size, b, sizeof(b));
                                vlog("GUEST IN Bochs index -> %s", b);
                                break;
                            }
                            case BOCHS_VBE_DATA_PORT: { /* Bochs data read */
                                uint32_t val = 0;
                                switch (vmm.dispi_index) {
                                    case DISPI_INDEX_ID: val = 0xB0C5; break;
                                    case DISPI_INDEX_XRES: val = vmm.fb_width; break;
                                    case DISPI_INDEX_YRES: val = vmm.fb_height; break;
                                    case DISPI_INDEX_BPP: val = vmm.fb_bpp; break;
                                    case DISPI_INDEX_ENABLE: val = vmm.fb_enabled; break;
                                    case DISPI_INDEX_FB_START: val = (uint32_t)(vmm.fb_gpa & 0xFFFFFFFFULL); break;
                                    case DISPI_INDEX_FB_START_HIGH: val = (uint32_t)(vmm.fb_gpa >> 32); break;
                                    default: val = 0; break;
                                }
                                memcpy(ptr, &val, size);
                                { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN Bochs data (idx=0x%x) -> %s", vmm.dispi_index, b); }
                                break;
                            }
                            default:
                                memset(ptr, 0, size);
                                vlog("Unhandled GUEST IN port=0x%04x", port);
                                break;
                        }
                    }
                }
                break;
            }
            case KVM_EXIT_MMIO: {
                uint64_t phys = vmm.cpu_ctrl->mmio.phys_addr;
                uint8_t *data = vmm.cpu_ctrl->mmio.data;
                int len = vmm.cpu_ctrl->mmio.len;
                if (vmm.cpu_ctrl->mmio.is_write) {
                    handle_mmio_write(phys, data, len);
                } else {
                    handle_mmio_read(phys, data, len);
                }
                break;
            }
            case KVM_EXIT_SHUTDOWN:
                log_time_prefix(); printf("Guest requested shutdown\n");
                running = 0;
                break;
            default:
                log_time_prefix(); printf("Unhandled exit reason %u\n", vmm.cpu_ctrl->exit_reason);
                break;
        }

        /* SDL event handling (keyboard -> i8042) */
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) { running = 0; break; }
            if (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP) {
                uint8_t sc = sdl_to_ps2_make(ev.key.keysym.sym);
                if (sc) {
                    i8042_inject_scancode(sc, ev.type == SDL_KEYUP);
                }
                if (ev.key.keysym.sym == SDLK_ESCAPE) { running = 0; break; }
            }
        }

        /* GUI update throttle */
        uint32_t now = SDL_GetTicks();
        if (now - last_gui_update > 16) {
            /* In a full implementation we'd copy guest framebuffer to texture here */
            SDL_RenderClear(ren);
            SDL_RenderPresent(ren);
            last_gui_update = now;
        }
    }

    /* cleanup */
    if (vmm.fw_userspace) munmap(vmm.fw_userspace, vmm.fw_map_size);
    if (vmm.mem_area) munmap(vmm.mem_area, GUEST_MEM_SIZE);
    if (vmm.cpu_ctrl) munmap(vmm.cpu_ctrl, vmm.vcpu_mmap_size);
    if (vmm.vcpu_fd >= 0) close(vmm.vcpu_fd);
    if (vmm.vm_fd >= 0) close(vmm.vm_fd);
    if (vmm.kvm_fd >= 0) close(vmm.kvm_fd);

    SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();

    return 0;
}
