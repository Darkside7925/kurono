; s3test: a kernel just big enough to sleep with the real suspend.cpp, s3_cpu.asm and
; ap_trampoline.asm. see run.sh.
bits 32
section .mb
align 4
dd 0x1BADB002, 0, -0x1BADB002
section .text
global _start
_start:
    cli
    mov esp, stack_top
    mov edi, pml4               ; identity map of 4 gb in 2 mb pages, nx from 4 mb on
    xor eax, eax
    mov ecx, 6*1024
    rep stosd
    mov dword [pml4], pdpt + 3
    mov ebx, pd + 3
    mov edi, pdpt
    mov ecx, 4
.p: mov [edi], ebx
    add ebx, 4096
    add edi, 8
    loop .p
    mov edi, pd
    mov eax, 0x83
    mov ecx, 2048
.d: mov [edi], eax
    cmp eax, 0x400000
    jb .nonx
    mov dword [edi+4], 0x80000000
.nonx:
    add eax, 0x200000
    add edi, 8
    loop .d
    mov eax, cr4
    or eax, (1<<5)|(1<<9)|(1<<10)
    mov cr4, eax
    mov eax, pml4
    mov cr3, eax
    mov ecx, 0xC0000080
    rdmsr
    or eax, (1<<8)|(1<<11)|1
    wrmsr
    mov eax, cr0
    or eax, 0x80010002
    and eax, ~4
    mov cr0, eax
    lgdt [gdtr]
    jmp 8:.lm
bits 64
.lm:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    extern cmain
    call cmain
.h: hlt
    jmp .h
; nx on before the first touch of data
global ap_first
extern ap_main
ap_first:
    mov ecx, 0xC0000080
    rdmsr
    or eax, 1<<11
    wrmsr
    jmp ap_main
%macro ISR 1
global isr%1
isr%1:
    push qword 0
    push qword %1
    jmp irq_common
%endmacro
ISR 32
ISR 67
ISR 255
global isr_bad
isr_bad:
    cli
    mov rdi, rsp
    extern bad_fault
    call bad_fault
    hlt
irq_common:
%macro P 1-*
%rep %0
    push %1
%rotate 1
%endrep
%endmacro
    P rax,rbx,rcx,rdx,rsi,rdi,rbp,r8,r9,r10,r11,r12,r13,r14,r15
    mov rbp, rsp
    sub rsp, 512
    and rsp, -16
    fxsave64 [rsp]
    mov rdi, [rbp + 15*8]
    extern on_irq
    call on_irq
    fxrstor64 [rsp]
    mov rsp, rbp
%macro Q 1-*
%rep %0
    pop %1
%rotate 1
%endrep
%endmacro
    Q r15,r14,r13,r12,r11,r10,r9,r8,rbp,rdi,rsi,rdx,rcx,rbx,rax
    add rsp, 16
    iretq
section .data
align 16
global gdt
gdt: dq 0, 0x00AF9A000000FFFF, 0x00CF92000000FFFF
gdtr: dw 23
      dq gdt
section .bss
align 4096
pml4: resb 4096
pdpt: resb 4096
pd:   resb 16384
resb 16384
stack_top:
global pml4
