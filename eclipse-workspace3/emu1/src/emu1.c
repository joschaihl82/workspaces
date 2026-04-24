// emu.c
// Compile: gcc emu.c -o emu -lSDL2 -lpthread
// Requires root or CAP_SYS_ADMIN for /dev/kvm

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/kvm.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <assert.h>
#include <pthread.h>
#include <sys/select.h>
#include <sys/time.h>
#include <SDL2/SDL.h>
#include <signal.h>

#ifndef KVM_DEVICE
#define KVM_DEVICE "/dev/kvm"
#endif

#define GUEST_MEM_SIZE (512ULL * 1024 * 1024)
#define OVMF_COPY_LOW_ADDR 0x000F0000ULL
#define RESET_VECTOR_PHYS  0x000FFFF0ULL
#define PFLASH_GUEST_ADDR 0xFF000000ULL
#define FB_WIDTH 800
#define FB_HEIGHT 600
#define FRAMEBUFFER_SIZE (FB_WIDTH * FB_HEIGHT * 4) /* 32bpp */
#define COM1_PORT 0x3F8
#define PS2_DATA_PORT 0x60
#define PS2_STATUS_PORT 0x64
#define ATA_IO_BASE 0x1F0
#define SECTOR_SIZE 512

/* PCI config mechanism 1 ports */
#define PCI_CONFIG_ADDR 0xCF8
#define PCI_CONFIG_DATA 0xCFC

/* Our fake PCI device location */
#define PCI_BUS 0
#define PCI_DEV 1
#define PCI_FUNC 0

/* CMOS ports */
#define CMOS_INDEX_PORT 0x70
#define CMOS_DATA_PORT  0x71

/* VGA I/O range */
#define VGA_IO_START 0x3B0
#define VGA_IO_END   0x3DF

struct kvm_state {
    int sys_fd;
    int vm_fd;
    int vcpu_fd;
    void *guest_mem;
    size_t mem_size;
    int vcpu_mmap_size;
    struct kvm_run *run;
    void *ovmf_mmap;
    size_t ovmf_size;
} kvm;

struct disk {
    int fd;
    off_t size;
    int enabled;
} disk_img;

static volatile sig_atomic_t terminate = 0;
static uint8_t ps2_status = 0x00;
static uint8_t ps2_data = 0x00;
static uint8_t framebuffer[FRAMEBUFFER_SIZE];
static uint8_t pci_cfg[256];
static uint32_t pci_cfg_addr = 0;

/* CMOS and VGA state */
static uint8_t cmos[128];
static uint8_t cmos_index = 0;
static uint8_t vga_io[VGA_IO_END - VGA_IO_START + 1];

static SDL_Window *sdl_window = NULL;
static SDL_Renderer *sdl_renderer = NULL;
static SDL_Texture *sdl_texture = NULL;

static void fatal(const char *msg) {
    perror(msg);
    exit(1);
}

static void print_hex(const uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        fprintf(stderr, "%02x", buf[i]);
        if (i + 1 < len) fputc(' ', stderr);
    }
}

/* Dump CPU registers (regs + sregs) */
static void dump_regs_and_sregs(int vcpu_fd) {
    struct kvm_regs regs;
    struct kvm_sregs sregs;
    if (ioctl(vcpu_fd, KVM_GET_REGS, &regs) == 0) {
        fprintf(stderr, "REGS: RIP=0x%llx RSP=0x%llx RFLAGS=0x%llx RAX=0x%llx RBX=0x%llx RCX=0x%llx RDX=0x%llx\n",
                (unsigned long long)regs.rip, (unsigned long long)regs.rsp, (unsigned long long)regs.rflags,
                (unsigned long long)regs.rax, (unsigned long long)regs.rbx, (unsigned long long)regs.rcx,
                (unsigned long long)regs.rdx);
    } else {
        fprintf(stderr, "KVM_GET_REGS failed: %s\n", strerror(errno));
    }
    if (ioctl(vcpu_fd, KVM_GET_SREGS, &sregs) == 0) {
        fprintf(stderr, "SREGS: CS.base=0x%llx CS.sel=0x%x CR0=0x%llx CR3=0x%llx CR4=0x%llx\n",
                (unsigned long long)sregs.cs.base, (unsigned)sregs.cs.selector,
                (unsigned long long)sregs.cr0, (unsigned long long)sregs.cr3, (unsigned long long)sregs.cr4);
    } else {
        fprintf(stderr, "KVM_GET_SREGS failed: %s\n", strerror(errno));
    }
}

/* Read EFER MSR via KVM_GET_MSRS (best-effort) */
static void dump_efer(int vcpu_fd) {
    const uint32_t EFER_MSR = 0xC0000080U;
    size_t sz = sizeof(struct kvm_msrs) + sizeof(struct kvm_msr_entry) * 1;
    struct kvm_msrs *msrs = malloc(sz);
    if (!msrs) return;
    memset(msrs, 0, sz);
    msrs->nmsrs = 1;
    msrs->entries[0].index = EFER_MSR;
    if (ioctl(vcpu_fd, KVM_GET_MSRS, msrs) < 0) {
        fprintf(stderr, "KVM_GET_MSRS failed: %s\n", strerror(errno));
        free(msrs);
        return;
    }
    fprintf(stderr, "MSR EFER(0x%08x) = 0x%llx\n", EFER_MSR, (unsigned long long)msrs->entries[0].data);
    free(msrs);
}

/* Dump current instruction bytes at RIP (best-effort phys translation) */
static void dump_current_instruction(int vcpu_fd, void *guest_mem, size_t guest_mem_size) {
    struct kvm_regs regs;
    struct kvm_sregs sregs;
    if (ioctl(vcpu_fd, KVM_GET_REGS, &regs) < 0) {
        fprintf(stderr, "dump_instr: KVM_GET_REGS failed: %s\n", strerror(errno));
        return;
    }
    if (ioctl(vcpu_fd, KVM_GET_SREGS, &sregs) < 0) {
        fprintf(stderr, "dump_instr: KVM_GET_SREGS failed: %s\n", strerror(errno));
        return;
    }

    uint64_t rip = regs.rip;

    /* If paging is enabled, we cannot reliably compute physical address without walking page tables */
    int paging = (sregs.cr0 & (1ULL << 31)) != 0;
    if (paging) {
        fprintf(stderr, "INSTR: RIP=0x%llx (paging active; cannot compute phys) CS.base=0x%llx\n",
                (unsigned long long)rip, (unsigned long long)sregs.cs.base);
    } else {
        uint64_t phys = rip;
        if (sregs.cs.base) phys = sregs.cs.base + (rip & 0xFFFFFFFFULL);
        if (phys >= guest_mem_size) {
            fprintf(stderr, "dump_instr: RIP 0x%llx phys 0x%llx outside guest RAM (mem_size=0x%zx)\n",
                    (unsigned long long)rip, (unsigned long long)phys, guest_mem_size);
            return;
        }
        size_t max_read = 16;
        if (phys + max_read > guest_mem_size) max_read = guest_mem_size - phys;
        uint8_t buf[64];
        memset(buf, 0, sizeof(buf));
        memcpy(buf, (uint8_t*)guest_mem + phys, max_read);
        fprintf(stderr, "INSTR: RIP=0x%llx phys=0x%llx CS.base=0x%llx bytes=%zu\n",
                (unsigned long long)rip, (unsigned long long)phys, (unsigned long long)sregs.cs.base, max_read);
        fprintf(stderr, "BYTES: ");
        print_hex(buf, max_read);
        fputc('\n', stderr);
        fprintf(stderr, "ASCII: ");
        for (size_t i = 0; i < max_read; ++i) {
            unsigned char c = buf[i];
            if (c >= 32 && c < 127) fputc(c, stderr); else fputc('.', stderr);
        }
        fputc('\n', stderr);
    }
}

/* --- KVM / VM Setup --- */

static int open_kvm(void) {
    int fd = open(KVM_DEVICE, O_RDWR | O_CLOEXEC);
    if (fd < 0) fatal("open /dev/kvm");
    return fd;
}

static void kvm_create_vm(void) {
    kvm.sys_fd = open_kvm();
    int api = ioctl(kvm.sys_fd, KVM_GET_API_VERSION, 0);
    if (api != KVM_API_VERSION) {
        fprintf(stderr, "KVM API version mismatch: %d\n", api);
        exit(1);
    }
    kvm.vm_fd = ioctl(kvm.sys_fd, KVM_CREATE_VM, (unsigned long)0);
    if (kvm.vm_fd < 0) fatal("KVM_CREATE_VM");
}

static void alloc_guest_memory(size_t size) {
    kvm.mem_size = size;
    kvm.guest_mem = mmap(NULL, size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (kvm.guest_mem == MAP_FAILED) fatal("mmap guest mem");

    struct kvm_userspace_memory_region region = {
        .slot = 0,
        .guest_phys_addr = 0x0,
        .memory_size = size,
        .userspace_addr = (uint64_t)kvm.guest_mem,
    };
    if (ioctl(kvm.vm_fd, KVM_SET_USER_MEMORY_REGION, &region) < 0) fatal("KVM_SET_USER_MEMORY_REGION");
}

/* copy entire file into guest at guest_addr (simple helper) */
static void load_file_to_guest_copy(const char *path, uint64_t guest_addr) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) fatal("open firmware");
    struct stat st;
    if (fstat(fd, &st) < 0) fatal("fstat firmware");
    if ((off_t)st.st_size > (off_t)kvm.mem_size) {
        fprintf(stderr, "firmware too large\n");
        close(fd);
        exit(1);
    }
    void *dst = (uint8_t*)kvm.guest_mem + guest_addr;
    ssize_t r = read(fd, dst, st.st_size);
    if (r < 0) fatal("read firmware");
    close(fd);
}

/* Map OVMF file into host memory and register as pflash at PFLASH_GUEST_ADDR */
static void map_ovmf_pflash(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) fatal("open ovmf for mmap");
    struct stat st;
    if (fstat(fd, &st) < 0) fatal("fstat ovmf");
    if (st.st_size == 0) fatal("ovmf size zero");
    kvm.ovmf_size = st.st_size;
    kvm.ovmf_mmap = mmap(NULL, kvm.ovmf_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (kvm.ovmf_mmap == MAP_FAILED) fatal("mmap ovmf");
    close(fd);

    struct kvm_userspace_memory_region rom_region = {
        .slot = 1,
        .guest_phys_addr = PFLASH_GUEST_ADDR,
        .memory_size = kvm.ovmf_size,
        .userspace_addr = (uint64_t)kvm.ovmf_mmap,
#ifdef KVM_MEM_READONLY
        .flags = KVM_MEM_READONLY,
#else
        .flags = 0,
#endif
    };
    if (ioctl(kvm.vm_fd, KVM_SET_USER_MEMORY_REGION, &rom_region) < 0) {
        rom_region.flags = 0;
        if (ioctl(kvm.vm_fd, KVM_SET_USER_MEMORY_REGION, &rom_region) < 0) fatal("KVM_SET_USER_MEMORY_REGION rom");
    }
}

/* Copy exact tail bytes of OVMF so reset vector 0xFFFF0 contains the last bytes of the image */
static void copy_ovmf_tail_to_reset(void) {
    if (!kvm.ovmf_mmap || kvm.ovmf_size == 0) return;

    /* Ensure the last 16 bytes of the OVMF image are placed so that physical address 0xFFFF0
       points to the last 16 bytes of the image (classic BIOS reset vector). */
    size_t tail_len = 16;
    if (kvm.ovmf_size < tail_len) tail_len = kvm.ovmf_size;

    /* Destination start such that RESET_VECTOR_PHYS points to the last 16 bytes */
    uint64_t dst_start = RESET_VECTOR_PHYS - (kvm.ovmf_size - tail_len);
    if (dst_start + kvm.ovmf_size > kvm.mem_size) {
        /* If it would overflow guest RAM, clamp so image fits at top of RAM */
        if (kvm.mem_size > kvm.ovmf_size) dst_start = kvm.mem_size - kvm.ovmf_size;
        else dst_start = 0;
    }

    /* Copy entire OVMF image into guest memory at dst_start so the tail aligns */
    memcpy((uint8_t*)kvm.guest_mem + dst_start, (uint8_t*)kvm.ovmf_mmap, kvm.ovmf_size);

    fprintf(stderr, "Copied OVMF image (size 0x%zx) to guest 0x%llx so reset vector 0x%llx points into it\n",
            kvm.ovmf_size, (unsigned long long)dst_start, (unsigned long long)RESET_VECTOR_PHYS);
}

/* Initialize a minimal PCI config for a display device whose BAR0 points to FRAMEBUFFER_BASE */
static void pci_init_cfg(void) {
    memset(pci_cfg, 0, sizeof(pci_cfg));
    pci_cfg[0x00] = 0x34; pci_cfg[0x01] = 0x12;
    pci_cfg[0x02] = 0x11; pci_cfg[0x03] = 0x11;
    pci_cfg[0x04] = 0x06; pci_cfg[0x05] = 0x00;
    pci_cfg[0x09] = 0x00; pci_cfg[0x0A] = 0x03; pci_cfg[0x0B] = 0x00;
    uint32_t bar0 = (uint32_t)(FRAMEBUFFER_BASE & 0xFFFFFFFF);
    pci_cfg[0x10] = bar0 & 0xFF;
    pci_cfg[0x11] = (bar0 >> 8) & 0xFF;
    pci_cfg[0x12] = (bar0 >> 16) & 0xFF;
    pci_cfg[0x13] = (bar0 >> 24) & 0xFF;
}

static int pci_addr_targets_ours(uint32_t addr) {
    if (!(addr & 0x80000000U)) return 0;
    uint32_t bus = (addr >> 16) & 0xFF;
    uint32_t dev = (addr >> 11) & 0x1F;
    uint32_t func = (addr >> 8) & 0x7;
    return (bus == PCI_BUS && dev == PCI_DEV && func == PCI_FUNC);
}

static void setup_disk_optional(const char *path) {
    if (!path) { disk_img.enabled = 0; return; }
    disk_img.fd = open(path, O_RDWR | O_CREAT, 0644);
    if (disk_img.fd < 0) fatal("open disk image");
    struct stat st;
    if (fstat(disk_img.fd, &st) < 0) fatal("fstat disk");
    disk_img.size = st.st_size;
    if (disk_img.size == 0) {
        disk_img.size = 64 * 1024 * 1024;
        if (ftruncate(disk_img.fd, disk_img.size) < 0) fatal("ftruncate disk");
    }
    disk_img.enabled = 1;
}

static void create_irq_and_pit(void) {
    if (ioctl(kvm.vm_fd, KVM_CREATE_IRQCHIP, 0) < 0) fatal("KVM_CREATE_IRQCHIP");
#ifdef KVM_CREATE_PIT2
    if (ioctl(kvm.vm_fd, KVM_CREATE_PIT2, 0) < 0) {
        if (ioctl(kvm.vm_fd, KVM_CREATE_PIT, 0) < 0) fatal("KVM_CREATE_PIT fallback failed");
    }
#else
    if (ioctl(kvm.vm_fd, KVM_CREATE_PIT, 0) < 0) fatal("KVM_CREATE_PIT");
#endif
}

static void create_vcpu(void) {
    kvm.vcpu_fd = ioctl(kvm.vm_fd, KVM_CREATE_VCPU, (unsigned long)0);
    if (kvm.vcpu_fd < 0) fatal("KVM_CREATE_VCPU");
    kvm.vcpu_mmap_size = ioctl(kvm.sys_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
    if (kvm.vcpu_mmap_size < 0) fatal("KVM_GET_VCPU_MMAP_SIZE");
    kvm.run = mmap(NULL, kvm.vcpu_mmap_size, PROT_READ | PROT_WRITE, MAP_SHARED, kvm.vcpu_fd, 0);
    if (kvm.run == MAP_FAILED) fatal("mmap kvm_run");
}

/* Set CPU state so reset vector points to RESET_VECTOR_PHYS */
static void setup_regs(void) {
    struct kvm_sregs sregs;
    if (ioctl(kvm.vcpu_fd, KVM_GET_SREGS, &sregs) < 0) fatal("KVM_GET_SREGS");

    /* Set segments for real-mode start */
    sregs.cs.selector = 0xF000;
    sregs.cs.base = 0x000F0000;
    sregs.ds.selector = 0;
    sregs.ds.base = 0;
    sregs.es.selector = 0;
    sregs.es.base = 0;
    sregs.ss.selector = 0;
    sregs.ss.base = 0;
    sregs.fs.selector = 0;
    sregs.fs.base = 0;
    sregs.gs.selector = 0;
    sregs.gs.base = 0;

    if (ioctl(kvm.vcpu_fd, KVM_SET_SREGS, &sregs) < 0) fatal("KVM_SET_SREGS");

    struct kvm_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.rip = RESET_VECTOR_PHYS;
    regs.rsp = 0x00080000ULL;
    regs.rflags = 0x00000002ULL;
    if (ioctl(kvm.vcpu_fd, KVM_SET_REGS, &regs) < 0) fatal("KVM_SET_REGS");
}

/* --- IO / MMIO Handler mit Logging --- */

static void handle_io_in(uint16_t port, uint8_t *data, size_t size) {
    if (port == PS2_DATA_PORT && size == 1) {
        data[0] = ps2_data; ps2_data = 0;
    } else if (port == PS2_STATUS_PORT && size == 1) {
        data[0] = ps2_status;
    } else if (port == COM1_PORT && size == 1) {
        data[0] = 0;
    } else if (port == CMOS_INDEX_PORT && size == 1) {
        data[0] = cmos_index;
        fprintf(stderr, "CMOS: read index=0x%02x\n", data[0]);
    } else if (port == CMOS_DATA_PORT && size == 1) {
        uint8_t v = cmos[cmos_index & 0x7F];
        data[0] = v;
        fprintf(stderr, "CMOS: read data idx=0x%02x val=0x%02x\n", cmos_index, v);
    } else if (port >= VGA_IO_START && port <= VGA_IO_END) {
        size_t idx = port - VGA_IO_START;
        for (size_t i = 0; i < size; ++i) {
            data[i] = vga_io[idx + i];
        }
        fprintf(stderr, "VGA IO: read port=0x%x size=%zu\n", port, size);
    } else if (port == PCI_CONFIG_ADDR && size == 4) {
        uint32_t val = pci_cfg_addr; memcpy(data, &val, 4);
        fprintf(stderr, "PCI: read CONFIG_ADDR = 0x%08x\n", val);
    } else if (port >= PCI_CONFIG_DATA && port < PCI_CONFIG_DATA + 4) {
        uint32_t offset = port - PCI_CONFIG_DATA;
        uint32_t reg = (pci_cfg_addr & 0xFC) + offset;
        uint32_t val = 0xFFFFFFFFU;
        if (pci_addr_targets_ours(pci_cfg_addr) && reg < 256) {
            val = 0;
            for (int i = 0; i < 4; ++i) {
                uint32_t idx = reg + i;
                uint8_t b = (idx < 256) ? pci_cfg[idx] : 0xFF;
                val |= ((uint32_t)b) << (i * 8);
            }
            fprintf(stderr, "PCI: read CONFIG_DATA reg=0x%x val=0x%08x\n", reg, val);
        } else {
            fprintf(stderr, "PCI: read CONFIG_DATA reg=0x%x (not our device)\n", reg);
        }
        memcpy(data, &val, 4);
    } else if (port >= ATA_IO_BASE && port < ATA_IO_BASE + 8) {
        for (size_t i = 0; i < size; ++i) data[i] = 0xFF;
    } else {
        for (size_t i = 0; i < size; ++i) data[i] = 0xFF;
    }
}

static void handle_io_out(uint16_t port, const uint8_t *data, size_t size) {
    if (port == PS2_DATA_PORT && size == 1) {
        uint8_t v = data[0];
        if (v >= 32 && v < 127) putchar(v);
        fflush(stdout);
    } else if (port == PS2_STATUS_PORT && size == 1) {
        ps2_status = data[0];
    } else if (port == COM1_PORT && size == 1) {
        putchar(data[0]); fflush(stdout);
    } else if (port == CMOS_INDEX_PORT && size == 1) {
        cmos_index = data[0] & 0x7F;
        fprintf(stderr, "CMOS: write index=0x%02x\n", cmos_index);
    } else if (port == CMOS_DATA_PORT && size == 1) {
        cmos[cmos_index & 0x7F] = data[0];
        fprintf(stderr, "CMOS: write data idx=0x%02x val=0x%02x\n", cmos_index, data[0]);
    } else if (port >= VGA_IO_START && port <= VGA_IO_END) {
        size_t idx = port - VGA_IO_START;
        for (size_t i = 0; i < size; ++i) {
            vga_io[idx + i] = data[i];
        }
        fprintf(stderr, "VGA IO: write port=0x%x size=%zu data=", port, size);
        print_hex(data, size);
        fputc('\n', stderr);
    } else if (port == PCI_CONFIG_ADDR && size == 4) {
        uint32_t val; memcpy(&val, data, 4); pci_cfg_addr = val;
        fprintf(stderr, "PCI: write CONFIG_ADDR = 0x%08x\n", val);
    } else if (port >= PCI_CONFIG_DATA && port < PCI_CONFIG_DATA + 4) {
        uint32_t offset = port - PCI_CONFIG_DATA;
        uint32_t reg = (pci_cfg_addr & 0xFC) + offset;
        if (pci_addr_targets_ours(pci_cfg_addr) && reg < 256) {
            for (int i = 0; i < 4; ++i) {
                uint32_t idx = reg + i;
                if (idx < 256) pci_cfg[idx] = data[i];
            }
            fprintf(stderr, "PCI: write CONFIG_DATA reg=0x%x data=", reg);
            print_hex(data, size);
            fputc('\n', stderr);
        } else {
            fprintf(stderr, "PCI: write CONFIG_DATA reg=0x%x (not our device) data=", reg);
            print_hex(data, size);
            fputc('\n', stderr);
        }
    } else if (port >= ATA_IO_BASE && port < ATA_IO_BASE + 8) {
        /* ATA commands ignored */
    } else {
        /* unhandled */
    }
}

/* Disk helpers */
static ssize_t disk_read_sector(uint64_t lba, void *buf, size_t count) {
    if (!disk_img.enabled) return -1;
    off_t off = lba * SECTOR_SIZE;
    ssize_t want = count * SECTOR_SIZE;
    if (off + want > disk_img.size) return -1;
    if (pread(disk_img.fd, buf, want, off) != want) return -1;
    return want;
}
static ssize_t disk_write_sector(uint64_t lba, const void *buf, size_t count) {
    if (!disk_img.enabled) return -1;
    off_t off = lba * SECTOR_SIZE;
    ssize_t want = count * SECTOR_SIZE;
    if (off + want > disk_img.size) return -1;
    if (pwrite(disk_img.fd, buf, want, off) != want) return -1;
    return want;
}

/* MMIO handlers: log when guest writes to framebuffer (detailliert) */
static void handle_mmio_read(uint64_t addr, void *data, size_t len) {
    if (addr >= FRAMEBUFFER_BASE && addr < FRAMEBUFFER_BASE + FRAMEBUFFER_SIZE) {
        uint64_t off = addr - FRAMEBUFFER_BASE;
        memcpy(data, framebuffer + off, len);
    } else {
        memset(data, 0xFF, len);
    }
}

static void handle_mmio_write(uint64_t addr, const void *data, size_t len) {
    if (addr >= FRAMEBUFFER_BASE && addr < FRAMEBUFFER_BASE + FRAMEBUFFER_SIZE) {
        uint64_t off = addr - FRAMEBUFFER_BASE;
        if (off + len <= FRAMEBUFFER_SIZE) {
            memcpy(framebuffer + off, data, len);
            fprintf(stderr, "Framebuffer write: phys=0x%llx off=0x%llx len=%zu\n",
                    (unsigned long long)addr, (unsigned long long)off, len);
            size_t show = (len < 16) ? len : 16;
            fprintf(stderr, "Framebuffer data (first %zu bytes): ", show);
            print_hex((const uint8_t*)data, show);
            fputc('\n', stderr);
        } else {
            fprintf(stderr, "Framebuffer write out of bounds: addr=0x%llx len=%zu\n",
                    (unsigned long long)addr, len);
        }
    } else {
        /* ignore other MMIO */
    }
}

/* --- vCPU loop mit Instruktionsdump --- */

static void run_vcpu_loop(void) {
    int exit_count = 0;
    while (!terminate) {
        if (ioctl(kvm.vcpu_fd, KVM_RUN, 0) < 0) {
            if (errno == EINTR) {
                if (terminate) break;
                continue;
            }
            fatal("KVM_RUN");
        }

        /* Dump current instruction at RIP (best-effort) for every exit */
        dump_current_instruction(kvm.vcpu_fd, kvm.guest_mem, kvm.mem_size);

        exit_count++;
        switch (kvm.run->exit_reason) {
            case KVM_EXIT_HLT:
                fprintf(stderr, "[KVM_EXIT_HLT] guest halted\n");
                dump_regs_and_sregs(kvm.vcpu_fd);
                dump_efer(kvm.vcpu_fd);
                return;
            case KVM_EXIT_IO: {
                uint16_t port = kvm.run->io.port;
                size_t size = kvm.run->io.size;
                int count = kvm.run->io.count;
                uint8_t *data_ptr = (uint8_t*)kvm.run + kvm.run->io.data_offset;
                fprintf(stderr, "[KVM_EXIT_IO] dir=%s port=0x%x size=%zu count=%d\n",
                        (kvm.run->io.direction == KVM_EXIT_IO_OUT) ? "OUT" : "IN",
                        port, size, count);
                if (kvm.run->io.direction == KVM_EXIT_IO_OUT) {
                    for (int i = 0; i < count; ++i) {
                        fprintf(stderr, "  OUT data: ");
                        print_hex(&data_ptr[i*size], size);
                        fputc('\n', stderr);
                        handle_io_out(port, &data_ptr[i*size], size);
                    }
                } else {
                    for (int i = 0; i < count; ++i) {
                        handle_io_in(port, &data_ptr[i*size], size);
                        fprintf(stderr, "  IN returned: ");
                        print_hex(&data_ptr[i*size], size);
                        fputc('\n', stderr);
                    }
                }
                break;
            }
            case KVM_EXIT_MMIO: {
                uint64_t phys = kvm.run->mmio.phys_addr;
                size_t len = kvm.run->mmio.len;
                if (kvm.run->mmio.is_write) {
                    fprintf(stderr, "[KVM_EXIT_MMIO] WRITE phys=0x%llx len=%zu\n", (unsigned long long)phys, len);
                    handle_mmio_write(phys, kvm.run->mmio.data, len);
                } else {
                    fprintf(stderr, "[KVM_EXIT_MMIO] READ phys=0x%llx len=%zu\n", (unsigned long long)phys, len);
                    handle_mmio_read(phys, kvm.run->mmio.data, len);
                    fprintf(stderr, "  READ returned: ");
                    print_hex(kvm.run->mmio.data, len);
                    fputc('\n', stderr);
                }
                break;
            }
            case KVM_EXIT_SHUTDOWN:
                fprintf(stderr, "[KVM_EXIT_SHUTDOWN] guest requested shutdown\n");
                dump_regs_and_sregs(kvm.vcpu_fd);
                dump_efer(kvm.vcpu_fd);
                return;
            case KVM_EXIT_FAIL_ENTRY:
                fprintf(stderr, "[KVM_EXIT_FAIL_ENTRY] reason=0x%llx\n",
                        (unsigned long long)kvm.run->fail_entry.hardware_entry_failure_reason);
                dump_regs_and_sregs(kvm.vcpu_fd);
                dump_efer(kvm.vcpu_fd);
                return;
            case KVM_EXIT_INTERNAL_ERROR:
                fprintf(stderr, "[KVM_EXIT_INTERNAL_ERROR] suberror=0x%x\n", kvm.run->internal.suberror);
                dump_regs_and_sregs(kvm.vcpu_fd);
                dump_efer(kvm.vcpu_fd);
                return;
            case KVM_EXIT_EXCEPTION:
                fprintf(stderr, "[KVM_EXIT_EXCEPTION] exception=%u error_code=0x%x\n",
                        kvm.run->ex.exception, kvm.run->ex.error_code);
                dump_regs_and_sregs(kvm.vcpu_fd);
                dump_efer(kvm.vcpu_fd);
                break;
            case KVM_EXIT_DEBUG:
                fprintf(stderr, "[KVM_EXIT_DEBUG]\n");
                dump_regs_and_sregs(kvm.vcpu_fd);
                break;
            default:
                fprintf(stderr, "[KVM_EXIT] unhandled reason=%d (count=%d)\n", kvm.run->exit_reason, exit_count);
                dump_regs_and_sregs(kvm.vcpu_fd);
                dump_efer(kvm.vcpu_fd);
                break;
        }

        if (exit_count > 1000000) {
            fprintf(stderr, "vCPU ran %d exits, continuing...\n", exit_count);
            exit_count = 0;
        }
    }
}

/* vCPU thread wrapper */
static void *vcpu_thread_fn(void *arg) {
    (void)arg;
    run_vcpu_loop();
    return NULL;
}

/* --- SDL helpers --- */

static void sdl_init_and_create(void) {
    if (SDL_Init(SDL_INIT_VIDEO) != 0) fatal("SDL_Init");
    sdl_window = SDL_CreateWindow("emu framebuffer", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                 FB_WIDTH, FB_HEIGHT, SDL_WINDOW_SHOWN);
    if (!sdl_window) fatal("SDL_CreateWindow");
    sdl_renderer = SDL_CreateRenderer(sdl_window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!sdl_renderer) fatal("SDL_CreateRenderer");
    sdl_texture = SDL_CreateTexture(sdl_renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
                                    FB_WIDTH, FB_HEIGHT);
    if (!sdl_texture) fatal("SDL_CreateTexture");
}

static void sdl_update_texture_from_fb(void) {
    void *pixels;
    int pitch;
    if (SDL_LockTexture(sdl_texture, NULL, &pixels, &pitch) != 0) return;
    if ((size_t)pitch == FB_WIDTH * 4) {
        memcpy(pixels, framebuffer, FB_WIDTH * FB_HEIGHT * 4);
    } else {
        for (int y = 0; y < FB_HEIGHT; ++y) {
            memcpy((uint8_t*)pixels + y * pitch, framebuffer + y * FB_WIDTH * 4, FB_WIDTH * 4);
        }
    }
    SDL_UnlockTexture(sdl_texture);
    SDL_RenderClear(sdl_renderer);
    SDL_RenderCopy(sdl_renderer, sdl_texture, NULL, NULL);
    SDL_RenderPresent(sdl_renderer);
}

/* --- main --- */

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s OVMF.fd [disk.img]\n", argv[0]);
        return 1;
    }
    const char *ovmf = argv[1];
    const char *disk = (argc >= 3) ? argv[2] : NULL;

    /* initialize CMOS defaults (basic) */
    memset(cmos, 0, sizeof(cmos));
    cmos[0x0A] = 0x20; /* status register A typical value */
    cmos[0x0B] = 0x02; /* status register B typical value */

    kvm_create_vm();
    alloc_guest_memory(GUEST_MEM_SIZE);

    map_ovmf_pflash(ovmf);
    load_file_to_guest_copy(ovmf, OVMF_COPY_LOW_ADDR);
    copy_ovmf_tail_to_reset();

    setup_disk_optional(disk);
    create_irq_and_pit();
    pci_init_cfg();
    create_vcpu();
    setup_regs();

    /* Log initial CPU state and MSR EFER before running */
    dump_regs_and_sregs(kvm.vcpu_fd);
    dump_efer(kvm.vcpu_fd);

    memset(framebuffer, 0, sizeof(framebuffer));
    memset(vga_io, 0, sizeof(vga_io));
    sdl_init_and_create();

    pthread_t vcpu_thread;
    if (pthread_create(&vcpu_thread, NULL, vcpu_thread_fn, NULL) != 0) fatal("pthread_create vcpu");

    fprintf(stderr, "OVMF mapped at guest 0x%llx (size 0x%zx) and copied to 0x%llx. Disk %s\n",
            (unsigned long long)PFLASH_GUEST_ADDR, kvm.ovmf_size, (unsigned long long)OVMF_COPY_LOW_ADDR,
            disk ? "aktiv" : "nicht vorhanden");

    fd_set rfds;
    struct timeval tv;
    int running = 1;
    while (running) {
        FD_ZERO(&rfds);
        FD_SET(STDIN_FILENO, &rfds);
        tv.tv_sec = 0;
        tv.tv_usec = 100000;
        int sel = select(STDIN_FILENO + 1, &rfds, NULL, NULL, &tv);
        if (sel > 0 && FD_ISSET(STDIN_FILENO, &rfds)) {
            char buf[64];
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n > 0) {
                for (ssize_t i = 0; i < n; ++i) {
                    ps2_data = (uint8_t)buf[i];
                    ps2_status = 1;
                }
            }
        }

        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                running = 0;
                terminate = 1;
                pthread_kill(vcpu_thread, SIGUSR1);
            } else if (ev.type == SDL_KEYDOWN) {
                if (ev.key.keysym.sym == SDLK_q) {
                    running = 0;
                    terminate = 1;
                    pthread_kill(vcpu_thread, SIGUSR1);
                } else {
                    uint8_t v = (uint8_t)ev.key.keysym.sym;
                    ps2_data = v;
                    ps2_status = 1;
                }
            }
        }

        sdl_update_texture_from_fb();

        void *res;
        int j = pthread_tryjoin_np(vcpu_thread, &res);
        if (j == 0) break;
    }

    terminate = 1;
    pthread_kill(vcpu_thread, SIGUSR1);
    pthread_join(vcpu_thread, NULL);

    if (disk_img.enabled) close(disk_img.fd);
    if (kvm.ovmf_mmap) munmap(kvm.ovmf_mmap, kvm.ovmf_size);
    if (kvm.guest_mem) munmap(kvm.guest_mem, kvm.mem_size);
    if (kvm.run) munmap(kvm.run, kvm.vcpu_mmap_size);
    if (kvm.vcpu_fd >= 0) close(kvm.vcpu_fd);
    if (kvm.vm_fd >= 0) close(kvm.vm_fd);
    if (kvm.sys_fd >= 0) close(kvm.sys_fd);

    if (sdl_texture) SDL_DestroyTexture(sdl_texture);
    if (sdl_renderer) SDL_DestroyRenderer(sdl_renderer);
    if (sdl_window) SDL_DestroyWindow(sdl_window);
    SDL_Quit();

    return 0;
}
