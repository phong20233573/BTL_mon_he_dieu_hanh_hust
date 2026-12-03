#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "elf.h"
#include "riscv.h"
#include "defs.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "proc.h"
#include "fs.h"
#include "swap.h"

/*
 * the kernel's page table.
 */
pagetable_t kernel_pagetable;

// Serialize user mapping changes and eviction across sleeping disk I/O.
static struct sleeplock vm_lock;
static pagetable_t active_user[NCPU];

static char *swap_evict_one(int restoring);

static char *
user_kalloc(int restoring)
{
  char *mem = kalloc_user();
  return mem ? mem : swap_evict_one(restoring);
}

// Called after the trampoline switched to the kernel page table and flushed
// the local TLB. An evictor may now safely modify this hart's former user PTEs.
void
vm_user_leave(void)
{
  __atomic_store_n(&active_user[cpuid()], 0, __ATOMIC_RELEASE);
}

// Called with interrupts off before installing the user trap vector.
void
vm_user_enter(pagetable_t pagetable)
{
  acquiresleep(&vm_lock);
  __atomic_store_n(&active_user[cpuid()], pagetable, __ATOMIC_RELEASE);
  releasesleep(&vm_lock);
}

int
vm_user_active(pagetable_t pagetable)
{
  for (int i = 0; i < NCPU; i++)
    if (__atomic_load_n(&active_user[i], __ATOMIC_ACQUIRE) == pagetable)
      return 1;
  return 0;
}

extern char etext[]; // kernel.ld sets this to end of kernel code.

extern char trampoline[]; // trampoline.S

// Make a direct-map page table for the kernel.
pagetable_t
kvmmake(void)
{
  pagetable_t kpgtbl;

  kpgtbl = (pagetable_t)kalloc();
  memset(kpgtbl, 0, PGSIZE);

  // uart registers
  kvmmap(kpgtbl, UART0, UART0, PGSIZE, PTE_R | PTE_W);

  // virtio mmio disk interface - Disk 1
  kvmmap(kpgtbl, VIRTIO0, VIRTIO0, PGSIZE, PTE_R | PTE_W);

  // virtio mmio disk interface - Disk 2
  kvmmap(kpgtbl, VIRTIO1, VIRTIO1, PGSIZE, PTE_R | PTE_W);
  // PLIC
  kvmmap(kpgtbl, PLIC, PLIC, 0x4000000, PTE_R | PTE_W);

  // map kernel text executable and read-only.
  kvmmap(kpgtbl, KERNBASE, KERNBASE, (uint64)etext - KERNBASE, PTE_R | PTE_X);

  // map kernel data and the physical RAM we'll make use of.
  kvmmap(kpgtbl, (uint64)etext, (uint64)etext, PHYSTOP - (uint64)etext,
         PTE_R | PTE_W);

  // map the trampoline for trap entry/exit to
  // the highest virtual address in the kernel.
  kvmmap(kpgtbl, TRAMPOLINE, (uint64)trampoline, PGSIZE, PTE_R | PTE_X);

  // allocate and map a kernel stack for each process.
  proc_mapstacks(kpgtbl);

  return kpgtbl;
}

// add a mapping to the kernel page table.
// only used when booting.
// does not flush TLB or enable paging.
void
kvmmap(pagetable_t kpgtbl, uint64 va, uint64 pa, uint64 sz, int perm)
{
  if (mappages(kpgtbl, va, sz, pa, perm) != 0)
    panic("kvmmap");
}

// Initialize the kernel_pagetable, shared by all CPUs.
void
kvminit(void)
{
  initsleeplock(&vm_lock, "vm");
  kernel_pagetable = kvmmake();
}

// Switch the current CPU's h/w page table register to
// the kernel's page table, and enable paging.
void
kvminithart()
{
  // wait for any previous writes to the page table memory to finish.
  sfence_vma();

  w_satp(MAKE_SATP(kernel_pagetable));

  // flush stale entries from the TLB.
  sfence_vma();
}

// Return the address of the PTE in page table pagetable
// that corresponds to virtual address va.  If alloc!=0,
// create any required page-table pages.
//
// The risc-v Sv39 scheme has three levels of page-table
// pages. A page-table page contains 512 64-bit PTEs.
// A 64-bit virtual address is split into five fields:
//   39..63 -- must be zero.
//   30..38 -- 9 bits of level-2 index.
//   21..29 -- 9 bits of level-1 index.
//   12..20 -- 9 bits of level-0 index.
//    0..11 -- 12 bits of byte offset within the page.
static pte_t *
walk_pt(pagetable_t pagetable, uint64 va, int alloc, int user)
{
  if (va >= MAXVA)
    panic("walk");

  for (int level = 2; level > 0; level--) {
    pte_t *pte = &pagetable[PX(level, va)];
    if (*pte & PTE_V) {
      pagetable = (pagetable_t)PTE2PA(*pte);
    } else {
      if (!alloc)
        return 0;
      pagetable = (pagetable_t)(user ? user_kalloc(0) : kalloc());
      if (pagetable == 0)
        return 0;
      memset(pagetable, 0, PGSIZE);
      *pte = PA2PTE(pagetable) | PTE_V;
    }
  }
  return &pagetable[PX(0, va)];
}

pte_t *
walk(pagetable_t pagetable, uint64 va, int alloc)
{
  return walk_pt(pagetable, va, alloc, 0);
}

// Create PTEs for virtual addresses starting at va that refer to
// physical addresses starting at pa.
// va and size MUST be page-aligned.
// Returns 0 on success, -1 if walk() couldn't
// allocate a needed page-table page.
int
mappages(
  pagetable_t pagetable, uint64 va, uint64 size, uint64 pa,
  int perm) //pa có được khi khi gọi kalloc() trong uvmalloc() hoặc vmfault()
{
  uint64 a, last;
  pte_t *pte;

  if ((va % PGSIZE) != 0)
    panic("mappages: va not aligned");

  if ((size % PGSIZE) != 0)
    panic("mappages: size not aligned");

  if (size == 0)
    panic("mappages: size");

  a = va;
  last = va + size - PGSIZE;
  for (;;) {
    if ((pte = walk(pagetable, a, 1)) == 0)
      return -1;
    if (*pte & (PTE_V | PTE_SWAP))
      panic("mappages: remap");
    *pte = PA2PTE(pa) | perm | PTE_V;
    // Register only user-accessible pages.
    if (
      perm &
      PTE_U) { //Trong xv6, PTE_U là cờ cho phép truy cập trang từ chế độ User.
      if (rmap_register(pa, pagetable, a) != 0) {
        panic("mappages: rmap_register");
      }
    }
    if (a == last)
      break;
    a += PGSIZE;
    pa += PGSIZE;
  }
  return 0;
}

// create an empty user page table.
// returns 0 if out of memory.
pagetable_t
uvmcreate()
{
  pagetable_t pagetable;
  pagetable = (pagetable_t)kalloc();
  if (pagetable == 0)
    return 0;
  memset(pagetable, 0, PGSIZE);
  return pagetable;
}

// Remove npages of mappings starting from va. va must be
// page-aligned. It's OK if the mappings don't exist.
// Optionally free the physical memory.
void
uvmunmap(pagetable_t pagetable, uint64 va, uint64 npages, int do_free)
{
  uint64 a;
  pte_t *pte;

  if ((va % PGSIZE) != 0)
    panic("uvmunmap: not aligned");

  for (a = va; a < va + npages * PGSIZE; a += PGSIZE) {
    if ((pte = walk(pagetable, a, 0)) == 0) // leaf page table entry allocated?
      continue;
    if (*pte & PTE_SWAP) {
      uint slot = PTE_SWAP_SLOT(*pte);
      if (do_free) {
        swap_page_remove(slot);
        swap_free(slot);
      }
      *pte = 0;
      continue;
    }
    if ((*pte & PTE_V) == 0) // has physical page been allocated?
      continue;
    uint64 pa = PTE2PA(*pte);

    if (do_free)
      kfree((void *)pa);
    else if (*pte & PTE_U)
      rmap_pin(pa);
    *pte = 0;
  }
}

// Allocate PTEs and physical memory to grow a process from oldsz to
// newsz, which need not be page aligned.  Returns new size or 0 on error.
uint64
uvmalloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz, int xperm)
{
  char *mem;
  pte_t *pte;
  uint64 a;

  if (newsz < oldsz)
    return oldsz;

  oldsz = PGROUNDUP(oldsz);
  acquiresleep(&vm_lock);
  for (a = oldsz; a < newsz; a += PGSIZE) {
    pte = walk_pt(pagetable, a, 1, 1);
    mem = pte ? user_kalloc(0) : 0;
    if (!mem)
      goto fail;
    memset(mem, 0, PGSIZE);
    if (mappages(pagetable, a, PGSIZE, (uint64)mem, PTE_R | PTE_U | xperm) !=
        0) {
      kfree(mem);
      goto fail;
    }
  }
  releasesleep(&vm_lock);
  return newsz;

fail:
  uvmunmap(pagetable, oldsz, (a - oldsz) / PGSIZE, 1);
  releasesleep(&vm_lock);
  return 0;
}

// Deallocate user pages to bring the process size from oldsz to
// newsz.  oldsz and newsz need not be page-aligned, nor does newsz
// need to be less than oldsz.  oldsz can be larger than the actual
// process size.  Returns the new process size.
uint64
uvmdealloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz)
{
  if (newsz >= oldsz)
    return oldsz;

  if (PGROUNDUP(newsz) < PGROUNDUP(oldsz)) {
    int npages = (PGROUNDUP(oldsz) - PGROUNDUP(newsz)) / PGSIZE;
    acquiresleep(&vm_lock);
    uvmunmap(pagetable, PGROUNDUP(newsz), npages, 1);
    releasesleep(&vm_lock);
  }

  return newsz;
}

// Recursively free page-table pages.
// All leaf mappings must already have been removed.
void
freewalk(pagetable_t pagetable)
{
  // there are 2^9 = 512 PTEs in a page table.
  for (int i = 0; i < 512; i++) {
    pte_t pte = pagetable[i];
    if ((pte & PTE_V) && (pte & (PTE_R | PTE_W | PTE_X)) == 0) {
      // this PTE points to a lower-level page table.
      uint64 child = PTE2PA(pte);
      freewalk((pagetable_t)child);
      pagetable[i] = 0;
    } else if (pte & PTE_V) {
      panic("freewalk: leaf");
    }
  }
  kfree((void *)pagetable);
}

// Free user memory pages,
// then free page-table pages.
void
uvmfree(pagetable_t pagetable, uint64 sz)
{
  if (sz > 0) {
    acquiresleep(&vm_lock);
    uvmunmap(pagetable, 0, PGROUNDUP(sz) / PGSIZE, 1);
    if (rmap_count_pt(pagetable) != 0)
      panic("uvmfree: rmap leak");
    releasesleep(&vm_lock);
  }

  freewalk(pagetable);
}

// Given a parent process's page table, copy
// its memory into a child's page table.
// Copies both the page table and the
// physical memory.
// returns 0 on success, -1 on failure.
// frees any allocated pages on failure.
int
uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)
{
  uint64 va;

  acquiresleep(&vm_lock);
  for (va = 0; va < sz; va += PGSIZE) {
    pte_t *src = walk(old, va, 0);
    if (!src || (*src & (PTE_V | PTE_SWAP)) == 0)
      continue;
    if (walk_pt(new, va, 1, 1) == 0)
      goto fail;

    // Allocating the child's page tables can have evicted the source.
    pte_t source = *src;
    int swapped = (source & PTE_SWAP) != 0;
    int pin = !swapped && (source & PTE_U);
    uint64 pa = PTE2PA(source);
    if (pin && rmap_temporarily_pin(pa, old, va) < 0)
      goto fail;

    char *mem = user_kalloc(0);
    if (mem) {
      if (swapped) {
        // Copy the slot directly without changing the parent's PTE.
        uint slot = PTE_SWAP_SLOT(source);
        if (!swap_page_matches(slot, old, va))
          panic("uvmcopy: swap owner");
        swap_in(slot, mem);
      } else {
        memmove(mem, (void *)pa, PGSIZE);
      }
    }
    if (pin)
      rmap_unpin(pa);
    if (!mem)
      goto fail;

    if (mappages(new, va, PGSIZE, (uint64)mem, PTE_FLAGS(source) & ~PTE_SWAP) !=
        0) {
      kfree(mem);
      goto fail;
    }
  }
  releasesleep(&vm_lock);
  return 0;

fail:
  uvmunmap(new, 0, va / PGSIZE, 1);
  releasesleep(&vm_lock);
  return -1;
}

// mark a PTE invalid for user access.
// used by exec for the user stack guard page.
void
uvmclear(pagetable_t pagetable, uint64 va)
{
  acquiresleep(&vm_lock);
  pte_t *pte = walk(pagetable, va, 0);
  if (!pte || !*pte)
    panic("uvmclear");
  if ((*pte & (PTE_V | PTE_U)) == (PTE_V | PTE_U))
    rmap_pin(PTE2PA(*pte));
  *pte &= ~PTE_U;
  releasesleep(&vm_lock);
}

// Return the reclaimed frame directly without putting it on the free list.
// Caller holds vm_lock, so the victim cannot re-enter user mode during I/O.
static char *
swap_evict_one(int restoring)
{
  uint64 pa, va;
  pagetable_t pagetable;

  if (rmap_reserve_victim(&pa, &pagetable, &va) < 0)
    return 0;
  pte_t *pte = walk(pagetable, va, 0);
  if (!pte || (*pte & (PTE_V | PTE_U)) != (PTE_V | PTE_U) || PTE2PA(*pte) != pa)
    panic("swap victim mapping");

  int slot = swap_alloc(restoring);
  if (slot < 0) {
    rmap_release_victim(pa);
    return 0;
  }
  if (swap_page_record(slot, pagetable, va) < 0)
    panic("swap victim slot");
  swap_out(slot, (void *)pa);
  *pte = PTE_MAKE_SWAP(slot, PTE_FLAGS(*pte));
  rmap_unregister(pa);
  rmap_mark_allocated(pa);
  return (char *)pa;
}

// Resolve a user page while holding vm_lock. A missing, non-executable
// page inside the process size may be allocated lazily.
static pte_t *
resolve_user_page(pagetable_t pagetable, uint64 sz, uint64 addr, int access,
                  int fault)
{
  if (addr >= MAXVA)
    return 0;
  uint64 va = PGROUNDDOWN(addr);
  pte_t *pte = walk(pagetable, va, 0);
  int permission = PTE_U | access;
  if (pte && (*pte & PTE_V))
    return !fault && (*pte & permission) == permission ? pte : 0;
  if (addr >= sz)
    return 0;

  if (pte && (*pte & PTE_SWAP)) {
    int flags = PTE_FLAGS(*pte) & (PTE_R | PTE_W | PTE_X | PTE_U);
    uint slot = PTE_SWAP_SLOT(*pte);
    if ((flags & permission) != permission ||
        !swap_page_matches(slot, pagetable, va))
      return 0;
    char *mem = user_kalloc(1);
    if (!mem)
      return 0;
    swap_in(slot, mem);
    *pte = PA2PTE(mem) | flags | PTE_V;
    if (rmap_register((uint64)mem, pagetable, va) < 0)
      panic("swap-in mapping");
    swap_page_remove(slot);
    swap_free(slot);
    swap_record_page_fault();
    return pte;
  }

  if (access == PTE_X)
    return 0;
  if (!pte)
    pte = walk_pt(pagetable, va, 1, 1);
  char *mem = pte ? user_kalloc(0) : 0;
  if (!mem)
    return 0;
  memset(mem, 0, PGSIZE);
  if (mappages(pagetable, va, PGSIZE, (uint64)mem, PTE_R | PTE_W | PTE_U) !=
      0) {
    kfree(mem);
    return 0;
  }
  return pte;
}

uint64
vmfault(pagetable_t pagetable, uint64 sz, uint64 va, int access)
{
  acquiresleep(&vm_lock);
  pte_t *pte = resolve_user_page(pagetable, sz, va, access, 1);
  uint64 pa = pte ? PTE2PA(*pte) : 0;
  releasesleep(&vm_lock);
  return pa;
}

// Page-in and pin before taking any spinlock that protects the I/O buffer.
uint64
uvmpin(pagetable_t pagetable, uint64 sz, uint64 addr, int access)
{
  acquiresleep(&vm_lock);
  pte_t *pte = resolve_user_page(pagetable, sz, addr, access, 0);
  uint64 pa = pte ? PTE2PA(*pte) : 0;
  if (pa && rmap_temporarily_pin(pa, pagetable, PGROUNDDOWN(addr)) < 0)
    pa = 0;
  releasesleep(&vm_lock);
  return pa;
}

void
uvmunpin(uint64 pa)
{
  rmap_unpin(pa);
}

int
copyout(pagetable_t pagetable, uint64 psz, uint64 dstva, char *src, uint64 len)
{
  while (len) {
    uint64 pa = uvmpin(pagetable, psz, dstva, PTE_W);
    if (!pa)
      return -1;
    uint64 offset = dstva % PGSIZE;
    uint64 n = PGSIZE - offset;
    if (n > len)
      n = len;
    memmove((void *)(pa + offset), src, n);
    uvmunpin(pa);
    len -= n;
    src += n;
    dstva += n;
  }
  return 0;
}

int
copyin(pagetable_t pagetable, uint64 psz, char *dst, uint64 srcva, uint64 len)
{
  while (len) {
    uint64 pa = uvmpin(pagetable, psz, srcva, PTE_R);
    if (!pa)
      return -1;
    uint64 offset = srcva % PGSIZE;
    uint64 n = PGSIZE - offset;
    if (n > len)
      n = len;
    memmove(dst, (void *)(pa + offset), n);
    uvmunpin(pa);
    len -= n;
    dst += n;
    srcva += n;
  }
  return 0;
}

int
copyinstr(pagetable_t pagetable, uint64 psz, char *dst, uint64 srcva,
          uint64 max)
{
  while (max) {
    uint64 pa = uvmpin(pagetable, psz, srcva, PTE_R);
    if (!pa)
      return -1;
    uint64 offset = srcva % PGSIZE;
    const char *src = (const char *)(pa + offset);
    uint64 n = PGSIZE - offset;
    if (n > max)
      n = max;

    for (uint64 i = 0; i < n; i++) {
      *dst++ = src[i];
      if (src[i] == 0) {
        uvmunpin(pa);
        return 0;
      }
    }
    uvmunpin(pa);
    max -= n;
    srcva += n;
  }
  return -1;
}
