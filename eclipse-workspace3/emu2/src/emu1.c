/* emu1.c
   KVM-based minimal emulator (patched vm_init for robust reset)
   - loads OVMF.fd at high guest-physical address so reset vector 0xFFFFFFF0 is inside the image
   - sets CPUID from host to vcpu
   - sets full segment registers and a safe stack
   - bochs/dispi MMIO, minimal i8042, SDL2 framebuffer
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

static int verbose = 0;

static void log_time_prefix(void) {
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    char buf[32];
    strftime(buf, sizeof(buf), "%H:%M:%S", &tm);
    printf("[%s] ", buf);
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
    } else {
        vm.i8042_outbuf = sc;
        vm.i8042_status |= 1;
        vm.i8042_break_pending = 0;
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
    return v;
}

/* dispi handlers */
static void handle_mmio_write(uint64_t phys, uint8_t *data, int len) {
    uint64_t off = phys - DISPI_MMIO_GPA;
    if (off == 0x0 && len == 4) {
        vm.dispi_index = *(uint32_t*)data;
        if (verbose) { log_time_prefix(); printf("MMIO: set index = 0x%x\n", vm.dispi_index); }
        return;
    }
    if (off == 0x4 && len == 4) {
        uint32_t val = *(uint32_t*)data;
        if (verbose) { log_time_prefix(); printf("MMIO: write data=0x%x to index=0x%x\n", val, vm.dispi_index); }
        switch (vm.dispi_index) {
            case DISPI_INDEX_XRES: vm.fb_width = val; break;
            case DISPI_INDEX_YRES: vm.fb_height = val; break;
            case DISPI_INDEX_BPP: vm.fb_bpp = val; break;
            case DISPI_INDEX_ENABLE: vm.fb_enabled = (val != 0); break;
            case DISPI_INDEX_FB_START: vm.fb_gpa = (vm.fb_gpa & 0xFFFFFFFF00000000ULL) | (uint64_t)val; break;
            case DISPI_INDEX_FB_START_HIGH: vm.fb_gpa = ((uint64_t)val << 32) | (vm.fb_gpa & 0xFFFFFFFFULL); break;
            default: break;
        }
        return;
    }
    if (verbose) { log_time_prefix(); printf("MMIO: write at off 0x%llx len %d ignored\n", (unsigned long long)off, len); }
}

static void handle_mmio_read(uint64_t phys, uint8_t *data, int len) {
    uint64_t off = phys - DISPI_MMIO_GPA;
    if (off == 0x0 && len == 4) { *(uint32_t*)data = vm.dispi_index; return; }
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
        if (verbose) { log_time_prefix(); printf("MMIO: read index=0x%x -> 0x%x\n", vm.dispi_index, val); }
        return;
    }
    memset(data, 0, len);
}

/* Helper: copy host supported CPUID to vcpu (improves firmware compatibility) */
static void copy_host_cpuid_to_vcpu(int kvm_fd, int vcpu_fd) {
    int ret;
    /* get supported cpuid size */
    int nent = ioctl(kvm_fd, KVM_GET_SUPPORTED_CPUID, 0);
    /* KVM_GET_SUPPORTED_CPUID returns size in bytes on some kernels; fallback approach: use KVM_GET_SUPPORTED_CPUID via struct kvm_cpuid2 */
    /* Safer approach: allocate a kvm_cpuid2 with many entries */
    int entries = 100;
    size_t cpuid2_size = sizeof(struct kvm_cpuid2) + entries * sizeof(struct kvm_cpuid_entry2);
    struct kvm_cpuid2 *cpuid2 = malloc(cpuid2_size);
    if (!cpuid2) return;
    memset(cpuid2, 0, cpuid2_size);
    cpuid2->nent = entries;
    if (ioctl(kvm_fd, KVM_GET_SUPPORTED_CPUID, cpuid2) == 0) {
        /* set cpuid for vcpu */
        if (ioctl(vcpu_fd, KVM_SET_CPUID2, cpuid2) < 0) {
            if (verbose) { log_time_prefix(); printf("KVM_SET_CPUID2 failed: %s\n", strerror(errno)); }
        } else {
            if (verbose) { log_time_prefix(); printf("Copied host supported CPUID to VCPU\n"); }
        }
    } else {
        if (verbose) { log_time_prefix(); printf("KVM_GET_SUPPORTED_CPUID failed: %s\n", strerror(errno)); }
    }
    free(cpuid2);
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
    SDL_Window *win = SDL_CreateWindow("OVMF (SDL2)", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       vm.fb_width, vm.fb_height, 0);
    if (!win) die("SDL_CreateWindow");
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED);
    if (!ren) die("SDL_CreateRenderer");
    SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
                                         vm.fb_width, vm.fb_height);
    if (!tex) die("SDL_CreateTexture");

    int running = 1;
    while (running) {
        if (ioctl(vm.vcpu_fd, KVM_RUN, 0) < 0) {
            if (errno == EINTR) continue;
            die("KVM_RUN");
        }

        int reason = vm.run->exit_reason;
        if (verbose) { log_time_prefix(); printf("KVM_RUN returned exit_reason=%d\n", reason); }

        switch (reason) {
            case KVM_EXIT_HLT:
                log_time_prefix(); printf("KVM_EXIT_HLT: guest executed HLT\n");
                dump_regs_and_memory();
                running = 0;
                break;
            case KVM_EXIT_SHUTDOWN:
                log_time_prefix(); printf("KVM_EXIT_SHUTDOWN: guest requested shutdown\n");
                dump_regs_and_memory();
                running = 0;
                break;
            case KVM_EXIT_IO: {
                uint16_t port = vm.run->io.port;
                uint8_t direction = vm.run->io.direction;
                uint32_t size = vm.run->io.size;
                uint32_t count = vm.run->io.count;
                uint8_t *io_data = (uint8_t*)vm.run + vm.run->io.data_offset;

                for (uint32_t i = 0; i < count; ++i) {
                    uint8_t *elem_ptr = io_data + i * size;

                    if (direction == 1) { // OUT
                        switch (port) {
                            case 0x402: // OVMF Debug Port
                                putchar(*elem_ptr);
                                fflush(stdout);
                                break;
                            case I8042_DATA_PORT:
                            case I8042_STATUS_PORT:
                                // Optional: i8042 Befehle loggen
                                break;
                            case 0x70: // CMOS Index
                            case 0x71: // CMOS Data
                            case 0xCF8: // PCI Config Address
                            case 0x92: // System Control Port A (A20, Reset)
                                if (verbose) printf("[IO OUT] Port 0x%x: 0x%x\n", port, *elem_ptr);
                                break;
                            default:
                                if (verbose) printf("[IO OUT] Unhandled 0x%x\n", port);
                                break;
                        }
                    } else { // IN
                        switch (port) {
                            case I8042_DATA_PORT:
                                *elem_ptr = i8042_read_data();
                                break;
                            case I8042_STATUS_PORT:
                                *elem_ptr = vm.i8042_status;
                                break;
                            case 0xCF8:
                            case 0xCFC: // PCI Config Data
                                // Wir geben 0xFF zurück, um zu signalisieren: Kein PCI-Gerät vorhanden
                                memset(elem_ptr, 0xFF, size);
                                break;
                            case 0x71: // CMOS Data read
                                *elem_ptr = 0x00;
                                break;
                            default:
                                memset(elem_ptr, 0x00, size);
                                if (verbose) printf("[IO IN] Unhandled 0x%x\n", port);
                                break;
                        }
                    }
                }
                break;
            }

            case KVM_EXIT_MMIO: {
                uint64_t phys = vm.run->mmio.phys_addr;
                int is_write = vm.run->mmio.is_write;
                uint8_t *data = vm.run->mmio.data;
                int len = vm.run->mmio.len;
                log_time_prefix();
                printf("KVM_EXIT_MMIO: phys=0x%llx is_write=%d len=%d\n", (unsigned long long)phys, is_write, len);
                if (is_write) {
                    printf("  MMIO write data: ");
                    for (int i = 0; i < len; ++i) printf("%02x ", data[i]);
                    printf("\n");
                } else {
                    printf("  MMIO read request\n");
                }
                if (phys >= DISPI_MMIO_GPA && phys < DISPI_MMIO_GPA + DISPI_MMIO_SIZE) {
                    if (is_write) handle_mmio_write(phys, data, len);
                    else handle_mmio_read(phys, data, len);
                } else {
                    log_time_prefix(); printf("  MMIO to unknown region 0x%llx\n", (unsigned long long)phys);
                }
                break;
            }
            case KVM_EXIT_INTERNAL_ERROR:
                log_time_prefix(); printf("KVM_EXIT_INTERNAL_ERROR: suberror=%d\n", vm.run->internal.suberror);
                dump_regs_and_memory();
                running = 0;
                break;
            default:
                log_time_prefix(); printf("Unhandled KVM exit: %d\n", reason);
                dump_regs_and_memory();
                running = 0;
                break;
        }

        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) { running = 0; break; }
            if (e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) {
                uint8_t sc = sdl_to_ps2_make(e.key.keysym.sym);
                if (sc) i8042_inject_scancode(sc, e.type == SDL_KEYUP);
            }
        }

        if (vm.fb_enabled) {
            size_t fb_bytes = (size_t)vm.fb_width * vm.fb_height * (vm.fb_bpp / 8);
            if (vm.fb_gpa + fb_bytes <= GUEST_MEM_SIZE) {
                uint8_t *fb_ptr = (uint8_t*)vm.guest_mem + vm.fb_gpa;
                void *pixels = malloc(vm.fb_width * vm.fb_height * 4);
                if (!pixels) die("malloc pixels");
                for (uint32_t y = 0; y < vm.fb_height; ++y) {
                    for (uint32_t x = 0; x < vm.fb_width; ++x) {
                        size_t off = (y * vm.fb_width + x) * 4;
                        uint8_t b = fb_ptr[off + 0];
                        uint8_t g = fb_ptr[off + 1];
                        uint8_t r = fb_ptr[off + 2];
                        uint8_t a = 0xFF;
                        uint8_t *dst = (uint8_t*)pixels + off;
                        dst[0] = b; dst[1] = g; dst[2] = r; dst[3] = a;
                    }
                }
                SDL_UpdateTexture(tex, NULL, pixels, vm.fb_width * 4);
                free(pixels);
                SDL_RenderClear(ren);
                SDL_RenderCopy(ren, tex, NULL, NULL);
                SDL_RenderPresent(ren);
            } else {
                if (verbose) { log_time_prefix(); printf("FB: fb_gpa 0x%llx out of guest RAM\n", (unsigned long long)vm.fb_gpa); }
            }
        }
    }

    SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();

    if (vm.fw_userspace) munmap(vm.fw_userspace, vm.fw_map_size);
    munmap(vm.run, vm.vcpu_mmap_size);
    close(vm.vcpu_fd);
    munmap(vm.guest_mem, GUEST_MEM_SIZE);
    close(vm.vm_fd);
    close(vm.kvm_fd);
    return 0;
}
