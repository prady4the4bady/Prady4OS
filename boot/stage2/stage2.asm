; boot/stage2/stage2.asm
; ============================================================================
; PRADYOS-BOOT — Stage 2 (real mode -> protected mode -> long mode -> kernel).
;
; Loaded by Stage 1 to physical 0x0000:0x7E00, entered in 16-bit real mode with
; CS=0 and DL = BIOS boot drive. Stage 2:
;   1. (real mode)  enable A20, walk the INT 15h E820 map, CPUID vendor + LM bit,
;                   and load the NEXUS kernel image to physical 0x400000 (4 MiB,
;                   DDR-733) — INT13 into a 0x10000 bounce buffer, then an
;                   unreal-mode a32 copy up (real mode can't write >= 1 MiB).
;   2. (real->32PM) load a GDT with 32-bit AND 64-bit descriptors, switch to
;                   32-bit protected mode, print "PRADYOS BOOT OK" (Phase 1 gate).
;   3. (32PM->64)   identity-map the low 1 GiB with 2 MiB pages, enable PAE +
;                   EFER.LME + paging, far-jump into 64-bit long mode.
;   4. (long mode)  jump to the kernel entry at 0x400000 (via its higher-half VMA).
;
; Memory map this stage establishes (all in identity-mapped low RAM):
;   0x00010000  INT13 bounce buffer (32 KiB per chunk)       [DDR-733]
;   0x00200000  transient stage2 stack top (boot.asm switches to the BSS stack)
;   0x00300000  PML4/PDPT/PD + PDPT_HI/PD_HI/PT_HI/PT_HI2 (7 x 4 KiB)
;   0x00400000  kernel image + BSS (flat binary, <= 4 MiB — the PT_HI span, DDR-1183 A2)
;
; Honest scope notes (see ADR-005): early identity map only; flat binary, no
; kernel ELF parsing (the load is dumb sectors -> memory; those are later
; slices if ever needed). The pre-DDR-733 flat load at 0x10000 was bounded by
; the top of conventional RAM (~575 KiB file+BSS) and the kernel outgrew it.
;
; References (verify, do not trust from memory):
;   - Intel SDM Vol.3 9.8.5 "Initializing IA-32e Mode" (PAE -> CR3 -> EFER.LME
;     -> CR0.PG -> far jump to a CS with the L bit set).
;   - Intel SDM Vol.3 9.9.2 "Switching Back to Real-Address Mode" (segment
;     descriptor caches persist across the switch — the unreal-mode load).
;   - AMD64 APM Vol.2 5.3 (4-level paging, 2 MiB PDE with PS bit).
;   - OSDev "Setting Up Long Mode" / "Unreal Mode".
;
; Build: nasm -f bin stage2.asm -o stage2.bin   (must stay <= 8 KiB)
; ============================================================================

BITS 16
ORG 0x7E00

COM1        equ 0x3F8
CODE32_SEL  equ 0x08            ; GDT entry 1
DATA32_SEL  equ 0x10            ; GDT entry 2
CODE64_SEL  equ 0x18            ; GDT entry 3 (L=1)
DATA64_SEL  equ 0x20            ; GDT entry 4

KERNEL_PHYS equ 0x00400000           ; 4 MiB (DDR-733): above the boot page tables,
                                     ; below the 16 MiB PMM floor — the ~575 KiB
                                     ; conventional-RAM ceiling no longer binds.
KERNEL_BOUNCE equ 0x00010000         ; real-mode INT13 bounce buffer (the old home)
KERNEL_VIRT equ 0xFFFFFFFF80000000   ; higher-half virtual base (matches kernel.ld)
KSTACK_TOP  equ 0x00200000
; Page tables live at 3 MiB — BELOW the relocated kernel at 4 MiB (DDR-733) and
; below the 16 MiB PMM floor (PMM_MIN_PHYS), within the 1 GiB low identity map,
; so they are reserved-by-construction and directly addressable. The kernel's
; window is 0x400000..0x800000 (the 4 MiB PT_HI+PT_HI2 span, DDR-1183 A2); a kernel growing past it
; is caught by the Makefile __bss_end check, and the tables can never be
; overrun (they sit outside the window entirely).
PML4        equ 0x00300000
PDPT        equ 0x00301000           ; low identity: PDPT
PD          equ 0x00302000           ; low identity: PD (1 GiB, 2 MiB pages)
PDPT_HI     equ 0x00303000           ; higher-half: PDPT (PML4[511])
PD_HI       equ 0x00304000           ; higher-half: PD   (PDPT_HI[510])
PT_HI       equ 0x00305000           ; higher-half: PT   (4 KiB pages -> kernel)
PT_HI2      equ 0x00306000           ; higher-half: PT for the second 2 MiB (DDR-1183 A2)

; Boot -> kernel handoff struct (see kernel/boot_info.h). Lives at a fixed low
; address (usable conventional RAM 0x500..0x7C00) so the kernel can find it.
; Layout: magic(4) count(4) cpu_vendor(16) long_mode(4) reserved(4) then the
; E820 entries (24 bytes each) at offset 32.
BOOT_INFO   equ 0x00004000
BOOT_MAGIC  equ 0x59445250     ; 'PRDY'
; DDR-1143 §10.4: the pristine kernel copy and its 32-byte handoff block at
; BOOT_INFO+0xFC0 (kernel/boot_info.h struct boot_kimg). The copy is taken from
; the SAME bounce buffer as the load, so it costs no second disk read.
KIMG_PHYS   equ 0x00800000     ; 8 MiB, below the 16 MiB PMM floor
KIMG_MAGIC  equ 0x474D494B     ; 'KIMG'
KIMG_SRC    equ 1              ; KIMG_SRC_BIOS
KIMG_SIZE   equ 58 * 0x8000    ; the read window; stage2 never learns the file size (DDR-1183)
KIMG_CHECK  equ KIMG_MAGIC ^ KIMG_SRC ^ KIMG_PHYS ^ KIMG_SIZE   ; hi words and reserved are 0

stage2_start:
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    mov [boot_drive], dl        ; Stage 1 left the boot drive in DL

    call serial_init
    call init_boot_info

    mov si, msg_s2
    call puts16

    call enable_a20
    mov si, msg_a20
    call puts16

    call do_e820
    call do_cpuid
    call load_kernel

    mov si, msg_pm
    call puts16

; --- Enter 32-bit protected mode. (Intel SDM Vol.3 9.9.1.) -------------------
    cli
    lgdt [gdt_desc]
    mov eax, cr0
    or eax, 1                   ; CR0.PE
    mov cr0, eax
    jmp CODE32_SEL:pm_entry

; ============================  16-bit helpers  ==============================

; Zero the 32-byte boot_info header and stamp the magic. ES is already 0.
; DDR-1142: also zero the 32-byte boot_fb block at BOOT_INFO+0xFE0, so this
; path states "no framebuffer" in memory instead of leaving whatever the BIOS
; left there (INV.13: the UEFI loader writes the same block). The E820 loop
; below caps at 32 entries (32 + 32*24 = 0x320), far clear of 0xFE0.
init_boot_info:
    cld
    mov di, BOOT_INFO
    xor ax, ax
    mov cx, 16                  ; 32 bytes
    rep stosw
    mov di, BOOT_INFO + 0xFC0
    mov cx, 32                  ; 64 bytes: boot_kimg (0xFC0) + boot_fb (0xFE0)
    rep stosw
    mov dword [BOOT_INFO], BOOT_MAGIC
    ret

; Fast A20 via System Control Port A (0x92); keep bit 0 clear (fast reset).
enable_a20:
    in al, 0x92
    test al, 0x02
    jnz .done
    or al, 0x02
    and al, 0xFE
    out 0x92, al
.done:
    ret

; Load the kernel image from disk to physical KERNEL_PHYS (4 MiB, DDR-733).
; Real mode cannot address >1 MiB directly, so each 64-sector chunk is INT13-read
; into the KERNEL_BOUNCE buffer at 0x10000 (free conventional RAM — the kernel's
; pre-DDR-733 home) and copied up with UNREAL MODE: a brief PM round-trip loads
; DS/ES with the 4 GiB DATA32_SEL descriptor, and the cached limits persist after
; the switch back to real mode (Intel SDM Vol.3 9.9.2 — descriptor caches are not
; reloaded by the mode switch). The unreal limits are RE-ARMED for every chunk,
; under cli, because a BIOS interrupt handler between chunks may reload segment
; registers and reset their cached limits; INT 13h itself runs with IF as the
; BIOS left it.
;
; DDR-960: 48 chunks = 1.5 MiB read window (was 32 = 1 MiB, DDR-827; 24 = 768 KiB
; before that, DDR-733). kernel.bin had reached 1,044,862 B against the 1 MiB
; window — 3,714 bytes of headroom — and every embedded ring-3 probe ELF costs a
; page-aligned 8,192 B, so no new probe fit. DDR-958 hit exactly that and had to
; route its gate through PRISM, which left sfs_rename ungated.
;
; The read is a FIXED count: stage 2 always reads and copies the whole window
; whatever the kernel's actual size, so the tail lands as garbage in the head of
; BSS — harmless, boot.asm zeroes BSS after the copy.
;
; Coupled numbers, and which of them actually moved this time:
;   1. this chunk count            48 x 64 x 512 = 1,572,864 B read   [CHANGED]
;   2. the Makefile size gate      1,048,576 -> 1,572,864             [CHANGED]
;   3. the disk image size         2 MiB, UNCHANGED. From LBA 17 a 2 MiB image
;                                  holds 2,088,448 B, comfortably past this
;                                  window; DDR-827 already grew it. This is the
;                                  first raise in the chain that does NOT need
;                                  the image to move — do not grow it reflexively.
;   4. DDR-831 scratch sector 4095 UNCHANGED. 48 chunks read through LBA 3089,
;                                  and a maximal kernel at the new size gate also
;                                  ends at LBA 3089. Any count <= 63 stays clear.
;
; The runtime ceiling is unchanged and is NOT this window: PT_HI below maps a
; 2 MiB span, so image + BSS <= 2 MiB. Measured at the time of this change,
; image + BSS = 1,196,288 B, i.e. 900,864 B of headroom -- two orders of
; magnitude more slack than the window had, which is why this is a chunk-count
; change and not a page-table change. If the window were ever FILLED, image + BSS
; would be 1,724,288 B, still 372,864 B under PT_HI: the size gate can never
; admit an image PT_HI cannot map. That invariant is what caps this at 48 rather
; than 56 or 64 -- at 64 the window alone equals the whole 2 MiB span, leaving
; zero room for BSS. All enforced by the Makefile.
;
; DDR-1183: 48 -> 52 chunks = 1,703,936 B. kernel.bin had reached 1,540,490 B
; (32,374 B of headroom) with two more probes pending that need ~20 KiB. The
; same coupled numbers, re-checked:
;   1. this chunk count and KIMG_SIZE above   52 x 64 x 512        [CHANGED]
;   2. the Makefile size gate                 1,572,864 -> 1,703,936 [CHANGED]
;      (the Makefile now also asserts 1 == 2 / 32 KiB, and KIMG_SIZE == 1)
;   3. the disk image                         2 MiB, UNCHANGED (holds 63 chunks)
;   4. DDR-831 scratch sector 4095            UNCHANGED: the read ends at LBA 3345
;   5. installer: 17 + kernel sectors < INST_ESP_LBA (4096)        holds
;   6. KIMG copy at 8 MiB: 1,703,936 B stays inside its own 2 MiB page and under
;      the 16 MiB PMM floor; kernel/boot_info.h KIMG_WINDOW follows    [CHANGED]
;   7. PT_HI (2 MiB): a FULL window plus the BSS measured at this change
;      (223,414 B) is 1,927,350 B, 169,802 B under the span. The invariant
;      "the size gate never admits an image PT_HI cannot map" holds; the next
;      raise past ~54 chunks needs PT_HI extended in stage2.asm AND loader.c.
;
; DDR-1183 Amendment 1: 52 -> 53 chunks = 1,736,704 B. The binding
; RCU_TORTURE=1 build reached 1,704,330 B (DDR-1208 on top of C1.5 P5; .text
; 23 B past a page). Re-checked: 1 count and KIMG_SIZE 53 [CHANGED]; 2 gate
; 1,736,704 [CHANGED]; 3 disk 2 MiB unchanged; 4 the read ends at LBA 3409;
; 5 3409 < 4096 holds; 6 KIMG_WINDOW 0x1A8000, 8 MiB + 0x1A8000 = 0x9A8000,
; still inside its 2 MiB page [CHANGED]; 7 PT_HI: a full window plus the BSS
; measured now (324,928 B) ends at phys 0x5F7540, 35,520 B under 0x600000.
; The Makefile enforces that ceiling on every build; growing past it needs
; PT_HI extended in stage2.asm AND loader.c.
;
; DDR-1183 Amendment 6: 57 -> 58 chunks = 1,900,544 B. The binding
; LOCKDEP=1 build of C2.1 P4b (huge pages) is 1,868,248 B, 472 B over
; 1,867,776 B (measured on the P4b prototype over 72468c0).
; Re-checked: 1 count and KIMG_SIZE 58 [CHANGED]; 2 gate 1,900,544 [CHANGED];
; 3 disk 2 MiB unchanged (63 chunks); 4 the read ends at LBA 3729; 5 3729 <
; 4096 holds; 6 KIMG_WINDOW 0x1D0000, 8 MiB + 0x1D0000 = 0x9D0000, still
; inside its 2 MiB page [CHANGED]; 7 the 4 MiB kernel window (A2) is
; unchanged; the Makefile enforces __bss_end <= 0x800000 (image + BSS <= 4 MiB). Five chunks
; remain before the disk image binds at 63 (DDR-1183 A6.2).
;
; DDR-1183 Amendment 5: 56 -> 57 chunks = 1,867,776 B. The binding
; LOCKDEP=1 and RCU_TORTURE=1 builds of C2.1 P2 (#177) exceed 1,835,008 B
; by 12,760 B and 8,664 B (measured on a27a46c).
; Re-checked: 1 count and KIMG_SIZE 57 [CHANGED]; 2 gate 1,867,776 [CHANGED];
; 3 disk 2 MiB unchanged (63 chunks); 4 the read ends at LBA 3665; 5 3665 <
; 4096 holds; 6 KIMG_WINDOW 0x1C8000, 8 MiB + 0x1C8000 = 0x9C8000, still
; inside its 2 MiB page [CHANGED]; 7 the 4 MiB kernel window (A2) is
; unchanged; the Makefile enforces image + BSS <= 0x800000.
;
; DDR-1183 Amendment 4: 55 -> 56 chunks = 1,835,008 B. The binding
; RCU_TORTURE=1 build reached 1,802,696 B with C2.1 P1b (DDR-1190 A2.14),
; 456 B over. Re-checked: 1 count and KIMG_SIZE 56 [CHANGED]; 2 gate
; 1,835,008 [CHANGED]; 3 disk 2 MiB unchanged (63 chunks); 4 the read ends
; at LBA 3601; 5 3601 < 4096 holds; 6 KIMG_WINDOW 0x1C0000, 8 MiB + 0x1C0000
; = 0x9C0000, still inside its 2 MiB page [CHANGED]; 7 the 4 MiB kernel
; window (A2) is unchanged; the Makefile enforces image + BSS <= 0x800000.
;
; DDR-1183 Amendment 3: 54 -> 55 chunks = 1,802,240 B. The binding
; RCU_TORTURE=1 build reached 1,769,880 B (C2.1 P1a on top of DDR-1211),
; 408 B over. Re-checked: 1 count and KIMG_SIZE 55 [CHANGED]; 2 gate
; 1,802,240 [CHANGED]; 3 disk 2 MiB unchanged (63 chunks); 4 the read ends
; at LBA 3537; 5 3537 < 4096 holds; 6 KIMG_WINDOW 0x1B8000, 8 MiB + 0x1B8000
; = 0x9B8000, still inside its 2 MiB page [CHANGED]; 7 the 4 MiB kernel
; window (A2) is unchanged; the Makefile enforces image + BSS <= 0x800000.
;
; go_unreal: cache a 4 GiB limit into DS and ES (clobbers AX; call with IF off).
go_unreal:
    push ds
    push es
    lgdt [gdt_desc]
    mov eax, cr0
    or  al, 1                       ; CR0.PE on
    mov cr0, eax
    jmp short .pm                   ; serialize
.pm:
    mov ax, DATA32_SEL
    mov ds, ax                      ; descriptor caches: base 0, limit 4 GiB
    mov es, ax
    mov eax, cr0
    and al, 0xFE                    ; back to real mode
    mov cr0, eax
    jmp short .rm
.rm:
    pop es                          ; real-mode selector values restored;
    pop ds                          ; the cached 4 GiB limits REMAIN (unreal)
    ret

load_kernel:
    mov si, msg_ldk
    call puts16
    mov dword [kdst], KERNEL_PHYS
    mov dword [kpdst], KIMG_PHYS
    mov cx, 58                      ; DDR-1183: 57->58 chunks = 1,900,544 B read window (A6)
.chunk:
    push cx
    mov si, kernel_dap              ; read 64 sectors -> bounce @0x10000
    mov ah, 0x42
    mov dl, [boot_drive]
    int 0x13
    jnc .got
    call chs_read_chunk             ; DDR-908: no EDD (El Torito HD emulation)
    jc .err
.got:
    add dword [kdap_lba], 64        ; next 64 sectors on disk
    cli                             ; no IRQ may touch DS/ES during the copy
    call go_unreal                  ; re-arm the 4 GiB limits (per chunk)
    mov esi, KERNEL_BOUNCE
    mov edi, [kdst]
    mov ecx, 0x8000 / 4             ; one 32 KiB chunk
    a32 rep movsd                   ; unreal copy: bounce -> high kernel
    mov esi, KERNEL_BOUNCE          ; DDR-1143 §10.4: the same chunk again,
    mov edi, [kpdst]                ; to the pristine copy the kernel can
    mov ecx, 0x8000 / 4             ; never touch once it runs
    a32 rep movsd
    sti
    add dword [kdst], 0x8000        ; next 32 KiB up high
    add dword [kpdst], 0x8000
    pop cx
    loop .chunk
    ; Describe the copy ONLY after every chunk landed: a block written up front
    ; would advertise a copy a failed read never finished (that path halts).
    mov dword [BOOT_INFO + 0xFC0], KIMG_MAGIC
    mov dword [BOOT_INFO + 0xFC4], KIMG_SRC
    mov dword [BOOT_INFO + 0xFC8], KIMG_PHYS
    mov dword [BOOT_INFO + 0xFD0], KIMG_SIZE
    mov dword [BOOT_INFO + 0xFDC], KIMG_CHECK
    ret
.err:
    mov si, msg_ldk_err
    call puts16
.halt:
    hlt
    jmp .halt

; --- CHS fallback (DDR-908) --------------------------------------------------
; The mirror of stage1's chs_load, for the same reason: the El Torito emulated
; drive is real but has no EDD. Both loaders read from disk, so both need it.
; Geometry from AH=08h, cached after the first query, never assumed.
; One sector per call, so no read can straddle a track boundary.
chs_read_chunk:
    pusha
    push es
    cmp word [chs_spt], 0
    jne .have_geom
    mov ah, 0x08
    mov dl, [boot_drive]
    xor di, di
    mov es, di                      ; some BIOSes require ES:DI=0 for AH=08h
    int 0x13
    jc .fail
    mov al, cl
    and ax, 0x003F                  ; CL[5:0] = sectors per track
    jz .fail                        ; zero would divide by zero below
    mov [chs_spt], ax
    mov al, dh                      ; DH = MAXIMUM head number
    xor ah, ah
    inc ax
    mov [chs_heads], ax
.have_geom:
    cmp word [kdap_lba + 2], 0
    jne .fail                       ; 16-bit CHS math below: refuse, never wrap
    mov ax, [kdap_lba]
    mov [chs_lba], ax
    mov word [chs_left], 64
    mov ax, [kdap_seg]
    mov es, ax
    xor di, di
.next:
    mov ax, [chs_lba]
    xor dx, dx
    div word [chs_spt]              ; AX = lba/spt, DX = lba mod spt
    inc dl
    mov bl, dl                      ; BL = sector, 1-based
    xor dx, dx
    div word [chs_heads]            ; AX = cylinder, DX = head
    cmp ax, 1024
    jae .fail                       ; past CHS reach: refuse, never wrap
    mov dh, dl                      ; DH = head
    mov ch, al                      ; CH = cylinder bits 7:0
    shl ah, 6
    or  bl, ah                      ; CL[7:6] = cylinder bits 9:8
    mov cl, bl
    mov dl, [boot_drive]
    mov bx, di                      ; ES:BX = destination
    mov ax, 0x0201                  ; AH=02h read, AL=1 sector
    int 0x13
    jc .fail
    add di, 512
    inc word [chs_lba]
    dec word [chs_left]
    jnz .next
    pop es
    popa
    clc
    ret
.fail:
    pop es
    popa
    stc
    ret

chs_spt   dw 0
chs_heads dw 0
chs_lba   dw 0
chs_left  dw 0

; INT 15h EAX=E820h walk -> e820_buf / e820_count, then print the count.
do_e820:
    mov di, BOOT_INFO + 32      ; entries land in the handoff struct
    xor ebx, ebx
    mov word [e820_count], 0
.loop:
    mov eax, 0x0000E820
    mov edx, 0x534D4150
    mov ecx, 24
    int 0x15
    jc .done
    cmp eax, 0x534D4150
    jne .done
    inc word [e820_count]
    add di, 24
    test ebx, ebx
    jz .done
    cmp word [e820_count], 32
    jae .done
    jmp .loop
.done:
    movzx eax, word [e820_count]
    mov [BOOT_INFO + 4], eax    ; store the count into the handoff struct
    mov si, msg_e820
    call puts16
    mov al, [e820_count]
    call print_hex8
    mov si, crlf
    call puts16
    ret

; CPUID vendor string (leaf 0) + long-mode support (leaf 80000001h EDX.29).
do_cpuid:
    mov si, msg_cpu
    call puts16
    xor eax, eax
    cpuid
    mov [BOOT_INFO + 8], ebx    ; vendor order is EBX, EDX, ECX
    mov [BOOT_INFO + 12], edx
    mov [BOOT_INFO + 16], ecx
    mov byte [BOOT_INFO + 20], 0
    mov si, BOOT_INFO + 8
    call puts16
    mov si, crlf
    call puts16

    mov si, msg_lmq
    call puts16
    mov eax, 0x80000001
    cpuid
    test edx, 1 << 29
    jz .nolm
    mov dword [BOOT_INFO + 24], 1
    mov si, msg_yes
    call puts16
    ret
.nolm:
    mov dword [BOOT_INFO + 24], 0
    mov si, msg_no
    call puts16
    ret

serial_init:
    mov dx, COM1 + 1
    mov al, 0x00
    out dx, al
    mov dx, COM1 + 3
    mov al, 0x80
    out dx, al
    mov dx, COM1 + 0
    mov al, 0x01
    out dx, al
    mov dx, COM1 + 1
    mov al, 0x00
    out dx, al
    mov dx, COM1 + 3
    mov al, 0x03
    out dx, al
    mov dx, COM1 + 2
    mov al, 0xC7
    out dx, al
    mov dx, COM1 + 4
    mov al, 0x0B
    out dx, al
    ret

serial_putc:                    ; AL = byte; preserves AX, DX
    push dx
    push ax
    mov ah, al
.w:
    mov dx, COM1 + 5
    in al, dx
    test al, 0x20
    jz .w
    mov dx, COM1 + 0
    mov al, ah
    out dx, al
    pop ax
    pop dx
    ret

bios_putc:                      ; AL = byte; preserves AX, BX
    push bx
    push ax
    mov ah, 0x0E
    mov bx, 0x0007
    int 0x10
    pop ax
    pop bx
    ret

puts16:                         ; DS:SI -> NUL string
    push ax
    push si
.l:
    lodsb
    test al, al
    jz .e
    call serial_putc
    call bios_putc
    jmp .l
.e:
    pop si
    pop ax
    ret

print_hex8:                     ; AL -> two hex digits
    push ax
    push bx
    mov bl, al
    shr al, 4
    call .nyb
    mov al, bl
    and al, 0x0F
    call .nyb
    pop bx
    pop ax
    ret
.nyb:
    and al, 0x0F
    cmp al, 10
    jb .dig
    add al, 'A' - 10
    jmp .emit
.dig:
    add al, '0'
.emit:
    call serial_putc
    call bios_putc
    ret

; ============================  32-bit code  =================================
BITS 32
pm_entry:
    mov ax, DATA32_SEL
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov esp, 0x90000

    ; Phase 1 gate: VGA + serial sentinel.
    mov esi, msg_ok
    mov edi, 0xB8000
    mov ah, 0x0F
.vga:
    lodsb
    test al, al
    jz .vga_done
    mov [edi], al
    mov [edi + 1], ah
    add edi, 2
    jmp .vga
.vga_done:
    mov esi, msg_ok
    call puts32
    mov esi, crlf
    call puts32

    mov esi, msg_lm
    call puts32

    call kaslr_pick             ; DDR-1179 A3: slot + entropy source
    call build_page_tables
    call enter_long_mode
    jmp CODE64_SEL:long_entry

serial_putc32:                  ; AL = byte; preserves EAX, EDX
    push edx
    push eax
    mov ah, al
.w:
    mov dx, COM1 + 5
    in al, dx
    test al, 0x20
    jz .w
    mov dx, COM1 + 0
    mov al, ah
    out dx, al
    pop eax
    pop edx
    ret

puts32:                         ; ESI -> NUL string
    push eax
    push esi
.l:
    lodsb
    test al, al
    jz .e
    call serial_putc32
    jmp .l
.e:
    pop esi
    pop eax
    ret

; Build two windows:
;   - low identity: PML4[0]->PDPT[0]->PD (1 GiB, 2 MiB pages). Kept so the PMM
;     and heap can dereference physical frames directly, and for the transition.
;   - kernel higher-half: PML4[511]->PDPT_HI[510]->PD_HI[0]->PT_HI and
;     PD_HI[1]->PT_HI2, mapping KERNEL_VIRT.. (4 KiB pages, 4 MiB span, DDR-1183
;     A2) -> physical KERNEL_PHYS..0x800000, where KIMG_PHYS begins.
; DDR-1179 A3/A4.2: choose the KASLR slot s in [1, 510] (K3) from RDSEED, else
; RDRAND, else the TSC (K2, weak). Leaves s in [kaslr_slot] and the source
; (1 tsc, 2 rdrand, 3 rdseed) in [kaslr_srcv]; boot.asm receives it in RSI.
; boot/uefi/loader.c makes the same choice -- PT_HI is built twice.
kaslr_pick:
    pushad
    xor eax, eax
    cpuid                       ; max basic leaf in eax
    mov edi, eax
    cmp edi, 7
    jb .no_seed
    mov eax, 7
    xor ecx, ecx
    cpuid
    test ebx, 1 << 18           ; RDSEED
    jz .no_seed
    mov ecx, 10
.seed:
    rdseed eax
    jc .have_seed
    loop .seed
.no_seed:
    mov eax, 1
    cpuid
    test ecx, 1 << 30           ; RDRAND
    jz .tsc
    mov ecx, 10
.rand:
    rdrand eax
    jc .have_rand
    loop .rand
.tsc:
    rdtsc                       ; weak: never counted as protection (K2)
    mov ebx, 1
    jmp .slot
.have_rand:
    mov ebx, 2
    jmp .slot
.have_seed:
    mov ebx, 3
.slot:
    xor edx, edx
    mov ecx, 510
    div ecx                     ; edx = r mod 510
    inc edx                     ; [1, 510]: PD_HI[s] and PD_HI[s+1] both exist (A4.2)
    mov [kaslr_slot], edx
    mov [kaslr_srcv], ebx
    popad
    ret

build_page_tables:
    cld
    mov edi, PML4
    xor eax, eax
    mov ecx, 0x7000 / 4         ; zero 7 tables: PML4,PDPT,PD,PDPT_HI,PD_HI,PT_HI,PT_HI2
    rep stosd

    ; low identity
    mov dword [PML4], PDPT | 0x3 ; present + rw
    mov dword [PDPT], PD | 0x3
    mov edi, PD
    mov eax, 0x83               ; phys 0 | present | rw | PS (2 MiB page)
    mov ecx, 512
.fill_low:
    mov [edi], eax
    mov dword [edi + 4], 0
    add eax, 0x200000           ; next 2 MiB
    add edi, 8
    loop .fill_low

    ; kernel higher-half (4 KiB pages: KERNEL_VIRT -> KERNEL_PHYS, 4 MiB span).
    ; PT_HI2 follows PT_HI in memory, so one 1024-entry loop fills both.
    mov dword [PML4 + 511*8], PDPT_HI | 0x3
    mov dword [PDPT_HI + 510*8], PD_HI | 0x3
    mov eax, [kaslr_slot]       ; DDR-1179 A3/A4.2: PD_HI[s] and PD_HI[s+1], not [0] and [1]
    mov dword [PD_HI + eax*8], PT_HI | 0x3
    mov dword [PD_HI + eax*8 + 8], PT_HI2 | 0x3   ; DDR-1183 A2: the second 2 MiB
    mov edi, PT_HI
    mov eax, KERNEL_PHYS | 0x3  ; present + rw
    mov ecx, 1024
.fill_hi:
    mov [edi], eax
    mov dword [edi + 4], 0
    add eax, 0x1000
    add edi, 8
    loop .fill_hi
    ret

; PAE -> CR3 -> EFER.LME -> CR0.PG. (Intel SDM Vol.3 9.8.5.)
enter_long_mode:
    mov eax, cr4
    or eax, 1 << 5             ; CR4.PAE
    mov cr4, eax

    mov eax, PML4
    mov cr3, eax

    mov ecx, 0xC0000080        ; IA32_EFER
    rdmsr
    or eax, 1 << 8             ; EFER.LME
    wrmsr

    mov eax, cr0
    or eax, 1 << 31            ; CR0.PG
    mov cr0, eax
    ret

; ============================  64-bit code  =================================
BITS 64
long_entry:
    mov ax, DATA64_SEL
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov rsp, KSTACK_TOP
    mov edi, BOOT_INFO          ; SysV arg 1 -> kmain(struct boot_info *)
    mov esi, [kaslr_srcv]       ; DDR-1179 A3: entropy source for the kernel
    mov eax, [kaslr_slot]
    shl rax, 21                 ; slide = s * 2 MiB
    mov rbx, KERNEL_VIRT
    add rax, rbx                ; enter at the slid higher-half address
    jmp rax

; ============================  data + GDT  ==================================
kaslr_slot dd 0                 ; DDR-1179 A3
kaslr_srcv dd 0
msg_s2   db 13, 10, "PRADYOS S2: protected-mode loader", 13, 10, 0
msg_a20  db "  A20: enabled (fast, port 0x92)", 13, 10, 0
msg_e820 db "  E820 map entries (hex): 0x", 0
msg_cpu  db "  CPU vendor: ", 0
msg_lmq  db "  Long mode supported: ", 0
msg_yes  db "yes", 13, 10, 0
msg_no   db "no", 13, 10, 0
msg_ldk  db "  loading kernel @0x400000 (unreal bounce)...", 13, 10, 0
msg_ldk_err db "  KERNEL LOAD ERROR", 13, 10, 0
msg_pm   db "  switching to protected mode...", 13, 10, 0
msg_ok   db "PRADYOS BOOT OK", 0
msg_lm   db "PRADYOS S2: enabling long mode, jumping to NEXUS...", 13, 10, 0
crlf     db 13, 10, 0

boot_drive db 0

; Disk Address Packet: read 64 sectors (32 KiB) from LBA 17.. into the FIXED
; bounce buffer 0x1000:0x0000 (= KERNEL_BOUNCE); only the LBA advances — the
; unreal-mode copy in load_kernel moves each chunk up to KERNEL_PHYS (DDR-733).
kernel_dap:
    db 0x10
    db 0x00
    dw 64                      ; sectors per chunk
    dw 0x0000                  ; offset
kdap_seg:
    dw 0x1000                  ; segment (-> physical 0x10000 bounce, fixed)
kdap_lba:
    dq 17                      ; starting LBA (matches the Makefile layout), advanced per chunk
kdst:
    dd 0                       ; DDR-733: high-memory copy cursor (KERNEL_PHYS..)
kpdst:
    dd 0                       ; DDR-1143 §10.4: pristine-copy cursor (KIMG_PHYS..)

; GDT: null, 32-bit code/data, 64-bit code (L=1) / data.
gdt_start:
    dq 0x0000000000000000
gdt_code32:
    dw 0xFFFF, 0x0000
    db 0x00, 0x9A, 0xCF, 0x00
gdt_data32:
    dw 0xFFFF, 0x0000
    db 0x00, 0x92, 0xCF, 0x00
gdt_code64:
    dw 0xFFFF, 0x0000
    db 0x00, 0x9A, 0xAF, 0x00   ; flags 0xAF: G=1, L=1
gdt_data64:
    dw 0xFFFF, 0x0000
    db 0x00, 0x92, 0xCF, 0x00
gdt_end:

gdt_desc:
    dw gdt_end - gdt_start - 1
    dd gdt_start

; --- scratch (E820 entries now go straight into the boot_info struct) --------
e820_count: dw 0
