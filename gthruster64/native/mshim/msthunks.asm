; Forwarding thunks for the material system recording proxy (see msproxy.cpp).
; thunk_<table>_N puts the record code (slot | interface << 8) in r11 and jumps to ms_common. It records the
; call through ms_rec_simple(self, code), restores the argument registers, replaces rcx (the proxy) with the
; real object at [self+16] and tail-jumps to the same slot of the real object. Stack arguments, the return
; address and every other register stay as the caller made them, so floating point arguments, results in
; xmm0, struct returns through a hidden pointer and variadic calls all pass unchanged.
; The tables hold one thunk per slot of an interface: see msslots.h (Iface, kSlotCount) for the numbers.

IF_MS       equ 1
IF_CTX      equ 2
IF_HWCFG    equ 3
IF_CC       equ 4
IF_SHSYS    equ 5
IF_SHDLL    equ 6
IF_STUB     equ 7
IF_STUBCTX  equ 8

extern ms_rec_simple : proc

.code

; Unwind data, so exceptions and stack walks pass through it. The epilog is the add and the jmp only.
ms_common proc frame
    mov     [rsp+8], rcx            ; the caller's home space keeps the integer arguments
    mov     [rsp+16], rdx
    mov     [rsp+24], r8
    mov     [rsp+32], r9
    sub     rsp, 68h
    .allocstack 68h
    .endprolog
    mov     [rsp+60h], r11
    movaps  xmmword ptr [rsp+20h], xmm0
    movaps  xmmword ptr [rsp+30h], xmm1
    movaps  xmmword ptr [rsp+40h], xmm2
    movaps  xmmword ptr [rsp+50h], xmm3
    mov     edx, r11d
    call    ms_rec_simple
    movaps  xmm0, xmmword ptr [rsp+20h]
    movaps  xmm1, xmmword ptr [rsp+30h]
    movaps  xmm2, xmmword ptr [rsp+40h]
    movaps  xmm3, xmmword ptr [rsp+50h]
    mov     r11, [rsp+60h]
    and     r11d, 0FFh
    mov     rdx, [rsp+68h+16]
    mov     r8, [rsp+68h+24]
    mov     r9, [rsp+68h+32]
    mov     rcx, [rsp+68h+8]
    mov     rcx, [rcx+16]
    mov     rax, [rcx]
    add     rsp, 68h
    jmp     qword ptr [rax+r11*8]
ms_common endp

THUNK macro prefix, n, code
prefix&n proc
    mov     r11d, code
    jmp     ms_common
prefix&n endp
endm

THUNKS macro prefix, iface, count
slot = 0
rept count
    THUNK prefix, %slot, %(iface * 100h + slot)
    slot = slot + 1
endm
endm

THUNKS thunk_ms_, IF_MS, 147
THUNKS thunk_ctx_, IF_CTX, 236
THUNKS thunk_hwcfg_, IF_HWCFG, 78
THUNKS thunk_cc_, IF_CC, 29
THUNKS thunk_shsys_, IF_SHSYS, 7
THUNKS thunk_shdll_, IF_SHDLL, 6
THUNKS thunk_stub_, IF_STUB, 148
THUNKS thunk_stubctx_, IF_STUBCTX, 200

TABLE_ENTRY macro prefix, n
    qword prefix&n
endm

TABLE macro prefix, label_, count
public label_
label_ label qword
slot = 0
rept count
    TABLE_ENTRY prefix, %slot
    slot = slot + 1
endm
endm

.const
TABLE thunk_ms_, ms_thunks_ms, 147
TABLE thunk_ctx_, ms_thunks_ctx, 236
TABLE thunk_hwcfg_, ms_thunks_hwcfg, 78
TABLE thunk_cc_, ms_thunks_cc, 29
TABLE thunk_shsys_, ms_thunks_shsys, 7
TABLE thunk_shdll_, ms_thunks_shdll, 6
TABLE thunk_stub_, ms_thunks_stub, 148
TABLE thunk_stubctx_, ms_thunks_stubctx, 200

end
