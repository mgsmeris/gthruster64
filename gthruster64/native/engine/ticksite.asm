; A tick in front of a call the engine makes: the target runs with the caller's exact arguments.
;
; Per-site stub (engine/ticksite.h writes it near the module):  mov r11, <Site*>  /  jmp TickSiteEntry
; The stub is reached by a patched call, so [rsp] is the engine's return address and the stack arguments
; of the target follow it. TickSiteEntry saves the argument registers, calls Site.tick(Site*), restores
; them and jumps to the target, which returns straight to the engine.
;
; Site layout (ticksite::Site):  +0 tick function, +8 target (0: the object's virtual function), +16 the
; virtual function's offset in the vtable that rax points to. Only the game thread reaches a site.

.code

TickSiteEntry PROC FRAME
    sub rsp, 0B8h                   ; 8 mod 16 on entry, so 16-byte aligned after; 20h shadow, 6 integer slots, 6 xmm slots
    .allocstack 0B8h
    .endprolog
    mov [rsp+20h], rcx
    mov [rsp+28h], rdx
    mov [rsp+30h], r8
    mov [rsp+38h], r9
    mov [rsp+40h], rax              ; the vtable a virtual call goes through
    mov [rsp+48h], r11
    movaps xmmword ptr [rsp+50h], xmm0
    movaps xmmword ptr [rsp+60h], xmm1
    movaps xmmword ptr [rsp+70h], xmm2
    movaps xmmword ptr [rsp+80h], xmm3
    movaps xmmword ptr [rsp+90h], xmm4
    movaps xmmword ptr [rsp+0A0h], xmm5
    mov rcx, r11
    call qword ptr [r11]
    mov r11, [rsp+48h]
    mov r10, [r11+8]
    test r10, r10
    jnz forward
    mov r10, [rsp+40h]              ; virtual: the function is at [vtable + offset]
    movsxd r11, dword ptr [r11+16]
    mov r10, [r10+r11]
forward:
    mov rcx, [rsp+20h]
    mov rdx, [rsp+28h]
    mov r8, [rsp+30h]
    mov r9, [rsp+38h]
    mov rax, [rsp+40h]
    movaps xmm0, xmmword ptr [rsp+50h]
    movaps xmm1, xmmword ptr [rsp+60h]
    movaps xmm2, xmmword ptr [rsp+70h]
    movaps xmm3, xmmword ptr [rsp+80h]
    movaps xmm4, xmmword ptr [rsp+90h]
    movaps xmm5, xmmword ptr [rsp+0A0h]
    add rsp, 0B8h
    jmp r10
TickSiteEntry ENDP

END
