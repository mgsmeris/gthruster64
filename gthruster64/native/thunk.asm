; Transparent timing thunk for call sites inside lua_shared.dll.
;
; This LuaJIT build keeps values in volatile registers across calls to its own static
; functions, so a wrapper that follows the x64 ABI breaks it. These thunks change
; nothing the caller or callee can see: the target runs with the caller's exact
; registers and flags, and the caller gets back exactly what the target left.
;
; Per-site stub (generated at runtime near lua_shared):   push imm32 site ; jmp ThunkEntry
; ThunkEntry swaps the caller's return address for ThunkReturn (kept on a small shadow
; stack with the start TSC), then "returns" into the target. ThunkReturn reads the TSC,
; reports the duration with every volatile register saved, and returns to the caller.
; Only the game thread is timed; any other thread (or a full shadow stack) passes
; straight through. No unwind data: don't put this on calls that can throw.

EXTERN g_thunkTid:DWORD
EXTERN g_thunkTargets:QWORD
EXTERN g_shadowSp:QWORD
EXTERN g_shadow:QWORD
EXTERN GcRecordTsc:PROC         ; void GcRecordTsc(uint64_t site, uint64_t ticks)

ShadowMax EQU 64

.code

ThunkEntry PROC
    ; [rsp] = site, [rsp+8] = caller's return address
    push rax
    push rdx
    pushfq
    ; [rsp] flags, +8 rdx, +16 rax, +24 site, +32 return
    mov eax, dword ptr gs:[48h]         ; current thread id (TEB)
    cmp eax, g_thunkTid
    jne pass
    mov rax, g_shadowSp
    cmp rax, ShadowMax
    jae pass
    push rcx                            ; offsets below are +8 while rcx is pushed
    lea rdx, [rax+rax*2]
    shl rdx, 3                          ; idx * 24
    lea rcx, g_shadow
    add rdx, rcx                        ; shadow entry: {return, t0, site}
    mov rcx, [rsp+40]
    mov [rdx], rcx
    mov rcx, [rsp+32]
    mov [rdx+16], rcx
    inc rax
    mov g_shadowSp, rax
    lea rcx, ThunkReturn
    mov [rsp+40], rcx                   ; the target will return into ThunkReturn
    mov rcx, rdx
    rdtsc
    shl rdx, 32
    or rax, rdx
    mov [rcx+8], rax                    ; t0
    pop rcx
pass:
    mov rax, [rsp+24]                   ; site
    lea rdx, g_thunkTargets
    mov rax, [rdx+rax*8]
    mov [rsp+24], rax                   ; the site slot becomes the jump target
    popfq
    pop rdx
    pop rax
    ret                                 ; into the target; [rsp] = return address
ThunkEntry ENDP

ThunkReturn PROC
    lea rsp, [rsp-8]                    ; slot for the real return address (keeps flags)
    push rax
    push rdx
    pushfq
    push rcx
    push r8
    push r9
    push r10
    push r11
    sub rsp, 136                        ; 32 home space + 6 xmm (16-byte aligned for the call)
    movdqu [rsp+32], xmm0
    movdqu [rsp+48], xmm1
    movdqu [rsp+64], xmm2
    movdqu [rsp+80], xmm3
    movdqu [rsp+96], xmm4
    movdqu [rsp+112], xmm5
    rdtsc
    shl rdx, 32
    or rax, rdx                         ; t1
    mov rcx, g_shadowSp
    dec rcx
    mov g_shadowSp, rcx
    lea rdx, [rcx+rcx*2]
    shl rdx, 3
    lea rcx, g_shadow
    add rdx, rcx
    mov rcx, [rdx]
    mov [rsp+200], rcx                  ; real return address into the slot
    sub rax, [rdx+8]
    mov rcx, [rdx+16]                   ; site
    mov rdx, rax                        ; ticks
    call GcRecordTsc
    movdqu xmm0, [rsp+32]
    movdqu xmm1, [rsp+48]
    movdqu xmm2, [rsp+64]
    movdqu xmm3, [rsp+80]
    movdqu xmm4, [rsp+96]
    movdqu xmm5, [rsp+112]
    add rsp, 136
    pop r11
    pop r10
    pop r9
    pop r8
    pop rcx
    popfq
    pop rdx
    pop rax
    ret                                 ; to the original caller
ThunkReturn ENDP

; lua_pcall entry hook. lua_pcall's first instruction is replaced by a jump here (via a
; stub near lua_shared). Saves every volatile register and the flags, calls
; PcallPre(L) with the caller's rcx, restores everything and continues with the original
; first instruction (g_pcallTramp), so lua_pcall runs exactly as if never hooked.
EXTERN PcallPre:PROC            ; void PcallPre(lua_State* L)
EXTERN g_pcallTramp:QWORD

PcallEntry PROC
    ; rsp = 8 mod 16 here (we were reached by a jump from lua_pcall's first byte)
    push rax
    push rcx
    push rdx
    push r8
    push r9
    push r10
    push r11
    pushfq
    sub rsp, 136                        ; 32 home space + 6 xmm; rsp now 16-byte aligned
    movdqu [rsp+32], xmm0
    movdqu [rsp+48], xmm1
    movdqu [rsp+64], xmm2
    movdqu [rsp+80], xmm3
    movdqu [rsp+96], xmm4
    movdqu [rsp+112], xmm5
    call PcallPre                       ; rcx is still the caller's L
    movdqu xmm0, [rsp+32]
    movdqu xmm1, [rsp+48]
    movdqu xmm2, [rsp+64]
    movdqu xmm3, [rsp+80]
    movdqu xmm4, [rsp+96]
    movdqu xmm5, [rsp+112]
    add rsp, 136
    popfq
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdx
    pop rcx
    pop rax
    jmp qword ptr [g_pcallTramp]
PcallEntry ENDP

END
