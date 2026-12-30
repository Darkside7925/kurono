; ring -1 entry points: a vm exit, a trap inside the hypervisor, and the few
; instructions that may fault. general registers only.
bits 64
default rel

extern hv_join
extern hv_exit
extern hv_resume_failed
extern hv_trap

section .text.first
; int hv_entry(HvBoot* b, u64 rip, u64 rsp): on success the cpu goes on at rip/rsp as a
; guest and this never returns; on failure it returns an HvErr. must be first in the file.
global hv_entry
hv_entry:
    jmp hv_join

section .text
%macro PUSH_ALL 0
    push r15
    push r14
    push r13
    push r12
    push r11
    push r10
    push r9
    push r8
    push rdi
    push rsi
    push rbp
    push rax            ; the rsp slot, unused
    push rbx
    push rdx
    push rcx
    push rax
%endmacro
%macro POP_ALL 0
    pop rax
    pop rcx
    pop rdx
    pop rbx
    add rsp, 8
    pop rbp
    pop rsi
    pop rdi
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
%endmacro

; host rsp is this cpu's HvCpu page, so it is found without gs.
global hv_exit_entry
align 16
hv_exit_entry:
    PUSH_ALL
    cld
    mov rdi, rsp
    lea rsi, [rsp + 128]
    call hv_exit
    POP_ALL
    vmresume
    call hv_resume_failed
    ud2

; void hv_go(HvCpu*): leaves whatever this cpu was doing in here and enters the guest with
; the registers stored right below HvCpu. the iret opens nmis again.
global hv_go
hv_go:
    lea rax, [rdi - 128]
    mov rsp, rax
    push 0x10
    push rax
    pushfq
    push 0x08
    lea rcx, [.on]
    push rcx
    iretq
.on:
    POP_ALL
    vmresume
    call hv_resume_failed
    ud2

; int hv_guest_enter(u64* r, u64 launch, u64* rsp): a guest runs; back here when it stops. fpu and
; vector registers are kurono's to switch, nothing in here touches them.
global hv_guest_enter, hv_guest_exit
hv_guest_enter:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    push rdi
    cmp [rdx], rsp
    je hv_ge_same
    mov [rdx], rsp
    mov eax, 0x6C14
    vmwrite rax, rsp
hv_ge_same:
    test rsi, rsi
    mov rax, rdi
    mov rcx, [rax + 8]
    mov rdx, [rax + 16]
    mov rbx, [rax + 24]
    mov rbp, [rax + 40]
    mov rsi, [rax + 48]
    mov rdi, [rax + 56]
    mov r8,  [rax + 64]
    mov r9,  [rax + 72]
    mov r10, [rax + 80]
    mov r11, [rax + 88]
    mov r12, [rax + 96]
    mov r13, [rax + 104]
    mov r14, [rax + 112]
    mov r15, [rax + 120]
    mov rax, [rax]
    jnz hv_ge_first
    vmresume
    jmp hv_ge_no
hv_ge_first:
    vmlaunch
hv_ge_no:
    mov eax, 1
    jmp hv_ge_out
align 16
hv_guest_exit:
    push rax
    mov rax, [rsp + 8]
    mov [rax + 8], rcx
    mov [rax + 16], rdx
    mov [rax + 24], rbx
    mov [rax + 40], rbp
    mov [rax + 48], rsi
    mov [rax + 56], rdi
    mov [rax + 64], r8
    mov [rax + 72], r9
    mov [rax + 80], r10
    mov [rax + 88], r11
    mov [rax + 96], r12
    mov [rax + 104], r13
    mov [rax + 112], r14
    mov [rax + 120], r15
    pop rcx
    mov [rax], rcx
    cld
    xor eax, eax
hv_ge_out:
    add rsp, 8
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx
    ret

; traps inside the hypervisor: only nmis and the marked instructions are expected
%macro STUB 1
align 16
stub_%1:
%if %1 != 8 && (%1 < 10 || %1 > 14) && %1 != 17 && %1 != 21 && %1 != 29 && %1 != 30
    push 0
%endif
    push %1
    jmp trap_common
%endmacro
%assign i 0
%rep 32
    STUB i
%assign i i+1
%endrep

align 16
trap_common:
    PUSH_ALL
    cld
    mov rdi, rsp
    mov rbx, rsp
    and rsp, -16
    call hv_trap
    mov rsp, rbx
    POP_ALL
    add rsp, 16
    iretq

global hv_rdmsr_safe, hv_wrmsr_safe, hv_xsetbv_safe
global hv_ex_rdmsr, hv_ex_wrmsr, hv_ex_xsetbv, hv_ex_fail
hv_rdmsr_safe:
    mov ecx, edi
hv_ex_rdmsr:
    rdmsr
    shl rdx, 32
    mov eax, eax
    or  rax, rdx
    mov [rsi], rax
    xor eax, eax
    ret
hv_wrmsr_safe:
    mov ecx, edi
    mov rax, rsi
    mov rdx, rsi
    shr rdx, 32
hv_ex_wrmsr:
    wrmsr
    xor eax, eax
    ret
hv_xsetbv_safe:
    mov ecx, edi
    mov rax, rsi
    mov rdx, rsi
    shr rdx, 32
hv_ex_xsetbv:
    xsetbv
    xor eax, eax
    ret
hv_ex_fail:
    mov eax, 1
    ret

; the way up for every other cpu: real mode at 0x7000, own small gdt, long mode, then the
; hypervisor's own address space. it stays there, so a cpu that wakes late still ends up
; under us and nowhere else.
TRAMP equ 0x7000
%define T(x) (TRAMP + x - hv_tramp)
global hv_tramp, hv_tramp_end, hv_tramp_cr3
extern hv_ap_alloc
extern hv_ap_join
bits 16
align 16
hv_tramp:
    cli
    cld
    xor ax, ax
    mov ds, ax
    o32 lgdt [T(.gdtr)]
    mov eax, cr0
    and eax, 0x9FFFFFFF                 ; caches on
    or  eax, 1
    mov cr0, eax
    jmp dword 0x08:T(.pm)
bits 32
.pm:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov eax, 0x20                       ; pae
    mov cr4, eax
    mov eax, [T(hv_tramp_cr3)]
    mov cr3, eax
    mov ecx, 0xC0000080
    rdmsr
    or  eax, 0x900                      ; lme, nxe
    wrmsr
    mov eax, cr0
    or  eax, 0x80010020                 ; pg, wp, ne
    mov cr0, eax
    jmp 0x18:T(.lm)
bits 64
.lm:
    mov rax, ap_entry_high
    jmp rax
align 8
.gdt:
    dq 0, 0x00CF9B000000FFFF, 0x00CF93000000FFFF, 0x00209B0000000000
.gdtr:
    dw 31
    dd T(.gdt)
align 8
hv_tramp_cr3:
    dq 0
hv_tramp_end:

ap_entry_high:
    mov rax, [hv_ap_cr3]
    mov cr3, rax
.lock:                                  ; one shared stack until each has its own
    lock bts dword [ap_lock], 0
    jnc .mine
    pause
    jmp .lock
.mine:
    lea rsp, [hv_ap_stack_top]
    call hv_ap_alloc
    test rax, rax
    jz .none
    mov rsp, rax
    mov dword [ap_lock], 0
    mov rdi, rax
    call hv_ap_join
.none:
    mov dword [ap_lock], 0
.halt:
    cli
    hlt
    jmp .halt

section .data
global hv_ap_cr3
align 8
hv_ap_cr3: dq 0
ap_lock:   dd 0
section .bss
alignb 16
global hv_ap_stack_top
    resb 4096
hv_ap_stack_top:

section .rodata
global hv_trap_stubs
align 8
hv_trap_stubs:
%assign i 0
%rep 32
    dq stub_ %+ i
%assign i i+1
%endrep
section .note.GNU-stack noalloc noexec nowrite progbits
