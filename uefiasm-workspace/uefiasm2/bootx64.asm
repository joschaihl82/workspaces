; bootx64.asm - EFI x86-64 assembly (amalgamated)
; - Robust GetMemoryMap loop
; - LocateProtocol fast path with LocateHandleBuffer fallback
; - Read GOP Mode->Info pixel format and adapt color composition
; - ExitBootServices then smooth rainbow transitions across the whole screen
; - No text printing; visual progress indicated by colors
;
; Assumptions:
; - 32-bit pixels expected; code adapts between RGBX (enum 0) and BGRX (enum 1).
; - If PixelBitMask or other formats are present, the code falls back to RGBX-like writes (may look wrong).
; - Some BootServices offsets (HandleProtocol) are symbolic; adjust if your firmware differs.

bits 64
org 0x8000000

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

section .text follows=.header

; --- EFI constants ---
EFI_SUCCESS                                 equ 0
EFI_SYSTEM_TABLE_CONOUT                     equ 64
EFI_SYSTEM_TABLE_RUNTIMESERVICES            equ 88
EFI_SYSTEM_TABLE_BOOTSERVICES               equ 96

EFI_BOOT_SERVICES_GETMEMORYMAP              equ 56
EFI_BOOT_SERVICES_LOCATEHANDLE              equ 176
EFI_BOOT_SERVICES_LOADIMAGE                 equ 200
EFI_BOOT_SERVICES_EXIT                      equ 216
EFI_BOOT_SERVICES_EXITBOOTSERVICES          equ 232
EFI_BOOT_SERVICES_LOCATEPROTOCOL            equ 320

EFI_RUNTIME_SERVICES_RESETSYSTEM            equ 104

; Symbolic offsets (may need adjustment for some firmware)
EFI_BOOT_SERVICES_HANDLEPROTOCOL            equ 248

; ---------------- Entry prologue ----------------
; Ensure 16-byte alignment for calls: entry RSP is typically 8 mod 16.
; Reserve 32 bytes shadow space + 8 bytes padding = 40
sub rsp, 40

; Save incoming args
mov [Handle], rcx
mov [SystemTable], rdx

; Save BootServices and RuntimeServices pointers
mov rax, [SystemTable]
mov rax, [rax + EFI_SYSTEM_TABLE_BOOTSERVICES]
mov [BS], rax

mov rax, [SystemTable]
mov rax, [rax + EFI_SYSTEM_TABLE_RUNTIMESERVICES]
mov [RTS], rax

; --- GetMemoryMap loop (grow buffer if needed) ---
    mov qword [memmapsize], 0x1000

.getmap_retry:
    lea rcx, [memmapsize]
    lea rdx, [memmap]
    lea r8,  [memmapkey]
    lea r9,  [memmapdescsize]
    lea r10, [memmapdescver]
    mov rbx, [BS]
    mov [rsp+32], r10
    call [rbx + EFI_BOOT_SERVICES_GETMEMORYMAP]
    cmp rax, EFI_SUCCESS
    je .got_map
    ; grow memmapsize (cap 128KB)
    mov rax, [memmapsize]
    shl rax, 1
    cmp rax, 0x20000
    jbe .use_new_size
    mov rax, 0x20000
.use_new_size:
    mov [memmapsize], rax
    jmp .getmap_retry

.got_map:
    ; proceed to locate GOP

; --- LocateProtocol fast path ---
    mov rbx, [SystemTable]
    mov rbx, [rbx + EFI_SYSTEM_TABLE_BOOTSERVICES]
    lea rcx, [_EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID]
    xor rdx, rdx
    lea r8,  [Interface]
    call [rbx + EFI_BOOT_SERVICES_LOCATEPROTOCOL]
    cmp rax, EFI_SUCCESS
    je .gop_found

; --- Fallback: LocateHandleBuffer (via LocateHandle) + HandleProtocol ---
    xor rax, rax
    mov [NoHandles], rax
    mov [HandleBuf], rax

    mov rbx, [SystemTable]
    mov rbx, [rbx + EFI_SYSTEM_TABLE_BOOTSERVICES]
    mov rcx, 2                      ; ByProtocol (common value)
    lea rdx, [_EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID]
    xor r8, r8
    lea r9, [NoHandles]
    lea r10, [HandleBuf]
    mov [rsp+32], r10
    call [rbx + EFI_BOOT_SERVICES_LOCATEHANDLE]
    cmp rax, EFI_SUCCESS
    jne .gop_fail

    mov rax, [NoHandles]
    test rax, rax
    jz .gop_fail

    mov rsi, [HandleBuf]
    mov rdi, [rsi]              ; first handle

    mov rbx, [SystemTable]
    mov rbx, [rbx + EFI_SYSTEM_TABLE_BOOTSERVICES]
    mov rcx, rdi
    lea rdx, [_EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID]
    lea r8,  [Interface]
    mov [rsp+32], r8
    call [rbx + EFI_BOOT_SERVICES_HANDLEPROTOCOL]
    cmp rax, EFI_SUCCESS
    jne .gop_fail

    jmp .gop_found

.gop_fail:
    ; cannot find GOP -> hang (visual unknown)
    hlt
    jmp .gop_fail

.gop_found:
    ; Interface contains GOP pointer; read Mode->FrameBufferBase and Size and ModeInfo pointer
    mov rcx, [Interface]
    mov rcx, [rcx + 0x18]    ; Mode pointer
    mov rbx, [rcx + 0x18]    ; FrameBufferBase
    mov [FB], rbx
    mov rax, [rcx + 0x20]    ; FrameBufferSize
    mov [FBS], rax
    mov rax, [rcx + 0x10]    ; Mode->Info pointer (Mode->Info is at offset 0x10 in many implementations)
    mov [ModeInfo], rax

    ; Read PixelFormat from ModeInfo->PixelFormat (offset 12)
    ; If ModeInfo pointer is NULL, default to RGBX (0)
    mov rax, [ModeInfo]
    test rax, rax
    jz .pf_default
    mov eax, [rax + 12]      ; PixelFormat (UINT32)
    mov [PixelFormat], eax
    jmp .pf_done
.pf_default:
    mov dword [PixelFormat], 0
.pf_done:
    ; Set a small visual to indicate GOP found: fill red (best-effort)
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    test rcx, rcx
    jz .gop_found_no_fb
    cld
    ; Compose red according to pixel format: if BGRX swap R/B
    mov eax, 00FF0000h
    mov ebx, [PixelFormat]
    cmp ebx, 1
    jne .pf_is_rgb
    ; BGRX: swap R and B -> red becomes 0x000000FF
    mov eax, 000000FFh
.pf_is_rgb:
    rep stosd

.gop_found_no_fb:
    ; proceed to ExitBootServices

; --- ExitBootServices using MapKey from GetMemoryMap ---
    mov rcx, [Handle]
    mov rdx, [memmapkey]
    mov rbx, [SystemTable]
    mov rbx, [rbx + EFI_SYSTEM_TABLE_BOOTSERVICES]
    call [rbx + EFI_BOOT_SERVICES_EXITBOOTSERVICES]
    cmp rax, EFI_SUCCESS
    jne .exit_failed

    ; On success: fill ORANGE briefly (adapted to pixel format)
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    test rcx, rcx
    jz .hang_after_exit
    cld
    ; orange approx 0x00FFA500; swap if BGRX
    mov eax, 00FFA500h
    mov ebx, [PixelFormat]
    cmp ebx, 1
    jne .pf_orange_rgb
    mov eax, 00A5FF00h    ; swapped bytes for BGRX (approx)
.pf_orange_rgb:
    rep stosd

; ---------------- Smooth rainbow iterator (safe, uses pixel-format swap) ----------------
    ; Prepare framebuffer pointer and pixel count
    mov rdi, [FB]            ; framebuffer base
    mov r9,  [FBS]           ; framebuffer size in bytes
    shr r9, 2                ; r9 = pixel count (32-bit pixels)
    test r9, r9
    jz .hang_after_exit
    cld

    lea rsi, [colors_table]  ; color table base
    xor r8, r8               ; index 0..6

    ; preserve callee-saved registers we will use
    push r12
    push r13
    push r14
    push r15
    push rbx

.smooth_outer:
    ; load start and end colors (32-bit 0x00RRGGBB)
    mov eax, [rsi + r8*4]        ; start color
    mov r11d, r8d
    inc r11d
    cmp r11d, 7
    jb .no_wrap2
    xor r11d, r11d
.no_wrap2:
    mov ebx, [rsi + r11*4]       ; end color

    ; extract start channels (8-bit)
    mov r12d, eax
    shr r12d, 16                  ; start_r -> r12d
    mov r13d, eax
    shr r13d, 8
    and r13d, 0FFh                ; start_g -> r13d
    mov r14d, eax
    and r14d, 0FFh                ; start_b -> r14d

    ; extract end channels (8-bit)
    mov r15d, ebx
    shr r15d, 16                  ; end_r -> r15d
    mov r10d, ebx
    shr r10d, 8
    and r10d, 0FFh                ; end_g -> r10d
    mov ebx, ebx
    and ebx, 0FFh                 ; end_b -> ebx (low byte)

    ; compute integer deltas (end - start)
    mov ecx, r15d
    sub ecx, r12d
    mov r15d, ecx                 ; dr in r15d

    mov ecx, r10d
    sub ecx, r13d
    mov r10d, ecx                 ; dg in r10d

    mov ecx, ebx
    sub ecx, r14d
    mov ebx, ecx                  ; db in ebx (use ebx as delta_b)

    ; accumulators = start << 8 (fixed-point with 8 fractional bits)
    shl r12d, 8    ; acc_r
    shl r13d, 8    ; acc_g
    shl r14d, 8    ; acc_b

    ; steps = 256
    mov rdx, 256

.smooth_step:
    ; compose current color from accumulators: cur = acc >> 8
    mov edx, r12d
    shr edx, 8           ; cur_r -> edx
    mov ecx, r13d
    shr ecx, 8           ; cur_g -> ecx
    mov esi, r14d
    shr esi, 8           ; cur_b -> esi

    ; If PixelFormat == 1 (BGRX) swap cur_r and cur_b
    mov ebp, [PixelFormat]
    cmp ebp, 1
    jne .pf_rgb_compose
    ; swap edx <-> esi
    xchg edx, esi
.pf_rgb_compose:
    ; build 0x00RRGGBB in eax (edx=R, ecx=G, esi=B)
    mov eax, edx
    shl eax, 16
    mov edx, ecx
    shl edx, 8
    or eax, edx
    or eax, esi

    ; fill screen with current color
    mov rcx, r9          ; pixel count -> rcx for rep stosd
    rep stosd

    ; update accumulators by integer deltas
    add r12d, r15d
    add r13d, r10d
    add r14d, ebx        ; ebx holds delta_b

    ; decrement step counter and loop
    dec rdx
    jnz .smooth_step

    ; advance to next color pair
    inc r8
    cmp r8, 7
    jb .smooth_outer
    xor r8, r8
    jmp .smooth_outer

    ; restore callee-saved registers (unreachable in normal flow)
    pop rbx
    pop r15
    pop r14
    pop r13
    pop r12

.exit_failed:
    ; ExitBootServices failed: fill screen bright red and hang (attempt best-effort)
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    test rcx, rcx
    jz .hang_after_exit
    cld
    mov eax, 00FF0000h
    ; swap if BGRX
    mov ebx, [PixelFormat]
    cmp ebx, 1
    jne .efill
    mov eax, 000000FFh
.efill:
    rep stosd
    hlt
    jmp .exit_failed

.hang_after_exit:
    hlt
    jmp .hang_after_exit

; ---------------- data ----------------
section .data
align 8
Handle          dq 0
SystemTable     dq 0
Interface       dq 0
BS              dq 0
RTS             dq 0
FB              dq 0
FBS             dq 0
ModeInfo        dq 0
memmapsize      dq 4096
memmapkey       dq 0
memmapdescsize  dq 48
memmapdescver   dq 0
PixelFormat     dd 0

NoHandles       dq 0
HandleBuf       dq 0

_EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID db 0xde,0xa9,0x42,0x90,0xdc,0x23,0x38,0x4a
                                  db 0x96,0xfb,0x7a,0xde,0xd0,0x80,0x51,0x6a

; color table (32-bit 0x00RRGGBB)
align 4
colors_table:
    dd 0x00FF0000    ; Red
    dd 0x00FFA500    ; Orange
    dd 0x00FFFF00    ; Yellow
    dd 0x0000FF00    ; Green
    dd 0x000000FF    ; Blue
    dd 0x004B0082    ; Indigo (approx)
    dd 0x00EE82EE    ; Violet (approx)

    times 4096-($-$$) db 0

memmap:
    times 4096 db 0

payload:
    times 262144 db 0

datasize equ $ - $$

section .reloc follows=.data

