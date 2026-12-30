// lx_emul: the memory and VFS subset the drm core stands on.
//
// drm_gem_object_init() backs every gem object with a shmem file, and
// drm_gem_get_pages() turns that file's folios into struct pages. the real
// mm/shmem.c cannot come along (it needs the whole VFS, page cache, swap and
// reclaim), so this file implements the little the drm core actually uses:
//
//   shmem_file_setup()       a fake file + inode + mapping record
//   shmem_read_folio_gfp()   one broker-backed arena page per file index
//   vmap()/vunmap()          a gem object's pages are one contiguous run in
//                            the lx_dma.c arena, so vmap returns that run
//
// pages come from alloc_pages() -> lx_dma.c -> KLD_OP_DMA_ALLOC, i.e. broker
// frames the kernel knows by physical address. that is what makes a later
// client mmap and dma-buf export of the same object possible (D5); the
// container never invents memory the kernel cannot see.
//
// end

#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/fs.h>
#include <linux/pagemap.h>
#include <linux/shmem_fs.h>
#include <linux/vmalloc.h>
#include <linux/string.h>
#include <linux/kstrtox.h>
#include <linux/mutex.h>
#include <linux/uaccess.h>
#include <linux/file.h>
#include <linux/pagevec.h>
#include <linux/fs_context.h>
#include <linux/pseudo_fs.h>
#include <linux/slab.h>
#include <linux/math64.h>
#include <linux/version.h>
#include <linux/stdarg.h>
#include <asm/set_memory.h>
#include <asm/smp.h>

#include "lx_kshim.h"
#include "lx_broker.h"

extern int lx_pgobj_active(void);   // lx_pgobj.c
extern struct page *lx_pgobj_run(unsigned long pages);
extern int lx_pgobj_free(struct page *first, unsigned long pages);

// fake shmem files
// one record per drm gem object, found through the mapping the drm core hands back to
// shmem_read_folio_gfp() (mapping->i_private_data). as many as memory allows: Mesa keeps a buffer
// object per texture.
struct lx_shm_rec {
    struct file         *filp;
    struct inode        *inode;
    struct page        **pages;
    unsigned long        npages;
    volatile unsigned int lock;     // the pages of this object
};

static unsigned long g_shm_ino = 1;

struct folio *shmem_read_folio_gfp(struct address_space *mapping, pgoff_t index, gfp_t gfp);

static int lx_shm_write_begin(struct file *file, struct address_space *mapping,
                              loff_t pos, unsigned len, struct folio **foliop,
                              void **fsdata)
{
    (void)file;
    struct folio *folio = shmem_read_folio_gfp(mapping, (pgoff_t)(pos >> PAGE_SHIFT), GFP_KERNEL);
    if (IS_ERR(folio))
        return (int)PTR_ERR(folio);
    *foliop = folio;
    *fsdata = NULL;
    return 0;
}

static int lx_shm_write_end(struct file *file, struct address_space *mapping,
                            loff_t pos, unsigned len, unsigned copied,
                            struct folio *folio, void *fsdata)
{
    (void)file; (void)mapping; (void)pos; (void)len; (void)fsdata;
    if (folio && folio_test_uptodate(folio) == 0)
        folio_mark_uptodate(folio);
    return (int)copied;
}

static const struct address_space_operations lx_shm_aops = {
    .write_begin = lx_shm_write_begin,
    .write_end = lx_shm_write_end,
};

static struct lx_shm_rec *lx_shm_by_mapping(struct address_space *mapping)
{
    return mapping ? mapping->i_private_data : NULL;
}

static struct address_space *lx_anon_mapping(void)
{
    struct inode *inode = kzalloc(sizeof(*inode), GFP_KERNEL);
    if (!inode)
        return NULL;
    inode->i_ino = __atomic_fetch_add(&g_shm_ino, 1, __ATOMIC_RELAXED);
    inode->i_mode = S_IFREG | 0600;
    inode->i_size = 0;
    inode->i_mapping = &inode->i_data;
    inode->i_data.host = inode;
    inode->i_data.gfp_mask = GFP_KERNEL;
    inode->i_data.a_ops = &lx_shm_aops;
    xa_init(&inode->i_data.i_pages);
    init_rwsem(&inode->i_data.invalidate_lock);
    init_rwsem(&inode->i_data.i_mmap_rwsem);
    INIT_LIST_HEAD(&inode->i_data.i_private_list);
    inode->i_private = NULL;
    return &inode->i_data;
}

static struct inode *lx_mapping_inode(struct address_space *mapping)
{
    return mapping ? mapping->host : NULL;
}

// simple_pin_fs/alloc_anon_inode are hand-written here instead of importing
// fs/libfs.c: its alloc_anon_inode() goes through new_inode_pseudo() and the
// real superblock/inode allocators, which the container does not have. drm
// only needs an inode with an address_space.
int simple_pin_fs(struct file_system_type *type, struct vfsmount **mount, int *count)
{
    (void)type;
    if (count)
        (*count)++;
    if (mount && !*mount)
        *mount = (struct vfsmount *)&g_shm_ino;   // non-null token, never dereferenced
    return 0;
}

void simple_release_fs(struct vfsmount **mount, int *count)
{
    if (count && *count > 0)
        (*count)--;
    if (count && *count == 0 && mount)
        *mount = NULL;
}

struct inode *alloc_anon_inode(struct super_block *s)
{
    struct address_space *mapping = lx_anon_mapping();
    (void)s;
    if (!mapping)
        return ERR_PTR(-ENOMEM);
    return mapping->host;
}

struct file *shmem_file_setup_with_mnt(struct vfsmount *mnt, const char *name,
                                       loff_t size, unsigned long flags)
{
    // i915's gemfs is a separate tmpfs mount only to ask for huge pages; this
    // shim has neither huge pages nor a vfs, so the mount is not consulted and
    // the same fake shmem file backs the object.
    (void)mnt;
    return shmem_file_setup(name, size, flags);
}

struct file *shmem_file_setup(const char *name, loff_t size, unsigned long flags)
{
    struct file *filp;
    struct inode *inode;
    struct address_space *mapping;
    struct lx_shm_rec *r;

    (void)name; (void)flags;
    if (size < 0)
        return ERR_PTR(-EINVAL);
    r = kzalloc(sizeof(*r), GFP_KERNEL);
    if (!r)
        return ERR_PTR(-ENOMEM);
    mapping = lx_anon_mapping();
    if (!mapping) {
        kfree(r);
        return ERR_PTR(-ENOMEM);
    }
    inode = lx_mapping_inode(mapping);
    inode->i_size = size;
    filp = kzalloc(sizeof(*filp), GFP_KERNEL);
    if (!filp) {
        kfree(inode);
        kfree(r);
        return ERR_PTR(-ENOMEM);
    }
    lx_file_ref_init(filp);
    filp->f_inode = inode;
    filp->f_mapping = mapping;
    filp->f_mode = FMODE_READ | FMODE_WRITE;
    mutex_init(&filp->f_pos_lock);

    r->filp = filp;
    r->inode = inode;
    mapping->i_private_data = r;
    return filp;
}

static void lx_shm_free_pages(struct lx_shm_rec *r)
{
    if (!r->pages)
        return;
    if (lx_pgobj_free(r->pages[0], r->npages) == 0) {   // kernel-owned object frames (lx_pgobj.c)
        kvfree(r->pages); r->pages = NULL; r->npages = 0;
        return;
    }
    for (unsigned long i = 0; i < r->npages; i++)
        if (r->pages[i]) {
            set_page_count(r->pages[i], 1);
            __free_pages(r->pages[i], 0);
            r->pages[i] = NULL;
        }
    kvfree(r->pages);
    r->pages = NULL;
    r->npages = 0;
}

static void lx_shm_release(struct lx_shm_rec *r)
{
    lx_shm_free_pages(r);
    kfree(r->filp);
    kfree(r->inode);
    kfree(r);
}

struct folio *shmem_read_folio_gfp(struct address_space *mapping, pgoff_t index,
                                   gfp_t gfp)
{
    struct lx_shm_rec *r = lx_shm_by_mapping(mapping);
    struct page *run;
    unsigned long npages;
    bool fresh = false;
    if (!r || !r->inode)
        return ERR_PTR(-EINVAL);
    npages = DIV_ROUND_UP((unsigned long)r->inode->i_size, PAGE_SIZE);
    if (index >= npages)
        return ERR_PTR(-EINVAL);
    lx_flock(&r->lock);
    if (!r->pages) {
        fresh = true;
        r->pages = kvcalloc(npages, sizeof(struct page *), GFP_KERNEL);
        if (!r->pages) {
            lx_funlock(&r->lock);
            return ERR_PTR(-ENOMEM);
        }
        run = lx_pgobj_active() ? lx_pgobj_run(npages) : lx_alloc_page_run(npages);
        if (!run) {
            kvfree(r->pages);
            r->pages = NULL;
            lx_funlock(&r->lock);
            return ERR_PTR(-ENOMEM);
        }
        for (unsigned long i = 0; i < npages; i++) {
            r->pages[i] = run + i;
            // the shmem cache holds one reference and the caller gets one:
            // drm_gem_put_pages() drops the caller's, fput drops the cache's.
            set_page_count(r->pages[i], 2);
        }
        r->npages = npages;
    }
    lx_funlock(&r->lock);
    if (!fresh)
        get_page(r->pages[index]);   // the caller drops one reference
    if (!(gfp & __GFP_ZERO) && r->pages[index])
        ;   // pages start zeroed by the broker and are never swapped
    return page_folio(r->pages[index]);
}

void shmem_truncate_range(struct inode *inode, loff_t start, loff_t end)
{
    struct lx_shm_rec *r;
    if (!inode || !inode->i_mapping)
        return;
    r = lx_shm_by_mapping(inode->i_mapping);
    if (!r)
        return;
    (void)start; (void)end;   // whole-object only; drm shmem objects are fixed size
    lx_flock(&r->lock);
    lx_shm_free_pages(r);
    lx_funlock(&r->lock);
}

unsigned long invalidate_mapping_pages(struct address_space *mapping,
                                       pgoff_t start, pgoff_t end)
{
    struct lx_shm_rec *r = lx_shm_by_mapping(mapping);
    unsigned long n = 0;
    if (!r)
        return 0;
    lx_flock(&r->lock);
    if (r->pages) {
        n = r->npages;
        lx_shm_free_pages(r);
    }
    (void)start; (void)end;
    lx_funlock(&r->lock);
    return n;
}

void unmap_mapping_range(struct address_space *mapping, loff_t const holebegin,
                         loff_t const holelen, int even_cows)
{
    // the container's own vmap of these pages is not a user VMA, and no client
    // maps this fake inode yet (D5 will route client mmaps through the broker).
    (void)mapping; (void)holebegin; (void)holelen; (void)even_cows;
}

void iput(struct inode *inode)
{
    // the fake inode is owned by its shmem record; fput frees both.
    (void)inode;
}

// kasprintf: lib/kasprintf.c is not imported because lx_device.c already owns
// kvasprintf for every family; this is the variadic wrapper it lacks.
extern char *kvasprintf(gfp_t gfp, const char *fmt, va_list ap);

char *kasprintf(gfp_t gfp, const char *fmt, ...)
{
    va_list ap;
    char *p;
    va_start(ap, fmt);
    p = kvasprintf(gfp, fmt, ap);
    va_end(ap);
    return p;
}

// the generic fs and mm helpers live in lx_corehelpers.c because this file only
// builds for drm. the mmio accessors live in lx_lib.c because igb needs them too.

void (*kdri_pseudo_free_hook)(struct file *f);
void fput(struct file *file)
{
    struct lx_shm_rec *r;
    if (!file)
        return;
    if (!lx_file_ref_put(file))
        return;
    r = lx_shm_by_mapping(file->f_mapping);
    if (r && r->filp != file)
        r = NULL;
    if (r)
        lx_shm_release(r);
    if (!r && kdri_pseudo_free_hook)
        kdri_pseudo_free_hook(file);        // a pseudo file of the drm container (dma-buf)
}

// get_file_active(f): take a reference if the file this pointer names is still
// alive. i915's gem mmap keeps its shared "i915.gem" anon file here; the
// container has one thread owning it, so a plain atomic increment of a
// non-zero count is the same guarantee.
struct file *get_file_active(struct file **f)
{
    struct file *file;
    if (!f)
        return NULL;
    file = __atomic_load_n(f, __ATOMIC_ACQUIRE);
    if (!file)
        return NULL;
    if (!lx_file_ref_get(file))
        return NULL;
    return file;
}

struct file *(*lx_fget_hook)(unsigned int fd);   // the drm container answers for the fd of the request it serves
struct file *fget(unsigned int fd)
{
    return lx_fget_hook ? lx_fget_hook(fd) : NULL;
}

struct file *fget_raw(unsigned int fd)
{
    (void)fd;
    return NULL;
}

// fdget() is fget() in the "borrow, take one reference" form the 6.12 fd
// cleanup classes expect (sync_file_fdget, drm_syncobj_fd_to_handle). outside a
// served request fget answers NULL, exactly like the old empty stub.
struct fd fdget(unsigned int fd)
{
    struct file *file = fget(fd);
    return file ? CLONED_FD(file) : EMPTY_FD;
}

// vmap either returns a contiguous arena run or asks the broker to map scattered
// frames at a reserved address. vunmap drops that alias.
struct lx_vmap_alias { void *va; unsigned long bytes; };
#define LX_VMAP_ALIAS 512
static struct lx_vmap_alias g_vmap_alias[LX_VMAP_ALIAS];
static volatile unsigned int g_vmap_alias_lock;
static unsigned long g_vmap_alias_count;

void *vmap(struct page **pages, unsigned int count, unsigned long flags,
           pgprot_t prot)
{
    unsigned long base;
    (void)flags; (void)prot;
    if (!pages || !count || !pages[0])
        return NULL;
    base = (unsigned long)page_address(pages[0]);
    int contiguous = 1;
    for (unsigned int i = 1; i < count; i++) {
        if (!pages[i] || (unsigned long)page_address(pages[i]) != base + (unsigned long)i * PAGE_SIZE) {
            contiguous = 0;
            break;
        }
    }
    if (contiguous)
        return (void *)base;
    for (unsigned int i = 0; i < count; i++)
        if (!pages[i])
            return NULL;
    int slot = -1;
    lx_flock(&g_vmap_alias_lock);
    for (int i = 0; i < LX_VMAP_ALIAS; i++) {
        if (!g_vmap_alias[i].va && !g_vmap_alias[i].bytes) {
            g_vmap_alias[i].bytes = 1;   // claimed
            slot = i;
            break;
        }
    }
    lx_funlock(&g_vmap_alias_lock);
    if (slot < 0) {
        lx_log("[lx_drm_mm] vmap: alias table full\n");
        return NULL;
    }
    unsigned long bytes = (unsigned long)count * PAGE_SIZE;
    void *va = lx_os_reserve(bytes);
    long rc = va ? 0 : -12;
    unsigned int runs = 0;
    for (unsigned int i = 0; va && i < count && rc >= 0;) {
        unsigned long src = (unsigned long)page_address(pages[i]);
        // a run stops at a broker DMA record (arena chunk) boundary as well:
        // DMA_ALIAS takes runs inside one record only.
        unsigned long left = lx_arena_chunk_left(src);
        unsigned int n = 1;
        while (i + n < count && n < left &&
               (unsigned long)page_address(pages[i + n]) == src + (unsigned long)n * PAGE_SIZE)
            n++;
        // a3: 0 starts the record at va, 1 extends it by this run.
        rc = lx_broker_call(LX_KLD_OP_DMA_ALIAS,
                            (unsigned long)va + (unsigned long)i * PAGE_SIZE, src, n,
                            i ? 1ul : 0ul);
        i += n;
        runs++;
    }
    if (rc < 0) {
        lx_log("[lx_drm_mm] vmap: broker alias refused rc=");
        lx_log_u((unsigned long)(-rc));
        lx_log("\n");
        if (va) {
            if (runs > 1)   // earlier runs are mapped in the record at va
                lx_broker_call(LX_KLD_OP_DMA_UNALIAS, (unsigned long)va, 0, 0, 0);
            lx_os_unreserve(va, bytes);
        }
        lx_flock(&g_vmap_alias_lock);
        g_vmap_alias[slot].bytes = 0;
        lx_funlock(&g_vmap_alias_lock);
        return NULL;
    }
    lx_flock(&g_vmap_alias_lock);
    g_vmap_alias[slot].va = va;
    g_vmap_alias[slot].bytes = bytes;
    unsigned long nth = ++g_vmap_alias_count;
    lx_funlock(&g_vmap_alias_lock);
    if (nth <= 4) {
        lx_log("[lx_drm_mm] vmap alias pages=");
        lx_log_u((unsigned long)count);
        lx_log(" runs=");
        lx_log_u((unsigned long)runs);
        lx_log("\n");
    }
    return va;
}

void vunmap(const void *addr)
{
    if (!addr || lx_arena_contains(addr)) {
        // the contiguous fast path returns the arena's own mapping; the pages
        // are freed by their owner, not by vunmap.
        return;
    }
    unsigned long bytes = 0;
    lx_flock(&g_vmap_alias_lock);
    for (int i = 0; i < LX_VMAP_ALIAS; i++) {
        if (g_vmap_alias[i].va == addr) {
            bytes = g_vmap_alias[i].bytes;
            g_vmap_alias[i].va = NULL;
            g_vmap_alias[i].bytes = 0;
            break;
        }
    }
    lx_funlock(&g_vmap_alias_lock);
    if (!bytes)
        return;
    lx_broker_call(LX_KLD_OP_DMA_UNALIAS, (unsigned long)addr, 0, 0, 0);
    lx_os_unreserve((void *)addr, bytes);
}

// memdup_user/memdup_user_nul/strndup_user/strnlen_user live in
// lx_corehelpers.c: generic mm/util.c helpers, compiled for every family.
//


// string helpers musl owns in this container
char *strnchr(const char *s, size_t count, int c)
{
    for (; count-- && *s; s++)
        if (*s == (char)c)
            return (char *)s;
    return NULL;
}

// simple_strtol() is generic (lx_libhex.c).

// cache attribute requests from drm_cache. the gem pages are ordinary write-back
// user mappings in the container; user ptes cannot be made wc here, so a wc request
// stays wb. callers use this for performance, never correctness.
int set_pages_array_wb(struct page **pages, int addrinarray)
{
    (void)pages; (void)addrinarray;
    return 0;
}

int set_pages_array_wc(struct page **pages, int addrinarray)
{
    static bool logged;
    (void)pages; (void)addrinarray;
    if (!logged) {
        lx_log("[lx_drm_mm] WC page request: container mappings stay write-back\n");
        logged = true;
    }
    return 0;
}

#ifdef KLD_LX618
void wbinvd_on_all_cpus(void) { __sync_synchronize(); }
#else
int wbinvd_on_all_cpus(void)
{
    __sync_synchronize();
    return 0;
}
#endif

pgprot_t pgprot_writecombine(pgprot_t prot)
{
    // vmap ignores prot; the pages are WB.
    return prot;
}

u64 nsecs_to_jiffies64(u64 n)
{
    return div_u64(n, (u64)(NSEC_PER_SEC / HZ));
}

// end of file.

// shmem truncate (GEM buffer teardown on a modeset) walks the folio batch
// looking for unevictable pages; the container has no LRU, so nothing moves.
void check_move_unevictable_folios(struct folio_batch *fbatch) { (void)fbatch; }

// the batch holds references taken by filemap_get_folios(); drop them here
// (lru_add_drain is a no-op: the container has no per-cpu LRU).
void __folio_batch_release(struct folio_batch *fbatch)
{
    unsigned i;
    for (i = 0; i < fbatch->nr; i++)
        folio_put(fbatch->folios[i]);
    fbatch->nr = 0;
}
