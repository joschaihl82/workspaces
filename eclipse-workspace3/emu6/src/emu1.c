/* emu.c
   KVM-based minimal emulator (patched vm_init for robust reset)
   - loads OVMF.fd at high guest-physical address so reset vector 0xFFFFFFF0 is inside the image
   - sets CPUID from host to vcpu
   - sets full segment registers and a safe stack
   - bochs/dispi MMIO, minimal i8042, SDL2 framebuffer
   - verbose logging via EMU_VERBOSE=1
   - extended tracing/logging added throughout run loop and handlers
   - Added: Local APIC MMIO stub, APIC timer emulation with KVM_INTERRUPT, PIC 8259A stub, CMOS/RTC stub, improved fw_cfg stub, IOAPIC stub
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

#define FB_DEFAULT_GPA 0x00E00000ULL
#define FB_DEFAULT_WIDTH 800
#define FB_DEFAULT_HEIGHT 600
#define FB_DEFAULT_BPP 32

#define DISPI_MMIO_GPA 0xFEC00000ULL
#define DISPI_MMIO_SIZE 0x1000

#define I8042_DATA_PORT 0x60
#define I8042_STATUS_PORT 0x64

/* Local APIC range */
#define APIC_GPA 0xFEE00000ULL
#define APIC_SIZE 0x1000

/* IOAPIC range (simple stub) */
#define IOAPIC_GPA 0xFEC00000ULL
#define IOAPIC_SIZE 0x20

/* Logging tuning */
static int verbose = 1;
#define LOG_SNAPSHOT_INTERVAL 50 /* log CPU snapshot every N exits when verbose */

static void die(const char *msg) { perror(msg); exit(1); }

struct vm_state {
    int kvm_fd;
    int vm_fd;
    int vcpu_fd;
    void *guest_mem;
    struct kvm_run *run;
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
} vm;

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
    if (ioctl(vm.vcpu_fd, KVM_GET_REGS, &regs) < 0) return;
    if (ioctl(vm.vcpu_fd, KVM_GET_SREGS, &sregs) < 0) return;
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
        vm.i8042_outbuf = 0xF0;
        vm.i8042_status |= 1;
        vm.i8042_break_pending = sc;
        vlog("i8042: inject BREAK sc=0x%02x", sc);
    } else {
        vm.i8042_outbuf = sc;
        vm.i8042_status |= 1;
        vm.i8042_break_pending = 0;
        vlog("i8042: inject MAKE sc=0x%02x", sc);
    }
}

static uint8_t i8042_read_data(void) {
    uint8_t v = vm.i8042_outbuf;
    if (v == 0xF0 && vm.i8042_break_pending) {
        vm.i8042_outbuf = vm.i8042_break_pending;
        vm.i8042_break_pending = 0;
    } else {
        vm.i8042_outbuf = 0;
        vm.i8042_status &= ~1;
    }
    vlog("i8042: read_data -> 0x%02x status=0x%02x", v, vm.i8042_status);
    return v;
}

/* PIC 8259A stub state */
static uint8_t pic1_mask = 0xFF;
static uint8_t pic2_mask = 0xFF;

/* CMOS/RTC stub */
static uint8_t cmos_ram[128];
static uint8_t cmos_index = 0;

/* fw_cfg stub: simple buffer and index */
#define FW_CFG_MAX 65536
static uint8_t fw_cfg_buf[FW_CFG_MAX];
static size_t fw_cfg_size = 0;
static uint32_t fw_cfg_selector = 0;
static size_t fw_cfg_offset = 0;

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

/* dispi handlers */
static void handle_mmio_write(uint64_t phys, uint8_t *data, int len) {
    uint64_t off = phys - DISPI_MMIO_GPA;
    if (off == 0x0 && len == 4) {
        vm.dispi_index = *(uint32_t*)data;
        vlog("MMIO: set index = 0x%x", vm.dispi_index);
        return;
    }
    if (off == 0x4 && len == 4) {
        uint32_t val = *(uint32_t*)data;
        vlog("MMIO: write data=0x%x to index=0x%x", val, vm.dispi_index);
        switch (vm.dispi_index) {
            case DISPI_INDEX_XRES: vm.fb_width = val; vlog("DISPI: XRES=%u", vm.fb_width); break;
            case DISPI_INDEX_YRES: vm.fb_height = val; vlog("DISPI: YRES=%u", vm.fb_height); break;
            case DISPI_INDEX_BPP: vm.fb_bpp = val; vlog("DISPI: BPP=%u", vm.fb_bpp); break;
            case DISPI_INDEX_ENABLE: vm.fb_enabled = (val != 0); vlog("DISPI: ENABLE=%u", vm.fb_enabled); break;
            case DISPI_INDEX_FB_START: vm.fb_gpa = (vm.fb_gpa & 0xFFFFFFFF00000000ULL) | (uint64_t)val; vlog("DISPI: FB_START low=0x%x", val); break;
            case DISPI_INDEX_FB_START_HIGH: vm.fb_gpa = ((uint64_t)val << 32) | (vm.fb_gpa & 0xFFFFFFFFULL); vlog("DISPI: FB_START high=0x%x", val); break;
            default: vlog("DISPI: write to unknown index 0x%x", vm.dispi_index); break;
        }
        return;
    }
    vlog("MMIO: write at off 0x%llx len %d ignored", (unsigned long long)off, len);
}

static void handle_mmio_read(uint64_t phys, uint8_t *data, int len) {
    uint64_t off = phys - DISPI_MMIO_GPA;
    if (off == 0x0 && len == 4) { *(uint32_t*)data = vm.dispi_index; vlog("MMIO: read index -> 0x%x", vm.dispi_index); return; }
    if (off == 0x4 && len == 4) {
        uint32_t val = 0;
        switch (vm.dispi_index) {
            case DISPI_INDEX_ID: val = 0xB0C5; break;
            case DISPI_INDEX_XRES: val = vm.fb_width; break;
            case DISPI_INDEX_YRES: val = vm.fb_height; break;
            case DISPI_INDEX_BPP: val = vm.fb_bpp; break;
            case DISPI_INDEX_ENABLE: val = vm.fb_enabled; break;
            case DISPI_INDEX_FB_START: val = (uint32_t)(vm.fb_gpa & 0xFFFFFFFFULL); break;
            case DISPI_INDEX_FB_START_HIGH: val = (uint32_t)(vm.fb_gpa >> 32); break;
            default: val = 0; break;
        }
        *(uint32_t*)data = val;
        vlog("MMIO: read index=0x%x -> 0x%x", vm.dispi_index, val);
        return;
    }
    memset(data, 0, len);
}

/* APIC MMIO handlers (very small stub) */
static void apic_mmio_read(uint64_t off, uint8_t *data, int len) {
    if (off < APIC_SIZE) {
        uint32_t val = apic_regs[off / 4];
        memcpy(data, &val, len);
        vlog("APIC READ off=0x%llx val=0x%08x", (unsigned long long)off, val);
    } else {
        memset(data, 0, len);
        vlog("APIC READ off out of range 0x%llx", (unsigned long long)off);
    }
}

static void apic_mmio_write(uint64_t off, uint8_t *data, int len) {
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
static void ioapic_mmio_read(uint64_t off, uint8_t *data, int len) {
    if (off < IOAPIC_SIZE) {
        uint32_t val = ioapic_regs[off / 4];
        memcpy(data, &val, len);
        vlog("IOAPIC READ off=0x%llx val=0x%08x", (unsigned long long)off, val);
    } else {
        memset(data, 0, len);
        vlog("IOAPIC READ out of range 0x%llx", (unsigned long long)off);
    }
}

static void ioapic_mmio_write(uint64_t off, uint8_t *data, int len) {
    if (off < IOAPIC_SIZE) {
        uint32_t val = 0;
        memcpy(&val, data, len);
        ioapic_regs[off / 4] = val;
        vlog("IOAPIC WRITE off=0x%llx val=0x%08x", (unsigned long long)off, val);
    } else {
        vlog("IOAPIC WRITE out of range 0x%llx", (unsigned long long)off);
    }
}

/* fw_cfg initialization: create a small directory and a few entries */
static void fw_cfg_init(void) {
    const char *sig = "QEMU";
    size_t pos = 0;
    for (int i = 0; i < 256 && pos + 4 < FW_CFG_MAX; ++i) {
        memcpy(&fw_cfg_buf[pos], sig, 4);
        pos += 4;
    }
    const char *ramstr = "RAM:512M";
    if (pos + strlen(ramstr) + 1 < FW_CFG_MAX) {
        memcpy(&fw_cfg_buf[pos], ramstr, strlen(ramstr));
        pos += strlen(ramstr);
    }
    fw_cfg_size = pos;
    vlog("fw_cfg: initialized %zu bytes", fw_cfg_size);
}

/* Helper: copy host supported CPUID to vcpu (improves firmware compatibility) */
static void copy_host_cpuid_to_vcpu(int kvm_fd, int vcpu_fd) {
    int ret;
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
    /* Decrement current by elapsed microseconds scaled by divide */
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
        if (ioctl(vm.vm_fd, KVM_INTERRUPT, &kint) == 0) {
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
            /* one-shot: leave at zero */
            vlog("APIC TIMER: one-shot expired");
        }
    }
}

static void vm_init(const char *fw_path) {
    vm.kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (vm.kvm_fd < 0) die("open /dev/kvm");

    vm.vm_fd = ioctl(vm.kvm_fd, KVM_CREATE_VM, (unsigned long)0);
    if (vm.vm_fd < 0) die("KVM_CREATE_VM");

    vm.guest_mem = mmap(NULL, GUEST_MEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (vm.guest_mem == MAP_FAILED) die("mmap guest_mem");

    struct kvm_userspace_memory_region memreg = {
        .slot = 0,
        .guest_phys_addr = 0x0,
        .memory_size = GUEST_MEM_SIZE,
        .userspace_addr = (uint64_t)vm.guest_mem,
    };
    if (ioctl(vm.vm_fd, KVM_SET_USER_MEMORY_REGION, &memreg) < 0) die("KVM_SET_USER_MEMORY_REGION");

    int ffd = open(fw_path, O_RDONLY);
    if (ffd < 0) die("open firmware");
    struct stat st;
    if (fstat(ffd, &st) < 0) die("fstat firmware");
    size_t fsize = st.st_size;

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
    if (ioctl(vm.vm_fd, KVM_SET_USER_MEMORY_REGION, &fw_region) < 0) die("KVM_SET_USER_MEMORY_REGION fw");

    vm.fw_userspace = fw_userspace;
    vm.fw_map_size = map_size;

    log_time_prefix();
    printf("INIT: FW loaded. Size: 0x%zx, GPA: 0x%llx, End: 0x%llx\n", fsize, (unsigned long long)fw_gpa, (unsigned long long)fw_gpa + fsize);
    log_time_prefix();
    printf("INIT: Reset Vector (0xFFFFFFF0) content: ");
    uint8_t *rv_ptr = (uint8_t *)fw_userspace + (fsize - 16);
    for(int i=0; i<16; i++) printf("%02x ", rv_ptr[i]);
    printf("\n");

    vm.vcpu_fd = ioctl(vm.vm_fd, KVM_CREATE_VCPU, (unsigned long)0);
    if (vm.vcpu_fd < 0) die("KVM_CREATE_VCPU");

    vm.vcpu_mmap_size = ioctl(vm.kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
    if (vm.vcpu_mmap_size <= 0) die("KVM_GET_VCPU_MMAP_SIZE");

    vm.run = mmap(NULL, vm.vcpu_mmap_size, PROT_READ | PROT_WRITE, MAP_SHARED, vm.vcpu_fd, 0);
    if (vm.run == MAP_FAILED) die("mmap kvm_run");

    copy_host_cpuid_to_vcpu(vm.kvm_fd, vm.vcpu_fd);

    struct kvm_sregs sregs;
    if (ioctl(vm.vcpu_fd, KVM_GET_SREGS, &sregs) < 0) die("KVM_GET_SREGS");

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

    if (ioctl(vm.vcpu_fd, KVM_SET_SREGS, &sregs) < 0) die("KVM_SET_SREGS");

    struct kvm_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.rip = 0xfff0;
    regs.rflags = 0x2;

    if (ioctl(vm.vcpu_fd, KVM_SET_REGS, &regs) < 0) die("KVM_SET_REGS");

    log_time_prefix();
    printf("INIT: VCPU entry point set to CS:IP = 0xf000:0xfff0 (Phys: 0xfffffff0)\n");

    vm.fb_gpa = FB_DEFAULT_GPA;
    vm.fb_width = FB_DEFAULT_WIDTH;
    vm.fb_height = FB_DEFAULT_HEIGHT;
    vm.fb_bpp = FB_DEFAULT_BPP;
    vm.fb_enabled = 1;
    vm.dispi_index = 0;
    vm.i8042_outbuf = 0;
    vm.i8042_status = 0;
    vm.i8042_break_pending = 0;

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
    if (ioctl(vm.vcpu_fd, KVM_GET_REGS, &regs) < 0) { perror("KVM_GET_REGS"); return; }
    if (ioctl(vm.vcpu_fd, KVM_GET_SREGS, &sregs) < 0) { perror("KVM_GET_SREGS"); return; }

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
        hexdump((uint8_t*)vm.guest_mem + phys, 64, phys);
    } else if (phys >= FIRMWARE_GPA && phys < FIRMWARE_GPA + vm.fw_map_size) {
        uint64_t off = phys - FIRMWARE_GPA;
        size_t to_dump = (off + 64 <= vm.fw_map_size) ? 64 : (vm.fw_map_size - off);
        hexdump((uint8_t*)vm.fw_userspace + off, to_dump, phys);
    } else {
        printf("  phys 0x%llx outside guest_mem and firmware mapping\n", (unsigned long long)phys);
    }
}

/* main loop (unchanged logging/IO/MMIO handling) */
int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "Usage: %s OVMF.fd\n", argv[0]); return 1; }
    if (getenv("EMU_VERBOSE")) verbose = 1;

    vm_init(argv[1]);

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) die("SDL_Init");

    SDL_Window *win = SDL_CreateWindow("Gemini KVM Pro - OVMF Boot",
                                       SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       vm.fb_width, vm.fb_height, SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE);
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

        int kvm_ret = ioctl(vm.vcpu_fd, KVM_RUN, 0);

        if (kvm_ret < 0) {
            if (errno == EINTR) { if (verbose) { log_time_prefix(); printf("KVM_RUN interrupted by signal\n"); } continue; }
            log_time_prefix(); printf("KVM_RUN fatal error: %s (%d)\n", strerror(errno), errno);
            break;
        }

        exit_counter++;
        if (verbose) {
            log_time_prefix();
            printf("KVM_RUN returned, exit_reason=%u\n", vm.run->exit_reason);
        }

        /* 2. EXIT HANDLING */
        switch (vm.run->exit_reason) {
            case KVM_EXIT_IO: {
                uint16_t port = vm.run->io.port;
                uint8_t  dir  = vm.run->io.direction;
                uint32_t size = vm.run->io.size;
                uint8_t *data = (uint8_t*)vm.run + vm.run->io.data_offset;
                uint32_t count = vm.run->io.count;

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
                            case 0x510: /* fw_cfg selector (2 bytes) */
                                if (size >= 1) {
                                    fw_cfg_selector = (uint32_t)(ptr[0]);
                                    fw_cfg_offset = 0;
                                    vlog("fw_cfg selector write 0x%02x", (unsigned)fw_cfg_selector);
                                }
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
                            default:
                                vlog("Unhandled GUEST OUT port=0x%04x data=0x%02x", port, *ptr);
                                break;
                        }
                    } else { // GUEST IN
                        switch (port) {
                            case 0x511: { /* fw_cfg data */
                                if (fw_cfg_size == 0) {
                                    *ptr = 0;
                                } else {
                                    *ptr = fw_cfg_buf[fw_cfg_offset % fw_cfg_size];
                                    fw_cfg_offset++;
                                }
                                char b[64]; hexdump_inline(ptr, size, b, sizeof(b));
                                vlog("GUEST IN fw_cfg data -> %s", b);
                                break;
                            }
                            case 0xCF8: case 0xCFC: memset(ptr, 0xFF, size); { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN PCI read -> %s", b); } break;
                            case I8042_DATA_PORT:   *ptr = i8042_read_data(); { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN i8042 data -> %s", b); } break;
                            case I8042_STATUS_PORT: *ptr = vm.i8042_status | 0x02; { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN i8042 status -> %s", b); } break; /* bit 1: output buffer empty */
                            case 0x21: /* PIC1 read (mask) */
                                *ptr = pic1_mask;
                                { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN PIC1 mask -> %s", b); }
                                break;
                            case 0xA1: /* PIC2 read (mask) */
                                *ptr = pic2_mask;
                                { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN PIC2 mask -> %s", b); }
                                break;
                            case 0x70: /* CMOS index read (rare) */
                                *ptr = cmos_index;
                                { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN CMOS index -> %s", b); }
                                break;
                            case 0x71: /* CMOS data read */
                                *ptr = cmos_ram[cmos_index & 0x7F];
                                { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN CMOS data idx=0x%02x -> %s", cmos_index, b); }
                                break;
                            default:
                                memset(ptr, 0x00, size);
                                { char b[64]; hexdump_inline(ptr, size, b, sizeof(b)); vlog("GUEST IN default port=0x%04x -> %s", port, b); }
                                break;
                        }
                    }
                }
                break;
            }

            case KVM_EXIT_MMIO: {
                uint64_t phys = vm.run->mmio.phys_addr;
                int is_write = vm.run->mmio.is_write;
                int len = vm.run->mmio.len;
                char bufhex[256];
                int showlen = len > 64 ? 64 : len;
                hexdump_inline(vm.run->mmio.data, showlen, bufhex, sizeof(bufhex));
                vlog("MMIO EXIT: phys=0x%llx is_write=%d len=%d data(first)=%s",
                     (unsigned long long)phys, is_write, len, bufhex);

                /* DISPI */
                if (phys >= DISPI_MMIO_GPA && phys < DISPI_MMIO_GPA + DISPI_MMIO_SIZE) {
                    if (is_write) handle_mmio_write(phys, vm.run->mmio.data, len);
                    else handle_mmio_read(phys, vm.run->mmio.data, len);
                    break;
                }

                /* Local APIC */
                if (phys >= APIC_GPA && phys < APIC_GPA + APIC_SIZE) {
                    uint64_t off = phys - APIC_GPA;
                    if (is_write) apic_mmio_write(off, vm.run->mmio.data, len);
                    else apic_mmio_read(off, vm.run->mmio.data, len);
                    break;
                }

                /* IOAPIC */
                if (phys >= IOAPIC_GPA && phys < IOAPIC_GPA + IOAPIC_SIZE) {
                    uint64_t off = phys - IOAPIC_GPA;
                    if (is_write) ioapic_mmio_write(off, vm.run->mmio.data, len);
                    else ioapic_mmio_read(off, vm.run->mmio.data, len);
                    break;
                }

                /* Unhandled MMIO: zero reads, ignore writes */
                if (!is_write) {
                    memset(vm.run->mmio.data, 0, len);
                    vlog("MMIO: read from unmapped phys 0x%llx -> zeroed", (unsigned long long)phys);
                } else {
                    vlog("MMIO: write to unmapped phys 0x%llx ignored", (unsigned long long)phys);
                }
                break;
            }

            case KVM_EXIT_HLT:
                log_time_prefix(); printf("KVM_EXIT_HLT: Guest power off.\n");
                if (verbose) dump_regs_and_memory();
                running = 0;
                break;

            case KVM_EXIT_SHUTDOWN:
                log_time_prefix(); printf("KVM_EXIT_SHUTDOWN: Triple Fault!\n");
                dump_regs_and_memory();
                running = 0;
                break;

            default:
                log_time_prefix(); printf("Unhandled KVM exit reason: %u\n", vm.run->exit_reason);
                if (verbose) dump_regs_and_memory();
                running = 0;
                break;
        }

        /* 3. GUI & FRAMEBUFFER UPDATE (30 Hz) */
        uint32_t ticks = SDL_GetTicks();
        if (ticks - last_gui_update > 33) {
            last_gui_update = ticks;

            /* SDL Events */
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {
                if (ev.type == SDL_QUIT) {
                    vlog("SDL: QUIT event");
                    running = 0;
                }
                if (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP) {
                    uint8_t sc = sdl_to_ps2_make(ev.key.keysym.sym);
                    if (sc) {
                        i8042_inject_scancode(sc, ev.type == SDL_KEYUP);
                        vlog("SDL: key %s sym=%d sc=0x%02x", ev.type == SDL_KEYDOWN ? "DOWN" : "UP", ev.key.keysym.sym, sc);
                    } else {
                        vlog("SDL: key %s sym=%d (no mapping)", ev.type == SDL_KEYDOWN ? "DOWN" : "UP", ev.key.keysym.sym);
                    }
                    if (ev.key.keysym.sym == SDLK_ESCAPE) {
                        log_time_prefix(); printf("ESC pressed in window - exiting.\n");
                        running = 0;
                    }
                }
                if (ev.type == SDL_WINDOWEVENT) {
                    vlog("SDL: window event type=%d", ev.window.event);
                }
            }

            /* Framebuffer Rendering */
            if (vm.fb_enabled) {
                uint32_t bytes_per_pixel = vm.fb_bpp / 8;
                uint32_t pitch = vm.fb_width * bytes_per_pixel;
                size_t total_size = (size_t)pitch * vm.fb_height;

                if (vm.fb_gpa + total_size <= GUEST_MEM_SIZE) {
                    void *src_ptr = (uint8_t*)vm.guest_mem + vm.fb_gpa;

                    SDL_Rect rect = {0, 0, (int)vm.fb_width, (int)vm.fb_height};
                    SDL_UpdateTexture(tex, &rect, src_ptr, (int)pitch);

                    SDL_RenderClear(ren);
                    SDL_RenderCopy(ren, tex, &rect, NULL);
                    SDL_RenderPresent(ren);
                    vlog("FB: rendered %ux%u bpp=%u gpa=0x%llx pitch=%u",
                         vm.fb_width, vm.fb_height, vm.fb_bpp, (unsigned long long)vm.fb_gpa, pitch);
                } else {
                    vlog("FB: fb_gpa 0x%llx + size 0x%zx outside guest_mem (GUEST_MEM_SIZE=0x%llx)",
                         (unsigned long long)vm.fb_gpa, total_size, (unsigned long long)GUEST_MEM_SIZE);
                }
            }
        }
    }

    /* CLEANUP */
    log_time_prefix(); printf("Shutting down emulator...\n");
    SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();

    /* Unmap and close resources */
    if (vm.fw_userspace) munmap(vm.fw_userspace, vm.fw_map_size);
    if (vm.guest_mem) munmap(vm.guest_mem, GUEST_MEM_SIZE);
    if (vm.run) munmap(vm.run, vm.vcpu_mmap_size);
    if (vm.vcpu_fd >= 0) close(vm.vcpu_fd);
    if (vm.vm_fd >= 0) close(vm.vm_fd);
    if (vm.kvm_fd >= 0) close(vm.kvm_fd);

    log_time_prefix(); printf("Emulator exited cleanly.\n");
    return 0;
}
