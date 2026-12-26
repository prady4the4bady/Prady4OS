; arch/x86_64/svm.asm -- DDR-1249 section 4: into a guest and back.
;
; void svm_enter(uint64_t vmcb /* RDI */, uint64_t *gpr /* RSI */, uint64_t host /* RDX */)
;
; Called with interrupts off, returns with interrupts off. vmcb and host are
; physical addresses. gpr is rax rcx rdx rbx rsp rbp rsi rdi r8..r15; the
; processor itself keeps rax and rsp in the VMCB.
;
; Between the two VMLOADs of the host's state %gs is the guest's: nothing here
; may touch it. GIF is clear, so not even an NMI comes in between.
bits 64
default rel
section .text
global svm_enter
svm_enter:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    push rdx                    ; [rsp + 16]
    push rsi                    ; [rsp + 8]
    push rdi                    ; [rsp]

    clgi
    sti                         ; held back by GIF; lets an interrupt end the guest's turn
    mov  rax, rdx
    vmsave
    mov  rax, rdi
    vmload

    mov  rcx, [rsi + 8]
    mov  rdx, [rsi + 16]
    mov  rbx, [rsi + 24]
    mov  rbp, [rsi + 40]
    mov  rdi, [rsi + 56]
    mov  r8,  [rsi + 64]
    mov  r9,  [rsi + 72]
    mov  r10, [rsi + 80]
    mov  r11, [rsi + 88]
    mov  r12, [rsi + 96]
    mov  r13, [rsi + 104]
    mov  r14, [rsi + 112]
    mov  r15, [rsi + 120]
    mov  rsi, [rsi + 48]
    vmrun
    vmsave                      ; rax is the VMCB again

    mov  rax, [rsp + 8]
    mov  [rax + 8], rcx
    mov  [rax + 16], rdx
    mov  [rax + 24], rbx
    mov  [rax + 40], rbp
    mov  [rax + 48], rsi
    mov  [rax + 56], rdi
    mov  [rax + 64], r8
    mov  [rax + 72], r9
    mov  [rax + 80], r10
    mov  [rax + 88], r11
    mov  [rax + 96], r12
    mov  [rax + 104], r13
    mov  [rax + 112], r14
    mov  [rax + 120], r15
    mov  rax, [rsp + 16]
    vmload

    cli
    stgi
    add  rsp, 24
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbp
    pop  rbx
    ret
