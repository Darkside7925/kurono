/* the container has no boot-time text patching: static keys are plain
 * conditional branches over the real enabled counter. */
#ifndef _ASM_X86_JUMP_LABEL_H
#define _ASM_X86_JUMP_LABEL_H

static __always_inline bool arch_static_branch(struct static_key *key, bool branch)
{
    int on = __atomic_load_n(&key->enabled.counter, __ATOMIC_RELAXED) > 0;
    return on != branch;
}

static __always_inline bool arch_static_branch_jump(struct static_key *key, bool branch)
{
    return arch_static_branch(key, branch);
}

#endif
