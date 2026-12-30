// kjstub - a tiny multiboot2 image that proves the linux kexec jump round
// trip. kexec-tools purgatory enters it in 32-bit protected mode with paging
// off (eax = mb2 magic, ebx = mbi). it switches to long mode, then jumps back
// to linux through kexec_jump_back_entry= and loops: each time linux runs
// kexec -e again it lands in kj_jump_back's re-entry path

#define MB2_MAGIC 0xe85250d6
#define MB2_ARCH  0

	.section .mb2, "a"
	.balign 8
mb2_hdr:
	.long MB2_MAGIC
	.long MB2_ARCH
	.long mb2_hdr_end - mb2_hdr
	.long -(MB2_MAGIC + MB2_ARCH + (mb2_hdr_end - mb2_hdr))
	// end tag
	.short 0
	.short 0
	.long 8
mb2_hdr_end:

	.section .text32, "ax"
	.code32
	.globl _start
_start:
	cli
	movl %eax, boot_magic
	movl %ebx, boot_mbi
	movl $stack_top, %esp

	// pml4[0] -> pdpt, pdpt[i] = i GiB as a 1 GiB page: identity map of
	// the first 512 GiB, enough for any return entry linux hands us
	movl $pdpt, %eax
	orl $0x3, %eax
	movl %eax, pml4
	movl $0, pml4 + 4
	xorl %ecx, %ecx
1:
	movl %ecx, %eax
	shll $30, %eax
	orl $0x83, %eax
	movl %eax, pdpt(, %ecx, 8)
	movl %ecx, %edx
	shrl $2, %edx
	movl %edx, pdpt + 4(, %ecx, 8)
	incl %ecx
	cmpl $512, %ecx
	jb 1b

	// pae on, cr3, efer.lme, then paging
	movl %cr4, %eax
	orl $0x20, %eax
	movl %eax, %cr4
	movl $pml4, %eax
	movl %eax, %cr3
	movl $0xc0000080, %ecx
	rdmsr
	// lme plus nxe: linux's page tables use nx, which is a reserved bit
	// with nxe off when we hand control back
	orl $0x900, %eax
	wrmsr
	movl %cr0, %eax
	orl $0x80000001, %eax
	movl %eax, %cr0

	lgdt gdt64_ptr
	ljmp $0x10, $long_entry

	.text
	.code64
long_entry:
	movw $0x18, %ax
	movw %ax, %ds
	movw %ax, %es
	movw %ax, %ss
	movw %ax, %fs
	movw %ax, %gs
	leaq stack_top(%rip), %rsp
	movl boot_magic(%rip), %edi
	movl boot_mbi(%rip), %esi
	call kjstub_main
2:	hlt
	jmp 2b

// uint64_t kj_jump_back(uint64_t entry): call linux's return entry with our
// re-entry address on the stack. linux's code at entry pops it, swaps its
// pages back and resumes. on the next kexec -e linux calls that address with
// its transition page table, its debug gdt and a stack in its swap page whose
// top word is the return entry to use next time. we restore our own cr3, gdt
// and stack and return that new entry to the caller
	.globl kj_jump_back
kj_jump_back:
	pushq %rbx
	pushq %rbp
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
	pushfq
	movq %rsp, saved_rsp(%rip)
	cli
	call *%rdi
	// re-entered from linux
	popq %rax
	movq pml4_addr(%rip), %rcx
	movq %rcx, %cr3
	lgdt gdt64_ptr(%rip)
	movq saved_rsp(%rip), %rsp
	pushq $0x10
	leaq 3f(%rip), %rcx
	pushq %rcx
	lretq
3:	movw $0x18, %cx
	movw %cx, %ds
	movw %cx, %es
	movw %cx, %ss
	popfq
	popq %r15
	popq %r14
	popq %r13
	popq %r12
	popq %rbp
	popq %rbx
	ret

	.section .rodata
	.balign 16
// same layout as linux's kexec_debug_gdt: cs must already be linux's
// __KERNEL_CS (0x10) when we return, linux only reloads ds/es/ss
gdt64:
	.quad 0
	.quad 0x00cf9a000000ffff	// 0x08 32-bit code
	.quad 0x00af9a000000ffff	// 0x10 64-bit code
	.quad 0x00cf92000000ffff	// 0x18 data
gdt64_end:
	.balign 8
	.short 0
gdt64_ptr:
	.short gdt64_end - gdt64 - 1
	.quad gdt64
pml4_addr:
	.quad pml4

	.data
	.balign 8
	.globl boot_magic, boot_mbi
boot_magic:	.long 0
boot_mbi:	.long 0
saved_rsp:	.quad 0

	.bss
	.balign 4096
pml4:	.skip 4096
pdpt:	.skip 4096
stack:	.skip 16384
stack_top:

	.section .note.GNU-stack, "", @progbits
// end of file.
