; a kernel of 200 lines for trying the hypervisor without building kurono: multiboot1,
; long mode, identity map, then mini_main. see run_mini.sh.
bits 32
section .mb
align 4
    dd 0x1BADB002, 0, -0x1BADB002
section .text
global _start
extern bss_start, bss_end
_start:
    cli
    cld
    mov ebp, eax
    mov edi, bss_start
    mov ecx, bss_end
    sub ecx, edi
    xor eax, eax
    rep stosb
    mov esp, stack_top
    push ebp
    push ebx
    mov dword [tables], pdpt + 3
    mov eax, 0x83
    mov edi, pdpt
    mov ecx, 4                  ; 4 gb in 1 gb pages
.l: mov [edi], eax
    add eax, 0x40000000
    add edi, 8
    loop .l
    mov eax, cr4
    or  eax, (1 << 5) | (1 << 9) | (1 << 10)
    mov cr4, eax
    mov eax, tables
    mov cr3, eax
    mov ecx, 0xC0000080
    rdmsr
    or  eax, 0x100
    wrmsr
    mov eax, cr0
    or  eax, 0x80000000
    mov cr0, eax
    lgdt [gdtr]
    pop esi
    pop edi
    jmp 8:lm
bits 64
lm: mov ax, 16
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov rsp, stack_top
extern mini_main
    call mini_main
.h: hlt
    jmp .h
align 8
gdt: dq 0, 0x00209B0000000000, 0x00CF93000000FFFF
gdtr: dw 23
      dd gdt, 0
global tramp, tramp_end
tramp: incbin "ap_trampoline.bin"
tramp_end:
; what a guest runs in real mode, copied to 0x1000 of its memory
global guest_code, guest_code_end
bits 16
align 16
guest_code:
    mov eax, 0
    cpuid                               ; at 6
    mov al, 0x5A
    out 0x80, al
    hlt
    mov eax, cr0
    or  eax, 0x60000000                 ; caches off
    mov cr0, eax
    mov ecx, 0xC0000082
    xor eax, eax
    xor edx, edx
    wrmsr
    mov ecx, 0x1B
    rdmsr
    mov dword [0x9000], 0x600D600D
    hlt
times 0x100 - ($ - guest_code) db 0xF4
    cli
.l: mov eax, [0x5000]                   ; counts for ever; says so when it sees what it must not
    cmp eax, 0x4D4D4D4D
    je  .bad
    inc dword [0x2000]
    jmp .l
.bad:
    mov dword [0x2004], 1
    hlt
times 0x180 - ($ - guest_code) db 0xF4
    lidt [0x2010]
    int3
    hlt
times 0x1A0 - ($ - guest_code) db 0xF4
    mov word [0x2008], 0
.db_l:
    pushf
    pop ax
    or ax, 0x100
    push ax
    popf
    nop
    inc word [0x2008]
    cmp word [0x2008], 40
    jb .db_l
    cpuid
times 0x1C0 - ($ - guest_code) db 0xF4
    mwait
times 0x1D0 - ($ - guest_code) db 0xF4
    monitor
times 0x1E0 - ($ - guest_code) db 0xF4
    rdpmc
times 0x1F0 - ($ - guest_code) db 0xF4
    wbinvd
guest_code_end:
bits 64
section .bss
align 4096
tables: resb 4096
pdpt:   resb 4096
        resb 4096
stack:  resb 65536
stack_top:
section .note.GNU-stack noalloc noexec nowrite progbits
