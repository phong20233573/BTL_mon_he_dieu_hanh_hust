#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "riscv.h"
#include "defs.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "proc.h"
#include "swap.h"

pagetable_t kernel_pagetable;
extern char etext[];
extern char trampoline[];

#define NFRAMES ((PHYSTOP - KERNBASE) / PGSIZE)
// QEMU's timebase runs at 10 MHz. Sample about once per timer interval.
#define LRU_SAMPLE_PERIOD 1000000

// A resident user frame leads back to its owning page table and virtual page.
struct rmap_entry {
  pagetable_t pagetable;
  uint64 va;
  uint pins;
  struct rmap_entry *next;
  struct rmap_entry *prev;
  struct rmap_entry *lru_next;
  struct rmap_entry *lru_prev;
};

static struct rmap_entry frames[NFRAMES];
static struct rmap_entry resident = {.next = &resident, .prev = &resident};
static struct rmap_entry lru = {.lru_next = &lru, .lru_prev = &lru};
static struct rmap_entry *clock_hand = &resident;
static uint64 lru_last_sample;
static struct sleeplock vm_lock;
static pagetable_t active_user[NCPU];

static pte_t *walk(pagetable_t, uint64, int, int);

static int
user_pagetable_active(pagetable_t pagetable)
{
  for (int cpu = 0; cpu < NCPU; cpu++)
    if (__atomic_load_n(&active_user[cpu], __ATOMIC_ACQUIRE) == pagetable)
      return 1;
  return 0;
}

// Keep recency independent of the FIFO order and Clock cursor.
static void
lru_touch(struct rmap_entry *frame)
{
  if (frame->lru_next == &lru)
    return;
  if (frame->lru_next) {
    frame->lru_prev->lru_next = frame->lru_next;
    frame->lru_next->lru_prev = frame->lru_prev;
  }
  frame->lru_prev = lru.lru_prev;
  frame->lru_next = &lru;
  lru.lru_prev->lru_next = frame;
  lru.lru_prev = frame;
}

// Caller holds vm_lock. Only clear PTE_A after the owner has left user mode
// and flushed its user TLB. Within one sample, visits are in FIFO order.
static void
lru_sample(void)
{
  uint64 now = r_time();
  if (now - lru_last_sample < LRU_SAMPLE_PERIOD)
    return;
  lru_last_sample = now;

  for (struct rmap_entry *f = resident.next; f != &resident; f = f->next) {
    if (user_pagetable_active(f->pagetable))
      continue;
    pte_t *pte = walk(f->pagetable, f->va, 0, 0);
    if (*pte & PTE_A) {
      *pte &= ~PTE_A;
      lru_touch(f);
    }
  }
}

static struct rmap_entry *
rmap_for(uint64 pa)
{
  return &frames[(pa - KERNBASE) / PGSIZE];
}

static void
rmap_add(uint64 pa, pagetable_t pagetable, uint64 va)
{
  struct rmap_entry *frame = rmap_for(pa);
  if (frame->pagetable)
    panic("rmap_add");
  frame->pagetable = pagetable;
  frame->va = va;
  frame->prev = resident.prev;
  frame->next = &resident;
  resident.prev->next = frame;
  resident.prev = frame;
  lru_touch(frame);
}

static void
rmap_remove(uint64 pa)
{
  struct rmap_entry *frame = rmap_for(pa);
  if (!frame->pagetable || frame->pins)
    panic("rmap_remove");
  if (clock_hand == frame)
    clock_hand = frame->next;
  frame->prev->next = frame->next;
  frame->next->prev = frame->prev;
  frame->lru_prev->lru_next = frame->lru_next;
  frame->lru_next->lru_prev = frame->lru_prev;
  *frame = (struct rmap_entry){0};
}

// Caller holds vm_lock, which also serializes victim selection.
static struct rmap_entry *
rmap_temporarily_pin(uint64 pa, pagetable_t pagetable, uint64 va)
{
  struct rmap_entry *frame = rmap_for(pa);
  if (frame->pagetable != pagetable || frame->va != va)
    panic("rmap pin mapping");
  frame->pins++;
  if (swap_get_policy() == POLICY_LRU)
    lru_touch(frame);
  return frame;
}

// The trampoline has already switched away from the user page table and
// flushed its TLB before usertrap calls this function.
void
vm_user_leave(void)
{
  __atomic_store_n(&active_user[cpuid()], 0, __ATOMIC_RELEASE);
}

// Called with interrupts off, before installing the user trap vector.
void
vm_user_enter(pagetable_t pagetable)
{
  acquiresleep(&vm_lock);
  if (swap_get_policy() == POLICY_LRU)
    lru_sample();
  __atomic_store_n(&active_user[cpuid()], pagetable, __ATOMIC_RELEASE);
  releasesleep(&vm_lock);
}

void
vm_swap_policy(int policy)
{
  acquiresleep(&vm_lock);
  if (policy == POLICY_LRU && swap_get_policy() != POLICY_LRU) {
    // Start from load order when there is no recency history for this policy.
    for (struct rmap_entry *f = resident.next; f != &resident; f = f->next) {
      lru_touch(f);
      if (!user_pagetable_active(f->pagetable))
        *walk(f->pagetable, f->va, 0, 0) &= ~PTE_A;
    }
    lru_last_sample = r_time();
  }
  clock_hand = resident.next;
  myproc()->swap_region_faults = 0;
  swap_set_policy(policy);
  releasesleep(&vm_lock);
}

static int
evictable(struct rmap_entry *frame, struct proc *scope)
{
  if (scope && (frame->pagetable != scope->pagetable ||
                frame->va < scope->swap_limit_start ||
                frame->va >= scope->swap_limit_end))
    return 0;
  return !frame->pins && !user_pagetable_active(frame->pagetable);
}

static struct rmap_entry *
choose_victim(struct proc *scope)
{
  int policy = swap_get_policy();
  if (policy == POLICY_FIFO) {
    for (struct rmap_entry *f = resident.next; f != &resident; f = f->next)
      if (evictable(f, scope))
        return f;
    return 0;
  }

  if (policy == POLICY_LRU) {
    lru_sample();
    for (struct rmap_entry *f = lru.lru_next; f != &lru; f = f->lru_next)
      if (evictable(f, scope))
        return f;
    return 0;
  }

  // A complete first pass can give each eligible frame a second chance.
  if (clock_hand == &resident)
    clock_hand = resident.next;
  struct rmap_entry *start = clock_hand;
  if (start == &resident)
    return 0;
  for (int pass = 0; pass < 2; pass++) {
    do {
      struct rmap_entry *f = clock_hand;
      clock_hand = f->next == &resident ? resident.next : f->next;
      if (!evictable(f, scope))
        continue;
      pte_t *pte = walk(f->pagetable, f->va, 0, 0);
      if ((*pte & PTE_A) == 0)
        return f;
      // The owner is outside user mode, with no live user TLB entries.
      *pte &= ~PTE_A;
    } while (clock_hand != start);
  }
  return 0;
}

// Caller holds vm_lock. Return the reclaimed frame directly so a competing
// kernel allocation cannot take it between eviction and reuse.
static void *
evict_page(int swapin, struct proc *scope)
{
  int slot = swap_alloc(swapin);
  if (slot < 0)
    return 0;
  struct rmap_entry *f = choose_victim(scope);
  if (!f) {
    swap_free(slot);
    return 0;
  }

  uint64 pa = KERNBASE + (uint64)(f - frames) * PGSIZE;
  pte_t *pte = walk(f->pagetable, f->va, 0, 0);
  if (pte == 0 || (*pte & (PTE_V | PTE_U)) != (PTE_V | PTE_U) ||
      PTE2PA(*pte) != pa)
    panic("swap victim");
  swap_out(slot, (void *)pa);
  *pte = PTE_MAKE_SWAP(slot, PTE_FLAGS(*pte));
  rmap_remove(pa);
  return (void *)pa;
}

static void *
user_kalloc(int swapin)
{
  void *mem = kalloc_user();
  return mem ? mem : evict_page(swapin, 0);
}

// Monitor a heap range, with an optional resident limit for a small lazy
// range. Code and stack accesses are excluded from its fault count.
int
vm_swap_limit(uint64 base, int pages, int frames)
{
  struct proc *p = myproc();
  if (pages == 0 && frames == 0 && base == 0) {
    p->swap_limit_end = 0;
    p->swap_limit_frames = 0;
    p->swap_region_faults = 0;
    return 0;
  }

  if (base % PGSIZE || base >= p->sz || pages <= 0 || frames < 0 ||
      pages < frames || (frames && pages > 1024) ||
      (uint64)pages > (p->sz - base) / PGSIZE)
    return -1;

  uint64 end = base + (uint64)pages * PGSIZE;
  acquiresleep(&vm_lock);
  for (uint64 va = base; frames && va < end; va += PGSIZE) {
    pte_t *pte = walk(p->pagetable, va, 0, 0);
    if (pte && *pte) {
      releasesleep(&vm_lock);
      return -1;
    }
  }
  p->swap_limit_start = base;
  p->swap_limit_end = end;
  p->swap_limit_frames = frames;
  p->swap_region_faults = 0;
  releasesleep(&vm_lock);
  return 0;
}

static void *
alloc_user_frame(pagetable_t pagetable, uint64 va, int swapin)
{
  struct proc *p = myproc();
  if (p->swap_limit_frames && pagetable == p->pagetable &&
      va >= p->swap_limit_start && va < p->swap_limit_end) {
    int resident_pages = 0;
    for (uint64 a = p->swap_limit_start; a < p->swap_limit_end; a += PGSIZE) {
      pte_t *pte = walk(pagetable, a, 0, 0);
      if (pte && (*pte & PTE_V))
        resident_pages++;
    }
    if (resident_pages >= p->swap_limit_frames)
      return evict_page(swapin, p);
  }
  return user_kalloc(swapin);
}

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

// Walk Sv39. User page-table growth may reclaim memory under vm_lock.
static pte_t *
walk(pagetable_t pagetable, uint64 va, int alloc, int user)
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
      pagetable = user ? user_kalloc(0) : kalloc();
      if (pagetable == 0)
        return 0;
      memset(pagetable, 0, PGSIZE);
      *pte = PA2PTE(pagetable) | PTE_V;
    }
  }
  return &pagetable[PX(0, va)];
}

// Installs mappings for the kernel, the trampoline and the trapframe.
int
mappages(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, int perm)
{
  if (va % PGSIZE || size % PGSIZE || size == 0)
    panic("mappages: alignment");

  for (uint64 a = va; a - va < size; a += PGSIZE, pa += PGSIZE) {
    pte_t *pte = walk(pagetable, a, 1, 0);
    if (pte == 0)
      return -1;
    if (*pte)
      panic("mappages: remap");
    *pte = PA2PTE(pa) | perm | PTE_V;
  }
  return 0;
}

pagetable_t
uvmcreate(void)
{
  pagetable_t pagetable = kalloc();
  if (pagetable)
    memset(pagetable, 0, PGSIZE);
  return pagetable;
}

static void
map_user_page(pagetable_t pagetable, uint64 va, pte_t *pte, uint64 pa,
              int flags)
{
  *pte = PA2PTE(pa) | flags | PTE_V;
  if (flags & PTE_U)
    rmap_add(pa, pagetable, va);
}

// Also used for private, non-user trampoline and trapframe mappings.
void
uvmunmap(pagetable_t pagetable, uint64 va, uint64 npages, int do_free)
{
  if (va % PGSIZE)
    panic("uvmunmap: alignment");

  for (uint64 a = va; a - va < npages * PGSIZE; a += PGSIZE) {
    pte_t *pte = walk(pagetable, a, 0, 0);
    if (!pte || !*pte)
      continue;
    if (*pte & PTE_SWAP) {
      swap_free(PTE_SWAP_SLOT(*pte));
    } else if (do_free && (*pte & PTE_V)) {
      uint64 pa = PTE2PA(*pte);
      if (*pte & PTE_U)
        rmap_remove(pa);
      kfree((void *)pa);
    }
    *pte = 0;
  }
}

uint64
uvmalloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz, int xperm)
{
  if (newsz <= oldsz)
    return oldsz;

  uint64 start = PGROUNDUP(oldsz);
  acquiresleep(&vm_lock);
  for (uint64 a = start; a < newsz; a += PGSIZE) {
    pte_t *pte = walk(pagetable, a, 1, 1);
    void *mem = pte ? alloc_user_frame(pagetable, a, 0) : 0;
    if (!mem) {
      uvmunmap(pagetable, start, (a - start) / PGSIZE, 1);
      releasesleep(&vm_lock);
      return 0;
    }
    memset(mem, 0, PGSIZE);
    map_user_page(pagetable, a, pte, (uint64)mem, PTE_R | PTE_U | xperm);
  }
  releasesleep(&vm_lock);
  return newsz;
}

uint64
uvmdealloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz)
{
  if (newsz >= oldsz)
    return oldsz;

  uint64 start = PGROUNDUP(newsz);
  uint64 end = PGROUNDUP(oldsz);
  if (start < end) {
    acquiresleep(&vm_lock);
    uvmunmap(pagetable, start, (end - start) / PGSIZE, 1);
    releasesleep(&vm_lock);
  }
  return newsz;
}

static void
freewalk(pagetable_t pagetable)
{
  for (int i = 0; i < 512; i++) {
    pte_t pte = pagetable[i];
    if ((pte & PTE_V) && (pte & (PTE_R | PTE_W | PTE_X)) == 0) {
      freewalk((pagetable_t)PTE2PA(pte));
    } else if (pte) {
      panic("freewalk: leaf");
    }
  }
  kfree(pagetable);
}

void
uvmfree(pagetable_t pagetable, uint64 sz)
{
  if (sz) {
    acquiresleep(&vm_lock);
    uvmunmap(pagetable, 0, PGROUNDUP(sz) / PGSIZE, 1);
    releasesleep(&vm_lock);
  }
  freewalk(pagetable);
}

int
uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)
{
  uint64 va;
  acquiresleep(&vm_lock);
  for (va = 0; va < sz; va += PGSIZE) {
    pte_t *src = walk(old, va, 0, 0);
    if (!src || !*src)
      continue;
    pte_t *dst = walk(new, va, 1, 1);
    if (!dst)
      goto fail;
    // Reclaim may have swapped out the source. Pin a resident source across
    // destination allocation, or copy a swapped source directly from disk.
    pte_t source = *src;
    struct rmap_entry *pin = 0;
    if ((source & (PTE_V | PTE_U)) == (PTE_V | PTE_U)) {
      pin = rmap_temporarily_pin(PTE2PA(source), old, va);
    }
    void *mem = user_kalloc(0);
    if (pin)
      pin->pins--;
    if (!mem)
      goto fail;
    if (source & PTE_SWAP)
      swap_in(PTE_SWAP_SLOT(source), mem);
    else
      memmove(mem, (void *)PTE2PA(source), PGSIZE);
    map_user_page(new, va, dst, (uint64)mem, PTE_FLAGS(source) & ~PTE_SWAP);
  }
  releasesleep(&vm_lock);
  return 0;

fail:
  uvmunmap(new, 0, va / PGSIZE, 1);
  releasesleep(&vm_lock);
  return -1;
}

void
uvmclear(pagetable_t pagetable, uint64 va)
{
  acquiresleep(&vm_lock);
  pte_t *pte = walk(pagetable, va, 0, 0);
  if (!pte || !*pte)
    panic("uvmclear");
  if ((*pte & (PTE_V | PTE_U)) == (PTE_V | PTE_U))
    rmap_remove(PTE2PA(*pte));
  *pte &= ~PTE_U;
  releasesleep(&vm_lock);
}

// Resolve a user access. Only a missing page within the process size can be
// allocated lazily. A swapped PTE retains the original access permissions.
static pte_t *
user_pte(pagetable_t pagetable, uint64 sz, uint64 addr, int access, int fault)
{
  if (addr >= MAXVA)
    return 0;
  uint64 va = PGROUNDDOWN(addr);
  pte_t *pte = walk(pagetable, va, 0, 0);
  if (pte && (*pte & PTE_V))
    return !fault && (*pte & (PTE_U | access)) == (PTE_U | access) ? pte : 0;
  if (addr >= sz)
    return 0;

  if (pte && (*pte & PTE_SWAP)) {
    int flags = PTE_FLAGS(*pte) & (PTE_R | PTE_W | PTE_X | PTE_U);
    if ((flags & (PTE_U | access)) != (PTE_U | access))
      return 0;
    uint slot = PTE_SWAP_SLOT(*pte);
    void *mem = alloc_user_frame(pagetable, va, 1);
    if (!mem)
      return 0;
    swap_in(slot, mem);
    map_user_page(pagetable, va, pte, (uint64)mem, flags);
    swap_free(slot);
    swap_record_page_fault();
    struct proc *p = myproc();
    if (pagetable == p->pagetable && va >= p->swap_limit_start &&
        va < p->swap_limit_end)
      p->swap_region_faults++;
    return pte;
  }

  // Lazy heap pages are readable and writable.
  if (access & PTE_X)
    return 0;
  if (!pte)
    pte = walk(pagetable, va, 1, 1);
  void *mem = pte ? alloc_user_frame(pagetable, va, 0) : 0;
  if (!mem)
    return 0;
  memset(mem, 0, PGSIZE);
  map_user_page(pagetable, va, pte, (uint64)mem, PTE_U | PTE_R | PTE_W);
  return pte;
}

uint64
vmfault(pagetable_t pagetable, uint64 sz, uint64 va, int access)
{
  acquiresleep(&vm_lock);
  pte_t *pte = user_pte(pagetable, sz, va, access, 1);
  uint64 pa = pte ? PTE2PA(*pte) : 0;
  releasesleep(&vm_lock);
  return pa;
}

// Pin across a kernel operation that needs a direct pointer, such as pipe I/O
// under a spinlock or loading an ELF segment from the filesystem.
uint64
uvmpin(pagetable_t pagetable, uint64 sz, uint64 addr, int access)
{
  uint64 pa = 0;
  acquiresleep(&vm_lock);
  pte_t *pte = user_pte(pagetable, sz, addr, access, 0);
  if (pte) {
    if (swap_get_policy() != POLICY_LRU)
      *pte |= PTE_A;
    pa = PTE2PA(*pte);
    rmap_temporarily_pin(pa, pagetable, PGROUNDDOWN(addr));
  }
  releasesleep(&vm_lock);
  return pa;
}

void
uvmunpin(uint64 pa)
{
  acquiresleep(&vm_lock);
  struct rmap_entry *frame = rmap_for(pa);
  if (!frame->pins)
    panic("uvmunpin");
  frame->pins--;
  releasesleep(&vm_lock);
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
