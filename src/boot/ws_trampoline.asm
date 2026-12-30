;  kurono warm-switch trampoline (docs/warmswitch/PROTOCOL.md).
;
;  ws_switch() saves the boot cpu's full resumable context into a caller-owned
;  WsContext buffer, then leaves for the peer os (Linux's kexec_jump_back_entry,
;  or the built-in stub) by the kexec jump-back abi: at the peer's entry
;  [rsp] = our re-entry address, which linux pops into %rbp and keeps as
;  image->start for the next `kexec -e`. the peer calls that address later
;  (`call *%rdx`, so [rsp] = the peer's next return entry); we restore the
;  context and return to C as if ws_switch() had just returned.
;
;  the exit and the re-entry both run in the low boot segment (.text.boot,
;  linked and loaded at 1 mb, phys == virt) because the peer only identity-maps
;  physical memory:
;  - exit: ws_switch (high half) moves to a low stack, loads the bridge cr3
;    (a 1 gb-page identity map of [0, 512 gb) plus kurono's own high half) and
;    jumps to ws_low_exit. that loads a gdt with linux's kexec_debug_gdt layout
;    (0x08 code32, 0x10 code64, 0x18 data), far-jumps to cs = 0x10, loads the
;    data segments with 0x18, a zero-limit idt, and enters the peer. linux never
;    reloads cs itself, so it must already be its __KERNEL_CS.
;  - re-entry: ws_resume_entry (physical) runs under linux's kexec identity
;    table, records [rsp], loads the low gdt + the bridge cr3 and jumps to the
;    high-half restore, which loads kurono's own cr0/cr3/cr4/efer, gdt (with a
;    far return to kurono's cs), idt, tr and msrs.

bits 64
default rel

; WsContext field offsets - MUST match struct WsContext in system/warmswitch.h.
%define C_RSP      0
%define C_RBP      8
%define C_RBX      16
%define C_R12      24
%define C_R13      32
%define C_R14      40
%define C_R15      48
%define C_RFLAGS   56
%define C_RIP      64
%define C_CR0      72
%define C_CR3      80
%define C_CR4      88
%define C_CR8      96
%define C_EFER     104
%define C_STAR     112
%define C_LSTAR    120
%define C_CSTAR    128
%define C_SFMASK   136
%define C_FSBASE   144
%define C_GSBASE   152
%define C_KGSBASE  160
%define C_PAT      168
%define C_TSCAUX   176
%define C_GDTR     184   ; 10 bytes: limit(2)+base(8)
%define C_IDTR     194   ; 10 bytes
%define C_CS       208
%define C_SS       216
%define C_DS       224
%define C_ES       232
%define C_FS       240
%define C_GS       248
%define C_TR       256
%define C_RETADDR  264   ; peer's next return entry, written on every re-entry
%define C_RESUME   272   ; our re-entry address handed to the peer

section .text

; void ws_switch(WsContext* ctx /*rdi*/, uint64_t target_phys /*rsi*/,
;                uint64_t resume_phys /*rdx*/);
; target_phys: where the peer continues (identity mapped). resume_phys: the
; physical re-entry address the peer keeps (ws_resume_entry, or ws_dead_entry
; after a panic). returns 0 the next time the peer re-enters us. the caller has
; interrupts off and has filled the bridge page table (ws_bridge_pml4).
global ws_switch
ws_switch:
    ; save callee-saved GPRs + rflags into ctx.
    mov [rdi + C_RBX], rbx
    mov [rdi + C_RBP], rbp
    mov [rdi + C_R12], r12
    mov [rdi + C_R13], r13
    mov [rdi + C_R14], r14
    mov [rdi + C_R15], r15
    mov [rdi + C_RSP], rsp
    pushfq
    pop rax
    mov [rdi + C_RFLAGS], rax
    lea rax, [rel ws_resume_from_peer]
    mov [rdi + C_RIP], rax
    mov [rdi + C_RESUME], rdx

    ; control registers.
    mov rax, cr0
    mov [rdi + C_CR0], rax
    mov rax, cr3
    mov [rdi + C_CR3], rax
    mov rax, cr4
    mov [rdi + C_CR4], rax
    mov rax, cr8
    mov [rdi + C_CR8], rax

    ; msrs.
    mov r8, rdx                    ; rdmsr clobbers rdx
    mov rcx, 0xC0000080            ; EFER
    rdmsr
    shl rdx, 32
    or  rax, rdx
    mov [rdi + C_EFER], rax
    mov rcx, 0xC0000081            ; STAR
    rdmsr
    shl rdx, 32
    or  rax, rdx
    mov [rdi + C_STAR], rax
    mov rcx, 0xC0000082            ; LSTAR
    rdmsr
    shl rdx, 32
    or  rax, rdx
    mov [rdi + C_LSTAR], rax
    mov rcx, 0xC0000083            ; CSTAR
    rdmsr
    shl rdx, 32
    or  rax, rdx
    mov [rdi + C_CSTAR], rax
    mov rcx, 0xC0000084            ; SFMASK
    rdmsr
    shl rdx, 32
    or  rax, rdx
    mov [rdi + C_SFMASK], rax
    mov rcx, 0xC0000100            ; FS base
    rdmsr
    shl rdx, 32
    or  rax, rdx
    mov [rdi + C_FSBASE], rax
    mov rcx, 0xC0000101            ; GS base
    rdmsr
    shl rdx, 32
    or  rax, rdx
    mov [rdi + C_GSBASE], rax
    mov rcx, 0xC0000102            ; KERNEL_GS base
    rdmsr
    shl rdx, 32
    or  rax, rdx
    mov [rdi + C_KGSBASE], rax
    mov rcx, 0x277                 ; IA32_PAT
    rdmsr
    shl rdx, 32
    or  rax, rdx
    mov [rdi + C_PAT], rax
    mov rcx, 0xC0000103            ; TSC_AUX
    rdmsr
    shl rdx, 32
    or  rax, rdx
    mov [rdi + C_TSCAUX], rax

    ; descriptor tables + segment selectors.
    sgdt [rdi + C_GDTR]
    sidt [rdi + C_IDTR]
    mov ax, cs
    mov [rdi + C_CS], ax
    mov ax, ss
    mov [rdi + C_SS], ax
    mov ax, ds
    mov [rdi + C_DS], ax
    mov ax, es
    mov [rdi + C_ES], ax
    mov ax, fs
    mov [rdi + C_FS], ax
    mov ax, gs
    mov [rdi + C_GS], ax
    str ax
    mov [rdi + C_TR], ax

    ; x87/sse state: the switch is a call, but the peer owns the fpu meanwhile
    ; and the scheduler's lazy state lives in the registers.
    lea rax, [rel ws_fxarea]
    fxsave64 [rax]

    ; leave the high half: low stack first (identity mapped under kurono's cr3
    ; and the bridge), then the bridge cr3, which still maps this code, then
    ; the low exit. rsi = target, r8 = our re-entry.
    mov rax, ws_low_stack_top
    mov rsp, rax
    mov rax, ws_bridge_pml4
    mov cr3, rax
    mov rdi, rsi
    mov rsi, r8
    mov rax, ws_low_exit
    jmp rax

; high-half half of the re-entry. ws_resume_entry jumps here on the bridge cr3,
; the low gdt (cs = 0x10) and the low stack. restore everything ws_switch saved
; from the context named by g_ws_ctx_ptr.
global ws_resume_from_peer
ws_resume_from_peer:
    ; the peer's next return entry, recorded by the low entry.
    mov rax, ws_low_peer_ret
    mov rax, [rax]
    mov [rel g_ws_peer_retaddr], rax

    lea rdi, [rel g_ws_ctx_ptr]
    mov rdi, [rdi]                 ; rdi = active WsContext*
    mov [rdi + C_RETADDR], rax

    ; control registers. efer first (nxe before kurono's nx mappings), cr4
    ; (the bridge cr3 has pcid 0, so pcide may come back), cr0, then kurono's
    ; own cr3 - the low stack and this code stay mapped under it.
    mov rax, [rdi + C_EFER]
    mov rdx, rax
    shr rdx, 32
    mov rcx, 0xC0000080
    wrmsr
    mov rax, [rdi + C_CR4]
    mov cr4, rax
    mov rax, [rdi + C_CR0]
    mov cr0, rax
    mov rax, [rdi + C_CR3]
    mov cr3, rax
    mov rax, [rdi + C_CR8]
    mov cr8, rax

    ; kurono's gdt + idt, then cs through a far return and the data segments.
    ;
    lgdt [rdi + C_GDTR]
    lidt [rdi + C_IDTR]
    movzx rax, word [rdi + C_CS]
    push rax
    lea rax, [rel .kcs]
    push rax
    retfq
.kcs:
    mov ax, [rdi + C_DS]
    mov ds, ax
    mov ax, [rdi + C_ES]
    mov es, ax
    mov ax, [rdi + C_SS]
    mov ss, ax
    ; fs/gs selectors then their bases (loading a selector clobbers the base).
    mov ax, [rdi + C_FS]
    mov fs, ax
    mov ax, [rdi + C_GS]
    mov gs, ax

    ; restore the rest of the msrs.
    mov rax, [rdi + C_STAR]
    mov rdx, rax
    shr rdx, 32
    mov rcx, 0xC0000081
    wrmsr
    mov rax, [rdi + C_LSTAR]
    mov rdx, rax
    shr rdx, 32
    mov rcx, 0xC0000082
    wrmsr
    mov rax, [rdi + C_CSTAR]
    mov rdx, rax
    shr rdx, 32
    mov rcx, 0xC0000083
    wrmsr
    mov rax, [rdi + C_SFMASK]
    mov rdx, rax
    shr rdx, 32
    mov rcx, 0xC0000084
    wrmsr
    mov rax, [rdi + C_FSBASE]
    mov rdx, rax
    shr rdx, 32
    mov rcx, 0xC0000100
    wrmsr
    mov rax, [rdi + C_GSBASE]
    mov rdx, rax
    shr rdx, 32
    mov rcx, 0xC0000101
    wrmsr
    mov rax, [rdi + C_KGSBASE]
    mov rdx, rax
    shr rdx, 32
    mov rcx, 0xC0000102
    wrmsr
    mov rax, [rdi + C_PAT]
    mov rdx, rax
    shr rdx, 32
    mov rcx, 0x277
    wrmsr
    mov rax, [rdi + C_TSCAUX]
    mov rdx, rax
    shr rdx, 32
    mov rcx, 0xC0000103
    wrmsr

    ; clear the TSS busy bit in the saved gdt so ltr accepts it, then reload tr.
    ; the descriptor is 16 bytes at (gdt base + TR selector); byte 5 bit 1 is
    ; the busy/type bit (0x9 available, 0xB busy).
    movzx rax, word [rdi + C_TR]
    mov rbx, [rdi + C_GDTR + 2]    ; gdt base
    and rax, 0xFFF8
    add rbx, rax
    and byte [rbx + 5], 0xFD       ; 0x9 (available) from 0xB (busy)
    mov ax, [rdi + C_TR]
    ltr ax

    lea rax, [rel ws_fxarea]
    fxrstor64 [rax]

    ; restore callee-saved GPRs, stack, flags, and return to the C caller.
    mov rsp, [rdi + C_RSP]
    mov rbx, [rdi + C_RBX]
    mov rbp, [rdi + C_RBP]
    mov r12, [rdi + C_R12]
    mov r13, [rdi + C_R13]
    mov r14, [rdi + C_R14]
    mov r15, [rdi + C_R15]
    push qword [rdi + C_RFLAGS]
    popfq
    xor eax, eax                   ; ws_switch returns 0 after a normal resume
    ret

; low boot segment: phys == virt, reachable from the peer's identity map
section .text.boot

; entered from ws_switch on the bridge cr3 and the low stack. rdi = target,
; rsi = our re-entry address.
global ws_low_exit
ws_low_exit:
    lgdt [rel ws_low_gdtr]
    push 0x10
    lea rax, [rel .cs64]
    push rax
    retfq
.cs64:
    mov eax, 0x18
    mov ds, eax
    mov es, eax
    mov ss, eax
    mov fs, eax
    mov gs, eax
    ; fs/gs bases 0, like linux's own load_segments() before relocate_kernel.
    ;
    xor eax, eax
    xor edx, edx
    mov ecx, 0xC0000100
    wrmsr
    mov ecx, 0xC0000101
    wrmsr
    lidt [rel ws_low_zero_idtr]
    ; cr4 down to pae: no pge/pcide/smep/smap/osxsave left for linux's code
    ; on the way back (it loads its own cr4 a few instructions later).
    mov eax, 0x20
    mov cr4, rax
    ; [rsp] = our re-entry for the peer to pop, then enter the peer.
    push rsi
    jmp rdi

; the physical re-entry point (PROTOCOL.md 5). linux's `kexec -e` calls it with
; its kexec identity table, its debug gdt (cs = 0x10), cr4 = pae and
; [rsp] = its next return entry. nothing above 512 gb or in kurono's ram
; windows is mapped yet.
global ws_resume_entry
ws_resume_entry:
    cli
    mov rax, [rsp]
    mov [rel ws_low_peer_ret], rax
    lea rsp, [rel ws_low_stack_top]
    lgdt [rel ws_low_gdtr]
    push 0x10
    lea rax, [rel .cs64]
    push rax
    retfq
.cs64:
    mov eax, 0x18
    mov ds, eax
    mov es, eax
    mov ss, eax
    lea rax, [rel ws_bridge_pml4]
    mov cr3, rax
    mov rax, ws_resume_from_peer
    jmp rax

; re-entry after a panic return (PROTOCOL.md 7.2): go straight back. [rsp] is
; linux's return entry and [rsp+8] its image->start (this address), which is
; exactly the jump-back stack linux expects.
global ws_dead_entry
ws_dead_entry:
    cli
    ret

; the built-in stub "other os" for kurono.ws.test: entered like linux's
; jump-back entry (bridge cr3, low gdt, [rsp] = our re-entry). it then behaves
; like linux's next `kexec -e`: call the re-entry, so [rsp] there is the stub's
; own return entry, ws_stub_back, which a second switch would jump to.
global ws_stub_other_os
ws_stub_other_os:
    pop rax
    push rax                       ; like linux's pushq %rdx (image->start)
    call rax
global ws_stub_back
ws_stub_back:
    jmp ws_stub_other_os

align 16
; linux's kexec_debug_gdt layout (relocate_kernel_64.S).
ws_low_gdt:
    dq 0
    dq 0x00cf9a000000ffff          ; 0x08 32-bit code
    dq 0x00af9a000000ffff          ; 0x10 64-bit code (__KERNEL_CS)
    dq 0x00cf92000000ffff          ; 0x18 data (__KERNEL_DS)
ws_low_gdt_end:
align 8
    dw 0
ws_low_gdtr:
    dw ws_low_gdt_end - ws_low_gdt - 1
    dq ws_low_gdt
align 8
    dw 0
ws_low_zero_idtr:
    dw 0
    dq 0
align 8
global ws_low_peer_ret
ws_low_peer_ret: dq 0              ; [rsp] at the last re-entry

; bridge page table + low stack, zero-filled in the boot segment. the C side
; fills the pml4 before every switch.
section .boot_tables nobits alloc write align=4096
global ws_bridge_pml4
global ws_bridge_pdpt
ws_bridge_pml4:  resb 4096
ws_bridge_pdpt:  resb 4096
ws_low_stack:    resb 4096
ws_low_stack_top:

section .bss
align 16
ws_fxarea: resb 512

section .data
; active context pointer + the peer's last return entry, shared with C. the
; C side writes g_ws_ctx_ptr before calling ws_switch and reads g_ws_peer_retaddr
; after it returns.
global g_ws_ctx_ptr
global g_ws_peer_retaddr
g_ws_ctx_ptr:      dq 0
g_ws_peer_retaddr: dq 0

; end
