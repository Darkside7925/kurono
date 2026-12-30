// lx_emul: the x86 page and cache-attribute primitives that TTM calls directly.
//
// The DRM TTM memory manager calls the arch helpers, not the DRM wrappers.
//   clear_page() expands (asm/page_64.h) to alternative_call_2 over
//   clear_page_orig / clear_page_rep / clear_page_erms, so all three are link
//   targets. The boot-time alternative patching that picks one never runs here,
//   so clear_page_orig is the one that executes. copy_page() and the WB/UC
//   transitions are plain calls.
//
// The bodies are C equivalents: a page-sized memset or memcpy, and the cachemode
// table from arch/x86/mm/init.c for cachemode2protval, which callers use to derive
// and compare prot bits. The container has no PAT and no per-page cache state.
// Every mapping is ordinary userspace memory with one cache type, so marking a page
// WB or UC succeeds and changes nothing, since the pages are already coherent.

#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/string.h>
#include <asm/page.h>
#include <asm/set_memory.h>

void clear_page_orig(void *page)
{
    memset(page, 0, PAGE_SIZE);
}

void clear_page_rep(void *page)
{
    memset(page, 0, PAGE_SIZE);
}

void clear_page_erms(void *page)
{
    memset(page, 0, PAGE_SIZE);
}

void copy_page(void *to, void *from)
{
    memcpy(to, from, PAGE_SIZE);
}

int set_pages_wb(struct page *page, int numpages)
{
    (void)page;
    (void)numpages;
    return 0;
}

int set_pages_array_uc(struct page **pages, int numpages)
{
    (void)pages;
    (void)numpages;
    return 0;
}

// arch/x86/mm/init.c: __cachemode2pte_tbl, the
// _PAGE_PWT/_PAGE_PCD/_PAGE_PAT encoding for each cache mode.
static const unsigned short lx_cachemode2pte[_PAGE_CACHE_MODE_NUM] = {
    [_PAGE_CACHE_MODE_WB]        = 0,
    [_PAGE_CACHE_MODE_WC]        = _PAGE_PCD,
    [_PAGE_CACHE_MODE_UC_MINUS]  = _PAGE_PCD,
    [_PAGE_CACHE_MODE_UC]        = _PAGE_PWT | _PAGE_PCD,
    [_PAGE_CACHE_MODE_WT]        = _PAGE_PCD,
    [_PAGE_CACHE_MODE_WP]        = _PAGE_PCD,
};

unsigned long cachemode2protval(enum page_cache_mode pcm)
{
    if (pcm == _PAGE_CACHE_MODE_WB)
        return 0;
    return lx_cachemode2pte[pcm];
}

// end of file.
