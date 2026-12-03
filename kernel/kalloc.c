// Physical page allocator for user pages and kernel memory.
#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

// Leave pages available for kernel allocations that cannot wait for swap I/O.
#define KERNEL_RESERVE 32

extern char end[];

struct run {
  struct run *next;
};

static struct {
  struct spinlock lock;
  struct run *freelist;
  uint freepages;
} kmem;

void
kinit(void)
{
  initlock(&kmem.lock, "kmem");
  for (char *p = (char *)PGROUNDUP((uint64)end); p + PGSIZE <= (char *)PHYSTOP;
       p += PGSIZE)
    kfree(p);
}

void
kfree(void *pa)
{
  if ((uint64)pa % PGSIZE || (char *)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  memset(pa, 1, PGSIZE);
  struct run *r = pa;
  acquire(&kmem.lock);
  r->next = kmem.freelist;
  kmem.freelist = r;
  kmem.freepages++;
  release(&kmem.lock);
}

static void *
allocpage(uint reserve)
{
  struct run *r = 0;
  acquire(&kmem.lock);
  if (kmem.freepages > reserve) {
    r = kmem.freelist;
    kmem.freelist = r->next;
    kmem.freepages--;
  }
  release(&kmem.lock);
  if (r)
    memset(r, 5, PGSIZE);
  return r;
}

void *
kalloc(void)
{
  return allocpage(0);
}

void *
kalloc_user(void)
{
  return allocpage(KERNEL_RESERVE);
}

uint
kfreepages(void)
{
  acquire(&kmem.lock);
  uint freepages = kmem.freepages;
  release(&kmem.lock);
  return freepages;
}
