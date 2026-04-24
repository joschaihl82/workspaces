; bootx64.asm - EFI x86-64 assembly with rainbow step fills
; Integrated keyboard polling (Simple Text Input Ex) to reboot on Ctrl+Alt+Del
; Modified: no busy delay during color changes and no delay when polling keyboard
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

; EFI constants
EFI_SUCCESS                                 equ 0
EFI_SYSTEM_TABLE_CONOUT                     equ 64
EFI_SYSTEM_TABLE_RUNTIMESERVICES            equ 88
EFI_SYSTEM_TABLE_BOOTSERVICES               equ 96

EFI_BOOT_SERVICES_GETMEMORYMAP              equ 56
EFI_BOOT_SERVICES_LOCATEHANDLE              equ 176
EFI_BOOT_SERVICES_EXITBOOTSERVICES          equ 232
EFI_BOOT_SERVICES_LOCATEPROTOCOL            equ 320

EFI_RUNTIME_SERVICES_RESETSYSTEM            equ 104

; Symbolic offsets (may need adjustment for some firmware)
EFI_BOOT_SERVICES_HANDLEPROTOCOL            equ 248

; Entry: align stack and save handles
sub rsp, 6*8+8

mov [Handle], rcx
mov [SystemTable], rdx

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

; --- LocateProtocol fast path for GOP ---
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
    mov rcx, 2                      ; ByProtocol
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
    ; cannot find GOP -> fill screen bright red and hang
    ; FB not available; hang to indicate failure
    hlt
    jmp .gop_fail

.gop_found:
    ; Interface contains GOP pointer; read Mode->FrameBufferBase and Size
    mov rcx, [Interface]
    mov rcx, [rcx + 0x18]    ; Mode pointer
    mov rbx, [rcx + 0x18]    ; FrameBufferBase
    mov [FB], rbx
    mov rcx, [rcx + 0x20]    ; FrameBufferSize
    mov [FBS], rcx

    ; Fill screen RED to indicate GOP found
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    test rcx, rcx
    jz .gop_found_no_fb
    cld
    mov eax, 00FF0000h       ; red (0x00RRGGBB)
    rep stosd

.gop_found_no_fb:
    ; proceed to locate Simple Text Input Ex protocol BEFORE ExitBootServices

; --- Locate Simple Text Input Ex protocol (fast path) ---
    mov rbx, [SystemTable]
    mov rbx, [rbx + EFI_SYSTEM_TABLE_BOOTSERVICES]
    lea rcx, [_EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL_GUID]
    xor rdx, rdx
    lea r8,  [SimpleInEx]
    call [rbx + EFI_BOOT_SERVICES_LOCATEPROTOCOL]
    cmp rax, EFI_SUCCESS
    je .simpleinex_found

    ; Fallback: try LocateHandle + HandleProtocol (reuse pattern)
    xor rax, rax
    mov [NoHandles], rax
    mov [HandleBuf], rax

    mov rbx, [SystemTable]
    mov rbx, [rbx + EFI_SYSTEM_TABLE_BOOTSERVICES]
    mov rcx, 2
    lea rdx, [_EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL_GUID]
    xor r8, r8
    lea r9, [NoHandles]
    lea r10, [HandleBuf]
    mov [rsp+32], r10
    call [rbx + EFI_BOOT_SERVICES_LOCATEHANDLE]
    cmp rax, EFI_SUCCESS
    jne .simpleinex_skip_fallback

    mov rax, [NoHandles]
    test rax, rax
    jz .simpleinex_skip_fallback

    mov rsi, [HandleBuf]
    mov rdi, [rsi]              ; first handle

    mov rbx, [SystemTable]
    mov rbx, [rbx + EFI_SYSTEM_TABLE_BOOTSERVICES]
    mov rcx, rdi
    lea rdx, [_EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL_GUID]
    lea r8,  [SimpleInEx]
    mov [rsp+32], r8
    call [rbx + EFI_BOOT_SERVICES_HANDLEPROTOCOL]
    cmp rax, EFI_SUCCESS
    jne .simpleinex_skip_fallback

.simpleinex_found:
    ; SimpleInEx now contains pointer to protocol interface (or zero if not found)
.simpleinex_skip_fallback:

    ; proceed to ExitBootServices

; --- ExitBootServices using MapKey from GetMemoryMap ---
    mov rcx, [Handle]
    mov rdx, [memmapkey]
    mov rbx, [SystemTable]
    mov rbx, [rbx + EFI_SYSTEM_TABLE_BOOTSERVICES]
    call [rbx + EFI_BOOT_SERVICES_EXITBOOTSERVICES]
    cmp rax, EFI_SUCCESS
    jne .exit_failed

    ; On success: fill ORANGE to indicate exit succeeded
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    test rcx, rcx
    jz .hang_after_exit
    cld
    mov eax, 00FFA500h       ; orange (approx, 0x00FFA500)
    rep stosd

    ; Now enter rainbow loop: Yellow, Green, Blue, Indigo, Violet
.rainbow_loop:
    ; Yellow (no delay)
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    cld
    mov eax, 00FFFF00h
    rep stosd
    call .check_keyboard        ; immediate keyboard poll

    ; Green (no delay)
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    cld
    mov eax, 0000FF00h
    rep stosd
    call .check_keyboard

    ; Blue (no delay)
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    cld
    mov eax, 000000FFh
    rep stosd
    call .check_keyboard

    ; Indigo (approx) (no delay)
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    cld
    mov eax, 004B0082h
    rep stosd
    call .check_keyboard

    ; Violet (no delay)
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    cld
    mov eax, 00EE82EEh
    rep stosd
    call .check_keyboard

    jmp .rainbow_loop

; Immediate keyboard check (no busy delay)
.check_keyboard:
    ; If SimpleInEx not found, skip keyboard check
    mov rax, [SimpleInEx]
    test rax, rax
    jz .no_key_check

    ; Prepare pointer to KeyDataBuf in RCX
    lea rcx, [KeyDataBuf]        ; pointer to local buffer for EFI_KEY_DATA

    ; Protocol pointer is in [SimpleInEx]
    mov rdx, [SimpleInEx]
    test rdx, rdx
    jz .no_key_check

    ; Load vtable pointer (protocol->ReadKeyStrokeEx at vtable offset)
    mov rbx, [rdx]
    test rbx, rbx
    jz .no_key_check

    ; ReadKeyStrokeEx is commonly at vtable offset 0x18 (may need adjustment)
    mov rax, [rbx + 0x18]
    test rax, rax
    jz .no_key_check

    ; Call: ReadKeyStrokeEx(protocol, KeyDataBuf)
    mov rdi, rdx                 ; first arg: protocol pointer
    mov rsi, rcx                 ; second arg: pointer to EFI_KEY_DATA
    call rax
    cmp rax, EFI_SUCCESS
    jne .no_key_check

    ; Now KeyDataBuf contains EFI_KEY_DATA
    ; Typical layout assumptions (adjust if firmware differs):
    ; KeyState.KeyShiftState at offset 0 (UINT32)
    ; Key.Key.ScanCode at offset 8 (UINT16)
    ; Key.Key.UnicodeChar at offset 10 (UINT16)
    mov eax, dword [rcx + 0]     ; KeyShiftState
    mov edx, eax

    ; Mask for Ctrl and Alt (left or right)
    mov eax, 0x3C

    and edx, eax
    cmp edx, 0
    je .no_key_check

    ; Check ScanCode and UnicodeChar for Delete (values vary by firmware)
    movzx eax, word [rcx + 8]    ; ScanCode (assumed offset)
    cmp ax, 0x007F               ; Unicode DEL often 0x7F; ScanCode may differ
    je .ctrl_alt_del_detected

    movzx eax, word [rcx + 10]   ; UnicodeChar (assumed offset)
    cmp ax, 0x007F
    je .ctrl_alt_del_detected

    ; Also check for ScanCode 0x53 (Delete on some keyboards)
    movzx eax, word [rcx + 8]
    cmp ax, 0x0053
    je .ctrl_alt_del_detected

    jmp .no_key_check

.ctrl_alt_del_detected:
    ; Call RuntimeServices->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL)
    mov rbx, [RTS]
    test rbx, rbx
    jz .no_key_check
    mov rax, [rbx + EFI_RUNTIME_SERVICES_RESETSYSTEM]
    test rax, rax
    jz .no_key_check
    mov rcx, 0        ; EfiResetCold
    xor rdx, rdx      ; EFI_SUCCESS
    xor r8, r8
    xor r9, r9
    call rax

.no_key_check:
    ret

.exit_failed:
    ; ExitBootServices failed: fill screen bright red and hang
    mov rdi, [FB]
    mov rcx, [FBS]
    shr rcx, 2
    test rcx, rcx
    jz .hang_after_exit
    cld
    mov eax, 00FF0000h
    rep stosd
    hlt
    jmp .exit_failed

.hang_after_exit:
    hlt
    jmp .hang_after_exit

    times 8192-($-$$) db 0

codesize equ $ - $$

section .data follows=.text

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

NoHandles       dq 0
HandleBuf       dq 0

SimpleInEx      dq 0

; EFI_GRAPHICS_OUTPUT_PROTOCOL GUID
_EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID db 0xde,0xa9,0x42,0x90,0xdc,0x23,0x38,0x4a
                                  db 0x96,0xfb,0x7a,0xde,0xd0,0x80,0x51,0x6a

; EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL GUID (adjust if firmware differs)
_EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL_GUID db 0x7d,0x28,0x3b,0x2b,0x6b,0x3b,0x11,0xd4
                                      db 0x9a,0x3a,0x00,0x90,0x27,0x3f,0xc1,0x4d

; KeyData buffer for EFI_KEY_DATA (size conservative)
KeyDataBuf      times 64 db 0

; Shift state bit masks (typical values; keep as constants for clarity)
EFI_SHIFT_STATE_RIGHT_SHIFT equ 0x00000001
EFI_SHIFT_STATE_LEFT_SHIFT  equ 0x00000002
EFI_SHIFT_STATE_RIGHT_CONTROL equ 0x00000004
EFI_SHIFT_STATE_LEFT_CONTROL  equ 0x00000008
EFI_SHIFT_STATE_RIGHT_ALT   equ 0x00000010
EFI_SHIFT_STATE_LEFT_ALT    equ 0x00000020

    times 4096-($-$$) db 0

memmap:
    times 4096 db 0

payload:
    times 262144 db 0

datasize equ $ - $$

section .reloc follows=.data

