;  one cpu's state across acpi s3 (system/suspend.cpp).
;
;  s3_cpu_save works like setjmp: 0 when the state was saved, 1 when the cpu comes
;  back. the way back is the ap trampoline (boot/ap_trampoline.asm): the firmware's
;  waking vector and the startup ipi both enter it at 0x8000 in real mode, it goes
;  to long mode on the kernel root and calls s3_cpu_wake on a scratch stack.

bits 64
default rel

; offsets of struct S3Cpu, checked by static_assert in suspend.cpp
%define C_RSP     0
%define C_RIP     8
%define C_RBX     16
%define C_RBP     24
%define C_R12     32
%define C_R13     40
%define C_R14     48
%define C_R15     56
%define C_RFLAGS  64
%define C_CR0     72
%define C_CR3     80
%define C_CR4     88
%define C_CR8     96
%define C_EFER    104
%define C_FSBASE  112
%define C_GSBASE  120
%define C_KGSBASE 128
%define C_GDTR    136
%define C_IDTR    152
%define C_TR      168
%define C_DS      176
%define C_ES      184
%define C_FS      192
%define C_GS      200
%define C_SS      208
%define C_CS      216
%define C_FX      224

%define P_EFER    0x9028
%define P_CTX     0x9030

%macro MSR_TO 2                ; msr, offset
    mov ecx, %1
    rdmsr
    shl rdx, 32
    or  rax, rdx
    mov [rdi + %2], rax
%endmacro
%macro MSR_FROM 2
    mov ecx, %1
    mov eax, [rdi + %2]
    mov edx, [rdi + %2 + 4]
    wrmsr
%endmacro

section .text

; int s3_cpu_save(S3Cpu* ctx), interrupts off
global s3_cpu_save
s3_cpu_save:
    mov rax, [rsp]
    mov [rdi + C_RIP], rax
    lea rax, [rsp + 8]
    mov [rdi + C_RSP], rax
    mov [rdi + C_RBX], rbx
    mov [rdi + C_RBP], rbp
    mov [rdi + C_R12], r12
    mov [rdi + C_R13], r13
    mov [rdi + C_R14], r14
    mov [rdi + C_R15], r15
    pushfq
    pop rax
    mov [rdi + C_RFLAGS], rax
    mov rax, cr0
    mov [rdi + C_CR0], rax
    mov rax, cr3
    mov [rdi + C_CR3], rax
    mov rax, cr4
    mov [rdi + C_CR4], rax
    mov rax, cr8
    mov [rdi + C_CR8], rax
    MSR_TO 0xC0000080, C_EFER
    MSR_TO 0xC0000100, C_FSBASE
    MSR_TO 0xC0000101, C_GSBASE
    MSR_TO 0xC0000102, C_KGSBASE
    sgdt [rdi + C_GDTR]
    sidt [rdi + C_IDTR]
    str ax
    mov [rdi + C_TR], ax
    mov ax, ds
    mov [rdi + C_DS], ax
    mov ax, es
    mov [rdi + C_ES], ax
    mov ax, fs
    mov [rdi + C_FS], ax
    mov ax, gs
    mov [rdi + C_GS], ax
    mov ax, ss
    mov [rdi + C_SS], ax
    mov ax, cs
    mov [rdi + C_CS], ax
    fxsave64 [rdi + C_FX]
    xor eax, eax
    ret

; the trampoline calls this in long mode on the kernel root. efer first (the saved
; tables use the nx bit), before anything outside low memory is touched.
global s3_cpu_wake
s3_cpu_wake:
    cli
    mov ecx, 0xC0000080
    mov eax, [abs P_EFER]
    mov edx, [abs P_EFER + 4]
    wrmsr
    mov rdi, [abs P_CTX]
    mov rax, [rdi + C_CR4]
    mov cr4, rax
    mov rax, [rdi + C_CR0]
    mov cr0, rax
    mov rax, [rdi + C_CR3]
    mov cr3, rax
    mov rsp, [rdi + C_RSP]     ; the saved stack: it is mapped now, and nothing below it is live
    lgdt [rdi + C_GDTR]
    lidt [rdi + C_IDTR]
    movzx eax, word [rdi + C_CS]
    push rax
    lea rax, [rel .cs]
    push rax
    retfq
.cs:
    mov ax, [rdi + C_DS]
    mov ds, ax
    mov ax, [rdi + C_ES]
    mov es, ax
    mov ax, [rdi + C_SS]
    mov ss, ax
    mov ax, [rdi + C_FS]
    mov fs, ax
    mov ax, [rdi + C_GS]
    mov gs, ax
    MSR_FROM 0xC0000100, C_FSBASE
    MSR_FROM 0xC0000101, C_GSBASE
    MSR_FROM 0xC0000102, C_KGSBASE
    ; ltr refuses a busy tss: clear the busy bit of the saved descriptor
    movzx eax, word [rdi + C_TR]
    mov rbx, [rdi + C_GDTR + 2]
    and byte [rbx + rax + 5], 0xFD
    ltr ax
    mov rax, [rdi + C_CR8]
    mov cr8, rax
    fxrstor64 [rdi + C_FX]
    mov rbx, [rdi + C_RBX]
    mov rbp, [rdi + C_RBP]
    mov r12, [rdi + C_R12]
    mov r13, [rdi + C_R13]
    mov r14, [rdi + C_R14]
    mov r15, [rdi + C_R15]
    push qword [rdi + C_RFLAGS]
    popfq
    mov eax, 1
    jmp [rdi + C_RIP]

; void s3_enter(port_a, val_a, port_b, val_b, evt_a, evt_b): the last instructions
; before the power goes. the values carry slp_typ; slp_en is set in a second write.
; returns only when the platform did not sleep.
global s3_enter
s3_enter:
    mov r10, rdx               ; port b
    mov r11, rcx               ; value b
    mov edx, edi
    mov eax, esi
    out dx, ax
    test r10d, r10d
    jz .en
    mov edx, r10d
    mov eax, r11d
    out dx, ax
.en:
    wbinvd
    mov edx, edi
    mov eax, esi
    or  eax, 1 << 13
    out dx, ax
    test r10d, r10d
    jz .wait
    mov edx, r10d
    mov eax, r11d
    or  eax, 1 << 13
    out dx, ax
.wait:
    mov ecx, 2000000           ; about 2 s of port reads
.l:
    mov edx, r8d
    in  ax, dx
    test ax, 1 << 15           ; WAK_STS: slept and woke, or refused with a wake pending
    jnz .out
    dec ecx
    jnz .l
.out:
    ret

; end
