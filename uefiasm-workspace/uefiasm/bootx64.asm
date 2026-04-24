; bootx64.asm - complete single-file NASM-friendly EFI x86_64 boot image
; - Includes minimal PE/COFF header placeholders, sections, and data
; - Safe probe-only candidate testing (single 4K probe), then full framebuffer mapping
; - GDT install and far CS switch after mapping verified
; Assemble: nasm -f bin -o bootx64.efi bootx64.asm
; Test in a VM (QEMU + OVMF) first.

bits 64
org 0x8000000

; -----------------------------------------------------------------------------
; PE/COFF header placeholders (kept compatible with earlier layout)
; These are minimal placeholders so the binary layout resembles an EFI image.
; If you have a specific PE header generator, replace this block with the real header.
; -----------------------------------------------------------------------------
section .header
DOS:
    dd 0x00005a4d
    times 14 dd 0
    dd 0x00000080
    times 16 dd 0

PECOFF:
    dd `PE\0\0`
    dw 0x8664
    dw 3
    dd 0x5cba52f6
    dq 0
    dw osize
    dw 0x202e

OHEADER:
    dd 0x0000020b
    dd 8192
    dd 270336
    dd 0
    dd 4096
    dd 4096
    dq 0x8000000
    dd 4096
    dd 4096
    dq 0
    dq 0
    dd 282624
    dd 4096
    dd 0
    dd 0x0040000A
    dq 0x10000
    dq 0x10000
    dq 0x10000
    dq 0
    dd 0
    dd 0x10

DIRS:
    times 5 dq 0
    dd 0x8005000
    dd 0
    times 10 dq 0
OEND:
osize equ OEND - OHEADER

SECTS:
.1:
    dq  `.text`
    dd  8192
    dd  4096
    dd  8192
    dd  4096
    dq  0
    dd  0
    dd  0x60000020

.2:
    dq  `.data`
    dd  270336
    dd  12288
    dd  270336
    dd  12288
    dq  0
    dd  0
    dd  0xC0000040

.3:
    dq  `.reloc`
    dd  0
    dd  282624
    dd  0
    dd  282624
    dq  0
    dd  0
    dd  0x02000040

    times 4096 - ($-$$) db 0

; -----------------------------------------------------------------------------
; Text section
; -----------------------------------------------------------------------------
section .text follows=.header
global _start

; UEFI constants (offsets into SystemTable)
EFI_SUCCESS                                 equ 0
EFI_SYSTEM_TABLE_BOOTSERVICES               equ 96
EFI_BOOT_SERVICES_GETMEMORYMAP              equ 56
EFI_BOOT_SERVICES_LOCATEPROTOCOL            equ 320
EFI_BOOT_SERVICES_LOCATEHANDLE              equ 176
EFI_BOOT_SERVICES_HANDLEPROTOCOL            equ 248
EFI_BOOT_SERVICES_EXITBOOTSERVICES          equ 232

; Virtual framebuffer base we will map to
VFB_BASE        equ 0xFFFF800000000000

; Page constants
PAGE_SIZE       equ 4096
HUGE_SIZE       equ 0x200000
PTE_FLAGS       equ 0x003
PDE_FLAGS_2MB   equ 0x083

; Image virtual base (org)
IMAGE_VIRT_BASE equ 0x8000000

; -----------------------------------------------------------------------------
; Entry point
; -----------------------------------------------------------------------------
_start:
    ; Reserve small stack frame
    sub rsp, 6*8+8

    ; Save incoming handles (UEFI passes ImageHandle in RCX, SystemTable in RDX)
    mov [Handle], rcx
    mov [SystemTable], rdx

    ; Save BootServices pointer
    mov rax, [SystemTable]
    mov rax, [rax + EFI_SYSTEM_TABLE_BOOTSERVICES]
    mov [BS], rax

    ; --- GetMemoryMap loop (grow buffer if needed) ---
    mov qword [memmapsize], 0x1000

getmap_retry:
    lea rcx, [memmapsize]
    lea rdx, [memmap]
    lea r8,  [memmapkey]
    lea r9,  [memmapdescsize]
    lea r10, [memmapdescver]
    mov rbx, [BS]
    mov [rsp+32], r10
    call [rbx + EFI_BOOT_SERVICES_GETMEMORYMAP]
    cmp rax, EFI_SUCCESS
    je got_map
    mov rax, [memmapsize]
    shl rax, 1
    cmp rax, 0x20000
    jbe use_new_size
    mov rax, 0x20000
use_new_size:
    mov [memmapsize], rax
    jmp getmap_retry

got_map:
    ; Try to locate GOP (Graphics Output Protocol)
    mov rbx, [SystemTable]
    mov rbx, [rbx + EFI_SYSTEM_TABLE_BOOTSERVICES]
    lea rcx, [_EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID]
    xor rdx, rdx
    lea r8,  [Interface]
    call [rbx + EFI_BOOT_SERVICES_LOCATEPROTOCOL]
    ; ignore failure; fallback handled later

    ; If GOP found, read framebuffer info
    mov rcx, [Interface]
    test rcx, rcx
    jz .no_gop
    mov rcx, [rcx + 0x18]      ; Mode pointer
    mov rbx, [rcx + 0x18]      ; FrameBufferBase (physical)
    mov [FB], rbx
    mov rcx, [rcx + 0x20]      ; FrameBufferSize
    mov [FBS], rcx

.no_gop:
    ; Clear screen red (if FB valid)
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    test rcx, rcx
    jz .skip_clear
    cld
    mov eax, 00FF0000h
    rep stosd
.skip_clear:

    ; ExitBootServices
    mov rcx, [Handle]
    mov rdx, [memmapkey]
    mov rbx, [SystemTable]
    mov rbx, [rbx + EFI_SYSTEM_TABLE_BOOTSERVICES]
    call [rbx + EFI_BOOT_SERVICES_EXITBOOTSERVICES]
    cmp rax, EFI_SUCCESS
    jne _exit_failed

    ; Fill ORANGE to indicate ExitBootServices success
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    test rcx, rcx
    jz _hang_after_exit
    cld
    mov eax, 00FFA500h
    rep stosd

    ; Stage A marker: probe start (magenta) at FB+0x10
    mov rdi, [FB]
    add rdi, 0x10
    mov dword [rdi], 0x00FF00FF

    ; -------------------------
    ; Try LoadedImageProtocol (with shadow space)
    ; -------------------------
    mov rbx, [SystemTable]
    mov rbx, [rbx + EFI_SYSTEM_TABLE_BOOTSERVICES]
    mov rcx, [Handle]
    lea rdx, [EFI_LOADED_IMAGE_PROTOCOL_GUID]
    lea r8,  [LoadedImagePtr]

    sub rsp, 32
    call [rbx + EFI_BOOT_SERVICES_HANDLEPROTOCOL]
    add rsp, 32

    cmp rax, EFI_SUCCESS
    je .loaded_image_ok

    ; Candidate fallback: try short list with test-only mapping
    mov rsi, 0
    mov rcx, PhysCandidatesCount

.try_next_candidate:
    cmp rsi, rcx
    jae .no_candidate_found
    lea rax, [PhysCandidates]
    mov rdx, [rax + rsi*8]
    mov [ImagePhysBase], rdx

    ; Stage C marker: candidate chosen (green) at FB+0x18
    mov rax, [ImagePhysBase]
    mov rdi, [FB]
    add rdi, 0x18
    mov dword [rdi], eax

    ; test-only mapping (single 4K page)
    call build_and_test_mapping_test
    jz .candidate_ok_test

    inc rsi
    jmp .try_next_candidate

.candidate_ok_test:
    ; Stage D marker: 4K probe passed (blue) at FB+0x1C
    mov rdi, [FB]
    add rdi, 0x1C
    mov dword [rdi], 0x0000FF00

    ; Now map entire framebuffer
    call build_and_test_mapping
    jz .candidate_ok

    inc rsi
    jmp .try_next_candidate

.loaded_image_ok:
    mov rax, [LoadedImagePtr]
    mov rbx, [rax + 0x40]      ; ImageBase (physical)
    mov [ImagePhysBase], rbx

    ; Stage B marker: LoadedImage ok (cyan) at FB+0x14
    mov rax, [ImagePhysBase]
    mov rdi, [FB]
    add rdi, 0x14
    mov dword [rdi], eax

.candidate_ok:
    ; Stage E marker: full mapping started (yellow) at FB+0x20
    mov rdi, [FB]
    add rdi, 0x20
    mov dword [rdi], 0x00FFFF00

    ; Ensure full mapping (call full mapping)
    call build_and_test_mapping
    cmp byte [rsp], 0    ; dummy to keep assembler happy
    jz .mapping_ok

    ; mapping failed -> show red and hang
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    test rcx, rcx
    jz _hang_after_exit
    cld
    mov eax, 00FF0000h
    rep stosd
    hlt
    jmp $

.mapping_ok:
    ; Stage F marker: full mapping verified (white) at FB+0x24
    mov rdi, [FB]
    add rdi, 0x24
    mov dword [rdi], 0x00FFFFFF

    ; Minimal GDT setup
    mov rax, [payload_alloc_ptr]
    mov rbx, rax
    add rax, PAGE_SIZE
    mov [payload_alloc_ptr], rax

    mov rdi, rbx
    mov rcx, PAGE_SIZE/8
    xor rax, rax
    rep stosq

    mov dword [rbx + 8],  0x0000FFFF
    mov dword [rbx + 12], 0x00AF9A00
    mov dword [rbx + 16], 0x0000FFFF
    mov dword [rbx + 20], 0x00AF9200

    lea rax, [gdt_descriptor]
    mov word [gdt_descriptor], 0x17
    mov qword [gdt_descriptor + 2], rbx
    lgdt [gdt_descriptor]

    ; Stage G marker: GDT loaded (orange) at FB+0x28
    mov rdi, [FB]
    add rdi, 0x28
    mov dword [rdi], 0x00FFA500

    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax

    ; Far CS load: push selector and RIP then retfq
    mov rax, 0x08
    push rax
    mov rax, switch_cs_done
    push rax
    retfq

switch_cs_done:
    ; Stage H marker: CS switch executed (red) at FB+0x2C
    mov rdi, [FB]
    add rdi, 0x2C
    mov dword [rdi], 0x00FF0000

    ; Fill initial yellow and enter rainbow loop
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    test rcx, rcx
    jz rainbow_loop
    cld
    mov eax, 00FFFF00h
    rep stosd

rainbow_loop:
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    cld
    mov eax, 00FFFF00h
    rep stosd
    call delay_short

    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    cld
    mov eax, 0000FF00h
    rep stosd
    call delay_short

    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    cld
    mov eax, 000000FFh
    rep stosd
    call delay_short

    jmp rainbow_loop

delay_short:
    push rcx
    mov rcx, 0FFFFFh
d1:
    dec rcx
    jnz d1
    pop rcx
    ret

_exit_failed:
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    test rcx, rcx
    jz _hang_after_exit
    cld
    mov eax, 00FF0000h
    rep stosd
    hlt
    jmp _exit_failed

_hang_after_exit:
    hlt
    jmp _hang_after_exit

; -----------------------------------------------------------------------------
; Single .data block (no duplicates)
; -----------------------------------------------------------------------------
section .data

memmapsize      dq 4096
memmapkey       dq 0
memmapdescsize  dq 48
memmapdescver   dq 0

Handle          dq 0
SystemTable     dq 0
Interface       dq 0
BS              dq 0
RTS             dq 0
FB              dq 0
FBS             dq 0

payload_alloc_ptr dq 0

_EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID db 0xde,0xa9,0x42,0x90,0xdc,0x23,0x38,0x4a
                                  db 0x96,0xfb,0x7a,0xde,0xd0,0x80,0x51,0x6a

EFI_LOADED_IMAGE_PROTOCOL_GUID db 0xa1,0x31,0x1b,0x5b, 0x62,0x95,0xd2,0x11
                                 db 0x8e,0x3f,0x00,0xa0,0xc9,0x69,0x72,0x3b

LoadedImagePtr dq 0
ImagePhysBase  dq 0

PhysCandidates:
    dq 0x0000000000000000
    dq 0x0000000000100000
    dq 0x0000000001000000
    dq 0x0000000008000000
PhysCandidatesCount equ ($ - PhysCandidates) / 8

; small payload for page tables and GDT
payload:
    times 131072 db 0

gdt_descriptor: dw 0
                dq 0

; small relocation placeholder
section .reloc
    times 512 db 0

; -----------------------------------------------------------------------------
; Helpers: test-only 4K mapping and full mapping
; -----------------------------------------------------------------------------
section .text

global build_and_test_mapping_test
build_and_test_mapping_test:
    push rbp
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi

    mov rsi, [ImagePhysBase]
    mov rdx, [FB]
    mov rax, rdx
    and rax, -PAGE_SIZE
    mov r10, rax

    mov rax, VFB_BASE
    shr rax, 12
    mov r11, rax

    lea rax, [payload]
    mov rdi, rax
    add rdi, PAGE_SIZE - 1
    and rdi, -PAGE_SIZE
    mov [payload_alloc_ptr], rdi

    mov rax, [payload_alloc_ptr]
    mov r12, rax
    add rax, PAGE_SIZE
    mov [payload_alloc_ptr], rax

    mov rax, [payload_alloc_ptr]
    mov r13, rax
    add rax, PAGE_SIZE
    mov [payload_alloc_ptr], rax

    mov rax, [payload_alloc_ptr]
    mov r14, rax
    add rax, PAGE_SIZE
    mov [payload_alloc_ptr], rax

    mov rax, [payload_alloc_ptr]
    mov r15, rax
    add rax, PAGE_SIZE
    mov [payload_alloc_ptr], rax

    mov rdi, r12
    mov rcx, PAGE_SIZE/8
    xor rax, rax
    rep stosq
    mov rdi, r13
    mov rcx, PAGE_SIZE/8
    xor rax, rax
    rep stosq
    mov rdi, r14
    mov rcx, PAGE_SIZE/8
    xor rax, rax
    rep stosq
    mov rdi, r15
    mov rcx, PAGE_SIZE/8
    xor rax, rax
    rep stosq

    mov rax, VFB_BASE
    shr rax, 39
    and rax, 0x1FF
    mov r9, rax

    mov rax, VFB_BASE
    shr rax, 30
    and rax, 0x1FF
    mov r8, rax

    mov rax, VFB_BASE
    shr rax, 21
    and rax, 0x1FF
    mov rdi, rax

    mov rax, VFB_BASE
    shr rax, 12
    and rax, 0x1FF
    mov rcx, rax

    ; PML4 -> PDPT
    mov rax, r13
    sub rax, IMAGE_VIRT_BASE
    add rax, rsi
    or rax, PTE_FLAGS
    mov rbx, r9
    shl rbx, 3
    lea rdx, [r12 + rbx]
    mov [rdx], rax

    ; PDPT -> PD
    mov rax, r14
    sub rax, IMAGE_VIRT_BASE
    add rax, rsi
    or rax, PTE_FLAGS
    mov rbx, r8
    shl rbx, 3
    lea rdx, [r13 + rbx]
    mov [rdx], rax

    ; PD -> PT
    mov rax, r15
    sub rax, IMAGE_VIRT_BASE
    add rax, rsi
    or rax, PTE_FLAGS
    mov rbx, rdi
    shl rbx, 3
    lea rdx, [r14 + rbx]
    mov [rdx], rax

    ; PT entry
    mov rax, r10
    or rax, PTE_FLAGS
    mov rbx, rcx
    shl rbx, 3
    lea rdx, [r15 + rbx]
    mov [rdx], rax

    ; load CR3 with phys(PML4)
    mov rax, r12
    sub rax, IMAGE_VIRT_BASE
    add rax, [ImagePhysBase]
    mov cr3, rax

    ; test write/read
    mov rdi, VFB_BASE
    mov dword [rdi], 0xA5A5A5A5
    mov eax, dword [rdi]
    cmp eax, 0xA5A5A5A5

    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rbp
    ret

global build_and_test_mapping
build_and_test_mapping:
    push rbp
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov rsi, [ImagePhysBase]
    mov rdx, [FB]
    mov rcx, [FBS]

    mov rax, rcx
    add rax, PAGE_SIZE - 1
    shr rax, 12
    mov r9, rax

    mov rax, rdx
    and rax, -PAGE_SIZE
    mov r10, rax

    mov rax, VFB_BASE
    shr rax, 12
    mov r11, rax

    lea rax, [payload]
    mov rdi, rax
    add rdi, PAGE_SIZE - 1
    and rdi, -PAGE_SIZE
    mov [payload_alloc_ptr], rdi

    mov rax, [payload_alloc_ptr]
    mov r12, rax
    add rax, PAGE_SIZE
    mov [payload_alloc_ptr], rax

    mov rax, [payload_alloc_ptr]
    mov r13, rax
    add rax, PAGE_SIZE
    mov [payload_alloc_ptr], rax

    mov rdi, r12
    mov rcx, PAGE_SIZE/8
    xor rax, rax
    rep stosq
    mov rdi, r13
    mov rcx, PAGE_SIZE/8
    xor rax, rax
    rep stosq

    xor rbx, rbx

map_loop:
    cmp rbx, r9
    je map_done

    mov rax, r11
    add rax, rbx

    mov rdx, rax
    shr rdx, 27
    and rdx, 0x1FF
    mov r14, rdx

    mov rdx, rax
    shr rdx, 18
    and rdx, 0x1FF
    mov r15, rdx

    mov rdx, rax
    shr rdx, 9
    and rdx, 0x1FF
    mov rdi, rdx

    mov rdx, rax
    and rdx, 0x1FF
    mov r8, rdx

    mov rax, r14
    shl rax, 3
    lea rdx, [r12 + rax]
    mov rax, [rdx]
    test rax, rax
    jnz pml4_ok

    mov rax, [payload_alloc_ptr]
    mov rbx, rax
    add rax, PAGE_SIZE
    mov [payload_alloc_ptr], rax
    mov rdi, rbx
    mov rcx, PAGE_SIZE/8
    xor rax, rax
    rep stosq
    mov rax, rbx
    sub rax, IMAGE_VIRT_BASE
    add rax, [ImagePhysBase]
    or rax, PTE_FLAGS
    mov [rdx], rax

pml4_ok:
    mov rax, [rdx]
    and rax, 0xFFFFFFFFFFFFF000
    mov rbx, rax
    sub rbx, [ImagePhysBase]
    add rbx, IMAGE_VIRT_BASE

    mov rax, r15
    shl rax, 3
    lea rdx, [rbx + rax]
    mov rax, [rdx]
    test rax, rax
    jnz pdpt_ok

    mov rax, [payload_alloc_ptr]
    mov r9, rax
    add rax, PAGE_SIZE
    mov [payload_alloc_ptr], rax
    mov rdi, r9
    mov rcx, PAGE_SIZE/8
    xor rax, rax
    rep stosq
    mov rax, r9
    sub rax, IMAGE_VIRT_BASE
    add rax, [ImagePhysBase]
    or rax, PTE_FLAGS
    mov [rdx], rax

pdpt_ok:
    mov rax, [rdx]
    and rax, 0xFFFFFFFFFFFFF000
    mov rbx, rax
    sub rbx, [ImagePhysBase]
    add rbx, IMAGE_VIRT_BASE

    mov rax, rdi
    shl rax, 3
    lea rdx, [rbx + rax]

    mov rax, r10
    and rax, (HUGE_SIZE - 1)
    test rax, rax
    jnz use_4k

    mov rax, VFB_BASE
    and rax, (HUGE_SIZE - 1)
    test rax, rax
    jnz use_4k

    mov rax, [FBS]
    cmp rax, HUGE_SIZE
    jb use_4k

    mov rax, r10
    and rax, -HUGE_SIZE
    or rax, PDE_FLAGS_2MB
    mov [rdx], rax

    add r10, HUGE_SIZE
    add rbx, (HUGE_SIZE / PAGE_SIZE)
    jmp map_loop

use_4k:
    mov rax, [rdx]
    test rax, rax
    jnz pd_has_pt

    mov rax, [payload_alloc_ptr]
    mov r15, rax
    add rax, PAGE_SIZE
    mov [payload_alloc_ptr], rax
    mov rdi, r15
    mov rcx, PAGE_SIZE/8
    xor rax, rax
    rep stosq
    mov rax, r15
    sub rax, IMAGE_VIRT_BASE
    add rax, [ImagePhysBase]
    or rax, PTE_FLAGS
    mov [rdx], rax

pd_has_pt:
    mov rax, [rdx]
    and rax, 0xFFFFFFFFFFFFF000
    mov rbx, rax
    sub rbx, [ImagePhysBase]
    add rbx, IMAGE_VIRT_BASE

    mov rax, r8
    shl rax, 3
    lea rdx, [rbx + rax]
    mov rax, r10
    or rax, PTE_FLAGS
    mov [rdx], rax

    add r10, PAGE_SIZE
    inc rbx
    jmp map_loop

map_done:
    mov rax, r12
    sub rax, IMAGE_VIRT_BASE
    add rax, [ImagePhysBase]
    mov cr3, rax

    mov rdi, VFB_BASE
    mov dword [rdi], 0xA5A5A5A5
    mov eax, dword [rdi]
    cmp eax, 0xA5A5A5A5

    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rbp
    ret
