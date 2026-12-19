; Forwarding thunks for the recording proxy (see fstrace.h).
; thunk_m_N (main interface slot N) and thunk_b_N (base interface slot N) put the record code in r11
; (the slot, plus CODE_BASE for the base interface) and jump to conform_common. It records the call
; through conform_rec_simple(self, code), restores the argument registers, replaces rcx (the proxy)
; with the real object at [self+16] and tail-jumps to the same slot of the real object. Stack
; arguments, the return address and every other register stay as the caller made them.

MAIN_SLOTS  equ 144         ; fsslots.h
BASE_SLOTS  equ 17
CODE_BASE   equ 100h

extern conform_rec_simple : proc

.code

; Unwind data, so exceptions and stack walks pass through it. The epilog is the add and the jmp only.
conform_common proc frame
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
    call    conform_rec_simple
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
conform_common endp

THUNK macro prefix, n, code
prefix&n proc
    mov     r11d, code
    jmp     conform_common
prefix&n endp
endm

slot = 0
rept MAIN_SLOTS
    THUNK thunk_m_, %slot, %slot
    slot = slot + 1
endm

slot = 0
rept BASE_SLOTS
    THUNK thunk_b_, %slot, %(slot + CODE_BASE)
    slot = slot + 1
endm

TABLE_ENTRY macro prefix, n
    qword prefix&n
endm

.const
public conform_thunks_main
public conform_thunks_base

conform_thunks_main label qword
slot = 0
rept MAIN_SLOTS
    TABLE_ENTRY thunk_m_, %slot
    slot = slot + 1
endm

conform_thunks_base label qword
slot = 0
rept BASE_SLOTS
    TABLE_ENTRY thunk_b_, %slot
    slot = slot + 1
endm

end
