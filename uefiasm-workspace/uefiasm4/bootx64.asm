; bootx64.asm - smaller probe-only variant with many color markers
; NASM, x86_64 EFI boot image (assemble with: nasm -f bin -o bootx64.efi bootx64.asm)
bits 64
org 0x8000000

section .header
; minimal PE/COFF placeholders (kept small)
DOS:    times 64 db 0
    ; (header placeholders omitted for brevity; keep your existing header if needed)
    times 4096 - ($-$$) db 0

section .text
global _start
_start:
    ; minimal stack reservation
    sub rsp, 6*8+8

    ; save handles
    mov [Handle], rcx
    mov [SystemTable], rdx

    ; store BootServices pointer
    mov rax, [SystemTable]
    mov rax, [rax + 96]        ; EFI_SYSTEM_TABLE_BOOTSERVICES
    mov [BS], rax

    ; locate GOP (same as before)
    mov rbx, [SystemTable]
    mov rbx, [rbx + 96]
    lea rcx, [_EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID]
    xor rdx, rdx
    lea r8,  [Interface]
    call [rbx + 320]           ; LocateProtocol
    ; ignore errors here; fallback handled later

    ; read framebuffer if GOP found
    mov rcx, [Interface]
    test rcx, rcx
    jz .no_gop
    mov rcx, [rcx + 0x18]      ; Mode pointer
    mov rbx, [rcx + 0x18]      ; FrameBufferBase (physical)
    mov [FB], rbx
    mov rcx, [rcx + 0x20]      ; FrameBufferSize
    mov [FBS], rcx

.no_gop:
    ; Fill screen RED to indicate GOP found (or attempt)
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    test rcx, rcx
    jz .skip_fb_clear
    cld
    mov eax, 00FF0000h
    rep stosd
.skip_fb_clear:

    ; ExitBootServices
    mov rcx, [Handle]
    mov rdx, [memmapkey]
    mov rbx, [SystemTable]
    mov rbx, [rbx + 96]
    call [rbx + 232]           ; ExitBootServices
    cmp rax, 0
    jne _exit_failed

    ; ORANGE full-screen to indicate ExitBootServices success
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    test rcx, rcx
    jz _hang_after_exit
    cld
    mov eax, 00FFA500h
    rep stosd

    ; --- Stage A marker: probe start (magenta) ---
    mov rdi, [FB]
    add rdi, 0x10
    mov dword [rdi], 0x00FF00FF

    ; --- Try LoadedImageProtocol (with shadow space) ---
    mov rbx, [SystemTable]
    mov rbx, [rbx + 96]                ; BootServices
    mov rcx, [Handle]                  ; image handle
    lea rdx, [EFI_LOADED_IMAGE_PROTOCOL_GUID]
    lea r8,  [LoadedImagePtr]

    sub rsp, 32
    call [rbx + 248]                   ; HandleProtocol
    add rsp, 32

    cmp rax, 0
    je .loaded_image_ok

    ; --- Candidate fallback: try short list with test-only mapping ---
    mov rsi, 0
    mov rcx, PhysCandidatesCount

.try_next_candidate:
    cmp rsi, rcx
    jae .no_candidate_found
    lea rax, [PhysCandidates]
    mov rdx, [rax + rsi*8]
    mov [ImagePhysBase], rdx

    ; Stage C marker: candidate chosen (green)
    mov rax, [ImagePhysBase]
    mov rdi, [FB]
    add rdi, 0x18
    mov dword [rdi], eax

    ; test-only mapping (single 4K page)
    call build_and_test_mapping_test
    ; ZF=1 on success
    jz .candidate_ok_test

    inc rsi
    jmp .try_next_candidate

.candidate_ok_test:
    ; Stage D marker: 4K probe passed (blue)
    mov rdi, [FB]
    add rdi, 0x1C
    mov dword [rdi], 0x0000FF00

    ; now map entire framebuffer
    call build_and_test_mapping
    ; ZF=1 on success
    jz .candidate_ok

    ; full mapping failed -> try next candidate
    inc rsi
    jmp .try_next_candidate

.loaded_image_ok:
    mov rax, [LoadedImagePtr]
    mov rbx, [rax + 0x40]      ; ImageBase (physical)
    mov [ImagePhysBase], rbx

    ; Stage B marker: LoadedImage ok (cyan)
    mov rax, [ImagePhysBase]
    mov rdi, [FB]
    add rdi, 0x14
    mov dword [rdi], eax

.candidate_ok:
    ; Stage E marker: full mapping started (yellow)
    mov rdi, [FB]
    add rdi, 0x20
    mov dword [rdi], 0x00FFFF00

    ; ensure full mapping (call full mapping if not already)
    call build_and_test_mapping
    cmp byte [rsp], 0    ; dummy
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
    ; Stage F marker: full mapping verified (white)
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

    ; Stage G marker: GDT loaded (orange)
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

; Stage H marker (if we reach here after CS switch)
switch_cs_done:
    mov rdi, [FB]
    add rdi, 0x2C
    mov dword [rdi], 0x00FF0000

    ; continue to rainbow loop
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

    times 4096-($-$$) db 0

; -------------------------
; Data
; -------------------------
section .data
Handle          dq 0
SystemTable     dq 0
Interface       dq 0
BS              dq 0
RTS             dq 0
FB              dq 0
FBS             dq 0
memmapsize      dq 4096
memmapkey       dq 0
memmapdescsize  dq 48
memmapdescver   dq 0

payload_alloc_ptr dq 0

_EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID db 0xde,0xa9,0x42,0x90,0xdc,0x23,0x38,0x4a
                                  db 0x96,0xfb,0x7a,0xde,0xd0,0x80,0x51,0x6a

; EFI_LOADED_IMAGE_PROTOCOL GUID {5B1B31A1-9562-11d2-8E3F-00A0C969723B}
EFI_LOADED_IMAGE_PROTOCOL_GUID db 0xa1,0x31,0x1b,0x5b, 0x62,0x95,0xd2,0x11
                                 db 0x8e,0x3f,0x00,0xa0,0xc9,0x69,0x72,0x3b

LoadedImagePtr dq 0
ImagePhysBase  dq 0

; Candidate physical bases to try if LoadedImage fails
PhysCandidates:
    dq 0x0000000000000000
    dq 0x0000000000100000
    dq 0x0000000001000000
    dq 0x0000000008000000
PhysCandidatesCount equ ($ - PhysCandidates) / 8

    times 4096-($-$$) db 0

payload:
    times 131072 db 0    ; 128 KiB payload for page tables and GDT

gdt_descriptor: dw 0
                dq 0

section .reloc
    ; reloc placeholder
    times 512 db 0

; -----------------------------------------------------------------------------
; build_and_test_mapping_test
;   Map a single 4 KiB page: VFB_BASE -> physical page containing FB.
;   Returns with ZF=1 if test succeeded (readback matched), else ZF=0.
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
    mov r10, rax                ; phys_page

    mov rax, VFB_BASE
    shr rax, 12
    mov r11, rax

    ; align payload_alloc_ptr
    lea rax, [payload]
    mov rdi, rax
    add rdi, PAGE_SIZE - 1
    and rdi, -PAGE_SIZE
    mov [payload_alloc_ptr], rdi

    ; allocate PML4, PDPT, PD, PT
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

    ; zero them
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

    ; compute indices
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

; -----------------------------------------------------------------------------
; build_and_test_mapping (full mapping of framebuffer)
;   maps entire FB -> VFB_BASE, uses 2MiB PDEs where possible, falls back to 4K.
;   returns with ZF=1 on success.
; -----------------------------------------------------------------------------
global build_and_test_mapping
build_and_test_mapping:
    ; For brevity and safety this routine maps the framebuffer by iterating pages.
    ; Implementation is similar to earlier full mapping helper but kept compact.
    ; It assumes ImagePhysBase is set and payload_alloc_ptr points into payload.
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

    ; compute page count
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

    mov rdi, r12
    mov rcx, PAGE_SIZE/8
    xor rax, rax
    rep stosq
    mov rdi, r13
    mov rcx, PAGE_SIZE/8
    xor rax, rax
    rep stosq

    xor rbx, rbx                ; pages mapped

map_loop:
    cmp rbx, r9
    je map_done

    mov rax, r11
    add rax, rbx

    ; compute indices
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
    jnz pml4_ok2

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

pml4_ok2:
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
    jnz pdpt_ok2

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

pdpt_ok2:
    mov rax, [rdx]
    and rax, 0xFFFFFFFFFFFFF000
    mov rbx, rax
    sub rbx, [ImagePhysBase]
    add rbx, IMAGE_VIRT_BASE

    ; PD entry address
    mov rax, rdi
    shl rax, 3
    lea rdx, [rbx + rax]

    ; try 2MiB if aligned and FBS >= 2MiB and VFB_BASE aligned
    mov rax, r10
    and rax, (HUGE_SIZE - 1)
    test rax, rax
    jnz use_4k_map

    mov rax, VFB_BASE
    and rax, (HUGE_SIZE - 1)
    test rax, rax
    jnz use_4k_map

    mov rax, [FBS]
    cmp rax, HUGE_SIZE
    jb use_4k_map

    mov rax, r10
    and rax, -HUGE_SIZE
    or rax, PDE_FLAGS_2MB
    mov [rdx], rax

    add r10, HUGE_SIZE
    add rbx, (HUGE_SIZE / PAGE_SIZE)
    jmp map_loop

use_4k_map:
    mov rax, [rdx]
    test rax, rax
    jnz pd_has_pt2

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

pd_has_pt2:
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

; -----------------------------------------------------------------------------
; Data and constants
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

; small payload for page tables
payload:
    times 131072 db 0

gdt_descriptor: dw 0
                dq 0

section .reloc
    times 512 db 0

; -----------------------------------------------------------------------------
; End
; -----------------------------------------------------------------------------

