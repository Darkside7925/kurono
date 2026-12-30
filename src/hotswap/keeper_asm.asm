; the keeper's way in, its traps and the last jump. runs identity mapped.
bits 64
default rel

extern keeper_main
extern keeper_trap

section .text.first
; rdi = physical address of the HotState, cr3 = the block's own table. whatever was
; running is gone after the first line. first in the file.
global keeper_entry
keeper_entry:
    cli
    cld
    lea rsp, [rdi + 0x50000]        ; HOT_OFF_STACK
    mov [state], rdi
    sub rsp, 16
    lea rax, [gdt]
    mov word [rsp], gdt_end - gdt - 1
    mov [rsp + 2], rax
    lgdt [rsp]
    push 0x08
    lea rax, [.cs]
    push rax
    db 0x48
    retf
.cs:
    mov eax, 0x10
    mov ds, eax
    mov es, eax
    mov ss, eax
    xor eax, eax
    mov fs, eax
    mov gs, eax
    lldt ax
    ; the table for traps: gates of 16 bytes, all to the stubs below. the next kernel starts with it
    ; and lives under it until it has its own.
    lea rsi, [rdi + 0x42000]        ; HOT_OFF_IDT
    lea rbx, [stubs]
    mov ecx, 32
.gate:
    mov rax, rbx
    mov [rsi], ax
    mov word [rsi + 2], 0x08
    mov word [rsi + 4], 0x8E00
    shr rax, 16
    mov [rsi + 6], ax
    shr rax, 16
    mov [rsi + 8], eax
    mov dword [rsi + 12], 0
    add rsi, 16
    add rbx, 16
    dec ecx
    jnz .gate
    lea rax, [rdi + 0x42000]
    mov word [rsp], 32 * 16 - 1
    mov [rsp + 2], rax
    lidt [rsp]
    ; we may stand in an nmi: only an iret lets the next one through
    mov rax, rsp
    push 0x10
    push rax
    push 0x02
    push 0x08
    lea rax, [.on]
    push rax
    iretq
.on:
    and rsp, -16
    call keeper_main
    ud2

; keeper_again(state, cr3): from a trap under the next kernel: that one's stack is about to be written over
global keeper_again
keeper_again:
    mov cr3, rsi
    jmp keeper_entry

; keeper_jump(entry, mbi, magic, mark): as the efi loader leaves it
global keeper_jump
keeper_jump:
    mov r8, rdi
    mov ebx, esi
    mov eax, edx
    mov edx, ecx
    xor ecx, ecx
    xor esi, esi
    xor edi, edi
    xor ebp, ebp
    jmp r8

; keeper_vmxoff(): 0 when it was on. an #ud ends at .no
global keeper_vmxoff, keeper_ud, keeper_ud_to
keeper_vmxoff:
keeper_ud:
    vmxoff
    xor eax, eax
    ret
keeper_ud_to:
    mov eax, 1
    ret

align 16
stubs:
%assign i 0
%rep 32
align 16
    push i
    jmp near trap
%assign i i+1
%endrep

align 16
trap:
    push rax
    push rcx
    push rdx
    push rbx
    push rbp
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    cld
    mov rdi, [state]
    lea rsi, [rsp + 15 * 8]         ; vector, then what the cpu pushed
    mov rbx, rsp
    and rsp, -16
    call keeper_trap                ; comes back only from an nmi or a marked instruction
    mov rsp, rbx
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rbp
    pop rbx
    pop rdx
    pop rcx
    pop rax
    add rsp, 8
    iretq

section .data
align 8
state: dq 0
align 8
gdt:                                ; the selectors of kurono's own first table (kurono_boot.asm)
    dq 0
    dq 0x00AF9A000000FFFF
    dq 0x00CF92000000FFFF
gdt_end:
