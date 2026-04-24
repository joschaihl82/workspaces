/*
 * kvm_gpu_freebsd.c
 *
 * Single-file FreeBSD-oriented KVM test:
 * - Enables BSD typedef visibility
 * - Uses FreeBSD KVM headers (/usr/include/x86/kvm.h)
 * - Creates a VM + vCPU, sets up minimal x86_64 long-mode page tables
 * - Runs a tiny 64-bit guest that writes into a physical MMIO framebuffer
 * - Host handles KVM MMIO exits and displays framebuffer with SDL2
 *
 * Build:
 *   cc -Wall -o kvm_gpu_freebsd kvm_gpu_freebsd.c -lSDL2
 * Run (root):
 *   sudo ./kvm_gpu_freebsd
 *
 * Notes:
 * - If your system's kvm header is in a different path, change the include below.
 * - If KVM ioctls/structs differ on your FreeBSD version, inspect /usr/include/x86/kvm.h
 *   and adapt field names accordingly.
 */

#define __BSD_VISIBLE 1   /* expose u_char, u_int, u_long, etc. in FreeBSD headers */

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <SDL2/SDL.h>
#include <x86/kvm.h>   /* FreeBSD-provided KVM ABI header (adjust path if needed) */

/* Guest / GPU configuration */
#define GUEST_MEM_SIZE      (64ULL * 1024 * 1024)   /* 64 MiB */
#define GUEST_ENTRY         0x1000ULL
#define GPU_FB_WIDTH        320
#define GPU_FB_HEIGHT       240
#define GPU_FB_BPP          4
#define GPU_FB_SIZE         (GPU_FB_WIDTH * GPU_FB_HEIGHT * GPU_FB_BPP)
#define GPU_MMIO_BASE       0xF0000000ULL
#define GPU_MMIO_SIZE       (GPU_FB_SIZE)

static void die(const char *msg) {
    perror(msg);
    exit(EXIT_FAILURE);
}

static int xopen(const char *path, int flags, const char *what) {
    int fd = open(path, flags);
    if (fd < 0) die(what);
    return fd;
}

/* Simple GPU host-side state */
typedef struct {
    uint32_t *fb;
    SDL_Window *win;
    SDL_Renderer *ren;
    SDL_Texture *tex;
} gpu_t;

static void gpu_init(gpu_t *g) {
    if (SDL_Init(SDL_INIT_VIDEO) != 0) die("SDL_Init");
    g->win = SDL_CreateWindow("kvm-gpu", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                              GPU_FB_WIDTH, GPU_FB_HEIGHT, 0);
    if (!g->win) die("SDL_CreateWindow");
    g->ren = SDL_CreateRenderer(g->win, -1, SDL_RENDERER_ACCELERATED);
    if (!g->ren) die("SDL_CreateRenderer");
    g->tex = SDL_CreateTexture(g->ren, SDL_PIXELFORMAT_ARGB8888,
                               SDL_TEXTUREACCESS_STREAMING, GPU_FB_WIDTH, GPU_FB_HEIGHT);
    if (!g->tex) die("SDL_CreateTexture");
    g->fb = calloc(GPU_FB_WIDTH * GPU_FB_HEIGHT, sizeof(uint32_t));
    if (!g->fb) die("calloc framebuffer");
    memset(g->fb, 0, GPU_FB_SIZE);
}

static void gpu_present(gpu_t *g) {
    SDL_UpdateTexture(g->tex, NULL, g->fb, GPU_FB_WIDTH * sizeof(uint32_t));
    SDL_RenderClear(g->ren);
    SDL_RenderCopy(g->ren, g->tex, NULL, NULL);
    SDL_RenderPresent(g->ren);
}

static int handle_events(void) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT) return -1;
    }
    return 0;
}

/* Minimal identity-mapped page tables using 2 MiB pages for first 1 GiB.
 * PML4 at 0x2000, PDPT at 0x3000, PD at 0x4000 in guest physical memory.
 */
static void write_pagetables(uint8_t *mem) {
    const uint64_t pml4_pa = 0x2000;
    const uint64_t pdpt_pa = 0x3000;
    const uint64_t pd_pa   = 0x4000;

    uint64_t *pml4 = (uint64_t *)(mem + pml4_pa);
    uint64_t *pdpt = (uint64_t *)(mem + pdpt_pa);
    uint64_t *pd   = (uint64_t *)(mem + pd_pa);

    memset(pml4, 0, 4096);
    memset(pdpt, 0, 4096);
    memset(pd, 0, 4096);

    pml4[0] = pdpt_pa | 0x03;  /* present + rw */
    pdpt[0] = pd_pa   | 0x03;

    /* Fill PD with 2 MiB pages mapping 0..1 GiB (512 entries * 2 MiB) */
    for (int i = 0; i < 512; ++i) {
        uint64_t addr = (uint64_t)i * 0x200000ULL;
        pd[i] = addr | 0x83; /* present + rw + PS */
    }
}

/* Tiny 64-bit guest program:
 * - rdi = GPU_MMIO_BASE
 * - rcx = pixel count
 * - loop: compute color from index and write 32-bit pixel to [rdi + idx*4]
 * - hlt
 *
 * Machine code layout uses immediate slots patched at runtime.
 */
static const uint8_t guest_code_template[] = {
    /* mov rdi, imm64 */ 0x48,0xBF, 0,0,0,0,0,0,0,0,
    /* mov rcx, imm64 */ 0x48,0xB9, 0,0,0,0,0,0,0,0,
    /* xor rax, rax */  0x48,0x31,0xC0,
    /* loop: mov rdx, rax */ 0x48,0x89,0xC2,
    /* imul rdx, 0x010101 (we use immediate mov to rdx then mul) */
    0x48,0xC7,0xC2, 0x01,0x01,0x01,0x00,
    /* mov [rdi + rax*4], edx */ 0x44,0x89,0x14,0x87,
    /* inc rax */ 0x48,0xFF,0xC0,
    /* cmp rax, rcx */ 0x48,0x39,0xC8,
    /* jl loop (relative backward) */ 0x0F,0x8C, 0xE6,0xFF,0xFF,0xFF,
    /* hlt */ 0xF4
};

static void patch_guest_code(uint8_t *dst) {
    /* patch GPU_MMIO_BASE at offset 2, and pixel count at offset 12 */
    uint64_t *p_gpa = (uint64_t *)(dst + 2);
    uint64_t *p_count = (uint64_t *)(dst + 12);
    *p_gpa = GPU_MMIO_BASE;
    *p_count = (uint64_t)GPU_FB_WIDTH * GPU_FB_HEIGHT;
}

/* Helper: print a short diagnostic for KVM exit reasons (FreeBSD names match Linux constants) */
static const char *kvm_exit_reason_str(int r) {
    switch (r) {
    default: return "OTHER";
    }
}

int main(int argc, char **argv) {
    /* Open /dev/kvm */
    int kvm_fd = xopen("/dev/kvm", O_RDWR, "open /dev/kvm");

    int api_ver = ioctl(kvm_fd, KVM_GET_API_VERSION, 0);
    if (api_ver < 0) die("KVM_GET_API_VERSION");
    fprintf(stderr, "KVM API version: %d\n", api_ver);

    /* Create VM */
    int vm_fd = ioctl(kvm_fd, KVM_CREATE_VM, (unsigned long)0);
    if (vm_fd < 0) die("KVM_CREATE_VM");

    /* Allocate guest memory */
    uint8_t *guest_mem = mmap(NULL, GUEST_MEM_SIZE, PROT_READ | PROT_WRITE,
                              MAP_ANON | MAP_SHARED, -1, 0);
    if (guest_mem == MAP_FAILED) die("mmap guest_mem");
    memset(guest_mem, 0, GUEST_MEM_SIZE);

    /* Register guest memory with KVM */
    struct kvm_userspace_memory_region memreg;
    memset(&memreg, 0, sizeof(memreg));
    memreg.slot = 0;
    memreg.flags = 0;
    memreg.guest_phys_addr = 0;
    memreg.memory_size = GUEST_MEM_SIZE;
    memreg.userspace_addr = (uint64_t)guest_mem;

    if (ioctl(vm_fd, KVM_SET_USER_MEMORY_REGION, &memreg) < 0) die("KVM_SET_USER_MEMORY_REGION");

    /* Create vCPU */
    int vcpu_fd = ioctl(vm_fd, KVM_CREATE_VCPU, (unsigned long)0);
    if (vcpu_fd < 0) die("KVM_CREATE_VCPU");

    /* Map kvm_run shared structure */
    int vcpu_mmap_size = ioctl(kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
    if (vcpu_mmap_size < 0) die("KVM_GET_VCPU_MMAP_SIZE");
    struct kvm_run *run = mmap(NULL, vcpu_mmap_size, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu_fd, 0);
    if (run == MAP_FAILED) die("mmap kvm_run");

    /* Prepare page tables and guest code */
    write_pagetables(guest_mem);

    uint8_t *entry = guest_mem + GUEST_ENTRY;
    memcpy(entry, guest_code_template, sizeof(guest_code_template));
    patch_guest_code(entry);

    /* Setup vCPU special registers for long mode */
    struct kvm_sregs sregs;
    if (ioctl(vcpu_fd, KVM_GET_SREGS, &sregs) < 0) die("KVM_GET_SREGS");

    sregs.cr3 = 0x2000;                 /* PML4 at 0x2000 */
    sregs.cr4 |= (1UL << 5);           /* CR4.PAE */
    sregs.cr0 |= (1UL << 31) | 1;      /* CR0.PG | CR0.PE */

#ifdef KVM_SET_MSRS
    /* Try to set EFER via MSR if available */
    struct kvm_msr_entry efer_entry = { .index = 0xC0000080, .data = 0x00000500 }; /* LME + LMA */
    struct kvm_msrs msrs = { .nmsrs = 1, .entries = &efer_entry };
    if (ioctl(vcpu_fd, KVM_SET_MSRS, &msrs) < 0) {
        /* Not fatal; fall back to sregs.efer if present */
    }
#else
    sregs.efer = 0x500;
#endif

    if (ioctl(vcpu_fd, KVM_SET_SREGS, &sregs) < 0) die("KVM_SET_SREGS");

    /* General registers */
    struct kvm_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.rip = GUEST_ENTRY;
    regs.rflags = 2;
    regs.rsp = 0x8000;
    if (ioctl(vcpu_fd, KVM_SET_REGS, &regs) < 0) die("KVM_SET_REGS");

    /* Initialize GPU (SDL2) */
    gpu_t gpu;
    memset(&gpu, 0, sizeof(gpu));
    gpu_init(&gpu);

    fprintf(stderr, "Entering KVM_RUN loop\n");

    int running = 1;
    while (running) {
        if (handle_events() < 0) {
            fprintf(stderr, "Host requested exit (SDL quit)\n");
            break;
        }

        if (ioctl(vcpu_fd, KVM_RUN, 0) < 0) {
            if (errno == EINTR) continue;
            die("KVM_RUN");
        }

        int reason = run->exit_reason;
        switch (reason) {
            case KVM_EXIT_HLT:
                fprintf(stderr, "KVM_EXIT_HLT: guest halted\n");
                running = 0;
                break;

            case KVM_EXIT_IO:
                /* Basic debug: print I/O exit info */
                fprintf(stderr, "KVM_EXIT_IO: port=0x%x dir=%d size=%d count=%d\n",
                        run->io.port, run->io.direction, run->io.size, run->io.count);
                break;

            case KVM_EXIT_MMIO: {
                /* Handle MMIO reads/writes from guest */
                uint64_t gpa = run->mmio.phys_addr;
                uint8_t *data = run->mmio.data;
                uint32_t len = run->mmio.len;
                int is_write = run->mmio.is_write;

                if (gpa >= GPU_MMIO_BASE && (gpa - GPU_MMIO_BASE) + len <= GPU_MMIO_SIZE) {
                    uint64_t off = gpa - GPU_MMIO_BASE;
                    if (is_write) {
                        memcpy((uint8_t *)gpu.fb + off, data, len);
                    } else {
                        memcpy(data, (uint8_t *)gpu.fb + off, len);
                    }
                    gpu_present(&gpu);
                } else {
                    fprintf(stderr, "MMIO outside GPU region: gpa=0x%llx len=%u\n",
                            (unsigned long long)gpa, len);
                }
                break;
            }

            case KVM_EXIT_FAIL_ENTRY:
                fprintf(stderr, "KVM_EXIT_FAIL_ENTRY: hardware_entry_failure_reason=0x%llx\n",
                        (unsigned long long)run->fail_entry.hardware_entry_failure_reason);
                running = 0;
                break;

            case KVM_EXIT_INTERNAL_ERROR:
                fprintf(stderr, "KVM_EXIT_INTERNAL_ERROR: suberror=0x%x\n", run->internal.suberror);
                running = 0;
                break;

            default:
                fprintf(stderr, "Unhandled KVM exit reason %d (%s)\n", reason, kvm_exit_reason_str(reason));
                running = 0;
                break;
        }
    }

    fprintf(stderr, "Shutting down\n");
    SDL_Quit();

    /* Cleanup (best-effort) */
    if (guest_mem) munmap(guest_mem, GUEST_MEM_SIZE);
    if (run) munmap(run, vcpu_mmap_size);
    if (vcpu_fd >= 0) close(vcpu_fd);
    if (vm_fd >= 0) close(vm_fd);
    if (kvm_fd >= 0) close(kvm_fd);

    return 0;
}
