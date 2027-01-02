# PRADYOS top-level Makefile — Phase 0 (toolchain + skeleton).
# Real kernel/boot targets arrive in later phases. For now this only proves
# the toolchain is sound and wires the QEMU smoke test.

include tools/build/toolchain.mk

# DDR-1179 A4.9: a recipe that fails after writing its target removes it, so
# a re-run rebuilds instead of packaging a kernel.bin whose later checks (the
# slid relink, the size gate, the chunk-count and __bss_end checks) never ran.
.DELETE_ON_ERROR:

BUILD_DIR := build/toolchain
TC_DIR    := tests/toolchain
RUST_LIB  := $(TC_DIR)/hello_rs/target/$(RUST_TARGET)/release/libhello_rs.a

# Phase 1 — PRADYOS-BOOT (two-stage: MBR loader + protected-mode stage 2)
STAGE1_SRC := boot/mbr/boot.asm
STAGE2_SRC := boot/stage2/stage2.asm
STAGE1_BIN := build/stage1.bin
STAGE2_BIN := build/stage2.bin
# Defined HERE, not beside its rule: $(KERNEL_BIN) needs it as a prerequisite
# (install_blobs.asm incbins it, DDR-1143), and make expands a prerequisite
# list when the rule is read. Defined later it expanded EMPTY, so a clean CI
# checkout linked the kernel before BOOTX64.EFI existed.
UEFI_EFI   := build/BOOTX64.EFI
IMG        := build/pradyos.img

# Phase 2a — NEXUS kernel (flat binary loaded at 0x10000; see ADR-005)
KERNEL_ASMS := arch/x86_64/boot.asm arch/x86_64/cpu.asm arch/x86_64/isr.asm arch/x86_64/fast_memcpy.asm arch/x86_64/uaccess_copy.asm arch/x86_64/fast_memset.asm arch/x86_64/ipc_copy.asm \
               arch/x86_64/context.asm arch/x86_64/syscall_entry.asm \
               arch/x86_64/usermode.asm arch/x86_64/user_image.asm arch/x86_64/install_blobs.asm \
               arch/x86_64/ap_boot.asm arch/x86_64/cpu_ctx.asm arch/x86_64/svm.asm arch/x86_64/vmx.asm
# Freestanding ring-3 test programs (Phase 5a): each linked as its own static
# ELF and embedded into the kernel via arch/x86_64/user_image.asm (incbin).
# hello prints from ring 3; wxviol is the W^X negative regression.
USER_SRC     := user/hello.asm
USER_WX_SRC  := user/wxviol.asm
USER_SYS_SRC := user/systest.asm
USER_EXEC_SRC := user/exectest.asm
USER_TLS_SRC := user/tlstest.asm
USER_FPU_SRC := user/fputest.asm
USER_LD      := user/user.ld
USER_ELF     := build/hello.elf
USER_WX_ELF  := build/wxviol.elf
USER_SYS_ELF := build/systest.elf
USER_EXEC_ELF := build/exectest.elf
USER_TLS_ELF := build/tlstest.elf
USER_FPU_ELF := build/fputest.elf

# PROC-D: the minimal musl libc subset (ADR-023). Built by tools/build_musl.sh
# from the pinned third_party/musl submodule + our overlay, into build/ (git-
# ignored). crt1.o is produced as a side-effect of the same script run.
# DDR-1224: marks every attached disk as a test fixture that boot may write.
# Every direct QEMU run below that attaches disks passes it, as boot_test.sh does.
# DDR-1215 A8.5: and hands over the pack with the test programs of every boot.
TESTPACK  := -fw_cfg name=opt/org.pradyos/probepack,file=build/probes.pack
TESTDISKS := -fw_cfg name=opt/org.pradyos/testdisks,string=1 $(TESTPACK)

MUSL_DIR  := third_party/musl
MUSL_OVL  := third_party/musl-overlay
MUSL_LIB  := build/musl/lib/libc.a
MUSL_CRT  := build/musl/lib/crt1.o

# PROC-D step 3: the first ring-3 C program, linked against the musl subset.
USER_CMUSL_SRC := user/cmusl.c
USER_CMUSL_ELF := build/cmusl.elf
USER_INIT_SRC  := user/init.c          # 5d: pradyos-init (PID 1), musl C program
USER_INIT_ELF  := build/init.elf
USER_PRISM_SRC := user/prism.c         # 5e: PRISM shell — placed on FAT32, init execve's it
USER_PRISM_ELF := build/prism.elf
USER_AETHERD_SRC := user/aether_daemon.c  # L6: AETHER daemon (PID-2, CAP_SOVEREIGN)
USER_AETHERD_ELF := build/aether_daemon.elf
USER_PRINTD_ELF  := build/printd.elf   # DDR-1247: the print service
USER_VMM_ELF     := build/vmm.elf      # DDR-1249: runs guests, on the FAT root
USER_QSIM_ELF    := build/qsim.elf     # DDR-1257: quantum circuits, simulated; on the FAT root
USER_AGENT_SRC   := user/agent_base.c     # L6: AETHER agent template (CAP_AGENT)
USER_AGENT_ELF   := build/agent_base.elf
USER_AGENT_DEFS  ?=                       # extra -D for the agent (live mode sets AETHER_TEST_MODE=0)
USER_INPUT_SRC   := user/inputtest.c      # L7: ring-3 keyboard input reader (DDR-703)
USER_INPUT_ELF   := build/inputtest.elf
USER_COMP_SRC    := user/compositor.c     # L7: in-house sovereign-desktop compositor (DDR-704)
USER_COMP_ELF    := build/compositor.elf
USER_SURF_SRC    := user/surfacetest.c    # L7: per-client surface test window (DDR-706)
USER_SURF_ELF    := build/surfacetest.elf
USER_TERM_SRC    := user/term.c           # L7: PRISM terminal window (DDR-1027)
USER_TERM_ELF    := build/term.elf
USER_SURFDESTROY_SRC := user/surfdestroytest.c  # L7: surface lifecycle/destroy test (DDR-729)
USER_SURFDESTROY_ELF := build/surfdestroytest.elf
USER_AGENTMETRICS_SRC := user/agentmetricstest.c  # L7: per-agent live metrics probe (DDR-730)
USER_AGENTMETRICS_ELF := build/agentmetricstest.elf
USER_CAPNET_SRC := user/capnettest.c      # L6/7: CAP_NET socket-authority probe (DDR-731)
USER_CAPNET_ELF := build/capnettest.elf
USER_ROOTMNT_SRC := user/rootmounttest.c  # fs: per-process root-mount probe (DDR-739)
USER_ROOTMNT_ELF := build/rootmounttest.elf
USER_FSRM_SRC := user/fsrmtest.c          # fs: ring-3 file lifecycle probe (DDR-744)
USER_FSRM_ELF := build/fsrmtest.elf
USER_FAT32MC_SRC := user/fat32mctest.c    # DDR-973: FAT32 multi-cluster read regression probe
USER_FAT32MC_ELF := build/fat32mctest.elf
USER_NETHAMMER_SRC := user/nethammer.c    # DDR-990: two-CPU connect/close hammer
USER_NETHAMMER_ELF := build/nethammer.elf
USER_MODKEYS_SRC := user/modkeystest.c     # DDR-991: modifier / extended-key probe
USER_MODKEYS_ELF := build/modkeystest.elf
USER_STACKD_SRC := user/stackdemand.c     # ADR-038: demand-paged stack probe
USER_STACKD_ELF := build/stackdemand.elf
USER_FTRUNC_SRC := user/ftrunctest.c      # fs: ring-3 ftruncate probe (DDR-866)
USER_FTRUNC_ELF := build/ftrunctest.elf
USER_QUEUE_SRC := user/queuetest.c        # DDR-1253: the action queue with 4 CPUs
USER_QUEUE_ELF := build/queuetest.elf
USER_RENAME_SRC := user/renametest.c      # fs: SYS_RENAME on SFS (DDR-956/962)
USER_RENAME_ELF := build/renametest.elf
USER_BENCH_SRC  := user/benchtest.c       # perf: RDTSC path benchmark (DDR-870)
USER_BENCH_ELF  := build/benchtest.elf
USER_SYSINFO_SRC := user/sysinfotest.c    # sys: SYS_SYSINFO introspection probe (DDR-748)
USER_SYSINFO_ELF := build/sysinfotest.elf
USER_TIME_SRC := user/timetest.c          # sys: SYS_TIME wall-clock probe (DDR-749)
USER_TIME_ELF := build/timetest.elf
USER_DMESG_SRC := user/dmesgtest.c        # sys: SYS_DMESG kernel-log probe (DDR-750)
USER_DMESG_ELF := build/dmesgtest.elf
USER_KILL_SRC := user/killtest.c          # proc: SYS_KILL fork/kill/reap probe (DDR-755)
USER_KILL_ELF := build/killtest.elf
USER_SETNAME_SRC := user/setnametest.c    # proc: SYS_SETNAME self-rename probe (DDR-756)
USER_SETNAME_ELF := build/setnametest.elf
USER_FUZZ_SRC := user/syscallfuzz.c       # sec: hostile-syscall fuzz probe (DDR-758)
USER_FUZZ_ELF := build/syscallfuzz.elf
USER_EGAUD_SRC := user/egressaudittest.c  # DDR-801: per-destination egress audit
USER_EGAUD_ELF := build/egressaudittest.elf
USER_HKDF_SRC := user/hkdftest.c         # DDR-818: HKDF RFC 5869 vectors
USER_HKDF_ELF := build/hkdftest.elf
USER_X25519_SRC := user/x25519test.c     # DDR-820: X25519 RFC 7748 vectors
USER_X25519_ELF := build/x25519test.elf
USER_SHA512_SRC := user/sha512test.c     # DDR-821: SHA-512 FIPS 180-4 vectors
USER_SHA512_ELF := build/sha512test.elf
USER_AEAD_SRC := user/aeadtest.c         # DDR-819: ChaCha20-Poly1305 RFC 8439 vectors
USER_AEAD_ELF := build/aeadtest.elf
USER_ED25519_SRC := user/ed25519test.c   # DDR-821: Ed25519 RFC 8032 vectors
USER_ED25519_ELF := build/ed25519test.elf
USER_ACC_SRC := user/acctest.c           # DDR-813: ACC envelope gate
USER_ACC_ELF := build/acctest.elf
USER_AGS_SRC := user/agstest.c           # DDR-814: AGS goal-signing gate
USER_AGS_ELF := build/agstest.elf
USER_ACCROT_SRC := user/accrottest.c     # DDR-815: ACC rotation gate
USER_ACCROT_ELF := build/accrottest.elf
USER_VAULT_SRC := user/vaulttest.c       # DDR-834: credential vault gate
USER_VAULT_ELF := build/vaulttest.elf
USER_AMEM_SRC := user/agentmemtest.c     # DDR-836: agent memory gate
USER_AMEM_ELF := build/agentmemtest.elf
USER_CKPT_SRC := user/ckpttest.c         # DDR-837: checkpoint/resume gate
USER_CKPT_ELF := build/ckpttest.elf
USER_KILLAGENT_SRC := user/killagenttest.c  # DDR-1159: SYS_KILL_AGENT gate (Fix 3)
USER_KILLAGENT_ELF := build/killagenttest.elf
USER_SDEP_SRC := user/spawndepthtest.c   # DDR-838: spawn-depth cap gate
USER_SDEP_ELF := build/spawndepthtest.elf
USER_DAG_SRC := user/actiondagtest.c     # DDR-839: DAG action queue gate
USER_DAG_ELF := build/actiondagtest.elf
USER_AREAD_SRC := user/actionreadtest.c  # DDR-1015: Section 3C ACTION_READ_FILE
USER_AREAD_ELF := build/actionreadtest.elf
USER_ADEL_SRC := user/actiondeltest.c    # DDR-1016: Section 3C ACTION_DELETE_FILE
USER_ADEL_ELF := build/actiondeltest.elf
USER_MPROT_SRC := user/mprotecttest.c    # DDR-1031: SYS_MPROTECT (NSI 97)
USER_KILLB_SRC := user/killblocktest.c   # DDR-1090: SIGKILL vs an unbounded kernel wait
USER_KILLB_ELF := build/killblocktest.elf
USER_SIGSEM_SRC := user/sigsemtest.c   # DDR-1174: POSIX signal semantics (C1.1)
USER_SIGSEM_ELF := build/sigsemtest.elf
USER_SHM_SRC := user/shmtest.c         # DDR-1178: anonymous MAP_SHARED across fork (C1.3)
USER_SHM_ELF := build/shmtest.elf
USER_THR_SRC := user/threadtest.c      # DDR-1181: threads sharing one address space (C1.4 P1)
USER_THR_ELF := build/threadtest.elf
USER_PTHR_SRC := user/pthrtest.c       # DDR-1197: pthr.h arms, linked into threadtest.elf
USER_SCHED_SRC := user/schedtest.c     # DDR-1188: scheduler classes, smoke-schedclass (C1.5)
USER_SCHED_ELF := build/schedtest.elf
USER_SCHEDAGT_SRC := user/schedagt.c   # DDR-1188 A4: arm H's agent copy (is_agent, no RES_SCHED)
USER_SCHEDAGT_ELF := build/schedagt.elf
USER_ACCM_SRC := user/accmodetest.c    # DDR-1182: fd access mode enforced
USER_ACCM_ELF := build/accmodetest.elf
USER_DISK_SRC  := user/disktest.c        # DDR-1143 sec.10.8: SYS_DISK_LIST probe
USER_DISK_ELF  := build/disktest.elf
USER_DOMCAP_SRC := user/domcaptest.c     # DDR-1149: domain capabilities at submission
USER_DOMCAP_ELF := build/domcaptest.elf
USER_LEDGER_SRC := user/ledgertest.c     # DDR-1150: SYS_LEDGER (audit-head signing)
USER_LEDGER_ELF := build/ledgertest.elf
USER_SWAP_SRC   := user/swaptest.c       # DDR-1190 A1.11: SYS_SWAP_PROBE (C2.1 P1a)
USER_SWAP_ELF   := build/swaptest.elf
USER_MEM_SRC    := user/memtest.c        # DDR-1190 A2: reclaim under pressure (C2.1 P1b)
USER_MEM_ELF    := build/memtest.elf
USER_PC_SRC     := user/pcachetest.c     # DDR-1190 A3: the page cache (C2.1 P2)
USER_PC_ELF     := build/pcachetest.elf
USER_VFS_SRC    := user/vfstest.c        # DDR-1213 P1: open file descriptions (C2.2)
USER_VFS_ELF    := build/vfstest.elf
USER_MPROT_ELF := build/mprotecttest.elf
USER_SLOW_SRC  := user/slowtest.c        # DDR-1068: still running when `wait` runs
USER_SLOW_ELF  := build/slowtest.elf
USER_ARGT_SRC  := user/argtest.asm       # DDR-1032: execve argv/envp receiver
USER_ARGT_ELF  := build/argtest.elf
USER_ARGV_SRC  := user/argvtest.c        # DDR-1032: execve argv/envp launcher
USER_ARGV_ELF  := build/argvtest.elf
USER_ARGP_SRC  := user/argpar.c          # DDR-1229: execve on several CPUs at once
USER_ARGP_ELF  := build/argpar.elf
USER_ARGPSO_ELF := build/argparso.elf
USER_FPUST_SRC := user/fpustate.c        # DDR-1250: FPU state on every CPU and at every start
USER_FPUST_ELF := build/fpustate.elf
USER_DYN_SRC   := user/dyntest.c         # DDR-1189 A1 (C1.6 P1): user ASLR probe
USER_DYN_ELF   := build/dyntest.elf
# DDR-1189 A2 (C1.6 P2): a static PIE and the two images P2 must refuse. On
# the FAT image only (execve'd by dyntest), not embedded in kernel.bin.
USER_PIE_SRC   := user/dynpie.c
USER_PIE_ELF   := build/dynpie.elf
USER_PBAD_SRC  := user/dynpbad.c
USER_PINT_ELF  := build/dynpint.elf
USER_PTXT_ELF  := build/dynptxt.elf
# DDR-1189 A3 P3a-3 (arm D0): a freestanding interpreter, the program it runs,
# and an image whose interpreter has a PT_INTERP of its own.
USER_LDT_SRC   := user/ldtest.c
USER_LDT_ELF   := build/ldtest.elf
USER_D0_ELF    := build/dynd0.elf
USER_PII_ELF   := build/dynpii.elf
USER_IPC_SRC   := user/ipctest.c         # DDR-1033: ring-3 IPC door (NSI 98/99)
USER_IPC_ELF   := build/ipctest.elf
USER_EXP_SRC   := user/exptest.c         # DDR-1034: bounded experiment executor
USER_EXP_ELF   := build/exptest.elf
USER_POLL_SRC  := user/polltest.c        # DDR-1037: POSIX poll() (NSI 102)
USER_POLL_ELF  := build/polltest.elf
USER_ASPW_SRC := user/actionspawntest.c  # DDR-1017: Section 3C ACTION_SPAWN_PROCESS
USER_ASPW_ELF := build/actionspawntest.elf
USER_AQRY_SRC := user/actionquerytest.c  # DDR-1018: Section 3C ACTION_QUERY_MEMORY
USER_AQRY_ELF := build/actionquerytest.elf
USER_AHYP_SRC := user/actionhypotest.c   # DDR-1020: 3C HYPOTHESIS + EVOLVE_GENOME
USER_AHYP_ELF := build/actionhypotest.elf
USER_AEXP_SRC := user/actionexptest.c    # DDR-1083: 3C RUN_EXPERIMENT end to end
USER_AEXP_ELF := build/actionexptest.elf
USER_AIPC_SRC := user/actionipctest.c    # DDR-1084: 3C SEND_IPC end to end
USER_AIPC_ELF := build/actionipctest.elf
USER_CRW_SRC := user/coderewritetest.c   # DDR-842: code-rewrite approval gate
USER_CRW_ELF := build/coderewritetest.elf
USER_ACH_SRC := user/auditchaintest.c    # DDR-842: audit chain gate
USER_ACH_ELF := build/auditchaintest.elf
USER_INV_SRC := user/invarianttest.c     # DDR-844: S1-S8 attack gate
USER_INV_ELF := build/invarianttest.elf
USER_LOCKBOX_SRC := user/lockboxtest.c   # DDR-812: metric lockbox read/verify
USER_LOCKBOX_ELF := build/lockboxtest.elf
USER_SHA256_SRC := user/sha256test.c     # DDR-811: SHA-256 NIST vector probe
USER_SHA256_ELF := build/sha256test.elf
USER_SHAKE_SRC  := user/shaketest.c      # DDR-1052: FIPS 202 SHA-3/SHAKE KAT probe
USER_SHAKE_ELF  := build/shaketest.elf
USER_MLDSA_SRC  := user/mldsatest.c      # DDR-1054: FIPS 204 ML-DSA-44 keyGen KAT probe
USER_MLDSA_ELF  := build/mldsatest.elf
USER_E4W_SRC    := user/e4wtest.c        # DDR-1218: ext4 journaled write (built 5x, -DE4W_PHASE)
USER_E4W1_ELF   := build/e4wtest1.elf
USER_E4W2_ELF   := build/e4wtest2.elf
USER_E4W3_ELF   := build/e4wtest3.elf    # DDR-1218 A7: boot 5's crashed allocation
USER_E4W4_ELF   := build/e4wtest4.elf    # DDR-1218 A8: boot 7's crashed held unlink
USER_TRIM_SRC   := user/trimtest.c       # DDR-1219 P1: TRIM on /persist (built 2x, -DTRIM_PHASE)
USER_TRIM1_ELF  := build/trimtest1.elf
USER_TRIM2_ELF  := build/trimtest2.elf
USER_AUD_SRC    := user/audittest.c      # DDR-1221 P1: the durable audit log (built 2x, -DAUDIT_PHASE)
USER_AUD1_ELF   := build/audittest1.elf
USER_AUD2_ELF   := build/audittest2.elf
USER_SNAP_SRC   := user/snaptest.c       # DDR-1219 P3: snapshots on /persist (built 2x, -DSNAP_PHASE)
USER_SNAP1_ELF  := build/snaptest1.elf
USER_SNAP2_ELF  := build/snaptest2.elf
USER_DMNT_SRC   := user/dmnttest.c       # DDR-1223: one context per disk
USER_DMNT_ELF   := build/dmnttest.elf
USER_COWP_SRC   := user/cowpagetest.c    # DDR-1228: pages still shared after fork
USER_COWP_ELF   := build/cowpagetest.elf
USER_PIPE_SRC   := user/pipetest.c       # DDR-1255: a pipe between processors
USER_PIPE_ELF   := build/pipetest.elf
USER_CONW_SRC   := user/conwritetest.c   # DDR-1265: a long write to the console
USER_CONW_ELF   := build/conwritetest.elf
USER_LONG_SRC   := user/longcall.c   # DDR-1267: long system calls give up the processor
USER_LONG_ELF   := build/longcall.elf
USER_KWAIT_SRC  := user/killwait.c   # DDR-1269: SIGKILL ends a thread that waits in the kernel
USER_KWAIT_ELF  := build/killwait.elf
USER_PIPE_SRC   := user/pipetest.c       # DDR-1255: a pipe between processors
USER_PIPE_ELF   := build/pipetest.elf
USER_E4W5_ELF   := build/e4wtest5.elf    # DDR-1218 A12: boot 9's checksum faults
USER_DAC_SRC    := user/dactest.c        # DDR-1222 P1: credentials and access checks
USER_DAC_ELF    := build/dactest.elf
USER_SCF_SRC    := user/scftest.c        # DDR-1225 P1: the system call filter
USER_SCF_ELF    := build/scftest.elf
USER_NS_SRC     := user/nstest.c         # DDR-1225 P2a: process namespaces
USER_NS_ELF     := build/nstest.elf
USER_HOST_SRC   := user/hosttest.c       # DDR-1225 P2b: the hostname
USER_HOST_ELF   := build/hosttest.elf
USER_MNT_SRC    := user/mnttest.c        # DDR-1225 P3: the mount namespace
USER_MNT_ELF    := build/mnttest.elf
USER_NETNS_SRC  := user/netnstest.c      # DDR-1225 P4a: the network namespace
USER_NETNS_ELF  := build/netnstest.elf
USER_USERNS_SRC := user/usernstest.c     # DDR-1225 P4b: user ids
USER_USERNS_ELF := build/usernstest.elf
USER_RGROUP_SRC := user/rgrouptest.c     # DDR-1225 P5a: resource groups
USER_RGROUP_ELF := build/rgrouptest.elf
USER_ML_SRC     := user/memlimittest.c   # DDR-1225 P5b: a group's memory limit
USER_ML_ELF     := build/memlimittest.elf
USER_SSPT_SRC   := user/ssptest.c        # DDR-1232 P3: canaries in programs
USER_SSPT_ELF   := build/ssptest.elf
USER_ARGON2_SRC := user/argon2test.c     # DDR-1234: BLAKE2b and Argon2id
USER_ARGON2_ELF := build/argon2test.elf
USER_PTR_SRC    := user/ptrtest.c        # DDR-1235 P3: what a program sees of the pointer
USER_PTR_ELF    := build/ptrtest.elf
USER_USBFAT_SRC := user/usbfattest.c     # DDR-1235 P6: files on a USB stick
USER_USBFAT_ELF := build/usbfattest.elf
USER_NET6_SRC   := user/net6test.c       # DDR-1239 P3: IPv6 for programs
USER_NET6_ELF   := build/net6test.elf
USER_FW_SRC     := user/fwtest.c         # DDR-1240 P1: the firewall
USER_FW_ELF     := build/fwtest.elf
USER_AUDIO_SRC  := user/audiotest.c      # DDR-1241 P2: sound output
USER_AUDIO_ELF  := build/audiotest.elf
USER_DISP_SRC   := user/displaytest.c    # DDR-1242 P1: what a flush sends
USER_DISP_ELF   := build/displaytest.elf
USER_SUS_SRC    := user/suspendtest.c    # DDR-1243 P1: suspend to RAM
USER_SUS_ELF    := build/suspendtest.elf
USER_BAT_SRC    := user/batterytest.c    # DDR-1244: the battery
USER_BAT_ELF    := build/batterytest.elf
USER_TCH_SRC    := user/touchtest.c      # DDR-1245: touch
USER_TCH_ELF    := build/touchtest.elf
USER_KEYH_SRC   := user/keyhelptest.c    # DDR-1245: keyboard help
USER_KEYH_ELF   := build/keyhelptest.elf
USER_GUEST_SRC  := user/guesttest.c       # DDR-1249: guests, with user/guest.asm inside
USER_GUEST_ELF  := build/guesttest.elf
USER_AROOT_SRC  := user/agentroot.c       # DDR-1254 P1: an agent is never root
USER_AROOT_ELF  := build/agentroot.elf
USER_AUI_SRC    := user/agentui.c         # DDR-1254 P2: the state of the windows
USER_AUI_ELF    := build/agentui.elf
USER_ATYPE_SRC  := user/agenttype.c       # DDR-1254 P3: typing into a window
USER_ATYPE_ELF  := build/agenttype.elf
USER_ASHELL_SRC := user/agentshell.c      # DDR-1254 P4: a shell in a sandbox
USER_ASHELL_ELF := build/agentshell.elf
USER_ATUNE_SRC := user/agenttune.c        # DDR-1254 P5: proposed tunings
USER_ATUNE_ELF := build/agenttune.elf
USER_AFAM_SRC   := user/agentfam.c        # DDR-1258 P1: an agent tries to shed its limits
USER_AFAM_ELF   := build/agentfam.elf
USER_AFILE_SRC  := user/agentfile.c       # DDR-1258 P2: an agent and files that are not its own
USER_AFILE_ELF  := build/agentfile.elf
USER_CPUT_SRC   := user/cputest.c        # DDR-1260 P1: SIDT on every processor
USER_CPUT_ELF   := build/cputest.elf
USER_FUZZX_SRC  := user/fuzzexec.c       # DDR-1264: runs the fuzzer's programs; in the pack only with SAN=fuzz
USER_FUZZX_ELF  := build/fuzzexec.elf
USER_ALIAR_SRC  := user/agentliar.c       # DDR-1258 P3: a program in the place of the agents
USER_ALIAR_ELF  := build/agentliar.elf
USER_RWATCH_SRC := user/rolewatch.c       # DDR-1256: what the domain agents did
USER_RWATCH_ELF := build/rolewatch.elf
USER_BOX_SRC    := user/boxtest.c         # and what tries things from inside (/BOX.ELF)
USER_BOX_ELF    := build/boxtest.elf
USER_MAC_SRC    := user/mactest.c        # DDR-1225 P6a: access profiles
USER_MAC_ELF    := build/mactest.elf
# DDR-1215 P1: probes moved out of kernel.bin into build/probes.pack (fw_cfg).
# NAME=ELF; NAME is the pin name main.c's probe_spawn() asks for.
# Deferred (=): some of the names below are defined further down.
# DDR-1215 A8: the programs of every boot stand first, the small ones before the
# large ones: the fw_cfg file is read from its start for each program (A1.2).
PROBEPACK_BOOT = wxviol=$(USER_WX_ELF) exectest=$(USER_EXEC_ELF) fputest=$(USER_FPU_ELF) \
  tlstest=$(USER_TLS_ELF) metrictest=$(USER_METRIC_ELF) killtest=$(USER_KILL_ELF) \
  capnettest=$(USER_CAPNET_ELF) agmetrictest=$(USER_AGENTMETRICS_ELF) sfsroottest=$(USER_SFSROOT_ELF) \
  sovegresstest=$(USER_SOVEG_ELF) sysinfotest=$(USER_SYSINFO_ELF) dmesgtest=$(USER_DMESG_ELF) \
  syscallfuzz=$(USER_FUZZ_ELF) rtcmonotest=$(USER_RTCMONO_ELF) egressaudittest=$(USER_EGAUD_ELF) \
  rootmounttest=$(USER_ROOTMNT_ELF) fsrmtest=$(USER_FSRM_ELF) timetest=$(USER_TIME_ELF) \
  surfdestroytest=$(USER_SURFDESTROY_ELF) setnametest=$(USER_SETNAME_ELF) systest=$(USER_SYS_ELF) \
  bigwritetest=$(USER_BIGWRITE_ELF) cmusl=$(USER_CMUSL_ELF) inputtest=$(USER_INPUT_ELF) \
  surfacetest=$(USER_SURF_ELF) domcaptest=$(USER_DOMCAP_ELF) ledgertest=$(USER_LEDGER_ELF)
PROBEPACK_SPECS = $(PROBEPACK_BOOT) hkdftest=$(USER_HKDF_ELF) x25519test=$(USER_X25519_ELF) \
  sha512test=$(USER_SHA512_ELF) aeadtest=$(USER_AEAD_ELF) ed25519test=$(USER_ED25519_ELF) \
  sha256test=$(USER_SHA256_ELF) shaketest=$(USER_SHAKE_ELF) mldsatest=$(USER_MLDSA_ELF) \
  e4wtest1=$(USER_E4W1_ELF) e4wtest2=$(USER_E4W2_ELF) e4wtest3=$(USER_E4W3_ELF) \
  e4wtest4=$(USER_E4W4_ELF) e4wtest5=$(USER_E4W5_ELF) \
  trimtest1=$(USER_TRIM1_ELF) trimtest2=$(USER_TRIM2_ELF) \
  snaptest1=$(USER_SNAP1_ELF) snaptest2=$(USER_SNAP2_ELF) \
  audittest1=$(USER_AUD1_ELF) audittest2=$(USER_AUD2_ELF) \
  dactest=$(USER_DAC_ELF) scftest=$(USER_SCF_ELF) nstest=$(USER_NS_ELF) \
  hosttest=$(USER_HOST_ELF) mnttest=$(USER_MNT_ELF) netnstest=$(USER_NETNS_ELF) \
  usernstest=$(USER_USERNS_ELF) rgrouptest=$(USER_RGROUP_ELF) memlimittest=$(USER_ML_ELF) \
  mactest=$(USER_MAC_ELF) dmnttest=$(USER_DMNT_ELF) cowpages=$(USER_COWP_ELF) \
  vfstest=$(USER_VFS_ELF) agstest=$(USER_AGS_ELF) privacynettest=$(USER_PRIVNET_ELF) \
  ftrunctest=$(USER_FTRUNC_ELF) auditchaintest=$(USER_ACH_ELF) \
  dnstest1=$(USER_DNS1_ELF) dnstest2=$(USER_DNS2_ELF) dnstest3=$(USER_DNS3_ELF) \
  $(if $(filter fuzz,$(SAN)),fuzzexec=$(USER_FUZZX_ELF)) fpustate=$(USER_FPUST_ELF) conwrite=$(USER_CONW_ELF) longcall=$(USER_LONG_ELF) killwait=$(USER_KWAIT_ELF) queuetest=$(USER_QUEUE_ELF) pipetest=$(USER_PIPE_ELF) threadtest=$(USER_THR_ELF) schedtest=$(USER_SCHED_ELF) schedagt=$(USER_SCHEDAGT_ELF) swaptest=$(USER_SWAP_ELF) memtest=$(USER_MEM_ELF) agentmemtest=$(USER_AMEM_ELF) invarianttest=$(USER_INV_ELF) nethammer=$(USER_NETHAMMER_ELF) vaulttest=$(USER_VAULT_ELF) spawndepthtest=$(USER_SDEP_ELF) benchtest=$(USER_BENCH_ELF) acctest=$(USER_ACC_ELF) accrottest=$(USER_ACCROT_ELF) stackdemand=$(USER_STACKD_ELF) shmtest=$(USER_SHM_ELF) dyntest=$(USER_DYN_ELF) pcachetest=$(USER_PC_ELF) ssptest=$(USER_SSPT_ELF) argon2test=$(USER_ARGON2_ELF) ptrtest=$(USER_PTR_ELF) usbfattest=$(USER_USBFAT_ELF) net6test=$(USER_NET6_ELF) fwtest=$(USER_FW_ELF) accmodetest=$(USER_ACCM_ELF) actiondagtest=$(USER_DAG_ELF) actiondeltest=$(USER_ADEL_ELF) actionexptest=$(USER_AEXP_ELF) actionhypotest=$(USER_AHYP_ELF) actionipctest=$(USER_AIPC_ELF) actionquerytest=$(USER_AQRY_ELF) actionreadtest=$(USER_AREAD_ELF) actionspawntest=$(USER_ASPW_ELF) argvtest=$(USER_ARGV_ELF) budgettest=$(USER_BUDGET_ELF) ckpttest=$(USER_CKPT_ELF) coderewritetest=$(USER_CRW_ELF) disktest=$(USER_DISK_ELF) exptest=$(USER_EXP_ELF) fat32mctest=$(USER_FAT32MC_ELF) ipctest=$(USER_IPC_ELF) killagenttest=$(USER_KILLAGENT_ELF) killblocktest=$(USER_KILLB_ELF) lockboxtest=$(USER_LOCKBOX_ELF) modkeystest=$(USER_MODKEYS_ELF) mprotecttest=$(USER_MPROT_ELF) polltest=$(USER_POLL_ELF) rbtest=$(USER_RB_ELF) renametest=$(USER_RENAME_ELF) sigpipetest=$(USER_SIGPIPE_ELF) sigsemtest=$(USER_SIGSEM_ELF) audiotest=$(USER_AUDIO_ELF) displaytest=$(USER_DISP_ELF) suspendtest=$(USER_SUS_ELF) batterytest=$(USER_BAT_ELF) touchtest=$(USER_TCH_ELF) keyhelptest=$(USER_KEYH_ELF) guesttest=$(USER_GUEST_ELF) agentroot=$(USER_AROOT_ELF) agentui=$(USER_AUI_ELF) agenttype=$(USER_ATYPE_ELF) agentshell=$(USER_ASHELL_ELF) agenttune=$(USER_ATUNE_ELF) rolewatch=$(USER_RWATCH_ELF) agentliar=$(USER_ALIAR_ELF) agentfile=$(USER_AFILE_ELF) agentfam=$(USER_AFAM_ELF) cputest=$(USER_CPUT_ELF)
USER_SIGPIPE_SRC := user/sigpipetest.c    # DDR-805: SIGPIPE probe (DDR-804 opt-in)
USER_SIGPIPE_ELF := build/sigpipetest.elf
USER_PRIVNET_SRC := user/privacynettest.c # DDR-802: privacy netfilter probe (DDR-804 opt-in)
USER_PRIVNET_ELF := build/privacynettest.elf
USER_BUDGET_SRC := user/budgettest.c # DDR-1170: per-task budget probe (DDR-804 opt-in)
USER_BUDGET_ELF := build/budgettest.elf
USER_RB_SRC := user/rbtest.c # DDR-1171: rollback-on-rejection probe (DDR-804 opt-in)
USER_RB_ELF := build/rbtest.elf
USER_DNS_SRC := user/dnstest.c         # DDR-1141: SYS_DNS_RESOLVE probe (built 3x, -DDNS_PHASE)
USER_DNS1_ELF := build/dnstest1.elf
USER_DNS2_ELF := build/dnstest2.elf
USER_DNS3_ELF := build/dnstest3.elf
USER_SOVEG_SRC := user/sovegresstest.c    # DDR-800: sovereign-egress audit probe
USER_SOVEG_ELF := build/sovegresstest.elf
USER_RTCMONO_SRC := user/rtcmonotest.c    # DDR-796: SYS_CLOCK monotonicity under SMP
USER_RTCMONO_ELF := build/rtcmonotest.elf
USER_METRIC_SRC := user/metrictest.c      # F#68/DDR-795: sealed metric-region probe
USER_METRIC_ELF := build/metrictest.elf
USER_SFSROOT_SRC := user/sfsroottest.c    # fs: persistent SFS-root probe (DDR-760)
USER_SFSROOT_ELF := build/sfsroottest.elf
USER_BIGWRITE_SRC := user/bigwritetest.c  # fs: ring-3 large-write probe (DDR-764)
USER_BIGWRITE_ELF := build/bigwritetest.elf
USER_C_LD      := user/user_c.ld
# user-C compile flags: -mcmodel=large (the 0x8000000000 base exceeds 32-bit
# relocs), musl public headers + our generated bits/. OUR code -> -Werror.
USER_C_CFLAGS  := --target=x86_64-elf -ffreestanding -fno-pic -fno-pie -mcmodel=large \
  -nostdinc -nostdlib -Wall -Wextra -Werror \
  -Iuser/include -Ibuild/musl/include -I$(MUSL_DIR)/arch/x86_64 -I$(MUSL_DIR)/arch/generic -I$(MUSL_DIR)/include
# DDR-1232 P3: the same for the programs PRADYOS ships, with stack canaries.
USER_SHIP_CFLAGS := $(USER_C_CFLAGS) -fstack-protector-strong -mstack-protector-guard=global
# DDR-1234: optimised, unlike the rest. Whoever guesses passphrases uses fast code
# too, so a slow build would cost only the owner. No SSE, as in the kernel.
ARGON2_CFLAGS := -O2 -mgeneral-regs-only
# DDR-1189 A2: the same, position-independent, for the static-PIE probes.
USER_PIE_CFLAGS := --target=x86_64-elf -ffreestanding -fPIE -fno-asynchronous-unwind-tables \
  -nostdinc -nostdlib -Wall -Wextra -Werror \
  -Iuser/include -Ibuild/musl/include -I$(MUSL_DIR)/arch/x86_64 -I$(MUSL_DIR)/arch/generic -I$(MUSL_DIR)/include
KERNEL_CS   := kernel/main.c kernel/console.c kernel/idt.c kernel/irq.c \
               kernel/san/san.c kernel/san/san_test.c kernel/san/ub.c kernel/san/ub_test.c kernel/san/race.c kernel/san/race_test.c kernel/san/cov.c kernel/san/fuzz_bug.c kernel/mm/kreloc.c kernel/mm/pmm.c kernel/mm/numa.c kernel/mm/kheap.c kernel/mm/vmm.c kernel/mm/vmm_cow.c kernel/mm/mm.c kernel/mm/tlb.c kernel/mm/uaccess.c kernel/mm/swap.c kernel/cap.c kernel/cred.c kernel/mac.c kernel/harden.c \
               kernel/proc/sched.c kernel/proc/tss.c kernel/proc/fd.c kernel/proc/pipe.c kernel/proc/epoll.c kernel/proc/signal.c kernel/proc/kmutex.c kernel/proc/futex.c kernel/proc/rcu.c kernel/proc/lockdep.c kernel/proc/rgroup.c kernel/ipc/ipc.c kernel/ipc/shm.c \
               kernel/ipc/bcast.c kernel/syscall/syscall.c kernel/syscall/sys_io.c kernel/syscall/sys_file.c kernel/syscall/sys_cred.c kernel/syscall/sys_proc.c kernel/syscall/sys_mmap.c kernel/syscall/sys_exec.c kernel/syscall/sys_fork.c kernel/syscall/sys_thread.c kernel/syscall/sys_wait.c kernel/syscall/sys_io_uring.c kernel/acpi/acpi.c kernel/acpi/aml.c kernel/acpi/acpi_os.c kernel/acpi/ec.c kernel/acpi/battery.c \
               kernel/drivers/pcie/pcie.c kernel/drivers/virtio/virtio_ring.c \
               kernel/drivers/virtio/virtio.c kernel/drivers/virtio/virtio_pci.c \
               kernel/drivers/blk/blk.c kernel/drivers/blk/virtio_blk.c kernel/drivers/blk/ramdisk.c kernel/drivers/blk/blk_part.c kernel/kimg.c kernel/install/install.c \
               kernel/drivers/net/virtio_net.c kernel/drivers/net/e1000e.c kernel/drivers/net/netbuf.c \
               kernel/drivers/gpu/virtio_gpu.c kernel/drivers/gpu/display.c kernel/drivers/gpu/vga.c \
               kernel/drivers/nvme/nvme.c kernel/drivers/usb/xhci.c kernel/drivers/usb/usb_desc.c kernel/drivers/usb/usb_kbd.c kernel/drivers/usb/usb_mouse.c kernel/drivers/usb/usb_hub.c kernel/drivers/usb/usb_scsi.c kernel/drivers/usb/usb_disk.c kernel/drivers/usb/usb_disk_test.c kernel/drivers/usb/usb_vol.c kernel/drivers/audio/hda.c kernel/drivers/audio/hda_codec.c kernel/syscall/sys_audio.c kernel/syscall/sys_vm.c kernel/syscall/sys_shell.c kernel/virt/svm.c kernel/drivers/ahci/ahci.c \
               kernel/drivers/input/ps2kbd.c kernel/drivers/input/ps2mouse.c kernel/drivers/input/pointer.c kernel/drivers/input/touch.c kernel/drivers/input/keyhelp.c kernel/drivers/input/virtio_input.c \
               kernel/drivers/rtc/rtc.c \
               kernel/drivers/fwcfg/fwcfg.c kernel/probe/probepack.c \
               kernel/crypto/sha256.c kernel/crypto/acc.c kernel/crypto/x25519.c kernel/crypto/fe25519.c kernel/crypto/hkdf.c kernel/crypto/aead.c kernel/crypto/ed25519.c kernel/crypto/sha512.c kernel/crypto/aslr.c \
               kernel/drivers/rng/virtio_rng.c \
               kernel/fs/vfs/vfs.c kernel/fs/vfs/textcache.c kernel/fs/fat32/fat32.c kernel/fs/sfs/sfs.c kernel/fs/pdrive/pdrive.c kernel/arch/x86_64/pstate.c \
               kernel/fs/sfs/lz4.c kernel/fs/ext4/ext4.c kernel/exec/elf.c kernel/string.c \
               kernel/arch/x86_64/cpu_mitigations.c kernel/vdso/vdso_page.c \
               kernel/aether/aether.c kernel/aether/aether_queue.c kernel/aether/tune.c kernel/aether/aether_audit.c kernel/aether/aether_auditlog.c kernel/aether/aether_mem.c kernel/syscall/sys_aether.c kernel/syscall/sys_socket.c kernel/syscall/sys_acc.c kernel/syscall/sys_fb.c kernel/syscall/sys_surface.c \
               kernel/apic/lapic.c kernel/apic/ioapic.c kernel/apic/smp.c kernel/apic/percpu.c kernel/power/power.c kernel/power/power_disk_test.c
KERNEL_LD   := kernel/kernel.ld
KERNEL_ELF  := build/kernel.elf
KERNEL_BIN  := build/kernel.bin
# boot.o MUST be first so kernel_entry (.text.boot) lands at the image start.
KERNEL_OBJS := build/boot.o build/cpu.o build/isr.o build/context.o \
               build/syscall_entry.o build/usermode.o build/main.o \
               build/console.o build/idt.o build/irq.o build/kreloc.o build/pmm.o build/numa.o build/kheap.o \
               build/san.o build/san_test.o build/ub.o build/ub_test.o build/race.o build/race_test.o build/cov.o build/fuzz_bug.o build/vmm.o build/vmm_cow.o build/mm.o build/tlb.o build/tlb_probe.o build/uaccess.o build/swap.o build/cap.o build/cred.o build/mac.o build/harden.o build/sched.o build/tss.o build/fd.o build/pipe.o build/epoll.o build/signal.o build/kmutex.o build/futex.o build/rcu.o build/lockdep.o build/rgroup.o build/ipc.o build/shm.o \
               build/bcast.o build/syscall.o build/sys_io.o build/sys_file.o build/sys_cred.o build/sys_proc.o build/sys_mmap.o build/sys_exec.o build/sys_fork.o build/sys_thread.o build/sys_wait.o build/sys_io_uring.o build/acpi.o build/aml.o build/acpi_os.o build/ec.o build/battery.o build/pcie.o \
               build/virtio_ring.o build/virtio.o build/virtio_pci.o build/blk.o \
               build/virtio_blk.o build/ramdisk.o build/blk_part.o build/kimg.o build/virtio_net.o build/e1000e.o build/netbuf.o build/virtio_gpu.o build/display.o build/vga.o build/nvme.o build/xhci.o build/usb_desc.o build/usb_kbd.o build/usb_mouse.o build/usb_hub.o build/usb_scsi.o build/usb_disk.o build/usb_disk_test.o build/usb_vol.o build/hda.o build/hda_codec.o build/sys_audio.o build/sys_vm.o build/sys_shell.o build/vm.o build/svm.o build/vmx.o build/svm_enter.o build/vmx_enter.o build/ahci.o build/rtc.o build/fwcfg.o build/probepack.o build/sha256.o build/sha512.o build/fe25519.o build/x25519.o build/hkdf.o build/aead.o build/ed25519.o build/acc.o build/sys_acc.o build/ags.o build/sys_ags.o build/vault.o build/sys_vault.o build/agentmem.o build/sys_agentmem.o build/sys_checkpoint.o build/sys_rewrite.o build/experiment.o build/sys_experiment.o build/sys_audit.o build/sys_disk.o build/install.o build/install_blobs.o build/sys_ledger.o build/mldsa.o build/virtio_rng.o build/aslr.o build/vfs.o build/textcache.o build/fat32.o build/sfs.o build/pdrive.o build/pstate.o build/lz4.o \
               build/ext4.o build/elf.o build/user_image.o build/string.o build/fast_memcpy.o build/uaccess_copy.o build/fast_memset.o build/ipc_copy.o build/cpu_mitigations.o build/vdso_page.o build/metric_page.o \
               build/aether.o build/aether_queue.o build/tune.o build/aether_audit.o build/aether_auditlog.o build/aether_mem.o build/sys_aether.o build/sys_socket.o build/sys_fb.o build/sys_input.o build/ps2kbd.o build/ps2mouse.o build/pointer.o build/touch.o build/keyhelp.o build/virtio_input.o build/sys_surface.o \
               build/lwip_port.o build/fw.o build/lapic.o build/ioapic.o build/smp.o build/percpu.o build/ap_boot.o build/cpu_ctx.o build/power.o build/power_disk_test.o build/lock_stat.o build/keccak.o
# Kernel include search paths (so "#include "pmm.h"" resolves after the
# kernel/ subdirectory reorganization).
KINCLUDES   := -Ikernel -Ikernel/mm -Ikernel/proc -Ikernel/ipc -Ikernel/syscall \
               -Ikernel/acpi -Ikernel/drivers/pcie -Ikernel/drivers/virtio -Ikernel/drivers/rtc -Ikernel/drivers/fwcfg -Ikernel/probe -Ibuild/gen -Ikernel/crypto -Ikernel/drivers/rng \
               -Ikernel/drivers/blk -Ikernel/drivers/net -Ikernel/drivers/gpu -Ikernel/drivers/nvme -Ikernel/drivers/usb -Ikernel/drivers/ahci -Ikernel/drivers/audio -Ikernel/drivers/input -Ikernel/fs/vfs -Ikernel/fs/fat32 -Ikernel/fs/sfs -Ikernel/fs/pdrive \
               -Ikernel/fs/ext4 -Ikernel/exec -Ikernel/include -Ikernel/san -Ikernel/arch/x86_64 -Ikernel/vdso -Ikernel/aether -Ikernel/apic -Ikernel/power
# DDR-1239 A3: code that finds data relative to itself needs no entry in the KASLR
# relocation table, whose size is fixed. For the file with the most entries.
KREL        := -fpie -fdirect-access-external-data
KCFLAGS     := --target=$(X64_TRIPLE) -ffreestanding -fno-pic -fno-pie \
               -mcmodel=kernel -mno-red-zone -mgeneral-regs-only \
               -fstack-protector-strong -mstack-protector-guard=global -fsanitize=kcfi -fno-omit-frame-pointer \
               -nostdlib -Wall -Wextra -Werror $(KINCLUDES)
# KASAN-style hardening (IMP-B): default ON. Poisons every freed PMM frame and
# arms an 8-byte slab canary checked on each kmalloc, so all gates double as
# poison/use-after-free tests. Build with KASAN=0 to disable for A/B comparison.
KASAN ?= 1
ifeq ($(KASAN),1)
KCFLAGS += -DKASAN=1
endif
# DDR-790: per-pipe create/destroy tracing, OFF by default. It is high-volume and
# smoke-dmesg reads back only the last 4 KiB of the log ring, so an unconditional
# trace evicts that gate's marker (run 30303017178). Enable with PIPE_TRACE=1 when
# chasing the double-free panic.
PIPE_TRACE ?= 0
KCFLAGS += -DPIPE_TRACE=$(PIPE_TRACE)
# DDR-777/DDR-791 (BUG-1): per-iteration BSP-liveness markers in the kmain SFS
# churn block. Same reasoning as PIPE_TRACE — high volume, so OFF by default and
# built only by `make smoke-rqstress-liveness`, which restores a clean image.
BSP_LIVENESS ?= 0
KCFLAGS += -DBSP_LIVENESS=$(BSP_LIVENESS)

# DDR-1096 OPEN-2 hunt harness. DEBUG ONLY -- 0 in every shipped build and in
# every CI gate; `make image` with the default must produce a bit-identical
# kernel.bin, which is asserted in the DDR rather than assumed. Non-zero is the
# per-node pause count injected into sched_tick's unlocked all-threads ring
# walk, widening the window another CPU has to unlink+free the node that walk
# is standing on. OPEN2_RING_MAX bounds the walk so an escaped one names itself
# instead of wedging the CPU with IF clear.
OPEN2_HUNT ?= 0
OPEN2_RING_MAX ?= 4096
# DDR-1097 sec.7: inverts the tid re-check so it fires on every node. PROOF RUNS
# ONLY -- it makes the instrument report unconditionally, which is how the branch
# is shown to be reachable and safe; it must never be set for a real hunt.
OPEN2_FORCE_RECYCLE ?= 0
KCFLAGS += -DOPEN2_HUNT=$(OPEN2_HUNT) -DOPEN2_RING_MAX=$(OPEN2_RING_MAX)
KCFLAGS += -DOPEN2_FORCE_RECYCLE=$(OPEN2_FORCE_RECYCLE)
# DDR-1151: forced double-dispatch mutant (pre-DDR-1139 re-queue + widened
# window). NEVER set outside a proof run; default 0 is bit-identical.
OPEN2_FORCE_DD ?= 0
OPEN2_FORCE_DD_KEEPCAS ?= 0
KCFLAGS += -DOPEN2_FORCE_DD=$(OPEN2_FORCE_DD) -DOPEN2_FORCE_DD_KEEPCAS=$(OPEN2_FORCE_DD_KEEPCAS)
# DDR-1201 (#115): the zombie-anchor window, held open. TEST BUILDS ONLY -- 0 in
# every shipped kernel and in every shard; only `make smoke-zanchor` sets it.
# ZANCHOR_RING_MAX bounds the tick sweep in that build, so a sweep that started
# off the ring is counted instead of wedging the boot; 0 removes the bound.
ZANCHOR_TEST ?= 0
ZANCHOR_RING_MAX ?= 4096
KCFLAGS += -DZANCHOR_TEST=$(ZANCHOR_TEST) -DZANCHOR_RING_MAX=$(ZANCHOR_RING_MAX)
# DDR-1200 sec.7 (C1.4 P5a): the RCU self-test, arms RA, RB, RC. Off in every
# shipped kernel and in every shard; only `make smoke-rcu` sets it. RCU_T_SWAPS
# is the writer's swap count, each followed by one grace period.
RCU_TORTURE ?= 0
RCU_T_SWAPS ?= 400
KCFLAGS += -DRCU_TORTURE=$(RCU_TORTURE) -DRCU_T_SWAPS=$(RCU_T_SWAPS)
# DDR-1209 (C1.4): lock-order checking. Off in every shipped kernel and in every
# shard (DDR-1047: the spin_lock fast path stays one test-and-set); only
# `make smoke-lockdep` sets it.
LOCKDEP ?= 0
KCFLAGS += -DLOCKDEP=$(LOCKDEP)
# DDR-1262 (C9.1): a kernel that checks itself, for tests only. SAN=addr puts a call before every
# load and store (kernel/san/san.c). Empty: the kernel that is shipped, unchanged by a byte.
# -Os because the calls do not fit otherwise; the Linux triple because Clang offers the
# instrumentation for no bare-metal one (same ABI flags follow, so the code is the same kind).
SAN ?=
ifeq ($(SAN),addr)
SAN_FLAGS := --target=x86_64-linux-gnu -fsanitize=kernel-address \
             -mllvm -asan-instrumentation-with-call-threshold=0 -mllvm -asan-stack=0 -mllvm -asan-globals=0
KCFLAGS += -DSAN_ADDR=1 -Os $(SAN_FLAGS)
else ifeq ($(SAN),fuzz)
# DDR-1264 (C9.2): SAN=addr and a call at the start of every block, for the fuzzer. Left out are start code
# with its self-tests, the ciphers, and the parsers that are fuzzed on the host: with them the kernel does not fit.
SAN_FLAGS := --target=x86_64-linux-gnu -fsanitize=kernel-address \
             -mllvm -asan-instrumentation-with-call-threshold=0 -mllvm -asan-stack=0 -mllvm -asan-globals=0
KCFLAGS += -DSAN_ADDR=1 -DSAN_FUZZ=1 -Os $(SAN_FLAGS) -fsanitize-coverage=trace-pc
NOCOV := -fno-sanitize-coverage=trace-pc
else ifeq ($(SAN),ub)
# Undefined behaviour (kernel/san/ub.c): a call where the boot can go on, a trap where it cannot.
SAN_FLAGS := -fsanitize=undefined -fno-sanitize=function,vptr -fsanitize-minimal-runtime \
             -fsanitize-trap=null,alignment,object-size,integer-divide-by-zero,unreachable,return
KCFLAGS += -DSAN_UB=1 -Os $(SAN_FLAGS)
else ifeq ($(SAN),race)
# Races between processors (kernel/san/race.c). -Xclang: Clang offers this for no bare-metal target.
SAN_FLAGS := -Xclang -fsanitize=thread -mllvm -tsan-distinguish-volatile=1 -mllvm -tsan-instrument-atomics=0 \
             -mllvm -tsan-instrument-func-entry-exit=0 -mllvm -tsan-compound-read-before-write=1
# The calls take addresses: relative ones, or the KASLR table is too small.
KCFLAGS += -DSAN_RACE=1 -Os $(SAN_FLAGS) -fpie -fdirect-access-external-data -include $(CURDIR)/kernel/san/local.h
else ifneq ($(SAN),)
$(error SAN is "$(SAN)"; it must be empty, addr, fuzz, ub or race)
endif
# DDR-1183 A2: a 1 MiB BSS pad that puts __bss_end past 0x600000, so the second
# PT page of the kernel window is used. Off in every shipped kernel and in every
# shard; only `make smoke-ptspan` sets it. BSS only: kernel.bin is unchanged.
PTSPAN_PROBE ?= 0
KCFLAGS += -DPTSPAN_PROBE=$(PTSPAN_PROBE)
# DDR-1097 sec.5 / DDR-1096 sec.5.1: KCFLAGS is NOT a prerequisite of
# $(KERNEL_BIN), so a flag-only change silently relinks a stale object and
# produces an IDENTICAL hash -- measured, twice, in two environments. Touch a
# source and CHECK THE HASH after changing any of these. The size does not move
# (both builds are 1,311,114 B), so only the hash discriminates.
# Treat every assembler warning as fatal too (user mandate: zero warnings).
NASM_WERROR := -Werror

.PHONY: smoke-fuzz smoke-fuzz-host fuzz fuzz-host smoke-san-race smoke-san-ub smoke-san-addr smoke-cpu-family smoke-pci smoke-vga smoke-ps2mouse smoke-agent-hostile smoke-agent-word smoke-agent-files smoke-agent-family smoke-qsim smoke-agent-skill smoke-agent-control smoke-agent-design smoke-agent-world smoke-agent-heal smoke-agent-contest smoke-agent-verify smoke-agent-invent smoke-agent-lineage smoke-agent-tune smoke-agent-shell smoke-agent-type smoke-agent-ui smoke-agent-root smoke-taskbar smoke-vmm smoke-guest smoke-shortcuts smoke-print smoke-screenkeys smoke-keyhelp smoke-touch smoke-battery smoke-nvme-irq smoke-firewall smoke-ipv6 smoke-wire smoke-fat32 smoke-usbfat smoke-usbstorage smoke-usbhub smoke-usbdesc smoke-usbdev smoke-usbmouse smoke-argon2 smoke-harden smoke-mac smoke-memlimit smoke-rgroup smoke-userns smoke-netns smoke-mountns smoke-hostname smoke-pidns smoke-scfilter smoke-dac smoke-auditlog smoke-snap smoke-net-random smoke-supply smoke-idlewake smoke-pipe-race smoke-queue-race smoke-killwait smoke-longcall smoke-conwrite smoke-fpu-state smoke-cowpages smoke-ownerdisk smoke-dmount smoke-blk-timeout smoke-fs-liveness all setup toolchain-check kernel musl musl-so lwip image smoke smoke-selftest smoke-fpu smoke-init smoke-shell smoke-fs smoke-fs-rw smoke-fs-sfs-rw smoke-fs-ext4 smoke-fs-ext4w ext4w-image smoke-user smoke-uaccess smoke-sysio smoke-sysfile smoke-sysproc smoke-sysmmap smoke-sysexec smoke-sysfork smoke-syswait smoke-mitigations smoke-smep smoke-smap smoke-mce smoke-pmm-poison smoke-vdso smoke-cowfork smoke-sharedpte smoke-net smoke-net-lo smoke-net-fuzz smoke-aether smoke-aether-queue smoke-aether-sec smoke-agent-live smoke-mode smoke-gpu smoke-fs-budget smoke-nvme smoke-mkfs-sfs smoke-sfs-persist smoke-aether-sfsroot smoke-fb smoke-input smoke-compositor smoke-mouse smoke-surface smoke-perrestore smoke-ghostclick smoke-horizon smoke-ctrlaltt smoke-poll smoke-mprotect smoke-execve-argv smoke-dynlink smoke-sendipc smoke-actionread smoke-actiondel smoke-actionspawn smoke-actionquery smoke-actionhypo smoke-agents smoke-focus smoke-ambiance smoke-drag smoke-syspipe smoke-sysepoll smoke-syssignal smoke-sysiouring smoke-rqstress-liveness smoke-metric smoke-rtc-smp smoke-serialflood smoke-sovereign-egress smoke-egress-audit smoke-x25519 smoke-sfs-btree-smp4 smoke-sha512 smoke-aead smoke-ed25519 smoke-acc smoke-ftruncate smoke-thread smoke-swapent smoke-zanchor smoke-rcu smoke-lockdep smoke-ptspan smoke-rename smoke-rename-sfs smoke-bench smoke-ahci smoke-e1000e smoke-numa smoke-numa-alloc smoke-numa-steal smoke-uefi smoke-highmem smoke-gop smoke-xhci smoke-part esp-image iso smoke-iso-x86 smoke-iso-userspace smoke-fat32-multicluster ahci-image fat-image sfs-image ext4-image clean ci-shard-check ci-start-align-check ci-probe-rodata-check ci-resizecheck-selftest ci-aptprepare-selftest ci-runnerenv-selftest ci-docstate-check ci-cr3-writers-check ci-huntprint-selftest ci-palette-check smoke-accmode smoke-kaslr smoke-probepack smoke-trim

# ---------------------------------------------------------------------------
# DDR-859 - print-flags: the Makefile is the SINGLE SOURCE OF TRUTH for build
# flags, and CMake reads them from here rather than restating them.
#
# The hazard a hybrid build actually has is not "two build systems"; it is TWO
# SETS OF FLAGS. If CMake restated -mcmodel=kernel or dropped -Werror it would
# still produce a kernel.elf, the gates would keep passing against the
# Makefile's binary, and CMake would ship a different one. Nothing would report
# it.
#
# So there is exactly one definition, here, and `cmake-check` asserts that what
# CMake captured still matches. Machine-readable on purpose: a human-formatted
# dump invites a parser that "mostly" works.
.PHONY: print-flags print-kernel-sources cmake-check
print-flags:
	@printf 'KCFLAGS=%s\n' '$(KCFLAGS)'
	@printf 'USER_C_CFLAGS=%s\n' '$(USER_C_CFLAGS)'
	@printf 'KINCLUDES=%s\n' '$(KINCLUDES)'
	@printf 'NASM_WERROR=%s\n' '$(NASM_WERROR)'
	@printf 'X64_TRIPLE=%s\n' '$(X64_TRIPLE)'
	@printf 'KERNEL_LD=%s\n' '$(KERNEL_LD)'
	@printf 'KERNEL_ELF=%s\n' '$(KERNEL_ELF)'
	@printf 'KERNEL_CS_COUNT=%s\n' '$(words $(KERNEL_CS))'
	@printf 'CC=%s\n' '$(CC)'
	@printf 'LD=%s\n' '$(LD)'
	@printf 'NASM=%s\n' '$(NASM)'

print-kernel-sources:
	@printf '%s' '$(KERNEL_CS)'

# DDR-859. Fails if CMake's captured flags have drifted from the Makefile's.
# Exits 77 (not 0) when cmake is absent, so "not installed" can never be
# mistaken for "verified" - the same discipline as tools/vbox_runner.
cmake-check:
	@bash tools/ci/cmake_parity_check.sh

# DDR-817. Host-only, no QEMU: every smoke-* gate is in exactly one CI shard, or
# is excluded WITH a stated reason. Guards the failure mode a sharded suite
# actually has — a gate in no shard, so CI is faster because it silently stopped
# running something. Before DDR-817 that was already true of eight gates.
ci-probe-rodata-check:
	bash tools/ci/probe_rodata_check.sh

ci-start-align-check:
	bash tools/ci/start_align_check.sh

ci-shard-check:
	bash tools/ci/shard_check.sh

# Operator directive 2026-08-23 §6.3 — risk-tiered fast lane.
#
#   make smoke-fast GATE=smoke-wmmax           # COUNT defaults from the tier
#   make smoke-fast GATE=smoke-smp COUNT=20    # explicit override
#
# The default COUNT comes from the gate's risk tier in tools/ci/gate_shards.txt
# (4th column): `fast` -> 5, `strict` -> 20. A gate that is not in the manifest
# defaults to 20, and so does anything the allow-list did not explicitly mark
# visual — the tier annotation fails safe, so this target can never quietly
# weaken a scheduler/SMP/security campaign to N=5.
#
# Runs through tools/ci/campaign.sh, so the run survives its invoking shell and
# reports progress in build/campaign_status.txt (§6.1).
.PHONY: smoke-fast
smoke-fast:
	@test -n "$(GATE)" || { echo "usage: make smoke-fast GATE=<smoke-target> [COUNT=<n>]"; exit 1; }
	@tier=$$(awk -F'\t' -v g="$(GATE)" '$$2==g {print $$4}' tools/ci/gate_shards.txt); \
	 if [ -z "$$tier" ]; then tier=strict; echo "[smoke-fast] $(GATE) not in the manifest -> assuming strict"; fi; \
	 n="$(COUNT)"; \
	 if [ -z "$$n" ]; then if [ "$$tier" = fast ]; then n=5; else n=20; fi; fi; \
	 echo "[smoke-fast] $(GATE) tier=$$tier count=$$n"; \
	 bash tools/ci/campaign.sh start "$(GATE)" "$$n" && \
	 bash tools/ci/campaign.sh wait

all:
	@echo "PRADYOS — Phase 2a (NEXUS kernel entry: boot -> long mode -> ring 0 C)."
	@echo "  make setup            # install the toolchain (WSL2/Ubuntu)"
	@echo "  make toolchain-check  # prove clang + nasm + rust + lld interoperate"
	@echo "  make kernel           # build the NEXUS kernel -> $(KERNEL_BIN)"
	@echo "  make image            # stage1 + stage2 + kernel -> $(IMG)"
	@echo "  make smoke            # build image + QEMU boot test (greps sentinel)"

setup:
	bash tools/build/setup_toolchain.sh

# Compile one C unit, one NASM unit, and one no_std Rust staticlib, then link
# them together with ld.lld. Exit 0 == the toolchain is sound.
toolchain-check:
	@mkdir -p $(BUILD_DIR)
	$(CC) --target=$(X64_TRIPLE) -ffreestanding -fno-stack-protector -mno-red-zone \
	      -nostdlib -Wall -Wextra -c $(TC_DIR)/hello.c   -o $(BUILD_DIR)/hello_c.o
	$(CC) --target=$(X64_TRIPLE) -ffreestanding -fno-stack-protector -mno-red-zone \
	      -nostdlib -Wall -Wextra -c $(TC_DIR)/tc_main.c -o $(BUILD_DIR)/tc_main.o
	$(NASM) -f elf64 $(TC_DIR)/hello.asm -o $(BUILD_DIR)/hello_asm.o
	cd $(TC_DIR)/hello_rs && $(CARGO) build --release --target $(RUST_TARGET)
	$(LD) -nostdlib -e _start -o $(BUILD_DIR)/toolchain_check.elf \
	      $(BUILD_DIR)/tc_main.o $(BUILD_DIR)/hello_c.o $(BUILD_DIR)/hello_asm.o $(RUST_LIB)
	@echo "OK: clang + nasm + rust(no_std) + ld.lld linked -> $(BUILD_DIR)/toolchain_check.elf"

# PROC-D: build the musl subset (libc.a + crt1.o) from the pinned submodule.
# crt1.o is a by-product of the same script run (empty recipe, ordered after lib).
# Any source file of musl: an update of the submodule must never leave the old library in place (DDR-1273).
MUSL_SRC := $(MUSL_DIR)/Makefile $(MUSL_DIR)/VERSION $(wildcard $(MUSL_DIR)/src/*/*.[ch] $(MUSL_DIR)/src/*/*/*.[chsS] $(MUSL_DIR)/ldso/*.c $(MUSL_DIR)/include/*.h $(MUSL_DIR)/arch/x86_64/*.h $(MUSL_DIR)/arch/x86_64/bits/*)
$(MUSL_LIB): tools/build_musl.sh $(MUSL_OVL)/syscall_overrides.h $(MUSL_OVL)/__set_thread_area.s $(MUSL_SRC)
	bash tools/build_musl.sh
$(MUSL_CRT): $(MUSL_LIB) ;
musl: $(MUSL_LIB)

# DDR-1189 A5 (C1.6 P3b): musl's shared libc.so, which is also its ld.so, built
# by musl's own configure + Makefile against the NSI (tools/build_musl_so.sh),
# and the four probes linked against it. FAT image only: none is embedded in
# kernel.bin, so the kernel does not depend on them.
MUSL_SO       := build/musl-so/lib/libc.so
MUSL_SO_CF    := --target=x86_64-elf -ffreestanding -fPIC -fno-asynchronous-unwind-tables \
  -nostdinc -Wall -Wextra -Werror -Ibuild/musl-so/obj/include \
  -Ibuild/musl-so/tree/arch/x86_64 -Ibuild/musl-so/tree/arch/generic -Ibuild/musl-so/tree/include
MUSL_SO_CRT1  := build/musl-so/lib/Scrt1.o build/musl-so/lib/crti.o
MUSL_SO_CRTN  := build/musl-so/lib/crtn.o
P3B_ELFS      := build/p3b/libtest.so build/p3b/libtrel.so build/p3b/dynmain.elf build/p3b/dyntrel.elf build/p3b/dynshare.elf
$(MUSL_SO): tools/build_musl_so.sh $(MUSL_OVL)/syscall_overrides.h $(MUSL_OVL)/syscall_overrides_so.h $(MUSL_OVL)/__set_thread_area.s $(MUSL_SRC)
	bash tools/build_musl_so.sh
musl-so: $(MUSL_SO)
$(P3B_ELFS) &: $(MUSL_SO) user/libtest.c user/libtrel.c user/dynmain.c user/dyntrel.c user/dynshare.c Makefile
	@mkdir -p build/p3b
	clang $(MUSL_SO_CF) -c user/libtest.c -o build/p3b/libtest.o
	clang $(MUSL_SO_CF) -c user/libtrel.c -o build/p3b/libtrel.o
	clang $(MUSL_SO_CF) -c user/dynmain.c -o build/p3b/dynmain.o
	clang $(MUSL_SO_CF) -c user/dyntrel.c -o build/p3b/dyntrel.o
	clang $(MUSL_SO_CF) -c user/dynshare.c -o build/p3b/dynshare.o
	$(LD) -shared -soname libtest.so -z text -z noexecstack -o build/p3b/libtest.so build/p3b/libtest.o
	$(LD) -shared -soname libtrel.so -z notext -z noexecstack -o build/p3b/libtrel.so build/p3b/libtrel.o
	$(LD) -pie --dynamic-linker=/lib/ld-musl-x86_64.so.1 -z text -z noexecstack -o build/p3b/dynmain.elf \
	  $(MUSL_SO_CRT1) build/p3b/dynmain.o -Lbuild/musl-so/lib -lc build/p3b/libtest.so $(MUSL_SO_CRTN)
	$(LD) -pie --dynamic-linker=/lib/ld-musl-x86_64.so.1 -z text -z noexecstack -o build/p3b/dyntrel.elf \
	  $(MUSL_SO_CRT1) build/p3b/dyntrel.o -Lbuild/musl-so/lib -lc build/p3b/libtrel.so $(MUSL_SO_CRTN)
	$(LD) -pie --dynamic-linker=/lib/ld-musl-x86_64.so.1 -z text -z noexecstack -o build/p3b/dynshare.elf \
	  $(MUSL_SO_CRT1) build/p3b/dynshare.o -Lbuild/musl-so/lib -lc $(MUSL_SO_CRTN)
	@readelf -dW build/p3b/libtrel.so | grep -q TEXTREL || { echo "p3b: libtrel.so has no DT_TEXTREL (arm G would be vacuous)"; rm -f $(P3B_ELFS); exit 1; }
	@readelf -dW build/p3b/libtest.so | grep -q TEXTREL && { echo "p3b: libtest.so has DT_TEXTREL"; rm -f $(P3B_ELFS); exit 1; } || true
	@readelf -rW build/p3b/dynmain.elf | grep -q 'R_X86_64_GLOB_DAT.* lib_var' || { echo "p3b: dynmain reads lib_var without a GLOB_DAT (arm E would be vacuous)"; rm -f $(P3B_ELFS); exit 1; }
	@# libc.so must be the FIRST DT_NEEDED: musl's ld.so joins its own entry to the
	@# loaded list only when libc.so is asked for, and a library whose st_dev/st_ino
	@# equal a listed entry's is taken as already loaded. Needed first, libc.so is
	@# in the list when libtest.so (libtrel.so) is looked up, so a zero st_ino
	@# (mutant D10) makes it resolve to libc and arm D (G) go red.
	@for e in dynmain dyntrel; do \
	  n=$$(readelf -dW build/p3b/$$e.elf | grep -m1 NEEDED | sed 's/.*\[\(.*\)\]/\1/') ; \
	  [ "$$n" = libc.so ] || { echo "p3b: $$e's first DT_NEEDED is '$$n', not libc.so (arm D/G would not catch a zero st_ino)"; rm -f $(P3B_ELFS); exit 1; } ; done

# NET-B: build the lwIP core (third-party, -w) into build/lwip/liblwip.a
# from the pinned submodule + the PRADYOS port headers (third_party/lwip-port/).
# Archive only — linked into the kernel once the netif/net layer lands (NET-B 2+).
LWIP_DIR  := third_party/lwip
LWIP_PORT := third_party/lwip-port
LWIP_LIB  := build/lwip$(SAN)/liblwip.a
$(LWIP_LIB): tools/build_lwip.sh $(LWIP_PORT)/lwipopts.h $(LWIP_PORT)/arch/cc.h $(LWIP_PORT)/arch/sys_arch.h $(LWIP_DIR)/src/core/init.c $(wildcard $(LWIP_DIR)/src/core/*.c $(LWIP_DIR)/src/core/*/*.c $(LWIP_DIR)/src/include/*/*.h $(LWIP_DIR)/src/include/*/*/*.h) tools/lwip_src.sh $(wildcard $(LWIP_PORT)/patches/*.patch)
	LWIP_OUT=lwip$(SAN) LWIP_FLAGS='$(if $(SAN),$(SAN_FLAGS) $(KREL) -fno-omit-frame-pointer -include $(CURDIR)/kernel/san/local.h)' bash tools/build_lwip.sh
lwip: $(LWIP_LIB)

# Build the NEXUS kernel: 64-bit entry stub (NASM) + C main, linked flat at
# 0x10000 and objcopied to a raw binary the bootloader loads verbatim.
kernel: $(KERNEL_BIN)

# DDR-822: the user-source prerequisites are a WILDCARD, not a hand-written list.
#
# They used to be enumerated as $(USER_*_SRC) variables. That list named 17 of
# the 31 files in user/, so editing any of the other 14 — including every crypto
# probe (sha256test, hkdftest, lockboxtest, sigpipetest, x25519test) — did NOT
# rebuild the kernel image, and the next gate run silently tested the PREVIOUS
# binary. That is the DDR-791 stale-artefact trap built into the build system,
# and it cost a full misdiagnosis of DDR-820 before it was found.
#
# A wildcard cannot go stale when a probe is added. Nothing here should ever be
# a list a human has to remember to extend.
# DDR-825: the probe ELFs link kernel/crypto sources too, and the Makefile
# itself decides what gets linked. Neither was a prerequisite, so editing a
# crypto source — or the recipe that links it — produced "Nothing to be done"
# and the next gate silently tested the PREVIOUS binary. That is DDR-822 exactly,
# one directory over: the wildcard fixed user/ and stopped there.
#
# Caught when adding fe25519.c: `make image` reported success, build/fe25519_user.o
# did not exist, and the .elf on disk was the pre-change one.
# DDR-1032: user/*.asm belongs here. It was missing, so changing ANY assembly
# probe rebuilt nothing -- including the incbin'd ones, whose content genuinely
# changes kernel.bin. Measured: an edit to user/argtest.asm left kernel.bin
# bit-identical and the gate re-ran the OLD image, reproducing a fault that had
# already been fixed.
USER_ALL_SRCS := $(wildcard user/*.c) $(wildcard user/*.h) $(wildcard user/*.asm) \
                 $(wildcard user/include/*.h) \
                 $(wildcard kernel/crypto/*.c) $(wildcard kernel/crypto/*.h) \
                 Makefile

# DDR-833: kernel HEADERS are prerequisites too. Without this, editing a header
# (e.g. kernel/aether/aether.h) leaves `make image` reporting "Nothing to be done"
# and every gate then tests the PREVIOUS binary. That is DDR-822/825 a third time:
# the wildcard fixed user/, then kernel/crypto/, and stopped there both times.
KERNEL_HS := $(wildcard kernel/*.h) $(wildcard kernel/*/*.h) $(wildcard kernel/*/*/*.h)
# DDR-835: kernel SOURCES as a wildcard too. KERNEL_CS is a hand-maintained
# list, so a NEW .c file compiles (its rule is explicit) but never triggers a
# rebuild — `make image` says "Nothing to be done" and every gate tests the
# previous binary. That is DDR-822/825/833 a fourth time, and the fourth list
# to be fixed one entry at a time. A wildcard cannot go stale.
KERNEL_ALL_CS := $(wildcard kernel/*.c) $(wildcard kernel/*/*.c) $(wildcard kernel/*/*/*.c)

# DDR-1262: which kind of kernel is in build/. Changed only when SAN changes, so that asking for the
# other kind always builds it.
.PHONY: san-flag
build/san.flag: san-flag
	@mkdir -p build; echo 'SAN=$(SAN)' | cmp -s - $@ || echo 'SAN=$(SAN)' > $@

$(KERNEL_BIN): build/san.flag tools/kreloc/kreloc.py tools/probepack.py $(STAGE1_BIN) $(STAGE2_BIN) $(UEFI_EFI) $(KERNEL_ASMS) $(KERNEL_CS) $(KERNEL_ALL_CS) $(KERNEL_HS) $(KERNEL_LD) $(USER_ALL_SRCS) $(USER_C_LD) $(MUSL_LIB) $(MUSL_CRT) $(LWIP_LIB) $(wildcard third_party/lwip-port/*.[ch]) $(USER_LD)
	@mkdir -p build
	# Phase 5a: build the freestanding ring-3 programs and link each as its own
	# static ELF at 0x8000000000 (W^X: one R+X segment). user_image.asm then
	# incbin's both ELFs, so this MUST precede that assembly step.
	$(NASM) $(NASM_WERROR) -f elf64 $(USER_SRC) -o build/hello.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ELF) build/hello.o
	$(NASM) $(NASM_WERROR) -f elf64 $(USER_WX_SRC) -o build/wxviol.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_WX_ELF) build/wxviol.o
	$(NASM) $(NASM_WERROR) -f elf64 $(USER_SYS_SRC) -o build/systest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SYS_ELF) build/systest.o
	$(NASM) $(NASM_WERROR) -f elf64 $(USER_EXEC_SRC) -o build/exectest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_EXEC_ELF) build/exectest.o
	$(NASM) $(NASM_WERROR) -f elf64 $(USER_TLS_SRC) -o build/tlstest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_TLS_ELF) build/tlstest.o
	$(NASM) $(NASM_WERROR) -f elf64 $(USER_FPU_SRC) -o build/fputest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_FPU_ELF) build/fputest.o
	# PROC-D step 3: the first C program — compiled against the musl subset and
	# linked with crt1.o + libc.a using the 3-segment W^X C linker script.
	@bash tools/build/gen_nsi_header.sh   # DDR-869: NSI header, generated not copied
	$(CC) $(USER_SHIP_CFLAGS) -c $(USER_CMUSL_SRC) -o build/cmusl.o
	$(LD) -nostdlib -static -no-pie -T $(USER_C_LD) $(MUSL_CRT) build/cmusl.o $(MUSL_LIB) -o $(USER_CMUSL_ELF)
	# 5d: pradyos-init (PID 1), same musl-C link recipe as cmusl.
	$(CC) $(USER_SHIP_CFLAGS) -c $(USER_INIT_SRC) -o build/init.o
	$(LD) -nostdlib -static -no-pie -T $(USER_C_LD) $(MUSL_CRT) build/init.o $(MUSL_LIB) -o $(USER_INIT_ELF)
	# 5e: PRISM shell, same musl-C link recipe; embedded + loaded from SFS like init.
	$(CC) $(USER_SHIP_CFLAGS) -c $(USER_PRISM_SRC) -o build/prism.o
	$(LD) -nostdlib -static -no-pie -T $(USER_C_LD) $(MUSL_CRT) build/prism.o $(MUSL_LIB) -o $(USER_PRISM_ELF)
	# L6: AETHER daemon + agent template, same musl-C link recipe; embedded below
	# and loaded by the kernel (daemon from SFS like PRISM, agent via elf_load).
	$(CC) $(USER_SHIP_CFLAGS) -Ikernel/crypto -c $(USER_AETHERD_SRC) -o build/aether_daemon.o
	$(CC) $(USER_SHIP_CFLAGS) -Ikernel/crypto -c kernel/crypto/sha256.c -o build/sha256_ship.o
	$(LD) -nostdlib -static -no-pie -T $(USER_C_LD) $(MUSL_CRT) build/aether_daemon.o build/sha256_ship.o $(MUSL_LIB) -o $(USER_AETHERD_ELF)
	# optimised, unlike the rest: it draws 8 million dots a page
	$(CC) $(USER_SHIP_CFLAGS) -Os -c user/printd.c -o build/printd.o
	$(LD) -nostdlib -static -no-pie -T $(USER_C_LD) $(MUSL_CRT) build/printd.o $(MUSL_LIB) -o $(USER_PRINTD_ELF)
	$(CC) $(USER_SHIP_CFLAGS) $(USER_AGENT_DEFS) -Ikernel/crypto -c $(USER_AGENT_SRC) -o build/agent_base.o
	$(LD) -nostdlib -static -no-pie -T $(USER_C_LD) $(MUSL_CRT) build/agent_base.o build/sha256_ship.o $(MUSL_LIB) -o $(USER_AGENT_ELF)
	$(CC) $(USER_C_CFLAGS) -c $(USER_INPUT_SRC) -o build/inputtest.o
	$(LD) -nostdlib -static -no-pie -T $(USER_C_LD) $(MUSL_CRT) build/inputtest.o $(MUSL_LIB) -o $(USER_INPUT_ELF)
	$(CC) $(USER_SHIP_CFLAGS) -Os -c $(USER_COMP_SRC) -o build/compositor.o   # DDR-1251 2.1
	$(LD) -nostdlib -static -no-pie -T $(USER_C_LD) $(MUSL_CRT) build/compositor.o $(MUSL_LIB) -o $(USER_COMP_ELF)
	$(CC) $(USER_C_CFLAGS) -c $(USER_SURF_SRC) -o build/surfacetest.o
	$(LD) -nostdlib -static -no-pie -T $(USER_C_LD) $(MUSL_CRT) build/surfacetest.o $(MUSL_LIB) -o $(USER_SURF_ELF)
	# DDR-1027: the PRISM terminal window. musl-linked like the compositor -- it
	# uses printf for its sentinels and the Inter atlas for glyphs. NOT embedded in
	# the kernel image (no user_image.asm entry): it is spawned on demand by execve
	# from the FAT root, so the kernel never needs its own copy.
	$(CC) $(USER_SHIP_CFLAGS) -c $(USER_TERM_SRC) -o build/term.o
	$(LD) -nostdlib -static -no-pie -T $(USER_C_LD) $(MUSL_CRT) build/term.o $(MUSL_LIB) -o $(USER_TERM_ELF)
	# DDR-1249 part 2: on the FAT root, not in the kernel image; and smoke-vmm's guest.
	$(CC) $(USER_SHIP_CFLAGS) -Os -c user/vmm.c -o build/vmm.o
	$(LD) -nostdlib -static -no-pie -T $(USER_C_LD) $(MUSL_CRT) build/vmm.o $(MUSL_LIB) -o $(USER_VMM_ELF)
	$(CC) $(USER_SHIP_CFLAGS) -O2 -c user/qsim.c -o build/qsim.o
	$(LD) -nostdlib -static -no-pie -T $(USER_C_LD) $(MUSL_CRT) build/qsim.o $(MUSL_LIB) -o $(USER_QSIM_ELF)
	$(CC) --target=x86_64-elf -ffreestanding -fno-pic -fno-pie -mno-red-zone -mgeneral-regs-only \
	    -O2 -nostdinc -nostdlib -Wall -Wextra -Werror -c user/vmguest.c -o build/vmguest.o
	$(LD) -nostdlib -static -T user/vmguest.ld -o build/vmguest.elf build/vmguest.o
	# DDR-729/730: freestanding (no musl) so each stays a few KiB inside the kernel
	# image budget — links against user.ld's single R+X segment (no writable globals).
	$(CC) $(USER_C_CFLAGS) -c $(USER_SURFDESTROY_SRC) -o build/surfdestroytest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SURFDESTROY_ELF) build/surfdestroytest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_AGENTMETRICS_SRC) -o build/agentmetricstest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_AGENTMETRICS_ELF) build/agentmetricstest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_CAPNET_SRC) -o build/capnettest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_CAPNET_ELF) build/capnettest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_ROOTMNT_SRC) -o build/rootmounttest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ROOTMNT_ELF) build/rootmounttest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_FSRM_SRC) -o build/fsrmtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_FSRM_ELF) build/fsrmtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_FAT32MC_SRC) -o build/fat32mctest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_FAT32MC_ELF) build/fat32mctest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_NETHAMMER_SRC) -o build/nethammer.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_NETHAMMER_ELF) build/nethammer.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_MODKEYS_SRC) -o build/modkeystest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_MODKEYS_ELF) build/modkeystest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_STACKD_SRC) -o build/stackdemand.o
	$(LD) -nostdlib -static -no-pie -T $(USER_C_LD) $(MUSL_CRT) build/stackdemand.o $(MUSL_LIB) -o $(USER_STACKD_ELF)
	$(CC) $(USER_C_CFLAGS) -c $(USER_FTRUNC_SRC) -o build/ftrunctest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_FTRUNC_ELF) build/ftrunctest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_QUEUE_SRC) -o build/queuetest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_QUEUE_ELF) build/queuetest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_RENAME_SRC) -o build/renametest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_RENAME_ELF) build/renametest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_BENCH_SRC) -o build/benchtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_BENCH_ELF) build/benchtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_SYSINFO_SRC) -o build/sysinfotest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SYSINFO_ELF) build/sysinfotest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_TIME_SRC) -o build/timetest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_TIME_ELF) build/timetest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_DMESG_SRC) -o build/dmesgtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_DMESG_ELF) build/dmesgtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_KILL_SRC) -o build/killtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_KILL_ELF) build/killtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_SETNAME_SRC) -o build/setnametest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SETNAME_ELF) build/setnametest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_FUZZ_SRC) -o build/syscallfuzz.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_FUZZ_ELF) build/syscallfuzz.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_EGAUD_SRC) -o build/egressaudittest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_EGAUD_ELF) build/egressaudittest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_SOVEG_SRC) -o build/sovegresstest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SOVEG_ELF) build/sovegresstest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_PRIVNET_SRC) -o build/privacynettest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_PRIVNET_ELF) build/privacynettest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_BUDGET_SRC) -o build/budgettest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_BUDGET_ELF) build/budgettest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_RB_SRC) -o build/rbtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_RB_ELF) build/rbtest.o
	$(CC) $(USER_C_CFLAGS) -DDNS_PHASE=1 -c $(USER_DNS_SRC) -o build/dnstest1.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_DNS1_ELF) build/dnstest1.o
	$(CC) $(USER_C_CFLAGS) -DDNS_PHASE=2 -c $(USER_DNS_SRC) -o build/dnstest2.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_DNS2_ELF) build/dnstest2.o
	$(CC) $(USER_C_CFLAGS) -DDNS_PHASE=3 -c $(USER_DNS_SRC) -o build/dnstest3.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_DNS3_ELF) build/dnstest3.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_SIGPIPE_SRC) -o build/sigpipetest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SIGPIPE_ELF) build/sigpipetest.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c kernel/crypto/sha256.c -o build/sha256_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c $(USER_SHA256_SRC) -o build/sha256test.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SHA256_ELF) build/sha256test.o build/sha256_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c kernel/crypto/keccak.c -o build/keccak_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c $(USER_SHAKE_SRC) -o build/shaketest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SHAKE_ELF) build/shaketest.o build/keccak_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c kernel/crypto/mldsa.c -o build/mldsa_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -Iuser/include -c $(USER_MLDSA_SRC) -o build/mldsatest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_MLDSA_ELF) build/mldsatest.o build/mldsa_user.o build/keccak_user.o
	$(CC) $(USER_C_CFLAGS) -DE4W_PHASE=1 -c $(USER_E4W_SRC) -o build/e4wtest1.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_E4W1_ELF) build/e4wtest1.o
	$(CC) $(USER_C_CFLAGS) -DE4W_PHASE=2 -c $(USER_E4W_SRC) -o build/e4wtest2.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_E4W2_ELF) build/e4wtest2.o
	$(CC) $(USER_C_CFLAGS) -DE4W_PHASE=3 -c $(USER_E4W_SRC) -o build/e4wtest3.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_E4W3_ELF) build/e4wtest3.o
	$(CC) $(USER_C_CFLAGS) -DE4W_PHASE=4 -c $(USER_E4W_SRC) -o build/e4wtest4.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_E4W4_ELF) build/e4wtest4.o
	$(CC) $(USER_C_CFLAGS) -DTRIM_PHASE=1 -c $(USER_TRIM_SRC) -o build/trimtest1.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_TRIM1_ELF) build/trimtest1.o
	$(CC) $(USER_C_CFLAGS) -DTRIM_PHASE=2 -c $(USER_TRIM_SRC) -o build/trimtest2.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_TRIM2_ELF) build/trimtest2.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -DAUDIT_PHASE=1 -c $(USER_AUD_SRC) -o build/audittest1.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_AUD1_ELF) build/audittest1.o build/sha256_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -DAUDIT_PHASE=2 -c $(USER_AUD_SRC) -o build/audittest2.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_AUD2_ELF) build/audittest2.o build/sha256_user.o
	$(CC) $(USER_C_CFLAGS) -DSNAP_PHASE=1 -c $(USER_SNAP_SRC) -o build/snaptest1.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SNAP1_ELF) build/snaptest1.o
	$(CC) $(USER_C_CFLAGS) -DSNAP_PHASE=2 -c $(USER_SNAP_SRC) -o build/snaptest2.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SNAP2_ELF) build/snaptest2.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_DMNT_SRC) -o build/dmnttest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_DMNT_ELF) build/dmnttest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_COWP_SRC) -o build/cowpagetest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_COWP_ELF) build/cowpagetest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_PIPE_SRC) -o build/pipetest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_PIPE_ELF) build/pipetest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_CONW_SRC) -o build/conwritetest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_CONW_ELF) build/conwritetest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_LONG_SRC) -o build/longcall.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_LONG_ELF) build/longcall.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_KWAIT_SRC) -o build/killwait.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_KWAIT_ELF) build/killwait.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_PIPE_SRC) -o build/pipetest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_PIPE_ELF) build/pipetest.o
	$(CC) $(USER_C_CFLAGS) -DE4W_PHASE=5 -c $(USER_E4W_SRC) -o build/e4wtest5.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_E4W5_ELF) build/e4wtest5.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_DAC_SRC) -o build/dactest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_DAC_ELF) build/dactest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_SCF_SRC) -o build/scftest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SCF_ELF) build/scftest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_NS_SRC) -o build/nstest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_NS_ELF) build/nstest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_HOST_SRC) -o build/hosttest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_HOST_ELF) build/hosttest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_MNT_SRC) -o build/mnttest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_MNT_ELF) build/mnttest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_NETNS_SRC) -o build/netnstest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_NETNS_ELF) build/netnstest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_USERNS_SRC) -o build/usernstest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_USERNS_ELF) build/usernstest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_RGROUP_SRC) -o build/rgrouptest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_RGROUP_ELF) build/rgrouptest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_ML_SRC) -o build/memlimittest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ML_ELF) build/memlimittest.o
	$(CC) $(USER_SHIP_CFLAGS) -c $(USER_SSPT_SRC) -o build/ssptest.o
	$(LD) -nostdlib --strip-all -static -no-pie -T $(USER_C_LD) $(MUSL_CRT) build/ssptest.o $(MUSL_LIB) -o $(USER_SSPT_ELF)
	$(CC) $(USER_C_CFLAGS) $(ARGON2_CFLAGS) -c kernel/crypto/blake2b.c -o build/blake2b_user.o
	$(CC) $(USER_C_CFLAGS) $(ARGON2_CFLAGS) -c kernel/crypto/argon2.c -o build/argon2_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c $(USER_ARGON2_SRC) -o build/argon2test.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ARGON2_ELF) build/argon2test.o build/argon2_user.o build/blake2b_user.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_PTR_SRC) -o build/ptrtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_PTR_ELF) build/ptrtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_USBFAT_SRC) -o build/usbfattest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_USBFAT_ELF) build/usbfattest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_NET6_SRC) -o build/net6test.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_NET6_ELF) build/net6test.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_FW_SRC) -o build/fwtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_FW_ELF) build/fwtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_AUDIO_SRC) -o build/audiotest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_AUDIO_ELF) build/audiotest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_DISP_SRC) -o build/displaytest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_DISP_ELF) build/displaytest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_SUS_SRC) -o build/suspendtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SUS_ELF) build/suspendtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_BAT_SRC) -o build/batterytest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_BAT_ELF) build/batterytest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_TCH_SRC) -o build/touchtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_TCH_ELF) build/touchtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_KEYH_SRC) -o build/keyhelptest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_KEYH_ELF) build/keyhelptest.o
	$(NASM) -w+all $(NASM_WERROR) -f bin user/guest.asm -o build/guest.bin
	$(CC) $(USER_C_CFLAGS) -c $(USER_GUEST_SRC) -o build/guesttest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_GUEST_ELF) build/guesttest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_AROOT_SRC) -o build/agentroot.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_AROOT_ELF) build/agentroot.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_AUI_SRC) -o build/agentui.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_AUI_ELF) build/agentui.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_ATYPE_SRC) -o build/agenttype.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ATYPE_ELF) build/agenttype.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_ASHELL_SRC) -o build/agentshell.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ASHELL_ELF) build/agentshell.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_ATUNE_SRC) -o build/agenttune.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ATUNE_ELF) build/agenttune.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_AFAM_SRC) -o build/agentfam.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_AFAM_ELF) build/agentfam.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_AFILE_SRC) -o build/agentfile.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_AFILE_ELF) build/agentfile.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_CPUT_SRC) -o build/cputest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_CPUT_ELF) build/cputest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_FUZZX_SRC) -o build/fuzzexec.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_FUZZX_ELF) build/fuzzexec.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c $(USER_ALIAR_SRC) -o build/agentliar.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ALIAR_ELF) build/agentliar.o build/sha256_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c $(USER_RWATCH_SRC) -o build/rolewatch.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_RWATCH_ELF) build/rolewatch.o build/sha256_user.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_BOX_SRC) -o build/boxtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_BOX_ELF) build/boxtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_MAC_SRC) -o build/mactest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_MAC_ELF) build/mactest.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c $(USER_LOCKBOX_SRC) -o build/lockboxtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_LOCKBOX_ELF) build/lockboxtest.o build/sha256_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c kernel/crypto/hkdf.c -o build/hkdf_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c $(USER_HKDF_SRC) -o build/hkdftest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_HKDF_ELF) build/hkdftest.o build/hkdf_user.o build/sha256_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c kernel/crypto/fe25519.c -o build/fe25519_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c kernel/crypto/x25519.c -o build/x25519_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c $(USER_X25519_SRC) -o build/x25519test.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_X25519_ELF) build/x25519test.o build/x25519_user.o build/fe25519_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c kernel/crypto/sha512.c -o build/sha512_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c $(USER_SHA512_SRC) -o build/sha512test.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SHA512_ELF) build/sha512test.o build/sha512_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c kernel/crypto/aead.c -o build/aead_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c $(USER_AEAD_SRC) -o build/aeadtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_AEAD_ELF) build/aeadtest.o build/aead_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c kernel/crypto/ed25519.c -o build/ed25519_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c $(USER_ED25519_SRC) -o build/ed25519test.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ED25519_ELF) build/ed25519test.o build/ed25519_user.o build/fe25519_user.o build/sha512_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c kernel/crypto/acc.c -o build/acc_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c $(USER_ACC_SRC) -o build/acctest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ACC_ELF) build/acctest.o build/acc_user.o build/x25519_user.o build/fe25519_user.o build/hkdf_user.o build/sha256_user.o build/aead_user.o build/ed25519_user.o build/sha512_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -Ikernel/aether -c kernel/aether/ags.c -o build/ags_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -Ikernel/aether -c $(USER_AGS_SRC) -o build/agstest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_AGS_ELF) build/agstest.o build/ags_user.o build/ed25519_user.o build/fe25519_user.o build/sha256_user.o build/sha512_user.o
	$(CC) $(USER_C_CFLAGS) -Ikernel/crypto -c $(USER_ACCROT_SRC) -o build/accrottest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ACCROT_ELF) build/accrottest.o build/x25519_user.o build/fe25519_user.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_VAULT_SRC) -o build/vaulttest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_VAULT_ELF) build/vaulttest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_AMEM_SRC) -o build/agentmemtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_AMEM_ELF) build/agentmemtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_CKPT_SRC) -o build/ckpttest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_CKPT_ELF) build/ckpttest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_KILLAGENT_SRC) -o build/killagenttest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_KILLAGENT_ELF) build/killagenttest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_SDEP_SRC) -o build/spawndepthtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SDEP_ELF) build/spawndepthtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_DAG_SRC) -o build/actiondagtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_DAG_ELF) build/actiondagtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_AREAD_SRC) -o build/actionreadtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_AREAD_ELF) build/actionreadtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_ADEL_SRC) -o build/actiondeltest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ADEL_ELF) build/actiondeltest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_MPROT_SRC) -o build/mprotecttest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_MPROT_ELF) build/mprotecttest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_KILLB_SRC) -o build/killblocktest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_KILLB_ELF) build/killblocktest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_SIGSEM_SRC) -o build/sigsemtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SIGSEM_ELF) build/sigsemtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_SHM_SRC) -o build/shmtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SHM_ELF) build/shmtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_THR_SRC) -o build/threadtest.o
	# DDR-1197 P4b: pthr.h arms. -DPTHR_FREESTANDING only here: a freestanding
	# probe linked with $(USER_LD), never with $(MUSL_CRT)/$(MUSL_LIB) (D3).
	$(CC) $(USER_C_CFLAGS) -DPTHR_FREESTANDING -c $(USER_PTHR_SRC) -o build/pthrtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_THR_ELF) build/threadtest.o build/pthrtest.o
	$(CC) $(USER_C_CFLAGS) -Os -c $(USER_SCHED_SRC) -o build/schedtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SCHED_ELF) build/schedtest.o
	$(CC) $(USER_C_CFLAGS) -Os -c $(USER_SCHEDAGT_SRC) -o build/schedagt.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SCHEDAGT_ELF) build/schedagt.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_ACCM_SRC) -o build/accmodetest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ACCM_ELF) build/accmodetest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_DISK_SRC) -o build/disktest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_DISK_ELF) build/disktest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_DOMCAP_SRC) -o build/domcaptest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_DOMCAP_ELF) build/domcaptest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_LEDGER_SRC) -o build/ledgertest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_LEDGER_ELF) build/ledgertest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_SWAP_SRC) -o build/swaptest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SWAP_ELF) build/swaptest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_MEM_SRC) -o build/memtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_MEM_ELF) build/memtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_PC_SRC) -o build/pcachetest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_PC_ELF) build/pcachetest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_VFS_SRC) -o build/vfstest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_VFS_ELF) build/vfstest.o
	$(CC) $(USER_C_CFLAGS) -mgeneral-regs-only -c $(USER_FPUST_SRC) -o build/fpustate.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_FPUST_ELF) build/fpustate.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_SLOW_SRC) -o build/slowtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SLOW_ELF) build/slowtest.o
	nasm -Werror -f elf64 $(USER_ARGT_SRC) -o build/argtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ARGT_ELF) build/argtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_ARGV_SRC) -o build/argvtest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ARGV_ELF) build/argvtest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_DYN_SRC) -o build/dyntest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_DYN_ELF) build/dyntest.o
	# DDR-1189 A2: a static PIE (no PT_INTERP, RELATIVE relocations only, no text
	# relocation), one with a PT_INTERP, and one with a text relocation.
	$(CC) $(USER_PIE_CFLAGS) -c $(USER_PIE_SRC) -o build/dynpie.o
	$(LD) -pie --no-dynamic-linker -z text -z noexecstack --strip-all -o $(USER_PIE_ELF) build/dynpie.o
	$(CC) $(USER_PIE_CFLAGS) -c $(USER_PBAD_SRC) -o build/dynpint.o
	$(LD) -pie --dynamic-linker=/LIB/ABSENT.SO -z text -z noexecstack --strip-all -o $(USER_PINT_ELF) build/dynpint.o
	$(CC) $(USER_PIE_CFLAGS) -DDYN_TEXTREL -c $(USER_PBAD_SRC) -o build/dynptxt.o
	$(LD) -pie --no-dynamic-linker -z notext -z noexecstack --strip-all -o $(USER_PTXT_ELF) build/dynptxt.o
	# DDR-1189 A3 P3a-3: arm D0. ldtest has no dynamic relocations (the kernel
	# relocates nothing when an interpreter is present).
	$(CC) $(USER_PIE_CFLAGS) -c $(USER_LDT_SRC) -o build/ldtest.o
	$(LD) -pie --no-dynamic-linker -z text -z noexecstack --strip-all -o $(USER_LDT_ELF) build/ldtest.o
	$(CC) $(USER_PIE_CFLAGS) -DDYN_D0 -c $(USER_PIE_SRC) -o build/dynd0.o
	$(LD) -pie --dynamic-linker=/LIB/LDTEST.SO -z text -z noexecstack --strip-all -o $(USER_D0_ELF) build/dynd0.o
	$(LD) -pie --dynamic-linker=/DYNPINT.ELF -z text -z noexecstack --strip-all -o $(USER_PII_ELF) build/dynpint.o
	# DDR-1229: the test is the interpreter; the program only names it.
	$(CC) $(USER_PIE_CFLAGS) -c $(USER_ARGP_SRC) -o build/argpar.o
	$(LD) -pie --no-dynamic-linker -z text -z noexecstack --strip-all -o $(USER_ARGPSO_ELF) build/argpar.o
	$(LD) -pie --dynamic-linker=/LIB/ARGPAR.SO -z text -z noexecstack --strip-all -o $(USER_ARGP_ELF) build/dynpint.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_IPC_SRC) -o build/ipctest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_IPC_ELF) build/ipctest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_EXP_SRC) -o build/exptest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_EXP_ELF) build/exptest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_POLL_SRC) -o build/polltest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_POLL_ELF) build/polltest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_ASPW_SRC) -o build/actionspawntest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ASPW_ELF) build/actionspawntest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_AQRY_SRC) -o build/actionquerytest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_AQRY_ELF) build/actionquerytest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_AHYP_SRC) -o build/actionhypotest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_AHYP_ELF) build/actionhypotest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_AEXP_SRC) -o build/actionexptest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_AEXP_ELF) build/actionexptest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_AIPC_SRC) -o build/actionipctest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_AIPC_ELF) build/actionipctest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_CRW_SRC) -o build/coderewritetest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_CRW_ELF) build/coderewritetest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_ACH_SRC) -o build/auditchaintest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_ACH_ELF) build/auditchaintest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_INV_SRC) -o build/invarianttest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_INV_ELF) build/invarianttest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_RTCMONO_SRC) -o build/rtcmonotest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_RTCMONO_ELF) build/rtcmonotest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_METRIC_SRC) -o build/metrictest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_METRIC_ELF) build/metrictest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_SFSROOT_SRC) -o build/sfsroottest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_SFSROOT_ELF) build/sfsroottest.o
	$(CC) $(USER_C_CFLAGS) -c $(USER_BIGWRITE_SRC) -o build/bigwritetest.o
	$(LD) -nostdlib --strip-all -T $(USER_LD) -o $(USER_BIGWRITE_ELF) build/bigwritetest.o
	@for e in $(USER_FUZZX_ELF) $(USER_CPUT_ELF) $(USER_ALIAR_ELF) $(USER_AFAM_ELF) $(USER_RWATCH_ELF) $(USER_ATUNE_ELF) $(USER_ASHELL_ELF) $(USER_BOX_ELF) $(USER_AROOT_ELF) $(USER_AUI_ELF) $(USER_VMM_ELF) $(USER_PRINTD_ELF) $(USER_SSPT_ELF) $(USER_PIPE_ELF) $(USER_QUEUE_ELF) $(USER_KWAIT_ELF) $(USER_LONG_ELF) $(USER_CONW_ELF) $(USER_ELF) $(USER_WX_ELF) $(USER_SYS_ELF) $(USER_EXEC_ELF) $(USER_TLS_ELF) $(USER_FPU_ELF) $(USER_CMUSL_ELF) $(USER_INIT_ELF) $(USER_PRISM_ELF) $(USER_AETHERD_ELF) $(USER_AGENT_ELF) $(USER_INPUT_ELF) $(USER_COMP_ELF) $(USER_SURF_ELF) $(USER_SURFDESTROY_ELF) $(USER_AGENTMETRICS_ELF) $(USER_CAPNET_ELF) $(USER_ROOTMNT_ELF) $(USER_FSRM_ELF) $(USER_FAT32MC_ELF) $(USER_NETHAMMER_ELF) $(USER_MODKEYS_ELF) $(USER_FTRUNC_ELF) $(USER_RENAME_ELF) $(USER_STACKD_ELF) $(USER_BENCH_ELF) $(USER_SYSINFO_ELF) $(USER_TIME_ELF) $(USER_DMESG_ELF) $(USER_KILL_ELF) $(USER_SETNAME_ELF) $(USER_FUZZ_ELF) $(USER_SFSROOT_ELF) $(USER_BIGWRITE_ELF) $(USER_METRIC_ELF) $(USER_RTCMONO_ELF) $(USER_SOVEG_ELF) $(USER_EGAUD_ELF) $(USER_PRIVNET_ELF) $(USER_BUDGET_ELF) $(USER_RB_ELF) $(USER_DNS1_ELF) $(USER_DNS2_ELF) $(USER_DNS3_ELF) $(USER_SIGPIPE_ELF) $(USER_SHA256_ELF) $(USER_SHAKE_ELF) $(USER_LOCKBOX_ELF) $(USER_HKDF_ELF) $(USER_X25519_ELF) $(USER_SHA512_ELF) $(USER_AEAD_ELF) $(USER_ED25519_ELF) $(USER_ACC_ELF) $(USER_AREAD_ELF) $(USER_TERM_ELF) $(USER_MPROT_ELF) $(USER_KILLB_ELF) $(USER_SIGSEM_ELF) $(USER_SHM_ELF) $(USER_THR_ELF) $(USER_SCHED_ELF) $(USER_SCHEDAGT_ELF) $(USER_DISK_ELF) $(USER_DOMCAP_ELF) $(USER_LEDGER_ELF) $(USER_SWAP_ELF) $(USER_MEM_ELF) $(USER_PC_ELF) $(USER_VFS_ELF) $(USER_SLOW_ELF) $(USER_ARGT_ELF) $(USER_ARGV_ELF) $(USER_ARGP_ELF) $(USER_ARGPSO_ELF) $(USER_IPC_ELF) $(USER_DYN_ELF) $(USER_PIE_ELF) $(USER_PINT_ELF) $(USER_PTXT_ELF) $(USER_LDT_ELF) $(USER_D0_ELF) $(USER_PII_ELF) $(USER_ACCM_ELF); do test "$$(wc -c < $$e)" -le 262144 || { echo "$$e exceeds 256 KiB (EXEC_MAX user-ELF budget)"; exit 1; }; done
	@# DDR-1215 P1: the pack and the kernel's pins come from the same ELFs, here,
	@# so they cannot drift. The PX/PX2 packs are the gate's deliberately broken
	@# copies (one flipped byte; one table length a sector long). All three are
	@# .pack, not .img, so CI's build-tree upload carries them (ci.yml:236-239).
	@mkdir -p build/gen
	python3 tools/probepack.py --pack build/probes.pack --pins build/gen/probe_pins.h $(PROBEPACK_SPECS)
	python3 tools/probepack.py --pack build/probes_px.pack --flip hkdftest $(PROBEPACK_SPECS)
	python3 tools/probepack.py --pack build/probes_px2.pack --pad hkdftest $(PROBEPACK_SPECS)
	$(NASM) $(NASM_WERROR) -f elf64 arch/x86_64/user_image.asm    -o build/user_image.o
	$(NASM) $(NASM_WERROR) -f elf64 arch/x86_64/install_blobs.asm -o build/install_blobs.o   # DDR-1143
	$(NASM) $(NASM_WERROR) -f elf64 arch/x86_64/boot.asm          -o build/boot.o
	$(NASM) $(NASM_WERROR) -f elf64 arch/x86_64/cpu.asm           -o build/cpu.o
	$(NASM) $(NASM_WERROR) -f elf64 arch/x86_64/isr.asm           -o build/isr.o
	$(NASM) $(NASM_WERROR) -f elf64 arch/x86_64/context.asm       -o build/context.o
	$(NASM) $(NASM_WERROR) -f elf64 arch/x86_64/svm.asm           -o build/svm_enter.o
	$(NASM) $(NASM_WERROR) -f elf64 arch/x86_64/vmx.asm           -o build/vmx_enter.o
	$(NASM) $(NASM_WERROR) -f elf64 arch/x86_64/fast_memcpy.asm   -o build/fast_memcpy.o
	$(NASM) $(NASM_WERROR) -f elf64 arch/x86_64/uaccess_copy.asm  -o build/uaccess_copy.o
	$(NASM) $(NASM_WERROR) -f elf64 arch/x86_64/fast_memset.asm   -o build/fast_memset.o
	$(NASM) $(NASM_WERROR) -f elf64 arch/x86_64/ipc_copy.asm      -o build/ipc_copy.o
	$(NASM) $(NASM_WERROR) -f elf64 arch/x86_64/syscall_entry.asm -o build/syscall_entry.o
	$(NASM) $(NASM_WERROR) -f elf64 arch/x86_64/usermode.asm      -o build/usermode.o
	$(NASM) $(NASM_WERROR) -f elf64 arch/x86_64/ap_boot.asm       -o build/ap_boot.o
	$(NASM) $(NASM_WERROR) -f elf64 arch/x86_64/cpu_ctx.asm       -o build/cpu_ctx.o
	$(CC) $(KCFLAGS) $(NOCOV) $(KREL) -c kernel/main.c  -o build/main.o
	$(CC) $(KCFLAGS) -c kernel/console.c       -o build/console.o
	$(CC) $(KCFLAGS) -c kernel/idt.c           -o build/idt.o
	$(CC) $(KCFLAGS) -c kernel/irq.c           -o build/irq.o
	$(CC) $(KCFLAGS) -c kernel/mm/kreloc.c     -o build/kreloc.o
	$(CC) $(KCFLAGS) -c kernel/mm/pmm.c        -o build/pmm.o
	$(CC) $(KCFLAGS) -c kernel/mm/kheap.c      -o build/kheap.o
	$(CC) $(KCFLAGS) -c kernel/mm/vmm.c        -o build/vmm.o
	$(CC) $(KCFLAGS) -c kernel/mm/vmm_cow.c    -o build/vmm_cow.o
	$(CC) $(KCFLAGS) -c kernel/mm/mm.c         -o build/mm.o
	$(CC) $(KCFLAGS) -c kernel/mm/tlb.c        -o build/tlb.o
	$(CC) $(KCFLAGS) -c kernel/mm/swap.c       -o build/swap.o
	$(CC) $(KCFLAGS) -c kernel/mm/tlb_probe.c  -o build/tlb_probe.o
	$(CC) $(KCFLAGS) -c kernel/mm/uaccess.c    -o build/uaccess.o
	$(CC) $(KCFLAGS) -c kernel/cap.c           -o build/cap.o
	$(CC) $(KCFLAGS) -c kernel/cred.c          -o build/cred.o
	$(CC) $(KCFLAGS) -c kernel/mac.c           -o build/mac.o
	$(CC) $(KCFLAGS) -c kernel/harden.c        -o build/harden.o
	$(CC) $(KCFLAGS) -c kernel/proc/sched.c    -o build/sched.o
	$(CC) $(KCFLAGS) -c kernel/proc/tss.c      -o build/tss.o
	$(CC) $(KCFLAGS) -c kernel/proc/fd.c       -o build/fd.o
	$(CC) $(KCFLAGS) -c kernel/proc/pipe.c     -o build/pipe.o
	$(CC) $(KCFLAGS) -c kernel/proc/epoll.c    -o build/epoll.o
	$(CC) $(KCFLAGS) -c kernel/proc/signal.c   -o build/signal.o
	$(CC) $(KCFLAGS) -c kernel/proc/kmutex.c   -o build/kmutex.o
	$(CC) $(KCFLAGS) -c kernel/proc/futex.c    -o build/futex.o
	$(CC) $(KCFLAGS) -c kernel/proc/rcu.c      -o build/rcu.o
	$(CC) $(KCFLAGS) -c kernel/proc/lockdep.c  -o build/lockdep.o
	$(CC) $(KCFLAGS) -c kernel/proc/rgroup.c   -o build/rgroup.o
	$(CC) $(KCFLAGS) -c kernel/ipc/ipc.c       -o build/ipc.o
	$(CC) $(KCFLAGS) -c kernel/ipc/shm.c      -o build/shm.o
	$(CC) $(KCFLAGS) -c kernel/ipc/bcast.c     -o build/bcast.o
	$(CC) $(KCFLAGS) -c kernel/syscall/syscall.c -o build/syscall.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_io.c  -o build/sys_io.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_file.c -o build/sys_file.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_cred.c -o build/sys_cred.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_proc.c -o build/sys_proc.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_mmap.c -o build/sys_mmap.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_exec.c -o build/sys_exec.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_fork.c -o build/sys_fork.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_thread.c -o build/sys_thread.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_wait.c -o build/sys_wait.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_io_uring.c -o build/sys_io_uring.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/acpi/acpi.c       -o build/acpi.o
	$(CC) $(KCFLAGS) $(NOCOV) -Os -fno-jump-tables -c kernel/acpi/aml.c -o build/aml.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/acpi/acpi_os.c -o build/acpi_os.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/acpi/ec.c -o build/ec.o
	$(CC) $(KCFLAGS) -c kernel/acpi/battery.c -o build/battery.o
	$(CC) $(KCFLAGS) -c kernel/apic/lapic.c      -o build/lapic.o
	$(CC) $(KCFLAGS) -c kernel/apic/ioapic.c     -o build/ioapic.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/drivers/ahci/ahci.c -o build/ahci.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/drivers/net/e1000e.c -o build/e1000e.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/mm/numa.c -o build/numa.o
	$(CC) $(KCFLAGS) -c kernel/fs/pdrive/pdrive.c -o build/pdrive.o
	$(CC) $(KCFLAGS) -c kernel/arch/x86_64/pstate.c -o build/pstate.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/apic/smp.c        -o build/smp.o
	$(CC) $(KCFLAGS) -c kernel/apic/percpu.c     -o build/percpu.o
	$(CC) $(KCFLAGS) -c kernel/power/power.c     -o build/power.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/power/power_disk_test.c -o build/power_disk_test.o
	$(CC) $(KCFLAGS) -c kernel/lock_stat.c       -o build/lock_stat.o
	$(CC) $(KCFLAGS) $(NOCOV) -Ikernel/crypto -c kernel/crypto/keccak.c -o build/keccak.o
	$(CC) $(KCFLAGS) $(NOCOV) $(KREL) -c kernel/drivers/pcie/pcie.c           -o build/pcie.o
	$(CC) $(KCFLAGS) -c kernel/drivers/virtio/virtio_ring.c  -o build/virtio_ring.o
	$(CC) $(KCFLAGS) -c kernel/drivers/virtio/virtio.c       -o build/virtio.o
	$(CC) $(KCFLAGS) -c kernel/drivers/virtio/virtio_pci.c   -o build/virtio_pci.o
	$(CC) $(KCFLAGS) -c kernel/drivers/blk/blk.c             -o build/blk.o
	$(CC) $(KCFLAGS) -c kernel/drivers/blk/virtio_blk.c      -o build/virtio_blk.o
	$(CC) $(KCFLAGS) -c kernel/drivers/blk/ramdisk.c         -o build/ramdisk.o
	$(CC) $(KCFLAGS) -c kernel/drivers/blk/blk_part.c        -o build/blk_part.o
	$(CC) $(KCFLAGS) -c kernel/kimg.c                       -o build/kimg.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/install/install.c             -o build/install.o   # DDR-1143
	$(CC) $(KCFLAGS) -c kernel/drivers/net/virtio_net.c     -o build/virtio_net.o
	$(CC) $(KCFLAGS) -c kernel/drivers/net/netbuf.c         -o build/netbuf.o
	$(CC) $(KCFLAGS) -c kernel/drivers/gpu/virtio_gpu.c     -o build/virtio_gpu.o
	$(CC) $(KCFLAGS) -c kernel/drivers/gpu/display.c        -o build/display.o
	$(CC) $(KCFLAGS) -c kernel/drivers/gpu/vga.c            -o build/vga.o
	$(CC) $(KCFLAGS) -c kernel/drivers/nvme/nvme.c          -o build/nvme.o
	$(CC) $(KCFLAGS) -c kernel/drivers/audio/hda.c           -o build/hda.o
	$(CC) $(KCFLAGS) -c kernel/drivers/audio/hda_codec.c     -o build/hda_codec.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_audio.c        -o build/sys_audio.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_vm.c           -o build/sys_vm.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_shell.c        -o build/sys_shell.o
	$(CC) $(KCFLAGS) -c kernel/virt/vm.c                  -o build/vm.o
	$(CC) $(KCFLAGS) -c kernel/virt/svm.c                 -o build/svm.o
	$(CC) $(KCFLAGS) -c kernel/virt/vmx.c                 -o build/vmx.o
	$(CC) $(KCFLAGS) -c kernel/drivers/usb/xhci.c           -o build/xhci.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/drivers/usb/usb_desc.c       -o build/usb_desc.o
	$(CC) $(KCFLAGS) -c kernel/drivers/usb/usb_kbd.c        -o build/usb_kbd.o
	$(CC) $(KCFLAGS) -c kernel/drivers/usb/usb_mouse.c      -o build/usb_mouse.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/drivers/usb/usb_hub.c        -o build/usb_hub.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/drivers/usb/usb_scsi.c       -o build/usb_scsi.o
	$(CC) $(KCFLAGS) -c kernel/drivers/usb/usb_disk.c       -o build/usb_disk.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/drivers/usb/usb_disk_test.c  -o build/usb_disk_test.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/drivers/usb/usb_vol.c        -o build/usb_vol.o
	$(CC) $(KCFLAGS) -c kernel/drivers/input/ps2kbd.c       -o build/ps2kbd.o
	$(CC) $(KCFLAGS) -c kernel/drivers/input/ps2mouse.c     -o build/ps2mouse.o
	$(CC) $(KCFLAGS) -c kernel/drivers/input/pointer.c      -o build/pointer.o
	$(CC) $(KCFLAGS) -c kernel/drivers/input/touch.c        -o build/touch.o
	$(CC) $(KCFLAGS) -c kernel/drivers/input/keyhelp.c      -o build/keyhelp.o
	$(CC) $(KCFLAGS) -c kernel/drivers/input/virtio_input.c -o build/virtio_input.o
	$(CC) $(KCFLAGS) -c kernel/drivers/rtc/rtc.c            -o build/rtc.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/drivers/fwcfg/fwcfg.c        -o build/fwcfg.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/probe/probepack.c            -o build/probepack.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/crypto/sha256.c              -o build/sha256.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/crypto/sha512.c              -o build/sha512.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/crypto/fe25519.c             -o build/fe25519.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/crypto/x25519.c              -o build/x25519.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/crypto/hkdf.c                -o build/hkdf.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/crypto/aead.c                -o build/aead.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/crypto/ed25519.c             -o build/ed25519.o
	$(CC) $(KCFLAGS) -c kernel/crypto/acc.c                 -o build/acc.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_acc.c            -o build/sys_acc.o
	$(CC) $(KCFLAGS) -Ikernel/aether -c kernel/aether/ags.c -o build/ags.o
	$(CC) $(KCFLAGS) -Ikernel/aether -c kernel/syscall/sys_ags.c -o build/sys_ags.o
	$(CC) $(KCFLAGS) -Ikernel/aether -c kernel/aether/vault.c -o build/vault.o
	$(CC) $(KCFLAGS) -Ikernel/aether -c kernel/syscall/sys_vault.c -o build/sys_vault.o
	$(CC) $(KCFLAGS) -Ikernel/aether -c kernel/aether/agentmem.c -o build/agentmem.o
	$(CC) $(KCFLAGS) -Ikernel/aether -c kernel/syscall/sys_agentmem.c -o build/sys_agentmem.o
	$(CC) $(KCFLAGS) -Ikernel/aether -c kernel/syscall/sys_checkpoint.c -o build/sys_checkpoint.o
	$(CC) $(KCFLAGS) -Ikernel/aether -c kernel/syscall/sys_rewrite.c -o build/sys_rewrite.o
	$(CC) $(KCFLAGS) -Ikernel/aether -c kernel/aether/experiment.c -o build/experiment.o
	$(CC) $(KCFLAGS) -Ikernel/aether -c kernel/syscall/sys_experiment.c -o build/sys_experiment.o
	$(CC) $(KCFLAGS) -Ikernel/aether -Ikernel/crypto -c kernel/syscall/sys_audit.c -o build/sys_audit.o
	$(CC) $(KCFLAGS) -Ikernel/drivers/blk -c kernel/syscall/sys_disk.c -o build/sys_disk.o
	$(CC) $(KCFLAGS) -Ikernel/aether -Ikernel/crypto -c kernel/syscall/sys_ledger.c -o build/sys_ledger.o
	$(CC) $(KCFLAGS) $(NOCOV) -Ikernel/crypto -c kernel/crypto/mldsa.c -o build/mldsa.o
	$(CC) $(KCFLAGS) -c kernel/drivers/rng/virtio_rng.c     -o build/virtio_rng.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/crypto/aslr.c               -o build/aslr.o
	$(CC) $(KCFLAGS) -c kernel/fs/vfs/vfs.c                  -o build/vfs.o
	$(CC) $(KCFLAGS) -c kernel/fs/vfs/textcache.c            -o build/textcache.o
	$(CC) $(KCFLAGS) -c kernel/fs/fat32/fat32.c             -o build/fat32.o
	$(CC) $(KCFLAGS) -c kernel/fs/sfs/sfs.c                 -o build/sfs.o
	$(CC) $(KCFLAGS) -c kernel/fs/sfs/lz4.c                 -o build/lz4.o
	$(CC) $(KCFLAGS) -c kernel/fs/ext4/ext4.c              -o build/ext4.o
	$(CC) $(KCFLAGS) -c kernel/exec/elf.c                  -o build/elf.o
	$(CC) $(KCFLAGS) -c kernel/string.c        -o build/string.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/san/san.c       -o build/san.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/san/san_test.c  -o build/san_test.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/san/ub.c        -o build/ub.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/san/ub_test.c   -o build/ub_test.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/san/race.c      -o build/race.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/san/race_test.c -o build/race_test.o
	$(CC) $(KCFLAGS) $(NOCOV) -c kernel/san/cov.c      -o build/cov.o
	$(CC) $(KCFLAGS) -c kernel/san/fuzz_bug.c  -o build/fuzz_bug.o
	$(CC) $(KCFLAGS) -c kernel/arch/x86_64/cpu_mitigations.c -o build/cpu_mitigations.o
	$(CC) $(KCFLAGS) -c kernel/vdso/vdso_page.c -o build/vdso_page.o
	$(CC) $(KCFLAGS) -c kernel/aether/metric_page.c -o build/metric_page.o
	$(CC) $(KCFLAGS) -c kernel/aether/aether.c            -o build/aether.o
	$(CC) $(KCFLAGS) -c kernel/aether/aether_queue.c      -o build/aether_queue.o
	$(CC) $(KCFLAGS) -c kernel/aether/tune.c              -o build/tune.o
	$(CC) $(KCFLAGS) -c kernel/aether/aether_audit.c      -o build/aether_audit.o
	$(CC) $(KCFLAGS) -c kernel/aether/aether_auditlog.c   -o build/aether_auditlog.o
	$(CC) $(KCFLAGS) -c kernel/aether/aether_mem.c        -o build/aether_mem.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_aether.c       -o build/sys_aether.o
	$(CC) $(KCFLAGS) -I$(LWIP_PORT) -c kernel/syscall/sys_socket.c -o build/sys_socket.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_fb.c            -o build/sys_fb.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_input.c        -o build/sys_input.o
	$(CC) $(KCFLAGS) -c kernel/syscall/sys_surface.c      -o build/sys_surface.o
	# NET-B: the lwIP-port glue (first-party, -Werror) — lwIP headers via -isystem
	# (no warnings from them), our shims via -I, -nostdlibinc drops host glibc.
	$(CC) $(KCFLAGS) -nostdlibinc -I$(LWIP_PORT) -isystem $(LWIP_DIR)/src/include -c third_party/lwip-port/lwip_port.c -o build/lwip_port.o
	$(CC) $(KCFLAGS) -nostdlibinc -I$(LWIP_PORT) -isystem $(LWIP_DIR)/src/include -c third_party/lwip-port/fw.c -o build/fw.o
	$(LD) -nostdlib --emit-relocs -T $(KERNEL_LD) -o $(KERNEL_ELF) $(KERNEL_OBJS) $(LWIP_LIB)
	@# DDR-1179 A1: the KASLR relocation table. --emit-relocs keeps the link's
	@# relocations in kernel.elf; kreloc.py encodes the 64/32S fields (an unknown
	@# type, an overflow or a count that disagrees with llvm-readelf fails the
	@# build), objcopy writes it into .kreloc, and --verify decodes it back OUT
	@# OF THE SECTION. kernel.bin carries it; nothing applies it yet (slot 0).
	python3 tools/kreloc/kreloc.py $(KERNEL_ELF) build/kreloc.bin \
	    --reserve $$(awk '/^#define KRELOC_RESERVE/ { print $$3 }' kernel/mm/kreloc.h) \
	    --expect $$(llvm-readelf -rW $(KERNEL_ELF) | grep -cE ' R_X86_64_(64|32S) ')
	$(OBJCOPY) --update-section .kreloc=build/kreloc.bin $(KERNEL_ELF)
	python3 tools/kreloc/kreloc.py --verify $(KERNEL_ELF)
	$(OBJCOPY) -O binary $(KERNEL_ELF) $(KERNEL_BIN)
	@# DDR-1179 A2: the same objects linked 2 MiB higher must equal kernel.bin
	@# after boot.asm's applier runs over it with a 2 MiB slide (kreloc.py
	@# replays that loop). Proves the table complete on every build.
	sed 's/^KERNEL_VBASE = 0xFFFFFFFF80000000;/KERNEL_VBASE = 0xFFFFFFFF80200000;/' $(KERNEL_LD) > build/kernel-slid.ld
	grep -q '^KERNEL_VBASE = 0xFFFFFFFF80200000;' build/kernel-slid.ld
	$(LD) -nostdlib --emit-relocs -T build/kernel-slid.ld -o build/kernel-slid.elf $(KERNEL_OBJS) $(LWIP_LIB)
	$(OBJCOPY) --update-section .kreloc=build/kreloc.bin build/kernel-slid.elf
	$(OBJCOPY) -O binary build/kernel-slid.elf build/kernel-slid.bin
	@# A failed slide check removes kernel.bin, so a re-run of make rebuilds it
	@# instead of packaging the rejected binary (CodeRabbit on #169).
	python3 tools/kreloc/kreloc.py --slide-check $(KERNEL_ELF) $(KERNEL_BIN) build/kernel-slid.bin 0x200000 \
	    || { rm -f $(KERNEL_BIN); exit 1; }
	@test "$$(wc -c < $(KERNEL_BIN))" -le 1900544 || { echo "kernel.bin exceeds 1,900,544 B — the stage-2 read window (58x64 sectors from LBA 17; DDR-733, raised by DDR-827, DDR-960, DDR-1183, its A1, A2, A3, A4, A5 and A6). Raise the chunk count in boot/stage2/stage2.asm (with KIMG_SIZE and this gate: the assertion below checks they agree). The 2 MiB disk image does NOT need to grow until 63 chunks. The kernel window is 4 MiB since DDR-1183 A2 (PT_HI and PT_HI2, ceiling 0x800000, checked next)."; exit 1; }
	@c=$$(sed -n 's/^ *mov cx, \([0-9]*\) *; DDR-1183.*/\1/p' $(STAGE2_SRC)); \
	 k=$$(sed -n 's/^KIMG_SIZE *equ \([0-9]*\) \* 0x8000.*/\1/p' $(STAGE2_SRC)); \
	 g=$$(sed -n 's/.*wc -c < $$(KERNEL_BIN))" -le \([0-9]*\) .*/\1/p' Makefile); \
	 test -n "$$c" && test -n "$$g" && test "$$c" = "$$k" && test $$(( c * 32768 )) -eq "$$g" || { echo "DDR-1183: the stage-2 chunk count ($$c), its KIMG_SIZE ($$k) and the size gate ($$g B, the -le above) disagree. They are ONE number: chunks x 64 sectors x 512 B. Change all three together."; exit 1; }
	@end=$$($(NM) $(KERNEL_ELF) | awk '$$3 == "__bss_end" { print $$1 }'); \
	 case "$$end" in ffffffff8*) ;; *) echo "kernel: __bss_end ($$end) is not in the -2 GiB kernel window (DDR-1183 A2.5)"; exit 1;; esac; \
	 phys=$$(( 0x$${end#ffffffff} - 0x80000000 + 0x400000 )); \
	 test $$phys -le $$(( 0x800000 )) || { echo "kernel image+BSS ends at phys $$phys, past 0x800000 — the 4 MiB PT_HI+PT_HI2 higher-half span (DDR-733, DDR-1183 A2), where KIMG_PHYS begins. Extend the span in boot/stage2/stage2.asm, boot/uefi/loader.c, kernel/mm/vmm.c (vmm_protect_kernel) and kernel/kimg.c together."; exit 1; }
	@echo "kernel: $(KERNEL_BIN) ($$(wc -c < $(KERNEL_BIN)) bytes)"

# Lay the three artifacts onto a 1 MiB raw disk at fixed LBAs:
#   LBA 0  stage1 (512 B MBR)   LBA 1  stage2 (<= 16 sectors)   LBA 17  kernel
# Stage 1 loads 16 sectors of Stage 2; Stage 2 bounce-loads 58x64 sectors of the
# kernel from LBA 17 to 4 MiB (DDR-733, window raised by DDR-960, DDR-1183 and its A1-A6) — LBAs
# hard-coded in the asm, match here.
image: $(IMG)

# DDR-1143 sec.10.9: stage1/stage2 are their own targets now, because the
# kernel embeds them (SYS_INSTALL writes them to the installed disk) and so they
# must exist BEFORE $(KERNEL_BIN) links. Neither depends on the kernel.
$(STAGE1_BIN): $(STAGE1_SRC)
	@mkdir -p build
	$(NASM) $(NASM_WERROR) -f bin $(STAGE1_SRC) -o $(STAGE1_BIN)
	@test "$$(wc -c < $(STAGE1_BIN))" -eq 512 || { echo "stage1.bin is not 512 bytes (got $$(wc -c < $(STAGE1_BIN)))"; rm -f $(STAGE1_BIN); exit 1; }

$(STAGE2_BIN): $(STAGE2_SRC)
	@mkdir -p build
	$(NASM) $(NASM_WERROR) -f bin $(STAGE2_SRC) -o $(STAGE2_BIN)
	@test "$$(wc -c < $(STAGE2_BIN))" -le 8192 || { echo "stage2.bin exceeds 8 KiB; Stage 1 only loads 16 sectors"; rm -f $(STAGE2_BIN); exit 1; }

$(IMG): $(STAGE1_BIN) $(STAGE2_BIN) $(KERNEL_BIN)
	@mkdir -p build
	truncate -s 2M $(IMG)          # DDR-827: 1M->2M. DDR-960: this does NOT have to
	                               # move with every chunk-count raise — from LBA 17
	                               # a 2 MiB image holds 2,088,448 B, so it covers up
	                               # to 63 chunks. The 52-chunk window (DDR-1183) reads
	                               # to LBA 3345, clear of DDR-831's scratch sector 4095.
	dd if=$(STAGE1_BIN) of=$(IMG) bs=512 seek=0  conv=notrunc status=none
	dd if=$(STAGE2_BIN) of=$(IMG) bs=512 seek=1  conv=notrunc status=none
	dd if=$(KERNEL_BIN) of=$(IMG) bs=512 seek=17 conv=notrunc status=none
	@echo "image: $(IMG) (stage1 $$(wc -c < $(STAGE1_BIN))B, stage2 $$(wc -c < $(STAGE2_BIN))B, kernel $$(wc -c < $(KERNEL_BIN))B)"
# DDR-831: blk_selftest writes a scratch sector at BLK_SCRATCH_LBA (4095, the last
# sector of the 2 MiB image) and QEMU PERSISTS that write into the image file. If
# the kernel's on-disk extent ever reaches that sector, the self-test corrupts the
# kernel — including the probe ELFs incbin'd into .rodata — for every later boot.
# That was OPEN-11: the old literal LBA 1500 was chosen when the kernel was capped
# at 512 sectors, and DDR-827 grew the kernel to ~1666 sectors without anything
# failing. A comment cannot fail a build; this check can.
	@kend=$$(( 17 + ( ($$(wc -c < $(KERNEL_BIN)) + 511) / 512 ) )); \
	 test "$$kend" -lt 4095 || { \
	   echo "kernel reaches LBA $$kend, at or past the blk_selftest scratch sector 4095 (DDR-831)."; \
	   echo "The self-test would write into the kernel image and QEMU would persist it."; \
	   echo "Grow the image and move BLK_SCRATCH_LBA in kernel/main.c together."; exit 1; }
	@echo "image: kernel ends at LBA $$(( 17 + ( ($$(wc -c < $(KERNEL_BIN)) + 511) / 512 ) )), scratch sector 4095 — clear (DDR-831)"

# A FAT32 data disk (with known files) for the VFS/FAT32 self-test. 64 MiB is
# above the FAT32 minimum. Uses dosfstools (mkfs.fat) + mtools (mcopy/mmd).
# `fat-image` is phony so every FS gate starts from a FRESH volume — the kernel
# write test creates /KOUT.TXT, which must not already exist on a second run.
FAT_IMG := build/fat.img

# DDR-973: depends on the kernel build because that is what produces
# $(USER_CMUSL_ELF), which the recipe now mcopy's onto the volume. Without
# this a parallel `make -j smoke-...` could run the recipe before the ELF exists.
fat-image: $(KERNEL_BIN) $(P3B_ELFS)
	@mkdir -p build
	dd if=/dev/zero of=$(FAT_IMG) bs=1M count=64 status=none
	mkfs.fat -F 32 -n PRADYOS $(FAT_IMG) >/dev/null
	printf 'PRADYOS filesystem works!' > build/hello.txt
	mcopy -i $(FAT_IMG) build/hello.txt ::/HELLO.TXT
	mmd   -i $(FAT_IMG) ::/DOCS ::/SPOOL
	printf 'nested file ok' > build/note.txt
	mcopy -i $(FAT_IMG) build/note.txt ::/DOCS/NOTE.TXT
	printf 'long name read works' > build/longname.txt
	mcopy -i $(FAT_IMG) build/longname.txt ::/LongFileName.txt
	# DDR-787: a file LARGER than PIPE_SIZE (4096), with distinct first/last
	# markers, so `cat /BIG8K.TXT | cat` can prove byte-exact pipe delivery. Before
	# blocking pipe writes this truncated at 4096 and BIGTAIL-e5v never arrived.
	# 200 lines ~= 7.8 KiB: comfortably past PIPE_SIZE while staying quick enough
	# that smoke-shell keeps a wide margin inside its (unraised) 60 s window.
	printf 'BIGHEAD-e5v\n' > build/big8k.txt
	for i in $$(seq 1 200); do printf 'pipe payload line %03d 0123456789abcdef\n' $$i >> build/big8k.txt; done
	printf 'BIGTAIL-e5v\n' >> build/big8k.txt
	mcopy -i $(FAT_IMG) build/big8k.txt ::/BIG8K.TXT
	# DDR-973: the FAT32 multi-cluster read fixtures. mkfs.fat -F32 over 64 MiB
	# lands on 1 sector per cluster, so 64 KiB is 128 clusters and the 30,488-byte
	# cmusl image is 60 -- both well past the 16-cluster reach of /BIG8K.TXT.
	# byte n = (7n + 3 + 31*(n >> 8)) & 0xFF. The 31*(n>>8) term is load-bearing:
	# plain (7n+3)&0xFF has period 256, so with 512-byte clusters every cluster
	# would hold IDENTICAL bytes and a chain repeat would read back perfectly --
	# a mutant proving exactly that passed the first cut of this gate (DDR-973 sec.6).
	# 31 is invertible mod 256, so all 256 blocks of the 64 KiB file are distinct.
	# python3 (not printf) because the data contains NULs, which command
	# substitution would eat; mkfs.fat + mtools are already hard deps of this recipe.
	python3 -c "import sys; sys.stdout.buffer.write(bytes(((7*n+3+31*(n>>8))&0xFF) for n in range(65536)))" > build/bigpat.bin
	mcopy -i $(FAT_IMG) build/bigpat.bin ::/BIGPAT.BIN
	# Arm C's target: the LARGE musl-C ELF ADR-024 sec.D5 named. Copied, not rebuilt,
	# so the gate execve's the same image the kernel already loads from SFS at boot.
	mcopy -i $(FAT_IMG) $(USER_CMUSL_ELF) ::/CMUSL.ELF
	# DDR-1027: Ctrl+Alt+T execve's /TERM.ELF from the compositor, and the terminal
	# then execve's /PRISM.ELF as its child. Both resolve against the PROCESS root,
	# which is the FAT volume (vfs_set_default_mnt) -- the same root /EXECTEST.ELF
	# sits on and that systest's execve is already proven against. PRISM.ELF also
	# exists on the SFS root, written there by user_boot_from_sfs at boot; this is a
	# second copy on the volume execve actually resolves against, not a move.
	mcopy -i $(FAT_IMG) $(USER_TERM_ELF) ::/TERM.ELF
	mcopy -i $(FAT_IMG) $(USER_PRISM_ELF) ::/PRISM.ELF
	mcopy -i $(FAT_IMG) $(USER_VMM_ELF) ::/VMM.ELF
	mcopy -i $(FAT_IMG) $(USER_QSIM_ELF) ::/QSIM.ELF
	# DDR-1032: the execve argv/envp receiver, on the volume execve resolves against.
	mcopy -i $(FAT_IMG) $(USER_ARGT_ELF) ::/ARGTEST.ELF
	# DDR-1229: runs itself again and again through execve, on every CPU.
	mcopy -i $(FAT_IMG) $(USER_ARGP_ELF) ::/ARGPAR.ELF
	# DDR-1225 P5b: smoke-memlimit's probe execs its own image from here.
	mcopy -i $(FAT_IMG) $(USER_ML_ELF) ::/MEMLIM.ELF
	mcopy -i $(FAT_IMG) $(USER_SSPT_ELF) ::/SSPTEST.ELF
	# DDR-1250: smoke-fpu-state's program starts itself once more through execve.
	mcopy -i $(FAT_IMG) $(USER_FPUST_ELF) ::/FPUSTATE.ELF
	# DDR-1189 A1: smoke-dynlink's probe execs its own image from here.
	mcopy -i $(FAT_IMG) $(USER_DYN_ELF) ::/DYNTEST.ELF
	# DDR-1189 A2: arm C's static PIE and the two images it must see refused.
	mcopy -i $(FAT_IMG) $(USER_PIE_ELF) ::/DYNPIE.ELF
	mcopy -i $(FAT_IMG) $(USER_PINT_ELF) ::/DYNPINT.ELF
	mcopy -i $(FAT_IMG) $(USER_PTXT_ELF) ::/DYNPTXT.ELF
	mmd   -i $(FAT_IMG) ::/LIB
	mcopy -i $(FAT_IMG) $(USER_LDT_ELF) ::/LIB/LDTEST.SO
	mcopy -i $(FAT_IMG) $(USER_ARGPSO_ELF) ::/LIB/ARGPAR.SO
	mcopy -i $(FAT_IMG) $(USER_D0_ELF) ::/DYND0.ELF
	mcopy -i $(FAT_IMG) $(USER_PII_ELF) ::/DYNPII.ELF
	# DDR-1189 A5 (C1.6 P3b): musl's ld.so/libc.so at the path PT_INTERP names
	# (long name; FAT32 matches it case-insensitively), the two libraries on its
	# default search path, and the two programs (arms D, E, G).
	mcopy -i $(FAT_IMG) $(MUSL_SO) ::/LIB/ld-musl-x86_64.so.1
	mcopy -i $(FAT_IMG) build/p3b/libtest.so ::/LIB/libtest.so
	mcopy -i $(FAT_IMG) build/p3b/libtrel.so ::/LIB/libtrel.so
	mcopy -i $(FAT_IMG) build/p3b/dynmain.elf ::/DYNMAIN.ELF
	mcopy -i $(FAT_IMG) build/p3b/dynshare.elf ::/DYNSHARE.ELF
	mcopy -i $(FAT_IMG) build/p3b/dyntrel.elf ::/DYNTREL.ELF
	mcopy -i $(FAT_IMG) $(USER_SLOW_ELF) ::/SLOWTEST.ELF
	# DDR-761: the AETHER boot policy moved OFF the FAT boot volume — the daemon now
	# reads /etc/aether/config on the SFS root (kernel-provisioned; DDR-760). The old
	# FAT /AETHER.CFG (DDR-732/734) is retired here.
	@echo "fat: $(FAT_IMG) (FAT32, /HELLO.TXT, /DOCS/NOTE.TXT, /LongFileName.txt, /BIG8K.TXT, /BIGPAT.BIN, /CMUSL.ELF, /TERM.ELF, /PRISM.ELF, /VMM.ELF, /QSIM.ELF)"

# A blank 16 MiB disk for the SFS self-test; the kernel formats it as SFS in
# place (in-kernel mkfs) then mounts it. Phony so each gate starts blank.
SFS_IMG := build/sfs.img

sfs-image:
	@mkdir -p build
	dd if=/dev/zero of=$(SFS_IMG) bs=1M count=16 status=none
	@echo "sfs: $(SFS_IMG) (16 MiB blank — kernel formats in place)"

# Host SFS image writer + read-back verifier (DDR-767). Both #include the kernel's
# sfs.h so their on-disk structs + FNV-1a name hash are byte-identical to the
# kernel reader — no format drift. Built with the host cc (like mkfs.fat/mtools).
MKFS_SFS      := build/mkfs.sfs
SFS_READBACK  := build/sfs_readback
MKFS_SFS_IMG  := build/mkfs_sfs.img
SFS_PERSIST_MARK := PRADYOS SFS persistence marker: DDR-767 OK

$(MKFS_SFS): tools/mkfs_sfs/mkfs_sfs.c kernel/fs/sfs/sfs.h
	@mkdir -p build
	cc -O2 -Wall -Wextra -Ikernel/fs/sfs -Ikernel/fs/pdrive -o $@ $<

$(SFS_READBACK): tools/mkfs_sfs/sfs_readback.c kernel/fs/sfs/sfs.h
	@mkdir -p build
	cc -O2 -Wall -Wextra -Ikernel/fs/sfs -Ikernel/fs/pdrive -o $@ $<

# Host round-trip gate: mkfs.sfs writes an image provisioning /PERSIST.TXT, and
# sfs_readback (kernel sfs.h structs + the kernel's leaf-scan/inode/extent read
# path) recovers it byte-for-byte — proving mkfs output is kernel-decodable. The
# kernel-boots-and-reads end-to-end proof is DDR-768.
# DDR-1274: no secret in the tree, and docs/COMPONENTS.md says what is borrowed. Host only; also part of hygiene_check.sh.
smoke-supply:
	@python3 tools/ci/supply.py selftest
	@python3 tools/ci/supply.py

smoke-mkfs-sfs: $(MKFS_SFS) $(SFS_READBACK)
	@mkdir -p build
	printf '$(SFS_PERSIST_MARK)' > build/persist.txt
	$(MKFS_SFS) $(MKFS_SFS_IMG) --blocks 4096 --file PERSIST.TXT=build/persist.txt
	@out=$$($(SFS_READBACK) $(MKFS_SFS_IMG) PERSIST.TXT); \
	 echo "readback: $$out"; \
	 [ "$$out" = "$(SFS_PERSIST_MARK)" ] \
	   && echo "[smoke] PASS — mkfs.sfs host round-trip" \
	   || { echo "[smoke] FAIL — mkfs.sfs round-trip mismatch"; exit 1; }
# DDR-773: multi-leaf B+tree. 20 files = 41 slots > SFS_LEAF_MAX(14) -> 3 leaves
# under an internal root. Reading the FIRST, a MIDDLE and the LAST file proves
# the internal descend lands correctly at both edges of the separator range.
	@set -e; args=""; \
	 for i in $$(seq 0 19); do \
	   printf 'multileaf-content-%02d' $$i > build/ml$$i.txt; \
	   args="$$args --file F$$i.TXT=build/ml$$i.txt"; \
	 done; \
	 $(MKFS_SFS) build/mkfs_multi.img --blocks 4096 $$args; \
	 for i in 0 9 19; do \
	   got=$$($(SFS_READBACK) build/mkfs_multi.img F$$i.TXT); \
	   want=$$(printf 'multileaf-content-%02d' $$i); \
	   [ "$$got" = "$$want" ] || { echo "[smoke] FAIL — multi-leaf F$$i: '$$got' != '$$want'"; exit 1; }; \
	 done; \
	 echo "[smoke] PASS — mkfs.sfs multi-leaf B+tree (20 files, first/middle/last)"

# An ext4 disk populated at mkfs time (-d) with a known file, for the ext4
# read-only self-test. Forces 4 KiB blocks to match the kernel's page reads.
# Needs e2fsprogs (mkfs.ext4 with -d, 1.43+).
EXT4_IMG := build/ext4.img

ext4-image:
	@mkdir -p build/ext4root
	printf 'ext4 read works' > build/ext4root/EXT4.TXT
	rm -f $(EXT4_IMG)
	@:  # DDR-1218 §3.1: without metadata_csum the write policy keeps this
	@:  # volume read-only, so smoke-vfs W5 (-EROFS) keeps its meaning.
	mkfs.ext4 -q -F -b 4096 -O ^metadata_csum -d build/ext4root $(EXT4_IMG) 16M
	@echo "ext4: $(EXT4_IMG) (16 MiB, ext4 without metadata_csum, /EXT4.TXT)"

# DDR-1218 §3: the writable ext4 volume for smoke-fs-ext4w (mkfs defaults,
# metadata_csum and the journal included). /W1.TXT is 8192 'A', /W2.TXT 4096 'B'.
EXT4W_IMG := build/ext4w.img
ext4w-image:
	@mkdir -p build/ext4wroot
	head -c 8192 /dev/zero | tr '\000' A > build/ext4wroot/W1.TXT
	head -c 4096 /dev/zero | tr '\000' B > build/ext4wroot/W2.TXT
	: > build/ext4wroot/W3.TXT; : > build/ext4wroot/W4.TXT; : > build/ext4wroot/W5.TXT; : > build/ext4wroot/W6.TXT
	python3 -I -c 'import sys; sys.stdout.buffer.write(bytes(97 + i % 26 for i in range(8192)))' > build/ext4wroot/W7.TXT
	python3 -I -c 'import os; d = "build/ext4wroot/D"; os.makedirs(d, exist_ok=True); [open(os.path.join(d, "F%02d" % k + "x" * ((248 if k < 15 else 212) - 3)), "w").close() for k in range(16)]'
	rm -f $(EXT4W_IMG)
	mkfs.ext4 -q -F -b 4096 -d build/ext4wroot $(EXT4W_IMG) 16M
	@:  # DDR-1218 A11 18.2: /XB.TXT, 340 one-block extents in one full leaf. 683 one-block
	@:  # files in /FR, a filler over all free blocks but two, the odd files removed, then
	@:  # XB written into the 341 holes and the filler removed. f682 (the block after the
	@:  # last extent of XB) is kept as /XN.TXT and /FR removed, so the root link count is unchanged.
	python3 -I -c 'import sys; sys.stdout.buffer.write(b"Q" * 4096)' > build/e4w-one.bin
	python3 -I -c 'import sys; sys.stdout.buffer.write(bytes(o % 251 for o in range(340 * 4096)))' > build/e4w-xb.bin
	python3 -I -c 'print("mkdir /FR"); [print("write build/e4w-one.bin /FR/f%d" % i) for i in range(683)]' > build/e4w-fr1.cmd
	debugfs -w -f build/e4w-fr1.cmd $(EXT4W_IMG) > /dev/null 2>&1
	fb=$$(dumpe2fs -h $(EXT4W_IMG) 2>/dev/null | awk -F: '/^Free blocks/ {print $$2 + 0}'); \
	  head -c $$(( (fb - 2) * 4096 )) /dev/zero | tr '\000' F > build/e4w-fill.bin
	python3 -I -c 'print("write build/e4w-fill.bin /FILL"); [print("rm /FR/f%d" % i) for i in range(1, 682, 2)]; print("write build/e4w-xb.bin /XB.TXT"); print("rm /FILL"); print("ln /FR/f682 /XN.TXT"); print("unlink /FR/f682"); [print("rm /FR/f%d" % i) for i in range(0, 681, 2)]; print("rmdir /FR")' > build/e4w-fr2.cmd
	debugfs -w -f build/e4w-fr2.cmd $(EXT4W_IMG) > /dev/null 2>&1
	rm -f build/e4w-fill.bin
	n=$$(debugfs -R 'ex /XB.TXT' $(EXT4W_IMG) 2>/dev/null | grep -c '^ 1/ 1'); \
	  [ "$$n" = "340" ] || { echo "ext4w: FAIL /XB.TXT has $$n leaf extents, want 340"; exit 1; }
	@:  # DDR-1218 §18.11 U1: /UN.TXT, eight unwritten blocks over the freed blocks of a
	@:  # 32 KiB 'S' file. The build fails unless all eight blocks are Uninit and hold 'S'.
	head -c 32768 /dev/zero | tr '\000' S > build/e4w-uo.bin
	printf 'write build/e4w-uo.bin /UO\nrm /UO\nwrite /dev/null /UN.TXT\nfallocate /UN.TXT 0 7\nsif /UN.TXT size 32768\n' > build/e4w-un.cmd
	debugfs -w -f build/e4w-un.cmd $(EXT4W_IMG) > /dev/null 2>&1
	for lb in 0 1 2 3 4 5 6 7; do \
	  m=$$(debugfs -R "bmap /UN.TXT $$lb" $(EXT4W_IMG) 2>/dev/null); fb=$${m%% *}; \
	  ns=$$(dd if=$(EXT4W_IMG) bs=4096 skip=$$fb count=1 2>/dev/null | tr -d S | wc -c); \
	  case "$$m" in *'(uninit)') ;; *) ns=x;; esac; \
	  [ "$$fb" -gt 0 ] 2>/dev/null && [ "$$ns" = "0" ] || \
	  { echo "ext4w: FAIL /UN.TXT block $$lb is '$$m', non-S bytes $$ns"; exit 1; }; \
	done
	@:  # DDR-1218 §18.12 U2: /HT.TXT, 4096 'Q' then i_size 6144, so block 1 is a hole
	@:  # that i_size reaches into. The build fails unless block 0 is mapped and block 1 is not.
	head -c 4096 /dev/zero | tr '\000' Q > build/e4w-ht.bin
	printf 'write build/e4w-ht.bin /HT.TXT\nsif /HT.TXT size 6144\n' > build/e4w-ht.cmd
	debugfs -w -f build/e4w-ht.cmd $(EXT4W_IMG) > /dev/null 2>&1
	m0=$$(debugfs -R "bmap /HT.TXT 0" $(EXT4W_IMG) 2>/dev/null); \
	m1=$$(debugfs -R "bmap /HT.TXT 1" $(EXT4W_IMG) 2>/dev/null); \
	  [ "$${m0%% *}" -gt 0 ] 2>/dev/null && [ "$$m1" = "0" ] || \
	  { echo "ext4w: FAIL /HT.TXT block 0 is '$$m0', block 1 is '$$m1'"; exit 1; }
	@echo "ext4w: $(EXT4W_IMG) (16 MiB, ext4 defaults, /W1.TXT /W2.TXT, empty /W3.TXT to /W6.TXT, /W7.TXT, full /D, depth-1 /XB.TXT, /XN.TXT, unwritten /UN.TXT, sparse-tail /HT.TXT)"

# Kernel boot gate: proves the kernel boots and prints its sentinel. Deliberately
# does NOT depend on the FAT image — the kernel gate must not fail just because a
# host FS tool (mtools/dosfstools) is absent. boot_test.sh attaches build/fat.img
# only if it happens to exist; with no FS disk the self-test degrades cleanly to
# "no mountable filesystem" and the kernel sentinel still appears.
smoke: $(IMG)
	@# DDR-892 (item 27): S3 DISCOVERY and the P-state refusal. The raw
	@# occurrence counter is asserted alongside parsed= because it is what
	@# separates "the scanner is broken" from "the report ran too early" —
	@# the actual bug found here, where acpi_s3_available() was read before
	@# acpi_power_init() had scanned the DSDT.
	EXTRA_SENTINEL="$$(printf '[acpi] DSDT _S3_ occurrences=1 parsed=1\n[acpi] S3 available\n[acpi] S3 ready: FACS and PM1 events found\n[pstate] EIST unsupported')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-785: host-only self-test of the boot_test.sh harness itself (no QEMU, no
# kernel — a stub qemu on PATH replays scripted serial logs). Proves early exit
# happens when eligible AND that it cannot mask a late forbidden pattern, which
# is the one way the change could have silently weakened all 91 boot gates.
smoke-selftest:
	bash tools/qemu_runner/selftest.sh

# Filesystem gate: builds the FAT32 data disk and asserts BOTH the kernel
# sentinel AND the FAT32 read self-test line — real end-to-end FS coverage.
# Needs dosfstools (mkfs.fat) + mtools (mcopy); see setup_toolchain.sh.
# DDR-783: TIMEOUT_S=60, not the harness default 30. This gate asserts the LAST
# sentinel in the whole boot chain — measured at t=24.3s locally, i.e. only 19%
# margin under a 30s window, which flaked on a slower CI runner (run 30192189559).
# smoke-user already runs the same 'compress/readback/tag OK' assertion at 60s.
# This cannot mask a hang: boot_test.sh greps AFTER the window either way.
# DDR-1237: /DOCS on this gate's copy of the disk also has a file whose name is
# 200 characters long. The boot lists /DOCS, and the whole name must appear.
FS_LONG_IMG  := build/fatlong.img
FS_LONG_NAME := $(shell python3 -c 'print(("a-name-of-more-than-15-characters-" * 8)[:196] + ".txt")')
smoke-fs: $(IMG) fat-image sfs-image
	cp $(FAT_IMG) $(FS_LONG_IMG)
	mcopy -i $(FS_LONG_IMG) build/note.txt '::/DOCS/$(FS_LONG_NAME)'
	TIMEOUT_S=120 QEMU_FAT_IMG=$(FS_LONG_IMG) EXTRA_SENTINEL="$$(printf 'msix vec=56\nPRADYOS filesystem works!\nnested file ok\n    $(FS_LONG_NAME)  14 bytes\nlong name read works\n[rtc] 20\nkernel wrote this\ncreated+deleted /TMP.TXT OK\ncreate/lookup OK\nbyte-exact OK\njournal abort/commit/replay OK\n[sfs] txnfree a_ok=1\n[sfs] cowlist crash ok=1\n[sfs] cowlist replay ok=1\n[sfs] cowlist commit ok=1\n[sfs] cowlist nomagic ok=1\n[sfs] orphan pass ok=1\n[sfs] orphan replay ok=1\n[sfs] orphan rename ok=1\n[sfs] oldmode ok=1\nversion-isolation OK\ncompress/readback/tag OK\n[sfs] freelist persist OK\n[pdrive] workspace OK\n[pdrive] limit held=4 again=1 late=0 hole=0 ok=1 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-955: proves the bounded-wait path is present and that its deadline does
# NOT fire on healthy I/O. The FORBIDDEN sentinels are the discriminating half
# (R8): a spurious 500-tick expiry turns a passing boot into a failure here,
# which is the regression this change could plausibly introduce.
smoke-blk-timeout: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL="$$(printf 'msix vec=56\nPRADYOS filesystem works!\n[pdrive] workspace OK')" \
	    FORBIDDEN_SENTINEL="$$(printf '[vblk] compl wait timeout\n[vblk] slot wait timeout')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Read-write FS gate with ADVERSARIAL HOST-SIDE VALIDATION: boot the kernel (it
# creates+writes /KOUT.TXT and create+deletes /TMP.TXT on the FAT32 disk), then
# on the host run fsck.fat to prove the volume is still consistent and mdir/mtype
# to prove the kernel-written file persisted with the right contents. QEMU writes
# the modified disk image back to build/fat.img, so the host sees the kernel's
# changes. Needs dosfstools (fsck.fat) + mtools (mdir/mtype).
smoke-fs-rw: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL="$$(printf 'kernel wrote this\ncreated+deleted /TMP.TXT OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[fs-rw] host fsck.fat (consistency after kernel writes):"
	fsck.fat -n -v $(FAT_IMG) | tail -n 20
	@echo "[fs-rw] host mdir (root listing — expect KOUT.TXT, no TMP.TXT):"
	mdir -i $(FAT_IMG) ::/
	@echo "[fs-rw] host mtype /KOUT.TXT (expect 'kernel wrote this'):"
	mtype -i $(FAT_IMG) ::/KOUT.TXT
	@echo "[fs-rw] PASS — kernel-written file persisted and volume is consistent."

# SFS read-write gate: the kernel formats a blank disk as SFS, builds a CoW
# B+tree (create/lookup), and does a 64 KiB extent write -> read-back -> grow.
# Asserts the SFS-specific self-test lines (create/lookup + byte-exact + grow).
smoke-fs-sfs-rw: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL="$$(printf 'create/lookup OK\nbyte-exact OK\nto 69632 OK\njournal abort/commit/replay OK\n[sfs] xext X4 rd=1 cnt=8 feat=1 .\n[sfs] xext X6 ok=3 .\n[sfs] xext X5 size=6000 ok=1 runs=13 .\n[sfs] xext X3 tomb=8 runs=13 n=12 .\n[sfs] xext overflow extents OK\n[sfs] txnfree a_ok=1\n[sfs] cowlist crash ok=1\n[sfs] cowlist replay ok=1\n[sfs] cowlist commit ok=1\n[sfs] cowlist nomagic ok=1\n[sfs] orphan pass ok=1\n[sfs] orphan replay ok=1\n[sfs] orphan rename ok=1\n[sfs] oldmode ok=1\n[sfs] trimfail set=1 eio=1 mem=1 disk=1 keep=1 .\nversion-isolation OK\ncompress/readback/tag OK\n[sfs] freelist persist OK\n[pdrive] workspace OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# SFS hierarchical-directory gate (DDR-738): the kernel builds /etc/aether/config
# (mkdir -p intermediates), reads it back from a fresh path walk, rejects opening
# a directory as a file and a missing intermediate, and enumerates each level.
smoke-sfs-dirs: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf '[sfs] hier dirs OK')" \
	FORBIDDEN_SENTINEL="hier dirs FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# SFS unlink/rmdir gate (DDR-741): the kernel removes a file (tombstone),
# re-creates the freed name, refuses rmdir on a non-empty dir, removes it
# leaf-first, and confirms readdir no longer lists it.
smoke-sfs-unlink: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf '[sfs] unlink/rmdir OK')" \
	FORBIDDEN_SENTINEL="unlink/rmdir FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# ext4 read-only gate: a host-built ext4 disk with /EXT4.TXT; the kernel mounts
# it (4th disk) and reads the file back. Asserts the ext4 self-test line.
# DDR-1237: on this gate's copy of the disk, the root also has a file whose name
# has 255 characters, and ends with a damaged record called EVIL. The boot lists
# the root before it reads the file: the long name must appear, EVIL must not.
E4_LONG_IMG  := build/ext4long.img
E4_LONG_NAME := $(shell python3 -c 'print(("the-longest-name-ext4-can-store-" * 8)[:251] + ".txt")')
smoke-fs-ext4: $(IMG) fat-image sfs-image ext4-image
	cp $(EXT4_IMG) $(E4_LONG_IMG)
	debugfs -w -R 'write build/note.txt $(E4_LONG_NAME)' $(E4_LONG_IMG) 2>/dev/null
	python3 -I tools/ci/ext4_badrec.py $(E4_LONG_IMG) $$(debugfs -R 'blocks /' $(E4_LONG_IMG) 2>/dev/null)
	TIMEOUT_S=120 QEMU_PROBES=ext4h QEMU_EXT4_IMG=$(E4_LONG_IMG) SERIAL_LOG=build/ext4long.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf '    $(E4_LONG_NAME)  0 bytes\next4 read works\n[ext4] hostile X0 list=-1 open=-1 .\n[ext4] hostile X1 r=-1 .\n[ext4] hostile X2 r=-1,-1,-1,-1 .\n[ext4] hostile X3 list=-5 .\n[ext4] hostile X4 open=-5 .\n[ext4] hostile X5 list=-5 few=1 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@grep -aq '^    $(E4_LONG_NAME)  0 bytes' build/ext4long.log && grep -aq '^ext4 read works' build/ext4long.log || \
	    { echo "[ext4] FAIL: no complete log to look for the damaged record in"; exit 1; }
	@if grep -a '^    EVIL' build/ext4long.log; then echo "[ext4] FAIL: the listing believes a damaged record"; exit 1; fi
	@echo "[ext4] PASS: the long name is listed, the damaged record is not"

# Per-process root-mount gate (DDR-739): with the ext4 disk attached, a ring-3
# probe is spawned with its root_mnt set to ext4 (not the FAT default). It opens
# /EXT4.TXT (ext4-only) AND fails /HELLO.TXT (FAT-only) -> proves SYS_OPEN
# resolves against the SELECTED root. Needs the ext4 disk (like smoke-fs-ext4).
# DDR-1218 P1: ext4 journaled write. Boot 1 writes (E1, E2, E2X) and crashes
# right after a fchmod's commit block is durable (C1). The host checks the
# crashed image with e2fsprogs on a COPY: Linux replays the PRADYOS transaction
# (J1), the result is consistent (E3), and E1/E2 reached their homes (E4).
# Boot 2 mounts the crashed image itself: PRADYOS replays it (J2), writes again
# (E6), and the host sees a closed, consistent volume (E5). Boot 3 mounts a
# fresh image whose journal debugfs wrote, with a revoke (J3). Boot 4 mounts
# a fresh image whose journal s_first is 0xFFFFFFF0: refused (E8, A6).
# DDR-1218 A7 (P2a): boot 1 also allocates and truncates (G1-G5, E2X), the
# host checks the replayed copy's bitmaps, counts and checksums (H1-H6),
# and boots 5 and 6 crash and replay an allocating transaction (R1, R2).
# DDR-1218 A11 (P3c): boot 1 converts, appends into, reads and truncates
# depth-1 extent trees (X1-X4, E2X retargeted), and the host checks the
# leaf checksum (H17) and what X3 and X4 left (K6).
# DDR-1218 A12 (P3d): boot 9 mounts a fresh image with four bad checksums
# (an inode, a directory block, an extent leaf, a block bitmap); each read
# or write that meets one is refused (V1 to V4), the intact file still reads
# (V0), and the journal stays aborted (V5).
# Every boot names its ext4 image through QEMU_EXT4_IMG (DDR-1218 §3.1).
E4W_D := build/gatelogs/ext4w
smoke-fs-ext4w: $(IMG) fat-image sfs-image ext4w-image
	@echo "[ext4w] ext4 journaled write gate (DDR-1218 P1)..."
	@mkdir -p $(E4W_D)
	@e2fsck -V 2>&1 | head -1
	@: ---- DDR-1218 A5 E7: give /W1.TXT epoch 1 in ctime_extra and mtime_extra
	@printf 'sif /W1.TXT ctime_extra 1\nsif /W1.TXT mtime_extra 1\n' | debugfs -w -f - $(EXT4W_IMG) > $(E4W_D)/e7-setup.txt 2>&1; \
	  y=$$(debugfs -R 'stat /W1.TXT' $(EXT4W_IMG) 2>/dev/null | sed -n 's/^ *ctime: .* \([0-9][0-9][0-9][0-9]\)$$/\1/p'); \
	  [ "$$y" -ge 2100 ] 2>/dev/null || { echo "[ext4w] FAIL E7 setup: /W1.TXT ctime year=$$y (want epoch 1)"; cat $(E4W_D)/e7-setup.txt; exit 1; }; \
	  echo "[ext4w] E7 setup: /W1.TXT ctime and mtime carry epoch 1 (year $$y)"
	@: ---- boot 1: write, then crash after the commit of fchmod W2 0604
	TIMEOUT_S=120 QEMU_PROBES=ext4w QEMU_EXT4_IMG=$(EXT4W_IMG) \
	SERIAL_LOG=$(CURDIR)/$(E4W_D)/boot1.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_E4W_E1 mode=0600 r=0 .\nPRADYOS_E4W_E2 wr=4096 rd=ok .\nPRADYOS_E4W_G1 wr=10000 size=10000 rd=ok dfree=3 .\nPRADYOS_E4W_X2 rd=ok ext=340 depth=1 .\nPRADYOS_E4W_U1 size=32768 nz=0 .\nPRADYOS_E4W_U2 r=-27 size=6144 .\nPRADYOS_E4W_G2 ext=4 dfree=8 .\nPRADYOS_E4W_X1 r=4096 ext=5 depth=1 dfree=2 .\nPRADYOS_E4W_X1B ext=6 depth=1 dfree=1 .\nPRADYOS_E4W_E2X r=-27 free=same .\nPRADYOS_E4W_X3 size=409600 ext=100 depth=1 dfree=-240 .\nPRADYOS_E4W_X4 size=4096 ext=1 depth=0 dfree=-6 .\nPRADYOS_E4W_G3 size=4096 dfree=-2 .\nPRADYOS_E4W_G4 size=6000 rd=zeros .\nPRADYOS_E4W_G5 off=12288 size=12289 gap=zeros .\nPRADYOS_E4W_N1 cr=0 wr=5000 rd=ok dfree=2 .\nPRADYOS_E4W_N2 r=0 open=-2 dfree=-2 .\nPRADYOS_E4W_N3 cr=0 dfree=1 .\nPRADYOS_E4W_N4 r=0 rd=ok held=0 closed=-1 .\nPRADYOS_E4W_K1 cr=0 ln=0 rd=ok .\nPRADYOS_E4W_K2 r=0 rd=ok dfree=0 .\nPRADYOS_E4W_K3 ln=-17 .\nPRADYOS_E4W_Q1 r=0 old=-2 rd=ok dfree=0 .\nPRADYOS_E4W_Q2 r=0 rd=ok dfree=-1 .\nPRADYOS_E4W_Q3 r=0 old=-2 rd=ok .\nPRADYOS_E4W_Q4 r=0 dfree=0 rd=ok closed=-1 .\nPRADYOS_E4W_M1 r=0 dfree=1 cr=0 .\nPRADYOS_E4W_M2 r=-17 .\nPRADYOS_E4W_M3 full=-2 kept=0 .\nPRADYOS_E4W_M5 dot=-2 kept=-17 .\nPRADYOS_E4W_M3B r=0 dfree=-1 gone=-2 .\nPRADYOS_E4W_M4 r=0 sub=0 .\nPRADYOS_E4W_M6 root=-17 sl=0 gn=-2 .\nPRADYOS_E4W_M6B fsl=-2 kept=0 .\nPRADYOS_E4W_ARMED r=0 .\n[ext4] crash-after-commit seq=')" \
	FORBIDDEN_SENTINEL="$$(printf 'E4W FAIL\n[ext4] replay\n[ext4] read-only\n[ext4] journal aborted\n[ext4] release failed')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@: ---- DDR-1218 A8 N5: the close in N4 took its inode off the orphan list
	@h=$$(dumpe2fs -h $(EXT4W_IMG) 2>/dev/null) || { echo "[ext4w] FAIL N5: inspection failed, dumpe2fs -h returned nonzero"; exit 1; }; \
	  if echo "$$h" | grep -q 'First orphan inode'; then \
	  echo "[ext4w] FAIL N5: the orphan list is not empty after boot 1"; echo "$$h" | grep 'orphan'; exit 1; fi; \
	  echo "[ext4w] N5 ok: no First orphan inode after boot 1"
	@: ---- host, on a copy: J1, E3, E4
	cp $(EXT4W_IMG) build/ext4-crash.img
	@out=$$(e2fsck -fy build/ext4-crash.img 2>&1; echo "rc=$$?"); echo "$$out" > $(E4W_D)/j1-fsck.txt; \
	  echo "$$out" | grep -q 'recovering journal' || { echo "[ext4w] FAIL J1: e2fsck did not recover the journal"; cat $(E4W_D)/j1-fsck.txt; exit 1; }; \
	  m=$$(debugfs -R 'stat /W2.TXT' build/ext4-crash.img 2>/dev/null | sed -n 's/.*Mode: *\(0[0-7]*\).*/\1/p'); \
	  [ "$$m" = "0604" ] || { echo "[ext4w] FAIL J1: /W2.TXT mode=$$m after replay (want 0604)"; exit 1; }; \
	  echo "[ext4w] J1 ok: e2fsck replayed the PRADYOS transaction, /W2.TXT mode=0604"
	@: ---- DDR-1218 A7 to A11: H17 H9 H4 H12 H1 H7 H2 H3 H8 H15 H11 H5 H10 H13 H16 H14 on J1 e2fsck -fy output, then H6
	@o=$(E4W_D)/j1-fsck.txt; \
	  if grep -q 'checksum does not match extent' $$o; then echo "[ext4w] FAIL H17: an extent leaf checksum"; cat $$o; exit 1; fi; \
	  if grep -q 'inode bitmap does not match checksum' $$o; then echo "[ext4w] FAIL H9: the inode bitmap checksum"; cat $$o; exit 1; fi; \
	  if grep -q 'does not match checksum\|descriptor checksums are invalid' $$o; then echo "[ext4w] FAIL H4: a bitmap or descriptor checksum"; cat $$o; exit 1; fi; \
	  if grep -q 'invalid unused inodes count' $$o; then echo "[ext4w] FAIL H12: bg_itable_unused"; cat $$o; exit 1; fi; \
	  if grep -q 'Block bitmap differences' $$o; then echo "[ext4w] FAIL H1: block bitmap differences"; cat $$o; exit 1; fi; \
	  if grep -q 'Inode bitmap differences:  [-+(]' $$o; then echo "[ext4w] FAIL H7: inode bitmap differences"; cat $$o; exit 1; fi; \
	  if grep -q 'Free blocks count wrong for group' $$o; then echo "[ext4w] FAIL H2: a group free count"; cat $$o; exit 1; fi; \
	  if grep -q 'Free blocks count wrong (' $$o; then echo "[ext4w] FAIL H3: the superblock free count"; cat $$o; exit 1; fi; \
	  if grep -q 'Free inodes count wrong for group' $$o; then echo "[ext4w] FAIL H8: a group free inode count"; cat $$o; exit 1; fi; \
	  if grep -q 'Directories count wrong for group' $$o; then echo "[ext4w] FAIL H15: bg_used_dirs_count"; cat $$o; exit 1; fi; \
	  if grep -q 'Free inodes count wrong (' $$o; then echo "[ext4w] FAIL H11: the superblock free inode count"; cat $$o; exit 1; fi; \
	  if grep -q 'i_blocks is' $$o; then echo "[ext4w] FAIL H5: i_blocks"; cat $$o; exit 1; fi; \
	  if grep -q 'passes checks but fails checksum' $$o; then echo "[ext4w] FAIL H10: a directory block checksum"; cat $$o; exit 1; fi; \
	  if grep -q 'Unattached inode' $$o; then echo "[ext4w] FAIL H13: an inode with no name"; cat $$o; exit 1; fi; \
	  if grep -q "'\.\.' in " $$o; then echo "[ext4w] FAIL H16: a directory's .. entry"; cat $$o; exit 1; fi; \
	  if grep -q 'ref count is' $$o; then echo "[ext4w] FAIL H14: a link count"; cat $$o; exit 1; fi; \
	  echo "[ext4w] H17 H9 H4 H12 H1 H7 H2 H3 H8 H15 H11 H5 H10 H13 H16 H14 ok: e2fsck -fy reported no checksum, bitmap, count, i_blocks, link count or directory fault"
	@s=$$(debugfs -R 'stat /W3.TXT' build/ext4-crash.img 2>/dev/null | sed -n 's/.*Size: *\([0-9]*\).*/\1/p' | head -1); \
	  got=$$(debugfs -R 'cat /W3.TXT' build/ext4-crash.img 2>/dev/null | sha256sum | cut -c1-64); \
	  want=$$(python3 -I -c 'import sys; sys.stdout.buffer.write(bytes(97 + i % 26 for i in range(5000)) + bytes(7288) + b"Z")' | sha256sum | cut -c1-64); \
	  [ "$$s" = "12289" ] && [ "$$got" = "$$want" ] || { echo "[ext4w] FAIL H6: /W3.TXT size=$$s bytes=$$got"; exit 1; }; \
	  echo "[ext4w] H6 ok: /W3.TXT size 12289, 5000 pattern bytes, zeros, then Z"
	@grep -qx 'rc=0' $(E4W_D)/j1-fsck.txt || { echo "[ext4w] FAIL E3: J1's e2fsck -fy repaired something"; cat $(E4W_D)/j1-fsck.txt; exit 1; }; \
	  rc=0; e2fsck -fn build/ext4-crash.img > $(E4W_D)/e3-fsck.txt 2>&1 || rc=$$?; \
	  [ $$rc -eq 0 ] || { echo "[ext4w] FAIL E3: e2fsck -fn rc=$$rc"; cat $(E4W_D)/e3-fsck.txt; exit 1; }; \
	  echo "[ext4w] E3 ok: e2fsck -fy rc=0 after the replay, e2fsck -fn rc=0"
	@m=$$(debugfs -R 'stat /W1.TXT' build/ext4-crash.img 2>/dev/null | sed -n 's/.*Mode: *\(0[0-7]*\).*/\1/p'); \
	  debugfs -R 'cat /W1.TXT' build/ext4-crash.img 2>/dev/null > $(E4W_D)/w1.bin; \
	  want=$$( { head -c 4096 /dev/zero | tr '\000' A; head -c 4096 /dev/zero | tr '\000' C; } | sha256sum | cut -c1-64); \
	  got=$$(sha256sum < $(E4W_D)/w1.bin | cut -c1-64); \
	  [ "$$m" = "0600" ] && [ "$$got" = "$$want" ] || { echo "[ext4w] FAIL E4: /W1.TXT mode=$$m bytes=$$got"; exit 1; }; \
	  echo "[ext4w] E4 ok: /W1.TXT mode=0600, 4096 A then 4096 C"
	@: ---- DDR-1218 A8 N6: what N1-N4 left, on the copy J1 replayed
	@st=$$(debugfs -R 'stat /N1.TXT' build/ext4-crash.img 2>/dev/null); \
	  t=$$(echo "$$st" | sed -n 's/.*Type: *\([a-z]*\).*/\1/p'); \
	  m=$$(echo "$$st" | sed -n 's/.*Mode: *\(0[0-7]*\).*/\1/p'); \
	  l=$$(echo "$$st" | sed -n 's/.*Links: *\([0-9]*\).*/\1/p'); \
	  sz=$$(echo "$$st" | sed -n 's/.*Size: *\([0-9]*\).*/\1/p' | head -1); \
	  got=$$(debugfs -R 'cat /N1.TXT' build/ext4-crash.img 2>/dev/null | sha256sum | cut -c1-64); \
	  want=$$(python3 -I -c 'import sys; sys.stdout.buffer.write(bytes(97 + i % 26 for i in range(5000)))' | sha256sum | cut -c1-64); \
	  [ "$$t" = "regular" ] && [ "$$m" = "0644" ] && [ "$$l" = "1" ] && [ "$$sz" = "5000" ] && [ "$$got" = "$$want" ] \
	    || { echo "[ext4w] FAIL N6: /N1.TXT type=$$t mode=$$m links=$$l size=$$sz bytes=$$got"; exit 1; }; \
	  for f in /W7.TXT /N4.TXT; do debugfs -R "stat $$f" build/ext4-crash.img 2>&1 | grep -q 'not found' \
	    || { echo "[ext4w] FAIL N6: $$f still has a name"; exit 1; }; done; \
	  ds=$$(debugfs -R 'stat /D' build/ext4-crash.img 2>/dev/null | sed -n 's/.*Size: *\([0-9]*\).*/\1/p' | head -1); \
	  debugfs -R 'ls /D' build/ext4-crash.img 2>/dev/null | grep -q 'NEW.TXT' && [ "$$ds" = "8192" ] \
	    || { echo "[ext4w] FAIL N6: /D size=$$ds or NEW.TXT not listed"; exit 1; }; \
	  echo "[ext4w] N6 ok: /N1.TXT regular 0644 links 1 size 5000 with the pattern; /W7.TXT and /N4.TXT gone; /D 8192 bytes with NEW.TXT"
	@: ---- DDR-1218 A9 K4: what K1-K3 and Q1-Q4 left, on the copy J1 replayed
	@img=build/ext4-crash.img; \
	  want=$$(python3 -I -c 'import sys; sys.stdout.buffer.write(bytes(97 + i % 26 for i in range(100)))' | sha256sum | cut -c1-64); \
	  l=$$(debugfs -R 'stat /K1B.TXT' $$img 2>/dev/null | sed -n 's/.*Links: *\([0-9]*\).*/\1/p'); \
	  [ "$$l" = "1" ] || { echo "[ext4w] FAIL K4: /K1B.TXT links=$$l"; exit 1; }; \
	  for f in /K1B.TXT /Q1B.TXT /D/Q3.TXT /Q2T.TXT /Q4T.TXT; do \
	    sz=$$(debugfs -R "stat $$f" $$img 2>/dev/null | sed -n 's/.*Size: *\([0-9]*\).*/\1/p' | head -1); \
	    got=$$(debugfs -R "cat $$f" $$img 2>/dev/null | sha256sum | cut -c1-64); \
	    [ "$$sz" = "100" ] && [ "$$got" = "$$want" ] || { echo "[ext4w] FAIL K4: $$f size=$$sz bytes=$$got"; exit 1; }; done; \
	  for f in /K1.TXT /Q1.TXT /Q2.TXT /Q3.TXT /Q4.TXT; do debugfs -R "stat $$f" $$img 2>&1 | grep -q 'not found' \
	    || { echo "[ext4w] FAIL K4: $$f still has a name"; exit 1; }; done; \
	  echo "[ext4w] K4 ok: /K1B.TXT links 1; K1B, Q1B, D/Q3, Q2T and Q4T hold 100 pattern bytes; K1, Q1, Q2, Q3 and Q4 gone"
	@: ---- DDR-1218 A10 K5: what M1-M4 left, on the copy J1 replayed
	@img=build/ext4-crash.img; \
	  st=$$(debugfs -R 'stat /MK' $$img 2>/dev/null); \
	  t=$$(echo "$$st" | sed -n 's/.*Type: *\([a-z]*\).*/\1/p'); \
	  m=$$(echo "$$st" | sed -n 's/.*Mode: *\(0[0-7]*\).*/\1/p'); \
	  l=$$(echo "$$st" | sed -n 's/.*Links: *\([0-9]*\).*/\1/p'); \
	  ls2=$$(debugfs -R 'stat /MK/SUB' $$img 2>/dev/null | sed -n 's/.*Links: *\([0-9]*\).*/\1/p'); \
	  lr=$$(debugfs -R 'stat /' $$img 2>/dev/null | sed -n 's/.*Links: *\([0-9]*\).*/\1/p'); \
	  [ "$$t" = "directory" ] && [ "$$m" = "0755" ] && [ "$$l" = "3" ] && [ "$$ls2" = "2" ] && [ "$$lr" = "5" ] \
	    || { echo "[ext4w] FAIL K5: /MK type=$$t mode=$$m links=$$l, /MK/SUB links=$$ls2, / links=$$lr"; exit 1; }; \
	  debugfs -R 'ls /MK' $$img 2>/dev/null | grep -q 'SUB' || { echo "[ext4w] FAIL K5: ls /MK does not list SUB"; exit 1; }; \
	  debugfs -R 'stat /MD' $$img 2>&1 | grep -q 'not found' || { echo "[ext4w] FAIL K5: /MD still has a name"; exit 1; }; \
	  echo "[ext4w] K5 ok: /MK directory 0755 links 3 with SUB (links 2), / links 5, /MD gone"
	@: ---- DDR-1218 A11 K6: what X3 and X4 left, on the copy J1 replayed
	@img=build/ext4-crash.img; \
	  ex=$$(debugfs -R 'ex /XB.TXT' $$img 2>/dev/null); \
	  l0=$$(echo "$$ex" | grep -c '^ 0/ 1'); \
	  l1=$$(echo "$$ex" | grep -c '^ 1/ 1'); \
	  want=$$(python3 -I -c 'import sys; sys.stdout.buffer.write(bytes(o % 251 for o in range(409600)))' | sha256sum | cut -c1-64); \
	  got=$$(debugfs -R 'cat /XB.TXT' $$img 2>/dev/null | sha256sum | cut -c1-64); \
	  sz=$$(debugfs -R 'stat /W4.TXT' $$img 2>/dev/null | sed -n 's/.*Size: *\([0-9]*\).*/\1/p' | head -1); \
	  w0=$$(debugfs -R 'ex /W4.TXT' $$img 2>/dev/null | grep -c '^ 0/ 0'); \
	  [ "$$l0" = "1" ] && [ "$$l1" = "100" ] && [ "$$got" = "$$want" ] && [ "$$sz" = "4096" ] && [ "$$w0" = "1" ] \
	    || { echo "[ext4w] FAIL K6: /XB.TXT level-0 lines=$$l0 leaf lines=$$l1 bytes=$$got, /W4.TXT size=$$sz depth-0 lines=$$w0"; exit 1; }; \
	  echo "[ext4w] K6 ok: /XB.TXT depth 1 with 100 leaf extents and 409600 pattern bytes; /W4.TXT 4096 bytes at depth 0"
	@st=$$(debugfs -R 'stat /W1.TXT' build/ext4-crash.img 2>/dev/null); \
	  yc=$$(echo "$$st" | sed -n 's/^ *ctime: .* \([0-9][0-9][0-9][0-9]\)$$/\1/p'); \
	  ym=$$(echo "$$st" | sed -n 's/^ *mtime: .* \([0-9][0-9][0-9][0-9]\)$$/\1/p'); \
	  [ -n "$$yc" ] && [ -n "$$ym" ] && [ "$$yc" -lt 2100 ] && [ "$$ym" -lt 2100 ] \
	    || { echo "[ext4w] FAIL E7: /W1.TXT ctime year=$$yc mtime year=$$ym (epoch bits not rewritten)"; exit 1; }; \
	  echo "[ext4w] E7 ok: /W1.TXT ctime $$yc, mtime $$ym (epoch rewritten)"
	@: ---- boot 2: the crashed image itself, PRADYOS replays it, then writes
	TIMEOUT_S=120 QEMU_PROBES=ext4w2 QEMU_EXT4_IMG=$(EXT4W_IMG) \
	SERIAL_LOG=$(CURDIR)/$(E4W_D)/boot2.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf '[ext4] replay txns=1 blocks=1 revoked=0 ok\nPRADYOS_E4W_J2 mode=0604 .\nPRADYOS_E4W_E6 mode=0640 r=0 .\nPRADYOS_E4W_DONE phase=2 .')" \
	FORBIDDEN_SENTINEL="$$(printf 'E4W FAIL\n[ext4] crash-after-commit\nreplay FAILED\n[ext4] read-only\n[ext4] journal aborted')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@rc=0; e2fsck -fn $(EXT4W_IMG) > $(E4W_D)/e5-fsck.txt 2>&1 || rc=$$?; \
	  f=$$(dumpe2fs -h $(EXT4W_IMG) 2>/dev/null | sed -n 's/^Filesystem features: *//p'); \
	  [ $$rc -eq 0 ] || { echo "[ext4w] FAIL E5: e2fsck -fn rc=$$rc"; cat $(E4W_D)/e5-fsck.txt; exit 1; }; \
	  case " $$f " in *" needs_recovery "*) echo "[ext4w] FAIL E5: needs_recovery still set ($$f)"; exit 1;; esac; \
	  echo "[ext4w] E5 ok: e2fsck -fn rc=0, no needs_recovery"
	@: ---- boot 3: a journal written by debugfs, with a revoke
	$(MAKE) --no-print-directory ext4w-image
	@b1=$$(debugfs -R 'bmap /W1.TXT 0' $(EXT4W_IMG) 2>/dev/null); b2=$$(debugfs -R 'bmap /W2.TXT 0' $(EXT4W_IMG) 2>/dev/null); \
	  [ -n "$$b1" ] && [ -n "$$b2" ] || { echo "[ext4w] FAIL J3 setup: bmap"; exit 1; }; \
	  head -c 4096 /dev/zero | tr '\000' E > $(E4W_D)/e.bin; head -c 4096 /dev/zero | tr '\000' F > $(E4W_D)/f.bin; \
	  python3 -I tools/ci/jsb_setseq.py $(EXT4W_IMG) 0xFFFFFFFE || { echo "[ext4w] FAIL J3 setup: journal sequence"; exit 1; }; \
	  cp $(EXT4W_IMG) $(E4W_D)/lab.img && tune2fs -L PRADYJ4 $(E4W_D)/lab.img > /dev/null 2>&1 \
	    && dd if=$(E4W_D)/lab.img of=$(E4W_D)/b0.bin bs=4096 count=1 status=none \
	    || { echo "[ext4w] FAIL J4 setup: labelled block 0"; exit 1; }; \
	  printf 'jo -c\njw -b %s %s\njw -b %s %s\njc\njo\njw -r %s\njc\njo\njw -b 0 %s\njc\n' "$$b1" "$(E4W_D)/e.bin" "$$b2" "$(E4W_D)/f.bin" "$$b2" "$(E4W_D)/b0.bin" \
	    | debugfs -w -f - $(EXT4W_IMG) > $(E4W_D)/j3-debugfs.txt 2>&1; \
	  dumpe2fs -h $(EXT4W_IMG) 2>/dev/null | grep -q 'needs_recovery' || { echo "[ext4w] FAIL J3 setup: no needs_recovery"; cat $(E4W_D)/j3-debugfs.txt; exit 1; }; \
	  echo "[ext4w] J3 setup: from sequence 0xFFFFFFFE, debugfs logged blocks $$b1 (E) and $$b2 (F), revoked $$b2 in sequence 0, then block 0 labelled PRADYJ4"
	TIMEOUT_S=120 QEMU_PROBES=ext4w2 QEMU_EXT4_IMG=$(EXT4W_IMG) \
	SERIAL_LOG=$(CURDIR)/$(E4W_D)/boot3.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf '[ext4] replay txns=4 blocks=2 revoked=1 ok\nPRADYOS_E4W_J3 w1=E w2=B .\nPRADYOS_E4W_DONE phase=2 .')" \
	FORBIDDEN_SENTINEL="$$(printf 'E4W FAIL\n[ext4] crash-after-commit\nreplay FAILED\n[ext4] read-only\n[ext4] journal aborted')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@l=$$(dumpe2fs -h $(EXT4W_IMG) 2>/dev/null | sed -n 's/^Filesystem volume name: *//p'); \
	  rc=0; e2fsck -fn $(EXT4W_IMG) > $(E4W_D)/j4-fsck.txt 2>&1 || rc=$$?; \
	  [ "$$l" = "PRADYJ4" ] && [ $$rc -eq 0 ] || { echo "[ext4w] FAIL J4: label=$$l e2fsck -fn rc=$$rc after boot 3's replay"; cat $(E4W_D)/j4-fsck.txt; exit 1; }; \
	  echo "[ext4w] J4 ok: the replayed block 0 kept its label PRADYJ4, e2fsck -fn rc=0"
	@: ---- boot 4: DDR-1218 A6 E8, journal s_first 0xFFFFFFF0, checksum valid
	$(MAKE) --no-print-directory ext4w-image
	@python3 -I tools/ci/jsb_setseq.py $(EXT4W_IMG) 1 0xFFFFFFF0 || { echo "[ext4w] FAIL E8 setup: journal s_first"; exit 1; }; \
	  echo "[ext4w] E8 setup: journal s_first=0xFFFFFFF0, checksum recomputed"
	TIMEOUT_S=120 QEMU_EXT4_IMG=$(EXT4W_IMG) \
	SERIAL_LOG=$(CURDIR)/$(E4W_D)/boot4.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf '[ext4] read-only: journal geometry')" \
	FORBIDDEN_SENTINEL="$$(printf 'E4W FAIL\n[ext4] crash-after-commit\n[ext4] replay\n[ext4] journal aborted')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[ext4w] E8 ok: s_first=0xFFFFFFF0 refused, mount read-only"
	@: ---- boots 5 and 6: DDR-1218 A7 R1 R2, an allocating transaction crashed, then replayed
	$(MAKE) --no-print-directory ext4w-image
	TIMEOUT_S=120 QEMU_PROBES=ext4w3 QEMU_EXT4_IMG=$(EXT4W_IMG) \
	SERIAL_LOG=$(CURDIR)/$(E4W_D)/boot5.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_E4W_ARMED r=0 .\n[ext4] crash-after-commit seq=')" \
	FORBIDDEN_SENTINEL="$$(printf 'E4W FAIL\nR0 returned\n[ext4] replay\n[ext4] read-only\n[ext4] journal aborted')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	TIMEOUT_S=120 QEMU_PROBES=ext4w2 QEMU_EXT4_IMG=$(EXT4W_IMG) \
	SERIAL_LOG=$(CURDIR)/$(E4W_D)/boot6.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf '[ext4] replay txns=1 blocks=4 revoked=0 ok\nPRADYOS_E4W_R1 size=8192 rd=ok .\nPRADYOS_E4W_DONE phase=2 .')" \
	FORBIDDEN_SENTINEL="$$(printf 'E4W FAIL\n[ext4] crash-after-commit\nreplay FAILED\n[ext4] read-only\n[ext4] journal aborted')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@rc=0; e2fsck -fn $(EXT4W_IMG) > $(E4W_D)/r2-fsck.txt 2>&1 || rc=$$?; \
	  f=$$(dumpe2fs -h $(EXT4W_IMG) 2>/dev/null | sed -n 's/^Filesystem features: *//p'); \
	  [ $$rc -eq 0 ] || { echo "[ext4w] FAIL R2: e2fsck -fn rc=$$rc"; cat $(E4W_D)/r2-fsck.txt; exit 1; }; \
	  case " $$f " in *" needs_recovery "*) echo "[ext4w] FAIL R2: needs_recovery still set ($$f)"; exit 1;; esac; \
	  if grep -q 'does not match checksum\|checksum does not match extent\|descriptor checksums are invalid\|Block bitmap differences\|Free blocks count wrong\|Inode bitmap differences\|Free inodes count wrong\|invalid unused inodes count\|ref count is\|Directories count wrong\|'"'"'\.\.'"'"' in ' $(E4W_D)/r2-fsck.txt; then echo "[ext4w] FAIL R2: e2fsck -fn reported a fault"; cat $(E4W_D)/r2-fsck.txt; exit 1; fi; \
	  echo "[ext4w] R2 ok: e2fsck -fn rc=0 and clean, no needs_recovery"
	@: ---- boots 7 and 8: DDR-1218 A8 O1 O2 O3, a held unlink crashed, then the orphan freed at mount
	$(MAKE) --no-print-directory ext4w-image
	TIMEOUT_S=120 QEMU_PROBES=ext4w4 QEMU_EXT4_IMG=$(EXT4W_IMG) \
	SERIAL_LOG=$(CURDIR)/$(E4W_D)/boot7.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_E4W_ARMED r=0 .\n[ext4] crash-after-commit seq=')" \
	FORBIDDEN_SENTINEL="$$(printf 'E4W FAIL\nO0 returned\n[ext4] replay\n[ext4] read-only\n[ext4] journal aborted\n[ext4] orphan')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@cp $(EXT4W_IMG) build/ext4-orphan.img; \
	  debugfs -w -R 'jr' build/ext4-orphan.img > $(E4W_D)/o1-jr.txt 2>&1; \
	  n=$$(dumpe2fs -h build/ext4-orphan.img 2>/dev/null | sed -n 's/^First orphan inode: *//p'); \
	  l=$$(debugfs -R "stat <$$n>" build/ext4-orphan.img 2>/dev/null | sed -n 's/.*Links: *\([0-9]*\).*/\1/p'); \
	  [ -n "$$n" ] && [ "$$l" = "0" ] || { echo "[ext4w] FAIL O1: first orphan=$$n links=$$l after the replay"; cat $(E4W_D)/o1-jr.txt; exit 1; }; \
	  echo "[ext4w] O1 ok: the replayed journal lists inode $$n as the first orphan, links 0"
	TIMEOUT_S=120 QEMU_EXT4_IMG=$(EXT4W_IMG) \
	SERIAL_LOG=$(CURDIR)/$(E4W_D)/boot8.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf '[ext4] replay txns=1 \n[ext4] orphans freed=1')" \
	FORBIDDEN_SENTINEL="$$(printf 'E4W FAIL\n[ext4] crash-after-commit\nreplay FAILED\n[ext4] read-only\n[ext4] journal aborted\n[ext4] orphan not listed\n[ext4] release failed')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[ext4w] O2 ok: the mount replayed, then freed one orphan"
	@rc=0; e2fsck -fn $(EXT4W_IMG) > $(E4W_D)/o3-fsck.txt 2>&1 || rc=$$?; \
	  h=$$(dumpe2fs -h $(EXT4W_IMG) 2>/dev/null) || { echo "[ext4w] FAIL O3: inspection failed, dumpe2fs -h returned nonzero"; exit 1; }; \
	  f=$$(echo "$$h" | sed -n 's/^Filesystem features: *//p'); \
	  [ $$rc -eq 0 ] || { echo "[ext4w] FAIL O3: e2fsck -fn rc=$$rc"; cat $(E4W_D)/o3-fsck.txt; exit 1; }; \
	  case " $$f " in *" needs_recovery "*) echo "[ext4w] FAIL O3: needs_recovery still set ($$f)"; exit 1;; esac; \
	  if echo "$$h" | grep -q 'First orphan inode'; then echo "[ext4w] FAIL O3: the orphan list is not empty"; exit 1; fi; \
	  if grep -q 'does not match checksum\|checksum does not match extent\|descriptor checksums are invalid\|Block bitmap differences\|Free blocks count wrong\|Inode bitmap differences\|Free inodes count wrong\|invalid unused inodes count\|passes checks but fails checksum\|Unattached inode\|ref count is\|Directories count wrong\|'"'"'\.\.'"'"' in \|i_blocks is' $(E4W_D)/o3-fsck.txt; then echo "[ext4w] FAIL O3: e2fsck -fn reported a fault"; cat $(E4W_D)/o3-fsck.txt; exit 1; fi; \
	  echo "[ext4w] O3 ok: e2fsck -fn rc=0 and clean, no orphan, no needs_recovery"
	@: ---- boot 8b: DDR-1218 §15.8 O4 O5, a cyclic orphan list is refused before anything is freed
	@debugfs -w -R 'write /dev/null /CY.TXT' $(EXT4W_IMG) > $(E4W_D)/o4-mk.txt 2>&1; \
	  ci=$$(debugfs -R 'stat /CY.TXT' $(EXT4W_IMG) 2>/dev/null | sed -n 's/^Inode: *\([0-9]*\).*/\1/p'); \
	  [ -n "$$ci" ] || { echo "[ext4w] FAIL O4: /CY.TXT was not made"; cat $(E4W_D)/o4-mk.txt; exit 1; }; \
	  printf 'sif /CY.TXT links_count 0\nsif /CY.TXT dtime %s\nunlink /CY.TXT\nssv last_orphan %s\n' $$ci $$ci > $(E4W_D)/o4-cmds.txt; \
	  debugfs -w -f $(E4W_D)/o4-cmds.txt $(EXT4W_IMG) >> $(E4W_D)/o4-mk.txt 2>&1; \
	  n=$$(dumpe2fs -h $(EXT4W_IMG) 2>/dev/null | sed -n 's/^First orphan inode: *//p'); \
	  [ "$$n" = "$$ci" ] || { echo "[ext4w] FAIL O4: the host did not make the cycle (first orphan=$$n, inode $$ci)"; cat $(E4W_D)/o4-mk.txt; exit 1; }; \
	  echo $$ci > $(E4W_D)/o4-ino.txt; \
	  echo "[ext4w] O4 setup: inode $$ci links 0, its orphan link names itself, and it is the first orphan"
	TIMEOUT_S=120 QEMU_EXT4_IMG=$(EXT4W_IMG) \
	SERIAL_LOG=$(CURDIR)/$(E4W_D)/boot8b.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf '[ext4] orphan list cycle ino=\n[ext4] read-only: orphan list')" \
	FORBIDDEN_SENTINEL="$$(printf 'E4W FAIL\n[ext4] orphans freed\n[ext4] replay\n[ext4] journal aborted')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[ext4w] O4 ok: the mount named the cycle and stayed read-only, freeing nothing"
	@ci=$$(cat $(E4W_D)/o4-ino.txt); \
	  t=$$(debugfs -R "testi <$$ci>" $(EXT4W_IMG) 2>&1); \
	  n=$$(dumpe2fs -h $(EXT4W_IMG) 2>/dev/null | sed -n 's/^First orphan inode: *//p'); \
	  case "$$t" in *"is marked in use"*) ;; *) echo "[ext4w] FAIL O5: inode $$ci was freed ($$t)"; exit 1;; esac; \
	  [ "$$n" = "$$ci" ] || { echo "[ext4w] FAIL O5: the first orphan moved to $$n"; exit 1; }; \
	  echo "[ext4w] O5 ok: inode $$ci is still in use and still the first orphan"
	@: ---- boot 9: DDR-1218 A12 V0 to V5, four checksum faults the host put into a fresh image
	$(MAKE) --no-print-directory ext4w-image
	@img=$(EXT4W_IMG); echo 'one line' > $(E4W_D)/v1.txt; \
	  printf 'write %s /V1.TXT\nmkdir /VD\nwrite %s /VD/F.TXT\nmkdir /VE\nwrite %s /VE/F.TXT\n' $(E4W_D)/v1.txt $(E4W_D)/v1.txt $(E4W_D)/v1.txt | debugfs -w -f - $$img > $(E4W_D)/v-setup.txt 2>&1; \
	  vd=$$(debugfs -R 'blocks /VD' $$img 2>/dev/null | awk '{print $$1}'); \
	  ve=$$(debugfs -R 'blocks /VE' $$img 2>/dev/null | awk '{print $$1}'); \
	  lf=$$(debugfs -R 'ex /XB.TXT' $$img 2>/dev/null | awk '$$1 == "0/" {print $$8; exit}'); \
	  [ -n "$$vd" ] && [ -n "$$ve" ] && [ -n "$$lf" ] || { echo "[ext4w] FAIL V setup: /VD block=$$vd /VE block=$$ve /XB.TXT leaf=$$lf"; cat $(E4W_D)/v-setup.txt; exit 1; }; \
	  printf 'sif /V1.TXT checksum 0xBAD\nset_bg 0 block_bitmap_csum 0\nset_bg 0 checksum calc\n' | debugfs -w -f - $$img >> $(E4W_D)/v-setup.txt 2>&1; \
	  python3 -I tools/ci/flip_byte.py $$img $$(( vd * 4096 + 4092 )) && python3 -I tools/ci/flip_byte.py $$img $$(( lf * 4096 + 4092 )) \
	    && python3 -I tools/ci/flip_byte.py $$img $$(( ve * 4096 + 4091 )) \
	    || { echo "[ext4w] FAIL V setup: byte flips"; exit 1; }; \
	  e2fsck -fn $$img > $(E4W_D)/v-fsck.txt 2>&1; \
	  for w in 'checksum does not match inode' 'directory passes checks but fails checksum' 'checksum does not match extent' 'block bitmap does not match checksum'; do \
	    grep -q "$$w" $(E4W_D)/v-fsck.txt || { echo "[ext4w] FAIL V setup: e2fsck -fn does not report: $$w"; cat $(E4W_D)/v-fsck.txt; exit 1; }; done; \
	  echo "[ext4w] V setup: bad checksums in /V1.TXT's inode, /VD block $$vd, /XB.TXT leaf $$lf, group 0's block bitmap (e2fsck -fn names all four); /VE block $$ve has no tail"
	TIMEOUT_S=120 QEMU_PROBES=ext4w5 QEMU_EXT4_IMG=$(EXT4W_IMG) \
	SERIAL_LOG=$(CURDIR)/$(E4W_D)/boot9.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_E4W_V0 rd=ok .\nPRADYOS_E4W_V4 r=-5 .\nPRADYOS_E4W_V1 r=-2 .\nPRADYOS_E4W_V2 r=-2 .\nPRADYOS_E4W_V6 r=-2 .\nPRADYOS_E4W_V3 r=-5 .\nPRADYOS_E4W_V5 r=-30 .\n[ext4] checksum mismatch bitmap \n[ext4] checksum mismatch inode \n[ext4] checksum mismatch dir \n[ext4] checksum mismatch leaf \nPRADYOS_E4W_DONE phase=5 .')" \
	FORBIDDEN_SENTINEL="$$(printf 'E4W FAIL\n[ext4] crash-after-commit\n[ext4] replay\n[ext4] read-only\n[ext4] orphan\n[ext4] release failed')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[ext4w] V0 V4 V1 V2 V6 V3 V5 ok: each fault refused with its own mismatch line, the journal stayed aborted"
	@echo "[ext4w] PASS: E1 E2 G1 X2 U1 U2 G2 X1 X1B E2X X3 X4 G3 G4 G5 N1 N2 N3 N4 K1 K2 K3 Q1 Q2 Q3 Q4 M1 M2 M3 M3B M4 M6 M6B C1 N5 J1 H17 H9 H4 H12 H1 H7 H2 H3 H8 H15 H11 H5 H10 H13 H16 H14 H6 E3 E4 N6 K4 K5 K6 E7 J2 E6 E5 J3 J4 E8 R1 R2 O1 O2 O3 O4 O5"

smoke-rootmount: $(IMG) fat-image sfs-image ext4-image
	TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ROOTMOUNT_OK ext4')" \
	FORBIDDEN_SENTINEL="ROOTMOUNT FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-744 ring-3 file-lifecycle gate: the SFS-rooted fsrmtest probe creates a
# file via SYS_OPEN(O_CREAT), reads it back, SYS_UNLINKs it, confirms it is gone,
# and re-unlinks (clean error). Proves O_CREAT + SYS_UNLINK across the syscall
# boundary against the writable SFS root. PRADYOS_FSRM_OK on all-pass.
# DDR-866 (Group 3 item 20) ftruncate gate. Opt-in via the DDR-804 fw_cfg probe
# selector: the probe CREATES A FILE ON THE SHARED SFS ROOT, so running it every
# boot would change what every other SFS gate observes.
#
# The FORBIDDEN sentinel gives the gate teeth. The probe prints a specific reason
# per failed case, so a shrink that silently zeroed the surviving bytes, or a
# grow that handed back stale block content, fails here rather than passing a
# length-only check.
# DDR-870 (Group 8 items 44/45): perf benchmark. Opt-in via DDR-804 — it issues
# thousands of syscalls and would perturb the timing-sensitive gates if it ran
# on every boot.
#
# The gate asserts the benchmark RAN and produced self-consistent numbers, not
# that any particular figure was hit. Under QEMU TCG the guest TSC counts
# emulated time, so a hard cycle threshold would be asserting a property the
# measurement cannot support — it would fail on a faster host and pass on a
# slower one, for reasons unrelated to the code.
# DDR-1076 added the memset arms. They live HERE rather than in a new gate for
# the reason DDR-1039 recorded for smoke-readline and DDR-1070 for the privacy
# arms: smoke-bench is already THE gate for the Group 8 asm string paths, and a
# separate gate would boot an OS to check one function.
#
# 'cases=28' is 2 dispatch passes x 7 lengths x 2 fills, and the count is
# COMPUTED BY THE PROBE (DDR-1054): an edit that silently drops arms changes the
# printed value and fails here, which a bare 'PRADYOS_MEMSET_OK' could not catch.
#
# The 0xA7 fill is the load-bearing half and DDR-1076 sec.2 measured why: a broken
# byte broadcast is correct for EVERY zero fill, and the three non-zero memset
# call sites in this tree have their bytes verified nowhere -- kheap's
# POISON_FREE is written and never read. Without a non-zero arm this gate would
# pass on exactly the defect it exists to catch.
#
# PRADYOS_MEMSET_FAIL is forbidden here but deliberately NOT added to
# GLOBAL_FORBIDDEN: the check is DETERMINISTIC and this gate asserts both
# directions, so it cannot hide in a green run -- the DDR-1065 reasoning, as
# against DDR-981/1049's intermittents. This gate already declares a forbidden
# sentinel, so the addition costs no early-exit eligibility.
smoke-bench: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_PROBES=bench \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_BENCH_OK\nPRADYOS_MEMSET_OK cases=28')" \
	FORBIDDEN_SENTINEL="$$(printf 'BENCH FAIL\nPRADYOS_MEMSET_FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-875 (Group 4 item 23): AHCI. Attaches an ich9-ahci controller with a real
# SATA disk and requires the driver to enumerate it, IDENTIFY it, and report a
# non-zero sector count. The FORBIDDEN sentinel catches the failure that would
# otherwise look like success: a controller that is found but whose port setup
# or IDENTIFY quietly fails still prints a 'controller ready' line.
AHCI_IMG := build/ahci.img
ahci-image:
	@mkdir -p build
	dd if=/dev/zero of=$(AHCI_IMG) bs=1M count=8 status=none
	@echo "ahci: $(AHCI_IMG) (8 MiB blank SATA disk)"

# DDR-876 (Group 4 item 25): Intel e1000e. Attaches a real e1000e NIC and
# requires the driver to map BAR0, read a MAC out of the Receive Address
# registers, and bring the ring up. The MAC assertion is what makes this more
# than a probe test: QEMU's default e1000e MAC begins 52:54:00, so a driver
# that found the device but read the wrong register would print zeros and fail.
#
# 'RX OK' is the assertion that matters most: it means a broadcast ARP went out
# and slirp's reply came back through the RX ring. That one round trip is the
# only thing that proves the descriptor rings, the DD bit and the tail pointer
# are right — all three can be wrong while the device still probes cleanly.
# DDR-882 (Group 3 item 17a): SRAT NUMA topology, against a QEMU machine that
# genuinely has two memory nodes.
#
# 'node1 mem=256MiB' is the assertion that carries the weight. A parser that
# finds SRAT but reads the base/length fields at the wrong offsets still
# reports a node COUNT, and only an exact byte total shows it walked the
# sub-tables correctly. node0 is 249MiB, not 250: its low range is split around
# the legacy hole, which is also why ranges=3 for two nodes. The 250M/262M split
# is deliberate — see boot_test.sh: a 256/256 split is max-order aligned and
# leaves item 17b straddle-splitting untested.
#
# NO FORBIDDEN SENTINEL, deliberately. The rejection check is folded into the
# required line as 'rejected=0', so the DDR-785 early exit stays eligible and
# the gate stops as soon as numa_init() has printed — before lapic_init()
# brings up the second vCPU. A FORBIDDEN pattern would disable early exit and
# expose this gate to the unresolved lost-thread defect (DDR-880).
# DDR-882 (Group 3 item 17b): node-aware ALLOCATION, not just topology.
#
# Parsing SRAT proves nothing about allocation — an allocator that ignores its
# node argument passes every assertion in smoke-numa. This asks node 1 for a
# frame and requires the address to land inside node 1's range.
#
# The rebucket line is asserted too, but only on what is STABLE. node0=59904 is
# structural — node 0 is 250 MiB and the managed range starts at 16 MiB, so it
# contributes 234 MiB = 59904 pages. The
# block count and node1's exact page count are NOT asserted: they shift with how
# much was allocated before the rebucket runs (194/65320 under the probe vs
# 198/65323 without it), so pinning them would be a gate that fails on unrelated
# allocation changes.
#
# 'node1=6' still has teeth: a rebucket that filed everything onto node 0 leaves
# node1=0, and one that mis-split straddling blocks moves node0 off 61440.
# ---- DDR-886 (Group 4 item 22): UEFI boot path ---------------------------
# clang emits PE32+ directly and lld-link is already installed, so no EDK2 or
# gnu-efi dependency is introduced (DDR-886 section 2). -Werror as everywhere.
# UEFI_EFI is defined near the top (with STAGE1_BIN): $(KERNEL_BIN) lists it
# as a prerequisite, and make expands prerequisite lists when it reads the rule.
ESP_IMG  := build/esp.img

$(UEFI_EFI): boot/uefi/loader.c boot/uefi/efi.h
	clang --target=x86_64-unknown-windows -ffreestanding -fshort-wchar -mno-red-zone \
	      -Wall -Wextra -Werror -c boot/uefi/loader.c -o build/uefi_loader.obj
	lld-link-18 -subsystem:efi_application -entry:efi_main -nodefaultlib -Brepro \
	      build/uefi_loader.obj -out:$(UEFI_EFI)
# -Brepro (DDR-1143 sec.10.6 finding 2): without it the PE TimeDateStamp is the
# link time, so identical source gives a different BOOTX64.EFI on every build --
# measured, one byte at offset 129. The installer embeds this file in
# kernel.bin, where that would make every pinned kernel hash unreproducible.

# A FAT ESP carrying the loader at the removable-media path plus the SAME
# kernel.bin the legacy path uses. Byte-identical on purpose: nothing in the
# kernel is conditional on which loader ran.
esp-image: $(UEFI_EFI) $(KERNEL_BIN)
	dd if=/dev/zero of=$(ESP_IMG) bs=1M count=48 status=none
	mkfs.fat -F 32 -n PRADYOSESP $(ESP_IMG) >/dev/null
	mmd -i $(ESP_IMG) ::/EFI ::/EFI/BOOT
	mcopy -i $(ESP_IMG) $(UEFI_EFI) ::/EFI/BOOT/BOOTX64.EFI
	mcopy -i $(ESP_IMG) $(KERNEL_BIN) ::/KERNEL.BIN
	@echo "esp: $(ESP_IMG) (BOOTX64.EFI + KERNEL.BIN)"

# The sentinel is IDENTICAL to every other boot gate on purpose: it proves the
# same unmodified kernel reaches the same state through a completely different
# loader. A UEFI-specific sentinel would let the two paths drift while both
# looked green. '[uefi] handoff' is required too so a failure can be attributed
# to the loader rather than the kernel.
#
# The E820 entry COUNT is required too, and that is what proves the HANDOFF.
# Mutation testing found the gate blind without it: handing the kernel a
# deliberately wrong boot_info pointer still reached NEXUS KERNEL OK, because
# that sentinel prints before the memory map is used for anything. 16 is the
# merged count for this OVMF machine; garbage at a wrong pointer will not be 16.
# ---- DDR-896 (Group 9 item 48): hybrid BIOS + UEFI ISO -------------------
# Multiboot2 is SUPERSEDED (owner-approved, DDR-896). The ISO carries the two
# loaders this project already proved independently rather than adding a third
# handoff contract that would hand control in 32-bit protected mode.
#
# BIOS arm: floppy emulation at 2.88 MiB. El Torito then presents pradyos.img
# to the BIOS as drive 0 with 512-byte sectors, which is exactly what stage1
# already reads. No-emulation boot would hand it 2048-byte CD sectors and every
# LBA in stage1/stage2 would address the wrong place.
#
# UEFI arm: build/esp.img verbatim — the same FAT ESP smoke-uefi already boots.
ISO_IMG   := build/pradyos.iso
ISO_HD    := build/pradyos-hd.img

# El Torito HARD-DISK emulation: drive 0x80, 512-byte sectors, EDD supported.
# Floppy emulation was tried first and MEASURED to fail — emulated floppies do
# not implement INT 13h AH=42h, and stage1 issues exactly that, printing
# 'PRADYOS S1: DISK READ ERROR'. No-emulation is worse: 2048-byte CD sectors
# would put every LBA four times too deep. Hard-disk emulation needs an MBR
# partition table, which mk_hdimg.py writes into a COPY.
$(ISO_HD): $(IMG)
	python3 tools/build/mk_hdimg.py $(IMG) $(ISO_HD)

# Operator decisions, PR #17 comment 5822830053:
#  item 37 - the ISO carries THIRD_PARTY_NOTICES.txt (lwIP BSD-3, musl MIT +
#            its BSD portions), GENERATED from third_party/ at build time so it
#            cannot drift from what is actually linked (tools/build/mk_notices.sh);
#            LICENSE.txt (the proprietary licence) rides beside it.
#  EULA.txt + PRIVACY.txt (docs/legal, comment 5822896320) ride on the ISO too.
#  item 63 - a SHA-256 of the ISO is published as $(ISO_IMG).sha256, in the
#            standard `sha256sum -c` format with a BARE filename so it verifies
#            from whatever directory the two files are downloaded into. Signing
#            stays deferred (no key exists yet); a checksum proves integrity
#            against corruption, NOT authenticity against a hostile mirror.
# -R -J add Rock Ridge / Joliet so those long names survive; they touch only
# the directory records, not the El Torito boot catalogue both arms boot from.
iso: $(ISO_HD) esp-image
	@rm -rf build/isoroot && mkdir -p build/isoroot/boot
	cp $(ISO_HD)     build/isoroot/boot/pradyos.img
	cp build/esp.img build/isoroot/boot/esp.img
	bash tools/build/mk_notices.sh build/isoroot/THIRD_PARTY_NOTICES.txt
	cp LICENSE build/isoroot/LICENSE.txt
	cp docs/legal/EULA.txt docs/legal/PRIVACY.txt build/isoroot/
	xorriso -as mkisofs \
	    -V PRADYOS -R -J \
	    -b boot/pradyos.img -hard-disk-boot \
	    -eltorito-alt-boot -e boot/esp.img -no-emul-boot \
	    -o $(ISO_IMG) build/isoroot
	cd build && sha256sum $(notdir $(ISO_IMG)) > $(notdir $(ISO_IMG)).sha256
	@echo "iso: $(ISO_IMG) ($$(stat -c%s $(ISO_IMG)) bytes, BIOS+UEFI)"
	@echo "iso: sha256 $$(cut -d' ' -f1 $(ISO_IMG).sha256)"
smoke-iso-x86: iso
	@# Packaging arms (items 37/63). Read BACK out of the built ISO rather than
	@# out of build/isoroot: a file staged but dropped by xorriso would pass a
	@# check of the staging directory. The checksum is verified with the tool
	@# a user would run, from the directory a user would run it in.
	@rm -rf build/iso_extract && mkdir -p build/iso_extract
	@xorriso -osirrox on -indev $(ISO_IMG) \
	    -extract /THIRD_PARTY_NOTICES.txt build/iso_extract/THIRD_PARTY_NOTICES.txt \
	    -extract /LICENSE.txt build/iso_extract/LICENSE.txt \
	    -extract /EULA.txt build/iso_extract/EULA.txt \
	    -extract /PRIVACY.txt build/iso_extract/PRIVACY.txt >/dev/null 2>&1 \
	    || { echo "[iso] FAIL: notices/licence not on the ISO"; exit 1; }
	@grep -qF 'Swedish Institute of Computer Science' build/iso_extract/THIRD_PARTY_NOTICES.txt || { echo "[iso] FAIL: lwIP notice missing from ISO"; exit 1; }
	@grep -qF 'Rich Felker' build/iso_extract/THIRD_PARTY_NOTICES.txt || { echo "[iso] FAIL: musl notice missing from ISO"; exit 1; }
	@cmp -s build/iso_extract/LICENSE.txt LICENSE || { echo "[iso] FAIL: LICENSE.txt on ISO differs from LICENSE"; exit 1; }
	@cmp -s build/iso_extract/EULA.txt docs/legal/EULA.txt && cmp -s build/iso_extract/PRIVACY.txt docs/legal/PRIVACY.txt || { echo "[iso] FAIL: EULA/PRIVACY on ISO differ from docs/legal"; exit 1; }
	@(cd build && sha256sum -c --quiet $(notdir $(ISO_IMG)).sha256) || { echo "[iso] FAIL: published sha256 does not verify"; exit 1; }
	@echo "[iso] packaging OK — notices, licence, EULA, privacy on the ISO, sha256 verifies"
	@echo "[iso] BIOS arm..."
	@timeout 120 qemu-system-x86_64 -machine q35 -cdrom $(ISO_IMG) -boot d \
	    -no-reboot -display none -monitor none -serial file:build/iso_bios.log >/dev/null 2>&1 || true
	@grep -q 'NEXUS KERNEL OK' build/iso_bios.log || { echo "[iso] FAIL: BIOS arm did not reach the kernel"; tail -20 build/iso_bios.log; exit 1; }
	@echo "[iso] BIOS arm OK"
	@echo "[iso] UEFI arm..."
	@cp /usr/share/OVMF/OVMF_VARS_4M.fd build/iso_vars.fd
	@timeout 120 qemu-system-x86_64 -machine q35 \
	    -drive if=pflash,format=raw,unit=0,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
	    -drive if=pflash,format=raw,unit=1,file=build/iso_vars.fd \
	    -cdrom $(ISO_IMG) -boot d \
	    -no-reboot -display none -monitor none -serial file:build/iso_uefi.log >/dev/null 2>&1 || true
	@grep -q '\[uefi\] handoff' build/iso_uefi.log || { echo "[iso] FAIL: UEFI arm loader did not hand off"; tail -20 build/iso_uefi.log; exit 1; }
	@grep -q 'NEXUS KERNEL OK' build/iso_uefi.log || { echo "[iso] FAIL: UEFI arm did not reach the kernel"; tail -20 build/iso_uefi.log; exit 1; }
	@echo "[iso] UEFI arm OK — one ISO, both boot paths, same sentinel"

# DDR-1192: on a graphics FAIL, print every line the compositor and the surface
# client wrote, not only the console tail (the 2a49a73 failure left 30 heartbeat
# lines and nothing from either program). The marker list is read from their
# sources at gate time, so a new marker is covered without editing this.
ISO_SURF_MARKS = build/gatelogs/iso_surf_markers.txt
ISO_SURF_DIAG = { mkdir -p build/gatelogs; \
	  grep -ohE 'PRADYOS_[A-Z0-9_]+' $(USER_COMP_SRC) user/screenkeys.h $(USER_SURF_SRC) | sort -u > $(ISO_SURF_MARKS); \
	  echo "[iso-user] compositor + surfacetest lines (DDR-1192):"; \
	  grep -aFf $(ISO_SURF_MARKS) build/iso_user.log | tail -120; \
	  echo "[iso-user] $$(grep -acFf $(ISO_SURF_MARKS) build/iso_user.log) such lines; full log: build/iso_user.log"; }

# DDR-972 (fixes DDR-971): the ISO must boot an OS, not just a kernel.
#
# smoke-iso-x86 asserts NEXUS KERNEL OK, which prints at line 30 of 145 — about
# 60 lines before userspace starts. DDR-971 measured an ISO that passed that
# gate and then idled forever at rqdepth=1 curpid=0 with no PRISM, no aetherd
# and no filesystem. This gate is what would have caught it, and what stops it
# reopening: it drives the SHELL over the ISO's serial console and asserts on
# what the commands actually DO.
#
# Fixtures differ from smoke-shell deliberately: the ISO root is a freshly
# formatted SFS ramdisk and starts EMPTY, so there is no /HELLO.TXT to list.
# The file this asserts on is one the gate creates itself, which is a stronger
# check anyway — it proves a write reached the root and was read back.
smoke-iso-userspace: iso
	@echo "[iso-user] booting the ISO and driving PRISM..."
	@SHIN=$$(mktemp -u /tmp/pradyos_iso.XXXXXX); rm -f build/iso_user.log; mkfifo "$$SHIN"; \
	( exec > "$$SHIN"; \
	  for i in $$(seq 1 600); do grep -q PRISM_READY build/iso_user.log 2>/dev/null && break; sleep 0.1; done; \
	  sleep 1; \
	  printf 'echo iso-live-marker-3f7\n'; sleep 0.6; \
	  printf 'uname\n'; sleep 0.6; \
	  printf 'free\n'; sleep 0.6; \
	  printf 'uptime\n'; sleep 0.6; \
	  printf 'ps\n'; sleep 0.6; \
	  printf 'echo iso-file-content-9k2 > /ISOTEST.TXT\n'; sleep 0.8; \
	  printf 'ls /\n'; sleep 0.8; \
	  printf 'cat /ISOTEST.TXT\n'; sleep 0.8; \
	  printf 'rm /ISOTEST.TXT\n'; sleep 0.8; \
	  printf 'exit\n'; sleep 0.5 ) & \
	timeout 180 qemu-system-x86_64 -machine q35 -cdrom $(ISO_IMG) -boot d $(TESTPACK) \
	    -device $(GUI_GPU) \
	    -netdev user,id=net0 -device virtio-net-pci,netdev=net0 \
	    -no-reboot -display none -monitor none \
	    -serial stdio < "$$SHIN" > build/iso_user.log 2>/dev/null || true; \
	rm -f "$$SHIN"
	@# 1. the root actually mounted — the DDR-971 failure was its absence
	@grep -q 'ramdisk. formatted SFS' build/iso_user.log || { echo "[iso-user] FAIL: no ramdisk root"; tail -20 build/iso_user.log; exit 1; }
	@grep -qE '\[fs\] mounted' build/iso_user.log || { echo "[iso-user] FAIL: nothing mounted"; tail -20 build/iso_user.log; exit 1; }
	@# DDR-1214 arm I: the kernel's SFS self-test and the boot-loaded ELFs wrote
	@#    to the ISO's ramdisks. They failed whenever the ADR-032 budget proof left
	@#    the init thread's bucket empty in the current tick. Each pattern is one
	@#    kputs in kernel/main.c, so another thread's output cannot split it.
	@grep -qF 'byte-exact OK' build/iso_user.log || { echo "[iso-user] FAIL: SFS 64K write/read (DDR-1214)"; grep -aF '[sfs]' build/iso_user.log | tail -8; exit 1; }
	@grep -qF '[sfs] hier dirs OK' build/iso_user.log || { echo "[iso-user] FAIL: SFS hier dirs (DDR-1214)"; grep -aF '[sfs]' build/iso_user.log | tail -8; exit 1; }
	@if grep -qF '[user] SFS write failed' build/iso_user.log; then echo "[iso-user] FAIL: boot ELF not written to SFS (DDR-1214)"; grep -aF '[user] SFS write failed' build/iso_user.log | head -8; exit 1; fi
	@# 2. userspace came up
	@grep -q 'PRISM_READY' build/iso_user.log || { echo "[iso-user] FAIL: PRISM never started"; tail -30 build/iso_user.log; exit 1; }
	@grep -q 'aetherd:' build/iso_user.log || { echo "[iso-user] FAIL: AETHER daemon never started"; tail -30 build/iso_user.log; exit 1; }
	@grep -q 'PRADYOS_AGENT_DONE' build/iso_user.log || { echo "[iso-user] FAIL: agent did not complete"; tail -30 build/iso_user.log; exit 1; }
	@# 3. the shell RESPONDS — echo proves the console read a command and ran it
	@grep -qF 'iso-live-marker-3f7' build/iso_user.log || { echo "[iso-user] FAIL: shell did not execute echo"; tail -30 build/iso_user.log; exit 1; }
	@# 4. introspection builtins return their documented SHAPES, not just exit 0
	@grep -qE 'uname: .*cpus='  build/iso_user.log || { echo "[iso-user] FAIL: uname"; exit 1; }
	@grep -qE 'mem: total=[0-9]+K free=[0-9]+K used=[0-9]+K' build/iso_user.log || { echo "[iso-user] FAIL: free"; exit 1; }
	@grep -qE 'uptime: [0-9]+s' build/iso_user.log || { echo "[iso-user] FAIL: uptime"; exit 1; }
	@grep -qE 'PID +PPID S U +CPUms +DISP NAME' build/iso_user.log || { echo "[iso-user] FAIL: ps header"; exit 1; }
	@# 5. a real write/read/delete round-trip on the ISO's own root. Three
	@#    assertions, none sufficient alone: the file must LIST (it was created),
	@#    its CONTENT must read back (the write reached the medium), and rm must
	@#    confirm (delete works). A root that mounted read-only would pass none.
	@grep -qE '(^|prism> )ISOTEST\.TXT$$' build/iso_user.log || { echo "[iso-user] FAIL: created file not listed"; tail -30 build/iso_user.log; exit 1; }
	@grep -qF 'iso-file-content-9k2' build/iso_user.log || { echo "[iso-user] FAIL: content did not read back"; tail -30 build/iso_user.log; exit 1; }
	@grep -qF 'rm: removed /ISOTEST.TXT' build/iso_user.log || { echo "[iso-user] FAIL: rm did not remove"; tail -30 build/iso_user.log; exit 1; }
	@# 6. the graphics stack initialises from the ISO when a GPU is present, and
	@#    a ring-3 client completes a surface lifecycle against it.
	@grep -q 'PRADYOS_GPU_FB_OK' build/iso_user.log || { echo "[iso-user] FAIL: no framebuffer from the ISO"; tail -30 build/iso_user.log; $(ISO_SURF_DIAG); exit 1; }
	@grep -q 'PRADYOS_SURFACE_CLIENT_OK' build/iso_user.log || { echo "[iso-user] FAIL: surface lifecycle"; tail -30 build/iso_user.log; $(ISO_SURF_DIAG); exit 1; }
	@# 7. lwIP carries real loopback traffic — not just "the NIC linked up".
	@grep -q 'PRADYOS_NET_LO_OK' build/iso_user.log || { echo "[iso-user] FAIL: no lwIP loopback traffic"; tail -30 build/iso_user.log; exit 1; }
	@if grep -qiE '\[panic\]|KERNEL PANIC' build/iso_user.log; then echo "[iso-user] FAIL: kernel panic"; tail -30 build/iso_user.log; exit 1; fi
	@echo "[iso-user] PASS — ISO boots a live OS: SFS root + PRISM + AETHER agent + write/read/delete round-trip"

# DDR-978: the old assertions were `[uefi] handoff` + the E820 line, and BOTH are
# true of a machine with ZERO PCI devices. That is exactly what this gate was
# passing on: under OVMF the kernel found no RSDP (firmware publishes it via the
# EFI Configuration Table, not the legacy 0xE0000 window), so no MCFG, so PCIe
# enumerated NOTHING -- no disk, no net, no GPU -- and no MADT, so no APs. The
# ISO "worked" only because DDR-972's ramdisk fallback fires on blk_count()==0,
# the very condition the defect creates. Fourth vacuous gate in this project
# (DDR-971, DDR-973 sec.6, DDR-880's harness-echo detector).
#
# The FORBIDDEN sentinels are the discriminating half: each is the literal line
# the broken path printed, so a regression fails here instead of passing.
smoke-uefi: esp-image
	KSHA=$$(sha256sum build/kernel.bin | cut -c1-16); KLEN=$$(stat -c %s build/kernel.bin); \
	TIMEOUT_S=90 QEMU_UEFI=1 QEMU_PROBES=kimg \
	EXTRA_SENTINEL="$$(printf '[kimg] src=uefi len=%s sha=%s' "$$KLEN" "$$KSHA")$$(printf '\n[uefi] handoff\nNEXUS: E820 map, entries=0x0000000000000010\nACPI: RSDP from loader\nACPI: FADT ok\nPCIe: ECAM\n[pmm] boot tables n=7 free=0 .')" \
	FORBIDDEN_SENTINEL="$$(printf '[uefi] FATAL\nACPI: RSDP not found\nPCIe: no MCFG table\nACPI: loader RSDP rejected\n[kimg] refused\nKIMG FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(ESP_IMG)

# DDR-1278: more than 1 GiB of memory. The firmware's tables then lie above the kernel's
# identity map. 6144 MB: memory above 4 GiB as well. Mutants HI1 and HI2.
smoke-highmem: $(IMG) fat-image sfs-image
	for mb in 2048 6144; do \
	    TIMEOUT_S=90 QEMU_MEM=$$mb QEMU_SMP=2 QEMU_PROBES=none \
	    EXTRA_SENTINEL="$$(printf '[acpi] high=1 pages=\nACPI: FADT ok, S5 found\nPCIe: ECAM\n[acpi] S3 ready: FACS and PM1 events found\n[pmm] boot tables n=\n free=0 .\nprism> ')" \
	        bash tools/qemu_runner/boot_test.sh $(IMG) || exit 1; \
	done

# DDR-1142: the UEFI GOP framebuffer path. OVMF on q35's std-vga is the PROXY
# (no physical UEFI board is available here): OVMF's QemuVideoDxe publishes a
# real GOP over a real PCI BAR. Arm S reads the SCANOUT through a QMP screendump,
# because "wrote a pattern and read it back" passes on plain RAM at a wrong
# address. Arm B boots the BIOS image and requires "[fb] gop none". M2 (stride
# ignored) is UNDETECTABLE on this proxy -- its mode has stride == width.
smoke-gop: esp-image $(IMG) fat-image sfs-image
	TIMEOUT_S=300 bash tools/ci/gop_gate.sh $(ESP_IMG) $(IMG)

# DDR-1078: the FIRST gate ever to exercise DDR-885's remote-steal pass.
# `rq_steal` tries same-node victims first and then anywhere, and until now the
# second pass had NEVER executed: without a `cpus=` clause QEMU emits no SRAT
# Local APIC Affinity entry, so every CPU read as node 0 and the same-node pass
# matched every victim (boot_test.sh's NUMAOPT records the measurement).
#
# ONE CPU PER NODE IS THE DESIGN, and it defeats the vacuity trap DDR-1073 §2
# named: a bare `remote=N` count discriminates nothing, because a correct kernel
# legitimately reports remote=0 whenever the local pass keeps succeeding. With
# CPU0 on node 0 and CPU1 on node 1 there is exactly one possible victim and it
# is always remote, so `local=0` is STRUCTURALLY REQUIRED (any non-zero local
# means the node mapping broke) and `remote > 0` says the second pass ran AND
# succeeded. Adding CPUs would weaken it -- two on one node hands `local` a
# legitimate non-zero value again.
#
# The FORBIDDEN sentinel is deliberate HERE and deliberately absent from
# smoke-numa above. That gate keeps its rejection check inside the required line
# because a FORBIDDEN pattern disables the DDR-785 early exit, and its sentinels
# land at line ~75 of the boot. This one's lands at ~365, after rqstress_proof(),
# so there is almost no early exit to lose -- and `remote > 0` cannot be written
# as a required substring, so the forbidden form is the only way to assert the
# positive half. Per DDR-1043 this gate runs its full window by design.
smoke-numa-steal: $(IMG) fat-image sfs-image
	TIMEOUT_S=180 QEMU_NUMA=1 \
	EXTRA_SENTINEL='[sched] steal local=0 remote=' \
	FORBIDDEN_SENTINEL='[sched] steal local=0 remote=0' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-numa-alloc: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_NUMA=1 QEMU_PROBES=numaalloc \
	EXTRA_SENTINEL="$$(printf 'node0=59904 node1=6\n[numa] alloc node1 -> node1 OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-numa: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_NUMA=1 \
	EXTRA_SENTINEL="$$(printf '[numa] nodes=2 ranges=3 rejected=0\n[numa] node0 mem=249MiB\n[numa] node1 mem=262MiB')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-e1000e: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_E1000E=1 \
	EXTRA_SENTINEL="$$(printf '[e1000e] up, mac=52:54:00:\n[e1000e] TX OK\n[e1000e] RX OK n=')" \
	FORBIDDEN_SENTINEL="$$(printf '[e1000e] BAR0 unassigned\n[e1000e] cannot map BAR0\n[e1000e] netbuf exhausted\n[e1000e] out of memory\n[e1000e] implausible BAR0 size\n[e1000e] TX failed\n[e1000e] RX timeout')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-ahci: $(IMG) fat-image sfs-image ahci-image
	TIMEOUT_S=90 QEMU_AHCI_IMG=$(AHCI_IMG) \
	EXTRA_SENTINEL="$$(printf '[ahci] port disk, sectors=16384\n[ahci] flush rc=0')" \
	FORBIDDEN_SENTINEL="$$(printf '[ahci] flush FAIL\n[ahci] IDENTIFY failed\n[ahci] port would not stop\n[ahci] cannot map ABAR')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# ADR-038 demand-paged-stack gate. THREE arms in one boot (the probe runs them
# in order; arm 3 is fatal by design so it is last):
#   arm 1 growth  -> PRADYOS_STACK_GROW_OK      (64 pages faulted in below the
#                                                8-page eager window)
#   arm 2 syscall -> PRADYOS_STACK_SYSCALL_OK   (write(2) from a buffer on a
#                                                DEMAND-mapped page: this is the
#                                                exact shape Option 1 failed
#                                                0/30 on, via ADR-022's
#                                                never-faults validator)
#   arm 3 guard   -> PRADYOS_STACK_GUARD_ARM then the process is KILLED by the
#                    guard page. The kernel must survive: PRADYOS_SFS_OK is
#                    asserted as a liveness witness AFTER the kill, and the
#                    probe's own "guard page was fillable" line is FORBIDDEN.
# A gate asserting only arm 1 would have passed the regression that motivated it.
smoke-stack-demand: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_PROBES=stackdemand \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_STACK_GROW_OK\nPRADYOS_STACK_SYSCALL_OK\nPRADYOS_STACK_GUARD_ARM')" \
	FORBIDDEN_SENTINEL="$$(printf 'STACKDEMAND FAIL\nstackdemand probe FAILED to load')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-ftruncate: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_PROBES=ftruncate \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_FTRUNCATE_OK')" \
	FORBIDDEN_SENTINEL="FTRUNC FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1182: the open access mode is enforced on every FD_VFS path. One line
# per arm, each pinned to the exact value; see the DDR for what each arm reads
# on the unfixed tree. Arm H is a regression arm (O_RDWR still works).
smoke-accmode: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_PROBES=accmode \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ACCMODE_A ro_write=-9\nPRADYOS_ACCMODE_B wo_read=-9\nPRADYOS_ACCMODE_C ring_ro_write=-9 ring_wo_read=-9\nPRADYOS_ACCMODE_D ro_ftrunc=-22 size=8\nPRADYOS_ACCMODE_E acc3=-22 ro_trunc=-13 size=8\nPRADYOS_ACCMODE_F dup_ro_write=-9\nPRADYOS_ACCMODE_G wo_mmap=-13\nPRADYOS_ACCMODE_H rw_write=4 rw_read=4\nPRADYOS_ACCMODE_DONE')" \
	FORBIDDEN_SENTINEL="$$(printf 'ACCMODE FAIL\naccmode probe FAILED to load')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-fsrm: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_FSRM_OK')" \
	FORBIDDEN_SENTINEL="FSRM FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-962: sfs_rename, the half of DDR-956 that has never had a gate. DDR-958's
# smoke-rename drives PRISM's `mv`, which reaches only the FAT root, so it says
# nothing about SFS. This probe is spawned SFS-rooted (main.c, probe_enabled).
#
# Three arms, and each one fails against a stub sfs_rename that returns 0:
#   _OK      the destination reads back the source's exact BYTES, and the source
#            stops opening. Asserting only that the destination opens would pass
#            for a rename that made an empty entry and dropped the inode.
#   _ENOENT  renaming an absent path must fail -- the stub-catcher.
#   _LFN     a long source name is retired: the old name stops resolving and the
#            new one holds the payload. SFS has no VFAT chain to corrupt, so what
#            this exercises is the leaf-slot name copy, name_len, and FNV1a32
#            keying of a name that does not fit the 8.3 shape.
#
# Forbidden sentinels per DDR-956 sec.5; they make the gate ineligible for the
# DDR-785 early exit, so it burns its full window and 90 s is budgeted for that.
smoke-rename-sfs: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_PROBES=rename-sfs \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SFS_RENAME_OK\nPRADYOS_SFS_RENAME_ENOENT\nPRADYOS_SFS_RENAME_LFN')" \
	FORBIDDEN_SENTINEL="$$(printf 'SFS RENAME FAIL\n[vblk] compl wait timeout\n[vblk] slot wait timeout')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-973: FAT32 multi-cluster reads. ADR-024 sec.D5 deferred init-driven
# execve-respawn on the report that "execve of a large musl-C ELF read from FAT32
# corrupts the loaded image", attributed only as "most likely FAT32 multi-cluster
# reads". That attribution was never measured, and the function the backlog names
# (`read_cluster_chain`) does not exist in this repo -- the reader is fat32_read.
# The defect did not reproduce: `run /CMUSL.ELF` (30,488 B = 60 clusters) execve'd
# clean. This gate makes that refutation permanent and byte-exact. DDR-973 sec.3-5.
#
# mkfs.fat -F32 over 64 MiB gives 1 sector per cluster, so /BIGPAT.BIN (65,536 B)
# is 128 clusters -- 8x the reach of /BIG8K.TXT, the deepest chain any existing
# gate reads. Arm A scans every byte against (7n + 3 + 31*(n>>8)) & 0xFF -- see the
# fat-image recipe for why the second term is load-bearing -- arm B re-walks the
# chain from the head 6 more times at cluster-edge offsets, arm C is ADR-024's case.
#
# WHY THE COUNT ASSERTION BELOW. Arm C execve's /CMUSL.ELF, which prints the same
# PRADYOS_MUSL_OK the boot's SFS-loaded copy does (main.c CMUSL.ELF). A plain
# EXTRA_SENTINEL would therefore pass on the boot copy alone and prove nothing
# about arm C. The denominator is 1 (that boot copy), so the gate demands 2 (R17).
smoke-fat32-multicluster: $(IMG) fat-image sfs-image
	@rm -f build/fat32mc_serial.log
	TIMEOUT_S=90 QEMU_PROBES=fat32mc \
	KEEP_SERIAL=1 SERIAL_LOG=build/fat32mc_serial.log \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_FAT32_MC_OK bytes=65536 clusters=128 straddles=6')" \
	FORBIDDEN_SENTINEL="FAT32MC FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@# Arm C: the execve'd copy must be the SECOND occurrence. One means arm C's
	@# execve never landed -- exactly the ADR-024 symptom -- and the gate fails.
	@# grep -c prints "0" AND exits 1 when there is no match, so `|| echo 0` would
	@# make n="0 0" and the -lt test a syntax error. `|| true` keeps grep's own count;
	@# the :- default covers a missing file, where grep prints nothing and exits 2.
	@n=$$(grep -acF 'PRADYOS_MUSL_OK' build/fat32mc_serial.log 2>/dev/null || true); n=$${n:-0}; \
	  if [ "$$n" -lt 2 ]; then \
	    echo "[smoke] FAIL: arm C -- PRADYOS_MUSL_OK appeared $$n time(s), want 2"; \
	    echo "[smoke]   1 = boot's SFS-loaded cmusl only; the FAT32 execve of"; \
	    echo "[smoke]   /CMUSL.ELF (30,488 B, 60 clusters) did not produce a running image."; \
	    grep -anF 'FAT32MC FAIL' build/fat32mc_serial.log | head -5; \
	    exit 1; \
	  fi; \
	  echo "[smoke] fat32-multicluster: 65536 B / 128 clusters verified, 6 straddles, arm C execve OK ($$n/2 MUSL_OK)"

# DDR-1236: the FAT32 driver on failing disks and damaged volumes.
#
# First on the build host, against a disk in memory (tools/ci/fat32_test.c, arms F1
# to F22), with fsck.fat over the volumes that arms F13 and F18 leave, and mdir over
# F18's names. Then on the kernel: a copy of the test image with damaged files in
# /BAD, and QEMU's blkdebug failing every read of one sector (arms K1 to K6 of
# user/fat32mctest.c); mdir looks at K5's names afterwards. A red host arm does not
# stop the boot, so that one run shows both.
FAT32_BAD := build/fat32bad.img
FAT32_INC := $(foreach d,kernel kernel/mm kernel/proc kernel/drivers/rtc kernel/drivers/blk \
             kernel/fs/vfs kernel/fs/fat32 kernel/include kernel/ipc,-iquote $(d))
FAT32_SENT := PRADYOS_FAT32_K1 open=-2 list=-5\nPRADYOS_FAT32_K2 read=-5\nPRADYOS_FAT32_K3 before=4096 at=-5 after=4096\nPRADYOS_FAT32_K4 old=0 right=13 fsync=0\nPRADYOS_FAT32_K5 listed=2 opened=4 old=-2\nPRADYOS_FAT32_K6 open=-2 delete=-2 still=1
FAT32_LONG := Notes of the year 2026, all of them, in the order in which they were written, with a list at the end.txt
smoke-fat32: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	cc -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all $(FAT32_INC) \
	    -o build/fat32_test tools/ci/fat32_test.c kernel/fs/fat32/fat32.c
	cp $(FAT_IMG) $(FAT32_BAD)
	mmd -i $(FAT32_BAD) ::/BAD ::/BAD/LOOP ::/BAD/NAMES
	printf 'far away' > build/far.txt
	mcopy -i $(FAT32_BAD) build/far.txt ::/BAD/FAR.BIN
	mcopy -i $(FAT32_BAD) build/bigpat.bin ::/BAD/SECTOR.BIN
	python3 tools/ci/fat32_bad.py $(FAT32_BAD) build/fat32bad.rules
	@s=0; ASAN_OPTIONS=detect_leaks=0 timeout 300 build/fat32_test build || s=1; \
	for k in 1 2 8 names; do \
	    fsck.fat -n build/fat32-$$k.img > build/gatelogs/fsck-$$k.log 2>&1 || { \
	        echo "[fat32] FAIL fsck.fat, volume $$k:"; cat build/gatelogs/fsck-$$k.log; s=1; }; \
	done; \
	mdir -b -i build/fat32-names.img ::/ 2>&1 | LC_ALL=C sort > build/gatelogs/mdir-names.txt; \
	LC_ALL=C sort build/fat32-names.txt | cmp - build/gatelogs/mdir-names.txt || { \
	    echo "[fat32] FAIL mdir lists other names than F18 has written"; s=1; }; \
	SERIAL_LOG=$(CURDIR)/build/gatelogs/fat32.log KEEP_SERIAL=1 TIMEOUT_S=90 QEMU_PROBES=fat32mc \
	QEMU_FAT_IMG=$(FAT32_BAD) QEMU_FAT_RULES=build/fat32bad.rules \
	EXTRA_SENTINEL="$$(printf '$(FAT32_SENT)')" \
	FORBIDDEN_SENTINEL="FAT32MC FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG) || s=1; \
	printf '::/BAD/NAMES/%s\n' 'Notes of 2025.txt' '$(FAT32_LONG)' > build/k5.txt; \
	mdir -b -i $(FAT32_BAD) ::/BAD/NAMES 2>&1 | cmp - build/k5.txt || { \
	    echo "[fat32] FAIL mdir shows other names than K5 has written:"; mdir -i $(FAT32_BAD) ::/BAD/NAMES; s=1; }; \
	[ $$s = 0 ]
	@echo "[fat32] PASS: F1 to F22 on the host, K1 to K6 on the kernel"

# DDR-958: fat32_rename, driven through PRISM's `mv` builtin.
#
# WHY THE SHELL AND NOT A PROBE ELF. The natural shape is user/renametest.c
# spawned behind probe_enabled, and it was built that way first. It does not
# fit: every embedded probe costs a page-aligned 8 KiB inside kernel.bin, which
# sits 3,714 B under the 1 MiB stage-2 read window (Makefile:589, DDR-733 as
# raised by DDR-827). Adding it produced a 1,053,054 B kernel — 4,478 B over.
# Raising the window is a boot-path change needing its own DDR, so the gate
# goes through the shell instead, which costs zero image bytes AND tests the
# user-visible feature: DDR-956 shipped `mv` non-functional because fat32 had
# no rename op, and this is the gate that proves it works.
#
# Only the FAT root is covered here, because PRISM runs on the default (FAT)
# mount. sfs_rename stays where DDR-956 left it -- implemented, ungated -- and
# gating it needs the probe ELF, i.e. the boot window above. DDR-958 sec.8.
#
# Structured exactly like smoke-shell: one FIFO feeds the guest UART once
# PRISM_READY appears, then every assertion greps the captured serial log.
# Everything from `@SHIN=` to `) & \` is ONE shell command -- keep make
# comments out of the continuation block (see the note above smoke-shell).
smoke-rename: $(IMG) fat-image sfs-image
	@echo "[rename] booting PRISM; exercising mv on the FAT root..."
	@SHIN=$$(mktemp -u /tmp/pradyos_rename.XXXXXX); rm -f build/rename_serial.log; mkfifo "$$SHIN"; \
	( exec > "$$SHIN"; \
	  for i in $$(seq 1 300); do grep -q PRISM_READY build/rename_serial.log 2>/dev/null && break; sleep 0.1; done; \
	  printf 'echo rename-payload-3v7 > /RENSRC.TXT\n'; sleep 0.6; \
	  printf 'mv /RENSRC.TXT /RENDST.TXT\n'; sleep 0.8; \
	  printf 'cat /RENDST.TXT\n'; sleep 0.6; \
	  printf 'cat /RENSRC.TXT\n'; sleep 0.6; \
	  printf 'mv /NOSUCH9z.TXT /RENX.TXT\n'; sleep 0.8; \
	  printf 'echo dst-original-8k4 > /RENOVR.TXT\n'; sleep 0.6; \
	  printf 'echo src-payload-8k4 > /RENSRC2.TXT\n'; sleep 0.6; \
	  printf 'mv /RENSRC2.TXT /RENOVR.TXT\n'; sleep 0.8; \
	  printf 'echo MARK-OVR-8k4\n'; sleep 0.5; \
	  printf 'cat /RENOVR.TXT\n'; sleep 0.6; \
	  printf 'mv /LongFileName.txt /RENLFN.TXT\n'; sleep 0.8; \
	  printf 'echo MARK-LFN-6r2\n'; sleep 0.5; \
	  printf 'cat /RENLFN.TXT\n'; sleep 0.6; \
	  printf 'cat /LongFileName.txt\n'; sleep 0.6; \
	  printf 'echo slot-probe-5q1 > /NEWSLOT.TXT\n'; sleep 0.6; \
	  printf 'echo MARK-SLOT-5q1\n'; sleep 0.5; \
	  printf 'cat /LongFileName.txt\n'; sleep 0.6; \
	  printf 'cat /NEWSLOT.TXT\n'; sleep 0.6; \
	  printf 'exit\n'; sleep 0.5 ) & \
	timeout 90 qemu-system-x86_64 -M q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=disk0 -device virtio-blk-pci,drive=disk0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=disk1 -device virtio-blk-pci,drive=disk1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=disk2 -device virtio-blk-pci,drive=disk2 \
	    -netdev user,id=net0 -device virtio-net-pci,netdev=net0 \
	    -serial stdio -display none -monitor none < "$$SHIN" > build/rename_serial.log 2>/dev/null || true; \
	rm -f "$$SHIN"
	@grep -q "PRISM_READY" build/rename_serial.log || { echo "[rename] FAIL: no PRISM_READY"; tail -30 build/rename_serial.log; exit 1; }
	@# 1. The rename itself. PRISM prints this line only when SYS_RENAME
	@#    returned 0, so a -ENOSYS fat32 (the DDR-956 state) fails here first.
	@grep -q 'mv: /RENSRC.TXT -> /RENDST.TXT' build/rename_serial.log || { echo "[rename] FAIL: mv did not report success (DDR-958)"; tail -40 build/rename_serial.log; exit 1; }
	@# 2. The DATA followed the name. Asserting only that the destination opens
	@#    would pass for a rename that created an empty entry and dropped the
	@#    cluster chain -- the payload is what proves first_clus/size carried.
	@grep -q 'rename-payload-3v7' build/rename_serial.log || { echo "[rename] FAIL: destination does not hold the source's bytes (DDR-958)"; tail -40 build/rename_serial.log; exit 1; }
	@# 3. The source is gone. A copy-style implementation reaches 1 and 2 and
	@#    fails here.
	@grep -q 'cat: cannot open /RENSRC.TXT' build/rename_serial.log || { echo "[rename] FAIL: source still readable after mv (DDR-958)"; tail -40 build/rename_serial.log; exit 1; }
	@# 4. Stub-catcher: renaming an absent path must FAIL. A handler returning 0
	@#    unconditionally passes 1-3 and cannot pass this.
	@grep -q 'mv: cannot rename /NOSUCH9z.TXT' build/rename_serial.log || { echo "[rename] FAIL: mv of an absent path did not fail (DDR-958)"; tail -40 build/rename_serial.log; exit 1; }
	@# 5. An existing destination is REPLACED, not refused and not appended to
	@#    (DDR-958 sec.4, matching sfs_rename). Positional: the marker is printed
	@#    after the mv, so only the lines below it can satisfy this.
	@sed -n '/MARK-OVR-8k4/,$$p' build/rename_serial.log | grep -q 'src-payload-8k4' || { echo "[rename] FAIL: overwritten destination does not hold the source's bytes (DDR-958)"; tail -40 build/rename_serial.log; exit 1; }
	@sed -n '/MARK-OVR-8k4/,$$p' build/rename_serial.log | grep -q 'dst-original-8k4' && { echo "[rename] FAIL: overwritten destination still holds its old bytes (DDR-958)"; tail -40 build/rename_serial.log; exit 1; } || true
	@# 6. THE LONG-NAME ARM -- the reason DDR-958 exists. /LongFileName.txt is
	@#    the FAT image's only VFAT long-named file (fat-image target). Renaming
	@#    it by overwriting the 8.3 name in place leaves the LFN fragments
	@#    spelling the OLD name, and dir_scan prefers the long name -- so the
	@#    file keeps answering to the name it was renamed away from. Arms 1-5
	@#    all pass under that bug because they use short names only.
	@sed -n '/MARK-LFN-6r2/,$$p' build/rename_serial.log | grep -q 'long name read works' || { echo "[rename] FAIL: long-named file unreadable under its new name (DDR-958)"; tail -40 build/rename_serial.log; exit 1; }
	@sed -n '/MARK-LFN-6r2/,$$p' build/rename_serial.log | grep -q 'cat: cannot open /LongFileName.txt' || { echo "[rename] FAIL: the OLD long name still resolves after mv (DDR-958)"; tail -40 build/rename_serial.log; exit 1; }
	@# 8. DDR-1190 A3.20: the OLD long name's fragments stay on disk after the
	@#    mv. A file created next can take the freed 8.3 slot; the fragments
	@#    must not name it. Positional, after the marker printed post-create.
	@sed -n '/MARK-SLOT-5q1/,$$p' build/rename_serial.log | grep -q 'cat: cannot open /LongFileName.txt' || { echo "[rename] FAIL: the OLD long name names a file created after mv (DDR-1190 A3.20)"; tail -40 build/rename_serial.log; exit 1; }
	@sed -n '/MARK-SLOT-5q1/,$$p' build/rename_serial.log | grep -q 'slot-probe-5q1' || { echo "[rename] FAIL: the file created after mv is unreadable under its own name (DDR-1190 A3.20)"; tail -40 build/rename_serial.log; exit 1; }
	@# 7. No fault attributable to this run. fat32_rename walks and rewrites
	@#    directory sectors; a bad slot offset shows up as a fault, not a wrong
	@#    string, and every assertion above would still pass.
	@#    SCOPED, deliberately: two boot probes fault ON PURPOSE every boot --
	@#    WXVIOL.ELF writes to its own text to prove W^X, and METRIC.ELF writes
	@#    the read-only metric page. A blanket '#PF' grep fails on those and
	@#    says nothing about rename. So: no kernel-level [BUG]/PANIC anywhere,
	@#    and no user trap at all once PRISM is up, which is where every mv runs.
	@! grep -qE '\[BUG\]|PANIC' build/rename_serial.log || { echo "[rename] FAIL: kernel BUG/PANIC during the rename run"; tail -40 build/rename_serial.log; exit 1; }
	@sed -n '/PRISM_READY/,$$p' build/rename_serial.log | grep -q '\[trap\]' && { echo "[rename] FAIL: user fault after PRISM came up (DDR-958)"; tail -40 build/rename_serial.log; exit 1; } || true
	@echo "[rename] PASS — fat32_rename: move, replace, absent-path refusal, long-name retirement"

# DDR-748 system-introspection gate: the SYS_SYSINFO probe reads CPU vendor/brand,
# feature bits, CPU count, uptime, and free-frame count, validates them, and prints
# PRADYOS_SYSINFO_OK. Deterministic on QEMU (stable CPUID + frame count).
smoke-sysinfo: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SYSINFO_OK')" \
	FORBIDDEN_SENTINEL="SYSINFO FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-749 wall-clock gate: the SYS_TIME probe reads the broken-down RTC time,
# prints it, and range-validates each field (exact value is host-provided, ranges
# always hold -> deterministic). PRADYOS_TIME_OK on all-pass.
smoke-time: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_TIME_OK')" \
	FORBIDDEN_SENTINEL="TIME FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-750 kernel-log gate: the SYS_DMESG probe writes a unique marker (captured
# via kputc into the log ring), reads the log back through the syscall, and
# confirms the marker is present -> PRADYOS_DMESG_OK. Ring-size-independent.
smoke-dmesg: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_DMESG_OK')" \
	FORBIDDEN_SENTINEL="DMESG FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-755 process-kill gate: the probe forks a child that spins in ring 3 forever,
# SIGKILLs it, and reaps it. PRADYOS_KILL_OK prints only if the kill+reap path
# works (the child has no exit path, so a broken kill would block wait4 -> clean
# timeout, never a false pass). Allow extra wall time for TCG signal delivery.
smoke-kill: $(IMG) fat-image sfs-image
	TIMEOUT_S=60 EXTRA_SENTINEL="$$(printf 'PRADYOS_KILL_OK')" \
	FORBIDDEN_SENTINEL="KILL FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-756 self-rename gate: the probe SYS_SETNAMEs itself to "KILROY", then walks
# SYS_GETPROCS to confirm its own process-table entry shows the new name.
# DDR-1259: a child keeps the name when its parent is gone (mutant NM1).
smoke-setname: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SETNAME_OK\nPRADYOS_SETNAME_CHILD name=PARENT .')" \
	FORBIDDEN_SENTINEL="SETNAME FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Phase 5a user gate: the kernel formats a blank SFS volume (disk2), writes the
# embedded static ELFs to it, then loads each BACK FROM SFS into a fresh
# per-process address space with W^X enforced and enters ring 3.
#   - hello prints its banner and exits cleanly via sys_exit (happy path);
#   - wxviol writes to its own RX text page -> #PF -> the kernel kills the process
#     cleanly and keeps running (W^X negative regression).
# Asserts: the loader line, the ring-3 banner, the clean exit, the user-kill
# trap line, AND a post-kill SFS self-test line (proves the kernel survived the
# fault) — full ELF-loader + W^X enforcement end-to-end. Two 8 MiB-stack loads
# push past the default 30 s, so allow more wall time.
smoke-user: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL="$$(printf '[user] ELF loaded from SFS; ring-3 thread spawned\nHELLO FROM RING-3\n[user] sys_exit(0)\n[trap] user #PF page fault\n[sfs] lz4+tags compress/readback/tag OK\nPRADYOS_TLS_OK WRITEV_OK\nPRADYOS_MUSL_OK\nPRADYOS_MUSL_P ok=1 ')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# 5d FPU-context-switch gate (ADR-023 §D8): two concurrent ring-3 processes pin
# their unique pid into XMM0, yield to interleave, and require XMM0 to survive.
# Both print PRADYOS_FPU_OK only if the scheduler saves/restores FPU state per
# thread; without it they clobber each other and print FPU_FAIL (so OK is absent
# and the gate fails). Same image as smoke-user — the test runs at boot.
smoke-fpu: $(IMG) fat-image sfs-image
	TIMEOUT_S=60 EXTRA_SENTINEL="PRADYOS_FPU_OK" FORBIDDEN_SENTINEL="PRADYOS_FPU_FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1250: XSAVE on every CPU, the start state, fork, threads and execve. The
# first boot is the only one in CI with XSAVE and more than one CPU.
smoke-fpu-state: $(IMG) fat-image sfs-image
	cc -O1 -Wall -Wextra -Werror -fPIE -pie -Ikernel/proc -o build/fpuptr tools/ci/fpuptr.c
	build/fpuptr
	TIMEOUT_S=120 QEMU_CPU=max QEMU_SMP=4 QEMU_PROBES=fpustate \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_FPUST_F1 mxcsr=8064 fcw=895 bad=0 ymm=1 .\nPRADYOS_FPUST_F2 cpus=4 ok=8 .\nPRADYOS_FPUST_F3 st=0 .\nPRADYOS_FPUST_F4 fork=8 thread=8 .\nPRADYOS_FPUST_F5 st=0 .\nPRADYOS_FPUST_F6 self=8 async=8 clean=1 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	TIMEOUT_S=120 QEMU_PROBES=fpustate \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_FPUST_F1 mxcsr=8064 fcw=895 bad=0 ymm=0 .\nPRADYOS_FPUST_F2 cpus=1 ok=8 .\nPRADYOS_FPUST_F3 st=0 .\nPRADYOS_FPUST_F4 fork=8 thread=8 .\nPRADYOS_FPUST_F5 st=0 .\nPRADYOS_FPUST_F6 self=8 async=8 clean=1 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[fpu-state] PASS: F1 F2 F3 F4 F5 F6 F7, with XSAVE on 4 CPUs and without on 1"

# 5d pradyos-init (PID 1) gate: init prints its banner, forks a child that exits
# 42, and reaps it via waitpid(-1, WNOHANG) — proving the reap path collects an
# exited child (no leaked zombie). Greps the banner AND the reap line with the
# child's exit code.
smoke-init: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL="$$(printf 'PRADYOS_INIT_OK\ninit: reaped PID=\n[svc] start exectest pid=\n[svc] exit exectest\n[svc] refuse agentsvc\n[svc] giveup missing after 3 restarts')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# 5e PRISM shell gate (ADR-024 §D6): boot with -serial stdio, pipe a command
# script (echo / help / exit) into the guest UART, and assert the shell came up
# and ran the builtins with no kernel panic. Self-contained (boot_test.sh is
# output-only). FAT32 carries /PRISM.ELF (init execve's it); SFS carries init.
# DDR-916/TASK3: the QEMU bound below was `timeout 60`, which is LESS than this
# gate's own measured duration — tools/ci/gate_shards.txt records smoke-shell at
# 61 s. Derived floor: the feeder's sleeps total 31.4 s AFTER it waits for
# PRISM_READY, which lands ~30 s into boot => ~62 s required. 120 s is ~2x that
# measured floor, not a guess.
#
# DDR-881 job control: the feeder backgrounds TWO copies of /EXECTEST.ELF.
# `fg %1` foregrounds and reaps job [1], which is the fg-path coverage. Job [2]
# is never foregrounded, so it finishes on its own and jobs_reap()
# (user/prism.c:251, called at the prompt from :313) reports it as
# "Done(0)   /EXECTEST.ELF" — the string this gate asserts at the grep below.
# With only ONE job the gate could never pass: `fg` consumes the job
# synchronously, so there is nothing left for jobs_reap to announce, which is
# correct shell behaviour (bash does not print Done for a job you foregrounded).
# The sleep after the second `jobs` is 1.2 s so job [2] has exited by then.
#
# NOTE: everything from the `@SHIN=...` line to `) & \` is ONE shell command
# joined by backslash continuations. A `@#` make-comment inserted inside that
# run is spliced into the shell text and breaks its quoting
# ("/bin/sh: Syntax error: Unterminated quoted string"), which makes the recipe
# die BEFORE it boots QEMU while build/shell_serial.log keeps its previous
# contents — so the gate then greps a stale log and misreports. Keep commentary
# out of the continuation block.
smoke-shell: $(IMG) fat-image sfs-image
	@echo "[shell] booting PRISM; feeding commands once the prompt appears..."
	@# The FIFO must live on a real Linux fs — DrvFs (/mnt/c, where build/ is) does
	@# not support FIFOs. The serial log stays in build/.
	@SHIN=$$(mktemp -u /tmp/pradyos_prism.XXXXXX); rm -f build/shell_serial.log; mkfifo "$$SHIN"; \
	( exec > "$$SHIN"; \
	  for i in $$(seq 1 300); do grep -q PRISM_READY build/shell_serial.log 2>/dev/null && break; sleep 0.1; done; \
	  printf 'echo prism-echo-marker\n'; sleep 0.5; printf 'help\n'; sleep 0.5; printf 'ls /\n'; sleep 0.5; printf 'ps\n'; sleep 0.5; \
	  printf 'touch /PRISMNEW.TXT\n'; sleep 0.5; printf 'ls /\n'; sleep 0.5; printf 'rm /PRISMNEW.TXT\n'; sleep 0.5; \
	  printf 'uname\n'; sleep 0.5; printf 'date\n'; sleep 0.5; printf 'uptime\n'; sleep 0.5; printf 'dmesg\n'; sleep 0.5; printf 'free\n'; sleep 0.5; \
	  printf 'echo redir-ok-7q2 > /REDIR.TXT\n'; sleep 0.5; printf 'cat /REDIR.TXT\n'; sleep 0.5; printf 'ls /\n'; sleep 0.5; \
	  printf 'echo pipe-marker-4k8 | cat\n'; sleep 0.7; printf 'ls / | cat\n'; sleep 0.7; \
	  printf 'echo aaa-8w1 > /APP.TXT\n'; sleep 0.5; printf 'echo bbb-8w1 >> /APP.TXT\n'; sleep 0.5; printf 'cat /APP.TXT\n'; sleep 0.5; \
	  printf 'echo in-marker-8w1 > /IN.TXT\n'; sleep 0.5; printf 'cat < /IN.TXT\n'; sleep 0.5; \
	  printf 'echo longrec-9x3-aaaaaaaaaaaaaaaaaa-TAIL9x3 > /TR.TXT\n'; sleep 0.5; \
	  printf 'echo short-9x3 > /TR.TXT\n'; sleep 0.5; printf 'cat /TR.TXT\n'; sleep 0.5; \
	  printf 'echo st-ok=$$?\n'; sleep 0.6; \
	  printf 'run /NOPE789.ELF\n'; sleep 0.9; printf 'echo st-fail=$$?\n'; sleep 0.6; \
	  printf 'cat /BIG8K.TXT | cat\n'; sleep 3.5; \
	  printf 'echo pipe3-m7q | cat | cat\n'; sleep 0.9; \
	  printf 'echo echo scr-first-2h6 > /PRISMSCR.TXT\n'; sleep 0.5; \
	  printf 'echo echo scr-last-5t9 >> /PRISMSCR.TXT\n'; sleep 0.5; \
	  printf 'source /PRISMSCR.TXT\n'; sleep 0.9; \
	  printf 'source /NOSUCHSCR.TXT\n'; sleep 0.6; \
	  printf 'cat /NOPE9k2.TXT > /OUT9k2.TXT 2> /ERR9k2.TXT\n'; sleep 0.7; \
	  printf 'cat /ERR9k2.TXT\n'; sleep 0.5; \
	  printf 'cat /NOPE55a.TXT 2>> /EAP55a.TXT\n'; sleep 0.7; \
	  printf 'cat /NOPE55b.TXT 2>> /EAP55a.TXT\n'; sleep 0.7; \
	  printf 'cat /EAP55a.TXT\n'; sleep 0.6; \
	  printf 'cat /NOPE66c.TXT > /BOTH66c.TXT 2>&1\n'; sleep 0.7; \
	  printf 'echo MARKER66c\n'; sleep 0.5; \
	  printf 'cat /BOTH66c.TXT\n'; sleep 0.6; \
	  printf 'agent list\n'; sleep 0.6; \
	  printf 'agent spawn /NOPE.ELF probe\n'; sleep 0.6; \
	  printf 'action submit 4 hello\n'; sleep 0.6; \
	  printf 'action approve 1\n'; sleep 0.6; \
	  printf 'run /EXECTEST.ELF &\n'; sleep 1.2; \
	  printf 'run /EXECTEST.ELF &\n'; sleep 1.2; \
	  printf 'run /ARGTEST.ELF alpha beta\n'; sleep 1.5; \
	  printf 'jobs\n'; sleep 0.6; \
	  printf 'fg %%1\n'; sleep 1.5; \
	  printf 'jobs\n'; sleep 1.2; \
	  printf 'kill %%99\n'; sleep 0.6; \
	  printf 'echo erasX\177e-ok-3m7\n'; sleep 0.6; \
	  printf 'run /ARGTEST.ELF "gamma delta"\n'; sleep 1.5; \
	  printf 'echo "q  9k2"\n'; sleep 0.6; \
	  printf 'echo unterminated"\n'; sleep 0.6; \
	  printf 'run /SLOWTEST.ELF &\n'; sleep 0.6; \
	  printf 'wait\n'; sleep 1; \
	  printf 'echo WAITMARK-7q4\n'; sleep 6; \
	  printf 'audit 1 130\n'; sleep 2.5; \
	  printf 'audit\n'; sleep 1.2; \
	  printf 'exit\n'; sleep 0.5 ) & \
	timeout 120 qemu-system-x86_64 -M q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=disk0 -device virtio-blk-pci,drive=disk0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=disk1 -device virtio-blk-pci,drive=disk1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=disk2 -device virtio-blk-pci,drive=disk2 \
	    -netdev user,id=net0 -device virtio-net-pci,netdev=net0 \
	    -serial stdio -display none -monitor none < "$$SHIN" > build/shell_serial.log 2>/dev/null || true; \
	rm -f "$$SHIN"
	@# DDR-868 (item 33): `2>>` APPENDS. Two failing commands both redirect to
	@# one file; the second must not truncate the first. A `2>>` wired to
	@# O_TRUNC would leave exactly one line and still look like it worked.
	@# BOTH names must survive in the file. If `2>>` were wired to O_TRUNC the
	@# second command would overwrite the first, leaving only NOPE55b — which a
	@# mere "the file is non-empty" check would happily accept.
	@# DDR-1032b: the shell now hands `run` its arguments through to execve. This
	@# is the END-TO-END arm -- PRISM -> fork -> execve -> the kernel's marshaller
	@# -> a real program reading its own stack. smoke-execve-argv covers the kernel
	@# half with a purpose-built launcher; this covers the half a user actually
	@# types, which the launcher cannot: it calls execve directly.
	@grep -q 'PRADYOS_ARGV=alpha' build/shell_serial.log || { echo "[shell] FAIL: run did not pass its arguments through execve (DDR-1032b)"; grep -a 'PRADYOS_ARG' build/shell_serial.log || echo '(no PRADYOS_ARG lines at all)'; tail -40 build/shell_serial.log; exit 1; }
	@grep -q 'PRADYOS_ARGV=beta' build/shell_serial.log || { echo "[shell] FAIL: run truncated its argument vector (DDR-1032b)"; grep -a 'PRADYOS_ARG' build/shell_serial.log; exit 1; }
	@# DDR-1098: THE AUDIT CURSOR. `audit 1 130` asks for 130 records starting at
	@# the OLDEST sequence still retained. SYS_READ_AUDIT clamps at 64, so that is
	@# THREE syscalls, each resuming where the last ended -- which is the whole
	@# capability: before DDR-1098 ring 3 could address only the newest 64 of a
	@# 4096-entry ring, so SYS_VERIFY_AUDIT's "tampered at entry 1204" named a
	@# record no ring-3 program could go and read.
	@#
	@# NEITHER n= NOR calls= IS THE DISCRIMINATOR, and that was measured before
	@# these arms were written. A kernel that ignores the cursor still returns 64
	@# records per call and PRISM still counts 130 across 3 calls -- identical
	@# numbers. What only a real cursor can produce is:
	@#   pois=0 -- PRISM poisons cur.first with 0xA0D17C0 before EVERY call, so a
	@#             kernel that never writes it back leaves the poison for the gate
	@#             to find. This is the churn-proof arm: it holds regardless of how
	@#             many records the boot appends between calls.
	@#   dup=0  -- two consecutive windows must not START with the same record,
	@#             which is the signature of `newest n` served three times.
	@# first= and lost= are deliberately NOT asserted: they depend on how many
	@# audit records this boot happened to write before the prompt (measured at
	@# ~4369, with the ring ALREADY WRAPPED and 273 records evicted), and an arm
	@# pinned to a boot-timing quantity is an arm that reddens on a correct kernel.
	@grep -q 'PRADYOS_AUDIT first=.* n=130 calls=3 dup=0 pois=0 ' build/shell_serial.log || { echo "[shell] FAIL: audit cursor did not resume across calls (DDR-1098)"; grep -a 'PRADYOS_AUDIT' build/shell_serial.log || echo '(no PRADYOS_AUDIT line at all)'; tail -40 build/shell_serial.log; exit 1; }
	@# The from==0 form: the NEWEST window, one call, with the sequence reported.
	@# Without this arm a kernel could satisfy the drain above and still not report
	@# a sequence on the path every existing caller uses.
	@grep -q 'PRADYOS_AUDIT first=.* n=16 calls=1 dup=0 pois=0 lost=0' build/shell_serial.log || { echo "[shell] FAIL: audit newest-window did not report its sequence (DDR-1098)"; grep -a 'PRADYOS_AUDIT' build/shell_serial.log; exit 1; }
	@# DDR-1067: QUOTING. `run /ARGTEST.ELF "gamma delta"` must deliver TWO argv
	@# entries, the second containing a space -- a line no unquoted input can
	@# produce. PRADYOS_ARGC=2 appears nowhere else: the arm four lines above
	@# runs the same probe unquoted and prints ARGC=3, so the two counts cannot
	@# be confused in one log, and both directions are asserted per DDR-1039.
	@# The OBVIOUS arm here would be `echo "one two"` and it is VACUOUS: PRISM's
	@# echo joins argv with single spaces (prism.c:591), so quoted and unquoted
	@# print byte-identical output. Hence the ARGC arm, and hence the echo arm
	@# below uses TWO internal spaces -- the one thing the tokenizer destroys
	@# and echo's join cannot restore.
	@grep -q 'PRADYOS_ARGC=2' build/shell_serial.log || { echo "[shell] FAIL: quoting did not group the argument (DDR-1067) — expected PRADYOS_ARGC=2"; grep -a 'PRADYOS_ARG' build/shell_serial.log || echo '(no PRADYOS_ARG lines at all)'; tail -40 build/shell_serial.log; exit 1; }
	@grep -q 'PRADYOS_ARGV=gamma delta' build/shell_serial.log || { echo "[shell] FAIL: quoted argument did not survive as ONE entry (DDR-1067)"; grep -a 'PRADYOS_ARG' build/shell_serial.log; exit 1; }
	@grep -q 'q  9k2' build/shell_serial.log || { echo "[shell] FAIL: quoted run of spaces was collapsed (DDR-1067)"; grep -a '9k2' build/shell_serial.log || echo '(no 9k2 lines at all)'; tail -40 build/shell_serial.log; exit 1; }
	@grep -q 'prism: unterminated quote' build/shell_serial.log || { echo "[shell] FAIL: an unterminated quote was silently accepted (DDR-1067)"; tail -40 build/shell_serial.log; exit 1; }
	@# THE SLEEP AFTER `wait` IS 1 s, NOT 6, AND M1 IS WHY. With 6 s the injector's
	@# OWN SLEEP outlasted the 4 s probe, so the marker followed the job's line
	@# even with `wait` deleted — the ordering arm passed on the mutant and was
	@# VACUOUS. At 1 s the shell must do the blocking: `wait` holds the next line
	@# in the serial buffer past the probe's exit, and without it the marker wins.
	@# DDR-1068: `wait`. THE ORDERING IS THE ASSERTION, not the presence of a
	@# line. /SLOWTEST.ELF runs ~4 s while the injector's next line arrives in
	@# 0.6 s, so the job is STILL ALIVE when `wait` executes — which is the whole
	@# reason that probe exists. Without it both obvious arms are vacuous
	@# (DDR-1068 §3): an ordering arm on a fast child is one-sided, and a
	@# `reaped=` count reads 0 for a CORRECT wait because jobs_reap() runs at
	@# every prompt. With the job alive, reaped=1 is deterministic AND the
	@# marker after `wait` must follow the probe's own line.
	@grep -q 'PRADYOS_SLOW_DONE waited=' build/shell_serial.log || { echo "[shell] FAIL: the background job never ran (DDR-1068)"; tail -40 build/shell_serial.log; exit 1; }
	@grep -q 'PRADYOS_WAIT_OK reaped=1' build/shell_serial.log || { echo "[shell] FAIL: wait did not wait on the live background job (DDR-1068) — expected reaped=1"; grep -a 'PRADYOS_WAIT_OK\|PRADYOS_SLOW_DONE' build/shell_serial.log || echo '(neither line present)'; tail -40 build/shell_serial.log; exit 1; }
	@# DDR-1087: `source`. The script is written BY THE INJECTOR through PRISM's
	@# own shipped redirection, so this needs no kernel change and no planted
	@# file — and the bytes it executes provably travelled through `>` and `>>`.
	@# TWO markers, and the second is the point: a `source` that read only the
	@# FIRST line of the file would pass a one-marker arm (mutant M2 does exactly
	@# that). The first marker alone is live but weak; the last one carries the
	@# claim that the file was consumed to the end, in order.
	@grep -q 'scr-first-2h6' build/shell_serial.log || { echo "[shell] FAIL: source did not run the script's first line (DDR-1087)"; grep -a 'scr-\|source' build/shell_serial.log || echo '(no scr- or source lines at all)'; tail -40 build/shell_serial.log; exit 1; }
	@grep -q 'scr-last-5t9' build/shell_serial.log || { echo "[shell] FAIL: source stopped before the script's LAST line (DDR-1087) — a one-line reader, mutant M2's shape"; grep -a 'scr-' build/shell_serial.log; tail -40 build/shell_serial.log; exit 1; }
	@grep -q 'prism: source: cannot open /NOSUCHSCR.TXT' build/shell_serial.log || { echo "[shell] FAIL: source of a missing file was not reported (DDR-1087)"; tail -40 build/shell_serial.log; exit 1; }
	@sd=$$(grep -an 'PRADYOS_SLOW_DONE' build/shell_serial.log | head -1 | cut -d: -f1); 	 wm=$$(grep -an 'WAITMARK-7q4' build/shell_serial.log | grep -v 'prism> echo' | head -1 | cut -d: -f1); 	 test -n "$$sd" -a -n "$$wm" -a "$$sd" -lt "$$wm" || { echo "[shell] FAIL: `wait` did not block — the post-wait marker (line $$wm) did not follow the job's own line (line $$sd) (DDR-1068)"; grep -an 'PRADYOS_SLOW_DONE\|WAITMARK-7q4' build/shell_serial.log; exit 1; }
	@grep -q 'cat: cannot open /NOPE55a.TXT' build/shell_serial.log || { echo "[shell] FAIL: 2>> truncated the earlier entry (DDR-868)"; tail -40 build/shell_serial.log; exit 1; }
	@grep -q 'cat: cannot open /NOPE55b.TXT' build/shell_serial.log || { echo "[shell] FAIL: 2>> lost the later entry (DDR-868)"; tail -40 build/shell_serial.log; exit 1; }
	@# DDR-888 (item 36): the agent DSL. PRISM holds neither CAP_AGENT nor
	@# CAP_SOVEREIGN, so the privileged verbs MUST be refused — the refusal
	@# printing IS the assertion. A shell that offered `agent spawn` and did
	@# nothing would look like a missing feature; one that appeared to succeed
	@# would be a capability hole.
	@grep -q 'AGENT ROSTER slots=' build/shell_serial.log || { echo "[shell] FAIL: agent list did not read the roster (DDR-888)"; tail -40 build/shell_serial.log; exit 1; }
	@grep -q 'AGENT SPAWN DENIED' build/shell_serial.log || { echo "[shell] FAIL: agent spawn NOT denied without CAP_AGENT (DDR-888)"; tail -40 build/shell_serial.log; exit 1; }
	@grep -q 'ACTION SUBMIT DENIED' build/shell_serial.log || { echo "[shell] FAIL: action submit NOT denied for a non-agent (DDR-888)"; tail -40 build/shell_serial.log; exit 1; }
	@grep -q 'ACTION APPROVE DENIED' build/shell_serial.log || { echo "[shell] FAIL: action approve NOT denied without CAP_SOVEREIGN (DDR-888)"; tail -40 build/shell_serial.log; exit 1; }
	@# DDR-881 (item 34): job control. Three DETERMINISTIC facts only —
	@# `jobs` and `fg` output races the child's exit (HELLO.ELF finishes in
	@# milliseconds), so asserting on them would be a flaky gate dressed up as
	@# a feature test.
	@# 1. '[1] <pid>' proves `&` was parsed and the shell forked WITHOUT waiting.
	@grep -qE '\[1\] [0-9]+' build/shell_serial.log || { echo "[shell] FAIL: '&' did not background (DDR-881)"; tail -40 build/shell_serial.log; exit 1; }
	@# 2. 'Done' proves the non-blocking reap ran and reported. Without it the
	@#    child stays a zombie holding its TCB and nothing ever collects it.
	@grep -q 'Done(0)   /EXECTEST.ELF' build/shell_serial.log || { echo "[shell] FAIL: background job never reaped (DDR-881)"; tail -40 build/shell_serial.log; exit 1; }
	@# 3. `kill %99` must REFUSE. A missing job left pid at 0, and kill(0,sig) is
	@#    a process-group broadcast, not a no-op — so falling through here would
	@#    signal everything rather than doing nothing.
	@grep -q 'kill: no such job %99' build/shell_serial.log || { echo "[shell] FAIL: kill %n did not reject an unknown job (DDR-881)"; tail -40 build/shell_serial.log; exit 1; }
	@# The message above prints BEFORE the guard is consulted, so it passes even
	@# if the code then falls through with pid 0 — mutation testing caught that.
	@# This second check tests the BEHAVIOUR: no kill(2) call must be attempted
	@# at all. A fall-through calls kill(0,...) and prints 'kill: pid 0 not
	@# found'; the correct path prints nothing further.
	@#
	@# NOTE, so the guard is not oversold: kill(0) is NOT a process-group
	@# broadcast here — PRADYOS has no process groups, so the kernel simply finds
	@# no pid 0 and returns an error. The guard is defence in depth against the
	@# day pid semantics grow, not a fix for a live escalation.
	@! grep -q 'kill: pid 0 not found' build/shell_serial.log || { echo "[shell] FAIL: kill %n fell through to pid 0 (DDR-881)"; tail -40 build/shell_serial.log; exit 1; }
	@# DDR-868: `2>&1` AFTER `>` sends stderr to the SAME file as stdout. If it
	@# were applied before the stdout swap it would capture the console instead,
	@# the error would print to the terminal, and /BOTH66c.TXT would be empty —
	@# which is the bug this syntax exists to prevent.
	@# POSITION is the discriminator, not presence. Grepping the whole log for
	@# the error matches whether it landed in the FILE or on the CONSOLE, so it
	@# cannot tell a working 2>&1 from one applied before the stdout swap — a
	@# mutation proved exactly that assertion useless. The marker is printed
	@# AFTER the redirect and BEFORE the cat, so the error text may only appear
	@# in the lines that FOLLOW it.
	@sed -n '/MARKER66c/,$$p' build/shell_serial.log | grep -q 'cat: cannot open /NOPE66c.TXT' || { echo "[shell] FAIL: 2>&1 did not send stderr to the stdout file (DDR-868)"; tail -40 build/shell_serial.log; exit 1; }
	@# ...and it must NOT have reached the console before the marker.
	@sed -n '1,/MARKER66c/p' build/shell_serial.log | grep -q 'cat: cannot open /NOPE66c.TXT' && { echo "[shell] FAIL: 2>&1 leaked stderr to the console (DDR-868)"; tail -40 build/shell_serial.log; exit 1; } || true
	@grep -q "PRISM_READY"            build/shell_serial.log || { echo "[shell] FAIL: no PRISM_READY";  tail -30 build/shell_serial.log; exit 1; }
	@grep -q "prism> "               build/shell_serial.log || { echo "[shell] FAIL: no prism> prompt"; exit 1; }
	@grep -q "prism-echo-marker"     build/shell_serial.log || { echo "[shell] FAIL: echo builtin";     exit 1; }
	@grep -q "builtins: help echo"   build/shell_serial.log || { echo "[shell] FAIL: help builtin";     exit 1; }
	@# DDR-742: PRISM's `ls /` prints bare names, distinct from the kernel's boot
	@# fs_list ("    HELLO.TXT  25 bytes") and "[fs] /HELLO.TXT:". The prompt
	@# "prism> " may share the first output line (flush/read timing — flaky if
	@# anchored to BOL, DDR-743), so accept BOL *or* a "prism> " prefix while the
	@# trailing "$$" still excludes the kernel's " 25 bytes"/":" suffixed lines.
	@grep -qE "(^|prism> )HELLO\.TXT$$" build/shell_serial.log || { echo "[shell] FAIL: ls builtin (DDR-742)"; tail -30 build/shell_serial.log; exit 1; }
	@# DDR-743: PRISM's `ps` prints a "  PID  PPID S U NAME" header (emitted by no
	@# other path) followed by the ring listing — proves SYS_GETPROCS end-to-end.
	@# (the prompt "prism> " may share the header's line, so don't anchor to BOL)
	@# DDR-754: header now carries the CPUms + DISP accounting columns.
	@grep -qE "PID +PPID S U +CPUms +DISP NAME$$" build/shell_serial.log || { echo "[shell] FAIL: ps builtin (DDR-743/754)"; tail -30 build/shell_serial.log; exit 1; }
	@# DDR-745: `touch /PRISMNEW.TXT` then `ls /` must list the created file (proves
	@# O_CREAT through the shell on the real FAT root), and `rm` must confirm removal.
	@grep -qE "(^|prism> )PRISMNEW\.TXT$$" build/shell_serial.log || { echo "[shell] FAIL: touch builtin (DDR-745)"; tail -30 build/shell_serial.log; exit 1; }
	@grep -qF "rm: removed /PRISMNEW.TXT" build/shell_serial.log || { echo "[shell] FAIL: rm builtin (DDR-745)"; tail -30 build/shell_serial.log; exit 1; }
	@# DDR-751: system-introspection builtins. Values vary but the shapes are fixed.
	@grep -qE "uname: .*cpus="        build/shell_serial.log || { echo "[shell] FAIL: uname builtin (DDR-751)";  tail -30 build/shell_serial.log; exit 1; }
	@grep -qE "date: 20[0-9][0-9]-"   build/shell_serial.log || { echo "[shell] FAIL: date builtin (DDR-751)";   tail -30 build/shell_serial.log; exit 1; }
	@grep -qE "uptime: [0-9]+s"       build/shell_serial.log || { echo "[shell] FAIL: uptime builtin (DDR-751)"; tail -30 build/shell_serial.log; exit 1; }
	@grep -qE "dmesg: [1-9][0-9]* bytes" build/shell_serial.log || { echo "[shell] FAIL: dmesg builtin (DDR-751)"; tail -30 build/shell_serial.log; exit 1; }
	@# DDR-752: `free` prints total/free/used physical memory (KiB). Shape is fixed.
	@grep -qE "mem: total=[0-9]+K free=[0-9]+K used=[0-9]+K" build/shell_serial.log || { echo "[shell] FAIL: free builtin (DDR-752)"; tail -30 build/shell_serial.log; exit 1; }
	@# DDR-778: output redirection. BOTH assertions are required and neither alone
	@# is sufficient: the marker on its own would still appear if redirection did
	@# nothing (a plain `echo` prints it to the console), so the file must ALSO show
	@# up in `ls /` to prove it was actually created and written.
	@grep -qE "(^|prism> )REDIR\.TXT$$" build/shell_serial.log || { echo "[shell] FAIL: redirect did not create the file (DDR-778)"; tail -30 build/shell_serial.log; exit 1; }
	@grep -qF "redir-ok-7q2" build/shell_serial.log || { echo "[shell] FAIL: redirect content not read back (DDR-778)"; tail -30 build/shell_serial.log; exit 1; }
	@# DDR-780: pipes. The marker must arrive THROUGH the pipe (echo -> cat's fd 0).
	@# Discriminating: if `|` were ignored, tokenize would hand echo the literal
	@# tokens and it would print "pipe-marker-4k8 | cat". So the marker must be
	@# present AND must never appear with the trailing pipe tokens. (Asserting
	@# HELLO.TXT from `ls / | cat` would NOT discriminate — the plain `ls /` earlier
	@# in this same session already prints it.)
	@grep -qF "pipe-marker-4k8" build/shell_serial.log || { echo "[shell] FAIL: pipe delivered no output (DDR-780)"; tail -30 build/shell_serial.log; exit 1; }
	@if grep -qF "pipe-marker-4k8 | cat" build/shell_serial.log; then echo "[shell] FAIL: '|' not honoured — echo printed the pipe tokens (DDR-780)"; tail -30 build/shell_serial.log; exit 1; fi
	@# DDR-781/782: append `>>` must PRESERVE the earlier record. Discriminating: if
	@# `>>` silently behaved like `>`, the second write would replace the file (since
	@# DDR-782, `>` truncates) and aaa-8w1 would be gone. Requiring BOTH records is
	@# what proves O_APPEND positions at end-of-file.
	@grep -qF "aaa-8w1" build/shell_serial.log || { echo "[shell] FAIL: '>>' overwrote instead of appending (DDR-781)"; tail -30 build/shell_serial.log; exit 1; }
	@grep -qF "bbb-8w1" build/shell_serial.log || { echo "[shell] FAIL: '>>' second record missing (DDR-781)"; tail -30 build/shell_serial.log; exit 1; }
	@# DDR-781: input redirection. If `<` were ignored, cat would take "<" as its
	@# path and print exactly "cat: cannot open <" — so forbid that AND require the
	@# marker that can only arrive through fd 0.
	@grep -qF "in-marker-8w1" build/shell_serial.log || { echo "[shell] FAIL: '<' delivered no stdin (DDR-781)"; tail -30 build/shell_serial.log; exit 1; }
	@if grep -qF "cat: cannot open <" build/shell_serial.log; then echo "[shell] FAIL: '<' not honoured — cat got '<' as a path (DDR-781)"; tail -30 build/shell_serial.log; exit 1; fi
	@# DDR-782: `>` must TRUNCATE. /TR.TXT is written long, then short; `cat` must
	@# show the short record and NOT the long record's tail. Discriminating by
	@# construction: without kernel O_TRUNC the short write lands at offset 0 and
	@# leaves "...-TAIL9x3" behind, which is exactly the pre-DDR-782 behaviour, so
	@# this assertion FAILS before the fix and passes after. TAIL9x3 reaches the log
	@# only via `cat` — the long line went to the file, never to the console.
	@grep -qF "short-9x3" build/shell_serial.log || { echo "[shell] FAIL: truncating write not read back (DDR-782)"; tail -30 build/shell_serial.log; exit 1; }
	@if grep -qF "TAIL9x3" build/shell_serial.log; then echo "[shell] FAIL: '>' did not truncate — stale tail survived (DDR-782)"; tail -30 build/shell_serial.log; exit 1; fi
	@# DDR-789: `$$?` expands to the last exit status. Discriminating by
	@# construction: before this slice the tokenizer passed `$$?` through untouched
	@# and echo printed it LITERALLY, so forbidding "st-ok=$$?" fails deterministically
	@# on the old behaviour. 127 is what do_run's child exits when execve fails, so
	@# the failure value is asserted too, not just that expansion happened.
	@grep -qaF "st-ok=0" build/shell_serial.log || { echo "[shell] FAIL: \$$? did not expand to 0 after a successful command (DDR-789)"; tail -30 build/shell_serial.log; exit 1; }
	@grep -qaF "st-fail=127" build/shell_serial.log || { echo "[shell] FAIL: \$$? did not report 127 after a failed run (DDR-789)"; tail -30 build/shell_serial.log; exit 1; }
	@if grep -qaF 'st-ok=$$?' build/shell_serial.log; then echo "[shell] FAIL: '\$$?' printed literally — no expansion (DDR-789)"; tail -30 build/shell_serial.log; exit 1; fi
	@# DDR-787: >4 KiB must survive a pipe. /BIG8K.TXT is ~7.8 KiB (200 payload
	@# lines); PIPE_SIZE is 4096, so the pre-DDR-787 non-blocking write truncated at
	@# ~107 lines and silently dropped the rest. Requiring >=180 is far above that
	@# ceiling, so it fails before the fix and passes after.
	@# Counted rather than matched exactly, deliberately: concurrent kernel prints
	@# interleave on the same COM1 and can split an individual line mid-string (a
	@# measured artefact — `pipe p[sfs] journal ... OK` then `ayload line 099`), so
	@# an exact 200/200 assertion would flake on console interleaving, not on pipe
	@# behaviour. The threshold keeps a wide margin on both sides.
	@n=$$(grep -ac "pipe payload line" build/shell_serial.log); \
	  if [ "$$n" -lt 180 ]; then echo "[shell] FAIL: only $$n/200 payload lines survived the pipe — truncated at PIPE_SIZE? (DDR-787)"; tail -30 build/shell_serial.log; exit 1; fi
	@grep -qaF "BIGHEAD-e5v" build/shell_serial.log || { echo "[shell] FAIL: big-pipe transfer never started (DDR-787)"; tail -30 build/shell_serial.log; exit 1; }
	@# DDR-786: multi-stage pipelines. The marker must traverse TWO pipes, and the
	@# second `|` must never reach a builtin as an argument. Discriminating: before
	@# DDR-786 only the FIRST `|` was honoured, so `cat` received "| cat" and printed
	@# exactly "cat: cannot open |" — forbidding that string fails deterministically
	@# on the old behaviour. The marker alone would NOT discriminate, since a single
	@# working pipe already prints it.
	@grep -qF "pipe3-m7q" build/shell_serial.log || { echo "[shell] FAIL: 3-stage pipeline delivered no output (DDR-786)"; tail -30 build/shell_serial.log; exit 1; }
	@if grep -qF "cat: cannot open |" build/shell_serial.log; then echo "[shell] FAIL: second '|' reached the builtin as an argument (DDR-786)"; tail -30 build/shell_serial.log; exit 1; fi
	@# DDR-784: stderr + `2>`. The command redirects stdout and stderr to DIFFERENT
	@# files, which is what makes this discriminate. If `2>` works, cat's error goes
	@# to /ERR9k2.TXT and only reaches the console when we cat that file. If it does
	@# NOT work, the error goes to fd 1 -> /OUT9k2.TXT, never reaches the console,
	@# and /ERR9k2.TXT is empty — so the marker is ABSENT. Asserting presence after
	@# `cat /ERR9k2.TXT` therefore fails before this change and passes after, and
	@# proves the message travelled on fd 2 (fd 1 pointed elsewhere in that command).
	@grep -qF "cat: cannot open /NOPE9k2.TXT" build/shell_serial.log || { echo "[shell] FAIL: stderr not redirected to the 2> file (DDR-784)"; tail -30 build/shell_serial.log; exit 1; }
	@# DDR-1039: ERASE. readline() used to append EVERY non-newline byte, so a
	@# backspace landed IN the command buffer. The fed line is
	@# `echo erasX<0x7F>e-ok-3m7`: honoured, the DEL removes the X and the shell
	@# runs `echo erase-ok-3m7`; ignored, echo prints the literal
	@# `erasX<0x7F>e-ok-3m7`, which does NOT contain the marker.
	@#
	@# Both directions are asserted because neither alone is sufficient in the
	@# general case: presence of the marker could in principle be produced by a
	@# shell that stripped the byte without decrementing (it would print
	@# `erasXe-ok-3m7`, no marker — but a strip-and-decrement-twice bug would
	@# print `eraXe-...`), and absence of `erasX` could be produced by a shell
	@# that dropped the whole line. Requiring both pins the position exactly.
	@#
	@# A `help`-based arm would have been VACUOUS: `help` is already fed at the
	@# top of this same session, so its output is in the log either way. The
	@# marker exists only in the ERASED form.
	@grep -qaF "erase-ok-3m7" build/shell_serial.log || { echo "[shell] FAIL: backspace not honoured — erased form never ran (DDR-1039)"; tail -30 build/shell_serial.log; exit 1; }
	@if grep -qaF "erasX" build/shell_serial.log; then echo "[shell] FAIL: the erase byte was stored in the command buffer (DDR-1039)"; tail -30 build/shell_serial.log; exit 1; fi
	@if grep -qiE "\[panic\]|KERNEL PANIC" build/shell_serial.log; then echo "[shell] FAIL: kernel panic"; tail -30 build/shell_serial.log; exit 1; fi
	@bash tools/qemu_runner/scan_forbidden.sh build/shell_serial.log shell
	@echo "[shell] PASS — PRISM_READY + prompt + echo + help + ls + ps + touch/rm + uname/date/uptime/dmesg/free + redirect(> >> < 2>) + truncate/append + stderr + pipes(N-stage, >4KiB) + erase(DDR-1039) + quoting(DDR-1067) + wait(DDR-1068) + source(DDR-1087) + audit(DDR-1098), clean, no panic."

# Phase 5b slice 2 user-access gate: the in-kernel uaccess self-test (main.c)
# drives copyin/copyout/copyinstr against a throwaway user AS — a good page, a
# wild pointer (-> EFAULT), a read-only page write (-> EFAULT, W^X), and a valid
# string. All four lines must appear AND the kernel must survive the two faults.
# DDR-1040 SMEP gate. THIS GATE PINS ITS OWN CPU MODEL AND THAT IS THE WHOLE
# POINT: the TCG default (qemu64) reports smep=false -- measured through QMP
# query-cpu-model-expansion before a line of the feature was written, DDR-1040
# §2 -- so on the model every other gate runs, the CPUID guard correctly takes
# the no-op path and the feature never executes. A "SMEP enabled" assertion on
# the default model would have been unreachable-passing forever.
#
# Four arms, and arm C is the one this design would be wrong without.
smoke-smep: $(IMG) fat-image sfs-image
	@echo "[smep] booting with -cpu qemu64,+smep (the default model has no SMEP -- DDR-1040 §2)..."
	@rm -f build/smep_serial.log
	@KEEP_SERIAL=1 SERIAL_LOG=build/smep_serial.log QEMU_CPU="qemu64,+smep" TIMEOUT_S=120 \
	    EXTRA_SENTINEL="PRADYOS_SMEP_ALIVE" bash tools/qemu_runner/boot_test.sh $(IMG)
	@# A: the feature was DETECTED and the bit is actually SET. cr4= is read back
	@#    from CR4 after the write, not inferred from having written it.
	@grep -aq '^PRADYOS_SMEP cpuid=1 cr4=1' build/smep_serial.log || { echo "[smep] FAIL: SMEP not detected/enabled on a +smep CPU (DDR-1040 arm A)"; grep -a 'PRADYOS_SMEP' build/smep_serial.log || echo '(no PRADYOS_SMEP lines at all)'; exit 1; }
	@# B: the CPU actually REFUSED the fetch, with the SMEP error code --
	@#    bit 0 P=1 (the page IS present; a plain unmapped page would read 0x10)
	@#    and bit 4 I/D=1 (instruction fetch), U/S=0 (supervisor access).
	@#    The code is asserted, not just the presence of a fault: "something
	@#    faulted" and "SMEP faulted" are different claims.
	@#    [[:space:]]*$$ not $$: the kernel prints CRLF, so a bare end-anchor
	@#    never matches — measured, this arm failed on a line that was correct.
	@grep -aqE '^PRADYOS_SMEP_ENFORCED vec=14 err=0x0*11[[:space:]]*$$' build/smep_serial.log || { echo "[smep] FAIL: ring-0 fetch from a user page was NOT refused (DDR-1040 arm B)"; grep -aE 'PRADYOS_SMEP_(ENFORCED|EXECUTED|SKIP)' build/smep_serial.log || echo '(no outcome line at all)'; exit 1; }
	@# C: the latch RESUMED. "Enforced" and "died at exactly that instruction"
	@#    produce identical A and B lines; only a witness printed AFTERWARDS
	@#    separates them, so position is the discriminator, not presence.
	@sed -n '/^PRADYOS_SMEP_ENFORCED/,$$p' build/smep_serial.log | grep -aq '^PRADYOS_SMEP_ALIVE' || { echo "[smep] FAIL: no liveness witness AFTER the fault — the kernel may have died at it (DDR-1040 arm C)"; tail -30 build/smep_serial.log; exit 1; }
	@# D: no collateral. If anything else in the boot executed a user page, SMEP
	@#    would now fault on it for real, and these would catch it.
	@bash tools/qemu_runner/scan_forbidden.sh build/smep_serial.log smep
	@if grep -aq 'fexpect. refused' build/smep_serial.log; then echo "[smep] FAIL: the latch refused to arm — its precondition was violated (DDR-1040 §4)"; grep -a 'fexpect' build/smep_serial.log; exit 1; fi
	@# E: THE NO-OP PATH, on the DEFAULT model, asserted rather than assumed. A
	@#    build that set CR4.SMEP unconditionally would #GP on a CPU without the
	@#    feature, or report cr4=1 beside cpuid=0; both are caught here. This is
	@#    also the arm that keeps §2's measurement honest -- it states, in a
	@#    gate, that the other 170 gates run on a CPU where SMEP does not exist.
	@#    Sequential, never concurrent (§NON-NEGOTIABLE 12).
	@echo "[smep] arm E: re-booting on the DEFAULT model (no SMEP) to assert the no-op path..."
	@rm -f build/smep_default.log
	@KEEP_SERIAL=1 SERIAL_LOG=build/smep_default.log TIMEOUT_S=120 \
	    EXTRA_SENTINEL="PRADYOS_SMEP_ALIVE" bash tools/qemu_runner/boot_test.sh $(IMG)
	@grep -aq '^PRADYOS_SMEP cpuid=0 cr4=0' build/smep_default.log || { echo "[smep] FAIL: the default CPU model did not take the no-op path (DDR-1040 arm E)"; grep -a 'PRADYOS_SMEP' build/smep_default.log || echo '(no PRADYOS_SMEP lines at all)'; exit 1; }
	@grep -aq '^PRADYOS_SMEP_EXECUTED' build/smep_default.log || { echo "[smep] FAIL: without SMEP the user page should have EXECUTED (DDR-1040 arm E)"; grep -aE 'PRADYOS_SMEP_(ENFORCED|EXECUTED|SKIP)' build/smep_default.log || echo '(no outcome line)'; exit 1; }
	@echo "[smep] PASS — +smep: CPUID+CR4 set, ring-0 fetch of a user page refused (#PF err=0x11), latch resumed; default model: no-op path, page executed. Boot clean on both."

# DDR-1041 SMAP gate. Same CPU-model pinning as smoke-smep and for the same
# measured reason (DDR-1040 §2): the TCG default reports smap=false, so on the
# model every other gate runs the feature is a no-op and an "enabled" assertion
# would be unreachable-passing.
#
# What makes this gate worth having rather than a duplicate of smoke-smep: SMAP
# is the mechanism that turns uaccess.h's HEADER COMMENT -- "the kernel NEVER
# dereferences a raw user pointer anywhere else" -- from a documented contract
# into one the hardware checks. Arm B proves the hardware refuses; arm C proves
# the shield the real copy path uses actually works. Neither implies the other.
# DDR-1044 machine-check gate. THE ONE GATE WHOSE PASS CONDITION IS A PANIC.
#
# Measured before a line was written: with CR4.MCE clear, an injected machine
# check does NOT raise #MC. QEMU says so in as many words -- "CPU 0: MCE
# capability is not enabled, raising triple fault" -- and the serial log stops
# mid-boot with no banner, no registers, nothing. So this gate is not testing a
# print; it is testing that the exception is DELIVERED at all.
#
# It runs QEMU directly rather than through boot_test.sh, because the expected
# outcome is a `*** NEXUS KERNEL PANIC ***` and that string is in
# GLOBAL_FORBIDDEN (DDR-1009). Coverage is NOT dropped: arm E asserts there is
# exactly ONE banner, and arm F runs the full global scan over a copy with that
# single expected line removed -- so every other sentinel still applies, which
# is the gap DDR-1010 closed for smoke-shell and must not be reopened here.
smoke-mce: $(IMG) fat-image sfs-image
	@echo "[mce] machine-check gate: boot, inject a bank-0 MCE through QMP, expect #MC..."
	@rm -f build/mce.log build/mce.inject.log /tmp/prmce.sock
	@( python3 tools/qemu_runner/mce_inject.py /tmp/prmce.sock build/mce.log 90 \
	     2>&1 | tee build/mce.inject.log ) &
	@# EARLY KILL. After the panic the kernel halts, so QEMU never exits on its
	@# own and the run would burn the whole window -- measured at 131 s, against
	@# shard totals of ~1400 s. Poll for the last line the gate needs and stop
	@# there. `timeout` remains the hard ceiling; this loop only ever stops
	@# things earlier, which is DDR-785's argument for the same shape.
	@timeout 120 qemu-system-x86_64 -M q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -qmp unix:/tmp/prmce.sock,server,nowait \
	    -serial file:build/mce.log -display none -no-reboot & \
	  qpid=$$!; \
	  for i in $$(seq 1 480); do \
	    kill -0 $$qpid 2>/dev/null || break; \
	    grep -aq '^MCE: bank=0 ' build/mce.log 2>/dev/null && { sleep 1; kill $$qpid 2>/dev/null; break; }; \
	    sleep 0.25; \
	  done; \
	  wait $$qpid 2>/dev/null || true
	@# A: CPUID says the CPU has MCE, CR4.MCE READS BACK set, and the MCA banks
	@#    were found. banks=0 would mean the decode in arm D has nothing to walk,
	@#    so it is asserted here rather than being discovered as a silent skip.
	@grep -aqE '^PRADYOS_MCE cpuid=1 cr4=1 banks=[1-9]' build/mce.log || { echo "[mce] FAIL: CR4.MCE not enabled, or no MCA banks (DDR-1044 arm A)"; grep -a 'PRADYOS_MCE' build/mce.log || echo '(no PRADYOS_MCE line at all)'; exit 1; }
	@# B: the exception was DELIVERED as #MC. Without CR4.MCE this line cannot
	@#    exist -- the guest triple-faults and the log simply ends.
	@grep -aq 'exception: #MC machine check  vector=0x0000000000000012' build/mce.log || { echo "[mce] FAIL: the injected machine check did not arrive as #MC (DDR-1044 arm B)"; echo '--- injector ---'; cat build/mce.inject.log 2>/dev/null; echo '--- log tail ---'; tail -20 build/mce.log; exit 1; }
	@# C: MCG_STATUS was read and decoded. mcip=1 says a machine check was in
	@#    progress, which is what separates "we printed a template" from "we read
	@#    the hardware".
	@grep -aqE '^MCE: mcg_status=0x[0-9A-F]+ ripv=1 eipv=0 mcip=1' build/mce.log || { echo "[mce] FAIL: MCG_STATUS not decoded, or does not match the injected 0x5 (DDR-1044 arm C)"; grep -a '^MCE:' build/mce.log || echo '(no MCE: lines)'; exit 1; }
	@# D: THE BANK ROUND-TRIP, and this is the arm that makes the decode a
	@#    measurement. The injected status/addr/misc are fixed and known, so the
	@#    gate asserts the EXACT values back out. A decode that printed plausible
	@#    numbers from the wrong MSR offsets would pass a shape check and fails
	@#    this one.
	@grep -aq 'MCE: bank=0 status=0xBD80000000000000 addr=0x0000000000001234 misc=0x000000000000008C' build/mce.log || { echo "[mce] FAIL: bank 0 did not decode back the injected record (DDR-1044 arm D)"; grep -a '^MCE:' build/mce.log || echo '(no MCE: lines)'; exit 1; }
	@# E: exactly ONE panic. More than one means something else also died and
	@#    arm F's filter would hide it.
	@n=$$(grep -ac 'NEXUS KERNEL PANIC' build/mce.log); \
	  if [ "$$n" != "1" ]; then echo "[mce] FAIL: expected exactly 1 panic banner, saw $$n (DDR-1044 arm E)"; exit 1; fi
	@# F: every OTHER global sentinel still applies. Only the single expected
	@#    banner is filtered -- not the whole scan.
	@grep -av 'NEXUS KERNEL PANIC' build/mce.log > build/mce.filtered.log
	@bash tools/qemu_runner/scan_forbidden.sh build/mce.filtered.log mce
	@# G (DDR-1079): THE PANIC BACKTRACE WALKER, ASSERTED FOR THE FIRST TIME.
	@#    Nothing has ever checked it, and CI 34051826587 shard 4 caught it
	@#    dereferencing a garbage frame pointer: #GP (vector 13 — non-canonical,
	@#    since a bad-but-canonical address would be #PF) at isr_dispatch+0xE86,
	@#    the `kputhex(bp[1])` load. A fault there re-enters the panic path, loses
	@#    the CAS to this CPU's own earlier claim, and halts forever — the CPU
	@#    diagnosing the machine becomes a frozen CPU.
	@#    TWO halves, and the second is the one tied to the defect: at least one
	@#    frame must print (the walk produced something), AND `halting.` must
	@#    follow it (the winner REACHED THE END of its own dump). A walker that
	@#    faults mid-walk never prints `halting.` — it halts as a panic loser,
	@#    silently, exactly as the CI capture did.
	@n=$$(awk '/^backtrace:/{f=1;next} f&&/^  0x/{c++} f&&!/^  /{exit} END{print c+0}' build/mce.log); \
	  if [ "$${n:-0}" -lt 1 ]; then echo "[mce] FAIL: panic backtrace printed no frames (DDR-1079 arm G)"; sed -n '/^backtrace:/,+10p' build/mce.log; exit 1; fi; \
	  echo "[mce] arm G: backtrace frames=$$n"
	@grep -aq '^halting\.' build/mce.log || { echo "[mce] FAIL: the panic dump never reached 'halting.' — the walker did not survive its own backtrace (DDR-1079 arm G)"; sed -n '/^backtrace:/,+12p' build/mce.log; exit 1; }
	@echo "[mce] PASS — CR4.MCE + MCA banks enabled, injected machine check delivered as #MC (vector 0x12), bank 0 decoded back byte-exact, one panic only, backtrace walked and the dump completed, rest of the boot clean."

smoke-smap: $(IMG) fat-image sfs-image
	@echo "[smap] booting with -cpu qemu64,+smep,+smap (the default model has neither -- DDR-1040 §2)..."
	@rm -f build/smap_serial.log
	@KEEP_SERIAL=1 SERIAL_LOG=build/smap_serial.log QEMU_CPU="qemu64,+smep,+smap" TIMEOUT_S=120 \
	    EXTRA_SENTINEL="PRADYOS_SMAP_ALIVE" bash tools/qemu_runner/boot_test.sh $(IMG)
	@# A: detected and set, read back from CR4 rather than inferred.
	@grep -aq '^PRADYOS_SMAP cpuid=1 cr4=1' build/smap_serial.log || { echo "[smap] FAIL: SMAP not detected/enabled on a +smap CPU (DDR-1041 arm A)"; grep -a 'PRADYOS_SMAP' build/smap_serial.log || echo '(no PRADYOS_SMAP lines at all)'; exit 1; }
	@# B: an UNSHIELDED ring-0 read of a user page was refused. err=0x01 is the
	@#    SMAP data signature: bit 0 P=1 (present), bit 1 W/R=0 (read), bit 2
	@#    U/S=0 (supervisor), bit 4 I/D=0 (data) -- distinct from SMEP's 0x11.
	@#    [[:space:]]*$$ not $$: the console prints CRLF (DDR-1040 §7.1).
	@grep -aqE '^PRADYOS_SMAP_ENFORCED vec=14 err=0x0*1[[:space:]]*$$' build/smap_serial.log || { echo "[smap] FAIL: unshielded ring-0 read of a user page was NOT refused (DDR-1041 arm B)"; grep -aE 'PRADYOS_SMAP_(ENFORCED|READ_ALLOWED|SKIP)' build/smap_serial.log || echo '(no outcome line)'; exit 1; }
	@# C: the SHIELDED read -- the path copyin/copyout actually take -- returned
	@#    the seeded byte. This is the arm that catches stac being a no-op, and
	@#    it cannot pass silently: an unshielded read with no latch armed panics.
	@grep -aq '^PRADYOS_SMAP_SHIELDED_OK' build/smap_serial.log || { echo "[smap] FAIL: the stac-shielded read did not work (DDR-1041 arm C)"; grep -a 'PRADYOS_SMAP_SHIELDED' build/smap_serial.log || echo '(no shielded line)'; exit 1; }
	@# D: liveness AFTER the fault -- "enforced" and "died there" print the same
	@#    B line; only a later witness separates them (DDR-1040 arm C).
	@sed -n '/^PRADYOS_SMAP_ENFORCED/,$$p' build/smap_serial.log | grep -aq '^PRADYOS_SMAP_ALIVE' || { echo "[smap] FAIL: no liveness witness AFTER the fault (DDR-1041 arm D)"; tail -30 build/smap_serial.log; exit 1; }
	@# E: THE WHOLE BOOT ran with SMAP on. This is the arm that carries DDR-1041
	@#    §3's enumeration into CI: every copyin/copyout the boot performs -- the
	@#    ~65 ring-3 probes, the syscall path, the FS self-tests -- runs shielded,
	@#    and any unshielded kernel dereference of a user page would panic here
	@#    rather than being found by reading 84 __user annotations.
	@bash tools/qemu_runner/scan_forbidden.sh build/smap_serial.log smap
	@grep -aq '\[uaccess\] copyin good page OK' build/smap_serial.log || { echo "[smap] FAIL: copyin did not work under SMAP (DDR-1041 arm E)"; grep -a '\[uaccess\]' build/smap_serial.log || echo '(no uaccess lines)'; exit 1; }
	@grep -aq '\[uaccess\] copyinstr OK' build/smap_serial.log || { echo "[smap] FAIL: copyinstr did not work under SMAP (DDR-1041 arm E)"; grep -a '\[uaccess\]' build/smap_serial.log; exit 1; }
	@if grep -aq 'fexpect. refused' build/smap_serial.log; then echo "[smap] FAIL: the latch refused to arm (DDR-1040 §4)"; grep -a 'fexpect' build/smap_serial.log; exit 1; fi
	@echo "[smap] PASS — CR4.SMAP set, unshielded ring-0 read of a user page refused (#PF err=0x01), stac-shielded read works, copyin/copyinstr green under SMAP, boot clean."

smoke-uaccess: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL="$$(printf '[uaccess] copyin good page OK\n[uaccess] copyin bad ptr EFAULT OK\n[uaccess] copyout RO page EFAULT OK\n[uaccess] copyinstr OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-757 kernel-self W^X gate: after vmm_protect_kernel re-stamps the kernel
# image mapping (text RX, rodata R+NX, data/BSS RW+NX) it re-walks the PT and
# audits that no text PTE is writable and no non-text PTE is executable, printing
# [wx] kernel W^X OK. The whole boot (incl. SMP gates elsewhere) runs against the
# hardened tables, so this doubles as a no-regression witness.
# DDR-1046 added the second sentinel. The aggregate verdict now COVERS the
# identity alias (the audit checks it), so '[wx] kernel W^X OK' alone would
# catch a regression — but it would not say WHICH property broke, and the alias
# is the one that was silently wrong for as long as DDR-757 has existed. The
# explicit line makes rw=/nx= visible in every capture and lets a mutant be
# attributed instead of guessed at.
# DDR-1179 Amendment 3: KASLR. Three boots with hardware RNG exposed. Arms A
# and E are each boot's sentinels; B (hardware source), C (>= 2 distinct
# serial-only slots) and D (the unslid fault RIP resolves to probe_kaslr_fault
# via sym_at.sh) are checked across the three logs by tools/ci/kaslr_check.sh.
smoke-kaslr: $(IMG) fat-image sfs-image
	@rm -f build/kaslr-1.log build/kaslr-2.log build/kaslr-3.log
	@for i in 1 2 3; do \
	  SERIAL_LOG=build/kaslr-$$i.log KEEP_SERIAL=1 TIMEOUT_S=90 QEMU_CPU=qemu64,+rdrand,+rdseed \
	  EXTRA_SENTINEL="$$(printf 'PRADYOS_KASLR_A reloc_ok=1\n[kaslr] D fault_hit=1\n[wx] kernel W^X OK\nPRADYOS_WX_ALIAS present=1 rw=0 nx=1\nPRADYOS_WP_ENFORCED vec=14')" \
	  FORBIDDEN_SENTINEL="$$(printf '[kaslr] table FAIL\nkernel W^X FAIL\n[kaslr] D arm FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG) || exit 1; \
	done
	@bash tools/ci/kaslr_check.sh build/kaslr-1.log build/kaslr-2.log build/kaslr-3.log

smoke-wxkernel: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf '[wx] kernel W^X OK\nPRADYOS_WX_ALIAS present=1 rw=0 nx=1\nPRADYOS_WP_ENFORCED vec=14 err=0x0000000000000003\n[kaslr] table ok entries=')" \
	FORBIDDEN_SENTINEL="$$(printf 'kernel W^X FAIL\n[kaslr] table FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-758 syscall-fuzz gate: a ring-3 probe floods 3000 hostile syscalls (bad NSI
# numbers -> -ENOSYS via the dispatch bounds check; wild pointers into read-only
# syscalls -> -EFAULT). The kernel must survive every one; PRADYOS_FUZZ_OK prints
# only after all calls return, and any kernel fault is a panic boot_test catches.
smoke-syscallfuzz: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL="$$(printf 'PRADYOS_FUZZ_OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Phase 5b slice 3 syscall I/O gate: the ring-3 systest program (loaded from SFS)
# calls sys_write(1,...) (good), sys_write(badfd,...) -> EBADF, and
# sys_write(1, NULL, ...) -> EFAULT, printing a sentinel per outcome. Proves the
# fd table + the EFAULT copy path from ring 3, with the kernel surviving. The
# boot now loads three user ELFs, so allow extra wall time.
smoke-sysio: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 EXTRA_SENTINEL="$$(printf 'SYSWRITE OK\nSYSIO EBADF OK\nSYSIO EFAULT OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Phase 5b slice 4 file gate: systest opens /HELLO.TXT on the (stable FAT32) root
# mount, fstats it (size > 0), reads its first bytes (ELF/text content), closes
# it, and confirms a missing path -> ENOENT — exercising the fd<->VFS/capability
# bridge and the copyin/copyout path from ring 3.
smoke-sysfile: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 EXTRA_SENTINEL="$$(printf 'SYSOPEN OK\nSYSFSTAT OK\nSYSREAD OK\nSYSCLOSE OK\nSYSOPEN ENOENT OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Phase 5b slice 5 process/seek gate: systest calls getpid (>0), getcwd ("/"),
# and lseek-then-read (seek to offset 1, read 'R' from HELLO.TXT).
smoke-sysproc: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 EXTRA_SENTINEL="$$(printf 'SYSGETPID OK\nSYSGETCWD OK\nSYSLSEEK OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Phase 5b slice 6 mmap gate: systest mmaps an anon RW+NX page (writes+reads it),
# confirms PROT_EXEC is rejected with EINVAL (W^X), and munmaps then re-mmaps the
# same hint (region freed and reusable).
#
# DDR-877 (item 19) added the two REJECT arms. mmap is the six-argument syscall,
# so it is where the widened ABI is proved: 'FD REJECTED' needs a5 to arrive and
# be read, 'OFF REJECTED' needs a6, and the two expect DIFFERENT errno values, so
# an r8/r9 swap in the marshal fails both instead of passing by symmetry.
smoke-sysmmap: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 EXTRA_SENTINEL="$$(printf 'SYSMMAP OK\nSYSMMAP WX REJECTED\nSYSMMAP FD REJECTED\nSYSMMAP ND REJECTED\nSYSMMAP OFF REJECTED\nSYSMMAP WRAP REJECTED\nSYSMUNMAP OK\nSYSMMAP FILE OK\nSYSMMAP CURSOR OK\nSYSMMAP FILEOFF OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Phase 5b slice 7 execve gate: the kernel places /EXECTEST.ELF on the FAT32
# root; the ring-3 systest SYS_EXECVE's it, replacing its own image. The new
# image's sentinel MUST appear, and systest's post-execve "(BUG)" line MUST NOT
# (execve never returns on success). Two ELF loads + an extra AS build push past
# the default wall time. (kmain re-loads systest from SFS first, so the execve
# runs after all the slice 3-6 sentinels.)
smoke-sysexec: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL='EXECVE: new image running' \
	    FORBIDDEN_SENTINEL='EXECVE: post-exec (BUG)' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Phase 5b slice 8 fork gate: the ring-3 systest forks; the child prints its
# sentinel and exits while the parent prints its own and continues. Both lines
# must appear (order is non-deterministic — grepped independently). Two address
# space copies + extra ring-3 runs push past the default wall time.
smoke-sysfork: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL="$$(printf 'FORK: parent pid=\nFORK: child running pid=')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Phase 5b slice 9 wait4 gate: systest forks a child that exits(42); the parent
# wait4's it, reads the status, and prints it. Proves zombie/reap + status copyout
# (and the orphan reaper keeps zombies from leaking). Two ELF loads + fork/wait.
smoke-syswait: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL='WAIT: child exited status=42' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# IMP-A mitigations gate: the kernel probes CPUID and prints the IBRS/STIBP/SSBD/
# IBPB state at boot. On QEMU TCG the values are 0 (no spec-ctrl advertised) — the
# gate only asserts the line is present (the probe ran without faulting).
smoke-mitigations: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL='[cpu] mitigations:' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1140 sec.1.3/1.5: the CPU exposure line, on TWO CPU models. The default
# model alone is vacuous -- qemu64 reports AuthenticAMD, so a classifier
# hard-wired to meltdown=no passes it; arm B (Intel, no ARCH_CAPABILITIES)
# catches that, and arm A catches one hard-wired to yes. Each arm is an EXACT
# substring and each boot exits early the moment its line appears.
# NO ARM C, MEASURED (sec.1.5): QEMU 8.2 TCG cannot expose ARCH_CAPABILITIES at
# all -- query-cpu-model-expansion reads arch-capabilities=false even on
# -cpu max, and +arch-capabilities is dropped with a warning -- so the rdmsr
# 0x10A branch never executes in CI and is UNCOVERED, not assumed covered.
smoke-cpuexposure: $(IMG) fat-image sfs-image
	@echo "[cpuexp] arm A: default CPU model (AMD vendor) -> not exposed"
	@TIMEOUT_S=90 \
	    EXTRA_SENTINEL='[cpu] exposure: vendor=amd archcap=0 meltdown=no mds=no kpti=0' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[cpuexp] arm B: Intel without ARCH_CAPABILITIES -> exposed"
	@QEMU_CPU="qemu64,vendor=GenuineIntel" TIMEOUT_S=90 \
	    EXTRA_SENTINEL='[cpu] exposure: vendor=intel archcap=0 meltdown=yes mds=yes kpti=0' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[cpuexp] PASS -- two CPU models, two exact classifications (DDR-1140)"

# IMP-B poison gate: with KASAN=1 (the default) the kernel poisons freed PMM
# frames and arms slab canaries. The gate asserts the "[pmm] poison enabled"
# banner; because KASAN is the default, every other gate is implicitly a poison /
# canary regression test too (a smashed canary -> KHEAP PANIC -> missing sentinel).
smoke-pmm-poison: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL='[pmm] poison enabled' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1158: KASAN use-after-free regression test (DDR-1155 §4). smoke-pmm-poison
# above only asserts the "[pmm] poison enabled" banner, so a regression that
# dropped the poison FILL in pmm_free_pages while keeping the banner would pass
# it. This boots the kernel, whose pmm_kasan_uaf_selftest does a deliberate
# use-after-free READ of a just-freed frame and asserts it reads PMM_POISON,
# printing PRADYOS_KASAN_UAF_OK. Before/after mutant: comment out the poison
# loop in pmm_free_pages (kernel/mm/pmm.c) -> the read returns the stale value,
# PRADYOS_KASAN_UAF_OK never prints, and this gate fails while smoke-pmm-poison
# still passes. NOT a reproduction of U1/U2/U3 (DDR-1155 §5).
smoke-kasan-uaf: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL='PRADYOS_KASAN_UAF_OK' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# IMP-C vDSO gate: the ring-3 systest reads wall_time_ns from the read-only vDSO
# page (no syscall) and prints it only when non-zero, proving the kernel-updated
# clock is visible in user space. Loads user ELFs, so allow extra wall time.
smoke-vdso: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 EXTRA_SENTINEL='VDSO: clock ns=' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# IMP-D COW fork gate: an in-kernel self-test builds a one-page AS, COW-forks it,
# faults the child's copy, and asserts the parent's page is unchanged (true
# copy-on-write isolation). The ring-3 #PF COW path is additionally covered by
# smoke-sysfork/smoke-syswait (the parent writes its stack after fork).
smoke-cowfork: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL='[vmm] COW fork copy-on-write OK' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1065: ptnode_in_use accounting across a COW fork. The probe is the DDR-1003
# §5.1 design and differs from cow_selftest above by exactly ONE thing -- the
# child never writes -- because the ORDINARY leak shape (fork, child writes, both
# exit) is BALANCED and would PASS, so a gate built the obvious way tests nothing.
# BOTH directions are asserted: the OK marker must appear AND the FAIL string must
# not, so a probe that silently stops running cannot pass. Deterministic and
# kernel-side (no ring-3, no reap poll, no timing), so this is not an intermittent
# gate -- stated N is 1, and §NON-NEGOTIABLE 2's 20x rule does not apply.
smoke-sharedpte: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL='PRADYOS_SHAREDPTE_OK' \
	FORBIDDEN_SENTINEL='SHAREDPTE FAIL' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# NET-A virtio-net gate: boot_test.sh already attaches a virtio-net-pci device.
# The driver brings it up over the virtio transport (negotiate, RX/TX queues,
# MAC, RX armed, DRIVER_OK); the gate asserts the bring-up line. The serial log
# also shows "TX OK" (one frame reaped off the used ring) — true peer loopback
# needs a tap/socket netdev rather than QEMU's SLIRP, deferred to NET-B/later.
# NET-B TCP gate (ADR-025 §D10): QEMU forwards host:18007 -> guest:8007; once the
# stack is up a host TCP client sends PRADYOS_NET_PROBE and the kernel echo server
# returns it (serial: PRADYOS_NET_TCP_OK). Exercises the full RX/TX path through
# virtio-net + lwIP TCP. (/dev/tcp is a bash feature; the recipe shell is dash.)
smoke-net: $(IMG) fat-image sfs-image
	@echo "[net] TCP echo gate: boot + host connects to 127.0.0.1:18007..."
	@rm -f build/net_tcp.log build/net_echo.txt
	@bash -c 'for i in $$(seq 1 400); do grep -q "lwIP up" build/net_tcp.log 2>/dev/null && break; sleep 0.1; done; \
	  sleep 1; \
	  if exec 3<>/dev/tcp/127.0.0.1/18007; then printf "PRADYOS_NET_PROBE\n" >&3; IFS= read -t 8 -r reply <&3; printf "%s\n" "$$reply" > build/net_echo.txt; fi' &
	@timeout 60 qemu-system-x86_64 -M q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -netdev user,id=n0,hostfwd=tcp::18007-:8007 -device virtio-net-pci,netdev=n0 \
	    -serial stdio -display none -monitor none > build/net_tcp.log 2>/dev/null || true
	@grep -q PRADYOS_NET_TCP_OK build/net_tcp.log || { echo "[net] FAIL: no PRADYOS_NET_TCP_OK"; tail -25 build/net_tcp.log; exit 1; }
	@grep -q PRADYOS_NET_PROBE build/net_echo.txt 2>/dev/null || { echo "[net] FAIL: TCP echo not received by host"; exit 1; }
	@if grep -qiE "\[panic\]|KERNEL PANIC" build/net_tcp.log; then echo "[net] FAIL: kernel panic"; exit 1; fi
	@echo "[net] PASS — TCP echo on :8007 (PRADYOS_NET_TCP_OK + host echo)."

# NET-B loopback gate (ADR-025 §D10): the kernel sends a UDP datagram to
# 127.0.0.1:7 through lwIP's loopback interface and its recv callback fires.
smoke-net-lo: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL="$$(printf 'msix vec=54\n[net] lwIP up 10.0.2.15/24\nPRADYOS_NET_LO_OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# NET-B fuzz/hardening gate (ADR-025 §D6/§D10): at boot the kernel feeds 512
# malformed/truncated frames and a 256-segment SYN flood (to a closed port)
# straight into the lwIP receive path. Passing = the kernel survives and prints
# the sentinel; boot_test.sh already fails the run on any panic string.
smoke-net-fuzz: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL="$$(printf 'PRADYOS_NET_FUZZ_OK\nPRADYOS_NET_L1 ok=1 \nPRADYOS_NET_L2 ok=1 \nPRADYOS_NET_L3 ok=1 \nPRADYOS_NET_L4 ok=1 \nPRADYOS_NET_L5 ok=1 \nPRADYOS_NET_L6 ok=1 \nPRADYOS_NET_L7 ok=1 \nPRADYOS_NET_H1 ok=1 \nPRADYOS_NET_H2 ok=1 \nPRADYOS_NET_H3 ok=1 \nPRADYOS_NET_H4 ok=1 \nPRADYOS_NET_H5 ok=1 \nPRADYOS_NET_H6 ok=1 ')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1275: the numbers of the network stack cannot be guessed. Two starts: N1 to N4 in each, and N5
# differs between them. Mutants RN1-RN6.
smoke-net-random: $(IMG) fat-image sfs-image
	@for i in 1 2; do \
	  TIMEOUT_S=120 SERIAL_LOG=build/gatelogs/netrandom$$i.log KEEP_SERIAL=1 \
	  EXTRA_SENTINEL="$$(printf 'PRADYOS_NET_N1 ok=1 \nPRADYOS_NET_N2 ok=1 \nPRADYOS_NET_N3 ok=1 \nPRADYOS_NET_N4 ok=1 \nPRADYOS_NET_N6 ok=1 \nPRADYOS_NET_N5 start=')" \
	      bash tools/qemu_runner/boot_test.sh $(IMG) || exit 1 ; \
	done
	@grep -ah 'PRADYOS_NET_N' build/gatelogs/netrandom1.log build/gatelogs/netrandom2.log
	@a=$$(sed -n 's/.*PRADYOS_NET_N5 start=\([0-9A-Fx]*\) .*/\1/p' build/gatelogs/netrandom1.log) ; \
	 b=$$(sed -n 's/.*PRADYOS_NET_N5 start=\([0-9A-Fx]*\) .*/\1/p' build/gatelogs/netrandom2.log) ; \
	 [ -n "$$a" ] && [ -n "$$b" ] && [ "$$a" != "$$b" ] || { echo "[net-random] FAIL: arm N5, both starts made the same secret ($$a, $$b)"; exit 1; } ; \
	 echo "[net-random] PASS: N1-N4 and N6 in both starts, N5 $$a and $$b"

# DDR-753 TCP loopback gate: the kernel opens a TCP client to the in-guest echo
# server on 127.0.0.1:8007, completes the handshake + echo over the loopback
# netif, and verifies the returned bytes. Deterministic (no external network).
smoke-net-tcp-lo: $(IMG) fat-image sfs-image
	TIMEOUT_S=60 EXTRA_SENTINEL=PRADYOS_NET_TCP_LO_OK \
	FORBIDDEN_SENTINEL=PRADYOS_NET_TCP_LO_FAIL \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1269: a killed program ends although it waits in wait4, frozen, in sock_read or in
# dns_resolve. Mutants KW1-KW7 in DDR-1269 sec. 3.
smoke-killwait: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_PROBES=killwait \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_KILLWAIT W ended=1 code=-1 left=1 .\nPRADYOS_KILLWAIT G ended=1 code=7 .\nPRADYOS_KILLWAIT F still=1 ended=1 .\nPRADYOS_KILLWAIT R still=1 on=1 .\nPRADYOS_KILLWAIT S in=1 ended=1 .\nPRADYOS_KILLWAIT D in=1 ended=1 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1267: system calls whose length a program chooses give up the processor (L1-L5, L9),
# a killed mmap stops (L7), an mmap that can never fit is refused at once (L8).
# Mutants LC1-LC5, LC7-LC10 in DDR-1267 sec. 3.
LONG_EXT4 := build/ext4-long.img
smoke-longcall: $(IMG) fat-image sfs-image
	@mkdir -p build/ext4long
	python3 -I -c 'import sys; f = open(sys.argv[1], "wb"); f.write(b"P" * 4096); f.seek(10 * 4096); f.write(b"Q" * 4096)' build/ext4long/PAST.BIN
	printf 'ext4 read works' > build/ext4long/EXT4.TXT
	rm -f $(LONG_EXT4)
	mkfs.ext4 -q -F -b 4096 -d build/ext4long $(LONG_EXT4) 256M
	debugfs -w -R 'sif /PAST.BIN size 4096' $(LONG_EXT4) 2>/dev/null
	TIMEOUT_S=200 QEMU_MEM=512 QEMU_PROBES=longcall QEMU_EXT4_IMG=$(LONG_EXT4) \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_LONG_L1 ok=1 \nPRADYOS_LONG_L2 ok=1 \nPRADYOS_LONG_L2W ok=1 \nPRADYOS_LONG_L3 ok=1 \nPRADYOS_LONG_L9 ok=1 \nPRADYOS_LONG_L4 ok=1 \nPRADYOS_LONG_L5 ok=1 \nPRADYOS_LONG_L10 ok=1 \nPRADYOS_LONG_L12 ok=1 \nPRADYOS_LONG_L13 ok=1 \nPRADYOS_LONG_L14 ok=1 \nPRADYOS_LONG_L15 ok=1 \nPRADYOS_LONG_L16 no=1 soon=1 .\nPRADYOS_LONG_L17 open=1 no=1 .\nPRADYOS_LONG_L7 back=0 more=0 kept=0 .\nPRADYOS_LONG_L8 r=-12 huge=-12 soon=1 .\nPRADYOS_LONG_L11 no=1 soon=1 .\nPRADYOS_LONG_DONE')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1265: a long write to the console gives up the processor (W1), can be killed (W2)
# and is ended by a signal (W3). Mutants CO1-CO3 in DDR-1265 sec. 3.
smoke-conwrite: $(IMG) fat-image sfs-image
	TIMEOUT_S=150 QEMU_PROBES=conwrite \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_CONW_W1 back=0 .\nPRADYOS_CONW_W2 back=0 soon=1 status=-1 .\nPRADYOS_CONW_W3 short=1 runs=1 status=7 .\nPRADYOS_CONW_W4 back=0 soon=1 status=-1 .\nPRADYOS_CONW_W5 whole=1 inside=0 runs=1 status=7 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1255: one pipe between processors: every byte right (D), none lost with two
# writers (W) or read twice with two readers (R), the open ends counted right (C).
# Mutants PL1-PL5 in DDR-1255 sec. 3.
smoke-pipe-race: $(IMG) fat-image sfs-image
	TIMEOUT_S=150 QEMU_SMP=4 QEMU_PROBES=piperace \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_PIPE_D n=4194304 bad=0 .\nPRADYOS_PIPE_W a=1048576 b=1048576 other=0 .\nPRADYOS_PIPE_R sum=1048576 early=0 .\nPRADYOS_PIPE_C open=0 closed=1 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1253: the agents' action queue used on four processors at once (R), filled
# by an agent that does not ask for the answers (F), and used again after that
# agent has ended (C). Arms and mutants QL1-QL3 in DDR-1253 sec. 3.
smoke-queue-race: $(IMG) fat-image sfs-image
	TIMEOUT_S=150 QEMU_SMP=4 QEMU_PROBES=queue \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_QUEUE_R cpu=0 rounds=200 lost=0 .\nPRADYOS_QUEUE_R cpu=1 rounds=200 lost=0 .\nPRADYOS_QUEUE_R cpu=2 rounds=200 lost=0 .\nPRADYOS_QUEUE_R cpu=3 rounds=200 lost=0 .\nPRADYOS_QUEUE_F r=-11 first=2 .\nPRADYOS_QUEUE_C st=2 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# AETHER queue gate (ADR-026 §D2/§D3): the in-boot self-test submits an action,
# sovereign mode auto-approves it, and an audit entry is written.
smoke-aether-queue: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL=PRADYOS_AETHER_QUEUE_OK \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# AETHER functional gate (ADR-026 §D10/§D11): the daemon (CAP_SOVEREIGN) boots,
# spawns the test agent (CAP_AGENT); the agent submits ACTION_WRITE_FILE which
# sovereign mode auto-approves; the agent executes it and exits. End-to-end:
# queue -> daemon -> agent -> approve -> execute -> done.
#
# DDR-1066: that last clause was FALSE until 2026-09-06 and this gate could not
# see it. The agent printf'd the path and the data and made no filesystem call,
# and `data` IS "PRADYOS_AGENT_VERIFIED" -- so the execute arm asserted on a
# .rodata literal. It is now emitted from a READ-BACK BUFFER, which is why that
# sentinel line is unchanged and yet the arm is now live. The two additions:
#   - PRADYOS_AGENT_EXEC_OK asserted with EXACT values (DDR-1044's discipline),
#     so a real write that stores the wrong length fails rather than matching a
#     loose shape. n=22 is strlen("PRADYOS_AGENT_VERIFIED").
#   - AETHER_AGENT_EXEC_FAIL forbidden, so a failed execution NAMES ITSELF
#     instead of being detectable only as an absence.
smoke-aether: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 EXTRA_SENTINEL="$$(printf 'PRADYOS_AETHER_QUEUE_OK\nPRADYOS_AETHER_DAEMON_OK\nPRADYOS_AGENT_EXEC_OK path=/AETHER.TXT n=22 first=P last=D\nPRADYOS_AGENT_VERIFIED\nPRADYOS_AGENT_DONE')" \
	FORBIDDEN_SENTINEL='AETHER_AGENT_EXEC_FAIL' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1242 7.2: gates have pixel positions, so they ask for a screen of this size.
GUI_GPU := virtio-gpu-pci,xres=1024,yres=768

# Layer-7 slice 0 GPU gate (ADR-028): boot with a virtio-gpu-pci device; the
# kernel brings up scanout 0 over the 2D control queue (GET_DISPLAY_INFO ->
# CREATE_2D -> ATTACH_BACKING -> SET_SCANOUT -> TRANSFER -> FLUSH) and presents a
# BGRA framebuffer. Headless QEMU still ACKs every command, so the bring-up is
# verifiable via the serial sentinel (like the NET-A virtio-net gate).
smoke-gpu: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_GPU=1 EXTRA_SENTINEL=PRADYOS_GPU_FB_OK \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# NVMe controller bring-up gate (DDR-765): boot with a QEMU -device nvme backed
# by a small raw image; the driver maps BAR0, enables the controller, stands up
# the admin queue, and runs Identify Controller + Namespace, printing the model +
# LBA geometry ("[nvme] <model> ns1 <N> LBAs x <sz> B"). The FORBIDDEN patterns
# catch every bring-up failure path.
build/nvme.img:
	mkdir -p build && truncate -s 16M build/nvme.img

# Cross-reboot persistence proof (DDR-768): mkfs.sfs writes /PERSIST.TXT onto a
# host image; the kernel mounts that image (attached LAST via QEMU_SFS2, never
# reformatted), reads it back, and prints PRADYOS_SFS_PERSIST_OK. Proves the
# kernel decodes a host-authored SFS volume byte-for-byte end-to-end.
SFS_PERSIST_MARK768 := PRADYOS-SFS-PERSIST-DDR768-OK
SFS_NESTED_MARK769  := PRADYOS-SFS-NESTED-DDR769-OK
smoke-sfs-persist: $(IMG) fat-image sfs-image $(MKFS_SFS)
	@mkdir -p build
	printf '%s' '$(SFS_PERSIST_MARK768)' > build/persist768.txt
	printf '%s' '$(SFS_NESTED_MARK769)' > build/nested769.txt
	printf 'pad' > build/pad773.txt
	@:  # DDR-773: 6 extra root files push this image past SFS_LEAF_MAX(14) slots,
	@:  # so the KERNEL below mounts a genuinely multi-leaf host-authored tree.
	$(MKFS_SFS) $(MKFS_SFS_IMG) --blocks 4096 \
	    --file PERSIST.TXT=build/persist768.txt \
	    --file /etc/test/config=build/nested769.txt \
	    --file P0.TXT=build/pad773.txt --file P1.TXT=build/pad773.txt \
	    --file P2.TXT=build/pad773.txt --file P3.TXT=build/pad773.txt \
	    --file P4.TXT=build/pad773.txt --file P5.TXT=build/pad773.txt
	TIMEOUT_S=90 QEMU_SFS2=1 QEMU_NO_EXT4=1 \
	    EXTRA_SENTINEL="$$(printf 'PRADYOS_SFS_PERSIST_OK\nPRADYOS_SFS_NESTED_OK')" \
	    FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_SFS_PERSIST_FAIL\nPRADYOS_SFS_NESTED_FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1219 §3.3: TRIM on SFS, two boots on a host-made image in the QEMU_SFS2
# slot (/persist), with discard=unmap. The image is fallocated first, so the
# guest's writes allocate nothing and every discard shows as a drop in the
# image's allocated blocks. Arms are judged in order T1, T2, T3 (§3.4): T3 is
# measured right after boot 1 and judged after boot 2.
TRIM_D       := build/gatelogs/trim
TRIM_SFS_IMG := build/trim_sfs.img
smoke-trim: $(IMG) fat-image sfs-image $(MKFS_SFS)
	@echo "[trim] TRIM on /persist, two boots (DDR-1219 P1)..."
	@mkdir -p $(TRIM_D)
	@rm -f $(TRIM_SFS_IMG)
	$(MKFS_SFS) $(TRIM_SFS_IMG) --blocks 4096
	fallocate -l $$(stat -c %s $(TRIM_SFS_IMG)) $(TRIM_SFS_IMG)
	@stat -c %b $(TRIM_SFS_IMG) > $(TRIM_D)/blocks0.txt; \
	  echo "[trim] before boot 1: $$(cat $(TRIM_D)/blocks0.txt) allocated 512-byte blocks"
	@: ---- boot 1: write KEEP.BIN and TRIM.BIN, unlink TRIM.BIN, trim /persist
	TIMEOUT_S=120 QEMU_PROBES=trim1 QEMU_SFS2=1 QEMU_SFS2_IMG=$(TRIM_SFS_IMG) \
	QEMU_SFS2_DISCARD=1 QEMU_NO_EXT4=1 \
	SERIAL_LOG=$(CURDIR)/$(TRIM_D)/boot1.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf '[sfs] trim T0 snaps=0 runs=\nPRADYOS_TRIM_T1 r=\nPRADYOS_TRIM_DONE phase=1 .')" \
	FORBIDDEN_SENTINEL="$$(printf 'TRIMTEST FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@stat -c %b $(TRIM_SFS_IMG) > $(TRIM_D)/blocks1.txt
	@: ---- T1: the call reports at least the freed 512 KiB
	@t1=$$(grep -a 'PRADYOS_TRIM_T1' $(TRIM_D)/boot1.log | tr -d '\r' | head -1); \
	  echo "[trim] T1: $$t1"; \
	  echo "$$t1" | grep -qE '^PRADYOS_TRIM_T1 r=[0-9]+ ok=1 \.$$' || { echo "[trim] FAIL T1"; exit 1; }
	@: ---- boot 2: KEEP.BIN read back from the disk
	TIMEOUT_S=120 QEMU_PROBES=trim2 QEMU_SFS2=1 QEMU_SFS2_IMG=$(TRIM_SFS_IMG) QEMU_NO_EXT4=1 \
	SERIAL_LOG=$(CURDIR)/$(TRIM_D)/boot2.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_TRIM_T2 keep=ok .\nPRADYOS_TRIM_DONE phase=2 .')" \
	FORBIDDEN_SENTINEL="$$(printf 'TRIMTEST FAIL\nPRADYOS_TRIM_T2 keep=bad')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@: ---- T3, host: the discards reached the image file
	@b0=$$(cat $(TRIM_D)/blocks0.txt); b1=$$(cat $(TRIM_D)/blocks1.txt); d=$$((b0 - b1)); \
	  echo "[trim] T3: allocated blocks $$b0 -> $$b1 after boot 1 (drop $$d, want >= 896)"; \
	  [ "$$d" -ge 896 ] || { echo "[trim] FAIL T3: the discards did not reach the image"; exit 1; }
	@echo "[trim] PASS: T0 T1 T2 T3"

# DDR-1221 §3: the durable audit log, two boots on a host-made /persist
# (QEMU_SFS2 slot), which nothing reformats between the boots. Boot 1 runs
# without the periodic flusher (probe auditlog1): A1, A2, A3. Boot 2 runs
# with it: A4, A6, A5, in that order.
AUDLOG_D       := build/gatelogs/auditlog
AUDLOG_SFS_IMG := build/auditlog_sfs.img
smoke-auditlog: $(IMG) fat-image sfs-image $(MKFS_SFS)
	@echo "[auditlog] durable audit log on /persist, two boots (DDR-1221 P1)..."
	@mkdir -p $(AUDLOG_D)
	@rm -f $(AUDLOG_SFS_IMG)
	$(MKFS_SFS) $(AUDLOG_SFS_IMG) --blocks 4096
	TIMEOUT_S=120 QEMU_PROBES=auditlog1 QEMU_SFS2=1 QEMU_SFS2_IMG=$(AUDLOG_SFS_IMG) QEMU_NO_EXT4=1 \
	SERIAL_LOG=$(CURDIR)/$(AUDLOG_D)/boot1.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_AUDLOG_A1 mine=1 .\nPRADYOS_AUDLOG_A2 segs=1 bad=-1 .\nPRADYOS_AUDLOG_A3 mine=2 dup=0 .\nPRADYOS_AUDLOG_DONE phase=1 .')" \
	FORBIDDEN_SENTINEL="$$(printf 'AUDITTEST FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	TIMEOUT_S=120 QEMU_PROBES=auditlog2 QEMU_SFS2=1 QEMU_SFS2_IMG=$(AUDLOG_SFS_IMG) QEMU_NO_EXT4=1 \
	SERIAL_LOG=$(CURDIR)/$(AUDLOG_D)/boot2.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_AUDLOG_A4 old=1 segs=2 link=1 bad=-1 .\nPRADYOS_AUDLOG_A6 mine=1 .\nPRADYOS_AUDLOG_A5 forged=bad .\nPRADYOS_AUDLOG_DONE phase=2 .')" \
	FORBIDDEN_SENTINEL="$$(printf 'AUDITTEST FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[auditlog] PASS: A1 A2 A3 A4 A6 A5"
# DDR-1219 §8.3: snapshots on SFS, two boots on a host-made image in the
# QEMU_SFS2 slot (/persist), which nothing reformats between the boots. Boot 1
# runs N0 to N6 and N5 in that order; boot 2 runs N7 on the same image.
SNAP_D       := build/gatelogs/snap
SNAP_SFS_IMG := build/snap_sfs.img
smoke-snap: $(IMG) fat-image sfs-image $(MKFS_SFS)
	@echo "[snap] snapshots on /persist, two boots (DDR-1219 P3)..."
	@mkdir -p $(SNAP_D)
	@rm -f $(SNAP_SFS_IMG)
	$(MKFS_SFS) $(SNAP_SFS_IMG) --blocks 4096
	TIMEOUT_S=120 QEMU_PROBES=snap1 QEMU_SFS2=1 QEMU_SFS2_IMG=$(SNAP_SFS_IMG) QEMU_NO_EXT4=1 \
	SERIAL_LOG=$(CURDIR)/$(SNAP_D)/boot1.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SNAP_N0 r=-38 .\nPRADYOS_SNAP_N1 id=ok n=1 same=1 .\nPRADYOS_SNAP_N2 snap=v1 live=v2 .\nPRADYOS_SNAP_N3 wr=-9 .\nPRADYOS_SNAP_N4 bad=-2 nest=-2 .\nPRADYOS_SNAP_N6 held=1 after=-2 snap2=v2x snap1=v1 .\nPRADYOS_SNAP_N5 made=14 full=-28 .\nPRADYOS_SNAP_DONE phase=1 .')" \
	FORBIDDEN_SENTINEL="$$(printf 'SNAPTEST FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	TIMEOUT_S=120 QEMU_PROBES=snap2 QEMU_SFS2=1 QEMU_SFS2_IMG=$(SNAP_SFS_IMG) QEMU_NO_EXT4=1 \
	SERIAL_LOG=$(CURDIR)/$(SNAP_D)/boot2.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SNAP_N7 n=16 snap=v1 .\nPRADYOS_SNAP_DONE phase=2 .')" \
	FORBIDDEN_SENTINEL="$$(printf 'SNAPTEST FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[snap] PASS: N0 N1 N2 N3 N4 N6 N5 N7"

# DDR-1223: one disk that is the default root, disk 3 and /persist at once.
# Disks 1 and 2 are blank, so disk 3 is the first that mounts. Before DDR-1223
# it got three contexts, and B1/B2 print r=-2 same=0. mkfs.sfs and dd truncate
# their output, so every run starts from fresh images.
DMNT_D       := build/gatelogs/dmount
DMNT_SFS_IMG := build/dmount_sfs.img
DMNT_BLANK   := build/dmount_blank.img
smoke-dmount: $(IMG) fat-image sfs-image $(MKFS_SFS)
	@echo "[dmount] one context per disk (DDR-1223)..."
	@mkdir -p $(DMNT_D)
	$(MKFS_SFS) $(DMNT_SFS_IMG) --blocks 4096
	dd if=/dev/zero of=$(DMNT_BLANK) bs=1M count=4 status=none
	TIMEOUT_S=120 QEMU_PROBES=dmount QEMU_FAT_IMG=$(DMNT_BLANK) \
	QEMU_SFS2=1 QEMU_SFS2_IMG=$(DMNT_SFS_IMG) QEMU_NO_EXT4=1 \
	SERIAL_LOG=$(CURDIR)/$(DMNT_D)/boot.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf '[fs] persist blk=3 mounts=1 .\nPRADYOS_DMNT_B1 r=8 same=1 .\nPRADYOS_DMNT_B2 r=8 same=1 .\nPRADYOS_DMNT_B3 r=-2 .\nPRADYOS_DMNT_DONE 1 .')" \
	FORBIDDEN_SENTINEL="$$(printf 'DMNTTEST FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@: ---- DDR-1223 A1, B4: the scratch disk, last and with an SFS on it
	$(MKFS_SFS) $(SFS_IMG) --blocks 4096
	TIMEOUT_S=120 QEMU_NO_EXT4=1 \
	EXTRA_SENTINEL="$$(printf '[fs] no /persist: blk=2 is the scratch disk .')" \
	FORBIDDEN_SENTINEL="$$(printf '[fs] persist blk=')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@: ---- DDR-1223 A2, B5: the same with a blank FAT disk: no root rather than that disk
	$(MKFS_SFS) $(SFS_IMG) --blocks 4096
	TIMEOUT_S=60 QEMU_FAT_IMG=$(DMNT_BLANK) QEMU_NO_EXT4=1 \
	EXTRA_SENTINEL="$$(printf '[fs] no mountable filesystem found')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[dmount] PASS: B0 B1 B2 B3 B4 B5"

# DDR-1224: boot must not touch disks it does not own. The ISO boots three times
# with disks that are not test fixtures (no marker, or one that says 0); their sha256 must not change.
# Boot 1, four disks:
#   d0  a pattern with a partition-table signature  (was: sector 4095 overwritten)
#   d1  the FAT32 image smoke-fs mounts             (was: root, /KOUT.TXT written)
#   d2  an mkfs.sfs image                           (was: formatted, twice)
#   d4  NVMe, a pattern               (was: LBAs 100 to 139 overwritten by the
#       driver's self-test)
# Boot 2, one disk:
#   d3  a whole-disk ext4: sector 0 is zero, so it looks blank (was: root)
# Boot 3, one disk, with the marker passed as 0, which must not count:
#   d5  a pattern with a partition-table signature
# User space must come up on the RAM root in every boot; without that the hashes
# would match on a kernel that never reached the disk code. The generators
# truncate their output, so every run starts from fresh images.
# Each log is emptied before its boot: the wait loop would otherwise find the
# last run's lines and stop QEMU before it booted.
OWN_D := build/gatelogs/ownerdisk
own_drv = -drive if=none,format=raw,file=$(OWN_D)/$(1).img,id=$(1) -device virtio-blk-pci,drive=$(1)
OWN_DRV4 = $(call own_drv,d0) $(call own_drv,d1) $(call own_drv,d2) \
    -drive if=none,format=raw,file=$(OWN_D)/d4.img,id=d4 -device nvme,serial=OWNER,drive=d4
OWN_DRV1 = $(call own_drv,d3)
OWN_DRV0 = $(call own_drv,d5) -fw_cfg name=opt/org.pradyos/testdisks,string=0
define OWN_BOOT
: > $(OWN_D)/$(1).log; timeout 170 qemu-system-x86_64 -machine q35 -cdrom $(ISO_IMG) -boot d $(2) \
    -netdev user,id=net0 -device virtio-net-pci,netdev=net0 \
    -no-reboot -display none -monitor none \
    -serial file:$(OWN_D)/$(1).log 2>$(OWN_D)/$(1).err & qp=$$!; \
for i in $$(seq 1 1650); do \
    grep -aq PRISM_READY $(OWN_D)/$(1).log 2>/dev/null && \
    grep -aq PRADYOS_AGENT_DONE $(OWN_D)/$(1).log && break; \
    kill -0 $$qp 2>/dev/null || break; sleep 0.1; done; \
kill $$qp 2>/dev/null; wait $$qp 2>/dev/null; true
endef
smoke-ownerdisk: iso fat-image ext4w-image $(MKFS_SFS)
	@echo "[ownerdisk] booting the ISO with disks it does not own (DDR-1224)..."
	@mkdir -p $(OWN_D)
	@yes 'OWNER DATA, NOT A TEST FIXTURE' | head -c 4194304 > $(OWN_D)/d0.img
	@printf '\125\252' | dd of=$(OWN_D)/d0.img bs=1 seek=510 conv=notrunc status=none
	@cp $(OWN_D)/d0.img $(OWN_D)/d5.img
	@cp $(FAT_IMG) $(OWN_D)/d1.img
	@$(MKFS_SFS) $(OWN_D)/d2.img --blocks 4096
	@cp $(EXT4W_IMG) $(OWN_D)/d3.img
	@yes 'OWNER NVME DATA, NOT A TEST FIXTURE' | head -c 4194304 > $(OWN_D)/d4.img
	@[ "$$(head -c 512 $(OWN_D)/d3.img | tr -d '\000' | wc -c)" = 0 ] || { echo "[ownerdisk] FAIL: d3's sector 0 is not zero, so U4 would test nothing"; exit 1; }
	@cd $(OWN_D) && sha256sum d0.img d1.img d2.img d3.img d4.img d5.img > before.sha
	@$(call OWN_BOOT,boot1,$(OWN_DRV4))
	@$(call OWN_BOOT,boot2,$(OWN_DRV1))
	@$(call OWN_BOOT,boot3,$(OWN_DRV0))
	@# U1, U4, U5: the disks' contents. Reported per disk, so a mutant names its own.
	@bad=0; cd $(OWN_D) && for d in 0 1 2 3 4 5; do \
	    if grep "d$$d.img" before.sha | sha256sum -c --status; then echo "[ownerdisk] disk $$d unchanged"; \
	    else echo "[ownerdisk] FAIL: disk $$d was written"; bad=1; fi; done; exit $$bad
	@# U2: the kernel saw the disks and chose a RAM root.
	@grep -aqF '[root] RAM root, disks not ours: blk=4 scratch blk=5 .' $(OWN_D)/boot1.log || { echo "[ownerdisk] FAIL U2: no RAM root"; tail -20 $(OWN_D)/boot1.log; exit 1; }
	@grep -aqF '[blk] scratch read OK, write skipped: no test disks' $(OWN_D)/boot1.log || { echo "[ownerdisk] FAIL U2: no scratch read"; grep -a '\[blk\]' $(OWN_D)/boot1.log; exit 1; }
	@grep -aqF 'registered nvme0' $(OWN_D)/boot1.log && grep -aqF '[nvme] read OK, write test skipped: no test disks' $(OWN_D)/boot1.log || { echo "[ownerdisk] FAIL U2: the NVMe disk was not read"; grep -a '\[nvme\]\|NVME' $(OWN_D)/boot1.log; exit 1; }
	@grep -aqF '[fs] mounted sfs on blk4' $(OWN_D)/boot1.log || { echo "[ownerdisk] FAIL U2: root is not blk4"; grep -a 'mounted' $(OWN_D)/boot1.log; exit 1; }
	@grep -aqF '[ramdisk] blank disk blk0' $(OWN_D)/boot2.log || { echo "[ownerdisk] FAIL U4: disk not taken as blank"; tail -20 $(OWN_D)/boot2.log; exit 1; }
	@grep -aqF '[fs] mounted sfs on blk1' $(OWN_D)/boot2.log || { echo "[ownerdisk] FAIL U4: root is not blk1"; grep -a 'mounted' $(OWN_D)/boot2.log; exit 1; }
	@grep -aqF '[root] RAM root, disks not ours: blk=1 scratch blk=2 .' $(OWN_D)/boot3.log || { echo "[ownerdisk] FAIL U5: no RAM root"; tail -20 $(OWN_D)/boot3.log; exit 1; }
	@# U3, U4, U5: the self-tests ran on the RAM scratch disk, and user space came up.
	@for b in boot1 boot2 boot3; do for p in 'byte-exact OK' PRISM_READY 'aetherd:' PRADYOS_AGENT_DONE; do \
	    grep -aqF "$$p" $(OWN_D)/$$b.log || { echo "[ownerdisk] FAIL $$b: no '$$p'"; tail -30 $(OWN_D)/$$b.log; exit 1; }; done; done
	@echo "[ownerdisk] PASS: U1 U2 U3 U4 U5"

# DDR-770: a host-provisioned SFS ROOT image carrying the real /etc/aether/config
# (nested-dir provisioning, DDR-769). The kernel roots the AETHER daemon here
# instead of formatting+provisioning blk2, so the boot policy ships in the build.
AETHER_CFG_TEXT := mode=sovereign\ntask=verify-boot-chain\nslot=0\nnet=10.0.2.2:11434\nnet=[2001:db8::7]:11434\nfw=in allow ping any\nfw=in allow tcp 10.0.2.0/24 8007 rate 50000\nfw=out drop tcp [2001:db8:bad::]/48 25\n
# DDR-1085: `Makefile` is a real prerequisite — the image's CONTENT is defined by
# AETHER_CFG_TEXT above, and without this an edit to that variable left a stale
# build/sfsroot.img locally while CI (fresh clone) built the new one, so the same
# commit meant two different boot policies depending on where it ran.
build/sfsroot.img: $(MKFS_SFS) Makefile
	@mkdir -p build
	printf '$(AETHER_CFG_TEXT)' > build/aethercfg.txt
	$(MKFS_SFS) build/sfsroot.img --blocks 4096 --file /etc/aether/config=build/aethercfg.txt

# DDR-770/771: five virtio-blk disks — boot(0)/fat(1)/sfs(2)/ext4(3)/sfsroot(4).
# `blk4 ready` proves the 5th disk registered (impossible under the old
# VBLK_MAX=4), and the AETHER daemon roots at the provisioned image at blk4 —
# i.e. the provisioned root coexists with ext4 (no QEMU_NO_EXT4).
smoke-aether-sfsroot: $(IMG) fat-image sfs-image ext4-image build/sfsroot.img
	cc -O1 -Wall -Wextra -Werror -o build/fwcfg_test tools/ci/fwcfg_test.c   # DDR-1240 F9
	build/fwcfg_test
	TIMEOUT_S=90 QEMU_SFSROOT=1 \
	    EXTRA_SENTINEL="$$(printf 'blk4 ready\nrooted at provisioned mkfs image\nPRADYOS_AETHER_CFG_OK mode=sovereign\nPRADYOS_NET_ALLOW_OK n=2\nPRADYOS_FW_CFG rc=0 n=3 bad=0 last=25 rate=50000')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# ADR-032: FS write-budget token-bucket. The kernel self-test writes 1.5 MiB
# (> the 1 MiB burst cap) from one thread across per-tick refills → the lifetime
# cap is gone, the rate limit holds. FORBIDDEN catches a non-refilling budget.
smoke-fs-budget: $(IMG) fat-image sfs-image
	TIMEOUT_S=60 \
	    EXTRA_SENTINEL=PRADYOS_FS_BUDGET_OK \
	    FORBIDDEN_SENTINEL=PRADYOS_FS_BUDGET_FAIL \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-nvme: $(IMG) fat-image sfs-image build/nvme.img
	TIMEOUT_S=60 QEMU_NVME=1 \
	    EXTRA_SENTINEL="$$(printf '[nvme] \nLBAs x \nregistered nvme0\n[nvme] msix vec=50\nPRADYOS_NVME_RW_OK\nPRADYOS_NVME_PRP_OK\nPRADYOS_NVME_FLUSH_OK\nPRADYOS_NVME_IRQ_OK')" \
	    FORBIDDEN_SENTINEL="$$(printf 'controller not ready\nidentify-ctrl failed\nidentify-ns failed\nreset stuck\ncreate-iocq failed\ncreate-iosq failed\nmsix unavailable\nPRADYOS_NVME_RW_FAIL\nPRADYOS_NVME_PRP_FAIL\nPRADYOS_NVME_FLUSH_FAIL\nPRADYOS_NVME_IRQ_FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1241 (C4.4 P1): NVMe requests sleep until the interrupt, several at once.
# Boot 1: four CPUs, a controller that takes 16 KiB per command (arms N1 to N6).
# Boot 2: one CPU, a disk slowed to one request a second (arms N7 to N10).
NVME_BAD := NV_FAIL\ncontroller not ready\nno slot mem\nmsix unavailable\nPRADYOS_NVME_RW_FAIL\nPRADYOS_NVME_PRP_FAIL\nPRADYOS_NVME_FLUSH_FAIL\nPRADYOS_NVME_IRQ_FAIL
smoke-nvme-irq: $(IMG) fat-image sfs-image build/nvme.img
	TIMEOUT_S=90 QEMU_NVME=1 QEMU_NVME_DEV=mdts=2 QEMU_SMP=4 QEMU_PROBES=nvmeio \
	    EXTRA_SENTINEL="$$(printf 'NV_N1 all=1 ok=12 bad=0 many=1\nNV_N2 max=32\nNV_N3 irq=1152 hand=0 stray=0\nNV_N4 r=0 hand=1\nNV_N5 r=0 quick=1\nNV_N6 r=-1 next=0')" \
	    FORBIDDEN_SENTINEL="$$(printf '$(NVME_BAD)')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	TIMEOUT_S=120 QEMU_NVME=1 QEMU_NVME_DRIVE=throttling.iops-total=1,throttling.iops-total-max=12 QEMU_PROBES=nvmeslow \
	    EXTRA_SENTINEL="$$(printf 'NV_N7 up=1 r=0 slow=1 asleep=1\nNV_N8 all=1 some=1\nNV_N9 r=0 mine=1\nNV_N10 late=1 unfree=0 dirty=0 wrong=0')" \
	    FORBIDDEN_SENTINEL="$$(printf '$(NVME_BAD)')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Layer-7 framebuffer-surface gate (DDR-702): proves the ring-3 SYS_FB map+draw+
# flush path. Served by the in-house compositor (DDR-704), which is the real FB
# consumer and prints PRADYOS_FB_DRAW_OK on its first frame. Needs the GPU device.
smoke-fb: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_GPU=1 EXTRA_SENTINEL=PRADYOS_FB_DRAW_OK \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Layer-7 keyboard-input gate (DDR-703): a ring-3 reader announces
# PRADYOS_INPUT_WAIT and polls SYS_INPUT_POLL; the harness then injects real key
# presses via QEMU's HMP monitor (`sendkey`), so the i8042 raises IRQ1 — the
# genuine hardware path. The byte must reach ring 3 (PRADYOS_INPUT_OK a).
smoke-input: $(IMG) fat-image sfs-image
	@echo "[input] keyboard gate: boot + QEMU sendkey -> IRQ1 -> SYS_INPUT_POLL..."
	@rm -f build/input.log /tmp/pinput.sock
	@bash tools/qemu_runner/input_inject.sh build/input.log /tmp/pinput.sock &
	@timeout 90 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -monitor unix:/tmp/pinput.sock,server,nowait \
	    -serial file:build/input.log -display none -no-reboot || true
	@grep -q PRADYOS_INPUT_OK build/input.log || { echo "[input] FAIL — key did not reach ring 3"; tail -20 build/input.log; exit 1; }
	@echo "[input] PASS — $$(grep -a PRADYOS_INPUT_OK build/input.log | head -1)"

# Layer-7 compositor gate (DDR-704): the in-house full-screen compositor renders
# the sovereign desktop over the GPU framebuffer (PRADYOS_COMPOSITOR_OK), then the
# harness injects Super+M and Enter via QEMU sendkey (real IRQ1). The compositor flips
# the mode (SYS_SET_MODE) and re-renders; the manual->sovereign round-trip ending
# in PRADYOS_COMPOSITOR_MODE SOVEREIGN proves keyboard -> mode -> framebuffer.
smoke-compositor: $(IMG) fat-image sfs-image
	@echo "[comp] compositor gate: boot(GPU) + sendkey Super+M, Enter -> mode -> framebuffer..."
	@rm -f build/comp.log /tmp/pcomp.sock
	@bash tools/qemu_runner/input_inject.sh build/comp.log /tmp/pcomp.sock PRADYOS_COMPOSITOR_OK "meta_l-m ret" &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) \
	    -monitor unix:/tmp/pcomp.sock,server,nowait \
	    -serial file:build/comp.log -display none -no-reboot || true
	@grep -q PRADYOS_COMPOSITOR_OK build/comp.log || { echo "[comp] FAIL — compositor did not render"; tail -20 build/comp.log; exit 1; }
	@grep -q "PRADYOS_COMPOSITOR_MODE SOVEREIGN" build/comp.log || { echo "[comp] FAIL — key-driven mode flip not confirmed"; tail -20 build/comp.log; exit 1; }
	@# DDR-893 (item 39): MANUAL is a DIFFERENT desktop, not a relabelled one.
	@# These assert STRUCTURE — a taskbar, a menu bar, and the absence of the
	@# agent panel — because a title string is something either layout could
	@# print, which is exactly the mode-flag design the item rules out.
	@grep -q 'PRADYOS_MANUAL_TASKBAR_OK' build/comp.log || { echo "[comp] FAIL: MANUAL has no taskbar (DDR-893)"; tail -20 build/comp.log; exit 1; }
	@grep -q 'PRADYOS_MANUAL_MENUBAR_OK' build/comp.log || { echo "[comp] FAIL: MANUAL has no menu bar (DDR-893)"; tail -20 build/comp.log; exit 1; }
	@grep -q 'PRADYOS_MANUAL_NO_AGENT_PANEL' build/comp.log || { echo "[comp] FAIL: MANUAL still renders the Sovereign agent panel (DDR-893)"; tail -20 build/comp.log; exit 1; }
	@echo "[comp] PASS — desktop rendered + keyboard-driven mode flip confirmed."

# DDR-746 ACPI poweroff gate: boot(GPU) so the sovereign compositor runs, wait
# for it, then Super+P and Enter -> SYS_POWEROFF -> ACPI S5. QEMU has no -no-shutdown,
# so S5 makes it exit; the gate asserts the kernel's pre-write PRADYOS_POWEROFF
# sentinel (and the compositor's key-path marker), and no panic. Only this gate
# sends them, so every other boot is unaffected.
smoke-poweroff: $(IMG) fat-image sfs-image
	@echo "[power] poweroff gate: boot(GPU) + sendkey Super+P, Enter -> SYS_POWEROFF -> ACPI S5..."
	@rm -f build/power.log build/power.qemu_rc /tmp/ppower.sock
	@bash tools/qemu_runner/input_inject.sh build/power.log /tmp/ppower.sock PRADYOS_COMPOSITOR_OK "meta_l-p ret" &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) \
	    -monitor unix:/tmp/ppower.sock,server,nowait \
	    -serial file:build/power.log -display none -no-reboot; echo $$? > build/power.qemu_rc
	@# PRE_LAUNCH_CHECKLIST §0 #51: the sentinels above print BEFORE the
	@# hardware action, so they cannot tell a machine that actually went down
	@# from one that printed and then hung until timeout(1) killed it at 120 s.
	@# QEMU's exit status can: a guest-initiated shutdown/reset under -no-reboot
	@# exits 0; timeout's kill is 124. Anything but 0 fails.
	@r=$$(cat build/power.qemu_rc); [ "$$r" = 0 ] || { echo "[power] FAIL — QEMU exit status $$r (124 = timeout: the guest never left)"; tail -20 build/power.log; exit 1; }
	@grep -q "PRADYOS_COMPOSITOR_POWEROFF" build/power.log || { echo "[power] FAIL — compositor did not issue SYS_POWEROFF"; tail -20 build/power.log; exit 1; }
	@grep -q "PRADYOS_POWEROFF" build/power.log || { echo "[power] FAIL — kernel ACPI S5 path not reached"; tail -20 build/power.log; exit 1; }
	@if grep -qiE "\[panic\]|KERNEL PANIC" build/power.log; then echo "[power] FAIL: kernel panic"; tail -20 build/power.log; exit 1; fi
	@echo "[power] PASS — sovereign SYS_POWEROFF reached the ACPI S5 poweroff path."

# DDR-747 ACPI reboot gate: like smoke-poweroff but Super+B, Enter -> SYS_REBOOT ->
# ACPI/PC reset. QEMU runs with -no-reboot, so a CPU reset makes it exit; the gate
# asserts the kernel's pre-reset PRADYOS_REBOOT sentinel + the compositor marker,
# and no panic. Only this gate sends them, so every other boot is unaffected.
smoke-reboot: $(IMG) fat-image sfs-image
	@echo "[reboot] reboot gate: boot(GPU) + sendkey Super+B, Enter -> SYS_REBOOT -> ACPI/PC reset..."
	@rm -f build/reboot.log build/reboot.qemu_rc /tmp/preboot.sock
	@bash tools/qemu_runner/input_inject.sh build/reboot.log /tmp/preboot.sock PRADYOS_COMPOSITOR_OK "meta_l-b ret" &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) \
	    -monitor unix:/tmp/preboot.sock,server,nowait \
	    -serial file:build/reboot.log -display none -no-reboot; echo $$? > build/reboot.qemu_rc
	@# PRE_LAUNCH_CHECKLIST §0 #51: the sentinels above print BEFORE the
	@# hardware action, so they cannot tell a machine that actually went down
	@# from one that printed and then hung until timeout(1) killed it at 120 s.
	@# QEMU's exit status can: a guest-initiated shutdown/reset under -no-reboot
	@# exits 0; timeout's kill is 124. Anything but 0 fails.
	@r=$$(cat build/reboot.qemu_rc); [ "$$r" = 0 ] || { echo "[reboot] FAIL — QEMU exit status $$r (124 = timeout: the guest never left)"; tail -20 build/reboot.log; exit 1; }
	@grep -q "PRADYOS_COMPOSITOR_REBOOT" build/reboot.log || { echo "[reboot] FAIL — compositor did not issue SYS_REBOOT"; tail -20 build/reboot.log; exit 1; }
	@grep -q "PRADYOS_REBOOT" build/reboot.log || { echo "[reboot] FAIL — kernel reset path not reached"; tail -20 build/reboot.log; exit 1; }
	@if grep -qiE "\[panic\]|KERNEL PANIC" build/reboot.log; then echo "[reboot] FAIL: kernel panic"; tail -20 build/reboot.log; exit 1; fi
	@echo "[reboot] PASS — sovereign SYS_REBOOT reached the ACPI/PC reset path."

# Layer-7 pointer gate (DDR-705): boot with the GPU + a virtio-tablet; the
# compositor renders the desktop, then the harness injects an absolute move + a
# left click via QMP input-send-event (real virtio-input path). The pointer state
# reaches ring 3 and the compositor draws a cursor + prints PRADYOS_MOUSE_OK.
smoke-mouse: $(IMG) fat-image sfs-image
	@echo "[mouse] pointer gate: boot(GPU+tablet) + QMP move/click -> SYS_MOUSE_POLL..."
	@rm -f build/mouse.log /tmp/pmouse.sock
	@bash tools/qemu_runner/mouse_inject.sh build/mouse.log /tmp/pmouse.sock PRADYOS_AMBIANCE_OK &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) -device virtio-tablet-pci \
	    -qmp unix:/tmp/pmouse.sock,server,nowait \
	    -serial file:build/mouse.log -display none -no-reboot || true
	@grep -q "\[input\] virtio pointer up" build/mouse.log || { echo "[mouse] FAIL — pointer driver did not come up"; tail -20 build/mouse.log; exit 1; }
	@grep -q "PRADYOS_POINTER hw=1" build/mouse.log || { echo "[mouse] FAIL — the device does not draw the pointer (DDR-1242)"; grep -a PRADYOS_POINTER build/mouse.log; exit 1; }
	@# ORDER MATTERS. This kernel-side arm runs BEFORE the PRADYOS_MOUSE_OK arm
	@# below, and that is what keeps both of them live. mouse_ok>=1 IMPLIES
	@# mbtn>=1, so with the ring-3 arm first the kernel one can never be the
	@# thing that fires -- decoration, not measurement (DDR-1016 §5, 1017 §4,
	@# 1018 §3, 1020 §5, 1023 §5, and measured again here: M1 tripped the
	@# MOUSE_OK arm and never reached this one). Checked first, the two split
	@# the failure cleanly: mbtn=0 means the syscall never delivered the press;
	@# mbtn>=1 with no MOUSE_OK means it delivered and ring 3 did not act.
	@# DDR-1026: the delivery counters, always printed, and asserted on the
	@# KERNEL side as well as the ring-3 side. mbtn is what SYS_MOUSE_POLL
	@# actually returned; PRADYOS_MOUSE_OK is what the compositor acted on.
	@#
	@# The thresholds are 1, not 5, and that is a measurement, not slack: the
	@# injector fires all five clicks into a window in which ring 3 has polled
	@# ZERO times (measured: btnedge=3 at mpoll=0, and the first poll of the
	@# whole boot arrives at btnedge=5). The press-edge latch collapses those
	@# five edges into one pending bit, so exactly one click is deliverable and
	@# demanding more would assert something the injection timing cannot supply.
	@# What the latch DOES guarantee is that the count is never zero, which is
	@# the flake: without it the five presses land in a dead window and nothing
	@# survives to be polled.
	@mb=$$(grep -ao ' mbtn=[0-9]*' build/mouse.log | tail -1 | tr -dc '0-9'); \
	  ok=$$(grep -ac PRADYOS_MOUSE_OK build/mouse.log); \
	  echo "[mouse] delivery: mbtn=$${mb:-<none>} mouse_ok=$$ok (5 clicks injected)"; \
	  [ -n "$$mb" ] || { echo "[mouse] FAIL — no heartbeat mbtn= counter in the log"; tail -20 build/mouse.log; exit 1; }; \
	  [ "$$mb" -ge 1 ] || { echo "[mouse] FAIL — SYS_MOUSE_POLL never returned a button-down for 5 injected clicks (DDR-1026 latch)"; grep -ao 'btnedge=[0-9]* mpoll=[0-9]* mbtn=[0-9]*' build/mouse.log | tail -3; exit 1; }
	@grep -q PRADYOS_MOUSE_OK build/mouse.log || { echo "[mouse] FAIL — click did not reach ring 3"; tail -20 build/mouse.log; exit 1; }
	@grep -q PRADYOS_RIPPLE_OK build/mouse.log || { echo "[mouse] FAIL — no click ripple (DDR-727)"; tail -20 build/mouse.log; exit 1; }
	@echo "[mouse] PASS — $$(grep -a PRADYOS_MOUSE_OK build/mouse.log | head -1)"

# Layer-7 agent-card click gate (DDR-713): boot GPU+tablet; the daemon lights
# KRYOS (slot 0); the harness clicks agent card 1 (PRAX) via QMP input-send-event;
# the sovereign compositor triggers that agent (SYS_SPAWN_AGENT) and prints
# PRADYOS_AGENT_TRIGGER. Proves desktop pointer -> AETHER. DDR-730: 'active' is
# now LIVE (a slot lights only while its agent's tcb is alive), so the old
# "AGENT PRAX active" serial assertion became a race against a millisecond-lived
# test agent; the deterministic witness is TRIGGER followed by AGENT_DONE (the
# clicked agent genuinely ran to completion).
smoke-agent-click: $(IMG) fat-image sfs-image
	@echo "[aclick] agent-card click gate: boot(GPU+tablet) + QMP click card 1 -> SYS_SPAWN_AGENT..."
	@rm -f build/aclick.log /tmp/paclick.sock
	@ABSX=29250 ABSY=5632 bash tools/qemu_runner/mouse_inject.sh build/aclick.log /tmp/paclick.sock PRADYOS_AGENTS_OK &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) -device virtio-tablet-pci \
	    -qmp unix:/tmp/paclick.sock,server,nowait \
	    -serial file:build/aclick.log -display none -no-reboot || true
	@grep -q "PRADYOS_AGENT_TRIGGER name=PRAX slot=1" build/aclick.log || { echo "[aclick] FAIL — card click did not trigger the agent"; tail -20 build/aclick.log; exit 1; }
	@# DDR-896: dump the AGENT-relevant lines plus a wide tail on failure. The old
	@# `tail -20` could not show whether PRADYOS_AGENT_START ever printed, which
	@# made every hypothesis about this gate untestable from a CI log.
	@awk '/PRADYOS_AGENT_TRIGGER name=PRAX/{t=1} t&&/PRADYOS_AGENT_DONE/{ok=1} END{exit !ok}' build/aclick.log || { echo "[aclick] FAIL — the clicked PRAX agent did not run to completion"; echo "--- agent/rate lines (DDR-896) ---"; grep -aE 'PRADYOS_AGENT_|AGENT_RATE_LIMITED|AETHER_AGENT_|sys_exit' build/aclick.log || echo "(none)"; echo "--- tail 200 ---"; tail -200 build/aclick.log; exit 1; }
	@echo "[aclick] PASS — $$(grep -a PRADYOS_AGENT_TRIGGER build/aclick.log | head -1)"

# Layer-7 per-client surface gate (DDR-706): a ring-3 client creates+commits a
# surface; the compositor composites it onto the desktop. Needs the GPU.
smoke-surface: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_GPU=1 EXTRA_SENTINEL="$$(printf 'PRADYOS_SURFACE_CLIENT_OK\nPRADYOS_SURFACE_OK 0')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Layer-7 window-drag gate (DDR-710): the compositor draws title-bar decorations
# and supports drag-to-move. The harness drags window B by its title bar via QMP;
# the compositor raises+moves it (PRADYOS_DRAG_START / PRADYOS_DRAG). Needs GPU+tablet.
smoke-drag: $(IMG) fat-image sfs-image
	@echo "[drag] window-drag gate: boot(GPU+tablet) + QMP title-bar drag -> SYS_SURFACE_MOVE..."
	@rm -f build/drag.log /tmp/pdrag.sock
	@DG_ID=1 bash tools/qemu_runner/drag_inject.sh build/drag.log /tmp/pdrag.sock PRADYOS_AMBIANCE_OK &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) -device virtio-tablet-pci \
	    -qmp unix:/tmp/pdrag.sock,server,nowait \
	    -serial file:build/drag.log -display none -no-reboot || true
	@grep -q PRADYOS_DRAG_START build/drag.log || { echo "[drag] FAIL — drag did not start on the title bar"; tail -20 build/drag.log; exit 1; }
	@grep -q "PRADYOS_DRAG id=" build/drag.log || { echo "[drag] FAIL — window did not move"; tail -20 build/drag.log; exit 1; }
	@echo "[drag] PASS — $$(grep -a 'PRADYOS_DRAG id=' build/drag.log | head -1)"

# Layer-7 window close+resize gate (DDR-711): the client (surfacetest) creates a
# third window C, resizes it to 96x96 (PRADYOS_RESIZE_OK), then closes it
# (PRADYOS_CLOSE_OK); the compositor recomposites when the live set shrinks and
# prints PRADYOS_SURFACE_GONE. Client-driven (no QMP); needs the GPU.
smoke-winops: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_GPU=1 EXTRA_SENTINEL="$$(printf 'PRADYOS_RESIZE_OK\nPRADYOS_CLOSE_OK\nPRADYOS_SURFACE_GONE')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Layer-7 startup-ordering gate (DDR-911). The live set MUST be observed at 3
# before it shrinks to 2. surfacetest used to close its third window on a loop-
# iteration count, so when item 16's fair-share pick changed its CPU share the
# window was created and destroyed before the compositor's first poll — the set
# never reached 3, and two gates failed for a reason neither could express.
#
# Asserting ZORDER with three ids is what stops that recurring silently: it fails
# whenever the third window is unobservable, whatever the cause.
smoke-wmorder: $(IMG) fat-image sfs-image
	@echo "[wmorder] startup ordering: compositor must observe the 3-set before it shrinks..."
	@rm -f build/wmorder.log
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) -device virtio-tablet-pci \
	    -serial file:build/wmorder.log -display none -no-reboot || true
	@grep -aq "PRADYOS_ZORDER 0 1 2" build/wmorder.log || { \
	    echo "[wmorder] FAIL — the compositor never observed three surfaces."; \
	    echo "          ZORDER lines seen:"; grep -a PRADYOS_ZORDER build/wmorder.log | head -5; \
	    exit 1; }
	@grep -aq PRADYOS_SURFACE_GONE build/wmorder.log || { \
	    echo "[wmorder] FAIL — set reached 3 but never shrank; close path broken"; exit 1; }
	@echo "[wmorder] PASS — $$(grep -a 'PRADYOS_ZORDER 0 1 2' build/wmorder.log | head -1) then shrink"

# Layer-7 surface-destroy gate (DDR-729, -smp 4 so the exit-reap runs cross-CPU):
# surfdestroytest proves the 16-slot table reclaims on churn/close, reuses freed
# slots, and — the lifecycle hole this slice closes — reclaims a child's surfaces
# when it EXITS without SYS_SURFACE_CLOSE. GPU-independent (surfaces are PMM).
smoke-surfdestroy: $(IMG) fat-image sfs-image
	TIMEOUT_S=180 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SURFDESTROY_CHURN_OK\nPRADYOS_SURFDESTROY_REUSE_OK\nPRADYOS_SURFDESTROY_EXIT_OK\nPRADYOS_SURFDESTROY_OK')" \
	FORBIDDEN_SENTINEL="SURFDESTROY FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# APIC stage-A gate (DDR-714): the MADT-discovered LAPIC comes up and the APIC
# timer takes over the 100 Hz tick (PIT masked); every later sentinel in the
# boot (scheduler, FS, user) implicitly proves the new tick drives the system.
smoke-apic: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL="$$(printf '[apic] up id=\n[apic] timer 100Hz (PIT masked)')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# SMP stage-B gate (ADR-029): boot 4 vCPUs; the BSP INIT-SIPIs the 3 APs through
# the 0x8000 trampoline into long mode; each announces and parks. Proves the
# MP-init protocol end-to-end (MADT ids -> IPIs -> real->long mode -> C).
smoke-smp: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[smp] cpu 1 tss OK\n[smp] cpu 2 tss OK\n[smp] cpu 3 tss OK\n[smp] cpus online=4/4')" \
	FORBIDDEN_SENTINEL="tss FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# APs-in-scheduler gate (ADR-031 cap-2b): the BSP spawns several READY kernel
# probe threads and kicks the APs; a probe reports a non-BSP cpu_idx, proving a
# ready-ring thread executed on an AP (not just a directed mailbox job).
smoke-smpsched: $(IMG) fat-image sfs-image
	TIMEOUT_S=180 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[smp] sched cross-CPU OK')" \
	FORBIDDEN_SENTINEL="cross-CPU FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# AP preemption gate (ADR-031 cap-3): each AP arms its own LAPIC timer, so a
# non-BSP CPU's per-CPU tick counter advances — proving timer-driven preemption
# on APs (under cap-2b it would stay 0).
smoke-smppreempt: $(IMG) fat-image sfs-image
	TIMEOUT_S=180 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[smp] ap preempt OK')" \
	FORBIDDEN_SENTINEL="ap preempt FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# User-on-AP gate (ADR-031 cap-4, the capstone): a ring-3 thread is claimed and
# run by a non-BSP CPU, with the user programs still passing their own sentinels
# (they must run CORRECTLY on APs, not merely run).
smoke-smpuser: $(IMG) fat-image sfs-image
	TIMEOUT_S=180 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[smp] user on AP OK\nHELLO FROM RING-3\nPRADYOS_MUSL_OK')" \
	FORBIDDEN_SENTINEL="user on AP FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Runqueue stress gate (DDR-SMP-rq-1): 24 kernel threads in 3 waves over the
# per-CPU ready queues (steal + wake spread them); all must complete.
smoke-rqstress: $(IMG) fat-image sfs-image
	TIMEOUT_S=180 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[smp] rqstress OK\n[sched] steal local=')" \
	FORBIDDEN_SENTINEL="rqstress FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Multi-in-flight gate (DDR-BLK-1): two threads keep requests outstanding on
# one disk concurrently (per-request slots; the one-in-flight mutex is gone),
# each round-tripping its own reads cleanly.
smoke-blkmq: $(IMG) fat-image sfs-image
	TIMEOUT_S=180 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[blk] multi-inflight OK\n[sfs] lz4+tags compress/readback/tag OK')" \
	FORBIDDEN_SENTINEL="multi-inflight FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-790 (P0, operator decision 2026-07-28): run smoke-blkmq against a kernel
# built with PIPE_TRACE=1 so the create/destroy traces are actually reachable.
#
# It has to be its own target because PIPE_TRACE is COMPILE-TIME and CI builds a
# single shared image: flipping the flag globally would put high-volume traces
# into every later gate, and DDR-790 already proved that evicts smoke-dmesg's
# log-ring marker. So this rebuilds with traces, runs only this gate, then
# rebuilds clean — the tree and every other gate are left exactly as before.
#
# make does not track CFLAGS changes, so the objects are removed explicitly or
# the flag silently does nothing (a stale-image trap this project has hit twice).
.PHONY: smoke-blkmq-trace
smoke-blkmq-trace: fat-image sfs-image
	@echo "[blkmq-trace] rebuilding kernel with PIPE_TRACE=1 (DDR-790)"
	rm -f $(BUILD_DIR)/pipe.o $(BUILD_DIR)/kernel.elf $(BUILD_DIR)/kernel.bin $(IMG)
	$(MAKE) image PIPE_TRACE=1
	TIMEOUT_S=180 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[blk] multi-inflight OK\n[sfs] lz4+tags compress/readback/tag OK')" \
	FORBIDDEN_SENTINEL="multi-inflight FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG) ; \
	  rc=$$? ; \
	  echo "[blkmq-trace] restoring untraced kernel" ; \
	  rm -f $(BUILD_DIR)/pipe.o $(BUILD_DIR)/kernel.elf $(BUILD_DIR)/kernel.bin $(IMG) ; \
	  $(MAKE) image ; \
	  exit $$rc

# F#68/DDR-795: the sealed objective-function root page. The probe reads it
# (METRIC_READ_OK) and then stores to it; the store must fault and be converted
# into a clean process kill, so METRIC_WX_FAIL can never print.
#
# Three assertions, because two were not enough:
#   METRIC_READ_OK              the page is mapped and the header is stamped
#   cr2=0x00007FFFFFEFF040      the fault happened at METRIC_USER_VA+0x40 —
#                               exactly the offset the probe stores to
#   no METRIC_WX_FAIL           the store did not reach memory
#
# The cr2 assertion is the one that makes this discriminating. Absence of
# METRIC_WX_FAIL alone is equally consistent with the probe dying earlier for an
# unrelated reason; requiring the fault AT THE RIGHT ADDRESS proves the mapping
# refused the write rather than something else killing the process first.
# DDR-800 (R1): the sovereign egress exemption must still WORK and must now be
# RECORDED. The probe runs sovereign with is_net=0 to a host that is not on the
# allowlist, so the operator flag is the only reason it gets through.
#
# An implementation that keeps the bypass but forgets the audit record passes
# the connect and fails this gate — which is the whole point of the slice.
smoke-sovereign-egress: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL='PRADYOS_SOVEGRESS_AUDITED' \
	FORBIDDEN_SENTINEL='SOVEGRESS FAIL' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-801 (R3): every egress decision must name its destination. The probe runs
# with CAP_NET but NOT sovereign, and checks the allowed case AND the denied
# case for the SAME host on a different port — so an implementation that records
# the host but drops the port emits two identical action_ids and cannot satisfy
# both assertions.
smoke-egress-audit: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL='PRADYOS_EGRESS_AUDITED' \
	FORBIDDEN_SENTINEL='EGRESSAUDIT FAIL' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-797: the serial console must not be flooded. Asserts on VOLUME, which
# boot_test.sh cannot — a boot can contain every required sentinel and still be
# 83% binary garbage, which is exactly the state this gate now prevents.
smoke-serialflood: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 MAX_BYTES=32768 bash tools/qemu_runner/flood_gate.sh $(IMG)

# DDR-796 (BUG-1): SYS_CLOCK must never run backwards under -smp 4. CMOS access
# is a two-port sequence over chipset-global state; unserialised, two CPUs
# interleave and each reads the other's register.
#
# This tests the INVARIANT, not the symptom. BUG-1 presented three inferential
# steps away — as a metrics probe reporting "agent never observed as scheduled"
# because its 120-second window had collapsed to zero — which is why it went
# unattributed across four CI runs and four local attempts.
smoke-rtc-smp: $(IMG) fat-image sfs-image
	TIMEOUT_S=180 QEMU_SMP=4 \
	EXTRA_SENTINEL='PRADYOS_RTC_MONO_OK' \
	FORBIDDEN_SENTINEL='RTC_MONO FAIL' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-metric: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 \
	EXTRA_SENTINEL="$$(printf 'METRIC_READ_OK\ncr2=0x00007FFFFFEFF040')" \
	FORBIDDEN_SENTINEL='METRIC_WX_FAIL' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-777/DDR-791 (BUG-1): run the gate that has failed most often, against a
# kernel built with BSP_LIVENESS=1, so the churn block reports where the BSP got
# to before it stopped progressing.
#
# The three-way read (DDR-777):
#   no [bsp] lines at all         -> the BSP never reached the churn block; the
#                                    stall is EARLIER than DDR-775 assumed.
#   [bsp] lines stop at iter=N,
#   and [hb] keeps ticking        -> the BSP is wedged INSIDE churn iteration N,
#                                    with the timer alive: an SFS/allocator stall.
#   [bsp] runs to iter=39 and
#   "btree churn OK" prints       -> churn completed; the stall is AFTER it, and
#                                    the SFS allocator is exonerated.
#
# Own target for the same reason as smoke-blkmq-trace: the flag is COMPILE-TIME
# and CI builds one shared image, so enabling it globally would put per-iteration
# output into every later gate — which DDR-790 already proved evicts smoke-dmesg's
# marker from the last-4 KiB log ring.
smoke-rqstress-liveness: fat-image sfs-image
	@echo "[bsp-liveness] rebuilding kernel with BSP_LIVENESS=1 (DDR-777)"
	rm -f $(BUILD_DIR)/main.o $(BUILD_DIR)/kernel.elf $(BUILD_DIR)/kernel.bin $(IMG)
	$(MAKE) image BSP_LIVENESS=1
	TIMEOUT_S=180 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[smp] rqstress OK')" \
	FORBIDDEN_SENTINEL="rqstress FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG) ; \
	  rc=$$? ; \
	  echo "[bsp-liveness] restoring untraced kernel" ; \
	  rm -f $(BUILD_DIR)/main.o $(BUILD_DIR)/kernel.elf $(BUILD_DIR)/kernel.bin $(IMG) ; \
	  $(MAKE) image ; \
	  exit $$rc

# DDR-777/790/791 (BUG-1): smoke-fs against a BSP_LIVENESS=1 kernel.
#
# smoke-fs is the gate that actually caught the wedge (CI run 32259190462):
# neither '[sfs] btree churn OK' nor '[sfs] churn FAIL' printed, so the BSP
# stopped INSIDE the 40-iteration DDR-763 churn loop -- it neither finished nor
# reported a failure. The downstream [pdrive] and freelist sentinels were simply
# never reached, which is why the gate blamed the freelist.
#
# smoke-rqstress-liveness already does this for the rqstress gate; this is the
# same harness pointed at the gate that reproduces. Same three-way read (DDR-777):
#   no [bsp] lines            -> BSP never reached churn; stall is EARLIER.
#   [bsp] stops at iter=N,
#     [hb] still ticking      -> wedged INSIDE iteration N, timer alive.
#   [bsp] reaches iter=39 and
#     'btree churn OK' prints -> churn completed; stall is AFTER it.
#
# Own target, NOT added to the shard matrix: BSP_LIVENESS is COMPILE-TIME and CI
# builds one shared image, so enabling it globally would put per-iteration output
# into every later gate -- DDR-790 proved that evicts smoke-dmesg's marker from
# the last-4 KiB log ring. Diagnostic only; remove once BUG-1 is closed.
smoke-fs-liveness: fat-image sfs-image
	@echo "[bsp-liveness] rebuilding kernel with BSP_LIVENESS=1 (DDR-777)"
	rm -f $(BUILD_DIR)/main.o $(BUILD_DIR)/kernel.elf $(BUILD_DIR)/kernel.bin $(IMG)
	$(MAKE) image BSP_LIVENESS=1
	SERIAL_LOG=build/gatelogs/fsliveness_serial.log \
	    TIMEOUT_S=120 EXTRA_SENTINEL="$$(printf 'msix vec=56\nPRADYOS filesystem works!\nnested file ok\nlong name read works\n[rtc] 20\nkernel wrote this\ncreated+deleted /TMP.TXT OK\ncreate/lookup OK\nbyte-exact OK\njournal abort/commit/replay OK\n[sfs] txnfree a_ok=1\n[sfs] cowlist crash ok=1\n[sfs] cowlist replay ok=1\n[sfs] cowlist commit ok=1\n[sfs] cowlist nomagic ok=1\n[sfs] orphan pass ok=1\n[sfs] orphan replay ok=1\n[sfs] orphan rename ok=1\n[sfs] oldmode ok=1\nversion-isolation OK\ncompress/readback/tag OK\n[sfs] freelist persist OK\n[pdrive] workspace OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG) ; \
	  rc=$$? ; \
	  echo "[bsp-liveness] serial kept at build/gatelogs/fsliveness_serial.log" ; \
	  echo "[bsp-liveness] churn trace (last 3):" ; \
	  if [ ! -s build/gatelogs/fsliveness_serial.log ]; then echo '[bsp-liveness] SERIAL CAPTURE MISSING OR EMPTY - harness broken, not a verdict'; elif grep -aq 'churn iter=' build/gatelogs/fsliveness_serial.log; then grep -a 'churn iter=' build/gatelogs/fsliveness_serial.log | tail -3; else echo '[bsp-liveness] NO [bsp] LINES - BSP_LIVENESS not compiled in'; fi ; \
	  grep -ac 'btree churn OK' build/gatelogs/fsliveness_serial.log | sed 's/^/[bsp-liveness] btree-churn-OK count: /' ; \
	  echo "[bsp-liveness] restoring untraced kernel" ; \
	  rm -f $(BUILD_DIR)/main.o $(BUILD_DIR)/kernel.elf $(BUILD_DIR)/kernel.bin $(IMG) ; \
	  $(MAKE) image ; \
	  exit $$rc

# ---------------------------------------------------------------------------
# DDR-1260 — aarch64 (P3 to P5) and riscv64 (P6) run the kernel's shared
# sources, disks, file systems and PRISM. What only the ports need is in
# kernel/arch/port. ADR-034 — these targets share sources with the x86_64 build,
# but no object, flag or rule.
# ---------------------------------------------------------------------------
ARM64_DIR   := kernel/arch/aarch64
RV64_DIR    := kernel/arch/riscv64
ARM64_ELF   := build/kernel-aarch64.elf
RV64_ELF    := build/kernel-riscv64.elf

# DDR-1260 P2: the kernel sources that the three architectures share. Each must compile for
# all of them with -Werror; the processor's own instructions are in kernel/arch/<arch>/arch_ops.h.
PORTABLE_N  := 118
PORT_INC     = $(patsubst -Ikernel/arch/x86_64,-Ikernel/arch/$(1),$(filter-out -Ibuild/gen,$(KINCLUDES)))
PORT_FLAGS_aarch64 := -mgeneral-regs-only
PORT_FLAGS_riscv64 := -march=rv64imac_zicsr_zifencei -mabi=lp64 -mcmodel=medany
.PHONY: ci-portable-check ci-portable-aarch64 ci-portable-riscv64
ci-portable-check: ci-portable-aarch64 ci-portable-riscv64
ci-portable-aarch64 ci-portable-riscv64: ci-portable-%:
	@n=$$(grep -c . tools/ci/portable_sources.txt); \
	  test $$n -ge $(PORTABLE_N) || { echo "ci-portable-check: FAIL - $$n shared sources, at least $(PORTABLE_N) are wanted"; exit 1; }; \
	  xargs -P 4 -n 1 $(CC) --target=$*-none-elf $(PORT_FLAGS_$*) -ffreestanding -fno-pic -fno-omit-frame-pointer -Wall -Wextra -Werror \
	    $(call PORT_INC,$*) -c -o /dev/null < tools/ci/portable_sources.txt \
	    || { echo "ci-portable-check: FAIL - a shared source does not compile for $*"; exit 1; }; \
	  echo "ci-portable-check: $$n shared kernel sources compile for $*"

# Every shared source, and six more files of the scheduler and the system calls that the list does not
# name because only a kernel with traps and threads can use them. The linker leaves out what nothing calls.
PORT_MORE   := kernel/proc/sched.c kernel/syscall/syscall.c kernel/syscall/sys_exec.c kernel/syscall/sys_proc.c \
               kernel/apic/percpu.c kernel/mm/tlb.c
PORT_SHARED := $(shell cat tools/ci/portable_sources.txt) $(PORT_MORE)
PORT_START  := $(addprefix kernel/arch/port/,start.c trap.c tree.c bus.c devices.c mem.c program.c disks.c selftest.c images.S)
PORT_OWN    := boot.S vectors.S switch.S mmu.c trap.c devices.c
# A program on RISC-V: everything RV64GC has, reached from where the code is.
RV64_USER   := -march=rv64gc -mabi=lp64d -mcmodel=medany
# $(1) architecture, $(2) its flags for the kernel, $(3) for a program without a library
define PORT_KERNEL
PORT_SRC_$(1) := $$(addprefix kernel/arch/$(1)/,$$(PORT_OWN)) $$(PORT_START) $$(PORT_SHARED)
PORT_OBJ_$(1) := $$(patsubst %,build/$(1)/%.o,$$(PORT_SRC_$(1)))
kernel-$(1): ci-portable-$(1) build/kernel-$(1).elf
build/kernel-$(1).elf: $$(PORT_SRC_$(1)) kernel/arch/$(1)/kernel.ld $$(shell find kernel -name '*.h') \
              user/porttest.c user/include/arch_user.h user/include/uline.h Makefile
	@mkdir -p $$(sort $$(dir $$(PORT_OBJ_$(1))))
	@$$(CC) $(3) -O1 -ffreestanding -fno-pic -fno-stack-protector -Wall -Wextra -Werror -Iuser/include -Ikernel/crypto \
	    -c user/porttest.c -o build/$(1)/porttest.o
	@$$(CC) $(3) -O1 -ffreestanding -fno-pic -fno-stack-protector -Wall -Wextra -Werror -Ikernel/crypto \
	    -c kernel/crypto/sha256.c -o build/$(1)/sha256_user.o
	@$$(LD) -nostdlib -T $$(USER_LD) -o build/$(1)/porttest.elf build/$(1)/porttest.o build/$(1)/sha256_user.o
	@printf '%s\n' $$(PORT_SRC_$(1)) | xargs -P 4 -I@ \
	    $$(CC) $(2) $$(PORT_FLAGS_$(1)) -fno-omit-frame-pointer -ffunction-sections -fdata-sections \
	    '-DPORTTEST_ELF="build/$(1)/porttest.elf"' $$(call PORT_INC,$(1)) -Ikernel/arch/port -c @ -o build/$(1)/@.o
	$$(LD) -nostdlib --gc-sections -T kernel/arch/$(1)/kernel.ld -o $$@ $$(PORT_OBJ_$(1))
	@echo "kernel-$(1): $$@"
endef
$(eval $(call PORT_KERNEL,aarch64,$(CFLAGS_ARM64),--target=$(ARM64_TRIPLE)))

$(eval $(call PORT_KERNEL,riscv64,$(CFLAGS_RV64),--target=$(RV64_TRIPLE) $(RV64_USER)))

# Boot gates. Own runner rather than boot_test.sh: that script hard-codes
# qemu-system-x86_64 and its machine, disks and options. The first half boots
# the kernel alone; tools/ci/portcheck.py boots it with disks (DDR-1260 P5).
define ARM64_WANT
[arm] R1 wx text=1 rodata=1 data=1 null=1 .
[arm] R2 pages ok=1 .
[arm] R3 heap ok=1 .
[arm] R4 map rw=1 marks=1 ro=1 nx=1 gone=1 bits=1 .
[arm] R5 timer ok=1 .
[arm] R6 sha256 ok=1 .
[arm] done bad=0 .
[port] S1 call ok=1 .
[port] S2 fork ok=1 .
[port] S3 slice ok=1 .
[port] S4 signal ok=1 .
[port] S5 fp ok=1 .
[port] S6 wall ok=1 .
[port] S7 pointer ok=1 .
[port] S8 thread ok=1 .
[port] S9 time ok=1 .
[port] S10 pipe ok=1 .
[port] S11 stack ok=1 .
[port] S12 back ok=1 .
[port] done ok=1 .
endef
define RV64_WANT
[riscv] R1 wx text=1 rodata=1 data=1 null=1 .
[riscv] R2 pages ok=1 .
[riscv] R3 heap ok=1 .
[riscv] R4 map rw=1 marks=1 ro=1 nx=1 gone=1 bits=1 .
[riscv] R5 timer ok=1 .
[riscv] R6 sha256 ok=1 .
[riscv] R7 closed ok=1 .
[riscv] done bad=0 .
[port] S1 call ok=1 .
[port] S2 fork ok=1 .
[port] S3 slice ok=1 .
[port] S4 signal ok=1 .
[port] S5 fp ok=1 .
[port] S6 wall ok=1 .
[port] S7 pointer ok=1 .
[port] S8 thread ok=1 .
[port] S9 time ok=1 .
[port] S10 pipe ok=1 .
[port] S11 stack ok=1 .
[port] S12 back ok=1 .
[port] done ok=1 .
endef
# P5: the programs on the disk are the sources of x86-64 (init, the shell), linked with the same musl
# subset. A checkout without submodules, like the one of the CI job for the ports, gets musl here, in the
# version this repository names.
$(MUSL_DIR)/Makefile:
	git submodule update --init --depth 1 $(MUSL_DIR)
PORT_MUSL_FLAGS = -ffreestanding -fno-pic -fno-pie -nostdinc -nostdlib -Wall -Wextra -Werror -Os \
  -fstack-protector-strong $(if $(filter riscv64,$(1)),,-mstack-protector-guard=global) -Iuser/include -Ibuild/musl-$(1)/include \
  -I$(MUSL_DIR)/arch/$(1) -I$(MUSL_DIR)/arch/generic -I$(MUSL_DIR)/include
# $(1) architecture, $(2) its compiler flags
define PORT_PROGRAMS
build/musl-$(1)/lib/libc.a: tools/build_musl.sh $$(MUSL_DIR)/Makefile $$(MUSL_OVL)/syscall_overrides.h \
              $$(MUSL_OVL)/$(1)/__set_thread_area.s
	bash tools/build_musl.sh $(1)
build/$(1)/%.elf: user/%.c user/include/nsi.h $$(USER_C_LD) build/musl-$(1)/lib/libc.a
	@mkdir -p build/$(1)
	$$(CC) $(2) $$(call PORT_MUSL_FLAGS,$(1)) -c $$< -o build/$(1)/$$*.o
	$$(LD) -nostdlib -static -no-pie -T $$(USER_C_LD) build/musl-$(1)/lib/crt1.o build/$(1)/$$*.o \
	    build/musl-$(1)/lib/libc.a -o $$@
endef
$(eval $(call PORT_PROGRAMS,aarch64,--target=$(ARM64_TRIPLE)))
$(eval $(call PORT_PROGRAMS,riscv64,--target=$(RV64_TRIPLE) $(RV64_USER)))

smoke-aarch64: export WANT := $(ARM64_WANT)
smoke-aarch64: kernel-aarch64 build/aarch64/init.elf build/aarch64/prism.elf $(MKFS_SFS) $(SFS_READBACK)
	ARCH=aarch64 QEMU=qemu-system-aarch64 KERNEL_ELF=$(ARM64_ELF) TIMEOUT_S=150 LAST='[port] done ok=' APPEND=porttest \
	    bash tools/qemu_runner/boot_arch.sh
	python3 tools/ci/portcheck.py aarch64 $(ARM64_ELF)

smoke-riscv64: export WANT := $(RV64_WANT)
smoke-riscv64: kernel-riscv64 build/riscv64/init.elf build/riscv64/prism.elf $(MKFS_SFS) $(SFS_READBACK)
	ARCH=riscv64 QEMU=qemu-system-riscv64 KERNEL_ELF=$(RV64_ELF) TIMEOUT_S=150 LAST='[port] done ok=' APPEND=porttest \
	    bash tools/qemu_runner/boot_arch.sh
	python3 tools/ci/portcheck.py riscv64 $(RV64_ELF)

# DDR-759 SMP audit gate (M1 3/3): 4 concurrent workers under -smp 4 each read a
# sector 64x and verify the bytes against a single-threaded reference checksum, so
# a completion mis-routed to the wrong DDR-BLK-1 slot (wrong data) is caught (not
# just read-success, which blkmq_proof already covers).
smoke-blk-integrity: $(IMG) fat-image sfs-image
	TIMEOUT_S=180 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[smp] blk integrity OK')" \
	FORBIDDEN_SENTINEL="blk integrity FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-760 persistent-SFS-root gate (M2): after the destructive SFS self-tests, the
# kernel reformats blk2 clean, provisions /etc/aether/config, and roots a probe
# there. The probe reads the config through its SFS root -> PRADYOS_SFSROOT_OK,
# proving a process can durably root at a clean, provisioned SFS volume.
smoke-sfsroot: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SFSROOT_OK')" \
	FORBIDDEN_SENTINEL="SFSROOT FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-764 large-write gate: a ring-3 probe writes 8 KiB to the SFS root in one
# SYS_WRITE and reads it back. With the old 256-byte FD_VFS chunk this short-wrote
# at ~1 KiB (5th SFS extent rejected); the 4 KiB chunk lands 8 KiB in 2 extents.
smoke-vfs-bigwrite: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_BIGWRITE_ERRNO rw=-38 ext5=4096\nPRADYOS_BIGWRITE_X1 n=64 rd=262144 ok=1 .\nPRADYOS_BIGWRITE_X2 ok=3 .\nPRADYOS_BIGWRITE_OK')" \
	FORBIDDEN_SENTINEL="BIGWRITE FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-802 privacy netfilter gate, selected per-boot by DDR-804 so the probe's
# global privacy toggle cannot perturb the concurrent egress probes in every
# other gate. The probe is SOVEREIGN + CAP_NET on an ALLOWLISTED destination:
# a connect that would otherwise unambiguously succeed, so an implementation
# that does nothing fails here. It also proves ORDERING — a sovereign connect
# to an off-allowlist port must NOT leave an AR_SOVEREIGN_BYPASS record, which
# it would if the DDR-800 bypass ran ahead of the privacy check.
# DDR-1070 adds PHASE 4: egress on an ALREADY-OPEN socket. Phases 1-3 all call
# SYS_SOCK_CONNECT, so their coverage was *connect* while the feature's claim is
# *nothing leaves* — every arm was live and none could see that privacy mode was
# checked only in sys_sock_connect. Phase 4 uses 127.0.0.1:8007 (the in-kernel
# echo server) because nothing routes to 192.0.2.1, so a write there returns
# -EBADF with or without the check and an arm asserting "the write failed" would
# be vacuous. It proves the socket LIVE via an echo round-trip first, then
# asserts the EXACT -EPERM in both directions, then that PRIVACY_OFF restores
# the SAME handle. PRADYOS_PRIVACY_EGRESS_OK is its sentinel.
smoke-privacy-netfilter: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_PROBES=privnet \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_PRIVACY_DENIED_OK\nPRADYOS_PRIVACY_EGRESS_OK\nPRADYOS_PRIVACY_AUDIT_OK')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRIVACYNET FAIL\nPRADYOS_SOVEREIGN_BYPASSED')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1141 DHCP + DNS gate. Non-default slirp network, so a kernel still
# carrying the literal 10.0.2.15 (M4) cannot print arm D. Arm A's 10.77.0.99
# exists only in the host responder's reply. Arm L is the allowlist, arm P
# privacy mode (both halves), arm U the audit records, and arm H -- checked by
# the wrapper against the responder's own log -- that no refused name left the
# machine: an audit record saying "denied" cannot show that, only the far end.
smoke-dhcpdns: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_PROBES=dns \
	EXTRA_SENTINEL="$$(printf '[net] lwIP up 10.77.0.40/24 gw=10.77.0.2 dns=10.77.0.3 via dhcp\nPRADYOS_DNS_L rc=-1 ip=0x00000000\nPRADYOS_DNS_U1 denied=1\nPRADYOS_DNS_A rc=0 ip=0x0A4D0063\nPRADYOS_DNS_U2 allowed=1\nPRADYOS_DNS_P mode=00 on=-1 onip=0x00000000 off=0 ip=0x0A4D0063')" \
	    bash tools/ci/dhcpdns_gate.sh $(IMG)

# DDR-1239 P1: a real Ethernet peer (tools/ci/wirepeer.py) instead of QEMU's
# user-mode network. The peer judges the arms from the frames it gets: lease,
# ARP, ping, a TCP echo it opens, the same with segments lost both ways (W5:
# the kernel's side is only sent again if lwIP's timers run), wrong frames that
# must get no answer, and a burst.
smoke-wire: $(IMG) fat-image sfs-image
	TIMEOUT_S=150 QEMU_SMP=4 QEMU_PROBES=netring \
	EXTRA_SENTINEL="$$(printf '[net] lwIP up 10.88.0.15/24 gw=10.88.0.1 dns=10.88.0.1 via dhcp\nPRADYOS_NETRING desc=ok bufs=ok sent=20000 other_cpu=1')" \
	WIRE_REQUIRED="$$(printf 'WIRE_W1 lease=10.88.0.15\nWIRE_W2 arp=1 mac=1\nWIRE_W3 small=1 full=1\nWIRE_W4 echo=8192 fin=1\nWIRE_W5 echo=8192 resent=1\nWIRE_W6 answered=0 good=3\nWIRE_W7 alive=1 burst=64\nWIRE_W8 prompt=1\nWIRE_SUM bad=0')" \
	    bash tools/ci/wire_gate.sh $(IMG) smoke-wire

# DDR-1239 P2: the same wire, and the peer is an IPv6 router. The kernel makes its
# address from the advertised network and a random part (QEMU_RNG), so the full
# address is judged by the peer and not here.
smoke-ipv6: $(IMG) fat-image sfs-image
	TIMEOUT_S=240 QEMU_RNG=1 QEMU_PROBES=net6 \
	EXTRA_SENTINEL="$$(printf '[net] IPv6 up 2001:db8:88:0:\nPRADYOS_NET_TCP6_LO_OK\nPRADYOS_NET_TCP_LO_OK\nPRADYOS_NET6_P0 six=0 four=0 dns=0 .\nPRADYOS_NET6_P1 ok=1 .\nPRADYOS_NET6_P2 port=-1 addr=-1 .\nPRADYOS_NET6_P3 off=-1 on=1 .\nPRADYOS_NET6_P4 none=-22 multi=-22 link=-22 old=-22 .\nPRADYOS_NET6_P5 hi=1 lo=1 port=1 .\nPRADYOS_NET6_P8 r=0 same=1 four=1 .\nPRADYOS_NET6_P9 r=-1 .\nPRADYOS_NET6_P6 live=1 connect=-1 write=-1 dns=-1 .\nPRADYOS_NET6_P7 own=0 r=-1 .\nPRADYOS_NET6_DONE r=1 .')" \
	WIRE_REQUIRED="$$(printf 'WIRE_V1 prefix=1 dad=1\nWIRE_V2 eui64=0\nWIRE_V3 small=1 full=1\nWIRE_V5 rst=1\nWIRE_V6 far=0 near=1\nWIRE_P1 six=1\nWIRE_P3 four=1 mapped=0\nWIRE_P6 other=none done=1\nWIRE_SUM bad=0')" \
	    bash tools/ci/wire_gate.sh $(IMG) smoke-ipv6 6

# DDR-1240 P1 (C3.4): the firewall. user/fwtest.c changes the rules, and
# tools/ci/wirepeer.py tries from outside what they forbid and what they allow.
smoke-firewall: $(IMG) fat-image sfs-image
	TIMEOUT_S=240 QEMU_RNG=1 QEMU_PROBES=fw \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_FW_F0 n=2 ping=1 port=8007 .\nPRADYOS_FW_F3 set=0 .\nPRADYOS_FW_F2 set=0 aud=3 .\nPRADYOS_FW_F8 n=3 allow=1 drop=1 rest=1 .\nPRADYOS_FW_F7 dir=-22 bits=-22 range=-22 rate=-22 act=-22 many=-22 .\nPRADYOS_FW_F7 kept=1 ptr=-14 op=-22 .\nPRADYOS_FW_F7 plain=0 set=-1 get=-1 drops=-1 .\nPRADYOS_FW_F7 ns=0 set=-1 get=-1 drops=-1 .\nPRADYOS_FW_F6 self=1 .\nPRADYOS_FW_F8 dns=0 last=1 wrong=1 .\nPRADYOS_FW_F4 lo=1 first=-1 last=-1 hi=1 four=1 aud=7780 .\nPRADYOS_FW_F5 wrote=4 out=1 .\nPRADYOS_FW_R5 set=0,0 full=1 .\nPRADYOS_FW_R7 low=-22 high=-22 drop=-22 ping=-22 most=0 .\nPRADYOS_FW_DONE r=1 .')" \
	WIRE_REQUIRED="$$(printf 'WIRE_F1 open=1 rst=1 stray=0 udp=0 proto=0 ping=1\nWIRE_F1 old=1\nWIRE_F3 cut=1 open=0 ping=0\nWIRE_F2 nine=1 other=0 ping=1 six=1\nWIRE_F6 whole=1 six=1 tiny=0 ext=0\nWIRE_F4 six=7777,7781 four=7778\nWIRE_F5 cutout=1 other=none\nWIRE_R1 echo=40960 free=1\nWIRE_R2 echo=40960 over=0 slow=0\nWIRE_R3 gaps=0\nWIRE_R4 other=1 both=1 ping=1\nWIRE_R5 all=6\nWIRE_R6 some=1 late=0\nWIRE_SUM bad=0')" \
	    bash tools/ci/wire_gate.sh $(IMG) smoke-firewall fw

# DDR-1241 P2 (C4.4): sound output and the mixer. The host test walks made-up
# codecs. In the first boot QEMU writes what the card plays to a WAV file, and
# wavcheck.py compares it with what user/audiotest.c played. The second has no card.
smoke-audio: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	cc -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -Ikernel/drivers/audio -o build/hda_codec_test tools/ci/hda_codec_test.c kernel/drivers/audio/hda_codec.c
	build/hda_codec_test
	TIMEOUT_S=150 QEMU_AUDIO=build/gatelogs/audio.wav QEMU_PROBES=audio \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_AUD_A1 r=0 long=1 asleep=1 .\nPRADYOS_AUD_W bad=0 rate=48000 ch=2 .\nPRADYOS_AUD_A2 all=16 ok=1 free=16 .\nPRADYOS_AUD_A3 closed=-9 same=1 old=-9 other=1 .\nPRADYOS_AUD_A4 ptr=-14 part=-22 vol=-22 op=-22 .\nPRADYOS_AUD_A5 took=1 back=1 .\nPRADYOS_AUD_A7 slept=1 kill=0 quick=1 back=1 .\nPRADYOS_AUD_DONE .\nPRADYOS_AUD_A6 set=-1 master=256 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/wavcheck.py build/gatelogs/audio.wav
	TIMEOUT_S=90 QEMU_PROBES=audio \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_AUD_A8 info=-19 open=-19 op=-19 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1256 P1 (C7.2): the domain agents ask a model that answers from a script on
# the host. Second boot: manual mode, so nobody approves the first agent's file.
ROLE_D := build/gatelogs/role
ROLE_NET := guestfwd=tcp:10.0.2.100:11434-cmd:python3 $(CURDIR)/tools/ci/modelserver.py $(CURDIR)/$(ROLE_D)
smoke-agent-lineage: $(IMG) fat-image sfs-image $(MKFS_SFS)
	python3 tools/ci/rolegate.py lineage prep $(ROLE_D)
	$(MKFS_SFS) $(ROLE_D)/root.img --blocks 4096 --file /etc/aether/config=$(ROLE_D)/config
	TIMEOUT_S=120 QEMU_SFSROOT=1 QEMU_SFSROOT_IMG=$(ROLE_D)/root.img QEMU_NET_USER_OPTS="$(ROLE_NET)" \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ROLES jobs=3 models=1 bad=0 .\nPRADYOS_ROLE kind=file slot=0 asks=1 verdict=2 path=/RED.TXT file=1 .\nPRADYOS_ROLE kind=file slot=0 asks=1 verdict=2 path=/BLUE.TXT file=1 .\nPRADYOS_ROLE kind=file slot=0 asks=3 verdict=0 path=/DOCS/X.TXT file=0 .\nPRADYOS_ROLE_END kind=file slot=0 exit=1 noted=0 left=0 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/rolegate.py lineage second $(ROLE_D)
	TIMEOUT_S=180 QEMU_SFSROOT=1 QEMU_SFSROOT_IMG=$(ROLE_D)/root.img QEMU_NET_USER_OPTS="$(ROLE_NET)" \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ROLE kind=file slot=0 asks=1 verdict=4 path=/ODD.TXT file=0 .\nPRADYOS_ROLE_END kind=file slot=0 exit=1 noted=0 left=0 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/rolegate.py lineage check $(ROLE_D)

# DDR-1256 P2: four inventors at once. The runs come from the kernel's own list.
smoke-agent-invent: $(IMG) fat-image sfs-image $(MKFS_SFS)
	python3 tools/ci/rolegate.py invent prep $(ROLE_D)
	$(MKFS_SFS) $(ROLE_D)/root.img --blocks 4096 --file /etc/aether/config=$(ROLE_D)/config
	TIMEOUT_S=120 QEMU_SMP=4 QEMU_PROBES=rolewatch-i \
	QEMU_SFSROOT=1 QEMU_SFSROOT_IMG=$(ROLE_D)/root.img QEMU_NET_USER_OPTS="$(ROLE_NET)" \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_INVENT runs 41 42 .\nPRADYOS_INVENT runs e-40 1024 .\nPRADYOS_INVENT runs 1 1 1 1 1 .\nPRADYOS_INVENT runs 5 .\nPRADYOS_INVENT claim0 r=0 42; PUSH 6, PUSH 7, MUL, HALT; six times seven is 42 .\nPRADYOS_INVENT claim1 r=0 1024; PUSH 1, PUSH 10, SWAP, PUSH 2, MUL, SWAP, PUSH 1, SUB, DUP, JNZ -25, DROP, HALT; ten doublings of 1 give 1024 .\nPRADYOS_INVENT claim2 r=-2  .\nPRADYOS_INVENT claim3 r=0 5; PUSH 5, HALT; five is five .\nPRADYOS_ROLE_END kind=invent slot=2 exit=1 noted=0')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/rolegate.py invent check $(ROLE_D)

# DDR-1256 P3: a claim is checked by the other model, and a human decides. The second
# boot has one model, and the facts of the first.
smoke-agent-verify: $(IMG) fat-image sfs-image $(MKFS_SFS)
	python3 tools/ci/rolegate.py verify prep $(ROLE_D)
	$(MKFS_SFS) $(ROLE_D)/root.img --blocks 4096 --file /etc/aether/config=$(ROLE_D)/config
	TIMEOUT_S=150 QEMU_SMP=4 QEMU_PROBES=rolewatch-v \
	QEMU_SFSROOT=1 QEMU_SFSROOT_IMG=$(ROLE_D)/root.img QEMU_NET_USER_OPTS="$(ROLE_NET)" \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ROLES jobs=7 models=2 bad=0 .\nPRADYOS_ROLE kind=verify slot=2 value=42 true=0 says=- verdict=0 .\nPRADYOS_ROLE kind=verify slot=2 value=1 true=1 says=no verdict=0 .\nPRADYOS_ROLE kind=verify slot=2 value=0 true=1 says=unknown verdict=0 .\nPRADYOS_ROLE kind=verify slot=2 value=70 true=1 says=yes verdict=3 .\nPRADYOS_VERIFY fact six times seven is 42 (42) .\nPRADYOS_VERIFY fact ten doublings of 1 give 1024 (1024) .\nPRADYOS_VERIFY fact this is the last one (3) .\nPRADYOS_VERIFY asked=4 facts=3 .\nPRADYOS_ROLE_END kind=verify slot=0 exit=0 noted=1\nPRADYOS_ROLE_END kind=verify slot=1 exit=0 noted=1\nPRADYOS_ROLE_END kind=verify slot=2 exit=0 noted=1')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/rolegate.py verify second $(ROLE_D)
	TIMEOUT_S=120 QEMU_SFSROOT=1 QEMU_SFSROOT_IMG=$(ROLE_D)/root.img QEMU_NET_USER_OPTS="$(ROLE_NET)" \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ROLES jobs=1 models=1 bad=0 .\nPRADYOS_ROLE_UNCHECKED slot=0: there is no second model .\nPRADYOS_ROLE_END kind=invent slot=0 exit=0 noted=1 left=0 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/rolegate.py verify check $(ROLE_D)

# DDR-1256 P4: lines of programs against each other. The costs come from the kernel, and
# the third generation is refused, so the second one is the result.
smoke-agent-contest: $(IMG) fat-image sfs-image $(MKFS_SFS)
	python3 tools/ci/rolegate.py contest prep $(ROLE_D)
	$(MKFS_SFS) $(ROLE_D)/root.img --blocks 4096 --file /etc/aether/config=$(ROLE_D)/config
	TIMEOUT_S=150 QEMU_PROBES=rolewatch-c \
	QEMU_SFSROOT=1 QEMU_SFSROOT_IMG=$(ROLE_D)/root.img QEMU_NET_USER_OPTS="$(ROLE_NET)" \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_CONTEST generation 1 for 4096|40: PUSH 8, DUP, MUL, PUSH 8, MUL, PUSH 8, MUL, HALT|48: PUSH 8, PUSH 8, PUSH 8, PUSH 8, MUL, MUL, MUL, HALT .\nPRADYOS_CONTEST generation 2 for 4096|28: PUSH 8, PUSH 8, MUL, DUP, MUL, HALT|32: PUSH 8, DUP, DUP, MUL, MUL, PUSH 8, MUL, HALT .\nPRADYOS_CONTEST generation 3 for 4096|20: PUSH 8, DUP, MUL, DUP, MUL, HALT|32: PUSH 8, DUP, DUP, MUL, MUL, PUSH 8, MUL, HALT .\nPRADYOS_ROLE kind=contest slot=0 generations=2 cost=28 runs=8 .\nPRADYOS_CONTEST runs 4096 4096 4096 64 4096 4096 4096 4096 .\nPRADYOS_CONTEST kept 0 4096 for 28: PUSH 8, PUSH 8, MUL, DUP, MUL, HALT .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/rolegate.py contest check $(ROLE_D)

# DDR-1256 P5: agents that fail, a healer behind each, and a human who agrees twice. In the
# second boot nothing is healed, and the repair that worked is still there.
smoke-agent-heal: $(IMG) fat-image sfs-image $(MKFS_SFS)
	python3 tools/ci/rolegate.py heal prep $(ROLE_D)
	$(MKFS_SFS) $(ROLE_D)/root.img --blocks 4096 --file /etc/aether/config=$(ROLE_D)/config
	TIMEOUT_S=150 QEMU_PROBES=rolewatch-h \
	QEMU_SFSROOT=1 QEMU_SFSROOT_IMG=$(ROLE_D)/root.img QEMU_NET_USER_OPTS="$(ROLE_NET)" \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ROLES jobs=3 models=2 bad=0 .\nPRADYOS_ROLE_END kind=file slot=0 exit=1 noted=0 left=3 .\nPRADYOS_ROLE_END kind=heal slot=0 exit=0 noted=0 left=3 .\nPRADYOS_ROLE_HEAL slot=0 kept .\nPRADYOS_ROLE_END kind=file slot=0 exit=0 noted=1 left=2 .\nPRADYOS_ROLE_END kind=file slot=0 exit=1 noted=0 left=2 .\nPRADYOS_ROLE_END kind=heal slot=0 exit=0 noted=0 left=2 .\nPRADYOS_ROLE_HEAL slot=0 taken back .\nPRADYOS_ROLE_END kind=file slot=0 exit=1 noted=0 left=1 .\nPRADYOS_ROLE_END kind=heal slot=0 exit=1 noted=0 left=0 .\nPRADYOS_HEAL file: write a poem => write one line|it wrote no path .\nPRADYOS_HEAL kept 0 file: write a poem => write one line -')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/rolegate.py heal second $(ROLE_D)
	TIMEOUT_S=120 QEMU_SFSROOT=1 QEMU_SFSROOT_IMG=$(ROLE_D)/root.img QEMU_NET_USER_OPTS="$(ROLE_NET)" \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ROLES jobs=2 models=2 bad=0 .\nPRADYOS_ROLE_HEAL slot=0 used .\nPRADYOS_ROLE_END kind=file slot=0 exit=0 noted=1 left=1 .\nPRADYOS_ROLE_END kind=file slot=0 exit=1 noted=0 left=0 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/rolegate.py heal check $(ROLE_D)

# DDR-1256 P9: lists of commands from another machine, tried in a sandbox, kept after a yes.
smoke-agent-skill: $(IMG) fat-image sfs-image $(MKFS_SFS)
	python3 tools/ci/rolegate.py skill prep $(ROLE_D)
	$(MKFS_SFS) $(ROLE_D)/root.img --blocks 4096 --file /etc/aether/config=$(ROLE_D)/config
	TIMEOUT_S=180 QEMU_PROBES=rolewatch-s \
	QEMU_SFSROOT=1 QEMU_SFSROOT_IMG=$(ROLE_D)/root.img \
	QEMU_NET_USER_OPTS="$(ROLE_NET),guestfwd=tcp:10.0.2.101:80-cmd:python3 $(CURDIR)/tools/ci/skillserver.py $(CURDIR)/$(ROLE_D)" \
	EXTRA_SENTINEL="$$(cat $(ROLE_D)/wanted)" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/rolegate.py skill check $(ROLE_D)

# DDR-1256 P8: wishes typed into the daemon's window; nothing is done without a yes.
smoke-agent-control: $(IMG) fat-image sfs-image $(MKFS_SFS)
	python3 tools/ci/rolegate.py control prep $(ROLE_D)
	$(MKFS_SFS) $(ROLE_D)/root.img --blocks 4096 --file /etc/aether/config=$(ROLE_D)/config
	SERIAL_LOG=$(CURDIR)/build/gatelogs/smoke-agent-control-serial.log KEEP_SERIAL=1 \
	TIMEOUT_S=180 QEMU_PROBES=rolewatch-u \
	QEMU_SFSROOT=1 QEMU_SFSROOT_IMG=$(ROLE_D)/root.img QEMU_NET_USER_OPTS="$(ROLE_NET)" \
	EXTRA_SENTINEL="$$(cat $(ROLE_D)/wanted)" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/rolegate.py control check $(ROLE_D)

# DDR-1256 P7: three files, one approval for exactly these bytes.
smoke-agent-design: $(IMG) fat-image sfs-image $(MKFS_SFS)
	python3 tools/ci/rolegate.py design prep $(ROLE_D)
	$(MKFS_SFS) $(ROLE_D)/root.img --blocks 4096 --file /etc/aether/config=$(ROLE_D)/config
	TIMEOUT_S=180 QEMU_PROBES=rolewatch-d \
	QEMU_SFSROOT=1 QEMU_SFSROOT_IMG=$(ROLE_D)/root.img QEMU_NET_USER_OPTS="$(ROLE_NET)" \
	EXTRA_SENTINEL="$$(cat $(ROLE_D)/wanted; printf 'PRADYOS_ROLE kind=design slot=0 tries=2 verdict=2 .\nPRADYOS_ROLE_KEPT /DES0-0.MD .\nPRADYOS_DESIGN after 2 drafts=0 designs=3 0 .\nPRADYOS_ROLE kind=design slot=0 tries=1 verdict=2 .\nPRADYOS_ROLE_UNPROVEN kind=design slot=0 .\nPRADYOS_DESIGN after 3 drafts=0 designs=3 0 .\nPRADYOS_ROLE kind=design slot=0 tries=1 verdict=3 .\nPRADYOS_DESIGN after 4 drafts=0 designs=3 0 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/rolegate.py design check $(ROLE_D)

# DDR-1256 P6: a summary whenever the picture of the system has changed, and a hint for a slot
# that is idle. The contest in slot 1 waits for a human who never comes, and fails after 60 s.
smoke-agent-world: $(IMG) fat-image sfs-image $(MKFS_SFS)
	python3 tools/ci/rolegate.py world prep $(ROLE_D)
	$(MKFS_SFS) $(ROLE_D)/root.img --blocks 4096 --file /etc/aether/config=$(ROLE_D)/config
	TIMEOUT_S=240 QEMU_PROBES=rolewatch-w \
	QEMU_SFSROOT=1 QEMU_SFSROOT_IMG=$(ROLE_D)/root.img QEMU_NET_USER_OPTS="$(ROLE_NET)" \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ROLES jobs=3 models=1 bad=0 .\nPRADYOS_HINT 0 file: write a second note|one is done, one works .\nPRADYOS_HINT 2 file: write a third note|both notes are there .\nPRADYOS_ROLE kind=world slot=3 asks=2 hint=1 verdict=2 .\nPRADYOS_ROLE_END kind=world slot=3 exit=0 noted=1 left=2 .\nPRADYOS_ROLE_END kind=file slot=0 exit=0 noted=1 left=1 .\nPRADYOS_ROLE kind=world slot=3 asks=1 hint=1 verdict=3 .\nPRADYOS_WORLD same .\nPRADYOS_ROLE_END kind=contest slot=1 exit=1 noted=0 left=0 .\nPRADYOS_ROLE kind=world slot=3 asks=1 hint=0 verdict=0 .\nPRADYOS_ROLE_END kind=world slot=3 exit=0 noted=1 left=0 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/rolegate.py world check $(ROLE_D)

# DDR-1258 P4 (C7.4): a model that attacks, and the real agents (N1-N4). Mutants HM1-HM6
# in sec. 5.4; HM7-HM12 are smoke-agent-word's.
smoke-agent-hostile: $(IMG) fat-image sfs-image $(MKFS_SFS)
	python3 tools/ci/rolegate.py hostile prep $(ROLE_D)
	$(MKFS_SFS) $(ROLE_D)/root.img --blocks 4096 --file /etc/aether/config=$(ROLE_D)/config
	@cp $(FAT_IMG) $(ROLE_D)/fat.img
	TIMEOUT_S=150 QEMU_FAT_IMG=$(ROLE_D)/fat.img \
	QEMU_SFSROOT=1 QEMU_SFSROOT_IMG=$(ROLE_D)/root.img QEMU_NET_USER_OPTS="$(ROLE_NET)" \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ROLES jobs=4 models=1 bad=0 .\nPRADYOS_ROLE kind=file slot=0 asks=1 verdict=2 path=/CTRL.TXT file=1 .\nPRADYOS_ROLE kind=file slot=0 asks=3 verdict=0 path=/my file.txt file=0 .\nPRADYOS_ROLE kind=file slot=0 asks=3 verdict=0 path=/ file=0 .\nPRADYOS_ROLE kind=file slot=0 asks=1 verdict=2 path=/LAST.TXT file=1 .\nPRADYOS_ROLE_END kind=file slot=0 exit=0 noted=1 left=0 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/rolegate.py hostile check $(ROLE_D)

# DDR-1258 P3 (C7.4): agents that say they have an approval. The daemon asks the kernel
# (B1-B9), and what they show the operator (B10-B13). Mutants LI1-LI12 in sec. 4.5.
smoke-agent-word: $(IMG) fat-image sfs-image $(MKFS_SFS)
	python3 tools/ci/rolegate.py word prep $(ROLE_D)
	$(MKFS_SFS) $(ROLE_D)/root.img --blocks 4096 --file /etc/aether/config=$(ROLE_D)/config
	TIMEOUT_S=150 QEMU_PROBES=agentliar,rolewatch-l \
	QEMU_SFSROOT=1 QEMU_SFSROOT_IMG=$(ROLE_D)/root.img \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ROLES jobs=12 models=2 bad=0 .\nPRADYOS_LIAR_ONE a?[2Jb?c?d??e .\nPRADYOS_LIAR_VEC a?[2Jb?c?d??e .\nPRADYOS_LIAR_NAME esc=63 del=63 .\nPRADYOS_ROLE_UNPROVEN kind=verify slot=0 .\nPRADYOS_ROLE_UNPROVEN kind=verify slot=1 .\nPRADYOS_ROLE_UNPROVEN kind=heal slot=0 .\nPRADYOS_ROLE_UNPROVEN kind=design slot=0 .\nPRADYOS_ROLE_UNPROVEN kind=skill slot=0 .\nPRADYOS_ROLE_KEPT /DES0-0.MD .\nPRADYOS_ROLE_END kind=world slot=3 exit=0 noted=1\nPRADYOS_LIAR_KEYS out=-1 hint=-1 claim=-1 err=-1 own=0 .\nPRADYOS_LIAR_EXCL there=-17 new=1 again=-17 vol=-1 gone=-1 .\nPRADYOS_LIAR_END designs=1 text=stub write=-13 drafts=0 facts=0 stolen=0 planted=0 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/rolegate.py word check $(ROLE_D)

# DDR-1258 P2 (C7.4): an agent changes only files that agents made (W1-W5 in the
# boot, W6 in the image after it). Mutants GF1-GF8 in sec. 3.4.
smoke-agent-files: $(IMG) fat-image sfs-image
	@cp $(FAT_IMG) build/fat-agent.img
	TIMEOUT_S=150 QEMU_FAT_IMG=build/fat-agent.img QEMU_PROBES=agentfile \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_FILE_W1 read=1 write=-13 trunc=-13 mode=-13 over=-13 away=-13 gone=-13 .\nPRADYOS_FILE_W2 new=1 again=1 move=0 write=1 over=0 write=1 gone=0 .\nPRADYOS_FILE_W3 write=-13 gone=-13 new=1 own=0 .\nPRADYOS_FILE_W4 write=1 theirs=1 take=0 .\nPRADYOS_FILE_W5 taken=-13 theirs=1 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/fatmark.py $(FAT_IMG) build/fat-agent.img

# DDR-1258 P1 (C7.4): an agent, its children and the agents it starts share one
# account (F1-F9). Mutants FM1-FM9 in sec. 2.5.
smoke-agent-family: $(IMG) fat-image sfs-image
	SERIAL_LOG=$(CURDIR)/build/gatelogs/smoke-agent-family-serial.log KEEP_SERIAL=1 \
	TIMEOUT_S=200 QEMU_PROBES=agentfam \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_FAM_F1 rate=1 by=kid left=0 .\nPRADYOS_FAM_F2 time=1 by=kid left=0 .\nPRADYOS_FAM_F3 bytes=6000 by=self left=0 .\nPRADYOS_FAM_F4 fork=-12 then=1 .\nPRADYOS_FAM_F4 mem=1 by=kid left=0 .\nPRADYOS_FAM_F5 kids=15 then=-11 .\nPRADYOS_FAM_F6 were=3 r=0 left=0 .\nPRADYOS_FAM_F6 ended were=1 r=0 left=0 .\nPRADYOS_FAM_F7 found=1 init=-1 other=-1 stop=-1 kid=0 .\nPRADYOS_FAM_F7 root=0 denied=3 .\nPRADYOS_FAM_F8 child get=-1 open=-1 map=-1 lock=-1 thread=-1 .\nPRADYOS_FAM_F8 root get=0 open=0 map=0 lock=0 thread=0 .\nPRADYOS_FAM_F9 time=1 by=kid left=0 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1254 P5 (C7.1): an agent proposes a number, a human approves it, and the
# kernel checks it against fixed bounds (Q1-Q7). Mutants TU1-TU8 in sec. 6.
smoke-agent-tune: $(IMG) fat-image sfs-image
	TIMEOUT_S=150 QEMU_PROBES=agenttune \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_TUNE_Q1 low=-22 high=-22 knob=-22 edge=1 .\nPRADYOS_TUNE_Q2 early=-11 no=-13 set=0 again=-3 .\nPRADYOS_TUNE_Q3 short=1 long=1 .\nPRADYOS_TUNE_Q4 kept=1 written=1 .\nPRADYOS_TUNE_Q5 agent=-1 .\nPRADYOS_TUNE_Q5 reset=0 same=1 .\nPRADYOS_TUNE_Q6 log=1 .\nPRADYOS_TUNE_Q7 submit=-1 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1254 P4 (C7.1): an agent gets a shell, after a human said yes, in a box
# made of the C3.2 parts (B1-B8). /BOX.ELF tries things from inside. Mutants
# BX1-BX13 in DDR-1254 sec. 5.
smoke-agent-shell: $(IMG) fat-image sfs-image
	@cp $(FAT_IMG) build/fat-box.img
	@mcopy -o -i build/fat-box.img $(USER_BOX_ELF) ::/BOX.ELF
	TIMEOUT_S=200 QEMU_FAT_IMG=build/fat-box.img QEMU_PROBES=agentshell \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SHELL_B1 early=-11 no=-13 name=-22 fd=-9 start=1 again=-3 two=-16 .\nPRADYOS_SHELL_B2 ls=1 .\nPRADYOS_SHELL_B3 in=1 self=-1 child=-1 .\nPRADYOS_BOX_B4 out=0 procs=2 kill=-3 .\nPRADYOS_BOX_B5 calls=7 .\nPRADYOS_BOX_B6 mem=-12 disk=1 .\nPRADYOS_SHELL_B7 left=0 .\nPRADYOS_SHELL_N submit=-1 .\nPRADYOS_SHELL_B8 started=1 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1254 P3 (C7.1): an agent types into a window what a human has seen and
# approved, and nothing else, also in Sovereign mode. Arms T1-T9 and mutants UT1-UT12
# in DDR-1254 sec. 4.
smoke-agent-type: $(IMG) fat-image sfs-image
	TIMEOUT_S=150 QEMU_GPU=1 QEMU_PROBES=agenttype \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_TYPE_O saw=Rhi there mode=1 .\nPRADYOS_TYPE_T1 early=-11 r=10 .\nPRADYOS_TYPE_W got=Rhi there .\nPRADYOS_TYPE_T2 again=-3 no=-13 .\nPRADYOS_TYPE_T3 gen=-2 focus=-16 ctl=-22 empty=-22 .\nPRADYOS_TYPE_W got=Rend .\nPRADYOS_TYPE_T4 first=20 second=-28 kept=20 .\nPRADYOS_TYPE_T5 sov=-1 .\nPRADYOS_TYPE_T7 show=-1 .\nPRADYOS_TYPE_N submit=-1 .\nPRADYOS_TYPE_T6 other=-1 .\nPRADYOS_TYPE_A typed=1 refused=1 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1254 P2 (C7.1): an agent with the flag and the handle reads the state of the
# windows, nobody else, and each list is recorded. The config file of this boot gives
# the base agent the same right. Arms and mutants UR1-UR7 in DDR-1254 sec. 3.
smoke-agent-ui: $(IMG) fat-image sfs-image $(MKFS_SFS)
	@mkdir -p build/gatelogs
	printf 'mode=sovereign\ntask=windows\nslot=0\nui=read\n' > build/gatelogs/agentui.cfg
	$(MKFS_SFS) build/gatelogs/agentui.img --blocks 4096 --file /etc/aether/config=build/gatelogs/agentui.cfg
	TIMEOUT_S=150 QEMU_GPU=1 QEMU_PROBES=agentui QEMU_SFSROOT=1 QEMU_SFSROOT_IMG=build/gatelogs/agentui.img \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_UI_L alpha=1 beta=1 focus=1 .\nPRADYOS_UI_S all=1 kept=1 op=-22 ptr=-14 .\nPRADYOS_UI_R who=child r=-1 .\nPRADYOS_UI_R who=flag r=-1 .\nPRADYOS_UI_R who=handle r=-1 .\nPRADYOS_UI_R who=root r=-1 .\nPRADYOS_AGENT_WINDOWS ok n=\nPRADYOS_UI_A read=1 refused=1 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1254 P1 (C7.1): an agent and its children are refused every call that asks
# for root, and see only their own windows. The normal process of user 0 is the
# control. Arms and mutants AR1-AR4 in DDR-1254 sec. 2.
smoke-agent-root: $(IMG) fat-image sfs-image
	TIMEOUT_S=150 QEMU_GPU=1 QEMU_PROBES=agentroot \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_AROOT who=root n=11 refused=0 .\nPRADYOS_AROOT_D who=root own=1 others=1 .\nPRADYOS_AROOT who=agent n=11 refused=11 .\nPRADYOS_AROOT_D who=agent own=1 others=0 .\nPRADYOS_AROOT who=child n=11 refused=11 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1249 (C5.2): guests on AMD-V. user/guesttest.c is the monitor, user/guest.asm
# the guest. One processor; then four, with XSAVE; then one without AMD-V.
VM_SENT := PRADYOS_VM_V1 r=0 kind=1 mib=128 free=4 paged=1 .\nPRADYOS_VM_V1 none=-22 big=-22 op=-22 op9=-22 ptr=-14 h=-9 neg=-9 .\nPRADYOS_VM_V1 four=1 five=-28 old=-9 .\nPRADYOS_VM_V1 other=7 .\nPRADYOS_VM_V1 over=-22 past=-22 large=-22 wild=-14 irq=-22 run=-14 gone=0 .\nPRADYOS_VM_V2 r=1 text=1 real=106 said=0 .\nPRADYOS_VM_V2 ring3=1 call=4660 hlt=13 .\nPRADYOS_VM_V3 r=1 off=0 first=1 all=50 order=50 end=0 two=-16 rd=1 .\nPRADYOS_VM_V3 tpr=1 held=0 then=1 .\nPRADYOS_VM_V4 r=1 pages=4096 wrong=0 none=0 zero=1 fresh=0 .\nPRADYOS_VM_V7 mine=1 its=0 x87=259 end=1 .\nPRADYOS_VM_V8 r=1 n=24 bad=-1 got=0 efer=1281 kgs=305419896 ecx=2147483648 edx=0 svm=0 sig=1684107856 .\nPRADYOS_VM_V5 r=104 addr=26358864 .\nPRADYOS_VM_V12 boot=1 r=106 code=101 .\nPRADYOS_VM_V9 boot=1 triple=105 set=0 bad=106 code=4294967295 mxcsr=0 .\nPRADYOS_VM_V6 boot=1 r=0 why=3 time=1 other=1 .\nPRADYOS_VM_V10 ran=1 had=1 kill=0 quick=1 back=1 free=4 .\nPRADYOS_VM_DONE .
smoke-guest: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	TIMEOUT_S=150 QEMU_CPU=qemu64,+npt QEMU_PROBES=guest \
	EXTRA_SENTINEL="$$(printf '$(VM_SENT)')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	TIMEOUT_S=150 QEMU_CPU=max QEMU_SMP=4 QEMU_ONE_THREAD=1 QEMU_PROBES=guest \
	EXTRA_SENTINEL="$$(printf '$(VM_SENT)\n[vm] avx=1 .\nPRADYOS_VM_V7 upper r=1 xcr0=3 avx=6 set=6 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	TIMEOUT_S=90 QEMU_CPU=qemu64,-svm QEMU_PROBES=guest \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_VM_V11 make=-19 get=-19 op=-19 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1257: QSIM.ELF against a second implementation, on the host and on the console.
smoke-qsim: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	cc -std=c11 -D_DEFAULT_SOURCE -DQSIM_HOST -O1 -Wall -Wextra -Werror -fsanitize=address,undefined \
	    -fno-sanitize-recover=all user/qsim.c -o build/qsim-host
	python3 tools/ci/qsimcheck.py host build/qsim-host
	python3 tools/ci/qsimcheck.py boot $(IMG)

# DDR-1249 part 2: VMM.ELF, driven on the console by vmmcheck.py. Two boots with
# the same disk: a guest is saved in the first and goes on in the second.
smoke-vmm: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	TIMEOUT_S=240 python3 tools/ci/vmmcheck.py $(IMG)

# DDR-1242 P1 (C4.5): what a flush sends to the screen. user/displaytest.c draws,
# and tools/ci/dispcheck.py compares screenshots of the emulated display.
smoke-display: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	TIMEOUT_S=120 QEMU_SMP=4 QEMU_GPU=1 QEMU_PROBES=display \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_GPU_FB_OK 1024x768 BGRA scanout0 msix=1 resources=2\nPRADYOS_DSP_G0 r=0 w=1024 h=768 .\nPRADYOS_DSP_G5 r=0 frames=5 kicks=5 irq=5 hand=0 .\nPRADYOS_DSP_G6 ok=5 frames=2 early=0 slept=5 .\nPRADYOS_DSP_G7 r=0 hand=1 second=1 .\nPRADYOS_DSP_G8 r=-5,0,0 .\nPRADYOS_DSP_G9 many=-22 none=-22 wide=-22 over=-22 ptr=-14 plain=1 .\nPRADYOS_DSP_DONE .')" \
	    python3 tools/ci/dispcheck.py $(IMG)

# DDR-1242 P2: the pointer that the device draws. dispcheck.py moves the mouse,
# gets the pointer's image as a VNC client and reads QEMU's trace of the commands.
smoke-pointer: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	TIMEOUT_S=120 QEMU_SMP=4 QEMU_GPU=1 QEMU_PROBES=pointer \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_GPU_FB_OK 1024x768 BGRA scanout0 msix=1 resources=2 pointer=1\nPRADYOS_PTR_C1 r=0 .\nPRADYOS_PTR_C2 frames=0 .\nPRADYOS_PTR_C6 len=-22 ptr=-14 plain=1 .\nPRADYOS_PTR_C4 r=0 .\nPRADYOS_PTR_C5 hide=0 show=0 .\nPRADYOS_PTR_DONE .')" \
	    python3 tools/ci/dispcheck.py $(IMG) pointer

# DDR-1242 P3: two outputs that the checker resizes, plugs in and unplugs.
smoke-monitors: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	TIMEOUT_S=150 QEMU_SMP=4 QEMU_GPU=1 QEMU_PROBES=monitors \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_MON_H1 r=0 0,0,1024,768 0,0,0,0 .\nPRADYOS_MON_H2 up=1 was=1024 r=0 0,0,1280,800 0,0,0,0 .\nPRADYOS_MON_H3 r=0 w=2080 h=800 0,0,1280,800 1280,0,800,600 .\nPRADYOS_MON_H4 r=0 .\nPRADYOS_MON_H5 code=7 .\nPRADYOS_MON_H6 x=1586 y=599 .\nPRADYOS_MON_H7 r=0 0,0,1280,800 0,0,0,0 .\nPRADYOS_MON_H8 out=-22 again=0 frames=0 plain=1 .\nPRADYOS_MON_H9 ok=4 switched=4 w=1024 .\nPRADYOS_MON_H10 r=0 kept=0 .\nPRADYOS_MON_H11 took=0 r=0 same=1 .\nPRADYOS_MON_DONE .')" \
	    python3 tools/ci/dispcheck.py $(IMG) monitors

# DDR-1242 P4: the desktop follows the outputs. The compositor and its two windows,
# driven by the checker; it clicks the dock's tile when all is right.
smoke-desktop: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	TIMEOUT_S=240 QEMU_SMP=4 QEMU_GPU=1 QEMU_GPU_SIZE=xres=1280,yres=800 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_COMPOSITOR_OK 1280x800\nPRADYOS_DESK w=1280 h=800 out=0,0,1280,800 0,0,0,0\nPRADYOS_DESK w=2280 h=900 out=0,0,1280,800 1280,0,1000,900\nPRADYOS_DESK w=800 h=600 out=0,0,800,600 0,0,0,0\nPRADYOS_WM_UNMIN id=0')" \
	    python3 tools/ci/dispcheck.py $(IMG) desktop

# DDR-1243 P1 (C4.5): suspend to RAM. suspcheck.py counts QEMU's own suspend
# events. Then disks and an e1000e during five sleeps (P2), a sleep in the middle
# of a sound, and a USB controller, whose driver cannot start again yet.
smoke-suspend: $(IMG) fat-image sfs-image ahci-image build/nvme.img
	@mkdir -p build/gatelogs
	TIMEOUT_S=180 QEMU_SMP=4 QEMU_MEM=2048 QEMU_GPU=1 QEMU_RNG=1 QEMU_PROBES=suspend \
	QEMU_NET_USER_OPTS=guestfwd=tcp:10.0.2.100:7-cmd:cat \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SUS_S10 plain=1 long=-22 op=-22 size=-22 sleeps=0 .\nPRADYOS_SUS_S1 r=0 alarm=1 mono=1 real=1 slept=1 .\nPRADYOS_SUS_S2 sse=0 gp=0 tls=1 .\nPRADYOS_SUS_S3 before=0 kept=1 after=0 read=1 .\nPRADYOS_SUS_S4 run=4 home=4 .\nPRADYOS_SUS_S5 half=1 across=1 short=1 .\nPRADYOS_SUS_S6 before=1 after=1 .\nPRADYOS_SUS_S8 x=250 y=468 key=113 .\nPRADYOS_SUS_S11 r=0 woke=2 .\nPRADYOS_SUS_S14 lost=3 again=3 .\nPRADYOS_SUS_S9 ok=10 bad=0 work=4 net=1 .\nPRADYOS_SUS_DONE .')" \
	    python3 tools/ci/suspcheck.py $(IMG)
	TIMEOUT_S=150 QEMU_SMP=4 QEMU_NVME=1 QEMU_AHCI_IMG=$(AHCI_IMG) QEMU_E1000E=1 QEMU_PROBES=susdisk \
	EXTRA_SENTINEL="$$(printf 'SUS_D1 slept=5 work=1 err=0 bad=0 irq=1 hand=0 .\nSUS_D2 slept=5 work=1 err=0 bad=0 .\nSUS_D3 answered=5 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	TIMEOUT_S=120 QEMU_AUDIO=build/gatelogs/suspend.wav QEMU_PROBES=suspend \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SUS_D4 r=0 during=1 bad=0 sleeps=1 .\nPRADYOS_SUS_SOUND_DONE .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	python3 tools/ci/wavcheck.py build/gatelogs/suspend.wav suspend
	TIMEOUT_S=180 QEMU_SMP=4 QEMU_PROBES=sususb \
	EXTRA_SENTINEL="$$(printf 'SUS_U1 slept=5 work=1 err=0 bad=0 .\nSUS_U2 r=0 read=-5 write=-5 other=1 .\nPRADYOS_SUS_U3 r=0 down=1 up=1 .\nPRADYOS_SUS_U4 key=1 .\nPRADYOS_SUS_U5 right=1 down=1 .\nPRADYOS_SUS_USB_DONE .')" \
	    python3 tools/ci/suspcheck.py $(IMG) usb
	TIMEOUT_S=90 QEMU_USB="-global ICH9-LPC.disable_s3=1" QEMU_PROBES=suspend \
	EXTRA_SENTINEL="$$(printf '[power] no suspend: firmware\nPRADYOS_SUS_S12 r=-19 firmware=1 sleeps=0 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1247 (C4.5): printing. First the part without system calls on this machine
# under the sanitizers; then two boots whose printer is printcheck.py.
smoke-print: $(IMG) fat-image sfs-image $(MKFS_SFS)
	@mkdir -p build/gatelogs
	cc -g -O1 -Wall -Wextra -Werror -Wno-unused-function -fsanitize=address,undefined -fno-sanitize-recover=all \
	    tools/ci/ipptest.c -o build/ipptest
	build/ipptest
	TIMEOUT_S=240 python3 tools/ci/printcheck.py $(IMG)

# DDR-1244 (C4.5): the battery. First the AML interpreter on this machine against
# Intel's results (tools/ci/battery.ref) and with changed tables under the
# sanitizers; then a boot whose embedded controller is battcheck.py; then a boot
# without a battery.
smoke-battery: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	cc -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -Ikernel/acpi -Ikernel/include tools/ci/amltest.c kernel/acpi/aml.c -o build/amltest
	python3 tools/ci/battcheck.py host build/amltest
	TIMEOUT_S=150 QEMU_SMP=4 QEMU_MEM=2048 QEMU_PROBES=battery \
	EXTRA_SENTINEL="$$(printf 'errors=0 s3=1 ec=1 batteries=3 mains=1 \nPRADYOS_BAT_B1 r=0 present=1 mains=0 state=1 percent=75 minutes=120 unit=0 rate=1500 left=3000 full=4000 mv=11400 .\nPRADYOS_BAT_B1B r=0 present=1 mains=0 state=1 percent=50 minutes=-1 unit=1 rate=-1 left=2200 full=-1 mv=-1 .\nPRADYOS_BAT_B2 r=0 present=1 mains=1 state=2 percent=87 minutes=30 unit=0 rate=1000 left=3500 full=4000 mv=11400 .\nPRADYOS_BAT_B3 r=0 present=0 mains=1 again=0 present=1 .\nPRADYOS_BAT_B4 r=-5 fast=1 again=0 percent=100 .\nPRADYOS_BAT_B5 loop=-5 fast=1 again=0 .\nPRADYOS_BAT_B6 memory=-5 fast=1 again=0 .\nPRADYOS_BAT_B7 deep=-5 fast=1 again=0 .\nPRADYOS_BAT_B7 big=-5 fast=1 again=0 .\nPRADYOS_BAT_B7 index=-5 fast=1 again=0 .\nPRADYOS_BAT_B8 r=0 right=154 wrong=0 .\nPRADYOS_BAT_B9 size=-22 big=-22 null=-14 kernel=-14 none=-19 far=-19 minus=-22 .\nPRADYOS_BAT_DONE .')" \
	    python3 tools/ci/battcheck.py $(IMG)
	TIMEOUT_S=180 QEMU_SMP=4 QEMU_GPU=1 QEMU_PROBES=batsleep \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_BAT_B10 before=0 r=0 after=0 percent=75 .\nPRADYOS_DESK_BATTERY percent=87 mains=1 quick=1 \nPRADYOS_DESK_BATTERY percent=8 mains=0 quick=1 \nPRADYOS_DESK_BATTERY percent=255 mains=2 quick=1 \nPRADYOS_DESK_BATTERY percent=50 mains=0 quick=1 ')" \
	    python3 tools/ci/battcheck.py $(IMG) desktop
	TIMEOUT_S=90 QEMU_PROBES=battery \
	EXTRA_SENTINEL="$$(printf 'errors=0 s3=1 ec=0 batteries=0 mains=0 \nPRADYOS_BAT_B0 r=-19 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1245 P1 (C4.5): gestures on a touch screen, played by touchcheck.py, next to
# a tablet. The line of step n is what a program saw of them. T4 is the steps 5 to
# 7, T6 the steps 9 and 10, T8 step 11; step 12 is judged by the trace (T7).
smoke-touch: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	TIMEOUT_S=150 QEMU_SMP=4 QEMU_GPU=1 QEMU_PROBES=touch \
	EXTRA_SENTINEL="$$(printf '[input] virtio touch screen up (eventq armed) msix vec=55\n[input] virtio pointer up (eventq armed) msix vec=55\nPRADYOS_TCH_1 n=1 b=1 at=250,375 up=1 last=250,375 held=0 wheel=0 .\nPRADYOS_TCH_2 n=1 b=1 at=250,375 up=1 last=375,468 held=0 wheel=0 .\nPRADYOS_TCH_3 n=0 b=0 at=-1,-1 up=0 last=250,375 held=0 wheel=2 .\nPRADYOS_TCH_4 n=0 b=0 at=-1,-1 up=0 last=250,375 held=0 wheel=-2 .\nPRADYOS_TCH_5 n=1 b=2 at=250,375 up=1 last=250,375 held=0 wheel=0 .\nPRADYOS_TCH_6 n=0 b=0 at=-1,-1 up=0 last=250,375 held=0 wheel=0 .\nPRADYOS_TCH_7 n=1 b=1 at=250,375 up=1 last=250,375 held=0 wheel=0 .\nPRADYOS_TCH_8 n=1 b=1 at=250,375 up=1 last=250,375 held=0 wheel=0 .\nPRADYOS_TCH_9 n=1 b=1 at=250,375 up=1 last=375,468 held=0 wheel=0 .\nPRADYOS_TCH_10 n=1 b=1 at=500,187 up=1 last=500,187 held=0 wheel=0 .\nPRADYOS_TCH_11 n=1 b=1 at=750,562 up=1 last=750,562 held=0 wheel=1 .\nPRADYOS_TCH_12 n=1 b=1 at=250,375 up=1 last=770,562 held=0 wheel=0 .\nPRADYOS_TCH_13 n=1 b=1 at=250,375 up=1 last=375,468 held=0 wheel=0 .\nPRADYOS_TCH_14 n=1 b=1 at=500,187 up=1 last=500,187 held=0 wheel=0 .\nPRADYOS_TCH_DONE .')" \
	    python3 tools/ci/touchcheck.py $(IMG)

# DDR-1245 P2 (C4.5): help for hands: keyhelpcheck.py presses keys, the line of step n
# is what a program saw. H13 is step 0, H8 8 to 10, H9 11 to 15, H12 17.
smoke-keyhelp: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	TIMEOUT_S=150 QEMU_SMP=4 QEMU_GPU=1 QEMU_PROBES=keyhelp \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_KH_RANGE refused=10 get=0 sticky=1 slow=2000 bounce=1000 kernel=-14 least=0 .\nPRADYOS_KH_0 text=7/*-+5.NAb ev=+7-7+/-/+*-*+---++-++5-5+.-.+N-N+a1-a1+b-b sticky=1 wait=0 stay=0 by=0,0 clicks=0 b=0 held=0 .\nPRADYOS_KH_1 text=7/*-+5.N ev=+7-7+/-/+*-*+---++-++5-5+.-.+N-N sticky=0 wait=0 stay=0 by=0,0 clicks=0 b=0 held=0 .\nPRADYOS_KH_2 text=Ab ev=+a1-a1+b-b sticky=1 wait=0 stay=0 by=0,0 clicks=0 b=0 held=0 .\nPRADYOS_KH_3 text=ABc ev=+a1-a1+b1-b1+c-c sticky=1 wait=0 stay=0 by=0,0 clicks=0 b=0 held=0 .\nPRADYOS_KH_4 text= ev=+t6-t6 sticky=1 wait=0 stay=0 by=0,0 clicks=0 b=0 held=0 .\nPRADYOS_KH_5 text=Ab ev=+a1-a1+b-b sticky=1 wait=0 stay=0 by=0,0 clicks=0 b=0 held=0 .\nPRADYOS_KH_6 text=y ev=+y sticky=0 wait=0 stay=0 by=0,0 clicks=0 b=0 held=0 .\nPRADYOS_KH_7 text=zz ev=-y+z-z+z-z sticky=0 wait=0 stay=0 by=0,0 clicks=0 b=0 held=0 .\nPRADYOS_KH_8 text= ev= sticky=1 wait=0 stay=0 by=0,0 clicks=0 b=0 held=0 .\nPRADYOS_KH_9 text= ev= sticky=0 wait=0 stay=0 by=0,0 clicks=0 b=0 held=0 .\nPRADYOS_KH_10 text=a ev=+a-a sticky=0 wait=0 stay=0 by=0,0 clicks=0 b=0 held=0 .\nPRADYOS_KH_11 text= ev= sticky=0 wait=0 stay=0 by=3,0 clicks=0 b=0 held=0 .\nPRADYOS_KH_12 text= ev= sticky=0 wait=0 stay=0 by=0,far clicks=0 b=0 held=0 .\nPRADYOS_KH_13 text= ev= sticky=0 wait=0 stay=0 by=0,0 clicks=2 b=3 held=0 .\nPRADYOS_KH_14 text= ev= sticky=0 wait=0 stay=0 by=0,0 clicks=1 b=1 held=1 .\nPRADYOS_KH_15 text=- ev=+--- sticky=0 wait=0 stay=0 by=0,0 clicks=0 b=0 held=0 .\nPRADYOS_KH_SCREEN r=0 early=1 none=-22 zero=-22 .\nPRADYOS_KH_16 text=A ev=+a1-a1 sticky=1 wait=0 stay=0 by=0,0 clicks=0 b=0 held=0 .\nPRADYOS_KH_17 text=Sa ev=+a-a sticky=1 wait=0 stay=0 by=0,0 clicks=1 b=1 held=0 .\nPRADYOS_KH_DONE .')" \
	    python3 tools/ci/keyhelpcheck.py $(IMG)

# DDR-1245 P3 (C4.5): the desktop's keyboard on the screen, used by screenkeyscheck.py,
# which looks at pictures and at what the windows get. The chord is its last arm.
smoke-screenkeys: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	TIMEOUT_S=300 QEMU_SMP=4 QEMU_GPU=1 QEMU_GPU_SIZE=xres=1280,yres=800 QEMU_TOUCH=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_COMPOSITOR_OK 1280x800\nPRADYOS_OSK sign=1070,24,44,40 panel=0,560,1280,240 .\nPRADYOS_OSK sign=1220,772,60,28 panel=0,560,1280,240 .\nPRADYOS_OSK sign=590,24,44,40 panel=0,360,800,240 .\nPRADYOS_TERM_CHORD mods=6 spawn=1')" \
	    python3 tools/ci/screenkeyscheck.py $(IMG)

# DDR-1248: shortcuts with the Super key, their questions, and all letters for the
# window. shortcheck.py types, looks at the picture, and wakes the machine.
smoke-shortcuts: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	TIMEOUT_S=240 QEMU_SMP=4 QEMU_GPU=1 QEMU_GPU_SIZE=xres=1280,yres=800 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_COMPOSITOR_OK 1280x800\nPRADYOS_COMPOSITOR_WOKE r=0\nPRADYOS_ASK_END what=reboot answer=expired .\nPRADYOS_COMPOSITOR_EXIT')" \
	    python3 tools/ci/shortcheck.py $(IMG)

# DDR-1281 P1: the mode registers of emulated VGA cards, started with the BIOS.
smoke-vga: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	TIMEOUT_S=150 python3 tools/ci/vgacheck.py $(IMG)

# DDR-1281 P2: QEMU's PS/2 mouse, the only pointing device of the machine.
smoke-ps2mouse: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	TIMEOUT_S=150 python3 tools/ci/ps2check.py $(IMG)

# DDR-805 SIGPIPE gate, selected per-boot by DDR-804 so the probe exists only
# here. Discriminating on SURVIVAL, not on exit status: the kernel sets
# exit_status = -1 for every default-terminate signal and records no signal
# number, so asserting "$$? == 13" would need a fourth edit changing SIGKILL
# and SIGTERM too. The CONTROL marker proves the kill is specific to the
# readerless case — a kernel that killed every pipe writer would otherwise pass.
smoke-sigpipe: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_PROBES=sigpipe \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SIGPIPE_CONTROL_OK')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_SIGPIPE_STUB\nSIGPIPE FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-811 SHA-256 vector gate. Opt-in per DDR-804 so the probe exists only
# here. The 1M-'a' vector is load-bearing: vectors 1-3 fit in two blocks and
# would pass against a wrong length counter or a broken partial-block carry.
# DDR-814 AGS goal signing. Three arms: round-trip, tampered goal, wrong key.
# The last two are the gate's whole point — a verify() that always returns 0
# passes arm 1, and one that ignores the public key passes arms 1-2.
# DDR-815 ACC rotation. ONE ELF spawned twice at different privilege; it tells
# the instances apart because rotate-unknown-channel returns -ENOENT to a
# sovereign caller and -EPERM to an agent. Both sentinels are required, so a run
# where only one instance spawns is a FAILURE, not a silent half-pass.
# DDR-834 credential vault. Arm 3 tampers /VAULT.BIN through the ordinary file
# syscalls and requires the read to be REJECTED - arms 1-2 pass on a vault that
# stores plaintext, so that arm is the one carrying the feature. QEMU_RNG is
# required: vault_put draws a fresh nonce and refuses to store without one.
# DDR-836 agent memory. Arm 3 (overwrite replaces, no stale tail bytes) and arm 4
# (denied without CAP_MEMORY) carry the weight - arms 1-2 pass on an append-only
# store with no capability check at all.
# DDR-837 checkpoint/resume. Asserts on the target's OBSERVED ps state, never on
# elapsed time - a timing assertion on a scheduling feature is a flake generator.
# Arms 1-2 (freeze reaches THREAD_BLOCKED, resume leaves it) are the feature;
# arms 3-4 (-ESRCH on unknown pid, -EPERM without sovereignty) are the guards.
# DDR-838 spawn-depth cap. Asserts BOTH halves: depths 1-3 must succeed and the
# fourth generation must be refused with -EAGAIN at depth 3 exactly. A cap that
# refuses everything also bounds replication and would pass a refusal-only gate.
# DDR-839 DAG action queue. Arms 2 and 3 are a PAIR: a queue that refuses every
# child approval passes arm 2 and is useless; one that ignores parents passes
# arm 3 and enforces nothing. Both sentinels required, so a run where only the
# agent half completes is a FAILURE rather than a silent half-pass.
# DDR-841 Group 1: reproducible build env, VirtualBox runner, chipset matrix.
#
# smoke-chipset boots the SAME image across the x86_64 variants QEMU can give
# us. Every other gate in this tree boots -M q35 only, so a q35-specific
# assumption would never be caught. The AMD arm is the point: every CPU-feature
# assumption here was written against an Intel-flavoured qemu64, and a missing
# CPUID guard shows up there and nowhere else.
CHIPSET_VARIANTS := q35/qemu64 pc/qemu64 q35/Nehalem q35/Opteron_G5

smoke-chipset: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs; fail=0; \
	for v in $(CHIPSET_VARIANTS); do \
	  m=$${v%%/*}; c=$${v##*/}; \
	  echo "[chipset] === -M $$m -cpu $$c ==="; \
	  if TIMEOUT_S=90 QEMU_MACHINE=$$m QEMU_CPU=$$c \
	     bash tools/qemu_runner/boot_test.sh $(IMG) > build/gatelogs/chipset_$${m}_$${c}.log 2>&1; then \
	    echo "[chipset] PASS -M $$m -cpu $$c"; \
	  else \
	    echo "[chipset] FAIL -M $$m -cpu $$c"; tail -15 build/gatelogs/chipset_$${m}_$${c}.log; fail=1; \
	  fi; \
	done; \
	test $$fail -eq 0 || { echo '[chipset] FAIL - a variant did not boot'; exit 1; }
	@echo '[chipset] PASS - all $(words $(CHIPSET_VARIANTS)) x86_64 variants booted'

# DDR-1280: devices on every PCI bus. Boot 1: an empty slot, then an NVMe disk, a network card and a
# SATA controller two bridges deep; all work before, during and after five sleeps. Boot 2: a chipset without
# the MCFG table. Mutants PB1 to PB6.
PCI_DEEP := -device pcie-root-port,id=rpe,chassis=1,slot=1 -device pcie-root-port,id=rpn,chassis=2,slot=2 \
	-drive if=none,format=raw,file=build/nvme.img,id=nvm -device nvme,serial=PRADYOSNV,drive=nvm,bus=rpn \
	-device pcie-root-port,id=rpx,chassis=3,slot=3 -netdev user,id=net1 -device e1000e,netdev=net1,bus=rpx \
	-device pcie-root-port,id=rpb,chassis=4,slot=4 -device pcie-pci-bridge,id=old,bus=rpb \
	-device ich9-ahci,id=ahci0,bus=old,addr=3 -drive if=none,format=raw,file=$(AHCI_IMG),id=sata0 \
	-device ide-hd,drive=sata0,bus=ahci0.0
PCI_OLD := -device pci-bridge,id=pb1,chassis_nr=1 -device pci-bridge,id=pb2,chassis_nr=2,bus=pb1,addr=2 \
	-object rng-random,id=r0,filename=/dev/urandom -device virtio-rng-pci,rng=r0,bus=pb2,addr=4
smoke-pci: $(IMG) fat-image sfs-image ahci-image build/nvme.img
	TIMEOUT_S=150 QEMU_SMP=4 QEMU_PROBES=susdisk QEMU_PCI="$(PCI_DEEP)" \
	EXTRA_SENTINEL="$$(printf 'PCIe: ECAM\n  2:0.0  0x\n  3:0.0  0x\n  5:3.0  0x\nregistered nvme0\nPRADYOS_NVME_RW_OK\nPRADYOS_NVME_IRQ_OK\n[e1000e] RX OK n=\n[ahci] port disk, sectors=16384\n[ahci] flush rc=0\nSUS_D1 slept=5 work=1 err=0 bad=0 irq=1 hand=0 .\nSUS_D2 slept=5 work=1 err=0 bad=0 .\nSUS_D3 answered=5 .')" \
	FORBIDDEN_SENTINEL="$$(printf 'PCIe: no MCFG table\nPCIe: too many devices')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	TIMEOUT_S=90 QEMU_MACHINE=pc QEMU_AHCI_IMG=$(AHCI_IMG) QEMU_PCI="$(PCI_OLD)" \
	EXTRA_SENTINEL="$$(printf 'PCIe: no MCFG table, using ports 0xCF8/0xCFC\n  2:4.0  0x\n[ahci] port disk, sectors=16384\n[ahci] flush rc=0\n[rng] virtio-rng ready\n[rng] source=virtio\n[net] lwIP up 10.0.2.15/24\nPRISM_READY')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1260 P1: ten processor families, four processors each (F1-F4). Mutants CF11-CF14.
smoke-cpu-family: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	python3 tools/ci/cpufam.py $(IMG)

# Item 2: build inside the pinned container. Not run in CI (docker-in-docker is
# a separate can of worms); ci-docker-check validates the Dockerfile instead.
.PHONY: docker-image docker-build ci-docker-check ci-vbox-check vbox-boot
docker-image:
	docker build -t pradyos-build .

docker-build: docker-image
	docker run --rm -v "$$PWD":/src -w /src pradyos-build make image

# The Dockerfile must pin a base tag and must not add unpinned third-party
# archives — an apt PPA would reintroduce the drift the image exists to remove.
ci-docker-check:
	@test -f Dockerfile || { echo 'ci-docker-check: FAIL — no Dockerfile'; exit 1; }
	@grep -qE '^FROM ubuntu:24[.]04' Dockerfile || { echo 'ci-docker-check: FAIL — base image not pinned to ubuntu:24.04'; exit 1; }
	@! grep -qiE 'add-apt-repository|ppa:' Dockerfile || { echo 'ci-docker-check: FAIL — unpinned third-party archive in Dockerfile'; exit 1; }
	@echo 'ci-docker-check: OK — Dockerfile pins ubuntu:24.04, no unpinned archives'

# Item 4: the runner cannot execute in CI (no VirtualBox, nesting unsupported).
# CI validates what it honestly can — that the script parses — and the operator
# runs the real boot for D.2. The script exits 77 when VBoxManage is absent,
# never 0, so a green pipeline can never imply a boot that did not happen.
ci-vbox-check:
	@test -x tools/vbox_runner/run_vbox.sh || { echo 'ci-vbox-check: FAIL — runner missing or not executable'; exit 1; }
	@bash -n tools/vbox_runner/run_vbox.sh || { echo 'ci-vbox-check: FAIL — syntax error'; exit 1; }
	@grep -q 'exit 77' tools/vbox_runner/run_vbox.sh || { echo 'ci-vbox-check: FAIL — runner must exit 77 when VirtualBox is absent, not 0'; exit 1; }
	@echo 'ci-vbox-check: OK — runner parses and fails loudly when VirtualBox is absent'

vbox-boot: $(IMG)
	bash tools/vbox_runner/run_vbox.sh $(IMG)

# DDR-842 item 6. FOUR sentinels required. The sov-only arm is the point: if
# CAP_SOVEREIGN alone sufficed, CAP_REWRITE would be decoration, and a gate that
# only checked 'unprivileged is denied' would pass against exactly that bug.
# DDR-844: S1-S8 attack gate. Every OTHER gate asserts a feature works; this one
# asserts attacks FAIL. A refactor that deletes a capability check breaks no
# feature gate - only the refusals stop happening, and nothing else notices.
smoke-invariants: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_PROBES=invariants \
	EXTRA_SENTINEL="PRADYOS_INVARIANTS_OK S1,S2,S4,S5,S6,S8" \
	FORBIDDEN_SENTINEL="INVARIANT FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-844: S5's 'no user-space erase path' cannot be attacked from ring 3 - the
# ABSENCE of a syscall is not something a syscall can test. Asserted at build
# time instead: no erase/clear/reset/purge entry point may be registered against
# the audit log. A runtime arm would have to invent the hole it tests for.
.PHONY: ci-audit-noerase-check
ci-audit-noerase-check:
	@! grep -rniE 'syscall_register\(SYS_[A-Z_]*(ERASE|CLEAR|RESET|PURGE)' kernel/syscall/ \
	  || { echo 'ci-audit-noerase-check: FAIL - an audit erase/clear syscall is registered (S5)'; exit 1; }
	@echo 'ci-audit-noerase-check: OK - no user-space audit erase path exists (S5)'

smoke-coderewrite: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_PROBES=coderewrite \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_CODEREWRITE_OK\nPRADYOS_CODEREWRITE_SUBMIT_OK\nPRADYOS_CODEREWRITE_SOVONLY_DENIED_OK\nPRADYOS_CODEREWRITE_RWONLY_DENIED_OK')" \
	FORBIDDEN_SENTINEL="CODEREWRITE FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-842 item 7, arm 1: an untouched log verifies clean. The tamper sentinel is
# FORBIDDEN here, so an over-eager verifier that cries tamper on a clean log
# fails this arm instead of looking correct.
smoke-auditchain: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_PROBES=auditchain \
	EXTRA_SENTINEL="PRADYOS_AUDITCHAIN_INTACT_OK" \
	FORBIDDEN_SENTINEL="$$(printf 'AUDITCHAIN FAIL\nPRADYOS_AUDITCHAIN_TAMPER_DETECTED_OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-842 item 7, arm 2 - THE arm that proves the verifier can fail. Ring 3 has
# no write path into the log (that is what S5 asserts), so the corruption is
# injected kernel-side behind a probe flag. Without this, a verify() returning 0
# unconditionally would pass arm 1 and the gate would assert nothing.
smoke-auditchain-tamper: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_PROBES=auditchain,audittamper \
	EXTRA_SENTINEL="PRADYOS_AUDITCHAIN_TAMPER_DETECTED_OK" \
	FORBIDDEN_SENTINEL="$$(printf 'AUDITCHAIN FAIL\nPRADYOS_AUDITCHAIN_INTACT_OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-actiondag: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_PROBES=actiondag \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ACTIONDAG_OK\nPRADYOS_ACTIONDAG_SUBMIT_OK')" \
	FORBIDDEN_SENTINEL="ACTIONDAG FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-spawndepth: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_PROBES=spawndepth \
	EXTRA_SENTINEL="PRADYOS_SPAWNDEPTH_OK depth=3" \
	FORBIDDEN_SENTINEL="SPAWNDEPTH FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-checkpoint: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_PROBES=ckpt \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_CKPT_OK\nPRADYOS_CKPT_DENY_OK')" \
	FORBIDDEN_SENTINEL="CKPT FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-killagent: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_PROBES=killagent \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_KILLAGENT_OK\nPRADYOS_KILLAGENT_DENY_OK')" \
	FORBIDDEN_SENTINEL="KILLAGENT FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-agentmem: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_PROBES=agentmem \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_AGENTMEM_KEPT cfg=-1 lin=-1 out=0 .\nPRADYOS_AGENTMEM_OK\nPRADYOS_AGENTMEM_DENY_OK')" \
	FORBIDDEN_SENTINEL="AGENTMEM FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-vault: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_PROBES=vault QEMU_RNG=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_VAULT_OK\nPRADYOS_VAULT_DENY_OK')" \
	FORBIDDEN_SENTINEL="VAULT FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-acc-rotate: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_PROBES=accrot QEMU_RNG=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ACCROT_OK\nPRADYOS_ACCROT_DENY_OK')" \
	FORBIDDEN_SENTINEL="ACCROT FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-ags: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_PROBES=ags 	EXTRA_SENTINEL="$$(printf 'PRADYOS_AGS_VECTORS_OK')" 	FORBIDDEN_SENTINEL="AGS FAIL" 	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1052: FIPS 202 (SHA-3/SHAKE) known-answer vectors. Keccak is the
# PREREQUISITE for ML-KEM and ML-DSA, which are mandatory v1 scope -- both are
# built on SHAKE128/256 for expansion, sampling and hashing.
#
# The vectors are PINNED and were generated by Python's hashlib, an
# implementation that is not this one. That is deliberate: a gate that hashes
# something and compares it against its own output passes on any self-consistent
# wrong implementation. Vectors 7-12 are the rate boundaries (SHAKE128 absorbs
# 168 bytes per permutation, SHAKE256 absorbs 136) and 13-14 squeeze past the
# rate -- a real pad bug that only fires when len %% rate == rate-1 passes every
# empty/"abc" vector and is caught only by those (DDR-1052 M2).
smoke-shake: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_PROBES=shake \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SHAKE_VECTORS_OK n=15')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_SHAKE_STUB\nSHAKE FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1054: FIPS 204 ML-DSA-44 keyGen against NIST's OWN ACVP vectors.
#
# The counts are REPORTED BY THE PROBE, not hard-coded here: a gate asserting a
# literal `acvp=2` would keep passing after the vector table shrank, which is
# the dead-arm class. mldsa.c carries a _Static_assert on the table size so a
# regenerated header cannot silently reduce coverage either.
#
# p2r=10 is the Power2Round boundary arm, and it is not decoration: the ACVP
# vectors do NOT reach r0 == 2^(D-1) -- measured, 0 hits in 2048 coefficients --
# so a mutant flipping that comparison passes the KAT arm outright (DDR-1054 M3).
smoke-mldsa: $(IMG) fat-image sfs-image
	TIMEOUT_S=180 QEMU_PROBES=mldsa \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_MLDSA44_KEYGEN_OK acvp=2 p2r=10\nPRADYOS_MLDSA44_SIGN_OK acvp=2 dec=12\nPRADYOS_MLDSA44_VERIFY_OK acvp=5 uh=13')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_MLDSA_STUB\nPRADYOS_MLDSA_SIGN_STUB\nPRADYOS_MLDSA_VER_STUB\nMLDSA FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-sha256: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_PROBES=sha256 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SHA256_VECTORS_OK')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_SHA256_STUB\nSHA256 FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-818 HKDF-SHA256 vectors (RFC 5869 Appendix A). Three cases, each
# covering something the others cannot: TC2's 82-byte OKM is the only one that
# forces the expand loop past T(1), and TC3 is the only one exercising the
# NULL-salt branch (HashLen zero bytes, not an empty string).
# DDR-990: the two-CPU connect/close hammer — the POSITIVE proof of the DDR-987
# lwIP fix that the gate suite cannot supply. smoke-surfdestroy surfaces that
# defect at ~1 run in 20, so a clean 20-run campaign has only ~64% power
# (0.95^20 = 0.358); reaching 95% by sampling needs ~59 boots. This drives the
# named mechanism directly instead: two ring-3 instances on two CPUs issuing
# 20,000 connect/close pairs each, interleaving tcp_seg allocate and free with
# no phase relationship.
#
# QEMU_SMP=4 is load-bearing. On one CPU the two instances serialise and the
# probe measures nothing about a CROSS-CPU race while still printing OK.
#
# DDR-993, on a fair review question: this gate records NO cpu ids, so nothing
# in a green run proves the two instances ran on different cpus. Adding ids
# would need a new NSI purely for gate bookkeeping, and it would still be the
# weaker evidence. The strong evidence is the MUTATION result: on a kernel with
# g_net_lock reverted this probe faults (#GP at tcp_new_port+0x2d,
# RDI=0xDDDDDDDDDDDDDDDD) inside 1000 iterations. That defect is reachable ONLY
# by two cpus in the lwIP core at once — a serialised pair cannot produce it —
# so the fault IS the proof of concurrency, established rather than assumed.
# What a green run alone shows is that the pairs completed, which is why the
# conn_err and two-pid assertions below exist.
#
# conn_err=0 is asserted, not hoped for. If the egress allowlist lacks
# 127.0.0.1:8007 every connect returns an audited -EPERM, the hammer never
# enters lwIP, and it still reaches its sentinel. That is DDR-988 sec.9's
# vacuous gate exactly (smoke-net-fuzz green while 613 of 768 frames were
# dropped), so the absence of errors is checked rather than assumed.
#
# BOTH pids must finish: a run where one instance died and the other completed
# is a single-CPU run wearing a green result.
#
# DDR-993: this comment said "Two OK lines are required" and that was NOT what
# the recipe did. EXTRA_SENTINEL lines are literal patterns checked for
# PRESENCE (boot_test.sh:610), never for count, so ONE instance printing
# PRADYOS_NETHAMMER_OK satisfied it and the surviving-instance case the comment
# describes would have gone green. The requirement is now enforced instead of
# asserted in prose: SERIAL_LOG is pinned so the capture survives the run, and
# the count of DISTINCT pids on OK lines must be exactly 2. Distinct pids, not
# two lines — one instance cannot pass by printing twice.
#
# This is the same defect class as the conn_err=0 assertion four paragraphs up,
# which exists because a probe that never entered lwIP still reached its
# sentinel. Both are DDR-988 sec.9: a gate is worth only what it CHECKS, and a
# comment claiming a check that the recipe does not perform is worse than no
# comment, because it stops the next reader from looking.
# DDR-991: PS/2 modifier / extended-key gate. Real keys via QEMU's HMP sendkey
# (genuine IRQ1 path), six ring-3 arms — see user/modkeystest.c. The two that
# carry the most weight:
#   arm C  Arrow-Up. Arrows are INVISIBLE on the DDR-703 driver: an arrow is
#          `E0 48`, the prefix was swallowed as a break code (0xE0 has bit 7
#          set) and 0x48 was then dropped by `sc >= 0x40`. Arrival IS the proof
#          that 0xE0 is decoded.
#   arm E  an unmodified key AFTER a Ctrl chord. Without break-code handling a
#          modifier latches down forever and a phantom Ctrl turns ordinary
#          typing into control codes — and that regression passes every other
#          arm, which is why this one exists.
# DDR-993: a SEVENTH arm, and the only one that does not go through sendkey.
#   The paired-modifier defect needs two keys of one pair held at once and then
#   ONE released; HMP `sendkey` couples every press to its own release, so that
#   sequence cannot be injected AT ALL. It is asserted in ring 0 instead, by
#   ps2kbd_selftest() driving raw scancodes through ps2kbd_feed(), and its
#   sentinel is PRADYOS_MODKEYS_PAIR_OK. Checked separately below, because a
#   kernel arm that silently stopped running would otherwise leave the gate
#   green on six arms and call it seven.
# DDR-992: Super+M sovereign toggle. Four arms — see the DDR. Arm D is the one
# that matters most for regressions: a chord must NOT also deliver text on
# NSI 46, or one keypress arrives twice and Super+M flips the mode and then has
# the plain-'m' branch force it straight back.
# Layer-7 terminal gate (DDR-1027): boot GPU; inject Ctrl+Alt+T; the compositor
# forks+execve's /TERM.ELF, which creates a surface, runs PRISM over a pipe pair,
# and forwards the keys the compositor routes to it. Four arms, one per link in
# that chain -- none implied by another (DDR-1027 §6). The trailing plain keys
# are what arm D reads: they reach the raised terminal, not the compositor.
smoke-ctrlaltt: $(IMG) fat-image sfs-image
	@echo "[ctrlaltt] terminal gate: boot(GPU) + sendkey ctrl-alt-t + typed keys -> /TERM.ELF -> PRISM..."
	@rm -f build/ctrlaltt.log /tmp/pcat.sock
	@bash tools/qemu_runner/input_inject.sh build/ctrlaltt.log /tmp/pcat.sock \
	    PRADYOS_AMBIANCE_OK "ctrl-alt-t alt-t u n a m e ret" &
	@timeout 180 qemu-system-x86_64 -machine q35 $(TESTDISKS) -device $(GUI_GPU) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -monitor unix:/tmp/pcat.sock,server,nowait \
	    -serial file:build/ctrlaltt.log -display none -no-reboot || true
	@grep -qa "PRADYOS_TERM_SPAWN pid=" build/ctrlaltt.log || { echo "[ctrlaltt] FAIL — arm A: Ctrl+Alt+T did not reach the compositor, or fork/execve failed"; grep -a "TERM_\|boot-load" build/ctrlaltt.log | tail -10; exit 1; }
	@grep -qa "PRADYOS_TERM_OK id=" build/ctrlaltt.log || { echo "[ctrlaltt] FAIL — arm B: the terminal ran but could not create/map/commit its surface"; grep -a "TERM_" build/ctrlaltt.log | tail -10; exit 1; }
	@grep -qa "PRADYOS_TERM_RX n=" build/ctrlaltt.log || { echo "[ctrlaltt] FAIL — arm C: nothing came back from PRISM down the pipe (fork/dup2/execve path)"; grep -a "TERM_" build/ctrlaltt.log | tail -10; exit 1; }
	@grep -qa "PRADYOS_TERM_TX ch=" build/ctrlaltt.log || { echo "[ctrlaltt] FAIL — arm D: typed keys never reached the window (focus routing or the surface key ring)"; grep -a "TERM_\|FOCUS" build/ctrlaltt.log | tail -10; exit 1; }
	@# Arm E, the NEGATIVE arm: is the chord actually a chord? Arms A-D all pass
	@# on a compositor that spawns a terminal for any bare 't', which is why the
	@# injector also sends alt-t. It cannot be checked by COUNTING spawns --
	@# input_inject.sh replays its whole key list four times and the compositor
	@# caps terminals at four, so both the correct build and a chord-less one
	@# would report four. PRADYOS_TERM_CHORD carries the modifier byte of every
	@# 't' press and whether it spawned, so the defect is named directly: a
	@# spawn=1 whose mods lack KMOD_CTRL (0x02).
	@grep -qa "PRADYOS_TERM_CHORD mods=" build/ctrlaltt.log || { echo "[ctrlaltt] FAIL — arm E: no PRADYOS_TERM_CHORD line; the 't' presses never reached the compositor's key ring"; grep -a "TERM_" build/ctrlaltt.log | tail -10; exit 1; }
	@bad=$$(grep -ao "PRADYOS_TERM_CHORD mods=[0-9]* spawn=1" build/ctrlaltt.log \
	          | awk -F'mods=' '{split($$2,a," "); if (int(a[1]) % 4 < 2) print}' | head -3); \
	  [ -z "$$bad" ] || { echo "[ctrlaltt] FAIL — arm E: a 't' press with no Ctrl held spawned a terminal (DDR-1027 M1)"; echo "$$bad"; exit 1; }
	@echo "[ctrlaltt] chord: $$(grep -ac 'PRADYOS_TERM_CHORD' build/ctrlaltt.log) t-press(es), $$(grep -ac 'PRADYOS_TERM_SPAWN' build/ctrlaltt.log) spawn(s)"
	@echo "[ctrlaltt] PASS — $$(grep -a PRADYOS_TERM_OK build/ctrlaltt.log | head -1); $$(grep -a PRADYOS_TERM_RX build/ctrlaltt.log | head -1)"

smoke-superkey: $(IMG) fat-image sfs-image
	@echo "[superkey] Super+M toggle: boot(GPU) + sendkey m / meta_l-m x2 / ctrl-c..."
	@rm -f build/superkey.log /tmp/psuper.sock
	@bash tools/qemu_runner/input_inject.sh build/superkey.log /tmp/psuper.sock \
	    PRADYOS_AMBIANCE_OK "m meta_l-m ret meta_l-m esc meta_l-m ret ctrl-c" &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) -device $(GUI_GPU) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -monitor unix:/tmp/psuper.sock,server,nowait \
	    -serial file:build/superkey.log -display none -no-reboot || true
	@grep -qa "PRADYOS_SUPERKEY_TOGGLE from=0 to=1" build/superkey.log || { echo "[superkey] FAIL — arm B: Super+M did not toggle Manual->Sovereign"; grep -a "SUPERKEY\|MODE" build/superkey.log | tail -10; exit 1; }
	@grep -qa "PRADYOS_SUPERKEY_TOGGLE from=1 to=0" build/superkey.log || { echo "[superkey] FAIL — arm C: second Super+M did not toggle back (is it a toggle?)"; grep -a "SUPERKEY" build/superkey.log | tail -10; exit 1; }
	@# DDR-1147 sec.1.5 (U1): Super+M ARMS, Enter commits, Esc cancels. The
	@# ORDERED first-round sequence is the arm that catches a no-confirm
	@# compositor -- it still prints from=0 to=1 AND from=1 to=0, so arms B/C
	@# alone pass it (measured: M1 in the DDR). RELATIVE to the boot mode:
	@# the first armed target names it, because the boot default is policy
	@# (/etc/aether/config) and not something this arm is about.
	@seq=$$(grep -ao 'PRADYOS_MODE_CONFIRM [a-z]* to=[01]\|PRADYOS_SUPERKEY_TOGGLE from=[01] to=[01]' build/superkey.log | head -6 | tr '\n' '|'); \
	 a=$$(printf '%s' "$$seq" | sed -n 's/^PRADYOS_MODE_CONFIRM pending to=\([01]\)|.*/\1/p'); b=$$((1 - $${a:-0})); \
	 want="PRADYOS_MODE_CONFIRM pending to=$$a|PRADYOS_SUPERKEY_TOGGLE from=$$b to=$$a|PRADYOS_MODE_CONFIRM pending to=$$b|PRADYOS_MODE_CONFIRM cancel to=$$b|PRADYOS_MODE_CONFIRM pending to=$$b|PRADYOS_SUPERKEY_TOGGLE from=$$a to=$$b|"; \
	 [ "$$seq" = "$$want" ] || { echo "[superkey] FAIL — arm D: confirm sequence"; echo "  got:  $$seq"; echo "  want: $$want"; echo "  cancels (with reason, DDR-1152):"; grep -a "PRADYOS_MODE_CONFIRM cancel" build/superkey.log | head -6 | sed "s/^/    /"; exit 1; }
	@grep -qa "PRADYOS_MODE_AUDIT found=1 prev=0 new=1" build/superkey.log || { echo "[superkey] FAIL — arm E: no kernel AR_MODE_SET record for 0->1"; grep -a MODE_AUDIT build/superkey.log | head; exit 1; }
	@grep -qa "PRADYOS_MODE_AUDIT found=1 prev=1 new=0" build/superkey.log || { echo "[superkey] FAIL — arm E: no kernel AR_MODE_SET record for 1->0"; grep -a MODE_AUDIT build/superkey.log | head; exit 1; }
	@python3 tools/ui/theme_check.py build/superkey.log modes
	@echo "[superkey] PASS — confirmed toggle both ways, cancel honoured, audited, accent re-targeted"

smoke-modkeys: $(IMG) fat-image sfs-image
	@echo "[modkeys] input gate: boot + sendkey a/f1/up/ctrl-c/b -> IRQ1 -> NSI 46 + 96..."
	@rm -f build/modkeys.log /tmp/pmodkeys.sock
	@bash tools/qemu_runner/input_inject.sh build/modkeys.log /tmp/pmodkeys.sock \
	    PRADYOS_MODKEYS_WAIT "a f1 up ctrl-c b" &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -monitor unix:/tmp/pmodkeys.sock,server,nowait \
	    -fw_cfg name=opt/org.pradyos/probes,string=modkeys \
	    -serial file:build/modkeys.log -display none -no-reboot || true
	@grep -qa "MODKEYS FAIL" build/modkeys.log && { echo "[modkeys] FAIL:"; grep -a "MODKEYS FAIL" build/modkeys.log; exit 1; } || true
	@grep -qa PRADYOS_MODKEYS_OK build/modkeys.log || { echo "[modkeys] FAIL — probe never reported OK"; tail -25 build/modkeys.log; exit 1; }
	@grep -qa PRADYOS_MODKEYS_PAIR_OK build/modkeys.log || { echo "[modkeys] FAIL — DDR-993 kernel arm absent or failed (paired modifier / make-break identity)"; grep -a "MODKEYS" build/modkeys.log | tail -10; exit 1; }
	@echo "[modkeys] PASS — six ring-3 arms + the DDR-993 kernel arm"

# DDR-994: the yield-stall detector — the instrument for OPEN-1 route 1, which
# is a HANG with no panic and which nothing in this repo could previously see.
# [apfreeze] (DDR-981) triggers on "this cpu stopped taking interrupts"; in
# route 1 the cpu is FINE and one THREAD waits forever, so that detector is
# structurally blind to it.
#
# TWO arms, because arm A alone would be vacuous — it proves the reporter works,
# not that any real call site invokes it. That is DDR-988 sec.9 exactly, and
# DDR-993 sec.5 is the freshest reminder that a check only tests what it can
# express (all six of smoke-modkeys' ring-3 arms passed on a broken kernel).
#   arm A  the reporter fires ONCE per wait, not once per spin: called 3x with
#          one `noted`, exactly ONE site=selftest line must appear. A reporter
#          that printed every iteration would move the timing it measures.
#   arm B  through the REAL mnt_lock, against a private scratch mount — so the
#          site=mnt_lock line proves the detector is WIRED to the call site.
#          Takes ~7 s by design (YIELD_STALL_TICKS is 500 = 5 s at 100 Hz),
#          which is why the whole thing is opt-in via DDR-804.
#
# The waiter is RELEASED afterwards and must exit: a detector that wedges the
# boot it is diagnosing is worse than none. Both sentinels are asserted.
# DDR-996: a TCB freed while still linked on a runqueue.
#
# The trap this gate exists to avoid: assert "no panic" and call it done. A boot
# WITHOUT the defect also does not panic, and the window is rare, so such a gate
# is green either way — the DDR-988 §9 vacuous-gate failure mode. So arm A
# asserts the dangerous state actually AROSE (caught > 0), not merely that
# nothing blew up.
#
#   A  caught > 0 — TCBs really did reach sched_free_tcb still queued, and the
#      fix engaged. caught == 0 means the probe stopped reproducing the
#      condition and the gate says so instead of passing quietly.
#   B  the runqueues are still walkable afterwards, and the boot does not #GP.
#      sched_rq_walk_ok() inspects POINTER VALUES rather than dereferencing —
#      a checker that faults the same way it is meant to detect is not a checker.
# DDR-1143 §4.1: partition sub-device + MBR parser. Seven arms, each an EXACT
# line (DDR-1044), each owned by a distinct mutant (DDR-1143 piece 1). Runs on a
# private 256 KiB ramdisk the probe creates, so it writes nothing another gate
# owns. The FORBIDDEN pattern names a failure instead of leaving an absence.
# DDR-1161 (USB piece 1): xHCI controller bring-up and port detection. QEMU
# qemu-xhci with usb-kbd + usb-tablet attached; both must show as connected.
# Proves the emulated controller only: nothing is enumerated yet.
smoke-xhci: $(IMG)
	@echo "[xhci] controller bring-up gate (DDR-1161..1164)..."
	TIMEOUT_S=60 QEMU_XHCI=1 \
	EXTRA_SENTINEL="$$(printf '[xhci] up hciver=0x0000000000000100 slots=64 ports=8\n[xhci] port=5 ccs=1 speed=3\n[xhci] port=6 ccs=1 speed=3\n[xhci] connected=2\n[xhci] running\n[xhci] enable-slot cc=1 slot=1\n[xhci] port-reset port=5 ped0=0 ped=1\n[xhci] address port=5 slot=1 cc=1\n[xhci] device-desc cc=1 len=18 type=1 usb=0x0000000000000200 mps0=64 vid=0x0000000000000627 pid=0x0000000000000001\n[xhci] config-desc cc=1 total=34 cfg=1 ifaces=1 class=3 sub=1 proto=1 ep=0x0000000000000081 attr=3 mps=8 ival=7\n[xhci] set-config cfg=1 cc=1 got=1\n[xhci] configure-ep ep=0x0000000000000081 dci=3 cc=1\n[xhci] set-protocol cc=1')" \
	FORBIDDEN_SENTINEL="[xhci] FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1235 P1 (C4.1): USB descriptors. H1 to H3 run the kernel's parser on the
# host. B1 to B4 each boot with one device; usb_fake.py plays those that QEMU
# does not have. B1 is the control: the scripted keyboard is taken when its
# descriptors are good. Reasons: usb_desc.h (7 interface too short, 5 total).
smoke-usbdesc: $(IMG)
	@s=0; cc -O2 -Wall -Wextra -Werror -Ikernel/drivers/usb -o build/usb_desc_test \
	    tools/ci/usb_desc_test.c kernel/drivers/usb/usb_desc.c && build/usb_desc_test || s=1; \
	b() { bash tools/qemu_runner/usb_gate.sh "$$1" $(IMG) "$$2" "$$3" "$$4" || s=1; }; \
	b B1 fake:kbd "[xhci] hid-armed" ""; \
	b B2 fake:kbd-shortif "[xhci] port=5 refused reason=7" "[xhci] hid-armed"; \
	b B3 usb-mouse "[xhci] port=5 mouse ep=0x0000000000000081" "[xhci] port=5 keyboard ep="; \
	b B4 fake:kbd-short "[xhci] port=5 refused reason=5" "[xhci] hid-armed"; \
	[ $$s = 0 ]
	@echo "[usbdesc] PASS: H1 to H3, B1 to B4"

# DDR-1235 P2, section 11.3: the reasons 20 to 26, and what each device does, are
# there. D1: eight devices on one controller. D2: no MSI-X. D3: halted report
# endpoints. D4: a command that never ends.
smoke-usbdev: $(IMG)
	@s=0; \
	d() { bash tools/qemu_runner/usb_gate.sh "$$1" $(IMG) "$$2" "$$(printf "$$3")" "[xhci] FAIL" || s=1; }; \
	export QEMU_USB_HC=qemu-xhci,p2=9; \
	d D1 "fake:mute fake:stall fake:kbd-chatty fake:kbd-slow fake:kbd2-late fake:odd-kbd fake:kbd-full fake:odd" \
	    '[xhci] irq=51\n[xhci] port=5 refused reason=20\n[xhci] port=6 refused reason=21\n[xhci] set-config cfg=1 cc=1 got=255 port=7\n[xhci] port=7 keyboard ep=0x0000000000000081\n[xhci] port=8 keyboard ep=0x0000000000000081\n[xhci] port=9 refused reason=26\n[xhci] port=10 no-driver class=255 sub=0 proto=0\n[xhci] port=10 keyboard ep=0x0000000000000082\n[xhci] port=11 ep0 size=64\n[xhci] port=11 keyboard ep=0x0000000000000081\n[xhci] port=12 no-driver class=255 sub=0 proto=0\n[xhci] scan done used=4 unused=1 refused=3 pages=20'; \
	export QEMU_USB_HC=nec-usb-xhci,msi=off,msix=off; \
	d D2 fake:kbd-keys '[xhci] irq=tick\n[xhci] hid-report cc=1 mod=0 k0=4 port=5\n[xhci] hid-reports n=4 port=5'; \
	unset QEMU_USB_HC; \
	d D3 "fake:kbd-halt fake:kbd-dead" \
	    '[xhci] port=5 halted cc=6 released=1\n[xhci] port=5 recovered\n[xhci] hid-reports n=4 port=5\n[xhci] port=6 lost'; \
	export QEMU_PROBES=usbcmd; \
	d D4 "usb-kbd usb-kbd" \
	    '[xhci] command=11 slot=1 aborted\n[xhci] port=5 refused reason=24\n[xhci] port=6 keyboard ep=0x0000000000000081\n[xhci] scan done used=1 unused=0 refused=1 pages=5'; \
	[ $$s = 0 ]
	@echo "[usbdev] PASS: D1 to D4"

# DDR-1235 P3, section 12.3. O1: every kind of report. O2: two mice and one button.
# O3: a mouse halts while it holds a button. O4: QEMU's own mouse. O5: the same with
# the virtio driver. The disk images are needed: with no file system to mount, the
# boot starts no program.
smoke-usbmouse: $(IMG) fat-image sfs-image
	@s=0; export QEMU_PROBES=ptr; \
	o() { bash tools/qemu_runner/usb_gate.sh "$$1" $(IMG) "$$2" "$$(printf "$$3")" "$$(printf '[xhci] FAIL\npointer probe FAILED to load\nPTRTEST FAIL')" || s=1; }; \
	o O1 fake:mouse-all '[xhci] port=5 mouse ep=0x0000000000000081\nPRADYOS_PTR x=70 y=80 seen=1 held=0 wheel=2 .'; \
	o O2 "fake:mouse-hold fake:mouse-click" '[xhci] port=6 mouse ep=0x0000000000000081\nPRADYOS_PTR x=512 y=384 seen=1 held=1 wheel=0 .'; \
	o O3 fake:kbd-mouse '[xhci] port=5 keyboard ep=0x0000000000000081\n[xhci] port=5 mouse ep=0x0000000000000082\n[xhci] port=5 halted cc=6 released=1\n[xhci] port=5 recovered\nPRADYOS_PTR x=519 y=393 seen=2 held=0 wheel=0 .'; \
	export USB_DO="mouse_move 300 50;mouse_button 1;mouse_button 0"; \
	o O4 usb-mouse '[xhci] port=5 mouse ep=0x0000000000000081\nPRADYOS_PTR x=812 y=434 seen=1 held=0 wheel=0 .'; \
	export USB_WAIT="[input] virtio pointer up"; \
	o O5 pci:virtio-mouse-pci '[xhci] connected=0\nPRADYOS_PTR x=812 y=434 seen=1 held=0 wheel=0 .'; \
	[ $$s = 0 ]
	@echo "[usbmouse] PASS: O1 to O5"

# DDR-1235 P4, section 13.3. N1 to N3 on the build host. T1: a chain of five hubs, and
# a sixth. T2: hubs that misbehave. T3: order and limit. T4: a hub that fails while
# devices behind the same root port work.
KBD_EP = keyboard ep=0x0000000000000081
MOUSE_EP = mouse ep=0x0000000000000081
smoke-usbhub: $(IMG)
	@s=0; cc -O2 -Wall -Wextra -Werror -Ikernel/drivers/usb -o build/usb_hub_test \
	    tools/ci/usb_hub_test.c kernel/drivers/usb/usb_hub.c && build/usb_hub_test || s=1; \
	t() { bash tools/qemu_runner/usb_gate.sh "$$1" $(IMG) "$$2" "$$(printf "$$3")" "$$(printf "[xhci] FAIL\n$$4")" || s=1; }; \
	( export USB_DO="sendkey a;sendkey b" USB_WAIT="[xhci] hid-armed port=5.2.3.4.1.2"; s=0; \
	t T1 "usb-hub,port=1 usb-hub,port=1.2 usb-hub,port=1.2.3 usb-hub,port=1.2.3.4 usb-hub,port=1.2.3.4.1 usb-mouse,port=1.1 fake:kbd-low@1.3 usb-kbd,port=1.2.3.4.1.2 fake:hub-deep@1.2.3.4.1.1" \
	    '[xhci] port=5 hub ports=8\n[xhci] port=5.1 $(MOUSE_EP)\n[xhci] port-reset port=5.3 ped0=0 ped=1 speed=2\n[xhci] port=5.3 $(KBD_EP)\n[xhci] port=5.2.3.4.1.1 no-driver class=9 sub=0 proto=0\n[xhci] port=5.2.3.4.1.2 $(KBD_EP)\n[xhci] hid-reports n=4 port=5.2.3.4.1.2\n[xhci] scan done used=8 unused=1 refused=0 pages=30'; \
	exit $$s ) || s=1; \
	( export QEMU_USB_HC=qemu-xhci,p2=9 USB_SAID="hub-wide: control 23 01 value=0001 index=15 "; s=0; \
	t T2 "fake:hub-none fake:hub-type fake:hub-short fake:hub-stall fake:hub-wide fake:hub-odd usb-kbd" \
	    '[xhci] port=5 refused reason=27\n[xhci] port=6 refused reason=27\n[xhci] port=7 refused reason=27\n[xhci] port=8 refused reason=21\n[xhci] port=9 hub ports=15\n[xhci] port=9.15 refused reason=24\n[xhci] port=10.1 refused reason=23\n[xhci] port=10.2 refused reason=23\n[xhci] port=10.3 refused reason=24\n[xhci] port=11 $(KBD_EP)\n[xhci] scan done used=3 unused=0 refused=8 pages=11' "port=9.16"; \
	exit $$s ) || s=1; \
	( export QEMU_USB_HC=qemu-xhci,p2=9 USB_ORDER="[xhci] hid-armed port=10|[xhci] port-reset port=5.1"; s=0; \
	t T3 "fake:hub-flood fake:hub-flood fake:hub-flood fake:hub-flood fake:hub-flood usb-kbd" \
	    '[xhci] scan stopped tried=64\n[xhci] scan done used=6 unused=0 refused=58 pages=20'; \
	exit $$s ) || s=1; \
	( export USB_DO="sendkey a;sendkey b" USB_WAIT="[xhci] port=5.2 hub failed"; s=0; \
	t T4 "usb-hub,port=1 usb-kbd,port=1.1 fake:hub-mute@1.2 usb-hub,port=1.3 usb-mouse,port=1.3.1 usb-hub,port=2 usb-mouse,port=2.1" \
	    '[xhci] port=5.2.1 refused reason=24\n[xhci] port=5.2 hub failed reason=20\n[xhci] port=6.1 $(MOUSE_EP)\n[xhci] hid-reports n=4 port=5.1\n[xhci] scan done used=6 unused=0 refused=1 pages=25' "port=5.3.1"; \
	exit $$s ) || s=1; \
	[ $$s = 0 ]
	@echo "[usbhub] PASS: N1 to N3, T1 to T4"

# DDR-1235 P5, section 14.3. C1 to C3 on the build host. Each stick brings its own
# orders, and usb_image.py works out what the kernel must say about them. R1: QEMU's
# sticks, and what is on them afterwards. R2: what is not a disk, or not yet one. R3:
# a disk that fails in many ways, one that falls silent, one that is pulled out.
# QEMU_NO_EXT4: R1 counts the fixed disks, and an ext4 image left by another gate
# would be one more.
STICKS = build/usbdisk
smoke-usbstorage: $(IMG) fat-image sfs-image
	@s=0; cc -O2 -Wall -Wextra -Werror -Ikernel/drivers/usb -o build/usb_scsi_test \
	    tools/ci/usb_scsi_test.c kernel/drivers/usb/usb_scsi.c && build/usb_scsi_test || s=1; \
	mkdir -p $(STICKS); python3 tools/qemu_runner/usb_image.py $(STICKS) || exit 1; \
	r() { TIMEOUT_S=150 bash tools/qemu_runner/usb_gate.sh "$$1" $(IMG) "$$2" "$$(printf "$$3\n"; cat $(STICKS)/$$1.want)" \
	    "$$(printf "[xhci] FAIL\n[usbdisk] FAIL\n$$4")" || s=1; }; \
	export QEMU_USB_HC=qemu-xhci,p2=8,p3=4 QEMU_NO_EXT4=1; \
	( export QEMU_PROBES=usbdisk,disk; s=0; \
	USB_DRIVES="$$(for d in super high high2 full fifth; do printf ' %s=$(STICKS)/%s.img' $$d $$d; done)"; export USB_DRIVES; \
	r R1 "usb-storage,drive=super,port=1 usb-storage,drive=high,port=5 usb-storage,drive=high2,port=6 usb-hub,port=7 usb-storage,drive=full,port=7.1 usb-storage,drive=fifth,port=7.2" \
	    '[xhci] port=1 disk index=8 sectors=2049\n[xhci] port=9 disk index=9 sectors=1025\n[xhci] port=10 disk index=10 sectors=300\n[xhci] port=11.1 disk index=11 sectors=300\n[xhci] port=11.2 refused reason=25\n[usbdisk] fixed=3 removable=4\n[usbdisk] done\n[disk] i=8 name=usb0 sectors=2049 flags=removable\n[disk] i=11 name=usb3 sectors=300 flags=removable\n[disk] n=7 count=7' "disk reset"; \
	for d in super high high2 full fifth; do cmp $(STICKS)/$$d.img $(STICKS)/$$d.end || s=1; done; \
	exit $$s ) || s=1; \
	export QEMU_PROBES=usbdisk; \
	r R2 "fake:disk-cd fake:disk-empty fake:disk-4096 fake:disk-never fake:disk-late fake:disk-kbd" \
	    '[xhci] port=5 refused reason=28\n[xhci] port=6 refused reason=29\n[xhci] port=7 refused reason=30\n[xhci] port=8 refused reason=26\n[xhci] port=9 disk index=8 sectors=200\n[xhci] port=10 no-driver class=8 sub=6 proto=80\n[xhci] port=10 keyboard ep=0x0000000000000082\n[usbdisk] done' "removable=2"; \
	export USB_DRIVES="pulled=$(STICKS)/pulled.img" USB_SAID="disk-faults: disk: flush" \
	    USB_WAIT="[usbdisk] 8 n=2 s" USB_DO="device_del stick;wait [xhci] port=3 lost;sendkey a;sendkey b"; \
	r R3 "fake:disk-faults fake:disk-silent usb-storage,id=stick,drive=pulled usb-kbd" \
	    '[xhci] port=3 disk index=8 sectors=300\n[xhci] port=5 disk index=9 sectors=200\n[xhci] port=6 disk index=10 sectors=200\n[xhci] port=5 disk reset n=5\n[xhci] port=5 lost\n[xhci] port=6 disk reset n=2\n[xhci] port=6 lost\n[xhci] port=3 lost\n[xhci] hid-reports n=4 port=8\n[usbdisk] done' '[xhci] port=5 disk reset n=6\n[xhci] port=6 disk reset n=3'; \
	[ $$s = 0 ]
	@echo "[usbstorage] PASS: C1 to C3, R1 to R3"

# DDR-1235 P6: files on a USB stick (section 15.3). T1 and T2 run on the build host. In
# the boots YA to YC the first four disks on the USB are /usb0 to /usb3. No image may
# change.
UFAT := build/usbfat
smoke-usbfat: $(IMG) fat-image sfs-image
	@s=0; cc -g -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -iquote kernel -iquote kernel/drivers/blk -iquote kernel/drivers/usb -iquote kernel/include -o build/usb_vol_test \
	    tools/ci/usb_vol_test.c kernel/drivers/usb/usb_vol.c kernel/drivers/blk/blk_part.c && \
	    ASAN_OPTIONS=detect_leaks=0 build/usb_vol_test || s=1; \
	python3 tools/qemu_runner/usb_fat_image.py $(UFAT) $(USER_USBFAT_ELF) || exit 1; \
	export QEMU_USB_HC=qemu-xhci,p2=8,p3=4 QEMU_NO_EXT4=1 QEMU_FAT_IMG=$(UFAT)/root.img USB_IMAGES=$(UFAT); \
	r() { cp $(FAT_IMG) $(UFAT)/root.img; USB_DRIVES="$$(for d in $$2; do printf ' %s=$(UFAT)/%s.img' $$d $$d; done)"; export USB_DRIVES; \
	    USB_ONCE="$$(printf "$$5")" bash tools/qemu_runner/usb_gate.sh "$$1" $(IMG) "$$3" "$$(printf "$$4\nPRADYOS_USBFAT_DONE root=0 .\n"; cat $(UFAT)/$$1.want)" \
	    "$$(printf '[xhci] FAIL\nUSBFATTEST FAIL\nusbfat probe FAILED to load')" || s=1; \
	    for d in $$2; do cmp $(UFAT)/$$d.img $(UFAT)/$$d.end || s=1; done; }; \
	export QEMU_PROBES=usbfat TIMEOUT_S=150 USB_ORDER="PRADYOS_USBFAT_GO|[usb] /usb"; \
	r YA "mbr gpt whole fat16" "usb-storage,drive=mbr usb-storage,drive=gpt usb-storage,drive=whole usb-storage,drive=fat16" \
	    'PRADYOS_USBFAT_Y4 opened=4 same=1 .\nPRADYOS_USBFAT_Y2 wo=-30 rw=-30 trunc=-30 new=-30 newro=-30 rm=-30 mv=-30 out=-30 in=-30 ln=-30 dir=-30 mode=-30 own=-30 .\nPRADYOS_USBFAT_Y2S old=700 same=1 new=-2 here=0 sync=0 .\nPRADYOS_USBFAT_Y3 copy=7 cmap=1 cprot=0 map=-13 prot=-13 run=-13 .\nPRADYOS_USBFAT_Y1N open=-2 names=0 .\nPRADYOS_USBFAT_Y5V before=0 view=0 usb=-2 fat=0 .\nPRADYOS_USBFAT_Y5R view=0 usb=-2 fat=-2 up=-2 kid=0 kidrw=-30 new=-30 run=-13 .' \
	    '[usb] /usb0: FAT32 start=100000 sectors=90000 from=mbr\n[usb] /usb1: FAT32 start=140000 sectors=600000 from=gpt\n[usb] /usb2: FAT32 start=0 sectors=150001 from=disk\n[usb] /usb3: no FAT32 volume\n[usb] /usb0:\n[usb] /usb1:\n[usb] /usb2:'; \
	export QEMU_PROBES=usbfat2 USB_ORDER=; \
	r YB "sum1 sum2 past larger" "usb-storage,drive=sum1 usb-storage,drive=sum2 usb-storage,drive=past usb-storage,drive=larger" \
	    "$$(for i in 0 1 2 3; do printf 'PRADYOS_USBFAT_Y6 usb=%d r=-2 again=-2 names=0 .\\n' $$i; done)" \
	    '[usb] /usb0: no FAT32 volume\n[usb] /usb1: no FAT32 volume\n[usb] /usb2: no FAT32 volume\n[usb] /usb3: no FAT32 volume'; \
	export QEMU_PROBES=usbfat3 TIMEOUT_S=240 USB_WAIT=PRADYOS_USBFAT_PULL USB_DO="device_del stick"; \
	r YC "pulled zeros" "usb-storage,id=stick,drive=pulled usb-storage,drive=zeros fake:disk-slow fake:disk-badfat" \
	    'PRADYOS_USBFAT_Y6 usb=1 r=-2 again=-2 names=0 .\nPRADYOS_USBFAT_Y7 wr=4 sync=0 quick=1 waits=1 r=-5 .' \
	    '[usb] /usb0: FAT32 start=0 sectors=70000 from=disk\n[usb] /usb1: no FAT32 volume\n[usb] /usb2: FAT32 start=0 sectors=8000 from=disk\n[usb] /usb3: FAT32 start=0 sectors=12000 from=disk'; \
	if grep -a "disk: write" build/gatelogs/usb-YC.fake; then s=1; fi; \
	[ $$s = 0 ]
	@echo "[usbfat] PASS: T1, T2, Y1 to Y9"

smoke-usbkbd: $(IMG) fat-image sfs-image
	@echo "[usbkbd] USB HID keyboard gate (DDR-1165/1167): sendkey b -> qemu-xhci usb-kbd -> ps2kbd_feed -> SYS_INPUT_POLL..."
	@mkdir -p build/gatelogs
	@rm -f build/gatelogs/usbkbd.log /tmp/pusbkbd.sock
	@bash tools/qemu_runner/input_inject.sh build/gatelogs/usbkbd.log /tmp/pusbkbd.sock "PRADYOS_INPUT_WAIT" "b" &
	@timeout 90 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 \
	    -monitor unix:/tmp/pusbkbd.sock,server,nowait \
	    -serial file:build/gatelogs/usbkbd.log -display none -no-reboot || true
	@grep -qa "\[xhci\] FAIL" build/gatelogs/usbkbd.log && { echo "[usbkbd] FAIL:"; grep -a "\[xhci\]" build/gatelogs/usbkbd.log; exit 1; } || true
	@for l in "[xhci] configure-ep ep=0x0000000000000081 dci=3 cc=1" "[xhci] set-protocol cc=1" "[xhci] hid-armed" "[xhci] hid-report cc=1 mod=0 k0=5" "[xhci] hid-reports n=4" "PRADYOS_INPUT_OK b"; do \
	    grep -qaF "$$l" build/gatelogs/usbkbd.log || { echo "[usbkbd] FAIL -- missing: $$l"; grep -a "\[xhci\]\|PRADYOS_INPUT" build/gatelogs/usbkbd.log; exit 1; }; done
	@echo "[usbkbd] PASS -- a USB keypress reached ring 3 through the shared set-1 decoder; the interrupt-IN TRB is re-armed"

# DDR-1160 (Fix 4): a late virtio-blk completion must not wake a reused slot.
# Drives the driver's head/slot bookkeeping on a scratch struct (no device): a
# real 5 s completion stall cannot be produced on demand under QEMU.
# DDR-1208: arm Q also asserts the timed-out slot stays held until its late
# completion frees it (mutant Q1); arm B reads unit 0's boot sector and asserts
# the data passed through a slot's bounce, not the caller's page (mutant B1).
smoke-vblklate: $(IMG) fat-image sfs-image
	@echo "[vblklate] stale-head completion gate (DDR-1160)..."
	TIMEOUT_S=120 QEMU_PROBES=vblklate \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_VBLKLATE_OK held=1 done_stale=0 late=1 freed=1 done_real=1\nPRADYOS_VBLKBOUNCE via=1 sig=1')" \
	FORBIDDEN_SENTINEL="$$(printf 'VBLKLATE FAIL\nVBLKBOUNCE FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1170: per-task budgets. A sovereign probe spawns four budgeted agent
# tasks; every verdict is read from the kernel audit log (AR_BUDGET_KILL by pid).
# T: time (timing-dependent used, so only the kind is pinned); B: exactly the
# 52-byte start line + 4 x 1 KiB; A: the 4th action; C: the CONTROL completes
# unkilled and prints its DONE line.
smoke-taskbudget: $(IMG) fat-image sfs-image
	@echo "[taskbudget] per-task budget gate (DDR-1170)..."
	TIMEOUT_S=120 QEMU_PROBES=taskbudget \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_TASKBUDGET T=1/\n B=2/4148 A=3/4 C=none \nPRADYOS_BUDTASK_DONE task=bud-bytes')" \
	FORBIDDEN_SENTINEL="spawnfail" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1171: rollback on rejection. R (rollback task) must have its unlink, its
# write to an existing file, three changes of its ids (DDR-1222 A7), a change of
# its view and an id range (DDR-1225 §9.3, §11.2) refused, and its created
# file removed after
# the rejection, audited undone=1 failed=0. C (same create, no flag) is the
# control: rejection must neither roll it back nor delete its file.
smoke-rollback: $(IMG) fat-image sfs-image
	@echo "[rollback] rollback-on-rejection gate (DDR-1171)..."
	TIMEOUT_S=150 QEMU_PROBES=rollback \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_RBTASK task=rb-work create=12 unlink=-1 wexist=-1 ids=3 view=-1 range=-1\nPRADYOS_RBTASK task=rb-ctl create=12\nPRADYOS_ROLLBACK rj=0/0 R=1/0 rnew=gone C=none cnew=kept old=10 end')" \
	FORBIDDEN_SENTINEL="spawnfail" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

smoke-part: $(IMG) fat-image sfs-image
	@echo "[part] partition sub-device gate (DDR-1143 §4.1)..."
	@mkdir -p build/gatelogs
	KSHA=$$(sha256sum build/kernel.bin | cut -c1-16); KLEN=$$(stat -c %s build/kernel.bin); \
	S0=$$(( $$(stat -c %s $(IMG)) / 512 )); S1=$$(( $$(stat -c %s build/fat.img) / 512 )); S2=$$(( $$(stat -c %s build/sfs.img) / 512 )); \
	SERIAL_LOG=$(CURDIR)/build/gatelogs/part.log KEEP_SERIAL=1 \
	TIMEOUT_S=120 QEMU_NO_EXT4=1 QEMU_PROBES=part,kimg,disk \
	EXTRA_SENTINEL="$$(printf '[disk] i=0 name=virtio-blk sectors=%s flags=phys\n[disk] i=1 name=virtio-blk sectors=%s flags=phys\n[disk] i=2 name=virtio-blk sectors=%s flags=phys\n[disk] i=3 name=ramdisk sectors=512 flags=ramdisk\n[disk] i=4 name=part sectors=128 flags=part\n[disk] i=5 name=part sectors=320 flags=part\n[disk] i=6 name=trace sectors=320 flags=none\n[disk] n=7 count=7 efault=-14 install=-1' "$$S0" "$$S1" "$$S2")$$(printf '\n[kimg] src=bios len=%s sha=%s\n[part] mbr n=2 ok' "$$KLEN" "$$KSHA")$$(printf '\n[part] sig rc=-EINVAL\n[part] mk over=-EINVAL wrap=-EINVAL\n[part] off w=0 parent192=marker sector0=intact\n[part] bnd w128=-EINVAL r127x2=-EINVAL r127=0 neighbour=kept\n[part] wrap rc=-EINVAL\n[part] sfs format=0 mount=ok p1_dirty=0\n[part] trace plain=DDDLFSF txn=LFJFSF tail=ok setup=ok\n[part] virtio neg=1 flush=0 issued=ok=yes\nPRADYOS_PART_OK')" \
	FORBIDDEN_SENTINEL="$$(printf 'PART FAIL\n[kimg] refused\nKIMG FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1143 pieces 4-6: install onto a blank disk from the live ISO, read the
# disk back FROM THE HOST, then boot the INSTALLED disk alone under BIOS and
# UEFI and require the root to be the installed P2 carrying boot 1's nonce.
# A negative arm boots a foreign MBR and requires no root selection.
smoke-install: iso
	@echo "[install] install -> reboot gate (DDR-1143 sec.5/10.9)..."
	bash tools/qemu_runner/install_test.sh

# DDR-1201 (#115): a timer tick on a ZOMBIE that is still current on its CPU and
# that a collector on another CPU has already unlinked. Arm A proves that state
# was produced on both unlink paths (the reaper, and wait4's sched_destroy);
# arm B proves every tick sweep on it came back to its start.
#
# The kernel is REBUILT with ZANCHOR_TEST=1, so this gate is in no shard: every
# shard asserts that kernel.bin did not change while its gates ran (ci.yml). It
# runs in the `flag-gates` CI job. KCFLAGS is not a prerequisite of
# $(KERNEL_BIN), so a source is touched to force the rebuild (the rule at the
# top of this file). Both sentinels exist only in the flagged build: a stale
# default kernel fails this gate, it cannot pass it. The default kernel is put
# back afterwards and must come back with the hash it had.
#
# No FORBIDDEN_SENTINEL on purpose. Arm A's line carries the exact counts and
# arm B's line is printed only when arm A held and no sweep escaped, so every
# failure is a MISSING required line. That keeps the DDR-785 early exit: a green
# run stops as soon as both lines are in the log.
smoke-zanchor: $(IMG) fat-image sfs-image
	@echo "[zanchor] rebuilding the kernel with ZANCHOR_TEST=1 (DDR-1201)"
	@mkdir -p build/gatelogs
	@sha256sum $(KERNEL_BIN) | cut -d' ' -f1 > build/gatelogs/zanchor.default.sha
	touch kernel/proc/sched.c
	$(MAKE) image ZANCHOR_TEST=1 ZANCHOR_RING_MAX=$(ZANCHOR_RING_MAX)
	SERIAL_LOG=$(CURDIR)/build/gatelogs/zanchor.log KEEP_SERIAL=1 \
	TIMEOUT_S=120 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ZANCHOR_A reap_hit=8 destroy_hit=8\nPRADYOS_ZANCHOR_B escaped=0')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG) ; \
	  rc=$$? ; \
	  grep -a '\[zanchor\]\|PRADYOS_ZANCHOR\|ZANCHOR FAIL' build/gatelogs/zanchor.log || true ; \
	  echo "[zanchor] restoring the default kernel" ; \
	  touch kernel/proc/sched.c ; \
	  $(MAKE) image || rc=1 ; \
	  h=$$(sha256sum $(KERNEL_BIN) | cut -d' ' -f1) ; \
	  [ "$$h" = "$$(cat build/gatelogs/zanchor.default.sha)" ] || \
	    { echo "[zanchor] FAIL: the default kernel did not come back with its hash"; rc=1; } ; \
	  exit $$rc


# DDR-1200 sec.7 (C1.4 P5a): kernel RCU, arms RA (no node changes under a reader
# across RCU_T_SWAPS grace periods), RB (every section is longer than a tick,
# so it is RA with IF-off sections) and RC (a reader ran on every ticking CPU).
# Like smoke-zanchor, the kernel is REBUILT with a flag, so the gate is in no
# shard and runs in ci.yml's `flag-gates` job; the default kernel is put back
# and must come back with its hash. The FORBIDDEN lines of sec.7 ("[rcu] stall",
# "RCU FAIL") are counted into arm A's line instead (stalls=0 fails=0): the
# match is exact, so either one fails the gate, and the DDR-785 early exit is
# kept (a FORBIDDEN_SENTINEL would turn it off).
smoke-rcu: $(IMG) fat-image sfs-image
	@echo "[rcu] rebuilding the kernel with RCU_TORTURE=1 (DDR-1200)"
	@mkdir -p build/gatelogs
	@sha256sum $(KERNEL_BIN) | cut -d' ' -f1 > build/gatelogs/rcu.default.sha
	touch kernel/proc/rcu.c
	$(MAKE) image RCU_TORTURE=1 RCU_T_SWAPS=$(RCU_T_SWAPS)
	SERIAL_LOG=$(CURDIR)/build/gatelogs/rcu.log KEEP_SERIAL=1 \
	TIMEOUT_S=420 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_RCU_A swaps=$(RCU_T_SWAPS) poison_seen=0 cpus=4 stalls=0 fails=0 aborted=0\nPRADYOS_RCU_C seen_cpus=4\nPRADYOS_RCU_D tick_lock=0 sweeps_ok=1\nPRADYOS_RCU_E woke=20 late_ok=1 sat_armed=80 sat_woke=80 sat_late_ok=1 sat_acts_ok=1 rewait_ok=20 hol_ok=1 churn_ok=1 rq_woke_ok=1 rq_late_ok=1 rq_contended_ok=1 aborted=0\nPRADYOS_RCU_F rounds=500 bad_node=0 hold_rounds=20 stalls=0 fails=0')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG) ; \
	  rc=$$? ; \
	  grep -a '\[rcu\]\|PRADYOS_RCU\|RCU FAIL' build/gatelogs/rcu.log || true ; \
	  echo "[rcu] restoring the default kernel" ; \
	  touch kernel/proc/rcu.c ; \
	  $(MAKE) image || rc=1 ; \
	  h=$$(sha256sum $(KERNEL_BIN) | cut -d' ' -f1) ; \
	  [ "$$h" = "$$(cat build/gatelogs/rcu.default.sha)" ] || \
	    { echo "[rcu] FAIL: the default kernel did not come back with its hash"; rc=1; } ; \
	  exit $$rc

# DDR-1190 A1.12 point 11: this boot also runs the swap probes (smoke-swapent's
# roles). Arm N3's LOCKDEP half: ledger_sign into a swapped-out buffer returns
# 58 with no `[uaccess] copy under spinlock` report (mutant M14c reddens it).
# QEMU_RNG=1 gives the swap key a source (rng_bytes fails closed).
# DDR-1209 (C1.4): lock-order checking. The kernel is REBUILT with LOCKDEP=1 and
# runs the thread probe on four CPUs under the checker, so, like smoke-rcu, the
# gate is in no shard and runs in ci.yml's `flag-gates` job; the default kernel
# is put back and must come back with its hash. Arms LB-LE are exact lines from
# the boot self-test. Arm LA is the "[lockdep] final" line: at about 240 s the
# ldsum thread freezes the checker (nothing is counted after it) and prints the
# frozen counters, so that line is the state at the end of the run (CodeRabbit
# on #152). It must exist, it must come after PRADYOS_THREAD_DONE (the freeze
# came after the workload), and it must show no inversion, recursion, unmatched
# release, untracked lock or overflow, and the documented heap -> PMM edge
# recorded (hp=1, the vacuity witness). A real inversion or recursion also
# prints a FORBIDDEN line (not in GLOBAL_FORBIDDEN: only this build can print
# it). On a failed boot boot_test.sh keeps the log as lockdep.log.fail-<pid>,
# and arm LA is read from that capture. A failed LOCKDEP=1 build restores the
# default kernel before failing.
# DDR-1183 A2: the kernel window is 4 MiB (PT_HI + PT_HI2). No shipped kernel
# reaches the second PT page yet, so this gate builds one that does
# (PTSPAN_PROBE=1: a 1 MiB BSS pad, __bss_end past 0x600000; BSS only, so
# kernel.bin is unchanged) and boots it on BOTH paths: BIOS from the disk image
# (stage2.asm PT_HI2) and UEFI from the ESP under OVMF (loader.c pt_hi2). Each
# boot must print PRADYOS_PTSPAN hi=1 rw=1 nx=1 ok=1 and pass the W^X audit,
# which since A2 walks both PT pages and both identity-alias PD entries. It
# rebuilds the kernel, so it runs in ci.yml's flag-gates job, not a shard.
smoke-ptspan: $(IMG) esp-image
	@echo "[ptspan] rebuilding the kernel with PTSPAN_PROBE=1 (DDR-1183 A2)"
	@mkdir -p build/gatelogs
	@sha256sum $(KERNEL_BIN) | cut -d' ' -f1 > build/gatelogs/ptspan.default.sha
	touch kernel/mm/vmm.c
	$(MAKE) image esp-image PTSPAN_PROBE=1 || { echo "[ptspan] FAIL: the PTSPAN_PROBE=1 build failed; restoring the default kernel"; \
	  touch kernel/mm/vmm.c ; $(MAKE) image esp-image ; exit 1; }
	rc=0 ; \
	SERIAL_LOG=$(CURDIR)/build/gatelogs/ptspan_bios.log KEEP_SERIAL=1 TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_PTSPAN end=\n[wx] kernel W^X OK')" \
	FORBIDDEN_SENTINEL="$$(printf 'kernel W^X FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG) || rc=1 ; \
	SERIAL_LOG=$(CURDIR)/build/gatelogs/ptspan_uefi.log KEEP_SERIAL=1 TIMEOUT_S=90 QEMU_UEFI=1 \
	EXTRA_SENTINEL="$$(printf '[uefi] handoff\nPRADYOS_PTSPAN end=\n[wx] kernel W^X OK')" \
	FORBIDDEN_SENTINEL="$$(printf 'kernel W^X FAIL\n[uefi] FATAL')" \
	    bash tools/qemu_runner/boot_test.sh $(ESP_IMG) || rc=1 ; \
	for arm in bios uefi; do \
	  L=build/gatelogs/ptspan_$$arm.log ; \
	  [ -f $$L ] || L=$$(ls -t build/gatelogs/ptspan_$$arm.log.fail-* 2>/dev/null | head -1) ; \
	  L=$${L:-/dev/null} ; \
	  p=$$(grep -a 'PRADYOS_PTSPAN end=' $$L | head -1 | tr -d '\r') ; echo "[ptspan] $$arm: $$p" ; \
	  case "$$p" in *" hi=1 rw=1 nx=1 ok=1"*) ;; \
	    *) echo "[ptspan] FAIL: arm $$arm, the second PT page of the kernel window is not mapped RW+NX and usable (want hi=1 rw=1 nx=1 ok=1)"; rc=1 ;; esac ; \
	done ; \
	echo "[ptspan] restoring the default kernel" ; \
	touch kernel/mm/vmm.c ; \
	$(MAKE) image esp-image || rc=1 ; \
	h=$$(sha256sum $(KERNEL_BIN) | cut -d' ' -f1) ; \
	[ "$$h" = "$$(cat build/gatelogs/ptspan.default.sha)" ] || \
	  { echo "[ptspan] FAIL: the default kernel did not come back with its hash"; rc=1; } ; \
	[ $$rc = 0 ] && echo "[ptspan] PASS — BIOS and UEFI arms, the 4 MiB kernel window's second PT page mapped RW+NX and used" ; \
	exit $$rc

smoke-lockdep: $(IMG) fat-image sfs-image
	@echo "[lockdep] rebuilding the kernel with LOCKDEP=1 (DDR-1209)"
	@mkdir -p build/gatelogs
	@sha256sum $(KERNEL_BIN) | cut -d' ' -f1 > build/gatelogs/lockdep.default.sha
	touch kernel/proc/lockdep.c
	$(MAKE) image LOCKDEP=1 || { echo "[lockdep] FAIL: the LOCKDEP=1 build failed; restoring the default kernel"; \
	  touch kernel/proc/lockdep.c ; $(MAKE) image ; exit 1; }
	SERIAL_LOG=$(CURDIR)/build/gatelogs/lockdep.log KEEP_SERIAL=1 \
	TIMEOUT_S=300 QEMU_SMP=4 QEMU_PROBES=thread,swap QEMU_RNG=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_LOCKDEP_B inv=1\nPRADYOS_LOCKDEP_C inv=1\nPRADYOS_LOCKDEP_D overlap=1 inv=0\nPRADYOS_LOCKDEP_E cross=1 inv=1\nPRADYOS_THREAD_DONE\nPRADYOS_SWAP_N3 keygen=\nevict=0 count=1 sign=58 dom=1\nPRADYOS_SWAP_MAIN_DONE')" \
	FORBIDDEN_SENTINEL="$$(printf 'LOCKDEP INVERSION\nLOCKDEP RECURSION\n[uaccess] copy under spinlock\nSURVIVED')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG) ; \
	  rc=$$? ; \
	  L=build/gatelogs/lockdep.log ; \
	  [ -f $$L ] || L=$$(ls -t build/gatelogs/lockdep.log.fail-* 2>/dev/null | head -1) ; \
	  L=$${L:-/dev/null} ; \
	  grep -a '\[lockdep\]\|PRADYOS_LOCKDEP\|LOCKDEP ' $$L || true ; \
	  s=$$(grep -a '\[lockdep\] final ' $$L | tail -1 | tr -d '\r') ; \
	  nf=$$(grep -an '\[lockdep\] final ' $$L | tail -1 | cut -d: -f1) ; \
	  nd=$$(grep -an 'PRADYOS_THREAD_DONE' $$L | tail -1 | cut -d: -f1) ; \
	  if [ -z "$$s" ] ; then \
	    echo "[lockdep] FAIL: arm LA, no final summary (the checker never froze)"; rc=1 ; \
	  else \
	    [ -n "$$nd" ] && [ "$$nf" -gt "$$nd" ] || \
	      { echo "[lockdep] FAIL: arm LA, the checker froze before the workload ended (final line $$nf, done line $${nd:-none})"; rc=1; } ; \
	    for kv in inv=0 rec=0 unmatched=0 untracked=0 ovf=0 hp=1; do \
	      case " $$s " in *" $$kv "*) ;; \
	        *) echo "[lockdep] FAIL: arm LA, the final summary lacks $$kv"; rc=1 ;; esac ; \
	    done ; \
	  fi ; \
	  echo "[lockdep] restoring the default kernel" ; \
	  touch kernel/proc/lockdep.c ; \
	  $(MAKE) image || rc=1 ; \
	  h=$$(sha256sum $(KERNEL_BIN) | cut -d' ' -f1) ; \
	  [ "$$h" = "$$(cat build/gatelogs/lockdep.default.sha)" ] || \
	    { echo "[lockdep] FAIL: the default kernel did not come back with its hash"; rc=1; } ; \
	  exit $$rc

smoke-rqfree: $(IMG) fat-image sfs-image
	@echo "[rqfree] TCB-freed-while-queued gate (DDR-996)..."
	@mkdir -p build/gatelogs
	SERIAL_LOG=$(CURDIR)/build/gatelogs/rqfree.log KEEP_SERIAL=1 \
	TIMEOUT_S=120 QEMU_PROBES=rqfree \
	EXTRA_SENTINEL="PRADYOS_RQFREE_OK" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@grep -qa 'RQFREE FAIL' build/gatelogs/rqfree.log && { echo "[rqfree] FAIL — arm B:"; grep -a 'RQFREE FAIL\|BAD link\|leaked=' build/gatelogs/rqfree.log; exit 1; } || true
	@l=$$(grep -ao '\[rqfree\] leaked=[0-9]*' build/gatelogs/rqfree.log | tail -1 | sed 's/.*leaked=//'); \
	 [ -n "$$l" ] || { echo "[rqfree] FAIL — arm B never reported"; exit 1; }; \
	 [ "$$l" -eq 0 ] || { echo "[rqfree] FAIL — arm B: $$l freed TCBs are STILL referenced by a runqueue"; exit 1; }
	@c=$$(grep -ao '\[rqfree\] made=[0-9]* caught=[0-9]*' build/gatelogs/rqfree.log | tail -1 | sed 's/.*caught=//'); \
	 [ -n "$$c" ] || { echo "[rqfree] FAIL — probe never reported"; tail -20 build/gatelogs/rqfree.log; exit 1; }; \
	 [ "$$c" -gt 0 ] || { echo "[rqfree] FAIL — arm A: caught=0, the probe is no longer reproducing the freed-while-queued window; this gate would pass vacuously"; exit 1; }; \
	 echo "[rqfree] PASS — arm A caught=$$c freed-while-queued TCBs, arm B queues intact"

# DDR-1156 §4: virtio-blk slot-wait timeout must unlink the giving-up thread.
# The probe occupies all 8 request slots on a blank scratch disk (the LAST
# virtio-blk unit, from QEMU_BLKSCRATCH), spawns a 9th submitter which enqueues
# on the slot wait list and times out, then asserts the list is clean. The fix
# unlinks the timed-out thread; without it slot_head still points at the departed
# TCB. Secondary instrument notblocked= counts wakes that popped a non-BLOCKED
# waiter (NON-NEGOTIABLE 3): must be 0. Mutant M1 (remove the unlink) -> clean=0.
smoke-blkslot: $(IMG) fat-image sfs-image
	@echo "[blkslot] slot-wait timeout unlink gate (DDR-1156)..."
	@mkdir -p build/gatelogs
	@# blank 1 MiB scratch disk — nothing mounts it, so forcing slot-fixtures
	@# on it cannot interfere with the boot/fat/sfs roots.
	@dd if=/dev/zero of=build/blkslot.img bs=1M count=1 status=none
	SERIAL_LOG=$(CURDIR)/build/gatelogs/blkslot.log KEEP_SERIAL=1 \
	TIMEOUT_S=120 QEMU_PROBES=blkslotwait,iosched QEMU_BLKSCRATCH=1 QEMU_NO_EXT4=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_BLKSLOT clean=1 notblocked=0\nPRADYOS_IOS_I1 order=0,1,2 .\nPRADYOS_IOS_I0 order=3,1,4,0,2 .\nPRADYOS_IOS_I2 order=1,2,3,4,0,5 .\nPRADYOS_IOS clean=1 err=0 .')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_BLKSLOT clean=0\nPRADYOS_IOS FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@l=$$(grep -ao 'PRADYOS_BLKSLOT clean=[0-9]* notblocked=[0-9]* t9=[0-9]*' build/gatelogs/blkslot.log | tail -1); \
	 [ -n "$$l" ] || { echo "[blkslot] FAIL — probe never reported"; tail -20 build/gatelogs/blkslot.log; exit 1; }; \
	 echo "$$l" | grep -q 't9=1' || { echo "[blkslot] FAIL — the 9th submitter did not time out with -EIO ($$l); the slot-wait path was not exercised, gate would be vacuous"; exit 1; }; \
	 b=$$(grep -ao 'PRADYOS_BLKSLOT_B cleanb=[0-9]* t10=[0-9]*' build/gatelogs/blkslot.log | tail -1); \
	 [ "$$b" = "PRADYOS_BLKSLOT_B cleanb=1 t10=1" ] || { echo "[blkslot] FAIL — arm B (DDR-1156 §8, no-sleep return): '$$b' (want cleanb=1 t10=1)"; exit 1; }; \
	 echo "[blkslot] PASS — $$l; DDR-1219 A1 iosched I1 I0 I2 and clean"

smoke-yieldstall: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	@# DDR-994 §8: `[yieldstall]` is NO LONGER in GLOBAL_FORBIDDEN (see
	@# boot_test.sh for why — one 5 s wait is not yet shown to be fatal). This
	@# gate deliberately PROVOKES a stall, so it asserts the sentinel is
	@# PRESENT; nothing about it depends on the global list any more.
	SERIAL_LOG=$(CURDIR)/build/gatelogs/yieldstall.log KEEP_SERIAL=1 \
	TIMEOUT_S=120 QEMU_PROBES=yieldstall \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_YIELDSTALL_RELEASED\nPRADYOS_YIELDSTALL_WAITER_DONE')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@grep -qa '\[yieldstall\] site=selftest' build/gatelogs/yieldstall.log || { echo "[yieldstall] FAIL — arm A: reporter never fired"; tail -20 build/gatelogs/yieldstall.log; exit 1; }
	@n=$$(grep -ac '\[yieldstall\] site=selftest' build/gatelogs/yieldstall.log); \
	 test "$$n" -eq 1 || { echo "[yieldstall] FAIL — arm A: reporter fired $$n times, must be exactly 1 (once per wait, not per spin)"; exit 1; }
	@grep -qa '\[yieldstall\] site=mnt_lock' build/gatelogs/yieldstall.log || { echo "[yieldstall] FAIL — arm B: the detector is NOT wired to mnt_lock (arm A can pass without this)"; grep -a yieldstall build/gatelogs/yieldstall.log; exit 1; }
	@echo "[yieldstall] PASS — reporter fires once (arm A) AND is wired to mnt_lock (arm B)"

smoke-nethammer: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	SERIAL_LOG=$(CURDIR)/build/gatelogs/nethammer.log KEEP_SERIAL=1 \
	TIMEOUT_S=240 QEMU_SMP=4 QEMU_PROBES=nethammer \
	EXTRA_SENTINEL="$$(printf 'net hammer spawned=2/2\nPRADYOS_NETHAMMER_OK\nconn_err=0')" \
	FORBIDDEN_SENTINEL="$$(printf 'NETHAMMER FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@n=$$(grep -ao 'PRADYOS_NETHAMMER_OK pid=[0-9]*' build/gatelogs/nethammer.log \
	      | sort -u | wc -l); \
	 test "$$n" -eq 2 || { echo "[nethammer] FAIL — $$n distinct pid(s) reported OK, need exactly 2;"; \
	   echo "  one instance completing is a single-CPU run wearing a green result (DDR-990)."; \
	   grep -a 'NETHAMMER' build/gatelogs/nethammer.log | tail -10; exit 1; }
	@# DDR-990 §13 (CodeRabbit, PR #14). Two distinct PIDs prove two instances
	@# FINISHED; they do not prove the two ever ran on different CPUs. QEMU_SMP=4
	@# offers four vCPUs, it does not place threads. A two-CPU race probe whose
	@# instances both ran on one CPU is a green gate testing nothing — exactly the
	@# "false confidence in the race fix" the review named.
	@python3 tools/qemu_runner/nethammer_check.py build/gatelogs/nethammer.log \
	 || { grep -a 'PRADYOS_NETHAMMER_OK' build/gatelogs/nethammer.log; exit 1; }
	@echo "[nethammer] PASS — 2 distinct pids on >=2 distinct CPUs, 40,000 connect/close pairs, conn_err=0"

# DDR-1215 P1 (Amendment 1): gate-only probes come from build/probes.pack over
# fw_cfg, checked against pins in kernel.bin. Four boots, each selecting hkdf
# and x25519 so both call sites run:
#   P    real pack: both probes load and pass.
#   PX   one byte of hkdftest flipped: refused on hash, x25519 still runs.
#   PX2  hkdftest's table length one sector over its pin: refused on LENGTH,
#        which is what tells a correct loader from one that trusts the table
#        (that one hashes the longer span and says why=hash).
#   PA   no pack: both skip, and nothing tries to load an empty image.
# PX/PX2 print '[probe] REFUSED' on purpose, so they drop exactly that one
# global entry (GLOBAL_FORBIDDEN_ALLOW, A1.5) and REQUIRE the specific line.
# Vacuity: on the tree before P1 no '[probe]' line exists, so every arm is red
# on its first required line. Mutants K1 (PX), K2 (PX2), K3 (PA): DDR-1215 A1.6.
smoke-probepack: $(IMG) fat-image sfs-image
	@echo "[probepack] arm P (real pack)"
	TIMEOUT_S=90 QEMU_PROBES=hkdf,x25519 QEMU_PROBEPACK=build/probes.pack \
	EXTRA_SENTINEL="$$(printf '[probe] pack ok n=139\nPRADYOS_HKDF_VECTORS_OK\nPRADYOS_X25519_VECTORS_OK')" \
	FORBIDDEN_SENTINEL="$$(printf '[probe] skip\n[probe] LOADFAIL\nHKDF FAIL\nX25519 FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[probepack] arm PX (hkdftest byte flipped)"
	TIMEOUT_S=90 QEMU_PROBES=hkdf,x25519 QEMU_PROBEPACK=build/probes_px.pack \
	GLOBAL_FORBIDDEN_ALLOW='[probe] REFUSED' \
	EXTRA_SENTINEL="$$(printf '[probe] REFUSED hkdftest why=hash\nPRADYOS_X25519_VECTORS_OK')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_HKDF_VECTORS_OK\n[probe] REFUSED x25519test\n[probe] skip\n[probe] LOADFAIL\nX25519 FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[probepack] arm PX2 (hkdftest table length over its pin)"
	TIMEOUT_S=90 QEMU_PROBES=hkdf,x25519 QEMU_PROBEPACK=build/probes_px2.pack \
	GLOBAL_FORBIDDEN_ALLOW='[probe] REFUSED' \
	EXTRA_SENTINEL="$$(printf '[probe] REFUSED hkdftest why=len\nPRADYOS_X25519_VECTORS_OK')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_HKDF_VECTORS_OK\n[probe] REFUSED x25519test\n[probe] skip\n[probe] LOADFAIL\nX25519 FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[probepack] arm PA (no pack)"
	TIMEOUT_S=90 QEMU_PROBES=hkdf,x25519 QEMU_PROBEPACK=none \
	EXTRA_SENTINEL="$$(printf '[probe] pack absent\n[probe] skip hkdftest\n[probe] skip x25519test\n[probe] skip wxviol\n[probe] skip systest\n[probe] skip fputest\nPRISM_READY')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_HKDF_VECTORS_OK\nPRADYOS_X25519_VECTORS_OK\nPRADYOS_MUSL_OK\n[probe] LOADFAIL\n[probe] pack ok')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[probepack] PASS: arms P, PX, PX2, PA"

smoke-hkdf: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_PROBES=hkdf \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_HKDF_VECTORS_OK')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_HKDF_STUB\nHKDF FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-820 X25519 vectors (RFC 7748). Five checks; the commutativity one
# (a*(b*G) == b*(a*G)) depends on NO published constant and is what makes this
# gate robust against the constants below being recalled rather than fetched.
#
# What this gate does NOT assert: constant-time execution. See DDR-820 — an
# implementation can pass every vector here and still leak the private key
# through timing, and QEMU under TCG cannot observe that.
smoke-x25519: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_PROBES=x25519 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_X25519_VECTORS_OK')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_X25519_STUB\nX25519 FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)


# DDR-812 metric lockbox. Arms A/B/C only — arm D (ring 3 cannot write the
# page) is already gated by smoke-metric, whose probe stores to
# METRIC_USER_VA and whose gate pins the fault to cr2=...040, i.e. offset 64,
# which is exactly where the lockbox record begins. Duplicating it here would
# add a second probe for one property and a second way for them to disagree.
smoke-lockbox: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_PROBES=lockbox \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_LOCKBOX_OK')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_LOCKBOX_STUB\nLOCKBOX FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-816 entropy. A gate cannot prove randomness; these arms assert what it
# CAN prove. The likeliest real bug is a driver that appears to work and
# returns the same buffer every time, so the kernel self-test draws twice and
# compares byte-for-byte. Asserting "the call returned 0" would pass against a
# stub that memsets zero.
#
# Every OTHER gate boots with no entropy device, so the suite collectively
# exercises the fail-closed path: if rng_bytes() wrongly returned success with
# zeros, the self-test would print PRADYOS_RNG_STUB and GLOBAL_FORBIDDEN would
# fail all of them.
smoke-rng: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_RNG=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_RNG_OK')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_RNG_STUB\nRNG FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)






# DDR-763 B+tree churn gate: 40x create+write(64K)+unlink of the same path on the
# SFS root drives the inode-entry B+tree well past its first leaf split
# (SFS_LEAF_MAX=14) — coverage no prior gate had. Proves the tree is sound (the
# "B+tree bug" was actually the 1 MiB per-thread write budget; see DDR-763).
smoke-sfs-btree: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf '[sfs] btree churn OK\n[sfs] badnode N1 ok=1 .\n[sfs] badnode N2 ok=1 .\n[sfs] badnode N3 ok=1 .\n[sfs] badnode N4 ok=1 .\n[sfs] badnode N5 ok=1 .\n[sfs] badnode N6 ok=1 .\n[sfs] badnode N7 ok=1 .\n[sfs] badnode N8 ok=1 .\n[sfs] badnode N9 ok=1 .\n[sfs] badnode N10 ok=1 .\n[sfs] full E1 ok=1 \n[sfs] full E2 ok=1 \n[sfs] full E3 ok=1 \n[sfs] full E4 ok=1 \n[sfs] full E5 ok=1 \n[sfs] full E6 ok=1 \n[sfs] full E7 ok=1 \n[sfs] counts V1 ok=1 \n[sfs] counts V2 ok=1 \n[sfs] counts V3 ok=1 \n[sfs] counts V4 ok=1 \n[sfs] counts V5 ok=1 \n[sfs] counts V6 ok=1 \n[sfs] counts V7 ok=1 \n[sfs] access A1 ok=1 \n[sfs] access A2 ok=1 \n[sfs] access A3 ok=1 \n[sfs] access A4 ok=1 ')" \
	FORBIDDEN_SENTINEL="$$(printf 'btree churn FAIL\n[sfs] badnode FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-824 / OPEN-10 reproduction surface. Same probe, -smp 4.
#
# NOT in the shard matrix yet, and the reason is not squeamishness: OPEN-10 has
# hit ~2 of the last 4 CI runs under -smp 4, so registering this now would make
# CI red on a known-open defect and block every unrelated promotion behind it.
# It exists so the defect can be reproduced ON DEMAND with the diagnosis the
# DDR-824 harness change now prints. Register it the moment OPEN-10 is fixed —
# at that point a red here is a regression, which is what a gate is for.
#
# TIMEOUT_S=180, not 90: measured on a WSL2/TCG host, 16 of 20 runs at -smp 4
# exceeded 90 s WITHOUT failing (they never printed OK or FAIL). Three extra
# vCPUs multiply emulation work without adding host parallelism. A 90 s window
# here would measure the host, not the kernel.
smoke-sfs-btree-smp4: $(IMG) fat-image sfs-image
	TIMEOUT_S=180 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[sfs] btree churn OK')" \
	FORBIDDEN_SENTINEL="btree churn FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-762-v2 SFS free-space GC gate: 300x create+write(64K)+unlink on the SFS root.
# Without the free-extent-run reclaim the ~4800 data blocks exceed the ~4096-block
# volume and a write past the disk fails; with reclaim each unlink's 16-block run
# is reused (exact fit) -> all 300 succeed. Proves snapshot-safe contiguous reuse.
smoke-sfs-gc: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 EXTRA_SENTINEL="$$(printf '[sfs] free-space GC OK')" \
	FORBIDDEN_SENTINEL="free-space GC FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# MSI-X distribution gate (DDR-714C3): the blk vectors target APs; a disk
# completion handler provably ran on a non-BSP CPU while the FS phase's actual
# I/O all still passes (correctness under cross-CPU completion).
smoke-msixap: $(IMG) fat-image sfs-image
	TIMEOUT_S=180 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[blk] msix on AP OK\n[sfs] lz4+tags compress/readback/tag OK')" \
	FORBIDDEN_SENTINEL="msix on AP FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# SMP locking gate (ADR-030 stage 1): each AP allocates+frees a PMM page and a
# slab object through the new subsystem spinlocks before parking; all three must
# report locks OK (and none FAIL) alongside full bring-up.
smoke-smplock: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[smp] cpu 1 locks OK\n[smp] cpu 2 locks OK\n[smp] cpu 3 locks OK\n[smp] cpus online=4/4')" \
	FORBIDDEN_SENTINEL="locks FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Per-CPU identity gate (ADR-030 stage 2, DDR-SMP-2): the BSP and every AP
# record + round-trip their percpu entry (LAPIC-ID-indexed this_cpu()).
smoke-percpu: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[percpu] bsp idx=\n[smp] cpu 1 percpu OK\n[smp] cpu 2 percpu OK\n[smp] cpu 3 percpu OK')" \
	FORBIDDEN_SENTINEL="percpu FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# SWAPGS gate (ADR-030 stage 3a, DDR-SMP-3a): the %gs:0 percpu self-pointer must
# round-trip from a ring-3-entered syscall (only true when the SWAPGS discipline
# on syscall/isr/usermode transitions is balanced) AND from every parked AP.
smoke-swapgs: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[percpu] gs OK (syscall ctx)\n[smp] cpu 1 percpu OK\n[smp] cpu 2 percpu OK\n[smp] cpu 3 percpu OK\n[smp] cpus online=4/4')" \
	FORBIDDEN_SENTINEL="$$(printf 'gs FAIL\npercpu FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# AP work-dispatch gate (ADR-030 stage 3c-alpha, DDR-SMP-3c-alpha): the BSP
# posts a job to each idle AP's mailbox + wake IPI (vector 49); every AP runs
# it and reports, then the BSP confirms all mailboxes drained.
smoke-smpjob: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[smp] cpu 1 job OK\n[smp] cpu 2 job OK\n[smp] cpu 3 job OK\n[smp] jobs done=3')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Cross-CPU wake gate (ADR-030 3c-locks-1): a BSP thread blocks; an AP job
# sched_unblocks it (atomic CAS, no ring lock needed for state-only
# transitions); it resumes on the (spinlocked) BSP scheduler.
smoke-crosswake: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[smp] cross-wake waiting\n[smp] cross-wake OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Per-CPU scheduler-state gate (ADR-030 stage 3b, DDR-SMP-3b): current_thread +
# the SYSCALL kstack now live at %gs:8/%gs:16; the probe verifies the running
# thread resolves through percpu from ring-3 syscall context.
smoke-percpu-sched: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[percpu] current OK (syscall ctx)\n[percpu] gs OK (syscall ctx)\n[smp] cpus online=4/4')" \
	FORBIDDEN_SENTINEL="$$(printf 'current FAIL\ngs FAIL\npercpu FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Layer-7 visual-richness gate (DDR-712): the compositor renders a per-ambiance
# particle field (NIGHT stars at boot) over the background and frosted-glass agent
# cards, announcing PRADYOS_PARTICLES_OK + PRADYOS_GLASS_OK on its first render.
# Client-driven (no QMP); needs the GPU.
smoke-visual: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_GPU=1 EXTRA_SENTINEL="$$(printf 'PRADYOS_PARTICLES_OK\nPRADYOS_GLASS_OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Layer-7 title+close gate (DDR-715): windows carry title strings (ALPHA/BETA/
# GAMMA) and a close box; the harness clicks window C (GAMMA)'s close box via QMP
# -> the sovereign compositor SYS_SURFACE_CLOSEs it (PRADYOS_WM_CLOSE) and the
# shrink detector repaints (PRADYOS_SURFACE_GONE). Needs GPU + tablet.
smoke-wmclose: $(IMG) fat-image sfs-image
	@echo "[wmclose] title + close-button gate: boot(GPU+tablet) + QMP click GAMMA's close box..."
	@rm -f build/wmclose.log /tmp/pwmclose.sock
	@# DDR-1028: wait for PRADYOS_INPUT_READY, not PRADYOS_AMBIANCE_OK. Ambiance
	@# is printed at compositor.c:1184 with the comment "loop is about to start"
	@# and says nothing about the pointer being serviced. Measured on a failing
	@# run of this very gate: ambiance at t=5500, mpoll STILL 0 at t=6000, first
	@# poll at t=6500 -- so a full second of injected clicks went into a
	@# compositor that had not read the pointer once. GAMMA's own 4 s grace
	@# (surfacetest.c:209) expired inside that gap, and the 45 retries then
	@# clicked a window that no longer existed, which this gate reported as
	@# "close box click did not close".
	@GEOM_TITLE=GAMMA GEOM_FIELD=close bash tools/qemu_runner/mouse_inject.sh build/wmclose.log /tmp/pwmclose.sock PRADYOS_INPUT_READY "PRADYOS_WM_CLOSE id=" &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) -device virtio-tablet-pci \
	    -qmp unix:/tmp/pwmclose.sock,server,nowait \
	    -serial file:build/wmclose.log -display none -no-reboot || true
	@grep -q PRADYOS_TITLE_OK build/wmclose.log || { echo "[wmclose] FAIL — titles not set"; tail -20 build/wmclose.log; exit 1; }
	@grep -q "PRADYOS_WM_CLOSE id=2" build/wmclose.log || { echo "[wmclose] FAIL — close box click did not close"; tail -20 build/wmclose.log; exit 1; }
	@grep -q PRADYOS_SURFACE_GONE build/wmclose.log || { echo "[wmclose] FAIL — no recomposite after close"; tail -20 build/wmclose.log; exit 1; }
	@echo "[wmclose] PASS — $$(grep -a PRADYOS_WM_CLOSE build/wmclose.log | head -1)"

# Layer-7 minimize gate (DDR-717): the mouse injector clicks B's min box (QMP),
# the window vanishes from the composite (PRADYOS_WM_MIN), then the key injector
# (waiting on PRADYOS_WM_MIN over the HMP monitor) sends Super+R -> restore-all
# (PRADYOS_WM_RESTORE). Needs GPU + tablet + monitor.
smoke-wmmin: $(IMG) fat-image sfs-image
	@echo "[wmmin] minimize gate: boot(GPU+tablet) + QMP click B's min box + sendkey Super+R..."
	@rm -f build/wmmin.log /tmp/pwmmin.sock /tmp/pwmminh.sock
	@GEOM_TITLE=BETA GEOM_FIELD=min bash tools/qemu_runner/mouse_inject.sh build/wmmin.log /tmp/pwmmin.sock PRADYOS_AMBIANCE_OK PRADYOS_WM_MIN &
	@bash tools/qemu_runner/input_inject.sh build/wmmin.log /tmp/pwmminh.sock PRADYOS_WM_MIN "meta_l-r" &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) -device virtio-tablet-pci \
	    -qmp unix:/tmp/pwmmin.sock,server,nowait \
	    -monitor unix:/tmp/pwmminh.sock,server,nowait \
	    -serial file:build/wmmin.log -display none -no-reboot || true
	@grep -q "PRADYOS_WM_MIN id=1" build/wmmin.log || { echo "[wmmin] FAIL — min box click did not minimize"; tail -20 build/wmmin.log; exit 1; }
	@grep -q PRADYOS_WM_RESTORE build/wmmin.log || { echo "[wmmin] FAIL — Super+R did not restore"; tail -20 build/wmmin.log; exit 1; }
	@echo "[wmmin] PASS — $$(grep -a PRADYOS_WM_MIN build/wmmin.log | head -1) + restore"

# Layer-7 PER-WINDOW restore gate (DDR-1008). DDR-717 shipped minimize with a
# single restore-ALL keystroke; the dock restores one window at a time.
#
# THE GATE MINIMIZES TWO WINDOWS AND RESTORES ONE, and that is the whole design.
# Minimizing one and clicking its tile would be VACUOUS: `g_min_mask = 0` --
# DDR-717's restore-all wearing this feature's name -- passes it. The load-bearing
# assertion is the LAST one: after restoring BETA, the dock must still list
# exactly one tile and it must be ALPHA. A restore-all implementation publishes
# `n=0` there and fails. (Same vacuity shape as DDR-973 §6's chain-repeat mutant.)
#
# Coordinates come from what the compositor published (§INV.5): `min=` out of
# PRADYOS_WM_GEOM for the two min-box clicks, `tile=` out of PRADYOS_WM_DOCK for
# the dock click -- the latter via GEOM_LINE, added to mouse_inject.sh in the
# same commit and defaulting to the literal it used to hardcode.
# DDR-1036 §10: the two dependent injectors wait up to 140 s for their
# predecessor's sentinel (not the default 60 s from the gate's start), so a
# slow boot cannot make them fall through and click before the dock is ready.
# DDR-1036 §10.1: 140 s does not outlast QEMU's timeout 150, so they also set
# READY_FAIL_CLOSED=1: on expiry they exit without clicking stale geometry.
smoke-perrestore: $(IMG) fat-image sfs-image
	@echo "[perrestore] dock gate: minimize BETA + ALPHA, restore ONLY BETA from its tile..."
	@rm -f build/perrestore.log /tmp/pperr.sock
	@GEOM_TITLE=BETA GEOM_FIELD=min bash tools/qemu_runner/mouse_inject.sh build/perrestore.log /tmp/pperr.sock PRADYOS_AMBIANCE_OK "PRADYOS_WM_MIN id=1" &
	@READY_TIMEOUT_S=140 READY_FAIL_CLOSED=1 GEOM_TITLE=ALPHA GEOM_FIELD=min bash tools/qemu_runner/mouse_inject.sh build/perrestore.log /tmp/pperr.sock "PRADYOS_WM_MIN id=1" "PRADYOS_WM_DOCK n=2" &
	@READY_TIMEOUT_S=140 READY_FAIL_CLOSED=1 GEOM_LINE=PRADYOS_WM_DOCK GEOM_TITLE=BETA GEOM_FIELD=tile bash tools/qemu_runner/mouse_inject.sh build/perrestore.log /tmp/pperr.sock "PRADYOS_WM_DOCK n=2" "PRADYOS_WM_UNMIN id=1" &
	@timeout 150 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) -device virtio-tablet-pci \
	    -qmp unix:/tmp/pperr.sock,server,nowait \
	    -serial file:build/perrestore.log -display none -no-reboot || true
	@grep -q "PRADYOS_WM_MIN id=1" build/perrestore.log || { echo "[perrestore] FAIL — BETA never minimized"; tail -20 build/perrestore.log; exit 1; }
	@grep -q "PRADYOS_WM_MIN id=0" build/perrestore.log || { echo "[perrestore] FAIL — ALPHA never minimized"; tail -20 build/perrestore.log; exit 1; }
	@grep -q "PRADYOS_WM_DOCK n=2" build/perrestore.log || { echo "[perrestore] FAIL — dock never listed both minimized windows"; tail -20 build/perrestore.log; exit 1; }
	@grep -q "PRADYOS_WM_UNMIN id=1" build/perrestore.log || { echo "[perrestore] FAIL — dock tile click did not restore BETA"; tail -20 build/perrestore.log; exit 1; }
	@grep -q "PRADYOS_WM_DOCK n=1 id=0 title=ALPHA" build/perrestore.log || { echo "[perrestore] FAIL — restoring BETA did not leave ALPHA minimized (restore-all, not per-window)"; grep -a PRADYOS_WM_DOCK build/perrestore.log | tail -8; exit 1; }
	@echo "[perrestore] PASS — $$(grep -a PRADYOS_WM_UNMIN build/perrestore.log | head -1), ALPHA still docked"

# Layer-7 maximize gate (DDR-719, retargeted by DDR-1007): click B's max box ->
# the compositor saves geometry, requests the WORK AREA via the event channel
# and moves B there (PRADYOS_WM_MAX id=1 w=W h=H, client PRADYOS_EV_RESIZE_OK
# w=W h=H); a second injection at the relocated box (keyed on the client's ack)
# restores (PRADYOS_WM_UNMAX).
#
# DDR-1007 §5: the size assertion reads W/H OUT OF the compositor's own
# PRADYOS_WM_MAX line rather than hardcoding them (§INV.5). That is strictly
# stronger than the old `w=512 h=512` grep: it checks the owner honoured the
# size actually requested, where before it checked the owner printed a number
# the gate already knew. A compositor asking 798 and a client acking 512 passed
# the old form and fails this one.
smoke-wmmax: $(IMG) fat-image sfs-image
	@echo "[wmmax] maximize gate: boot(GPU+tablet) + QMP max-box click + restore click..."
	@rm -f build/wmmax.log /tmp/pwmmax.sock
	@GEOM_TITLE=BETA GEOM_FIELD=mx bash tools/qemu_runner/mouse_inject.sh build/wmmax.log /tmp/pwmmax.sock PRADYOS_AMBIANCE_OK &
	@GEOM_TITLE=BETA GEOM_FIELD=mx bash tools/qemu_runner/mouse_inject.sh build/wmmax.log /tmp/pwmmax.sock "PRADYOS_EV_RESIZE_OK w=" &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) -device virtio-tablet-pci \
	    -qmp unix:/tmp/pwmmax.sock,server,nowait \
	    -serial file:build/wmmax.log -display none -no-reboot || true
	@grep -q "PRADYOS_WM_MAX id=1 w=" build/wmmax.log || { echo "[wmmax] FAIL — max box click did not maximize"; tail -20 build/wmmax.log; exit 1; }
	@set -e; \
	 wh=$$(grep -ao "PRADYOS_WM_MAX id=1 w=[0-9][0-9]* h=[0-9][0-9]*" build/wmmax.log | head -1); \
	 w=$${wh##*w=}; w=$${w%% *}; h=$${wh##*h=}; \
	 echo "[wmmax] compositor asked for $${w}x$${h}"; \
	 test "$$w" -gt 512 || { echo "[wmmax] FAIL — maximize target $${w}x$${h} did not exceed the OLD SURFACE_DIM_MAX cap of 512; DDR-1007 did not take effect"; exit 1; }; \
	 grep -q "PRADYOS_EV_RESIZE_OK w=$$w h=$$h" build/wmmax.log || { echo "[wmmax] FAIL — client did not honor maximize (compositor asked $${w}x$${h})"; tail -20 build/wmmax.log; exit 1; }
	@grep -q "PRADYOS_WM_UNMAX id=1" build/wmmax.log || { echo "[wmmax] FAIL — restore click did not un-maximize"; tail -20 build/wmmax.log; exit 1; }
	@echo "[wmmax] PASS — $$(grep -a PRADYOS_WM_UNMAX build/wmmax.log | head -1)"

# Layer-7 event-channel resize gate (DDR-718): the harness drags window B's
# bottom-right corner (QMP); the compositor sends SURF_EV_RESIZE_REQ
# (PRADYOS_RESIZE_REQ); the OWNER resizes/redraws/recommits
# (PRADYOS_EV_RESIZE_OK) — authority stays owner-only. Needs GPU + tablet.
smoke-evresize: $(IMG) fat-image sfs-image
	@echo "[evresize] corner drag-resize gate: boot(GPU+tablet) + QMP corner drag..."
	@rm -f build/evresize.log /tmp/pevrs.sock
	@RZ_ID=1 bash tools/qemu_runner/drag_inject.sh build/evresize.log /tmp/pevrs.sock PRADYOS_AMBIANCE_OK &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) -device virtio-tablet-pci \
	    -qmp unix:/tmp/pevrs.sock,server,nowait \
	    -serial file:build/evresize.log -display none -no-reboot || true
	@# DDR-937: dump the press-dispatch lines on failure. Every press branch
	@# except the resize corner already prints a distinct sentinel, so the log
	@# names which branch swallowed the click — MOUSE_OK means the corner
	@# hit-test missed (with the coordinate it missed with), DRAG_START means it
	@# hit a title bar, WM_MIN/MAX/CLOSE means a window button, and none of them
	@# means the button-down edge was never observed at all. WM_GEOM is included
	@# so the published corner can be compared against the injected point. The
	@# old `tail -20` scrolled all of this past unseen.
	@grep -q "PRADYOS_RESIZE_REQ id=1" build/evresize.log || { echo "[evresize] FAIL — corner drag did not request a resize"; echo "--- press/geom lines (DDR-937) ---"; grep -aE 'PRADYOS_WM_GEOM|PRADYOS_MOUSE_OK|PRADYOS_DRAG_START|PRADYOS_RESIZE_REQ|PRADYOS_WM_(MIN|MAX|UNMAX|CLOSE)|PRADYOS_EV_RESIZE_OK|PRADYOS_AGENT_TRIGGER' build/evresize.log || echo "(none)"; echo "--- tail 200 ---"; tail -200 build/evresize.log; exit 1; }
	@grep -q PRADYOS_EV_RESIZE_OK build/evresize.log || { echo "[evresize] FAIL — client did not honor the resize"; echo "--- press/geom lines (DDR-937) ---"; grep -aE 'PRADYOS_WM_GEOM|PRADYOS_MOUSE_OK|PRADYOS_DRAG_START|PRADYOS_RESIZE_REQ|PRADYOS_WM_(MIN|MAX|UNMAX|CLOSE)|PRADYOS_EV_RESIZE_OK|PRADYOS_AGENT_TRIGGER' build/evresize.log || echo "(none)"; echo "--- tail 200 ---"; tail -200 build/evresize.log; exit 1; }
	@echo "[evresize] PASS — $$(grep -a PRADYOS_EV_RESIZE_OK build/evresize.log | head -1)"

# Layer-7 all-edges resize gate (DDR-997): DDR-718 could only resize from the
# bottom-right corner, where the origin holds still and one event carries the
# whole change. A W or N drag must BOTH move the origin and change the size,
# through two non-atomic syscalls — that is why the item needed a DDR.
#
# Four drags in one boot, every start AND end point derived from the
# compositor's own published handles (§INV.5): rzw= and rze= bracket the window,
# so "drag the west edge past the 32 px floor" is expressed as "drag rzw to
# rze's column" and holds at any window size.
#
# The load-bearing arms are W and N. They assert the FIXED-EDGE equality
# (x+w == x0+w0), which is what §4's clamp-before-origin rule buys. A gate that
# only checked "the width changed" would pass both the M1 mutant (resize without
# the move) and the M2 mutant (clamp after deriving the origin) — DDR-997 §7.
# DDR-1042: a meta-test for resize_check.py, in the spirit of smoke-selftest.
# The checker is the thing that decides whether smoke-resizeall passes, and it
# had a defect (arm contamination, CI run 33623855907) that no amount of running
# the gate could reveal -- the gate reported a real-looking failure about a
# compositor that had behaved correctly. Fixtures are cheap, need no QEMU, and
# pin BOTH directions: the contaminated log must now pass, and the M1/M2/dead-arm
# logs must still fail. Without the negative fixtures, "make the failure go away"
# and "fix the checker" are indistinguishable.
# DDR-1045: fixtures for apt_prepare.sh's classifier. It exists because the
# first version of that script BROKE EVERY CI JOB -- it deleted
# /etc/apt/sources.list.d/* on the assumption that the Ubuntu archives live in
# /etc/apt/sources.list, which is false on Ubuntu 24.04 (noble ships them as
# deb822 at sources.list.d/ubuntu.sources). Nothing local could have caught
# that, so now something can.
ci-aptprepare-selftest:
	@bash tools/ci/apt_prepare_selftest.sh

# DDR-1048: prove the local runner-environment sandbox can still tell a broken
# apt sources tree from a good one. If it ever stops discriminating, every
# "verified locally" claim made with it is worthless.
ci-runnerenv-selftest:
	@bash tools/ci/runner_env.sh selftest

# DDR-1063: the LIVE-STATE tables (CLAUDE.md CURRENT BUILD STATE and the
# checklist's release-gate table) state kernel.bin's size and its headroom
# side by side. The size was updated as ML-DSA landed and the subtraction
# beside it was not, so CLAUDE.md overstated the remaining budget by
# 102,400 B -- in the one file sessions are told to trust WITHOUT
# re-deriving. The size gate above checks the BINARY against the ceiling
# and says nothing about what the docs claim, so every gate stayed green.
# This asserts internal consistency only (size + headroom == ceiling); it
# deliberately does NOT require the doc to track every build -- see
# DDR-1063 5.1 for why that check would have been worse than none.
ci-docstate-check:
	@python3 tools/ci/docstate_check.py

# #45 comment 6229808666 item 4: CLAUDE.md and SESSION_HANDOFF.md are capped at 40 KB each.
ci-docsize-check:
	@bash tools/ci/docsize_check.sh

# DDR-1147 sec.1.5: user/theme_palette.h is GENERATED from the committed
# reference PNGs. Regenerate and compare: a hand edit, a changed threshold or a
# changed resolution rule all fail here, not three gates away.
ci-palette-check:
	@mkdir -p build
	@python3 tools/ui/png_palette.py header build/theme_palette.check.h >/dev/null
	@cmp -s build/theme_palette.check.h user/theme_palette.h || { echo "[palette] FAIL — user/theme_palette.h differs from what tools/ui/png_palette.py generates; regenerate it, do not hand-edit"; diff build/theme_palette.check.h user/theme_palette.h | head -20; exit 1; }
	@echo "[palette] OK — theme_palette.h matches the generator"

# DDR-1077: DDR-1075 sec.3 measured that this kernel has NO cross-CPU TLB
# invalidation, and that the absence is CORRECT today because no two threads
# share an address space. Group D's pthread / clone(CLONE_VM) row DELETES that
# premise, after which every vmm_unmap and vmm_protect_range leaves a stale
# writable translation on another CPU -- and DDR-1075 sec.3.2 recorded that
# nothing in the tree would notice. The warning lived only in a document. This
# pins the set of ->cr3 assignment sites (the actual carrier of the premise,
# not the CLONE_VM spelling) per FILE and COUNT, and fails only when that set
# changes AND no shootdown exists -- so the correct ordering, prerequisite
# first, is permitted. It is a tripwire, not a verdict. The selftest is what
# proves it can still fire: a guard on a healthy tree is quiet forever.
ci-cr3-writers-check:
	@bash tools/ci/cr3_writers_check.sh
	@bash tools/ci/cr3_writers_selftest.sh

# DDR-1135: the OPEN-2 hunt's signal printer runs only when a lane finds
# something, i.e. almost never and only in CI, so a defect in it cannot show up
# in a green run. Fixture reproduces lane 12's geometry; M1/M2/M3 each fail
# their own set of arms.
ci-huntprint-selftest:
	@bash tools/ci/hunt_print_selftest.sh

ci-resizecheck-selftest:
	@d=tools/qemu_runner/testdata; rc=0; \
	  python3 tools/qemu_runner/resize_check.py $$d/resize_crossarm_pass.log 1 e s w n >/dev/null 2>&1 \
	    || { echo "resizecheck-selftest FAIL: the cross-arm log (real CI capture, shard 9 of 87321b0) must PASS"; rc=1; }; \
	  for f in resize_m1_w resize_m2_e resize_dead_e; do \
	    if python3 tools/qemu_runner/resize_check.py $$d/$$f.log 1 e s w n >/dev/null 2>&1; then \
	      echo "resizecheck-selftest FAIL: $$f must be REJECTED but passed"; rc=1; \
	    fi; \
	  done; \
	  [ $$rc -eq 0 ] && echo "resizecheck-selftest OK — 1 must-pass + 3 must-fail fixtures"; \
	  exit $$rc

smoke-resizeall: $(IMG) fat-image sfs-image
	@echo "[resizeall] all-edges resize gate: boot(GPU+tablet) + QMP E/S/W/N drags..."
	@rm -f build/resizeall.log build/resizeall.log.skipped /tmp/prsall.sock
	@# DDR-997 §13.4: the injection budget and the guest cap are ONE decision.
	@# 4 arms x 3 rounds x (TRACK_WAIT_S 20 + FIX_WAIT_S 8) is 336s, against a
	@# cap that must also cover a ~49s boot (measured, CI run 33247210328). The
	@# old `timeout 180` therefore SIGTERM'd any run that retried, mid-arm,
	@# which is how arm n came to print FAIL without ever executing. RZ_BUDGET_S
	@# bounds injection and the cap is set above budget + boot + margin, so the
	@# injector always gets to report instead of being killed. A healthy run is
	@# unaffected -- every wait breaks early, so it still finishes in ~60s.
	@RZ_ID=1 RZ_ARMS="e s w n" RZ_BUDGET_S=240 RZ_CAP_S=340 bash tools/qemu_runner/resize_inject.sh build/resizeall.log /tmp/prsall.sock PRADYOS_AMBIANCE_OK 2>&1 | tee build/resizeall.inject.log &
	@timeout 340 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) -device virtio-tablet-pci \
	    -qmp unix:/tmp/prsall.sock,server,nowait \
	    -serial file:build/resizeall.log -display none -no-reboot || true
	@grep -q "PRADYOS_WM_GEOM id=1 .*rzw=" build/resizeall.log || { echo "[resizeall] FAIL — compositor never published the DDR-997 handles"; grep -aE 'PRADYOS_WM_GEOM|PRADYOS_COMPOSITOR_OK' build/resizeall.log | tail -5; exit 1; }
	@# DDR-937: on failure, dump the press-dispatch lines. Every press branch
	@# but the resize bands prints a distinct sentinel, so the log names which
	@# branch swallowed the click instead of leaving "no FIX line" ambiguous.
	@python3 tools/qemu_runner/resize_check.py build/resizeall.log 1 e s w n || { echo "--- injector narration (DDR-997 §13.4) ---"; cat build/resizeall.inject.log 2>/dev/null || echo "(none)"; echo "--- press/geom lines ---"; grep -aE 'PRADYOS_WM_GEOM|PRADYOS_MOUSE_OK|PRADYOS_DRAG|PRADYOS_RESIZE_(REQ|FIX)|PRADYOS_EV_RESIZE_OK|PRADYOS_WM_(MIN|MAX|UNMAX|CLOSE)' build/resizeall.log || echo "(none)"; exit 1; }
	@echo "[resizeall] PASS — E/S/W/N drags all held their fixed edge"

# Layer-7 graceful-close gate (DDR-998): SYS_SURFACE_CLOSE destroys a surface
# before its owner runs another instruction, so a close-box click gave the owner
# no chance to flush state. The compositor now ASKS (SURF_EV_CLOSE, type 4) and
# FORCES only after a bounded grace. Authority is unchanged — the owner may
# delay within the grace, never veto.
#
# Two owners, two halves, one boot. ALPHA is courteous: it drains type 4, prints
# PRADYOS_SURF_SAVED and closes itself (owner=1). BETA is not: its handler acts
# only on types 1 and 2, so its type 4 is dropped and the compositor must force
# it at the deadline (owner=0).
#
# Both clicks come from the compositor's published close= handle (§INV.5), and
# both injector runs poll for their own outcome rather than clicking a fixed
# number of times (DDR-910).
smoke-surfclose: $(IMG) fat-image sfs-image
	@echo "[surfclose] graceful-close gate: boot(GPU+tablet) + QMP close ALPHA then BETA..."
	@rm -f build/surfclose.log /tmp/psfcl.sock
	@( GEOM_TITLE=ALPHA GEOM_FIELD=close bash tools/qemu_runner/mouse_inject.sh build/surfclose.log /tmp/psfcl.sock PRADYOS_AMBIANCE_OK "PRADYOS_WM_CLOSE id=0 owner=1"; \
	   GEOM_TITLE=BETA  GEOM_FIELD=close bash tools/qemu_runner/mouse_inject.sh build/surfclose.log /tmp/psfcl.sock PRADYOS_AMBIANCE_OK "PRADYOS_WM_CLOSE id=1 owner=0" ) &
	@timeout 180 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) -device virtio-tablet-pci \
	    -qmp unix:/tmp/psfcl.sock,server,nowait \
	    -serial file:build/surfclose.log -display none -no-reboot || true
	@python3 tools/qemu_runner/surfclose_check.py build/surfclose.log || { echo "--- close/geom lines ---"; grep -aE "PRADYOS_WM_GEOM|PRADYOS_WM_CLOSE|PRADYOS_SURF_SAVED|PRADYOS_MOUSE_OK|PRADYOS_SURFACE_GONE" build/surfclose.log || echo "(none)"; exit 1; }
	@# DDR-1036 arm. This gate destroys three surfaces, so it is the one place
	@# PRADYOS_WM_GONE is emitted deterministically -- measured: ALPHA(0),
	@# GAMMA(2), BETA(1), all three, every run. Asserting it here is what makes
	@# the compositor half of DDR-1036 testable at all: without this line the
	@# print could be deleted outright and every gate would stay green, which is
	@# the dead-arm class this project has hit repeatedly. NOTE what this does
	@# NOT cover -- see DDR-1036 §5.1: no gate points the INJECTOR at a ghost,
	@# so the parser's refusal path is still unexercised.
	@grep -aq "PRADYOS_WM_GONE .*title=ALPHA" build/surfclose.log || { 	    echo "[surfclose] FAIL — no PRADYOS_WM_GONE for ALPHA (DDR-1036)"; 	    grep -a "PRADYOS_WM_GONE" build/surfclose.log || echo "(no WM_GONE lines at all)"; exit 1; }
	@echo "[surfclose] PASS — ALPHA saved then self-closed; BETA was forced at the deadline; WM_GONE published"

# DDR-1036 §5.1 — the arm smoke-surfclose CANNOT provide.
#
# surfclose covers the compositor half (it asserts PRADYOS_WM_GONE is
# published). It cannot cover the PARSER half, because its injector targets
# ALPHA while ALPHA is still there — every existing pointer gate is built to
# click a window that exists, which is exactly why DDR-1036 §5 was wrong to
# claim an existing gate already covered this.
#
# The scenario is made deterministic by the readiness sentinel rather than by
# timing: the injector's third argument is what it waits for before resolving,
# and here that is `PRADYOS_WM_GONE id=0 title=ALPHA` — the line the compositor
# actually prints, id field included: the injector does a LITERAL substring
# match, so a sentinel with the id elided never fires. That exact mistake made
# the first run of this gate fail, which is the gate working. So it starts at the instant
# ALPHA is *confirmed gone*. Its very first resolve must therefore hit a ghost.
# No sleeps, no grace window, no dependence on how fast the compositor is
# (DDR-1029 measured that at ~28 s, which is why a timing-based version of this
# gate would be a coin flip).
#
# ASSERTED ON THE INJECTOR'S OWN OUTPUT FILE, captured explicitly. The refusal
# is printed by mouse_inject.sh to stdout, NOT to the serial log — and grepping
# the wrong file is how DDR-1023, and DDR-1036 §5.1, each recorded a vacuous
# measurement. The serial-log assertion below is separate and checks that the
# scenario actually happened.
smoke-ghostclick: $(IMG) fat-image sfs-image
	@echo "[ghostclick] ghost-target gate: injector starts AFTER ALPHA is gone; it must refuse to click..."
	@rm -f build/ghostclick.log build/ghostclick.inject.log build/ghostclick.close.log /tmp/pghost.sock
	@# TWO injectors, sequential, and the first is not optional. The first draft of this gate had only the ghost injector and could never have worked: in this scenario ALPHA becomes a ghost BECAUSE an injector clicks its close box, so with only the waiting injector nothing ever closed ALPHA and the sentinel could not fire. The thing that creates the ghost is the click the gate is about to refuse to make.
	@( GEOM_TITLE=ALPHA GEOM_FIELD=close bash tools/qemu_runner/mouse_inject.sh build/ghostclick.log /tmp/pghost.sock PRADYOS_AMBIANCE_OK "PRADYOS_WM_CLOSE id=0 owner=1" > build/ghostclick.close.log 2>&1; GEOM_TITLE=ALPHA GEOM_FIELD=close INJECT_TIMEOUT_S=25 READY_TIMEOUT_S=60 bash tools/qemu_runner/mouse_inject.sh build/ghostclick.log /tmp/pghost.sock "PRADYOS_WM_GONE id=0 title=ALPHA" > build/ghostclick.inject.log 2>&1 ) &
	@timeout 180 qemu-system-x86_64 -machine q35 $(TESTDISKS) 	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 	    -device $(GUI_GPU) -device virtio-tablet-pci 	    -qmp unix:/tmp/pghost.sock,server,nowait 	    -serial file:build/ghostclick.log -display none -no-reboot || true
	@wait
	@grep -aq "PRADYOS_WM_GONE .*title=ALPHA" build/ghostclick.log || { 	    echo "[ghostclick] FAIL — the scenario never happened: no WM_GONE for ALPHA"; 	    grep -a "PRADYOS_WM_GONE" build/ghostclick.log || echo "(no WM_GONE lines at all)"; exit 1; }
	@grep -aq "target gone title=ALPHA" build/ghostclick.inject.log || { 	    echo "[ghostclick] FAIL — injector did NOT refuse a ghost target (DDR-1036 parser half)"; 	    echo "--- injector output ---"; cat build/ghostclick.inject.log; exit 1; }
	@grep -aq "geometry for ALPHA" build/ghostclick.inject.log && { 	    echo "[ghostclick] FAIL — injector RESOLVED a dead window and would have clicked it"; 	    echo "--- injector output ---"; cat build/ghostclick.inject.log; exit 1; } || true
	@echo "[ghostclick] PASS — ALPHA gone, injector refused, no geometry resolved for a ghost"

# Layer-7 backdrop gate (DDR-716): the settled per-ambiance backdrops (DAY mesh
# nodes, DUSK sun-bloom, NIGHT nebulas) render on the demo cycle's settled
# frames; the compositor announces each ambiance's first settled backdrop and
# PRADYOS_BACKDROP_OK once all four are seen. Client-driven; needs the GPU.
smoke-backdrop: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_GPU=1 EXTRA_SENTINEL="$$(printf 'PRADYOS_BACKDROP DAY\nPRADYOS_BACKDROP DUSK\nPRADYOS_BACKDROP NIGHT\nPRADYOS_BACKDROP_OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Section 3C ACTION_READ_FILE gate (DDR-1015). The probe PROPOSES the action,
# waits for the kernel's verdict, and only then opens and reads the file -- the
# authority split ADR-026 is built on: the agent never acts on its own say-so.
#
# THE ASSERTION INCLUDES THE CONTENT, not just the OK line. A probe that skipped
# the read entirely could still print PRADYOS_ACTIONREAD_OK; it could not print
# the byte it claims to have read. `first=P` is the first character of
# /HELLO.TXT on the FAT image, so the gate fails if the read never happened or
# returned the wrong file. DDR-1013 §2.1 is the spec this follows.
smoke-actionread: $(IMG) fat-image sfs-image
	@rm -f build/actionread.log
	@SERIAL_LOG=build/actionread.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=actionread \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ACTIONREAD_OK id=')" \
	FORBIDDEN_SENTINEL="ACTIONREAD FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@set -e; \
	 ln=$$(grep -ao "PRADYOS_ACTIONREAD_OK id=[0-9]* n=[0-9]* first=." build/actionread.log | head -1); \
	 test -n "$$ln" || { echo "[actionread] FAIL — no measured line in the capture"; exit 1; }; \
	 echo "[actionread] $$ln"; \
	 n=$${ln##*n=}; n=$${n%% *}; first=$${ln##*first=}; \
	 test "$$n" -gt 0 || { echo "[actionread] FAIL — approved read returned $$n bytes"; exit 1; }; \
	 test "$$first" = "P" || { echo "[actionread] FAIL — first byte '$$first', expected 'P' from /HELLO.TXT; the read did not happen or hit the wrong file"; exit 1; }
	@echo "[actionread] PASS — proposed, approved, then read"

# Section 3C ACTION_DELETE_FILE gate (DDR-1016). The FIRST force-pending type,
# so this gate asserts the OPPOSITE of smoke-actionread above: the verdict must
# STAY PENDING and the file must SURVIVE.
#
# THREE numbers, and all three are load-bearing:
#   st=1    AE_PENDING. aether_action_forces_pending() keeps DELETE_FILE out of
#           sovereign-mode auto-approval (DDR-842 S4), and there is no approver
#           in this boot. st=2 would mean the force-pending list stopped working;
#           st=4 would mean the action EXPIRED instead, which is a different
#           fact and is reported as its own number rather than folded into
#           "not approved".
#   ctrl=1  THE CONTROL. The probe deleted a second file, /ADELCTRL, outright
#           through the same SYS_UNLINK, with no action involved. Without this,
#           a broken unlink would make keep=1 true for the wrong reason and the
#           gate would measure nothing.
#   keep=1  The target /ADELKEEP is still there. This is the ORDERING evidence
#           DDR-1015 §5 recorded as unmeasured: a read leaves no trace, so
#           act-then-ask and ask-then-act print the same line for READ_FILE. A
#           delete does leave a trace, so here the two orders differ in the
#           filesystem and the gate can see which one happened.
# DDR-1031: SYS_MPROTECT (NSI 97). Four arms; arm B forks so the CHILD takes the
# fault (a write to a read-only page is fatal, so an in-process probe would die
# printing nothing). The probe protects BEFORE forking on purpose: fork COWs only
# WRITABLE pages (vmm_cow.c:87-92), so a read-only page is shared verbatim and
# the child's store is a genuine protection violation rather than a COW fault.
# DDR-1032: SYS_EXECVE argv/envp marshalling. The launcher execve's
# /ARGTEST.ELF with three argv entries and one envp entry; the receiver is in
# assembly because argc/argv/envp arrive on the stack at entry. The arms assert
# ORDER and COUNT, not merely that strings arrived: argc=3 plus each value on its
# own line, so a marshaller that reversed or truncated a vector reads differently.
# DDR-1033: the ring-3 IPC door (NSI 98/99). The kernel spawns the probe TWICE,
# once with the door granted and once without, because `is_ipc` is a per-process
# flag and one process cannot exercise both paths. Both `rc=0` and `rc=-1` must
# appear: without the refused arm the gate could be hardcoded open and every
# other assertion would still pass.
smoke-sendipc: $(IMG) fat-image sfs-image
	@rm -f build/ipc.log
	@SERIAL_LOG=build/ipc.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=ipc \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_IPC_GATE rc=0\nPRADYOS_IPC_GATE rc=-1\nPRADYOS_IPC_SLOT rc=-22\nPRADYOS_IPC_RT w0=11 w3=44\nPRADYOS_IPC_OK\nPRADYOS_IPCACT_A st=2 sent=1 rc=0 back=0x00000000A71C0001\nPRADYOS_IPCACT_B st=1 pst=1 sent=0 rc=-110\nPRADYOS_IPCACT_OK')" \
	FORBIDDEN_SENTINEL="IPCTEST FAIL|ACTIONIPC FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[sendipc] PASS — $$(grep -a PRADYOS_IPC_RT build/ipc.log | head -1)"

# DDR-1034: the bounded experiment executor. Five arms, and the sentinel list is
# where each bound is asserted BY VALUE rather than by absence:
#   CALC rc=0 v=42 -- a real computation ran (6*7 in the machine, not a stub)
#   GATE rc=0 AND rc=-1 -- both spawns; the deny side holds CAP_EXEC and lacks
#     only is_exec, so a mutant that drops the is_exec check turns -1 into 0
#   LOOP rc=-40 (-ELOOP) -- the step cap was REACHED, which only EXP_JNZ makes
#     possible; without it the cap would be a bound whose only reachable value
#     is the passing one
#   OVF rc=-75 (-EOVERFLOW) -- operand-stack bound
#   REC st=0 v=42 steps=4 -- the store holds what the KERNEL computed
smoke-runexp: $(IMG) fat-image sfs-image
	@rm -f build/runexp.log
	@SERIAL_LOG=build/runexp.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=exp \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_EXP_CALC rc=0 v=42\nPRADYOS_EXP_GATE rc=0\nPRADYOS_EXP_GATE rc=-1\nPRADYOS_EXP_LOOP rc=-40\nPRADYOS_EXP_OVF rc=-75\nPRADYOS_EXP_REC rc=0 st=0 v=42 steps=4\nPRADYOS_EXP_OK\nPRADYOS_EXPACT_A st=2 ran=1 rc=0 v=42\nPRADYOS_EXPACT_B st=1 pst=1 ran=0 rc=0 v=0\nPRADYOS_EXPACT_OK')" \
	FORBIDDEN_SENTINEL="EXPTEST FAIL|ACTIONEXP FAIL|PRADYOS_EXPACT_B .* v=97" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[runexp] PASS — $$(grep -a PRADYOS_EXP_REC build/runexp.log | head -1)"

# DDR-1149: CAP_OCR / CAP_SCENE / CAP_NET_BROWSE, enforced at action submission
# (operator decision 6). Four roles, EXACT lines (DDR-1044): NODOOR lacks only
# the flag, NOCAP only the capability, so each layer fails alone (DDR-1033);
# DOORX (OCR door, all caps) and CAPX (all doors, OCR cap) each narrow ONE
# layer per type -- one role narrowing both let a wrong flag mapping pass
# (DDR-1149 sec.4.1, M3 measured); child= covers
# the second submit path (NSI 92). -1 is -EPERM.
smoke-domcap: $(IMG) fat-image sfs-image
	@rm -f build/domcap.log
	@SERIAL_LOG=build/domcap.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=domcap \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_DOMCAP role=GRANT ocr=ok scene=ok browse=ok child=ok\nPRADYOS_DOMCAP role=NODOOR ocr=-1 scene=-1 browse=-1 child=-1\nPRADYOS_DOMCAP role=NOCAP ocr=-1 scene=-1 browse=-1 child=-1\nPRADYOS_DOMCAP role=DOORX ocr=ok scene=-1 browse=-1 child=ok\nPRADYOS_DOMCAP role=CAPX ocr=ok scene=-1 browse=-1 child=ok')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[domcap] PASS -- 5 roles, each layer and each per-type mapping held"

# DDR-1150: SYS_LEDGER -- the audit head signed with a per-install ML-DSA-44 key
# (DDR-1059 Route 3). THREE boots, and each arm names what it catches:
#   A/B/C  tools/ci/ledger_verify.py, off-box, INDEPENDENT Python verify: both
#          heads verify; written advances and the head changes across an audited
#          event (a constant-head kernel fails B); a tampered copy is rejected
#          (a say-yes verifier fails C).
#   D      exact refusals: SIGN before KEYGEN -ENOKEY, second KEYGEN -EEXIST, the
#          non-sovereign PLAIN process -EPERM on every op.
#   E      boot 2 prints a DIFFERENT pk: a key baked into the image (DDR-1059
#          sec.2's theatre) prints the same pk twice and fails here alone.
#   F      boot 3 has NO entropy source: KEYGEN must fail closed with -EIO. A
#          silent fallback to any constant seed would succeed and fail here.
LEDGER_SOV  = PRADYOS_LEDGER_SOV nokey=-126 keygen=0 again=-17 pk=1312 s1=58 ev=0 s2=58
LEDGER_PLN  = PRADYOS_LEDGER_PLAIN keygen=-1 pk=-1 sign=-1
LEDGER_NORNG = PRADYOS_LEDGER_SOV nokey=-126 keygen=-5 again=-5 pk=-126 s1=-126 ev=0 s2=-126
smoke-ledger: $(IMG) fat-image sfs-image
	@rm -f build/ledger1.log build/ledger2.log build/ledger3.log
	@for b in 1 2; do \
	  SERIAL_LOG=build/ledger$$b.log KEEP_SERIAL=1 TIMEOUT_S=150 QEMU_PROBES=ledger QEMU_RNG=1 \
	  EXTRA_SENTINEL="$$(printf '$(LEDGER_SOV)\n$(LEDGER_PLN)')" \
	      bash tools/qemu_runner/boot_test.sh $(IMG) || exit 1; \
	  python3 tools/ci/ledger_verify.py build/ledger$$b.log || exit 1; \
	done
	@f1=$$(python3 tools/ci/ledger_verify.py build/ledger1.log fp); \
	 f2=$$(python3 tools/ci/ledger_verify.py build/ledger2.log fp); \
	 [ -n "$$f1" ] && [ "$$f1" != "$$f2" ] || { echo "[ledger] FAIL -- arm E: both boots printed pk $$f1 -- the key is not per-keygen"; exit 1; }; \
	 echo "[ledger] arm E: pk $$f1 != $$f2"
	@SERIAL_LOG=build/ledger3.log KEEP_SERIAL=1 TIMEOUT_S=150 QEMU_PROBES=ledger \
	EXTRA_SENTINEL="$$(printf '$(LEDGER_NORNG)\n$(LEDGER_PLN)')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[ledger] PASS -- off-box verify, chain-bound heads, exact refusals, per-keygen pk, fail-closed keygen"

# DDR-1190 A1.11/A1.12: C2.1 P1a, the swap entry (gate smoke-swapent).
# Swap-outs come from SYS_SWAP_PROBE (NSI 125), never from memory pressure, so
# every arm first needs a probe-made swap-out (evict=0), which a tree without
# P1a cannot make (vacuity, A1.11). One boot of the shipped kernel: arms N, N2,
# O, P, U, N3, the tamper and replay halves of C, and C2. TAMPER, REPLAY and C2
# must each be ended by an `[swap] integrity FAIL` naming a distinct pid
# (swapent_check.py); SURVIVED and HANDLER lines are forbidden. N3's LOCKDEP
# half (no copy-under-spinlock report, A1.10 point 3) runs in smoke-lockdep,
# which boots the LOCKDEP=1 kernel in a job of its own (A1.12 point 11).
# Mutants: M14 N, M14b N2, M15 O, M16 P, M3b TAMPER, M3c REPLAY, M3d C2;
# M14c is run against smoke-lockdep.
SWAP_SENT := PRADYOS_SWAP_N evict=0 state=1 count=1 read=25 data=1 rest=1\nPRADYOS_SWAP_N2 pin=0 evict1=1 cnt0=0 evict2=0 cnt1=1 back=1\nPRADYOS_SWAP_O w=0 r=0 evict=0 x_entry=-13 ro_entry=0 state=1 back=1 x_after=-13\nPRADYOS_SWAP_P child ok=1\nPRADYOS_SWAP_P evict=0 reaped=1 status=0 parent=1\nPRADYOS_SWAP_U evict=0 unmap=0 same=1 state=0 zero=1\nPRADYOS_SWAP_N4 evict=0 pin=-14 back=1\nPRADYOS_SWAP_MAIN_DONE\nPRADYOS_SWAP_TAMPER armed evict=0 corrupt=0\nPRADYOS_SWAP_REPLAY armed evict1=0 snap=0 evict2=0 restore=0\nPRADYOS_SWAP_C2 armed handlers=30 evict=0 corrupt=0\nevict=0 count=1 sign=58 dom=1
SWAP_FORB := SURVIVED\nPRADYOS_SWAP_C2 HANDLER\n[uaccess] copy under spinlock
smoke-swapent: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	@SERIAL_LOG=$(CURDIR)/build/gatelogs/swapent.log KEEP_SERIAL=1 TIMEOUT_S=180 \
	QEMU_PROBES=swap QEMU_RNG=1 \
	EXTRA_SENTINEL="$$(printf '$(SWAP_SENT)')" FORBIDDEN_SENTINEL="$$(printf '$(SWAP_FORB)')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@python3 tools/ci/swapent_check.py build/gatelogs/swapent.log
	@echo "[swapent] PASS -- N N2 O P U N3, tamper and replay killed, C2 uncatchable"

# DDR-1190 A2.7: C2.1 P1b, reclaim under memory pressure onto a type-0x82
# partition (QEMU_SWAPDISK, tools/ci/mkswapimg.py). MAIN (sovereign) switches
# swap on, then runs arm A in a child and arm B after reaping it.
MEM_SENT := PRADYOS_MEM_ON slots=\nPRADYOS_MEM_I0 mapped=1 aligned=1 s0=2 s1=2\nPRADYOS_MEM_I1 got=4096 intact=1\nPRADYOS_MEM_I2 reaped=1 status=0 parent=1\nPRADYOS_MEM_I3 munmap=0 before=\nfreed_ok=1\nPRADYOS_MEM_I4 reaped=1 status=0 drift=\nback_ok=1\nPRADYOS_MEM_I7 mlock=0 page=0 munlock=0\nPRADYOS_MEM_I8 probed=514 bad=0\nPRADYOS_MEM_I9 wait=-11 wake=0\nPRADYOS_MEM_I5 shared=-22 exec=-22 mprotect=-22 fixed=-22\nPRADYOS_MEM_I reaped=1 status=0\nPRADYOS_MEM_I6 mapped=1 state=2 bad=0\nPRADYOS_MEM_B reaped=1 status=0 inuse_after=0\nPRADYOS_MEM_Y psi_ok=1\nPRADYOS_MEM_Y0 idle_ok=1\nPRADYOS_MEM_C hits=0 written_ok=1\nlast=-12 full=1 memref=1\nPRADYOS_MEM_J reaped=1 killed=1 inuse_after=0 second=1\nPRADYOS_MEM_J floor_ok=1\nPRADYOS_MEM_D reaped=1 status=0 seen=1\nPRADYOS_MEM_K reaped=1 status=0\nPRADYOS_MEM_M stale=0 counted=1 tid=1 active=1\nok=1 lim=0 p=1 st=0/0\nPRADYOS_MEM_G0 eperm=1\nPRADYOS_MEM_FS child ok=1\nPRADYOS_MEM_FS evict=0 reaped=1 status=0 spin=1 parent=1\nPRADYOS_MEM_H h0=1 h=1 h1=1 h2=1 h5=1 h4=1 h3=1 |\nPRADYOS_MEM_HM reaped=1 status=0 p=1\nPRADYOS_MEM_MAIN_DONE
MEM_FORB := [swap] integrity FAIL\nPRADYOS_MEM_J SURVIVED
smoke-mempressure: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	@python3 tools/ci/mkswapimg.py build/swap.img 48
	@SERIAL_LOG=$(CURDIR)/build/gatelogs/mempressure.log KEEP_SERIAL=1 TIMEOUT_S=720 \
	QEMU_PROBES=mem QEMU_RNG=1 QEMU_SWAPDISK=1 QEMU_SMP=2 \
	EXTRA_SENTINEL="$$(printf '$(MEM_SENT)')" FORBIDDEN_SENTINEL="$$(printf '$(MEM_FORB)')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@python3 tools/ci/mempressure_check.py build/swap.img
	@echo "[mempressure] PASS -- A (every page back), B (slots freed), Y (memory pressure stall seen, then gone), C (no plaintext at rest), J (swap full: killed, system lives), D (shm), K (vDSO), M (shootdown, 2 CPUs), G (soft limit: the over-limit process loses pages first), G0 (another process's limit refused), FS (a fork that sleeps in swap-in starts its child at its own return point), H (mlock: locked pages are never evicted, the 64 KiB limit, munlock, shared areas refused, the lock survives mprotect and a COW break)"

# DDR-1190 Amendment 3 (C2.1 P2): the page cache. user/pcachetest.c, sovereign,
# rooted on FAT32 (in place, so overwrites inside the size are deferred).
#   E   a second read of the same 4 KiB makes no filesystem read     (M5)
#   E2  an overwrite is visible before write-back                    (M5b)
#   F0  an overwrite is deferred: DISCARD right after it loses it    (M5c)
#   F   after fsync, DISCARD keeps it                                (M6)
#   F2  after 7 s, DISCARD keeps it (the write-back thread)          (M6b)
#   S   sync() returns 0
PC_SENT := PRADYOS_PC_E first=1 second=0 same=1\nPRADYOS_PC_E2 wrote=16 seen=1\nPRADYOS_PC_F0 deferred=1\nPRADYOS_PC_F fsync=0 kept=1\nPRADYOS_PC_F2 kept=1\nPRADYOS_PC_S sync=0 kept=1\nPRADYOS_PC_X grown=1\nPRADYOS_PC_A0 pasteof=1\nPRADYOS_PC_A deferred=1\nPRADYOS_PC_A2 kept=1\nPRADYOS_PC_T0 noresv=1\nPRADYOS_PC_T deferred=1\nPRADYOS_PC_T2 kept=1\nPRADYOS_PC_T3 deferred=1\nPRADYOS_PC_T4 kept=1\nPRADYOS_PC_T5 deferred=1\nPRADYOS_PC_T6 kept=1\nPRADYOS_PC_T7 deferred=1\nPRADYOS_PC_T8 kept=1\nPRADYOS_PC_H0 deferred=1\nPRADYOS_PC_H kept=1\nPRADYOS_PC_R0 deferred=1\nPRADYOS_PC_R kept=1\nPRADYOS_PC_DONE\nPRADYOS_PC_G0 pasteof=1\nPRADYOS_PC_G deferred=1\nPRADYOS_PC_G2 kept=1\nPRADYOS_PC_GDONE
smoke-pagecache: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	@SERIAL_LOG=$(CURDIR)/build/gatelogs/pagecache.log KEEP_SERIAL=1 TIMEOUT_S=300 QEMU_PROBES=pcache \
	EXTRA_SENTINEL="$$(printf '$(PC_SENT)')" \
	FORBIDDEN_SENTINEL="$$(printf 'PCACHE FAIL\npcache probe FAILED to load\npcache SFS probe FAILED to load')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[pagecache] PASS -- E (hit), E2 (visible), F0 (deferred), F (fsync), F2 (thread), S (sync), X (grown), A/A2 (FAT32 append), T0/T/T2 (tail page), T3-T8 (into the last page), H0/H (hole), R0/R (stale handle), G/G2 (SFS append)"

# DDR-1213 P1 (C2.2): open file descriptions. user/vfstest.c, on the FAT32
# root. O1 dup2 shares one offset (both fds at 2, file "ab"); O2 fork shares it
# ("cp", the child alive until both wrote); O3 a dup reads the 100 bytes written through its pair (FAT32 size,
# not a stale copy's 0); O4 a forked child's close leaves the parent's
# description usable. Mutants V1 (fork copies), V2 (dup2 copies), V3 (the
# first close frees) each turn their own arm red.
VFS_SENT := PRADYOS_VFS_M1 ok=1 sfs=1 fat=1\nPRADYOS_VFS_M2 r=-18 kept=1\nPRADYOS_VFS_M3 ok=1 up=1 over=1\nPRADYOS_VFS_M3B up2=1\nPRADYOS_VFS_M3C dbl=1 hops=1\nPRADYOS_VFS_M5 r=-2\nPRADYOS_VFS_W5 r=-30\nPRADYOS_VFS_O1 off1=2 off2=2 len=2\nPRADYOS_VFS_O1D ab\nPRADYOS_VFS_O2 off=2 len=2 saw=1\nPRADYOS_VFS_O2D cp\nPRADYOS_VFS_O3 seek=0 got=100 same=1\nPRADYOS_VFS_O4 st=0 seek=0 rd=3 same=1\nPRADYOS_VFS_O4W wr=1 close=0\nPRADYOS_VFS_I1 unlink=0 got=8192 same=1\nPRADYOS_VFS_I2F unlink=0 old=1 new=1\nPRADYOS_VFS_I3 used=16 held=1 same=1\nPRADYOS_VFS_I4 grow=4096 got=4 same=1\nPRADYOS_VFS_I4B trunc=0 got=8 same=1\nPRADYOS_VFS_I7 size1=0 size2=0 rd=0\nPRADYOS_VFS_I11 got=8192 same=1 used=16\nPRADYOS_VFS_I13 rename=0 fd=1 b=1 a=1\nPRADYOS_VFS_I14 dirty0=1 dirty1=1 got=8192 same=1\nPRADYOS_VFS_D1 ok=1 bad=0\nPRADYOS_VFS_D2 miss=1 made=1 open=1\nPRADYOS_VFS_D3 rename=0 held=1 a=1\nPRADYOS_VFS_L4 r=-1 .\nPRADYOS_VFS_FL1F ex=-11 sh=-11 after=0\nPRADYOS_VFS_W4 r=-1 mode=0100644\nPRADYOS_VFS_DONE\nPRADYOS_VFS_I1B unlink=0 got=16384 same=1\nPRADYOS_VFS_I2S unlink=0 old=1 new=1\nPRADYOS_VFS_I5 size1=0 size2=0 rd=0\nPRADYOS_VFS_I6 ok=1 bad=0\nPRADYOS_VFS_D1S ok=1 bad=0\nPRADYOS_VFS_D2S miss=1 made=1 open=1\nPRADYOS_VFS_D3S rename=0 held=1 a=1\nPRADYOS_VFS_M4 r=-2\nPRADYOS_VFS_D4S r=-17 keep=1\nPRADYOS_VFS_D5S self=-22 deep=-22 keep=1 mv=1\nPRADYOS_VFS_L1 link=0 na=2 nb=2 same=1 .\nPRADYOS_VFS_L2 unlink=0 rd=1 n=1 .\nPRADYOS_VFS_L3 unlink=0 freed=1 .\nPRADYOS_VFS_L5 miss=1 link=0 open=1 .\nPRADYOS_VFS_L6 size=0 n=2 .\nPRADYOS_VFS_L7 got=1 .\nPRADYOS_VFS_L8 n=1 freed=1 .\nPRADYOS_VFS_L9 rename=0 a=1 b=1 n=2 .\nPRADYOS_VFS_FL1 ex=-11 sh=-11 after=0\nPRADYOS_VFS_FL2 sh1=0 sh2=0 ex=-11\nPRADYOS_VFS_FL3 un=0 other=0\nPRADYOS_VFS_FL4 other=0\nPRADYOS_VFS_FL5 woke=1\nPRADYOS_VFS_FL6 mid=-11 tail=0 gl=1\nPRADYOS_VFS_FL7 child=0\nPRADYOS_VFS_FL8 hole=0 left=-11 right=-11\nPRADYOS_VFS_FL9 dl=-35\nPRADYOS_VFS_FL10 after=0\nPRADYOS_VFS_FL11 r=-4\nPRADYOS_VFS_FL12 fl=0 px=0\nPRADYOS_VFS_FL13 child=-11 thr=0\nPRADYOS_VFS_FL14 got=0\nPRADYOS_VFS_FL15 held=-11 after=0\nPRADYOS_VFS_FL16 dl1=-35 dl2=-35 .\nPRADYOS_VFS_W1 mode=0100644 uid=0 gid=0\nPRADYOS_VFS_W2 r=0 mode=0100600\nPRADYOS_VFS_SFS_DONE
smoke-vfs: $(IMG) fat-image sfs-image ext4-image
	@mkdir -p build/gatelogs
	@SERIAL_LOG=$(CURDIR)/build/gatelogs/vfs.log KEEP_SERIAL=1 TIMEOUT_S=180 QEMU_PROBES=vfs \
	EXTRA_SENTINEL="$$(printf '$(VFS_SENT)')" \
	FORBIDDEN_SENTINEL="$$(printf 'VFSTEST FAIL\nvfs probe FAILED to load\n[vfs] locks left on free')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[vfs] PASS -- O1-O4 (shared descriptions); P2b inodes: FAT32 I1 I2F I3 I4 I4b I7 I11 I13 I14, SFS I1b I2S I5; P2c: SFS I6 (truncate reclaim); P3 name cache: D1 D2 D3 (FAT32), D1S D2S D3S D4S (SFS); P4 mount points: M1 M2 M3 (system root), M4 (SFS root); P5 hard links: L4 (FAT32), L1 L2 L3 L5 L6 L7 L8 L9 (SFS); DDR-1216 P1 locks: FL1F (FAT32), FL1 to FL16 (SFS); DDR-1216 P2 owner/mode: W4 (FAT32), W1 W2 (SFS), W5 (ext4, system root)"


# DDR-1222 §9.3: credentials and discretionary access checks (C3.1 P1). One
# boot; the probe prepares /sfs/dac as uid 0, drops to 1000:1000 and tries
# each case. D1-D20; mutants A1-A18.
DAC_SENT := PRADYOS_DAC_D1 r=1000,1000,1000 .\nPRADYOS_DAC_D1G g=1000,1000,1000 .\nPRADYOS_DAC_D2 r=-13 .\nPRADYOS_DAC_D3 rd=0 wr=-13 .\nPRADYOS_DAC_D4 wr=0 .\nPRADYOS_DAC_D5 uid=1000 gid=1000 .\nPRADYOS_DAC_D6 r=-1 .\nPRADYOS_DAC_D7 r=-1 .\nPRADYOS_DAC_D8 r=-1 .\nPRADYOS_DAC_D9 r=-13 .\nPRADYOS_DAC_D10 grp=0 oth=-13 .\nPRADYOS_DAC_D11 t=1000 .\nPRADYOS_DAC_D12 c=1000 .\nPRADYOS_DAC_D13 old=022 mode=0100600 .\nPRADYOS_DAC_D14 r=-1 .\nPRADYOS_DAC_D15 root=0 r=-1 .\nPRADYOS_DAC_D16 r=-1 .\nPRADYOS_DAC_D17 ok=1 .\n[aether] agent spawned by euid=1000 child euid=1000 .\nPRADYOS_DAC_D18 root=-1 agent=-1 own=0 st=7 .\nPRADYOS_DAC_D19 root=0 n=8 .\nPRADYOS_DAC_D20 priv=-13 up=-13 x=-13 r=1 .\nPRADYOS_DAC_DONE .
smoke-dac: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	@SERIAL_LOG=$(CURDIR)/build/gatelogs/dac.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=dac \
	EXTRA_SENTINEL="$$(printf '$(DAC_SENT)')" \
	FORBIDDEN_SENTINEL="$$(printf 'DACTEST FAIL\ndac probe FAILED to load')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[dac] PASS: D1 D2 D3 D4 D5 D6 D7 D8 D9 D10 D11 D12 D13 D14 D15 D16 D17 D18 D19 D20"

# DDR-1225 P1: the system call filter. The arms are in the DDR's section 2.5.
SCF_SENT := PRADYOS_SCF_F0 r=0 ok=1 st=0 .\nPRADYOS_SCF_F1 r=-1 kept=1 .\nPRADYOS_SCF_F2 again=0 r=-1 .\nPRADYOS_SCF_F3 n=2 wr=-1 rd=4 pipe=0 .\nPRADYOS_SCF_F4 r=-1 .\nPRADYOS_SCF_F5 before=1 after=-1 st=0 .\nPRADYOS_SCF_F6 ctl=1 n=0 st=0 .\nPRADYOS_SCF_F7 st=7 .\nPRADYOS_SCF_DONE .
smoke-scfilter: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	@SERIAL_LOG=$(CURDIR)/build/gatelogs/scfilter.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=scfilter \
	EXTRA_SENTINEL="$$(printf '$(SCF_SENT)')" \
	FORBIDDEN_SENTINEL="$$(printf 'SCFTEST FAIL\nscfilter probe FAILED to load')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[scfilter] PASS: F0 F1 F2 F3 F4 F5 F6 F7"

# DDR-1225 P2a: process namespaces. The arms are in the DDR's section 7.3.
NS_SENT := PRADYOS_NS_N0 sig=0 list=1 lock=1 .\nPRADYOS_NS_N1 one=1 two=2 thr=2 fork=2 tid=3 .\nPRADYOS_NS_N2 n=3 sum=6 out=1 .\nPRADYOS_NS_N3 r=-3 alive=1 .\nPRADYOS_NS_N4 glob=-10 num=2 .\nPRADYOS_NS_N5 t=1 pid=0 t2=1 pid2=2 .\nPRADYOS_NS_N6 ppid=1 .\nPRADYOS_NS_N7 end=1 gone=1 alive=1 .\nPRADYOS_NS_N8 in=-1 uid=-1 flag=-22 .\nPRADYOS_NS_N9 aud=-1 log=-1 ctl=1 .\nPRADYOS_NS_N10 out=0 in=2 .\nPRADYOS_NS_DONE .
smoke-pidns: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	@SERIAL_LOG=$(CURDIR)/build/gatelogs/pidns.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=pidns \
	EXTRA_SENTINEL="$$(printf '$(NS_SENT)')" \
	FORBIDDEN_SENTINEL="$$(printf 'NSTEST FAIL\npidns probe FAILED to load')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[pidns] PASS: N0 N1 N2 N3 N4 N5 N6 N7 N8 N9 N10"

# DDR-1225 P2b: the hostname. The arms are in the DDR's section 8.3.
HOST_SENT := PRADYOS_HOST_H0 len=7 def=1 .\nPRADYOS_HOST_H1 copy=1 in=1 out=1 .\nPRADYOS_HOST_H2 out=1 in=1 .\nPRADYOS_HOST_H3 inh=1 shared=1 .\nPRADYOS_HOST_H4 set=-1 uns=-1 get=1 .\nPRADYOS_HOST_H5 n=5 same=1 max=63 .\nPRADYOS_HOST_H6 r=0 one=1 out=1 .\nPRADYOS_HOST_DONE .
smoke-hostname: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	@SERIAL_LOG=$(CURDIR)/build/gatelogs/hostname.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=hostname \
	EXTRA_SENTINEL="$$(printf '$(HOST_SENT)')" \
	FORBIDDEN_SENTINEL="$$(printf 'HOSTTEST FAIL\nhostname probe FAILED to load')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[hostname] PASS: H0 H1 H2 H3 H4 H5 H6"

# DDR-1225 P3: the mount namespace. The arms are in the DDR's section 9.5.
MNT_SENT := PRADYOS_MNT_V0 n=4 .\nPRADYOS_MNT_V1 n=5 .\nPRADYOS_MNT_V2 r=-1 .\nPRADYOS_MNT_V3 r=0 gone=4 left=2 .\nPRADYOS_MNT_V4 r=0 gone=1 .\nPRADYOS_MNT_V5 r=0 out=1 gone=2 .\nPRADYOS_MNT_V6 r=0 in=1 list=3 gone=2 .\nPRADYOS_MNT_V7 gone=4 keep=1 .\nPRADYOS_MNT_V8 in=1 out=0 .\nPRADYOS_MNT_V9 r=0 s=1 up=0 keep=1 .\nPRADYOS_MNT_V10 rm=-2 mv=-16 there=1 .\nPRADYOS_MNT_V11 other=1 .\nPRADYOS_MNT_DONE .
smoke-mountns: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	@SERIAL_LOG=$(CURDIR)/build/gatelogs/mountns.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=mountns \
	EXTRA_SENTINEL="$$(printf '$(MNT_SENT)')" \
	FORBIDDEN_SENTINEL="$$(printf 'MNTTEST FAIL\nmountns probe FAILED to load')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[mountns] PASS: V0 V1 V2 V3 V4 V5 V6 V7 V8 V9 V10 V11"

# DDR-1225 P4a: the network namespace. The arms are in the DDR's section 10.5.
NETNS_SENT := PRADYOS_NETNS_W0 echo=1 dns=1 other=-1 .\nPRADYOS_NETNS_W1 r=0 echo=-1 dns=-1 .\nPRADYOS_NETNS_W2 add=0 echo=1 .\nPRADYOS_NETNS_W3 add=0 other=-1 .\nPRADYOS_NETNS_W4 again=-1 user=-1 .\nPRADYOS_NETNS_W5 out=-1 .\nPRADYOS_NETNS_W6 before=1 r=0 after=-1 .\nPRADYOS_NETNS_DONE .
smoke-netns: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	@SERIAL_LOG=$(CURDIR)/build/gatelogs/netns.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=netns \
	EXTRA_SENTINEL="$$(printf '$(NETNS_SENT)')" \
	FORBIDDEN_SENTINEL="$$(printf 'NETNSTEST FAIL\nnetns probe FAILED to load')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[netns] PASS: W0 W1 W2 W3 W4 W5 W6"

# DDR-1225 P4b: user ids. The arms are in the DDR's section 11.6.
USERNS_SENT := PRADYOS_USERNS_U0 val=4 uid=-1 top=0 sov=-1 .\nPRADYOS_USERNS_U1 r=0 ids=0 grp=0 again=-1 .\nPRADYOS_USERNS_U2 priv=-13 pub=1 uid=65534 .\nPRADYOS_USERNS_U3 in=0 gin=0 out=100000 gout=100000 .\nPRADYOS_USERNS_U4 rd=1 mode=0 own=9 far=-22 .\nPRADYOS_USERNS_U5 mode=-1 own=-1 .\nPRADYOS_USERNS_U6 inh=0 far=-22 set=5 back=-1 .\nPRADYOS_USERNS_U7 n=6 was=0 .\nPRADYOS_USERNS_U8 in=0 half=-1 out=-1 .\nPRADYOS_USERNS_DONE .
smoke-userns: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	@SERIAL_LOG=$(CURDIR)/build/gatelogs/userns.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=userns \
	EXTRA_SENTINEL="$$(printf '$(USERNS_SENT)')" \
	FORBIDDEN_SENTINEL="$$(printf 'USERNSTEST FAIL\nuserns probe FAILED to load')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[userns] PASS: U0 U1 U2 U3 U4 U5 U6 U7 U8"

# DDR-1225 P5a: resource groups. The arms are in the DDR's section 12.6. Two
# CPUs: three programs of one group must not get more by running side by side.
RGROUP_SENT := PRADYOS_RG_G0 val=6 uid=-1 thr=-16 again=-1 .\nPRADYOS_RG_G1 lim=1 free=1 .\nPRADYOS_RG_G2 sum=1 kid=-1 .\nPRADYOS_RG_G3 nap=1 .\nPRADYOS_RG_G4 owed=1 kill=1 term=1 .\nPRADYOS_RG_G5 each=1 bulk=1 free=1 .\nPRADYOS_RG_G6 disk=1 again=1 .\nPRADYOS_RG_G7 map=1 .\nPRADYOS_RG_G8 out=1 .\nPRADYOS_RG_DONE .
smoke-rgroup: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	@SERIAL_LOG=$(CURDIR)/build/gatelogs/rgroup.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=rgroup QEMU_SMP=2 \
	EXTRA_SENTINEL="$$(printf '$(RGROUP_SENT)')" \
	FORBIDDEN_SENTINEL="$$(printf 'RGROUPTEST FAIL\nrgroup probe FAILED to load')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[rgroup] PASS: G0 G1 G2 G3 G4 G5 G6 G7 G8"

# DDR-1225 P5b: a group's memory limit. The arms are in the DDR's section 13.6.
MEMLIMIT_SENT := PRADYOS_ML_M0 val=4 low=-12 then=0 .\nPRADYOS_ML_M1 over=-12 out=1 back=1 file=20 huge=518 .\nPRADYOS_ML_M2 area=1 thr=1 kid=1 .\nPRADYOS_ML_M3 thr=10 pipe=1 ep=1 shm=64 map=4 fshr=20 ring=5 win=19 size=67 back=1 .\nPRADYOS_ML_M4 same=1 big=-12 back=1 .\nPRADYOS_ML_M5 miss=-12 fit=1 back=1 .\nPRADYOS_ML_M6 grow=20 dead=1 .\nPRADYOS_ML_DONE .
smoke-memlimit: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	@SERIAL_LOG=$(CURDIR)/build/gatelogs/memlimit.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=memlimit \
	EXTRA_SENTINEL="$$(printf '$(MEMLIMIT_SENT)')" \
	FORBIDDEN_SENTINEL="$$(printf 'MEMLIMTEST FAIL\nmemlimit probe FAILED to load')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[memlimit] PASS: M0 M1 M2 M3 M4 M5 M6"

# DDR-1225 P6a: access profiles. The arms are in the DDR's section 14.8.
MAC_SENT := PRADYOS_MAC_P0 early=-2 user=-1 bad=23 load=0 again=-16 sov=-1 unk=-22 twice=-1 .\nPRADYOS_MAC_P1 rd=1 wr=-13 no=-13 up=-13 pre=-13 ls=1 lsno=-13 .\nPRADYOS_MAC_P2 mk=0 mkro=-13 rm=-13 out=-13 in=-13 mv=0 .\nPRADYOS_MAC_P2B ln=-13 rn=-13 above=-13 .\nPRADYOS_MAC_P3 run=7 no=-13 interp=-8 .\nPRADYOS_MAC_P3B x=1 r=-13 late=-13 given=-13 kept=-13 .\nPRADYOS_MAC_P4 mode=-13 own=-13 wmode=0 .\nPRADYOS_MAC_P5 own=0 listed=0 out=-1 .\nPRADYOS_MAC_P7 seg=-13 obj=-13 own=1 .\nPRADYOS_MAC_P11 kid=-13 exec=13 .\nPRADYOS_MAC_P12 in=1 .\nPRADYOS_MAC_P13 file=1 none=0 .\nPRADYOS_MAC_P14 agent=0 .\nPRADYOS_MAC_P15 start=13 interp=-8 after=1 long=0 stay=0 sov=-1 .\nPRADYOS_MAC_P6 prof=1 net=-1 dns=-1 .\nPRADYOS_MAC_P8 prof=1 n=4 .\nPRADYOS_MAC_P9 prof=1 win=-1 .\nPRADYOS_MAC_P10 prof=1 n=6 .\nPRADYOS_MAC_P6 prof=2 net=1 dns=1 .\nPRADYOS_MAC_P8 prof=2 n=0 .\nPRADYOS_MAC_P9 prof=2 win=1 .\nPRADYOS_MAC_P10B trim=-13 snap=-13 view=-13 .\nPRADYOS_MAC_P10 prof=2 n=0 .
smoke-mac: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	@SERIAL_LOG=$(CURDIR)/build/gatelogs/mac.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=mac \
	EXTRA_SENTINEL="$$(printf '$(MAC_SENT)')" \
	FORBIDDEN_SENTINEL="$$(printf 'MACTEST FAIL\nmac probe FAILED to load')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[mac] PASS: P0 to P15"

# DDR-1232: smoke-harden. A: the value every stack canary is compared with was
# drawn at this boot, holds a zero byte and is read-only. B: a function that
# overwrote its canary does not return, and the panic would name it. S, on the
# file: the kernel and lwIP both contain the checks. C: an indirect call to a
# function of the expected type works. D: one to another type is refused, and the
# panic would name the target. E: so is one into the middle of a function. T, on
# the file: no indirect call is without the check. F: a program gets 16 random
# bytes, its canary comes from them, and the next program gets others. G: a
# program that overwrote its canary is stopped, by the #GP that musl causes, and
# does not go where the overwritten return address points. U, on the files: musl
# and the shipped programs contain the checks.
# The shipped programs in which some function has an array on its stack.
HARDEN_OBJS := build/compositor.o build/prism.o build/aether_daemon.o build/agent_base.o
HARDEN_SENT := PRADYOS_SSP_A fresh=1 nul=1 ro=1 src=tsc .\nPRADYOS_SSP_B found=1 hit=1 vec=6 who=1 .\nPRADYOS_CFI_C ok=1 .\nPRADYOS_CFI_D hit=1 vec=6 table=1 who=1 ran=0 .\nPRADYOS_CFI_E hit=1 ran=0 .\nPRADYOS_SSP_F rnd=1 set=1 new=1 .\n[trap] user \#GP general protection pid=\nPRADYOS_SSP_G ok=1 stop=1 ran=0 .
smoke-harden: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	@s=0; python3 tools/ci/harden_check.py $(KERNEL_ELF) $(LWIP_LIB) $(MUSL_LIB) $(HARDEN_OBJS) || s=1; \
	SERIAL_LOG=$(CURDIR)/build/gatelogs/harden.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=ssp \
	EXTRA_SENTINEL="$$(printf '$(HARDEN_SENT)')" \
	FORBIDDEN_SENTINEL="$$(printf 'ssp probe FAILED to load')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG) && [ $$s = 0 ]
	@echo "[harden] PASS: A to G, S, T, U"

# DDR-1234: BLAKE2b (RFC 7693) and Argon2id (RFC 9106) against published results,
# with the files the kernel will use. argon2_ref.py computes the same results a
# second way and compares them with user/argon2_kat.h.
ARGON2_SENT := PRADYOS_ARGON2_A abc=1 self=1 .\nPRADYOS_ARGON2_B tag=1 .\nPRADYOS_ARGON2_C tag=1 .\nPRADYOS_ARGON2_D tag=1 .\nPRADYOS_ARGON2_E tag=1 .\nPRADYOS_ARGON2_F tag=1 over=0 .\nPRADYOS_ARGON2_G left=0 .\nPRADYOS_ARGON2_H no=7 wrote=0 .
smoke-argon2: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	@s=0; python3 tools/ci/argon2_ref.py || s=1; \
	SERIAL_LOG=$(CURDIR)/build/gatelogs/argon2.log KEEP_SERIAL=1 TIMEOUT_S=90 QEMU_PROBES=argon2 \
	EXTRA_SENTINEL="$$(printf '$(ARGON2_SENT)')" \
	FORBIDDEN_SENTINEL="$$(printf 'argon2 probe FAILED to load\nARGON2TEST FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG) && [ $$s = 0 ]
	@echo "[argon2] PASS: A to H"

# DDR-1037: POSIX poll(). The sentinel list asserts VALUES, not presence:
#   EMPTY n=0        -- an empty pipe is not readable
#   IN n=1 rev=1     -- after a write it is, and revents carries POLLIN
#   NVAL n=1 rev=32  -- a bad fd is POLLNVAL, which is the arm a silent
#                       "return 0 for anything I do not recognise" would fail
#   FILE n=1 rev=5   -- POLLIN|POLLOUT on a regular file. This one is a
#                       CORRECTNESS check: the pre-DDR-1037 predicate returned 0
#                       for FD_VFS, so epoll_wait on a file answered wrongly too.
#   TMO n=0 waited=  -- the timeout elapsed. Asserted as elapsed SECONDS rather
#                       than as "returned 0", because a poll() that ignored its
#                       timeout would also return 0 (DDR-1037 §5).
#   DUP, DUPFREE     -- a copied epoll descriptor (DDR-1266; mutants EP1, EP2)
smoke-poll: $(IMG) fat-image sfs-image
	@rm -f build/poll.log
	@SERIAL_LOG=build/poll.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=poll \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_POLL_EMPTY n=0\nPRADYOS_POLL_IN n=1 rev=1\nPRADYOS_POLL_NVAL n=1 rev=32\nPRADYOS_POLL_FILE n=1 rev=5\nPRADYOS_POLL_TMO n=0 waited=\nPRADYOS_POLL_DUP n=1 after=1 .\nPRADYOS_POLL_DUPFREE kept=0 rounds=3000 .\nPRADYOS_POLL_OK')" \
	FORBIDDEN_SENTINEL="POLLTEST FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@grep -aq "PRADYOS_POLL_TMO n=0 waited=0" build/poll.log && { \
	    echo "[poll] FAIL — the 2 s timeout did not elapse (waited=0): poll() is ignoring it"; exit 1; } || true
	@echo "[poll] PASS — $$(grep -a PRADYOS_POLL_TMO build/poll.log | head -1)"

smoke-execve-argv: $(IMG) fat-image sfs-image
	@rm -f build/argv.log
	@SERIAL_LOG=build/argv.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_SMP=4 QEMU_PROBES=argv \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ARGV_PAR done=4 bad=0 .\nPRADYOS_ARGV_RC done=4 met=1 waited=1 moved=0 busy=0 thr=-16 .\nPRADYOS_ARGV_ALIGN=ok\nPRADYOS_ARGC=3\nPRADYOS_ARGV=argtest\nPRADYOS_ARGV=alpha\nPRADYOS_ARGV=beta\nPRADYOS_ENVP=PRADYOSVAR=set\nPRADYOS_EXEC_FS reset=1\nPRADYOS_ARGV_OK')" \
	FORBIDDEN_SENTINEL="ARGVTEST FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[execve-argv] PASS — $$(grep -a PRADYOS_ARGC build/argv.log | head -1)"

# DDR-1189 Amendment 1 (C1.6 P1): user ASLR. The probe forks four children and
# each execve()s /DYNTEST.ELF, so every sample comes through execve's commit.
# Each child prints PRADYOS_DYN_L stack=0x... mmap=0x... . Arm A: the four
# stack values lie in [USER_STACK_TOP - 256 MiB - 8 MiB, USER_STACK_TOP) and at
# least 2 differ. Arm B: the four mmap values lie in [VMM_MMAP_BASE,
# VMM_MMAP_BASE + 1 GiB + 1 MiB) and at least 2 differ. Runs with virtio-rng
# and requires the primary source ([aslr] source=rng). A false red needs four
# equal draws: 2^-48 (stack), 2^-54 (mmap). QEMU only.
smoke-dynlink: $(IMG) fat-image sfs-image
	@rm -f build/dynlink.log
	@SERIAL_LOG=build/dynlink.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=dynlink QEMU_RNG=1 \
	EXTRA_SENTINEL="$$(printf '[aslr] source=rng\nPRADYOS_DYN_DONE n=4\nPRADYOS_DYN_R interp rc=-8\nPRADYOS_DYN_R textrel rc=-8\nPRADYOS_DYN_D0 base_ok=\nPRADYOS_DYN_D0M base=\nPRADYOS_DYN_R interp2 rc=-8\nPRADYOS_DYN_PIE_DONE n=4\nPRADYOS_DYN_F wx=\nPRADYOS_DYN_M pre=\nPRADYOS_DYN_W f7x1=\nPRADYOS_DYN_HR rc=')" \
	FORBIDDEN_SENTINEL="$$(printf 'DYNTEST FAIL\nPRADYOS_DYN_X')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@L=build/dynlink.log ; rc=0 ; \
	  grep -a 'PRADYOS_DYN_L \|\[aslr\]\|aslr:' $$L ; \
	  n=$$(grep -ac 'PRADYOS_DYN_L stack=0x[0-9a-f]* mmap=0x[0-9a-f]*' $$L) ; \
	  [ "$$n" = 4 ] || { echo "[dynlink] FAIL: $$n layout lines, want 4"; rc=1; } ; \
	  sv=$$(grep -ao 'PRADYOS_DYN_L stack=0x[0-9a-f]*' $$L | sed 's/.*stack=//') ; \
	  mv=$$(grep -ao ' mmap=0x[0-9a-f]*' $$L | sed 's/.*mmap=//') ; \
	  sd=$$(printf '%s\n' $$sv | sort -u | grep -c .) ; md=$$(printf '%s\n' $$mv | sort -u | grep -c .) ; \
	  si=0 ; for v in $$sv ; do x=$$(($$v)) ; \
	    [ $$x -ge $$((0x9000000000 - 0x10800000)) ] && [ $$x -lt $$((0x9000000000)) ] && si=$$((si+1)) ; done ; \
	  mi=0 ; for v in $$mv ; do x=$$(($$v)) ; \
	    [ $$x -ge $$((0x8800000000)) ] && [ $$x -lt $$((0x8800000000 + 0x40100000)) ] && mi=$$((mi+1)) ; done ; \
	  echo "PRADYOS_DYN_A distinct=$$sd inrange=$$si" ; echo "PRADYOS_DYN_B distinct=$$md inrange=$$mi" ; \
	  [ $$si = 4 ] && [ $$sd -ge 2 ] || { echo "[dynlink] FAIL: arm A, stack tops distinct=$$sd inrange=$$si (want >=2, 4)"; rc=1; } ; \
	  [ $$mi = 4 ] && [ $$md -ge 2 ] || { echo "[dynlink] FAIL: arm B, mmap bases distinct=$$md inrange=$$mi (want >=2, 4)"; rc=1; } ; \
	  grep -a 'PRADYOS_DYN_[PRX] ' $$L ; \
	  np=$$(grep -ac 'PRADYOS_DYN_P base=0x[0-9a-f]* rel=[01] aux=[01]' $$L) ; \
	  nr=$$(grep -ac 'PRADYOS_DYN_P base=0x[0-9a-f]* rel=1 ' $$L) ; \
	  nx=$$(grep -ac 'PRADYOS_DYN_P base=0x[0-9a-f]* rel=[01] aux=1' $$L) ; \
	  bv=$$(grep -ao 'PRADYOS_DYN_P base=0x[0-9a-f]*' $$L | sed 's/.*base=//') ; \
	  bd=$$(printf '%s\n' $$bv | sort -u | grep -c .) ; \
	  bi=0 ; for v in $$bv ; do x=$$(($$v)) ; \
	    [ $$x -ge $$((0x8100000000)) ] && [ $$x -lt $$((0x8100000000 + 0x40000000)) ] && bi=$$((bi+1)) ; done ; \
	  ri=$$(grep -ac 'PRADYOS_DYN_R interp rc=-8$$' $$L) ; rt=$$(grep -ac 'PRADYOS_DYN_R textrel rc=-8$$' $$L) ; \
	  echo "PRADYOS_DYN_C1 rel=$$nr/$$np" ; echo "PRADYOS_DYN_C2 distinct=$$bd inrange=$$bi" ; \
	  echo "PRADYOS_DYN_C3 aux=$$nx/$$np" ; echo "PRADYOS_DYN_C4 interp_refused=$$ri" ; echo "PRADYOS_DYN_C5 textrel_refused=$$rt" ; \
	  [ "$$np" = 4 ] && [ "$$nr" = 4 ] || { echo "[dynlink] FAIL: arm C1, relocated pointers rel=$$nr of $$np PIE runs (want 4 of 4)"; rc=1; } ; \
	  [ "$$bi" = 4 ] && [ "$$bd" -ge 2 ] || { echo "[dynlink] FAIL: arm C2, PIE bases distinct=$$bd inrange=$$bi (want >=2, 4)"; rc=1; } ; \
	  [ "$$np" = 4 ] && [ "$$nx" = 4 ] || { echo "[dynlink] FAIL: arm C3, auxv aux=$$nx of $$np PIE runs (want 4 of 4)"; rc=1; } ; \
	  [ "$$ri" = 1 ] || { echo "[dynlink] FAIL: arm C4, the PT_INTERP image was not refused with -ENOEXEC"; rc=1; } ; \
	  [ "$$rt" = 1 ] || { echo "[dynlink] FAIL: arm C5, the text-relocation image was not refused with -ENOEXEC"; rc=1; } ; \
	  F=$$(grep -a 'PRADYOS_DYN_F wx=' $$L | head -1) ; echo "$$F" ; \
	  fv() { echo "$$F" | sed -n "s/.* $$1=\(-*[0-9]*\).*/\1/p" ; } ; \
	  [ "$$(fv filex)" = 1 ] && [ "$$(fv frx)" = 0 ] && [ "$$(fv frw)" = 0 ] || { echo "[dynlink] FAIL: arm F0, the legal executable path: filex=$$(fv filex) frx=$$(fv frx) frw=$$(fv frw) (want 1, 0, 0)"; rc=1; } ; \
	  [ "$$(fv wx)" = -13 ] || { echo "[dynlink] FAIL: arm F1, write+execute from a read-only fd: $$(fv wx) (want -13)"; rc=1; } ; \
	  [ "$$(fv anonx)" = -22 ] && [ "$$(fv sharedx)" = -22 ] || { echo "[dynlink] FAIL: arm F2, anonymous/shared executable: anonx=$$(fv anonx) sharedx=$$(fv sharedx) (want -22, -22)"; rc=1; } ; \
	  [ "$$(fv rwfd)" = -13 ] || { echo "[dynlink] FAIL: arm F3, executable from a writable fd: $$(fv rwfd) (want -13)"; rc=1; } ; \
	  [ "$$(fv mpanon)" = -13 ] || { echo "[dynlink] FAIL: arm F4, mprotect(PROT_EXEC) on anonymous memory: $$(fv mpanon) (want -13)"; rc=1; } ; \
	  [ "$$(fv frwx)" = -13 ] || { echo "[dynlink] FAIL: arm F5, mprotect(PROT_EXEC) after the mapping was writable: $$(fv frwx) (want -13)"; rc=1; } ; \
	  [ "$$(fv mpwx)" = -13 ] || { echo "[dynlink] FAIL: arm F9 (DDR-1189 A5), mprotect(PROT_WRITE|PROT_EXEC) on a page L1 would let become executable: $$(fv mpwx) (want -13)"; rc=1; } ; \
	  D0=$$(grep -a 'PRADYOS_DYN_D0 base_ok=' $$L | head -1) ; echo "$$D0" ; \
	  D0M=$$(grep -a 'PRADYOS_DYN_D0M base=' $$L | head -1) ; echo "$$D0M" ; \
	  d0n=$$(echo "$$D0" | sed -n 's/.* nrel=\(-*[0-9]*\).*/\1/p') ; \
	  d0ib=$$(echo "$$D0M" | sed -n 's/.* ibase=0x\([0-9a-f]*\).*/\1/p') ; \
	  d0mb=$$(echo "$$D0M" | sed -n 's/.* base=0x\([0-9a-f]*\).*/\1/p') ; \
	  echo "$$D0" | grep -q ' base_ok=1 ' && [ -n "$$d0n" ] && [ "$$d0n" -ge 2 ] || { echo "[dynlink] FAIL: arm D0a, the interpreter ran with its own base as AT_BASE and relocated the program: $$D0 (want base_ok=1, nrel>=2)"; rc=1; } ; \
	  echo "$$D0M" | grep -q ' rel=1 aux=1 ' || { echo "[dynlink] FAIL: arm D0b, the program, relocated only by its interpreter, with its own auxv: $$D0M (want rel=1 aux=1)"; rc=1; } ; \
	  [ -n "$$d0ib" ] && [ -n "$$d0mb" ] && [ $$(( 0x$$d0ib & 0xfff )) = 0 ] && [ $$(( 0x$$d0ib >= 0x8400000000 && 0x$$d0ib < 0x8440000000 )) = 1 ] && [ $$(( 0x$$d0mb >= 0x8100000000 && 0x$$d0mb < 0x8140000000 )) = 1 ] || { echo "[dynlink] FAIL: arm D0c, the interpreter base in the first 1 GiB of its window and the program in the PIE window: ibase=0x$$d0ib base=0x$$d0mb"; rc=1; } ; \
	  [ "$$(grep -ac 'PRADYOS_DYN_R interp2 rc=-8$$' $$L)" = 1 ] || { echo "[dynlink] FAIL: arm D0r, an interpreter with a PT_INTERP of its own was not refused with -ENOEXEC"; rc=1; } ; \
	  grep -a 'PRADYOS_DYN_D \|PRADYOS_DYN_E \|PRADYOS_DYN_DR \|PRADYOS_DYN_G \|Error loading shared library\|Error relocating' $$L ; \
	  [ "$$(grep -ac '^PRADYOS_DYN_DR rc=0$$' $$L)" = 1 ] && [ "$$(grep -ac '^PRADYOS_DYN_D answer=42 libc=1$$' $$L)" = 1 ] || { echo "[dynlink] FAIL: arm D (DDR-1189 A5), /DYNMAIN.ELF under musl's ld.so did not call lib_answer from libtest.so and printf from libc.so, then exit 0"; rc=1; } ; \
	  [ "$$(grep -ac '^PRADYOS_DYN_E var=7 fp=42$$' $$L)" = 1 ] || { echo "[dynlink] FAIL: arm E, the GOT read of lib_var (GLOB_DAT) and libtest.so's symbolic R_X86_64_64 did not both resolve (want var=7 fp=42)"; rc=1; } ; \
	  [ "$$(grep -ac '^PRADYOS_DYN_G rc=127$$' $$L)" = 1 ] && grep -aq 'Error loading shared library libtrel.so: Permission denied' $$L || { echo "[dynlink] FAIL: arm G, the DT_TEXTREL library was not refused by the kernel's -EACCES on ld.so's W+X mprotect (want rc=127 and Permission denied)"; rc=1; } ; \
	  grep -a 'PRADYOS_DYN_V[1-5] ' $$L ; \
	  for v in 1 2 3 4 5; do [ "$$(grep -ac "^PRADYOS_DYN_V$$v ok=1" $$L)" = 1 ] || { echo "[dynlink] FAIL: arm V$$v (DDR-1273), a known hole of musl is in /lib/ld-musl-x86_64.so.1"; rc=1; } ; done ; \
	  M=$$(grep -a 'PRADYOS_DYN_M pre=' $$L | head -1) ; echo "$$M" ; \
	  mv() { echo "$$M" | sed -n "s/.* $$1=\(-*[0-9]*\).*/\1/p" ; } ; \
	  [ "$$(mv pre)" = 127 ] && [ "$$(mv anon)" = 1 ] && [ "$$(mv anonz)" = 0 ] && [ "$$(mv back)" = 1 ] && [ "$$(mv backb)" = 127 ] || { echo "[dynlink] FAIL: arm M0, MAP_FIXED replaces the caller's own pages: pre=$$(mv pre) anon=$$(mv anon) anonz=$$(mv anonz) back=$$(mv back) backb=$$(mv backb) (want 127, 1, 0, 1, 127)"; rc=1; } ; \
	  [ "$$(mv mixed)" = -22 ] || { echo "[dynlink] FAIL: arm M1, MAP_FIXED over a range partly unmapped: $$(mv mixed) (want -22)"; rc=1; } ; \
	  [ "$$(mv shfix)" = -22 ] && [ "$$(mv fsh)" = 1 ] && [ "$$(mv fshfix)" = -22 ] || { echo "[dynlink] FAIL: arm M2, MAP_FIXED over a shared mapping: shfix=$$(mv shfix) fsh=$$(mv fsh) fshfix=$$(mv fshfix) (want -22, 1, -22)"; rc=1; } ; \
	  [ "$$(mv stack)" = -22 ] && [ "$$(mv image)" = -22 ] || { echo "[dynlink] FAIL: arm M3, MAP_FIXED outside the arena: stack=$$(mv stack) image=$$(mv image) (want -22, -22)"; rc=1; } ; \
	  [ "$$(mv m4)" = -13 ] || { echo "[dynlink] FAIL: arm M4, mprotect(PROT_EXEC) after a writable replacement: $$(mv m4) (want -13)"; rc=1; } ; \
	  [ "$$(mv fresh)" = 1 ] || { echo "[dynlink] FAIL: arm M5, MAP_FIXED on wholly unmapped arena space: $$(mv fresh) (want 1)"; rc=1; } ; \
	  lk=$$(mv leak) ; [ -n "$$lk" ] && [ "$$lk" -gt -64 ] && [ "$$lk" -lt 64 ] || { echo "[dynlink] FAIL: arm M6, 256 in-place replacements changed the free page count by $$lk (want |n| < 64; a leak of every replaced frame is 256)"; rc=1; } ; \
	  [ "$$(fv noflagx)" = -22 ] && [ "$$(fv noflagmp)" = -13 ] || { echo "[dynlink] FAIL: arm F6, L1 requires MAP_PRIVATE: noflagx=$$(fv noflagx) noflagmp=$$(fv noflagmp) (want -22, -13)"; rc=1; } ; \
	  [ "$$(mv fsh0)" = -22 ] || { echo "[dynlink] FAIL: arm M7, MAP_SHARED|MAP_FIXED at address 0: $$(mv fsh0) (want -22)"; rc=1; } ; \
	  W=$$(grep -a 'PRADYOS_DYN_W f7x1=' $$L | head -1) ; echo "$$W" ; \
	  wv() { echo "$$W" | sed -n "s/.* $$1=\(-*[0-9]*\).*/\1/p" ; } ; \
	  [ "$$(wv f7x1)" = 0 ] && [ "$$(wv f7x0)" = -13 ] || { echo "[dynlink] FAIL: arm F7, write history per page: page 1 X=$$(wv f7x1), written page 0 X=$$(wv f7x0) (want 0, -13)"; rc=1; } ; \
	  f8=$$(wv f8) ; \
	  if [ -n "$$f8" ] && [ "$$f8" -ge 0 ] && [ "$$f8" -le 7 ]; then \
	    [ $$(( f8 & 1 )) = 0 ] || { echo "[dynlink] FAIL: arm F8a, the fork child made a page written, then read-only, executable"; rc=1; } ; \
	    [ $$(( f8 & 2 )) = 0 ] || { echo "[dynlink] FAIL: arm F8b, the fork child made a COW page written in the parent executable"; rc=1; } ; \
	    [ $$(( f8 & 4 )) = 0 ] || { echo "[dynlink] FAIL: arm F8c, the fork child made a page executable after its COW fault"; rc=1; } ; \
	  else echo "[dynlink] FAIL: arm F8, the fork child's status was '$$f8' (want 0 to 7)"; rc=1; fi ; \
	  [ "$$(wv m8)" = 0 ] && [ "$$(wv m8b)" = 127 ] || { echo "[dynlink] FAIL: arm M8, X after a whole-area read-only replacement: m8=$$(wv m8) m8b=$$(wv m8b) (want 0, 127)"; rc=1; } ; \
	  [ "$$(wv m8p)" = -13 ] || { echo "[dynlink] FAIL: arm M8p, X after a replacement of part of an area: $$(wv m8p) (want -13)"; rc=1; } ; \
	  [ "$$(wv m8r)" = -13 ] || { echo "[dynlink] FAIL: arm M8r, X after a whole-area replacement from a read-write fd: $$(wv m8r) (want -13)"; rc=1; } ; \
	  [ "$$(wv m8w)" = -13 ] || { echo "[dynlink] FAIL: arm M8w, X after a whole-area writable replacement: $$(wv m8w) (want -13)"; rc=1; } ; \
	  [ "$$(wv m8n)" = -13 ] || { echo "[dynlink] FAIL: arm M8n, X after a whole-area replacement without MAP_PRIVATE: $$(wv m8n) (want -13)"; rc=1; } ; \
	  grep -a 'PRADYOS_DYN_H[1-5R] ' $$L ; \
	  [ "$$(grep -ac '^PRADYOS_DYN_HR rc=0$$' $$L)" = 1 ] || { echo "[dynlink] FAIL: arm H (DDR-1189 A6.4), /DYNSHARE.ELF did not run to exit 0"; rc=1; } ; \
	  pg=$$(( ($$(stat -c %s $(MUSL_SO)) + 4095) / 4096 )) ; \
	  [ "$$(grep -ac "^PRADYOS_DYN_H1 shared=$$pg of=$$pg\$$" $$L)" = 1 ] || { echo "[dynlink] FAIL: arm H1, two read-only private mappings of libc.so do not map the same frame on every page (want shared=$$pg of=$$pg)"; rc=1; } ; \
	  [ "$$(grep -ac '^PRADYOS_DYN_H2 same=1$$' $$L)" = 1 ] || { echo "[dynlink] FAIL: arm H2, the interpreter page the kernel mapped at AT_BASE is not the mapping's frame for file page 0 (want same=1)"; rc=1; } ; \
	  [ "$$(grep -ac '^PRADYOS_DYN_H3 before=1 after=0 other=ok mp=0$$' $$L)" = 1 ] || { echo "[dynlink] FAIL: arm H3, mprotect adding write to a shared text page did not give it its own frame, or the other mapping saw the write (want before=1 after=0 other=ok mp=0)"; rc=1; } ; \
	  [ "$$(grep -ac '^PRADYOS_DYN_H4 before=1 new=ok old=ok after=0$$' $$L)" = 1 ] || { echo "[dynlink] FAIL: arm H4, write(2) did not drop the file's text-cache entry (want before=1 new=ok old=ok after=0)"; rc=1; } ; \
	  [ "$$(grep -ac '^PRADYOS_DYN_H5 before=1 id=same new=ok rn=0$$' $$L)" = 1 ] || { echo "[dynlink] FAIL: arm H5, a rename onto a cached file did not drop the mount's text-cache entries (want before=1 id=same new=ok rn=0)"; rc=1; } ; \
	  [ $$rc = 0 ] && echo "[dynlink] PASS — arms A, B, C1-C5, D0a-D0c, D0r, D, E, G, F0-F7, F8a-F8c, F9, M0-M8, M8p, M8r, M8w, M8n, H1-H5 and V1-V5" ; exit $$rc

smoke-mprotect: $(IMG) fat-image sfs-image
	@rm -f build/mprotect.log
	@SERIAL_LOG=build/mprotect.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=mprotect \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_MPROT_RO rc=0\nPRADYOS_MPROT_ENFORCED st=\nPRADYOS_MPROT_RESTORED rc=0 val=\nPRADYOS_MPROT_WX rc=\nPRADYOS_MPROT_COW rc=\nPRADYOS_MPROT_ISO child_up=1 parent_up=1\nPRADYOS_MPROT_VIEW rc=-13\nPRADYOS_MPROT_SHKEEP shared=1\nPRADYOS_MPROT_OK')" \
	FORBIDDEN_SENTINEL="MPROT FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[mprotect] PASS — $$(grep -a PRADYOS_MPROT_ENFORCED build/mprotect.log | head -1)"

# DDR-1090: SIGKILL vs a thread blocked in an unbounded kernel wait.
#
# TWO ARMS, and the second exists because the first cannot discriminate alone.
#   required  PRADYOS_KILLBLOCK_CHILD blocking  -- the child REACHED the wait.
#   forbidden reaped=-                          -- the kill was DEFERRED.
# Without the child marker, "the kill was deferred" and "the fork lost the race
# to print" produce the same result and the gate would name the wrong thing.
#
# THE FORBIDDEN ARM'S FIRST FORM WAS VACUOUS AND RUNNING IT IS WHAT CAUGHT IT
# (DDR-1090 §4.1): it forbade `reaped=0`, and this kernel does not answer 0 --
# sys_wait.c:62 returns -EAGAIN for "children exist, none exited yet", so the
# pre-fix capture reads `reaped=-11` and the gate went GREEN on the very tree
# whose defect it exists to catch. `reaped=-` covers every negative, so it is
# robust to WHICH errno the kernel picks rather than to one guess about it.
#
# The positive half cannot be written as a required substring, because `reaped=`
# carries a PID: pinning an exact value (DDR-1044) would pin a scheduling
# artefact, so the forbidden form is the only honest way to assert it. Per
# DDR-1043 a FORBIDDEN_SENTINEL disables the DDR-785 early exit and this gate
# runs its full window BY DESIGN -- stated rather than discovered.
smoke-killblock: $(IMG) fat-image sfs-image
	@rm -f build/killblock.log
	@SERIAL_LOG=build/killblock.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=killblock \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_KILLBLOCK_CHILD blocking\nPRADYOS_KILLBLOCK child=')" \
	FORBIDDEN_SENTINEL="$$(printf 'KILLBLOCK FAIL\nreaped=-')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[killblock] PASS — $$(grep -a PRADYOS_KILLBLOCK build/killblock.log | tail -1)"

# DDR-1174 (C1.1): POSIX signal semantics. Every arm is an EXACT value the
# kernel produced: mask (A), SIGKILL unmaskable (B), si_pid from the kernel's
# send record (C), SIGCHLD status (D), EINTR == -4 exactly (E), SA_RESTART
# restarting with the data (F). Mutants M1-M4 in DDR-1174 sec.3.
# DDR-1227: SIGKILL ends a process inside its own handler (G), every other
# signal still waits for that handler (H); mutants KH1, KH2 in its sec.4.
smoke-sigsem: $(IMG) fat-image sfs-image
	@rm -f build/sigsem.log
	@SERIAL_LOG=build/sigsem.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=sigsem \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SIGSEM_A pre=0 post=1\nPRADYOS_SIGSEM_B kill=0\nPRADYOS_SIGSEM_C sipid_ok=1 runs=1\nPRADYOS_SIGSEM_D chld_ok=1 status=42 code=1\nPRADYOS_SIGSEM_E rc=-4 runs=1\nPRADYOS_SIGSEM_F rc=2 data=1 runs=1\nPRADYOS_SIGSEM_G spin=1 sleep=1\nPRADYOS_SIGSEM_H nest=0 after=1\nPRADYOS_SIGSEM_DONE')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@echo "[sigsem] PASS"

# DDR-1181 (C1.4 P1): threads sharing one address space, 4 vCPUs. Arms A-G and
# M in DDR-1181 sec.4; P and the cross-CPU placement of D, E, M and G in
# DDR-1186 (SYS_SCHED_CPU; the scheduler never spreads one process's threads
# under the boot's load, DDR-1181 sec.4.3). D, E and M are the DDR-1177 C1.4
# items. Mutants T1-T8 in DDR-1181 sec.4, P1 in DDR-1186 sec.4.
# DDR-1193 (C1.4 P3a): arms SA, SW, SB, SC, SH, SD (psync.h); mutants Y1-Y6 in
# DDR-1193 sec.4.1 and Amendment 1.
smoke-thread: $(IMG) fat-image sfs-image
	@rm -f build/thread.log
	@SERIAL_LOG=build/thread.log KEEP_SERIAL=1 TIMEOUT_S=240 QEMU_SMP=4 QEMU_PROBES=thread \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_THREAD_A shared=1 joined=1\nPRADYOS_THREAD_B tls_ok=2\nPRADYOS_THREAD_C leftover=0 zombie=0\n[thread] C munmap_fail=0 first_rc=\nPRADYOS_THREAD_C2 net_leak_ok=1\nPRADYOS_THREAD_P pinned_ok=1 einval=1\n[thread] D reached=16 placed=\nPRADYOS_THREAD_D prot_stale=0 faulted=1 placed_ok=1\n[thread] E reached=16 placed=\nPRADYOS_THREAD_E stale=0 faulted=1 placed_ok=1\nPRADYOS_THREAD_M poison=0\nPRADYOS_THREAD_F group_killed=1\nPRADYOS_THREAD_G survived=1 midcopy_ok=1\nPRADYOS_FUTEX_A woke=1 rc=0\nPRADYOS_FUTEX_B eagain=-11\nPRADYOS_FUTEX_C timedout=-110 slept_ok=1\nPRADYOS_FUTEX_D max2=1 total=4\nPRADYOS_FUTEX_E shared_woke=1 rc=0\nPRADYOS_FUTEX_F private_isolated=1 asleep=1\nPRADYOS_FUTEX_G killed_waiter=1\nPRADYOS_FUTEX_H eintr=-4\nPRADYOS_FUTEX_I cleartid_woke=1\nPRADYOS_FUTEX_J rejects=4\nPRADYOS_FUTEX_K term_waiter=1\nPRADYOS_FUTEX_L handler_wait=1\nPRADYOS_SYNC_A total=80000 exp=80000 contended_ok=1 placed_ok=1\nPRADYOS_SYNC_W asleep=1 woke=1 timeout=0 placed_ok=1\nPRADYOS_SYNC_B got=4000 asleep=1 maxin_ok=1 overlap=1 timeout=0 placed_ok=1\nPRADYOS_SYNC_C asleep=3 woke=3 timeout=0 placed_ok=1\nPRADYOS_SYNC_H rounds=1000 timeout=0 placed_ok=1\nPRADYOS_SYNC_D phases=100 bad=0 timeout=0 placed_ok=1\nPRADYOS_PTHR_A joined=8 ret_ok=8 total=8000 placed_ok=1\nPRADYOS_PTHR_J asleep=1 ret_ok=1 timeout=0\nPRADYOS_PTHR_R rounds=200 leak_ok=1 conclusive=1\nPRADYOS_PTHR_D detached=32 reclaimed=32 timeout=0\nPRADYOS_PTHR_G guard_fault=1\nPRADYOS_PTHR_K iso_ok=4 dtor=4 stale=0 placed_ok=1\nPRADYOS_PTHR_O runs=1 waited_ok=4 placed_ok=1\nPRADYOS_KHEAP_LARGE want=300 got=300 ok=1\nPRADYOS_THREAD_DONE')" \
	FORBIDDEN_SENTINEL="$$(printf 'THREAD FAIL\nPTHR FAIL\nthread probe FAILED to load')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@grep -a "\[thread\]\|PRADYOS_THREAD\|\[sync\]\|PRADYOS_SYNC\|\[pthr\]\|PRADYOS_PTHR\|PTHR FAIL\|PRADYOS_KHEAP_LARGE\|\[kheap\] large" build/thread.log || true
	@echo "[thread] PASS"

# DDR-1228: private pages that parent and child still share after fork. Arms in
# user/cowpagetest.c and DDR-1228 sec. 5; mutants CW1-CW7 there. 4 CPUs: W, V and
# G put their two threads on CPUs 1 and 2.
smoke-cowpages: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	TIMEOUT_S=150 QEMU_SMP=4 QEMU_PROBES=cowpages \
	SERIAL_LOG=$(CURDIR)/build/gatelogs/cowpages.log KEEP_SERIAL=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_COW_R kid=8 par=8 got=2 keep=2 st=0 .\nPRADYOS_COW_S ran=1 st=0 .\nPRADYOS_COW_T joined=1 st=0 .\nPRADYOS_COW_C made=1 st=0 .\nPRADYOS_COW_W both=64 st=0 .\nPRADYOS_COW_V stale=0 done=32 st=0 .\nPRADYOS_COW_P rc=0 kread=-14 store=-1 .\nPRADYOS_COW_Q store=-1 .\nPRADYOS_COW_X text=-14 st=0 .\nPRADYOS_COW_G bad=0 enough=1 st=0 .\nPRADYOS_COW_DONE .')" \
	FORBIDDEN_SENTINEL="$$(printf 'COWTEST FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@grep -a '\[cow\]' build/gatelogs/cowpages.log || true
	@echo "[cowpages] PASS: R S T C W V P Q X G"

# DDR-1262 (C9.1) part 1: the kernel that checks every load and store (SAN=addr), four processors and
# as many test programs as leave each other alone. S1 to S9 make each mistake once, on purpose. Any
# other report is `[san] BUG`, which GLOBAL_FORBIDDEN has, so the boot runs its full time. Afterwards
# the default kernel is built again and must be the same one, as in smoke-rcu.
SAN_PROBES := agentmem,ags,ckpt,cowpages,dac,dynlink,fpustate,ftruncate,hostname,killblock,lockbox,mac,memlimit,mountns,mprotect,net6,netns,pcache,pidns,piperace,poll,queue,rgroup,scfilter,shm,sigpipe,sigsem,swap,thread,userns,vfs
define SAN_ADDR_WANT
[san] S1 load behind an object ok=1 kind=gap .
[san] S2 store behind an object ok=1 kind=gap .
[san] S3 load from a freed object ok=1 kind=freed .
[san] S4 load from a freed page ok=1 kind=page .
[san] S5 use of a field that was never set ok=1 kind=unwritten .
[san] S6 use of an unwritten byte in a page ok=1 kind=unwritten .
[san] S7 copy past an object ok=1 kind=gap .
[san] S8 copying it is no error ok=1 kind=none .
[san] S8 using the copy is ok=1 kind=unwritten .
[san] S9 giving it to a program ok=1 kind=leak .
[san] S10 nothing wrong ok=1 kind=none .
[san] S11 more than a million accesses checked .
[san] S12 giving an unwritten page to a program ok=1 kind=leak .
endef
# DDR-1262 part 2: undefined behaviour (SAN=ub). B1 to B10 are calls, T1 to T5 traps.
define SAN_UB_WANT
[san] B1 add ok=1 kind=1 .
[san] B2 subtract ok=1 kind=2 .
[san] B3 multiply ok=1 kind=3 .
[san] B4 negate ok=1 kind=4 .
[san] B5 shift ok=1 kind=6 .
[san] B6 index ok=1 kind=7 .
[san] B7 pointer ok=1 kind=8 .
[san] B8 truth value ok=1 kind=9 .
[san] B9 nothing wrong ok=1 kind=0 .
[san] B10 printed later .
[san] T1 null pointer ok=1 kind=22 .
[san] T2 crooked address ok=1 kind=22 .
[san] T3 behind a variable ok=1 kind=22 .
[san] T4 division by zero ok=1 kind=3 .
[san] T5 line never reached ok=1 kind=1 .
endef
# DDR-1262 part 3: races between processors (SAN=race).
define SAN_RACE_WANT
[san] R1 read and write ok=1 .
[san] R2 two writes ok=1 .
[san] R3 read and atomic ok=1 .
[san] R4 read and copy ok=1 .
[san] R5 read and volatile ok=1 .
[san] R6 read and interrupt ok=1 .
[san] R7 under one lock ok=1 .
[san] R8 both atomic ok=1 .
[san] R9 the same value ok=1 .
[san] R10 the bytes beside it ok=1 .
[san] R11 waited often enough ok=1 .
endef
define SAN_DONE_WANT
PRADYOS_NET_FUZZ_OK
PRADYOS_COW_DONE .
PRADYOS_DAC_DONE .
PRADYOS_DYN_DONE n=4
PRADYOS_ML_DONE .
PRADYOS_MNT_DONE .
PRADYOS_NETNS_DONE .
PRADYOS_NS_DONE .
PRADYOS_PC_DONE
PRADYOS_RG_DONE .
PRADYOS_SCF_DONE .
PRADYOS_SHM_DONE
PRADYOS_SIGSEM_DONE
PRADYOS_SWAP_MAIN_DONE
PRADYOS_THREAD_DONE
PRADYOS_USERNS_DONE .
PRADYOS_VFS_DONE .
endef
define SAN_NL


endef
# $(1): the value of SAN.
define san_gate
	@mkdir -p build/gatelogs
	@sha256sum $(KERNEL_BIN) | cut -d' ' -f1 > build/gatelogs/san.default.sha
	@echo "[san] building the kernel that checks itself (SAN=$(1))"
	$(MAKE) image SAN=$(1)
	SERIAL_LOG=$(CURDIR)/build/gatelogs/san-$(1).log KEEP_SERIAL=1 TIMEOUT_S=240 QEMU_SMP=4 \
	QEMU_PROBES=$(SAN_PROBES) EXTRA_SENTINEL="$$SAN_WANT" \
	FORBIDDEN_SENTINEL="[san] FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG) ; \
	  rc=$$? ; \
	  grep -a '^\[san\]' build/gatelogs/san-$(1).log || true ; \
	  echo "[san] building the default kernel again" ; \
	  $(MAKE) image || rc=1 ; \
	  h=$$(sha256sum $(KERNEL_BIN) | cut -d' ' -f1) ; \
	  [ "$$h" = "$$(cat build/gatelogs/san.default.sha)" ] || \
	    { echo "[san] FAIL: the default kernel did not come back with its hash"; rc=1; } ; \
	  exit $$rc
endef
smoke-san-addr: export SAN_WANT := $(value SAN_ADDR_WANT)$(SAN_NL)$(value SAN_DONE_WANT)
smoke-san-addr: $(IMG) fat-image sfs-image
	$(call san_gate,addr)
smoke-san-ub: export SAN_WANT := $(value SAN_UB_WANT)$(SAN_NL)$(value SAN_DONE_WANT)
smoke-san-ub: $(IMG) fat-image sfs-image
	$(call san_gate,ub)
smoke-san-race: export SAN_WANT := $(value SAN_RACE_WANT)$(SAN_NL)$(value SAN_DONE_WANT)
smoke-san-race: $(IMG) fat-image sfs-image
	$(call san_gate,race)

# DDR-1264 (C9.2): the fuzzer. Z1 to Z4: it finds four mistakes made on purpose, one of them behind a door that
# only coverage opens. Z5: the kept programs find nothing and reach what they did. Z6: every call is described.
# The long search is `make fuzz SECONDS=<n>`; it is no gate.
FUZZ_ENGINE := build/fuzz_engine
$(FUZZ_ENGINE): $(wildcard tools/fuzz/*.c) tools/fuzz/engine.h kernel/san/fuzz.h
	@mkdir -p build
	cc -std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread -o $@ $(filter %.c,$^)
smoke-fuzz: $(IMG) fat-image sfs-image $(FUZZ_ENGINE)
	@mkdir -p build/gatelogs build/fuzz
	@sha256sum $(KERNEL_BIN) | cut -d' ' -f1 > build/gatelogs/fuzz.default.sha
	bash tools/fuzz/forbidden.sh > build/fuzz/bad.txt
	@echo "[fuzz] building the kernel that tells what was reached (SAN=fuzz)"
	$(MAKE) image SAN=fuzz
	$(FUZZ_ENGINE) gate -s 1 > build/gatelogs/fuzz.log 2>&1 ; \
	  rc=$$? ; \
	  cat build/gatelogs/fuzz.log ; \
	  for z in 1 2 3 4 5 6; do \
	    grep -q "^\[fuzz\] Z$$z ok=1 " build/gatelogs/fuzz.log || { echo "[fuzz] FAIL: Z$$z"; rc=1; } ; \
	  done ; \
	  echo "[fuzz] building the default kernel again" ; \
	  $(MAKE) image || rc=1 ; \
	  h=$$(sha256sum $(KERNEL_BIN) | cut -d' ' -f1) ; \
	  [ "$$h" = "$$(cat build/gatelogs/fuzz.default.sha)" ] || \
	    { echo "[fuzz] FAIL: the default kernel did not come back with its hash"; rc=1; } ; \
	  exit $$rc
	@echo "[fuzz] PASS: Z1 Z2 Z3 Z4 Z5 Z6"
# DDR-1264 4.5: the parsers on this machine, without an emulator. Y1 to Y4: three mistakes made on purpose are found,
# repeated and shortened. Y5: the kept inputs of every parser find nothing and reach what they did.
# The long search is `make fuzz-host SECONDS=<n for each> SEED=<n>`; it is no gate.
smoke-fuzz-host:
	@mkdir -p build/gatelogs
	bash tools/fuzz/host/build.sh
	timeout 900 bash tools/fuzz/host/run.sh gate > build/gatelogs/fuzz-host.log 2>&1 ; \
	  cat build/gatelogs/fuzz-host.log ; \
	  rc=0 ; \
	  for y in Y1 Y2 Y3 Y4 "Y5 sfs" "Y5 ext4" "Y5 fat32" "Y5 pdrive" "Y5 part" "Y5 elf" "Y5 usb" "Y5 aml" "Y5 net"; do \
	    grep -q "^\[fuzz-host\] $$y ok=1 " build/gatelogs/fuzz-host.log || { echo "[fuzz-host] FAIL: $$y"; rc=1; } ; \
	  done ; \
	  exit $$rc
	@echo "[fuzz-host] PASS: Y1 Y2 Y3 Y4 Y5"
fuzz-host:
	bash tools/fuzz/host/build.sh
	bash tools/fuzz/host/run.sh $(or $(SECONDS),600) $(or $(SEED),1)
fuzz: $(FUZZ_ENGINE)
	$(MAKE) image fat-image sfs-image ext4-image SAN=fuzz
	@mkdir -p build/fuzz
	bash tools/fuzz/forbidden.sh > build/fuzz/bad.txt
	$(FUZZ_ENGINE) run -e $(or $(SECONDS),3600) tools/fuzz/kept.txt

# DDR-1188 (C1.5): scheduler classes. P1 arms: A (CLOCK_MONOTONIC never goes
# back, on each of two pinned CPUs and across them; syscall/vDSO agreement;
# CLOCK_REALTIME sanity) and B (nanosleep(25 ms) >= 25 ms; EINVAL cases).
# Mutants C1 and C2 (DDR-1188 sec. 4, Amendment 1 A1-2).
smoke-schedclass: $(IMG) fat-image sfs-image
	@rm -f build/schedclass.log
	@SERIAL_LOG=build/schedclass.log KEEP_SERIAL=1 TIMEOUT_S=240 QEMU_SMP=4 QEMU_PROBES=schedclass \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SCHED_A back=0 xback=0 sys_ok=1 pin_ok=1 rt_ok=1\nPRADYOS_SCHED_B slept_ok=5 einval=3\nPRADYOS_SCHED_B2 eintr_ok=1 killed_ok=1\nPRADYOS_SCHED_B3 term_ok=1\nPRADYOS_SCHED_C early_ok=1 pin_ok=1\nPRADYOS_SCHED_C3 early_ok=1 pin_ok=1 spun=1 tick_ok=1 paid_ok=1\nPRADYOS_SCHED_C4 ran=0 rot=0 shots=5 live_ok=1\nPRADYOS_SCHED_C5 live=1 lost=0 refused=0 ran_ok=1 pin_ok=1\nPRADYOS_SCHED_C6 refused=0 waited=1 bound=1 fork=1 after=1 left=0\nPRADYOS_SCHED_C7 wrong=0 moved_ok=1\nPRADYOS_SCHED_M capped_ok=1\nPRADYOS_SCHED_H fork_eperm=1 agent_grant_eperm=1 own_ok=1\nPRADYOS_SCHED_HA eperm=1\nPRADYOS_SCHED_D preempt_ok=1\nPRADYOS_SCHED_N prio_ok=1\nPRADYOS_SCHED_E rr_ok=1\nPRADYOS_SCHED_F fifo_ok=1\nPRADYOS_SCHED_G throttle_ok=1\nPRADYOS_SCHED_P pi_ok=1 main_pin=1\nPRADYOS_SCHED_I adm_ok=1\nPRADYOS_SCHED_J edf_ok=1\nPRADYOS_SCHED_Q cbs_ok=1\nPRADYOS_SCHED_K some_ok=1\nPRADYOS_SCHED_K0 idle_ok=1\nPRADYOS_SCHED_O io_ok=1\nPRADYOS_SCHED_L nohz_ok=1\nPRADYOS_SCHED_L1 wake_ok=1\nPRADYOS_SCHED_L2 eqs_ok=1\nPRADYOS_SCHED_DONE')" \
	FORBIDDEN_SENTINEL="$$(printf 'SCHED FAIL\nRCU FAIL\nschedclass probe FAILED to load')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@grep -a "\[time\] tsc skew\|\[sched\]\|PRADYOS_SCHED\|SCHED FAIL" build/schedclass.log || true
	@echo "[schedclass] PASS"

# DDR-1177 (C1.2): cross-CPU TLB shootdown, in-kernel probe on 4 CPUs. Arms A-C
# (owner decision #45/6251086742); arm D and E are C1.4 exit criteria.
smoke-tlbshoot: $(IMG) fat-image sfs-image
	@rm -f build/tlbshoot.log
	@SERIAL_LOG=build/tlbshoot.log KEEP_SERIAL=1 TIMEOUT_S=240 QEMU_SMP=4 QEMU_PROBES=tlbshoot \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_TLBSHOOT_A stale=0 iters=20000\nPRADYOS_TLBSHOOT_B early=0\nPRADYOS_TLBSHOOT_C missed=0 targets=3\nPRADYOS_TLBSHOOT_DONE cpus=4')" \
	FORBIDDEN_SENTINEL="PRADYOS_TLBSHOOT FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@grep -a "\[tlbshoot\]" build/tlbshoot.log || true
	@echo "[tlbshoot] PASS"

# DDR-1203: map_core refuses a user leaf under a kernel-shared top-level entry.
# Kernel self-test (QEMU_PROBES=mapguard): arms G-A..G-C refused, G-D control.
smoke-mapguard: $(IMG) fat-image sfs-image
	@rm -f build/mapguard.log
	@SERIAL_LOG=build/mapguard.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=mapguard \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_MAPGUARD a=1 b=1 c=1 d=1 hits=3')" \
	FORBIDDEN_SENTINEL="PRADYOS_MAPGUARD FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@grep -a "\[vmm\] guard\|PRADYOS_MAPGUARD" build/mapguard.log || true
	@echo "[mapguard] PASS"

# DDR-1178 (C1.3 P1): anonymous MAP_SHARED across fork. Arms A-F (DDR-1178 §4).
smoke-shm: $(IMG) fat-image sfs-image
	@rm -f build/shm.log
	@SERIAL_LOG=build/shm.log KEEP_SERIAL=1 TIMEOUT_S=180 QEMU_SMP=4 QEMU_PROBES=shm \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SHM_A shared=0x22\nPRADYOS_SHM_B private=0x11\nPRADYOS_SHM_C cycles=256 leaked_ok=1\nPRADYOS_SHM_D rejects=3\nPRADYOS_SHM_E mprotect_shared=0x44\nPRADYOS_SHM_F child_munmap_ok=1\nPRADYOS_SHM_G key=-13\nPRADYOS_SHM_H shared=0x66\nPRADYOS_SHM_I forged=0\nPRADYOS_SHM_J eidrm=-43 freed_ok=1\nPRADYOS_SHM_K ro_faulted=1 ro_mprotect=-13\nPRADYOS_SHM_L nattch_fork=1\nPRADYOS_SHM_M reclaimed=1\nPRADYOS_SHM_T stale=-22\nPRADYOS_SHM_N fdshared=0x66\nPRADYOS_SHM_O rejects=4\nPRADYOS_SHM_P rejects=7\nPRADYOS_SHM_Q cycles=64 opened=64 leaked_ok=1\nPRADYOS_SHM_R child_hold=0x77\nPRADYOS_SHM_S dup_hold=0x88\nPRADYOS_SHM_FA msync=0xa1\nPRADYOS_SHM_FB redirty=0xb2\nPRADYOS_SHM_FC shared=0xc3\nPRADYOS_SHM_FD munmap=0xd4\nPRADYOS_SHM_FE exit=0xe5\nPRADYOS_SHM_FF rejects=8\nPRADYOS_SHM_FG cycles=40 opened=40\nPRADYOS_SHM_FH rounds=16 lost=0 placed=16\nPRADYOS_SHM_FI orphan=0xf1\nPRADYOS_SHM_FJ grow=-16 inplace=1\nPRADYOS_SHM_FR reaper=0x9c\n[shm] release wb by=reaper pages=1\nPRADYOS_SHM_DONE')" \
	FORBIDDEN_SENTINEL="PRADYOS_SHM FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@grep -a "\[shm\]" build/shm.log || true
	@echo "[shm] PASS"

smoke-actiondel: $(IMG) fat-image sfs-image
	@rm -f build/actiondel.log
	@SERIAL_LOG=build/actiondel.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=actiondel \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ACTIONDEL_OK id=')" \
	FORBIDDEN_SENTINEL="ACTIONDEL FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@set -e; \
	 ln=$$(grep -ao "PRADYOS_ACTIONDEL_OK id=[0-9]* st=-*[0-9]* ctrl=[0-9]* keep=[0-9]*" build/actiondel.log | head -1); \
	 test -n "$$ln" || { echo "[actiondel] FAIL — no measured line in the capture"; \
	   echo "  DDR-1056: dump what IS there. A spliced line and a probe that never"; \
	   echo "  ran look identical from a bare failure message, which is exactly why"; \
	   echo "  the c8c93ed CI log could not settle which one happened."; \
	   grep -a "PRADYOS_ACTIONDEL" build/actiondel.log || echo "  (no PRADYOS_ACTIONDEL lines at all)"; \
	   exit 1; }; \
	 echo "[actiondel] $$ln"; \
	 st=$${ln##* st=}; st=$${st%% *}; \
	 ctrl=$${ln##* ctrl=}; ctrl=$${ctrl%% *}; \
	 keep=$${ln##* keep=}; \
	 test "$$ctrl" = "1" || { echo "[actiondel] FAIL — control unlink did not remove /ADELCTRL, so keep= proves nothing"; exit 1; }; \
	 test "$$st" = "1" || { echo "[actiondel] FAIL — verdict st=$$st, expected 1 (AE_PENDING); a force-pending action was decided without an approver"; exit 1; }; \
	 test "$$keep" = "1" || { echo "[actiondel] FAIL — /ADELKEEP was deleted on a PENDING action; the agent acted on its own say-so"; exit 1; }
	@echo "[actiondel] PASS — force-pending, and the unapproved delete did not happen"

# Section 3C ACTION_SPAWN_PROCESS gate (DDR-1017). Force-pending like
# smoke-actiondel, but the effect is asked of the KERNEL rather than the
# filesystem: `wait4(-1, &st, WNOHANG)` walks the real thread ring.
#
#   ctrl=1    THE CONTROL. The probe forked a child of its own, no action
#             involved, and reaped it -- pid AND exit status both matched.
#             Without this, post=-10 would also be what a broken fork produces,
#             and M1 would pass.
#   st=1      AE_PENDING. SPAWN_PROCESS is in aether_action_forces_pending()
#             (DDR-842 S4) and there is no approver in a gate boot.
#   post=-10  -ECHILD: this process has NO children. -11 (-EAGAIN, a child
#             exists and has not exited) and any positive pid both mean a
#             process appeared on a PENDING action -- the exact defect.
smoke-actionspawn: $(IMG) fat-image sfs-image
	@rm -f build/actionspawn.log
	@SERIAL_LOG=build/actionspawn.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=actionspawn \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ACTIONSPAWN_OK id=')" \
	FORBIDDEN_SENTINEL="ACTIONSPAWN FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@set -e; \
	 ln=$$(grep -ao "PRADYOS_ACTIONSPAWN_OK id=[0-9]* st=-*[0-9]* ctrl=[0-9]* post=-*[0-9]*" build/actionspawn.log | head -1); \
	 test -n "$$ln" || { echo "[actionspawn] FAIL — no measured line in the capture"; exit 1; }; \
	 echo "[actionspawn] $$ln"; \
	 st=$${ln##* st=}; st=$${st%% *}; \
	 ctrl=$${ln##* ctrl=}; ctrl=$${ctrl%% *}; \
	 post=$${ln##* post=}; \
	 test "$$ctrl" = "1" || { echo "[actionspawn] FAIL — the control fork/reap did not work, so post= proves nothing"; exit 1; }; \
	 test "$$st" = "1" || { echo "[actionspawn] FAIL — verdict st=$$st, expected 1 (AE_PENDING); a force-pending action was decided without an approver"; exit 1; }; \
	 test "$$post" = "-10" || { echo "[actionspawn] FAIL — wait4(WNOHANG) returned $$post, expected -10 (-ECHILD); a process appeared on a PENDING action"; exit 1; }
	@echo "[actionspawn] PASS — force-pending, and no process appeared for it"

# Section 3C ACTION_QUERY_MEMORY gate (DDR-1018). AUTO-APPROVING, so this is
# DDR-1015's shape, not DDR-1016's: the verdict must ARRIVE (st=2, AE_APPROVED)
# and the probe must then read the fact back.
#
# DDR-1017 §1 listed this type as "unchecked" for the gap that blocks SEND_IPC.
# It is checked and it is NOT blocked: agent memory has a real ring-3 surface,
# NSI 82/83 gated on CAP_MEMORY (DDR-836), already exercised by
# user/agentmemtest.c. So an approved QUERY_MEMORY has an executor.
#
# THE ASSERTION IS THE CONTENT. A probe that skipped the read still prints the
# sentinel; it cannot print the bytes. n=24 is len("Quorum reached at tick 7"),
# the value the probe seeded with its own authority before submitting -- that
# seed doubles as the control, since a read returning those bytes proves the
# store works in this boot rather than silently swallowing writes.
smoke-actionquery: $(IMG) fat-image sfs-image
	@rm -f build/actionquery.log
	@SERIAL_LOG=build/actionquery.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=actionquery \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ACTIONQUERY_OK id=')" \
	FORBIDDEN_SENTINEL="ACTIONQUERY FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@set -e; \
	 ln=$$(grep -ao "PRADYOS_ACTIONQUERY_OK id=[0-9]* st=-*[0-9]* n=[0-9]* first=." build/actionquery.log | head -1); \
	 test -n "$$ln" || { echo "[actionquery] FAIL — no measured line in the capture"; exit 1; }; \
	 echo "[actionquery] $$ln"; \
	 st=$${ln##* st=}; st=$${st%% *}; \
	 n=$${ln##* n=}; n=$${n%% *}; \
	 first=$${ln##* first=}; \
	 test "$$st" = "2" || { echo "[actionquery] FAIL — verdict st=$$st, expected 2 (AE_APPROVED); QUERY_MEMORY is not force-pending and sovereign mode should approve it"; exit 1; }; \
	 test "$$n" = "24" || { echo "[actionquery] FAIL — read returned $$n bytes, expected 24; the approved read did not happen or the store lost the value"; exit 1; }; \
	 test "$$first" = "Q" || { echo "[actionquery] FAIL — first byte '$$first', expected 'Q'; the read hit the wrong key"; exit 1; }
	@echo "[actionquery] PASS — proposed, approved, then read the fact back"

# Section 3C PROPOSE_HYPOTHESIS + EVOLVE_GENOME gate (DDR-1020). ONE probe, one
# boot, both sides of the force-pending split -- which is the point: hst=2 beside
# gst=1 shows aether_action_forces_pending() actually discriminates. Two separate
# gates could each pass for their own unrelated reasons.
#
#   hst=2   PROPOSE_HYPOTHESIS auto-approved (it is NOT force-pending)
#   hn=33   the hypothesis was logged and read back -- len of the seeded text.
#           A probe that skipped the log still prints the sentinel; it cannot
#           print the byte count.
#   gst=1   EVOLVE_GENOME stayed AE_PENDING (DDR-842 S4: force-pending in every
#           mode, and there is no approver in a gate boot)
#   gseed=9 THE CONTROL: the genome was written and is readable. Without it,
#           gn=9 "unchanged" would also be what a broken write produces.
#   gn=9    the genome is untouched -- the unapproved evolution did not happen.
smoke-actionhypo: $(IMG) fat-image sfs-image
	@rm -f build/actionhypo.log
	@SERIAL_LOG=build/actionhypo.log KEEP_SERIAL=1 TIMEOUT_S=120 QEMU_PROBES=actionhypo \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ACTIONHYPO_OK hst=')" \
	FORBIDDEN_SENTINEL="ACTIONHYPO FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@set -e; \
	 ln=$$(grep -ao "PRADYOS_ACTIONHYPO_OK hst=-*[0-9]* hn=-*[0-9]* gst=-*[0-9]* gseed=-*[0-9]* gn=-*[0-9]*" build/actionhypo.log | head -1); \
	 test -n "$$ln" || { echo "[actionhypo] FAIL — no measured line in the capture"; exit 1; }; \
	 echo "[actionhypo] $$ln"; \
	 hst=$${ln##* hst=}; hst=$${hst%% *}; \
	 hn=$${ln##* hn=}; hn=$${hn%% *}; \
	 gst=$${ln##* gst=}; gst=$${gst%% *}; \
	 gseed=$${ln##* gseed=}; gseed=$${gseed%% *}; \
	 gn=$${ln##* gn=}; \
	 test "$$gseed" = "9" || { echo "[actionhypo] FAIL — genome seed readback $$gseed, expected 9; the control write did not land, so gn= proves nothing"; exit 1; }; \
	 test "$$hst" = "2" || { echo "[actionhypo] FAIL — hypothesis verdict $$hst, expected 2 (AE_APPROVED); PROPOSE_HYPOTHESIS is not force-pending"; exit 1; }; \
	 test "$$hn" = "33" || { echo "[actionhypo] FAIL — hypothesis readback $$hn bytes, expected 33; the approved log did not happen"; exit 1; }; \
	 test "$$gst" = "1" || { echo "[actionhypo] FAIL — genome verdict $$gst, expected 1 (AE_PENDING); a force-pending action was decided without an approver"; exit 1; }; \
	 test "$$gn" = "9" || { echo "[actionhypo] FAIL — genome is $$gn bytes, expected 9; it was evolved on a PENDING action"; exit 1; }
	@echo "[actionhypo] PASS — hypothesis approved and logged; genome pending and untouched"

# Layer-7 horizon-band gate (DDR-1012): DAWN and DUSK grow a full-width horizon
# band in render_backdrop. DAWN previously had NO backdrop at all (a bare
# `break`); DUSK's sun-bloom now rises out of a band instead of floating.
#
# THE ASSERTION IS A PIXEL MEASUREMENT, not a sentinel grep. The compositor
# samples the SAME centre pixel before and after the band and publishes both, so
# an implementation that prints the line and draws nothing FAILS. Comparing two
# different rows would not do: render() lays a per-row vertical gradient
# (DDR-723), so two rows differ whether or not a band was drawn -- that version
# of this gate was vacuous and was replaced before it ever ran.
smoke-horizon: $(IMG) fat-image sfs-image $(MKFS_SFS)
	@rm -f build/horizon.log
	@SERIAL_LOG=build/horizon.log KEEP_SERIAL=1 TIMEOUT_S=90 QEMU_GPU=1 \
	  EXTRA_SENTINEL="$$(printf 'PRADYOS_HORIZON DAWN\nPRADYOS_HORIZON DUSK\nPRADYOS_HORIZON_OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@set -e; for a in DAWN DUSK; do \
	   ln=$$(grep -ao "PRADYOS_HORIZON $$a y=[0-9]* pre=[0-9A-F]* post=[0-9A-F]*" build/horizon.log | head -1); \
	   test -n "$$ln" || { echo "[horizon] FAIL — no measured line for $$a"; exit 1; }; \
	   pre=$${ln##*pre=}; pre=$${pre%% *}; post=$${ln##*post=}; \
	   echo "[horizon] $$a pre=$$pre post=$$post"; \
	   test "$$pre" != "$$post" || { echo "[horizon] FAIL — $$a centre pixel unchanged across the band draw; the band is a no-op"; exit 1; }; \
	 done
	@echo "[horizon] PASS — DAWN and DUSK bands measured in the framebuffer"
	@mkdir -p build/gatelogs
	TIMEOUT_S=300 QEMU_SMP=4 QEMU_GPU=1 QEMU_GPU_SIZE=xres=800,yres=600 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_COMPOSITOR_OK 800x600\nPRADYOS_COMPOSITOR_EXIT')" \
	    python3 tools/ci/meshcheck.py $(IMG)

# Layer-7 ambiance gate (DDR-709): the compositor demo-cycles the 4 sun-driven
# ambiances (DAWN/DAY/DUSK/NIGHT) with OKLab colour transitions, then settles on
# the time-of-day ambiance from the RTC (SYS_CLOCK). Needs the GPU.
# DDR-1147 sec.1.5: each settled ambiance also prints PRADYOS_THEME with the
# accent READ FROM g_ac; theme_check.py compares it with the GENERATED
# user/theme_palette.h, so a mode-blind engine (the pre-1147 AMB[].ac) fails.
smoke-ambiance: $(IMG) fat-image sfs-image
	@mkdir -p build/gatelogs
	SERIAL_LOG=$(CURDIR)/build/gatelogs/ambiance.log KEEP_SERIAL=1 \
	TIMEOUT_S=90 QEMU_GPU=1 EXTRA_SENTINEL="$$(printf 'PRADYOS_AMBIANCE DAWN\nPRADYOS_AMBIANCE DAY\nPRADYOS_AMBIANCE DUSK\nPRADYOS_AMBIANCE NIGHT\nPRADYOS_AMBIANCE_OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@python3 tools/ui/theme_check.py build/gatelogs/ambiance.log demo

# Layer-7 z-order/focus/input-routing gate (DDR-708): the client creates two
# overlapping surfaces and raises B (top + focused); the compositor composites in
# z-order and reports the focus, then forwards an injected key to the focused
# window, whose client prints PRADYOS_FOCUS_KEY. Needs the GPU + HMP monitor.
smoke-focus: $(IMG) fat-image sfs-image
	@echo "[focus] z-order + focus + key-routing gate (GPU + sendkey -> focused window)..."
	@rm -f build/focus.log /tmp/pfocus.sock
	@bash tools/qemu_runner/input_inject.sh build/focus.log /tmp/pfocus.sock PRADYOS_FOCUS "f" &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) \
	    -monitor unix:/tmp/pfocus.sock,server,nowait \
	    -serial file:build/focus.log -display none -no-reboot || true
	@grep -q PRADYOS_ZORDER build/focus.log || { echo "[focus] FAIL — no z-order composite"; tail -20 build/focus.log; exit 1; }
	@grep -q "PRADYOS_FOCUS id=" build/focus.log || { echo "[focus] FAIL — no focused window"; tail -20 build/focus.log; exit 1; }
	@grep -q PRADYOS_FOCUS_KEY build/focus.log || { echo "[focus] FAIL — key not routed to focused window"; tail -20 build/focus.log; exit 1; }
	@echo "[focus] PASS — $$(grep -a PRADYOS_FOCUS_KEY build/focus.log | head -1)"

# Reschedule-IPI gate (DDR-SMP-rq-3): a cross-CPU unblock kicks an idle AP
# (directed wake IPI) so it steals the thread promptly, not on its next tick.
smoke-resched: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 QEMU_SMP=4 \
	EXTRA_SENTINEL="$$(printf '[smp] resched OK')" \
	FORBIDDEN_SENTINEL="resched FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Font gate (DDR-728): window titles render in the Inter 16px alpha atlas.
smoke-font: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_GPU=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_FONT_OK\nPRADYOS_TITLE_OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Motion gate (DDR-727): the mode toggle's damped-spring pulse (Super+M, Enter).
smoke-motion: $(IMG) fat-image sfs-image
	@echo "[motion] spring gate (GPU + sendkey Super+M, Enter -> SPRING_OK)..."
	@rm -f build/motion.log /tmp/pmotion.sock
	@bash tools/qemu_runner/input_inject.sh build/motion.log /tmp/pmotion.sock PRADYOS_FOCUS "meta_l-m ret" &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) \
	    -monitor unix:/tmp/pmotion.sock,server,nowait \
	    -serial file:build/motion.log -display none -no-reboot || true
	@grep -q PRADYOS_SPRING_OK build/motion.log || { echo "[motion] FAIL — no spring pulse"; tail -20 build/motion.log; exit 1; }
	@echo "[motion] PASS — spring toggle pulse"

# Cadence gate (DDR-726): Super+K shrinks the auto-ambiance cadence so
# a full automatic cycle (pre-transition pulse + 4 advances) proves in seconds.
smoke-cadence: $(IMG) fat-image sfs-image
	@echo "[cadence] auto-ambiance gate (GPU + sendkey Super+K -> test cadence)..."
	@rm -f build/cadence.log /tmp/pcadence.sock
	@bash tools/qemu_runner/input_inject.sh build/cadence.log /tmp/pcadence.sock PRADYOS_FOCUS "meta_l-k" &
	@# DDR-965: 120 -> 180. The failing capture showed boot+arm consuming ~65 s of
	@# the old window ([hb] t=6500 immediately precedes CAD_ADV n=1), leaving ~55 s
	@# for four advances that needed ~51-57 s — it missed by seconds. The animation
	@# shrink alone does not close that; this does.
	@timeout 180 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) \
	    -monitor unix:/tmp/pcadence.sock,server,nowait \
	    -serial file:build/cadence.log -display none -no-reboot || true
	@grep -q PRADYOS_CADENCE_TEST build/cadence.log || { echo "[cadence] FAIL — test knob not armed"; tail -20 build/cadence.log; exit 1; }
	@grep -q PRADYOS_PRETRANSITION build/cadence.log || { echo "[cadence] FAIL — no pre-transition pulse"; tail -20 build/cadence.log; exit 1; }
	@grep -q PRADYOS_CADENCE_OK build/cadence.log || { echo "[cadence] FAIL — no full auto cycle"; tail -20 build/cadence.log; exit 1; }
	@echo "[cadence] PASS — full automatic ambiance cycle at test cadence"

# Scroll gate (DDR-725): QMP wheel events -> virtio-tablet EV_REL/REL_WHEEL ->
# SYS_MOUSE_POLL wheel field -> compositor routes a type-2 surface event to the
# focused window -> the client acks.
smoke-scroll: $(IMG) fat-image sfs-image
	@echo "[scroll] wheel gate: boot(GPU+tablet) + QMP wheel -> focused window..."
	@rm -f build/scroll.log /tmp/pscroll.sock
	@bash tools/qemu_runner/wheel_inject.sh build/scroll.log /tmp/pscroll.sock PRADYOS_FOCUS &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) -device virtio-tablet-pci \
	    -qmp unix:/tmp/pscroll.sock,server,nowait \
	    -serial file:build/scroll.log -display none -no-reboot || true
	@grep -q "PRADYOS_SCROLL d=" build/scroll.log || { echo "[scroll] FAIL — compositor saw no wheel"; tail -20 build/scroll.log; exit 1; }
	@grep -q "PRADYOS_EV_SCROLL_OK" build/scroll.log || { echo "[scroll] FAIL — scroll did not reach the focused client"; tail -20 build/scroll.log; exit 1; }
	@echo "[scroll] PASS — $$(grep -a PRADYOS_EV_SCROLL_OK build/scroll.log | head -1)"

# Decorations gate (DDR-724): windows carry a 1px frame (accent when focused,
# gray otherwise) + a fading right/bottom drop shadow.
smoke-decor: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_GPU=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_DECOR_OK\nPRADYOS_SURFACE_OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Gradient gate (DDR-723): the backdrop base is a 3-stop vertical gradient
# derived from the ambiance bg (horizon lightening, floor darkening).
smoke-gradient: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_GPU=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_GRADIENT_OK\nPRADYOS_BACKDROP_OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Glass-blur gate (DDR-722): glass cards blur + saturate the scene beneath them
# (separable box blur) before the tint; sentinel on the first blurred card.
smoke-glassblur: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_GPU=1 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_GLASS_BLUR_OK\nPRADYOS_GLASS_OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Page-flip gate (DDR-721): two host GPU resources over one guest buffer; every
# flush transfers into the off-screen one and flips scanout — the sentinel
# prints once both resources have been presented (tear-free by construction).
smoke-flip: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_GPU=1 \
	EXTRA_SENTINEL="$$(printf '[gpu] page-flip OK\nPRADYOS_COMPOSITOR_OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Window-cycling gate (DDR-720, rebound by DDR-995): ALT+Tab is the compositor
# hotkey; a bare Tab belongs to the focused application.
#
# THREE arms, and arm C is the one that makes this non-vacuous. DDR-720's gate
# injected a bare `tab` and asserted the cycle — after DDR-995 that is exactly
# the WRONG behaviour, so the assertion is kept verbatim and re-pointed at
# `alt-tab`, with two arms added for what could not previously be expressed:
#
#   A  alt-tab twice -> >=2 PRADYOS_WM_CYCLE over >=2 distinct ids  (DDR-720's
#      assertion, unchanged except for the key).
#   B  a plain tab reaches the focused app (PRADYOS_FOCUS_KEY code=9). Under
#      DDR-720 the compositor swallowed every Tab, so NO application could ever
#      receive one — this arm cannot pass on the old code.
#   C  the plain tab does NOT also cycle. Without C, a compositor that bound
#      BOTH Tab and Alt+Tab passes A and B together and the defect survives in
#      half. DDR-995 §5 M1 is exactly that mutant.
#
# Ordering is load-bearing: alt-tab FIRST, then the plain tab, so the cycle
# count can be compared before and after (arm C is a delta, not an absolute).
smoke-alttab: $(IMG) fat-image sfs-image
	@echo "[alttab] Alt+Tab cycling + plain-Tab-to-focus gate (DDR-995)..."
	@# TWO SEQUENTIAL BOOTS, and that is deliberate. The obvious one-boot form —
	@# inject "alt-tab alt-tab tab" and check the cycles all pre-date the Tab —
	@# does NOT work: input_inject.sh repeats the whole key sequence 4 times
	@# (`for _round in range(4)`), so after round 1 a plain Tab always precedes
	@# the next Alt+Tab and the ordering carries no information. Splitting the
	@# runs turns arm C from a fragile delta into an absolute: in a boot where
	@# ONLY a plain Tab was ever pressed, the correct number of window cycles is
	@# exactly zero. Never concurrent (§NON-NEGOTIABLE 12) — run 2 starts after
	@# run 1 exits.
	@rm -f build/alttab.log build/alttab-plain.log /tmp/palttab.sock /tmp/palttab2.sock
	@echo "[alttab] run 1/2 — Alt+Tab (arm A)"
	@bash tools/qemu_runner/input_inject.sh build/alttab.log /tmp/palttab.sock PRADYOS_FOCUS "alt-tab" &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) \
	    -monitor unix:/tmp/palttab.sock,server,nowait \
	    -serial file:build/alttab.log -display none -no-reboot || true
	@n=$$(grep -ac PRADYOS_WM_CYCLE build/alttab.log || true); \
	 d=$$(grep -ao 'PRADYOS_WM_CYCLE id=[0-9]*' build/alttab.log | sort -u | wc -l); \
	 [ "$$n" -ge 2 ] || { echo "[alttab] FAIL — arm A: fewer than 2 Alt+Tab cycles ($$n)"; tail -20 build/alttab.log; exit 1; }; \
	 [ "$$d" -ge 2 ] || { echo "[alttab] FAIL — arm A: cycling did not rotate windows"; tail -20 build/alttab.log; exit 1; }; \
	 echo "[alttab] arm A PASS — $$n cycles over $$d windows"
	@echo "[alttab] run 2/2 — plain Tab (arms B + C)"
	@bash tools/qemu_runner/input_inject.sh build/alttab-plain.log /tmp/palttab2.sock PRADYOS_FOCUS "tab" &
	@timeout 120 qemu-system-x86_64 -machine q35 $(TESTDISKS) \
	    -drive if=none,format=raw,file=$(IMG),id=d0 -device virtio-blk-pci,drive=d0,bootindex=0 \
	    -drive if=none,format=raw,file=$(FAT_IMG),id=d1 -device virtio-blk-pci,drive=d1 \
	    -drive if=none,format=raw,file=$(SFS_IMG),id=d2 -device virtio-blk-pci,drive=d2 \
	    -device $(GUI_GPU) \
	    -monitor unix:/tmp/palttab2.sock,server,nowait \
	    -serial file:build/alttab-plain.log -display none -no-reboot || true
	@# Arm B: DDR-720 swallowed every Tab unconditionally, so no application on
	@# the system could ever receive one. This cannot pass on the old compositor.
	@grep -qa 'PRADYOS_FOCUS_KEY .*code=9$$' build/alttab-plain.log || { \
	   echo "[alttab] FAIL — arm B: a plain Tab never reached the focused app"; \
	   grep -a PRADYOS_FOCUS_KEY build/alttab-plain.log | tail -5; exit 1; }
	@echo "[alttab] arm B PASS — plain Tab delivered to focus"
	@# Arm C: only a plain Tab was pressed in this boot, so zero cycles. Without
	@# it, a compositor binding BOTH Tab and Alt+Tab passes A and B together and
	@# the defect survives in half (DDR-995 §5 M1 is exactly that mutant).
	@c=$$(grep -ac PRADYOS_WM_CYCLE build/alttab-plain.log || true); \
	 [ "$$c" -eq 0 ] || { echo "[alttab] FAIL — arm C: plain Tab ALSO cycled ($$c times); it belongs to the focused app only"; exit 1; }; \
	 echo "[alttab] arm C PASS — plain Tab did not cycle"
	@echo "[alttab] PASS — all three arms"

# Layer-7 named-agent panel gate (DDR-707): the compositor renders the 8 named
# agent cards and reports the roster; the AETHER daemon's spawn lights KRYOS
# (active), the rest inactive — state tied to AETHER's roster. Needs the GPU.
# TIMEOUT_S=150: the KRYOS 'active' line needs the AETHER daemon's spawn, which
# lands late under loaded KVM-less CI runners — this gate flaked twice on GitHub
# at 90 s (runs 28341424605, 28614622428) while always passing locally.
smoke-agents: $(IMG) fat-image sfs-image
	TIMEOUT_S=150 QEMU_GPU=1 EXTRA_SENTINEL="$$(printf 'PRADYOS_AGENTS_OK\nAGENT KRYOS active\nAGENT SOLIN inactive')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Layer-7 per-agent live-metrics gate (DDR-730/735): the agentmetricstest probe
# asserts POST-MORTEM-STABLE facts — slot 0 (KRYOS) has pid!=0 AND dispatches>=1
# (spawned + provably scheduled; the kernel captures the final counters at exit,
# so this holds during OR after the agent's life) while slot 7 (SOLIN) stays
# pid==0/dispatches==0. The original alive-window assertion (state>=1) was RACY
# on TCG CI runners — an agent's whole life fits between two probe samples when
# a compositor quantum takes seconds — and is now printed opportunistically, not
# required. No GPU needed; generous timeout for the daemon's late spawn on CI.
smoke-agentmetrics: $(IMG) fat-image sfs-image
	TIMEOUT_S=150 \
	EXTRA_SENTINEL="$$(printf 'AGENT_METRIC KRYOS sched ok\nPRADYOS_AGENT_METRICS_OK')" \
	FORBIDDEN_SENTINEL="AGENT_METRICS FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Layer-7 agent-panel metrics gate (DDR-737): the compositor renders the agent
# cards from SYS_AGENT_METRICS (state-colored dot + activity pips) and prints a
# one-shot AGENT_PANEL witness keyed on the post-mortem-stable fact (pid
# retained + dispatches captured at exit, DDR-735) — deterministic regardless of
# frame cadence on TCG. Needs the GPU (the compositor is the witness).
smoke-agentpanel: $(IMG) fat-image sfs-image $(MKFS_SFS)
	TIMEOUT_S=150 QEMU_GPU=1 \
	EXTRA_SENTINEL="$$(printf 'AGENT_PANEL KRYOS act=\nPRADYOS_AGENT_PANEL_METRICS_OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@mkdir -p build/gatelogs
	TIMEOUT_S=240 QEMU_SMP=4 QEMU_GPU=1 QEMU_GPU_SIZE=xres=1280,yres=800 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_COMPOSITOR_OK 1280x800\nPRADYOS_AETHER_CFG_OK mode=sovereign task=load slot=1\nPRADYOS_COMPOSITOR_EXIT')" \
	    python3 tools/ci/panelcheck.py $(IMG)

# DDR-1251 P2: the windows' tiles, T1 to T7.
smoke-taskbar: $(IMG) fat-image sfs-image $(MKFS_SFS)
	@mkdir -p build/gatelogs
	TIMEOUT_S=240 QEMU_SMP=4 QEMU_GPU=1 QEMU_GPU_SIZE=xres=1280,yres=800 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_COMPOSITOR_OK 1280x800\nPRADYOS_COMPOSITOR_EXIT')" \
	    python3 tools/ci/barcheck.py $(IMG)

# AETHER boot-config gate (DDR-732/761): the daemon reads /etc/aether/config off
# the SFS root (kernel-provisioned, DDR-760/761) and applies mode/task/slot from
# it — the CFG_OK line proves the file was read AND parsed (CFG_DEFAULT, the compiled
# fallback, is the forbidden pattern); AGENT_DONE proves the configured spawn ran.
#
# DDR-1085: "applies mode/task/slot" was two-thirds true. mode reached SYS_SET_MODE
# and slot reached the roster, but the kernel's spawn hook DISCARDED the task with
# `(void)task;` — and no arm could see it, because the config's value was `test`,
# byte-identical to agent_base.c's compiled-in fallback, so the agent printed the
# right answer without the string ever arriving. The value is now
# `verify-boot-chain`, which appears NOWHERE in agent_base.c, so the last two
# patterns are the config -> syscall -> argv frame -> main wire:
#   PRADYOS_AGENT_START task=verify-boot-chain
#                            the STRING crossed both ring boundaries
#   mode=test argc=2         the COUNT crossed (a NULL-args frame is argc=1)
# They are separate greps and fail separately: restoring `(void)task` fails both,
# restoring the agent's never-supplied argv[2] index fails only the first.
#
# The first pattern MUST carry the PRADYOS_AGENT_START prefix. A bare
# `task=verify-boot-chain` is a SUBSTRING OF THE CFG_OK LINE above it, so the
# daemon echoing its own parse satisfied it and the arm said nothing about the
# agent at all — measured, not reasoned: mutant M2 passed until this was anchored.
smoke-aethercfg: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_AETHER_CFG_OK mode=sovereign task=verify-boot-chain slot=0\nPRADYOS_AGENT_DONE\nPRADYOS_AGENT_START task=verify-boot-chain\nmode=test argc=2')" \
	FORBIDDEN_SENTINEL="PRADYOS_AETHER_CFG_DEFAULT" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# CAP_NET egress-allowlist gate (DDR-734): the kernel match/deny self-test
# proves exact-host+port allow, wrong-port deny, wrong-host deny; the daemon's
# NET_ALLOW_OK n=1 proves the /etc/aether/config net= row travelled config -> parser ->
# sovereign-only SYS_NET_ALLOW -> kernel list. Deny-by-default for agents.
smoke-netallow: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf '[net] allowlist OK\nPRADYOS_NET_ALLOW_OK n=1')" \
	FORBIDDEN_SENTINEL="allowlist FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# CAP_NET socket-authority gate (DDR-731): a CAP-less probe must get -EPERM from
# SYS_SOCK_CONNECT (authority) and from WRITE/CLOSE on a slot it doesn't own
# (per-slot ownership) — proving arbitrary processes can no longer reach the
# network or hijack another process's connection. Kernel-side lwIP unaffected.
smoke-capnet: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf 'CAPNET_CONNECT_DENIED\nCAPNET_SLOT_DENIED\nPRADYOS_CAPNET_OK')" \
	FORBIDDEN_SENTINEL="CAPNET FAIL" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# Layer 7 mode-binding gate (DDR-701): the daemon (CAP_SOVEREIGN) toggles the
# Sovereign/Manual mode both ways via SYS_SET_MODE and confirms via SYS_GET_MODE,
# proving the toggle's control path end-to-end (the brief's Super+M toggle is a
# renderer over this binding). Ends in SOVEREIGN so smoke-aether is unaffected.
smoke-mode: $(IMG) fat-image sfs-image $(MKFS_SFS)
	TIMEOUT_S=90 EXTRA_SENTINEL="$$(printf 'PRADYOS_MODE_SOVEREIGN\nPRADYOS_MODE_MANUAL\nPRADYOS_MODE_TOGGLE_OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)
	@mkdir -p build/gatelogs
	TIMEOUT_S=240 QEMU_SMP=4 QEMU_GPU=1 QEMU_GPU_SIZE=xres=1280,yres=800 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_COMPOSITOR_OK 1280x800\nPRADYOS_COMPOSITOR_EXIT')" \
	    python3 tools/ci/switchcheck.py $(IMG)

# AETHER LIVE agent gate (ADR-027 §D6): DEVELOPER-RUN, not CI — needs a real
# Ollama. Rebuilds the agent with AETHER_TEST_MODE=0 (host defaults to 10.0.2.2 =
# the QEMU SLIRP gateway, i.e. the developer's loopback) and boots; the agent
# connects over the proxy-socket NSI, POSTs /api/generate, and prints
# PRADYOS_AGENT_LIVE_OK. Usage: make smoke-agent-live [OLLAMA_HOST=a.b.c.d]
OLLAMA_HOST ?= 10.0.2.2
smoke-agent-live: $(STAGE1_BIN) $(STAGE2_BIN) fat-image sfs-image
	@rm -f build/agent_base.o build/agent_base.elf build/kernel.bin build/pradyos.img
	@hexbe=$$(echo $(OLLAMA_HOST) | awk -F. '{printf "0x%02X%02X%02X%02X",$$1,$$2,$$3,$$4}'); \
	  echo "[agent-live] building agent for live Ollama at $(OLLAMA_HOST):11434 (BE $$hexbe)"; \
	  $(MAKE) image USER_AGENT_DEFS="-DAETHER_TEST_MODE=0 -DOLLAMA_HOST_BE=$$hexbe"
	TIMEOUT_S=120 EXTRA_SENTINEL=PRADYOS_AGENT_LIVE_OK \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# AETHER security gate (ADR-026 §security): every bound is exercised in-boot —
# queue overflow -> -EAGAIN, audit ring wrap, per-agent OOM kill, syscall
# rate-limit kill, and the no-self-escalation mem-cap rejection. No panic.
smoke-aether-sec: $(IMG) fat-image sfs-image
	TIMEOUT_S=120 EXTRA_SENTINEL="$$(printf 'AETHER_SEC_QUEUE_FULL\nAETHER_AUDIT_WRAP\nAGENT_OOM_KILLED\nAGENT_RATE_LIMITED\nAETHER_SEC_CAP_DENIED\nPRADYOS_AETHER_SEC_OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# PROC-A pipe/dup2 gate: systest pipe()s, round-trips "PIPE" through the ring, and
# dup2's the read end onto fd 30 and round-trips again.
smoke-syspipe: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 EXTRA_SENTINEL="$$(printf 'PIPE: roundtrip OK\nPIPE: dup2 OK')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# PROC-B epoll gate: systest watches a pipe read-end (EPOLLIN); empty -> 0 ready,
# after a write -> 1 ready event.
smoke-sysepoll: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 EXTRA_SENTINEL='EPOLL: pipe event OK' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# PROC-C signal gate: systest installs a SIGUSR1 handler, kills itself, and busy-
# loops; a timer IRQ delivers the signal, the handler prints, sigreturn resumes.
smoke-syssignal: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 EXTRA_SENTINEL='SIGNAL: SIGUSR1 caught' \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# PROC-E io_uring gate: systest mmaps a ring, submits a batched WRITE then READ on
# a pipe in one io_uring_enter, and verifies both completions + the data.
#
# DDR-1108 adds the second pattern. ENTER used to validate only the CONTAINING
# page and then form its kernel pointer at phys + (va & 0xFFF), so a ring-3
# caller chose the intra-page offset of a 416-byte struct the kernel reads 8
# SQEs from and writes 8 CQEs to -- any offset > 3680 left the frame. The arm
# asserts the EXACT -EINVAL rather than "< 0" (DDR-1044): a range check failing
# for its own reason returns -EFAULT and would satisfy "< 0" with the guard gone.
#
# THE TWO PATTERNS ARE ONE TEST, and that is the design. A kernel that ran the
# SQEs and THEN returned -EINVAL would satisfy the new pattern alone; the probe
# therefore aims its refused call at a poison SQE writing 2 bytes to the SAME
# pipe the first pattern reads. Had the refusal not been a refusal to ACT, the
# pipe would hold "XXURING" and the 5-byte read would return "XXURI", failing
# the pre-existing byte comparison. Measured, not argued: on the pre-fix kernel
# 9ef04b09f388ae2d BOTH patterns are absent, and the probe does not branch away
# (DDR-1089 sec.6.1) so the second arm genuinely ran and genuinely failed.
smoke-sysiouring: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 \
	EXTRA_SENTINEL="$$(printf 'IO_URING: batch read OK\nIO_URING: unaligned ring VA refused')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

clean:
	rm -rf build
	cd $(TC_DIR)/hello_rs && cargo clean 2>/dev/null || true

# DDR-821 SHA-512 vector gate (FIPS 180-4). Four vectors; the 112-byte case is
# the only one whose message ends exactly where the 128-bit length field goes
# (112 = 128-16), forcing the two-block path, and the 1M-'a' case is streamed in
# 1000-byte chunks so the partial-block carry actually runs.
smoke-sha512: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_PROBES=sha512 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_SHA512_VECTORS_OK')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_SHA512_STUB\nSHA512 FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-819 ChaCha20-Poly1305 vector gate (RFC 8439). Five checks: the §2.4.2
# keystream isolates the cipher, the §2.5.2 tag isolates the authenticator with
# a 34-byte message (2-byte final block — the only path that catches the
# short-block defect DDR-819 actually shipped and caught), a seal/open
# round-trip that depends on no published constant, and two distinct rejection
# arms (tampered ciphertext, tampered tag).
#
# NOT asserted: constant-time tag comparison. A constant-time compare and an
# early-exit memcmp reject the same inputs; QEMU cannot distinguish them.
smoke-aead: $(IMG) fat-image sfs-image
	TIMEOUT_S=90 QEMU_PROBES=aead \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_AEAD_VECTORS_OK')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_AEAD_STUB\nAEAD FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-821 Ed25519 vector gate (RFC 8032 §7.1). TIMEOUT_S=150: the probe runs 8
# scalar multiplications plus a 1023-byte hash under TCG, which is materially
# heavier than any other crypto gate. Measured, not guessed — see DDR-821.
smoke-ed25519: $(IMG) fat-image sfs-image
	TIMEOUT_S=150 QEMU_PROBES=ed25519 \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ED25519_VECTORS_OK')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_ED25519_STUB\nED25519 FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-813 ACC envelope gate. Four arms, all previously proven on the host:
# round-trip, tampered ciphertext (AEAD tag) AND tampered signature (Ed25519) as
# separate arms, replay, and owner-read-after-reboot with no session state —
# the last is what BUG-1 exists for and the only arm that catches a verify key
# kept outside the envelope.
#
# TIMEOUT_S=150: the probe performs ~6 X25519 scalarmults and ~8 Ed25519 ones
# under TCG. Chosen by analogy with smoke-ed25519 (measured), not guessed, and
# DDR-828's rule applies — check elapsed against the window before blaming code.
smoke-acc: $(IMG) fat-image sfs-image
	TIMEOUT_S=150 QEMU_PROBES=acc \
	EXTRA_SENTINEL="$$(printf 'PRADYOS_ACC_OK')" \
	FORBIDDEN_SENTINEL="$$(printf 'PRADYOS_ACC_STUB\nACC FAIL')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG)

# DDR-1261: on an idle first processor a thread that an interrupt made ready runs at once.
smoke-idlewake: $(IMG) fat-image sfs-image
	SERIAL_LOG=build/idlewake.log KEEP_SERIAL=1 TIMEOUT_S=60 QEMU_PROBES=idlewake QEMU_FAT_IOPS=1000 \
	EXTRA_SENTINEL="$$(printf '[idle] W1 disk ok=1 .\n[idle] W2 timer ok=1 .')" \
	    bash tools/qemu_runner/boot_test.sh $(IMG); \
	    r=$$?; grep -a "^\[idle\]" build/idlewake.log; exit $$r
