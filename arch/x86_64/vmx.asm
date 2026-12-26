; arch/x86_64/vmx.asm -- DDR-1249 9.3: into a guest on VT-x and back.
;
; int vmx_enter(uint64_t *gpr /* RDI */)
;
; Called with interrupts off, in VMX operation, with the guest's VMCS current and
; "clear". gpr is rax rcx rdx rbx rsp rbp rsi rdi r8..r15; rsp is in the VMCS.
; 0: the guest ran, or the processor refused its state (the exit reason says
; which); 1: the instruction failed and left an error number; 2: without one.
bits 64
default rel
section .text
global vmx_enter
vmx_enter:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    push rdi

    mov  eax, 0x6C14            ; HOST_RSP
    vmwrite rax, rsp
    mov  eax, 0x6C16            ; HOST_RIP
    lea  rcx, [.back]
    vmwrite rax, rcx

    mov  rax, [rdi]
    mov  rcx, [rdi + 8]
    mov  rdx, [rdi + 16]
    mov  rbx, [rdi + 24]
    mov  rbp, [rdi + 40]
    mov  rsi, [rdi + 48]
    mov  r8,  [rdi + 64]
    mov  r9,  [rdi + 72]
    mov  r10, [rdi + 80]
    mov  r11, [rdi + 88]
    mov  r12, [rdi + 96]
    mov  r13, [rdi + 104]
    mov  r14, [rdi + 112]
    mov  r15, [rdi + 120]
    mov  rdi, [rdi + 56]
    vmlaunch
    mov  eax, 2                 ; still here: ZF says there is an error number
    jnz  .done
    mov  eax, 1
    jmp  .done

.back:
    push rdi
    mov  rdi, [rsp + 8]
    mov  [rdi], rax
    mov  [rdi + 8], rcx
    mov  [rdi + 16], rdx
    mov  [rdi + 24], rbx
    mov  [rdi + 40], rbp
    mov  [rdi + 48], rsi
    pop  qword [rdi + 56]
    mov  [rdi + 64], r8
    mov  [rdi + 72], r9
    mov  [rdi + 80], r10
    mov  [rdi + 88], r11
    mov  [rdi + 96], r12
    mov  [rdi + 104], r13
    mov  [rdi + 112], r14
    mov  [rdi + 120], r15
    xor  eax, eax
.done:
    add  rsp, 8
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbp
    pop  rbx
    ret
