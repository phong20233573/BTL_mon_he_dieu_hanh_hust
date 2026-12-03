#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"

#define PIPESIZE 512

struct pipe {
  struct spinlock lock;
  char data[PIPESIZE];
  uint nread;    // number of bytes read
  uint nwrite;   // number of bytes written
  int readopen;  // read fd is still open
  int writeopen; // write fd is still open
};

int
pipealloc(struct file **f0, struct file **f1)
{
  struct pipe *pi;

  pi = 0;
  *f0 = *f1 = 0;
  if ((*f0 = filealloc()) == 0 || (*f1 = filealloc()) == 0)
    goto bad;
  if ((pi = (struct pipe *)kalloc()) == 0)
    goto bad;
  pi->readopen = 1;
  pi->writeopen = 1;
  pi->nwrite = 0;
  pi->nread = 0;
  initlock(&pi->lock, "pipe");
  (*f0)->type = FD_PIPE;
  (*f0)->readable = 1;
  (*f0)->writable = 0;
  (*f0)->pipe = pi;
  (*f1)->type = FD_PIPE;
  (*f1)->readable = 0;
  (*f1)->writable = 1;
  (*f1)->pipe = pi;
  return 0;

bad:
  if (pi)
    kfree((char *)pi);
  if (*f0)
    fileclose(*f0);
  if (*f1)
    fileclose(*f1);
  return -1;
}

void
pipeclose(struct pipe *pi, int writable)
{
  acquire(&pi->lock);
  if (writable) {
    pi->writeopen = 0;
    wakeup(&pi->nread);
  } else {
    pi->readopen = 0;
    wakeup(&pi->nwrite);
  }
  if (pi->readopen == 0 && pi->writeopen == 0) {
    release(&pi->lock);
    kfree((char *)pi);
  } else
    release(&pi->lock);
}

int
pipewrite(struct pipe *pi, uint64 addr, int n)
{
  int i = 0;
  uint64 pa = 0, pinned_va = 0;
  struct proc *pr = myproc();

  acquire(&pi->lock);
  while (i < n) {
    if (pi->readopen == 0 || killed(pr)) {
      i = -1;
      break;
    }
    if (pi->nwrite == pi->nread + PIPESIZE) { //DOC: pipewrite-full
      wakeup(&pi->nread);
      sleep_prepare(&pi->nwrite);
      release(&pi->lock);
      sleep();
      acquire(&pi->lock);
      continue;
    }

    // Resolve and pin a new page outside the pipe spinlock.
    uint64 va = addr + i;
    if (!pa || PGROUNDDOWN(va) != pinned_va) {
      release(&pi->lock);
      if (pa)
        uvmunpin(pa);
      pa = uvmpin(pr->pagetable, pr->sz, va, PTE_R);
      pinned_va = PGROUNDDOWN(va);
      acquire(&pi->lock);
      if (!pa) {
        if (i == 0)
          i = -1;
        break;
      }
      if (!pi->readopen || killed(pr)) {
        i = -1;
        break;
      }
      if (pi->nwrite == pi->nread + PIPESIZE)
        continue;
    }

    do {
      pi->data[pi->nwrite++ % PIPESIZE] = *(char *)(pa + (addr + i) % PGSIZE);
      i++;
    } while (i < n && (addr + i) % PGSIZE && pi->nwrite - pi->nread < PIPESIZE);
  }
  wakeup(&pi->nread);
  release(&pi->lock);
  if (pa)
    uvmunpin(pa);
  return i;
}

int
piperead(struct pipe *pi, uint64 addr, int n)
{
  int i = 0;
  uint64 pa = 0, pinned_va = 0;
  struct proc *pr = myproc();

  acquire(&pi->lock);
  while (i < n) {
    while (pi->nread == pi->nwrite && pi->writeopen && i == 0) {
      if (killed(pr)) {
        i = -1;
        goto done;
      }
      sleep_prepare(&pi->nread); //DOC: piperead-sleep
      release(&pi->lock);
      sleep();
      acquire(&pi->lock);
    }
    if (pi->nread == pi->nwrite)
      break;

    uint64 va = addr + i;
    if (!pa || PGROUNDDOWN(va) != pinned_va) {
      release(&pi->lock);
      if (pa)
        uvmunpin(pa);
      pa = uvmpin(pr->pagetable, pr->sz, va, PTE_W);
      pinned_va = PGROUNDDOWN(va);
      acquire(&pi->lock);
      if (!pa) {
        if (i == 0)
          i = -1;
        break;
      }
      if (pi->nread == pi->nwrite)
        continue;
    }

    do {
      *(char *)(pa + (addr + i) % PGSIZE) = pi->data[pi->nread++ % PIPESIZE];
      i++;
    } while (i < n && (addr + i) % PGSIZE && pi->nread != pi->nwrite);
  }

done:
  wakeup(&pi->nwrite);
  release(&pi->lock);
  if (pa)
    uvmunpin(pa);
  return i;
}
