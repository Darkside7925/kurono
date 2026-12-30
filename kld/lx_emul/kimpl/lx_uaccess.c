// lx_uaccess: x86's single-value user access entry points.
//
// get_user()/put_user() do not follow the C ABI: they are inline asm that calls
// __get_user_N/__put_user_N with the address in %rax (get) or %rcx (put), the
// value in %rdx (get) or %rax (put), and the error in %rax (get) or %rcx (put).
// The kernel implements them in arch/x86/lib/getuser.S and putuser.S together
// with an exception table; a container runs in the caller's address space, so
// the access itself is an ordinary load/store (the same posture as
// _copy_from_user/_copy_to_user in lx_misc.c). A truly invalid pointer faults
// the container process instead of returning -EFAULT; nothing in the container
// hands a driver a bad pointer, and hiding a fault would need a signal handler
// the shim does not have.
//
// All four sizes and their nocheck variants are provided: uaccess.h picks the
// symbol from sizeof(*ptr), so a driver using a short or a pointer-sized
// get_user() must find it too.
//
// end

__asm__(
    ".text\n"

    // get: address in %rax -> value in %rdx, error 0 in %eax
    ".weak __get_user_1\n"
    ".globl __get_user_1\n"
    ".type __get_user_1,@function\n"
    "__get_user_1:\n"
    "    movzbl (%rax), %edx\n"
    "    xorl %eax, %eax\n"
    "    ret\n"
    ".size __get_user_1, .-__get_user_1\n"

    ".weak __get_user_2\n"
    ".globl __get_user_2\n"
    ".type __get_user_2,@function\n"
    "__get_user_2:\n"
    "    movzwl (%rax), %edx\n"
    "    xorl %eax, %eax\n"
    "    ret\n"
    ".size __get_user_2, .-__get_user_2\n"

    ".weak __get_user_4\n"
    ".globl __get_user_4\n"
    ".type __get_user_4,@function\n"
    "__get_user_4:\n"
    "    movl (%rax), %edx\n"
    "    xorl %eax, %eax\n"
    "    ret\n"
    ".size __get_user_4, .-__get_user_4\n"

    ".weak __get_user_nocheck_1\n"
    ".globl __get_user_nocheck_1\n"
    ".type __get_user_nocheck_1,@function\n"
    "__get_user_nocheck_1:\n"
    "    movzbl (%rax), %edx\n"
    "    xorl %eax, %eax\n"
    "    ret\n"
    ".size __get_user_nocheck_1, .-__get_user_nocheck_1\n"

    ".weak __get_user_nocheck_2\n"
    ".globl __get_user_nocheck_2\n"
    ".type __get_user_nocheck_2,@function\n"
    "__get_user_nocheck_2:\n"
    "    movzwl (%rax), %edx\n"
    "    xorl %eax, %eax\n"
    "    ret\n"
    ".size __get_user_nocheck_2, .-__get_user_nocheck_2\n"

    ".weak __get_user_nocheck_4\n"
    ".globl __get_user_nocheck_4\n"
    ".type __get_user_nocheck_4,@function\n"
    "__get_user_nocheck_4:\n"
    "    movl (%rax), %edx\n"
    "    xorl %eax, %eax\n"
    "    ret\n"
    ".size __get_user_nocheck_4, .-__get_user_nocheck_4\n"

    // put: address in %rcx, value in %rax -> error 0 in %ecx
    ".weak __put_user_1\n"
    ".globl __put_user_1\n"
    ".type __put_user_1,@function\n"
    "__put_user_1:\n"
    "    movb %al, (%rcx)\n"
    "    xorl %ecx, %ecx\n"
    "    ret\n"
    ".size __put_user_1, .-__put_user_1\n"

    ".weak __put_user_2\n"
    ".globl __put_user_2\n"
    ".type __put_user_2,@function\n"
    "__put_user_2:\n"
    "    movw %ax, (%rcx)\n"
    "    xorl %ecx, %ecx\n"
    "    ret\n"
    ".size __put_user_2, .-__put_user_2\n"

    ".weak __put_user_4\n"
    ".globl __put_user_4\n"
    ".type __put_user_4,@function\n"
    "__put_user_4:\n"
    "    movl %eax, (%rcx)\n"
    "    xorl %ecx, %ecx\n"
    "    ret\n"
    ".size __put_user_4, .-__put_user_4\n"

    ".weak __put_user_nocheck_1\n"
    ".globl __put_user_nocheck_1\n"
    ".type __put_user_nocheck_1,@function\n"
    "__put_user_nocheck_1:\n"
    "    movb %al, (%rcx)\n"
    "    xorl %ecx, %ecx\n"
    "    ret\n"
    ".size __put_user_nocheck_1, .-__put_user_nocheck_1\n"

    ".weak __put_user_nocheck_2\n"
    ".globl __put_user_nocheck_2\n"
    ".type __put_user_nocheck_2,@function\n"
    "__put_user_nocheck_2:\n"
    "    movw %ax, (%rcx)\n"
    "    xorl %ecx, %ecx\n"
    "    ret\n"
    ".size __put_user_nocheck_2, .-__put_user_nocheck_2\n"

    ".weak __put_user_nocheck_4\n"
    ".globl __put_user_nocheck_4\n"
    ".type __put_user_nocheck_4,@function\n"
    "__put_user_nocheck_4:\n"
    "    movl %eax, (%rcx)\n"
    "    xorl %ecx, %ecx\n"
    "    ret\n"
    ".size __put_user_nocheck_4, .-__put_user_nocheck_4\n"
);

// x86_64-only: the pointer-sized forms. In 32-bit builds gcc pairs two 32-bit
// accesses itself (uaccess.h), so these symbols are not referenced there.
#if defined(__x86_64__)
__asm__(
    ".text\n"

    ".weak __get_user_8\n"
    ".globl __get_user_8\n"
    ".type __get_user_8,@function\n"
    "__get_user_8:\n"
    "    movq (%rax), %rdx\n"
    "    xorl %eax, %eax\n"
    "    ret\n"
    ".size __get_user_8, .-__get_user_8\n"

    ".weak __get_user_nocheck_8\n"
    ".globl __get_user_nocheck_8\n"
    ".type __get_user_nocheck_8,@function\n"
    "__get_user_nocheck_8:\n"
    "    movq (%rax), %rdx\n"
    "    xorl %eax, %eax\n"
    "    ret\n"
    ".size __get_user_nocheck_8, .-__get_user_nocheck_8\n"

    ".weak __put_user_8\n"
    ".globl __put_user_8\n"
    ".type __put_user_8,@function\n"
    "__put_user_8:\n"
    "    movq %rax, (%rcx)\n"
    "    xorl %ecx, %ecx\n"
    "    ret\n"
    ".size __put_user_8, .-__put_user_8\n"

    ".weak __put_user_nocheck_8\n"
    ".globl __put_user_nocheck_8\n"
    ".type __put_user_nocheck_8,@function\n"
    "__put_user_nocheck_8:\n"
    "    movq %rax, (%rcx)\n"
    "    xorl %ecx, %ecx\n"
    "    ret\n"
    ".size __put_user_nocheck_8, .-__put_user_nocheck_8\n"
);
#endif

// end of file.
