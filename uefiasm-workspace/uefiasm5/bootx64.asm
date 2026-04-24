; bootx64.asm - single-file NASM x86_64 EFI boot image
; - Modular helpers, safe probe-only candidate testing (4K probe), then full framebuffer mapping
; - Visual markers at FB+0x10..0x2C to identify stage
; Assemble: nasm -f bin -o bootx64.efi bootx64.asm
; Test in a VM (QEMU + OVMF) first.

bits 64
org 0x8000000

; -----------------------------------------------------------------------------
; Minimal header placeholder (kept simple to avoid assembler issues)
; Replace with your real PE/COFF header if required by your build process.
; -----------------------------------------------------------------------------
section .header
    times 4096 db 0

; -----------------------------------------------------------------------------
; Text section
; -----------------------------------------------------------------------------
section .text follows=.header
global _start

; UEFI constants
EFI_SUCCESS                                 equ 0
EFI_SYSTEM_TABLE_BOOTSERVICES               equ 96
EFI_BOOT_SERVICES_GETMEMORYMAP              equ 56
EFI_BOOT_SERVICES_LOCATEPROTOCOL            equ 320
EFI_BOOT_SERVICES_LOCATEHANDLE              equ 176
EFI_BOOT_SERVICES_HANDLEPROTOCOL            equ 248
EFI_BOOT_SERVICES_EXITBOOTSERVICES          equ 232

; Virtual framebuffer base to map to
VFB_BASE        equ 0xFFFF800000000000

; Page constants
PAGE_SIZE       equ 4096
HUGE_SIZE       equ 0x200000
PTE_FLAGS       equ 0x003
PDE_FLAGS_2MB   equ 0x083

; Image virtual base (org)
IMAGE_VIRT_BASE equ 0x8000000

; -----------------------------------------------------------------------------
; Entry
; -----------------------------------------------------------------------------
_start:
    sub rsp, 6*8+8

    ; Save incoming handles (RCX = ImageHandle, RDX = SystemTable)
    mov [Handle], rcx
    mov [SystemTable], rdx

    ; Save BootServices pointer
    mov rax, [SystemTable]
    mov rax, [rax + EFI_SYSTEM_TABLE_BOOTSERVICES]
    mov [BS], rax

    ; Get memory map
    call get_memory_map

    ; Locate GOP and read FB info
    call locate_gop

    ; Clear screen red (if FB valid)
    call fb_fill_red

    ; ExitBootServices
    call exit_boot_services

    ; Show orange (exit ok)
    call fb_fill_orange

    ; Stage marker A (probe start)
    call marker_stage_a

    ; Probe image base (LoadedImage or candidates)
    call probe_image_base

    ; Map full framebuffer (will set mapping_ok_flag)
    call map_full_framebuffer

    ; If mapping failed, hang with red
    cmp byte [mapping_ok_flag], 1
    je .mapping_ok

    call fb_fill_red
    hlt
    jmp $

.mapping_ok:
    call marker_stage_f
    call setup_gdt
    call marker_stage_g
    call switch_cs_far
    call marker_stage_h

    ; Enter framebuffer loop
    jmp fb_rainbow

; -----------------------------------------------------------------------------
; function: get_memory_map
; -----------------------------------------------------------------------------
get_memory_map:
    mov qword [memmapsize], 0x1000
.get_retry:
    lea rcx, [memmapsize]
    lea rdx, [memmap]
    lea r8,  [memmapkey]
    lea r9,  [memmapdescsize]
    lea r10, [memmapdescver]
    mov rbx, [BS]
    mov [rsp+32], r10
    call [rbx + EFI_BOOT_SERVICES_GETMEMORYMAP]
    cmp rax, EFI_SUCCESS
    je .done
    mov rax, [memmapsize]
    shl rax, 1
    cmp rax, 0x20000
    jbe .use_new
    mov rax, 0x20000
.use_new:
    mov [memmapsize], rax
    jmp .get_retry
.done:
    ret

; -----------------------------------------------------------------------------
; function: locate_gop
; -----------------------------------------------------------------------------
locate_gop:
    mov rbx, [SystemTable]
    mov rbx, [rbx + EFI_SYSTEM_TABLE_BOOTSERVICES]
    lea rcx, [_EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID]
    xor rdx, rdx
    lea r8,  [Interface]
    call [rbx + EFI_BOOT_SERVICES_LOCATEPROTOCOL]
    mov rcx, [Interface]
    test rcx, rcx
    jz .no_gop
    mov rcx, [rcx + 0x18]    ; Mode pointer
    mov rbx, [rcx + 0x18]    ; FrameBufferBase (physical)
    mov [FB], rbx
    mov rcx, [rcx + 0x20]    ; FrameBufferSize
    mov [FBS], rcx
.no_gop:
    ret

; -----------------------------------------------------------------------------
; function: fb_fill_red
; -----------------------------------------------------------------------------
fb_fill_red:
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    test rcx, rcx
    jz .fr_done
    cld
    mov eax, 00FF0000h
    rep stosd
.fr_done:
    ret

; -----------------------------------------------------------------------------
; function: fb_fill_orange
; -----------------------------------------------------------------------------
fb_fill_orange:
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    test rcx, rcx
    jz .fo_done
    cld
    mov eax, 00FFA500h
    rep stosd
.fo_done:
    ret

; -----------------------------------------------------------------------------
; function: exit_boot_services
; -----------------------------------------------------------------------------
exit_boot_services:
    mov rcx, [Handle]
    mov rdx, [memmapkey]
    mov rbx, [SystemTable]
    mov rbx, [rbx + EFI_SYSTEM_TABLE_BOOTSERVICES]
    call [rbx + EFI_BOOT_SERVICES_EXITBOOTSERVICES]
    ret

; -----------------------------------------------------------------------------
; function: probe_image_base
; -----------------------------------------------------------------------------
probe_image_base:
    ; Try LoadedImageProtocol
    mov rbx, [SystemTable]
    mov rbx, [rbx + EFI_SYSTEM_TABLE_BOOTSERVICES]
    mov rcx, [Handle]
    lea rdx, [EFI_LOADED_IMAGE_PROTOCOL_GUID]
    lea r8,  [LoadedImagePtr]
    sub rsp, 32
    call [rbx + EFI_BOOT_SERVICES_HANDLEPROTOCOL]
    add rsp, 32
    cmp rax, EFI_SUCCESS
    je .loaded_ok

    ; Candidate loop
    mov rsi, 0
    mov rcx, PhysCandidatesCount
.try_loop:
    cmp rsi, rcx
    jae .no_candidate
    lea rax, [PhysCandidates]
    mov rdx, [rax + rsi*8]
    mov [ImagePhysBase], rdx
    call marker_stage_c
    call map_one_page_test
    ; ZF set on success
    jz .candidate_ok_test
    inc rsi
    jmp .try_loop

.candidate_ok_test:
    call marker_stage_d
    call map_full_framebuffer
    ret

.loaded_ok:
    mov rax, [LoadedImagePtr]
    mov rbx, [rax + 0x40]
    mov [ImagePhysBase], rbx
    call marker_stage_b
    ret

.no_candidate:
    mov rax, IMAGE_VIRT_BASE
    mov [ImagePhysBase], rax
    ret

; -----------------------------------------------------------------------------
; wrapper: map_one_page_test
; orchestrates small subfunctions (alloc_map_pages, zero_allocated_pages, compute_vaddr_indices,
; link_page_tables, set_pt_entry, load_cr3_and_test)
; returns with ZF set on success
; -----------------------------------------------------------------------------
map_one_page_test:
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
    mov rax, rdx
    and rax, -PAGE_SIZE
    mov r10, rax            ; phys page

    call alloc_map_pages
    call zero_allocated_pages
    call compute_vaddr_indices
    call link_page_tables
    call set_pt_entry
    call load_cr3_and_test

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

; -----------------------------------------------------------------------------
; alloc_map_pages
; returns r12..r15 = virt PML4, PDPT, PD, PT
; -----------------------------------------------------------------------------
alloc_map_pages:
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
    ret

; -----------------------------------------------------------------------------
; zero_allocated_pages
; -----------------------------------------------------------------------------
zero_allocated_pages:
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
    ret

; -----------------------------------------------------------------------------
; compute_vaddr_indices
; returns r9=pml4_index, r8=pdpt_index, rdi=pd_index, rcx=pt_index
; -----------------------------------------------------------------------------
compute_vaddr_indices:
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
    ret

; -----------------------------------------------------------------------------
; link_page_tables
; writes parent entries (physical addresses) for PML4->PDPT, PDPT->PD, PD->PT
; -----------------------------------------------------------------------------
link_page_tables:
    ; PML4[pml4_index] = phys(r13) | flags
    mov rax, r13
    sub rax, IMAGE_VIRT_BASE
    add rax, [ImagePhysBase]
    or rax, PTE_FLAGS
    mov rbx, r9
    shl rbx, 3
    lea rdx, [r12 + rbx]
    mov [rdx], rax

    ; PDPT[pdpt_index] = phys(r14) | flags
    mov rax, r14
    sub rax, IMAGE_VIRT_BASE
    add rax, [ImagePhysBase]
    or rax, PTE_FLAGS
    mov rbx, r8
    shl rbx, 3
    lea rdx, [r13 + rbx]
    mov [rdx], rax

    ; PD[pd_index] = phys(r15) | flags
    mov rax, r15
    sub rax, IMAGE_VIRT_BASE
    add rax, [ImagePhysBase]
    or rax, PTE_FLAGS
    mov rbx, rdi
    shl rbx, 3
    lea rdx, [r14 + rbx]
    mov [rdx], rax
    ret

; -----------------------------------------------------------------------------
; set_pt_entry
; PT[pt_index] = phys_page | flags
; uses r10 = phys_page, rcx = pt_index, r15 = virt PT base
; -----------------------------------------------------------------------------
set_pt_entry:
    mov rax, r10
    or rax, PTE_FLAGS
    mov rbx, rcx
    shl rbx, 3
    lea rdx, [r15 + rbx]
    mov [rdx], rax
    ret

; -----------------------------------------------------------------------------
; load_cr3_and_test
; loads CR3 with phys(PML4) and tests mapping at VFB_BASE
; sets ZF on success
; -----------------------------------------------------------------------------
load_cr3_and_test:
    mov rax, r12
    sub rax, IMAGE_VIRT_BASE
    add rax, [ImagePhysBase]
    mov cr3, rax

    mov rdi, VFB_BASE
    mov dword [rdi], 0xA5A5A5A5
    mov eax, dword [rdi]
    cmp eax, 0xA5A5A5A5
    ret

; -----------------------------------------------------------------------------
; map_full_framebuffer
; calls build_and_test_mapping and sets mapping_ok_flag
; -----------------------------------------------------------------------------
map_full_framebuffer:
    call build_and_test_mapping
    jz .ok
    mov byte [mapping_ok_flag], 0
    ret
.ok:
    mov byte [mapping_ok_flag], 1
    ret

; -----------------------------------------------------------------------------
; build_and_test_mapping
; full mapping of framebuffer (uses on-demand page tables)
; -----------------------------------------------------------------------------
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

    ; total pages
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

    ; align payload_alloc_ptr
    lea rax, [payload]
    mov rdi, rax
    add rdi, PAGE_SIZE - 1
    and rdi, -PAGE_SIZE
    mov [payload_alloc_ptr], rdi

    ; allocate PML4 and PDPT
    mov rax, [payload_alloc_ptr]
    mov r12, rax
    add rax, PAGE_SIZE
    mov [payload_alloc_ptr], rax
    mov rax, [payload_alloc_ptr]
    mov r13, rax
    add rax, PAGE_SIZE
    mov [payload_alloc_ptr], rax

    ; zero PML4/PDPT
    mov rdi, r12
    mov rcx, PAGE_SIZE/8
    xor rax, rax
    rep stosq
    mov rdi, r13
    mov rcx, PAGE_SIZE/8
    xor rax, rax
    rep stosq

    xor rbx, rbx                ; pages mapped

.map_pages_loop:
    cmp rbx, r9
    je .map_done

    mov rax, r11
    add rax, rbx

    ; indices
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

    ; PML4 entry
    mov rax, r14
    shl rax, 3
    lea rdx, [r12 + rax]
    mov rax, [rdx]
    test rax, rax
    jnz .pml4_ok

    ; allocate PDPT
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

.pml4_ok:
    mov rax, [rdx]
    and rax, 0xFFFFFFFFFFFFF000
    mov rbx, rax
    sub rbx, [ImagePhysBase]
    add rbx, IMAGE_VIRT_BASE

    ; PDPT entry
    mov rax, r15
    shl rax, 3
    lea rdx, [rbx + rax]
    mov rax, [rdx]
    test rax, rax
    jnz .pdpt_ok

    ; allocate PD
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

.pdpt_ok:
    mov rax, [rdx]
    and rax, 0xFFFFFFFFFFFFF000
    mov rbx, rax
    sub rbx, [ImagePhysBase]
    add rbx, IMAGE_VIRT_BASE

    mov rax, rdi
    shl rax, 3
    lea rdx, [rbx + rax]

    ; try 2MiB PDE if possible
    mov rax, r10
    and rax, (HUGE_SIZE - 1)
    test rax, rax
    jnz .use_4k_map

    mov rax, VFB_BASE
    and rax, (HUGE_SIZE - 1)
    test rax, rax
    jnz .use_4k_map

    mov rax, [FBS]
    cmp rax, HUGE_SIZE
    jb .use_4k_map

    mov rax, r10
    and rax, -HUGE_SIZE
    or rax, PDE_FLAGS_2MB
    mov [rdx], rax

    add r10, HUGE_SIZE
    add rbx, (HUGE_SIZE / PAGE_SIZE)
    jmp .map_continue

.use_4k_map:
    mov rax, [rdx]
    test rax, rax
    jnz .pd_has_pt2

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

.pd_has_pt2:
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

.map_continue:
    inc rbx
    jmp .map_pages_loop

.map_done:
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

; -----------------------------------------------------------------------------
; function: setup_gdt
; -----------------------------------------------------------------------------
setup_gdt:
    lea rax, [payload]
    mov rdi, rax
    add rdi, PAGE_SIZE-1
    and rdi, -PAGE_SIZE
    mov [payload_alloc_ptr], rdi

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
    ret

; -----------------------------------------------------------------------------
; function: switch_cs_far
; -----------------------------------------------------------------------------
switch_cs_far:
    mov rax, 0x08
    push rax
    mov rax, switch_cs_done
    push rax
    retfq
    ret

switch_cs_done:
    ret

; -----------------------------------------------------------------------------
; small marker helpers
; -----------------------------------------------------------------------------
marker_stage_a:
    mov rdi, [FB]
    add rdi, 0x10
    mov dword [rdi], 0x00FF00FF
    ret

marker_stage_b:
    mov rax, [ImagePhysBase]
    mov rdi, [FB]
    add rdi, 0x14
    mov dword [rdi], eax
    ret

marker_stage_c:
    mov rax, [ImagePhysBase]
    mov rdi, [FB]
    add rdi, 0x18
    mov dword [rdi], eax
    ret

marker_stage_d:
    mov rdi, [FB]
    add rdi, 0x1C
    mov dword [rdi], 0x0000FF00
    ret

marker_stage_f:
    mov rdi, [FB]
    add rdi, 0x24
    mov dword [rdi], 0x00FFFFFF
    ret

marker_stage_g:
    mov rdi, [FB]
    add rdi, 0x28
    mov dword [rdi], 0x00FFA500
    ret

marker_stage_h:
    mov rdi, [FB]
    add rdi, 0x2C
    mov dword [rdi], 0x00FF0000
    ret

; -----------------------------------------------------------------------------
; fb rainbow loop
; -----------------------------------------------------------------------------
fb_rainbow:
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    test rcx, rcx
    jz .fb_done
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
    jmp fb_rainbow
.fb_done:
    hlt
    jmp .fb_done

delay_short:
    push rcx
    mov rcx, 0FFFFFh
.dloop:
    dec rcx
    jnz .dloop
    pop rcx
    ret

; -----------------------------------------------------------------------------
; Data (single block)
; -----------------------------------------------------------------------------
section .data

memmapsize      dq 4096
memmapkey       dq 0
memmapdescsize  dq 48
memmapdescver   dq 0

; memmap buffer
memmap:
    times 4096 db 0

Handle          dq 0
SystemTable     dq 0
Interface       dq 0
BS              dq 0
RTS             dq 0
FB              dq 0
FBS             dq 0

payload_alloc_ptr dq 0

; GUIDs (bytes)
_EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID db 0xde,0xa9,0x42,0x90,0xdc,0x23,0x38,0x4a
                                  db 0x96,0xfb,0x7a,0xde,0xd0,0x80,0x51,0x6a

EFI_LOADED_IMAGE_PROTOCOL_GUID db 0xa1,0x31,0x1b,0x5b,0x62,0x95,0xd2,0x11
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

; mapping ok flag
mapping_ok_flag db 0

; relocation placeholder
section .reloc
    times 512 db 0

; -----------------------------------------------------------------------------
; End of file
; -----------------------------------------------------------------------------

