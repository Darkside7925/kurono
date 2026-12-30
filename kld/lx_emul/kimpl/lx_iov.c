// lx_emul: the iov_iter bottom layer.
//
// lib/iov_iter.c is the kernel's scatter/gather copy engine. The container
// links several upstream cores that use it without linking lib/iov_iter.c:
// fs/seq_file.c copies with copy_to_iter(), and sound/core/pcm_lib.c's
// do_transfer() builds a KEVEK iterator over a kernel buffer with
// iov_iter_kvec() and copies through copy_from_iter()/copy_to_iter().
//
// The container has no address-space boundary: a "user" pointer is an ordinary
// pointer in this process and the shim's copy_to_user/copy_from_user are
// straight copies. So what must be real is only the iterator walk: pick the
// current segment, copy min(count, segment) at a time, advance across segment
// boundaries. That is exactly what these five functions do. ITER_KVEC and
// ITER_BVEC index __iov with the same {iov_base, iov_len} layout (kvec and
// bio_vec alias it), which is why one walk covers them.
//
// This lived in lx_seqbase.c while seq_file was the only user. It is its own
// file now because the sound family needs it without fs/seq_file.c.

#include <linux/kernel.h>
#include <linux/uio.h>
#include <linux/uaccess.h>
#include <linux/string.h>

#include "lx_kshim.h"

// lib/iov_iter.c: the iterator the VFS builds from a user iovec array.
void iov_iter_init(struct iov_iter *i, unsigned int direction,
                   const struct iovec *iov, unsigned long nr_segs,
                   size_t count)
{
    *i = (struct iov_iter) {
        .iter_type = ITER_IOVEC,
        .nofault = false,
        .data_source = direction,
        .__iov = iov,
        .nr_segs = nr_segs,
        .iov_offset = 0,
        .count = count,
    };
}

// lib/iov_iter.c: an iterator over kernel iovecs (kvec). pcm_lib's kernel
// transfer uses this so it can share the same copy path as a user write.
void iov_iter_kvec(struct iov_iter *i, unsigned int direction,
                   const struct kvec *kvec, unsigned long nr_segs,
                   size_t count)
{
    *i = (struct iov_iter) {
        .iter_type = ITER_KVEC,
        .nofault = false,
        .data_source = direction,
        .kvec = kvec,
        .nr_segs = nr_segs,
        .iov_offset = 0,
        .count = count,
    };
}

// the state update lib/iov_iter.c's iov_iter_iovec_advance() does: consume
// @size bytes, crossing as many segment boundaries as that takes. ITER_UBUF
// and ITER_KVEC use the same iovec-shaped view (see iter_iov()).
static void lx_iov_advance(struct iov_iter *i, size_t size)
{
    const struct iovec *iov, *end;

    if (!i->count)
        return;
    i->count -= size;

    size += i->iov_offset;   // from the start of the current segment
    for (iov = iter_iov(i), end = iov + i->nr_segs; iov < end; iov++) {
        if (size < iov->iov_len)
            break;
        size -= iov->iov_len;
    }
    i->iov_offset = size;
    i->nr_segs -= iov - iter_iov(i);
    i->__iov = iov;
}

void iov_iter_advance(struct iov_iter *i, size_t size)
{
    if (!i)
        return;
    if (size > i->count)
        size = i->count;     // upstream WARNs and is a no-op past the end
    lx_iov_advance(i, size);
}

// copy @bytes from kernel memory @addr into the iterator's destination. This
// is the real iteration; only the innermost copy goes through the shim's
// copy_to_user, exactly as upstream's copy_to_user_iter does.
size_t _copy_to_iter(const void *addr, size_t bytes, struct iov_iter *i)
{
    size_t copied = 0;

    if (i->data_source)      // copying *to* a write iterator is a caller bug
        return 0;
    if (i->iter_type != ITER_IOVEC && i->iter_type != ITER_UBUF &&
        i->iter_type != ITER_KVEC)
        return 0;

    while (bytes) {
        const char *src = (const char *)addr + copied;
        size_t len;

        if (!i->nr_segs || !i->count)
            break;
        len = min(bytes, iter_iov_len(i));
        if (!len) {
            // empty segment: move past it without copying
            lx_iov_advance(i, 0);
            continue;
        }

        if (user_backed_iter(i)) {
            size_t left = copy_to_user(iter_iov_addr(i), src, len);
            size_t done = len - left;
            copied += done;
            lx_iov_advance(i, done);
            if (left)
                break;
        } else {
            memcpy(iter_iov_addr(i), src, len);
            copied += len;
            lx_iov_advance(i, len);
        }
        bytes -= len;
    }
    return copied;
}

// the mirror: copy @bytes from the iterator's source into kernel memory
// @addr. pcm_lib.c's playback path fills the DMA ring through this.
size_t _copy_from_iter(void *addr, size_t bytes, struct iov_iter *i)
{
    size_t copied = 0;

    if (!i->data_source)     // copying *from* a read iterator is a caller bug
        return 0;
    if (i->iter_type != ITER_IOVEC && i->iter_type != ITER_UBUF &&
        i->iter_type != ITER_KVEC)
        return 0;

    while (bytes) {
        char *dst = (char *)addr + copied;
        size_t len;

        if (!i->nr_segs || !i->count)
            break;
        len = min(bytes, iter_iov_len(i));
        if (!len) {
            lx_iov_advance(i, 0);
            continue;
        }

        if (user_backed_iter(i)) {
            size_t left = copy_from_user(dst, iter_iov_addr(i), len);
            size_t done = len - left;
            copied += done;
            lx_iov_advance(i, done);
            if (left)
                break;
        } else {
            memcpy(dst, iter_iov_addr(i), len);
            copied += len;
            lx_iov_advance(i, len);
        }
        bytes -= len;
    }
    return copied;
}

// end of file.
