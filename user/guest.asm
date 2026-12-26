; user/guest.asm -- DDR-1249: the guest of gate smoke-guest. Loaded at 0x7C00 as
; a boot sector would be (it is longer than one), it goes from real mode to
; 64-bit mode and then does what its monitor, user/guesttest.c, asks for.
;
; Ports: 0x3F8 text out; 0xF2 a 32-bit result out; 0xF3 the next command in.
; Memory: 0x10000 page tables, 0x14000 IDT, 0x15000 the log of interrupts,
; 0x16000 scratch, stack below 0x20000. All of it starts out as zero.
bits 16
org 0x7C00

%define PML4    0x10000
%define IDT     0x14000
%define LOG     0x15000
%define SCRATCH 0x16000
%define STACK   0x20000
%define NEW_STACK 0x300800          ; in a page nobody has touched
%define PAT_AT  0x400000            ; 16 MiB of pattern
%define PAT_LEN 0x1000000
%define NEW_AT  0x1400000           ; 4 MiB never written
%define NEW_LEN 0x400000
%define BEYOND  0x1923450           ; the guest has 24 MiB
%define COMMANDS 13

start:
    jmp  near real
    align 4
    dd start64                      ; at 0x7C04: where a monitor starts it in 64-bit mode
real:
    cli
    xor  ax, ax
    mov  ds, ax
    mov  es, ax
    mov  ss, ax
    mov  sp, 0x7C00
    mov  si, hello16
    mov  dx, 0x3F8
.next:
    lodsb
    test al, al
    jz   .done
    out  dx, al
    jmp  .next
.done:
    lgdt [gdtr]
    mov  eax, cr0
    or   al, 1
    mov  cr0, eax
    jmp  dword 0x38:prot

bits 32
prot:
    mov  ax, 0x10
    mov  ds, ax
    mov  es, ax
    mov  ss, ax
    mov  esp, 0x7C00
    ; the first GiB, 2 MiB at a time, also for ring 3
    mov  dword [PML4], PML4 + 0x1007
    mov  dword [PML4 + 0x1000], PML4 + 0x2007
    mov  edi, PML4 + 0x2000
    mov  eax, 0x87
.pd:
    mov  [edi], eax
    add  eax, 0x200000
    add  edi, 8
    cmp  edi, PML4 + 0x3000
    jb   .pd
    mov  eax, cr4
    or   eax, 1 << 5 | 1 << 9 | 1 << 10     ; PAE, SSE
    mov  cr4, eax
    mov  eax, PML4
    mov  cr3, eax
    mov  ecx, 0xC0000080
    rdmsr
    or   eax, 1 << 8 | 1                    ; LME, SCE
    wrmsr
    mov  eax, cr0
    or   eax, 1 << 31 | 1 << 1              ; paging, MP
    mov  cr0, eax
    jmp  0x08:start64

bits 64
default abs
start64:
    lgdt [gdtr]
    mov  ax, 0x10
    mov  ds, ax
    mov  es, ax
    mov  ss, ax
    mov  esp, STACK
    ; the IDT: stub n is 16 bytes long
    mov  edi, IDT
    mov  eax, stubs
    mov  ecx, 256
.gate:
    mov  [rdi], ax
    mov  word [rdi + 2], 0x08
    mov  word [rdi + 4], 0x8E00
    mov  ebx, eax
    shr  ebx, 16
    mov  [rdi + 6], bx
    add  eax, 16
    add  edi, 16
    dec  ecx
    jnz  .gate
    lidt [idtr]
    ; a TSS, only for the stack of an exception in ring 3
    mov  dword [tss + 4], STACK - 0x1000
    mov  ax, 0x28
    ltr  ax
    ; SYSCALL
    mov  ecx, 0xC0000081
    xor  eax, eax
    mov  edx, 0x00100008
    wrmsr
    mov  ecx, 0xC0000082
    mov  eax, sysentry
    xor  edx, edx
    wrmsr
    mov  ecx, 0xC0000084
    mov  eax, 0x200
    wrmsr
    mov  esi, hello64
.next:
    lodsb
    test al, al
    jz   main
    mov  dx, 0x3F8
    out  dx, al
    jmp  .next

main:
    in   eax, 0xF3
    cmp  eax, COMMANDS
    jae  main
    call [table + rax * 8]
    jmp  main
table:
    dq main, ring3, irqs, tpr, pattern, fresh, beyond, spin, fpu, probe, upper, triple, protect

%macro REPORT 0
    out  0xF2, eax
%endmacro
; Which exception an instruction ends with, 0 for none.
%macro TRY 1+
    mov  dword [last], 0
    mov  dword [resume], %%after
    mov  [ksp], rsp
    %1
%%after:
    mov  dword [resume], 0
    mov  eax, [last]
    REPORT
%endmacro

ring3:
    mov  [ksp], rsp
    mov  ecx, user
    mov  r11d, 2
    o64 sysret
user:
    mov  eax, 0x1234
    syscall
user2:
    hlt                             ; not in ring 3
sysentry:
    mov  rsp, [ksp]
    REPORT
    mov  ecx, user2
    mov  r11d, 2
    mov  dword [last], 0
    mov  dword [resume], .back
    o64 sysret
.back:
    mov  dword [resume], 0
    mov  eax, [last]
    REPORT
    ret

; One interrupt waits while they are off, then it comes in on a new stack page;
; then HLT until there were 50.
irqs:
    REPORT                          ; the monitor sends the first one now
    mov  ecx, 200000
.off:
    dec  ecx
    jnz  .off
    mov  eax, [count]
    REPORT
    mov  rbp, rsp
    mov  esp, NEW_STACK
    sti
    nop
    nop
    cli
    mov  eax, [count]
    mov  rsp, rbp
    REPORT
.wait:
    cli
    cmp  dword [count], 50
    jae  .all
    sti
    hlt
    jmp  .wait
.all:
    mov  eax, [count]
    REPORT
    ret

; CR8 holds back what is not above it.
tpr:
    mov  eax, 6
    mov  cr8, rax
    REPORT                          ; the monitor sends one of class 5
    mov  ebx, [count]
    sti
    mov  ecx, 200000
.held:
    dec  ecx
    jnz  .held
    mov  eax, [count]
    sub  eax, ebx
    REPORT                          ; the monitor sets CR8 to 0 now
    nop
    nop
    cli
    mov  eax, [count]
    sub  eax, ebx
    REPORT
    ret

pattern:
    mov  edi, PAT_AT
    mov  rbx, 0x9E3779B97F4A7C15
    mov  rax, rdi
    imul rax, rbx
    mov  ecx, PAT_LEN / 8
.next:
    mov  [rdi], rax
    add  rax, rbx
    add  rdi, 8
    dec  ecx
    jnz  .next
    mov  eax, 1
    REPORT
    ret

fresh:
    mov  esi, NEW_AT
    mov  ecx, NEW_LEN / 8
    xor  eax, eax
.next:
    or   rax, [rsi]
    add  rsi, 8
    dec  ecx
    jnz  .next
    test rax, rax
    setnz al
    movzx eax, al
    REPORT
    ret

beyond:
    mov  eax, [BEYOND]
    REPORT
    ret

spin:
    cli
    jmp  $

; Own values in every register, 40 exits, and they are still there.
fpu:
    mov  edi, SCRATCH
    mov  eax, 0x5EED1234
    mov  ecx, 64
.fill:
    imul eax, eax, 1103515245
    add  eax, 12345
    mov  [rdi], eax
    add  edi, 4
    dec  ecx
    jnz  .fill
%assign n 0
%rep 16
    movdqu xmm %+ n, [SCRATCH + n * 16]
%assign n n + 1
%endrep
    fninit
    fldpi
    fld1
    mov  ecx, 40
.exit:
    out  0x80, al
    dec  ecx
    jnz  .exit
%assign n 0
%rep 16
    movdqu [SCRATCH + 0x100 + n * 16], xmm %+ n
%assign n n + 1
%endrep
    fistp dword [SCRATCH + 0x200]
    fistp dword [SCRATCH + 0x204]
    mov  esi, SCRATCH
    mov  edi, SCRATCH + 0x100
    mov  ecx, 64
    xor  eax, eax
.cmp:
    mov  ebx, [rsi]
    xor  ebx, [rdi]
    or   eax, ebx
    add  esi, 4
    add  edi, 4
    dec  ecx
    jnz  .cmp
    REPORT
    mov  eax, [SCRATCH + 0x200]
    shl  eax, 8
    or   eax, [SCRATCH + 0x204]
    REPORT
    ret

probe:
    mov  ecx, 0xC0010117            ; where the host's state is
    TRY  rdmsr
    mov  ecx, 0x1B
    xor  eax, eax
    xor  edx, edx
    TRY  wrmsr
    mov  ecx, 0xC0000080            ; EFER with SVME
    mov  eax, 0x1501
    TRY  wrmsr
    mov  ecx, 0xC0000100            ; an FS base that is no address
    mov  edx, 0x00800000
    TRY  wrmsr
    mov  eax, SCRATCH
    TRY  vmrun
    mov  eax, SCRATCH
    TRY  vmload
    mov  eax, SCRATCH
    TRY  vmsave
    TRY  vmmcall
    TRY  stgi
    TRY  clgi
    xor  eax, eax
    TRY  skinit
    xor  eax, eax
    xor  ecx, ecx
    TRY  invlpga
    xor  eax, eax
    xor  ecx, ecx
    xor  edx, edx
    TRY  monitor
    xor  eax, eax
    xor  ecx, ecx
    TRY  mwait
    TRY  rdtscp
    mov  ecx, 0
    TRY  rdpmc
    TRY  rsm
    TRY  wbinvd
    mov  ecx, 0xC0000080
    rdmsr
    REPORT
    ; an MSR of its own keeps what was written
    mov  ecx, 0xC0000102
    mov  eax, 0x12345678
    xor  edx, edx
    wrmsr
    xor  eax, eax
    rdmsr
    REPORT
    mov  eax, 1
    xor  ecx, ecx
    cpuid
    mov  esi, edx
    mov  eax, ecx                   ; hypervisor; XSAVE, OSXSAVE, AVX, MONITOR, VMX, x2APIC
    and  eax, 1 << 31 | 7 << 26 | 1 << 3 | 1 << 5 | 1 << 21
    REPORT
    mov  eax, esi
    and  eax, 1 << 7 | 1 << 9 | 1 << 12 | 1 << 14
    REPORT
    mov  eax, 0x80000001
    cpuid
    mov  eax, ecx
    and  eax, 1 << 2                ; SVM
    REPORT
    mov  eax, 0x40000000
    cpuid
    mov  eax, ebx
    REPORT
    ret

; With the host using XSAVE: what the guest gets when it turns it on.
upper:
    mov  dword [last], 0
    mov  dword [resume], .none      ; VT-x: a #GP, since CPUID shows no XSAVE
    mov  [ksp], rsp
    mov  rax, cr4
    or   eax, 1 << 18
    mov  cr4, rax
    mov  dword [resume], 0
    xor  ecx, ecx
    xgetbv
    REPORT
    TRY  vextractf128 xmm1, ymm0, 1
    mov  ecx, 0
    mov  eax, 7
    xor  edx, edx
    TRY  xsetbv
    mov  rax, cr4
    and  eax, ~(1 << 18)
    mov  cr4, rax
    ret
.none:
    mov  dword [resume], 0
    mov  eax, [last]
    REPORT
    ret

triple:
    lidt [none]
    int3

protect:
    mov  rax, cr0
    or   eax, 1 << 16               ; WP
    mov  cr0, rax
    ret

align 16
stubs:
%assign n 0
%rep 256
    align 16
%if n = 8 || (n >= 10 && n <= 14) || n = 17 || n = 21 || n = 29 || n = 30
%else
    push byte 0
%endif
    push dword n
    jmp  near trap
%assign n n + 1
%endrep

trap:                               ; vector, code, rip, cs, rflags, rsp, ss
    push rax
    push rcx
    mov  eax, [rsp + 16]
    cmp  eax, 32
    jb   .exception
    mov  ecx, [count]
    and  ecx, 1023
    mov  [LOG + rcx], al
    inc  dword [count]
.out:
    pop  rcx
    pop  rax
    add  rsp, 16
    iretq
.exception:
    mov  [last], eax
    mov  ecx, [resume]
    test ecx, ecx
    jz   .lost
    mov  [rsp + 32], rcx
    mov  qword [rsp + 40], 0x08
    mov  qword [rsp + 64], 0x10
    mov  rcx, [ksp]
    mov  [rsp + 56], rcx
    jmp  .out
.lost:
    or   eax, 0xDEAD0000
    REPORT
    cli
    hlt
    jmp  .lost

align 16
gdt:
    dq 0
    dq 0x00AF9A000000FFFF           ; 08 code, 64 bit
    dq 0x00CF92000000FFFF           ; 10 data
    dq 0x00CFF2000000FFFF           ; 18 data, ring 3
    dq 0x00AFFA000000FFFF           ; 20 code, ring 3
    dw 103, tss_low                 ; 28 TSS
    db tss_mid, 0x89, 0, 0
    dq 0
    dq 0x00CF9A000000FFFF           ; 38 code, 32 bit
gdtr:
    dw gdtr - gdt - 1
    dq gdt
idtr:
    dw 4095
    dq IDT
none:
    dw 0
    dq 0
last:   dd 0
resume: dd 0
count:  dd 0
ksp:    dq 0
align 16
tss:
    times 104 db 0
hello16: db "guest: real mode", 13, 10, 0
hello64: db "guest: 64-bit mode", 13, 10, 0
tss_low equ 0x7C00 + ((tss - $$) & 0xFFFF)
tss_mid equ 0
