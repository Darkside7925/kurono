// kdrm_fence.h - see kdrm_fence.c
#pragma once
struct file;
struct dma_fence;
long kdri_fd_op(struct file *file, int is_sync, unsigned int cfd, unsigned int op,
                unsigned long a0, unsigned long a1, unsigned int stride, unsigned int offset);
void kdri_arm_retire(struct dma_fence **f);
