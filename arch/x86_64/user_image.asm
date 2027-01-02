; arch/x86_64/user_image.asm — embed the built ring-3 ELF into the kernel image.
; The product's programs and hello; the test programs are in the probe pack (DDR-1215).
; ============================================================================
; The Phase 5a gate loads the user program *from SFS*: the kernel writes these
; embedded bytes to a freshly formatted SFS volume, then reads them back and
; runs them through the ELF loader. This file is the bootstrap source of those
; bytes (there is no host mkfs.sfs yet). incbin pulls in build/hello.elf, which
; the Makefile links before assembling this unit.
; ============================================================================

BITS 64

section .rodata
global hello_elf
global hello_elf_end
hello_elf:
    incbin "build/hello.elf"
hello_elf_end:

; 5d: pradyos-init (PID 1), a musl C program. Reaps children; forks one that
; exits 42. Prints "PRADYOS_INIT_OK ..." then "init: reaped PID=N exit=42".
global init_elf
global init_elf_end
init_elf:
    incbin "build/init.elf"
init_elf_end:

; 5e: PRISM shell (musl C). The kernel writes it to SFS and loads it as init's
; child (execve-from-FAT32 of a large image is deferred — see ADR-024 §D5).
global prism_elf
global prism_elf_end
prism_elf:
    incbin "build/prism.elf"
prism_elf_end:

; L6: AETHER daemon (PID-2, CAP_SOVEREIGN). Kernel writes it to SFS + loads it as
; init's child, like PRISM; it owns the global mode + approve authority.
global aether_daemon_elf
global aether_daemon_elf_end
aether_daemon_elf:
    incbin "build/aether_daemon.elf"
aether_daemon_elf_end:

; DDR-1247: the print service (CAP_NET, not sovereign).
global printd_elf
global printd_elf_end
printd_elf:
    incbin "build/printd.elf"
printd_elf_end:

; L6: AETHER agent template (CAP_AGENT). Loaded on demand by SYS_SPAWN_AGENT from
; these embedded bytes (elf_load) — the SFS mount is gone by scheduler time.
global agent_base_elf
global agent_base_elf_end
agent_base_elf:
    incbin "build/agent_base.elf"
agent_base_elf_end:

; L7 (DDR-704): in-house sovereign-desktop compositor. Renders over the FB +
; reacts to the keyboard; spawned with CAP_SOVEREIGN so it can flip the mode.
global compositor_elf
global compositor_elf_end
compositor_elf:
    incbin "build/compositor.elf"
compositor_elf_end:
