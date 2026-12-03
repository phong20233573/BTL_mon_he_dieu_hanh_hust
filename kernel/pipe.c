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

// A pipe chunk is at most PIPESIZE bytes, spanning at most two pages.
// These frames are never pinned while a process waits for pipe capacity.
struct pipebuf {
  uint64 pa[2];
  uint offset;
  int size;
};

static struct pipebuf
pin_pipebuf(struct proc *p, uint64 addr, int size, int access)
{
  struct pipebuf buf = {.offset = addr % PGSIZE};
  buf.pa[0] = uvmpin(p->pagetable, p->sz, addr, access);
  if (!buf.pa[0])
    return buf;
  buf.size = size;
  int first = PGSIZE - buf.offset;
  if (size > first) {
    buf.pa[1] = uvmpin(p->pagetable, p->sz, addr + first, access);
    if (!buf.pa[1])
      buf.size = first;
  }
  return buf;
}

static void
unpin_pipebuf(struct pipebuf *buf)
{
  for (int i = 0; i < 2; i++)
    if (buf->pa[i])
      uvmunpin(buf->pa[i]);
}

static char *
pipebuf_byte(struct pipebuf *buf, uint i)
{
  uint offset = buf->offset + i;
  return (char *)(buf->pa[offset / PGSIZE] + offset % PGSIZE);
}

int
pipewrite(struct pipe *pi, uint64 addr, int n)
{
  struct proc *p = myproc();
  int written = 0;

  while (written < n) {
    acquire(&pi->lock);
    while (pi->nwrite - pi->nread == PIPESIZE && pi->readopen && !killed(p)) {
      wakeup(&pi->nread);
      sleep_prepare(&pi->nwrite);
      release(&pi->lock);
      sleep();
      acquire(&pi->lock);
    }
    if (!pi->readopen || killed(p)) {
      release(&pi->lock);
      return -1;
    }
    int available = PIPESIZE - (pi->nwrite - pi->nread);
    int want = n - written < available ? n - written : available;
    release(&pi->lock);

    struct pipebuf buf = pin_pipebuf(p, addr + written, want, PTE_R);
    if (!buf.size)
      return written ? written : -1;

    acquire(&pi->lock);
    // The reader or another writer may have changed the ring during page-in.
    if (!pi->readopen || killed(p)) {
      release(&pi->lock);
      unpin_pipebuf(&buf);
      return -1;
    }
    available = PIPESIZE - (pi->nwrite - pi->nread);
    int count = buf.size < available ? buf.size : available;
    for (int i = 0; i < count; i++)
      pi->data[pi->nwrite++ % PIPESIZE] = *pipebuf_byte(&buf, i);
    if (count)
      wakeup(&pi->nread);
    release(&pi->lock);
    unpin_pipebuf(&buf);
    written += count;
  }
  return written;
}

int
piperead(struct pipe *pi, uint64 addr, int n)
{
  struct proc *p = myproc();
  if (n <= 0)
    return 0;

  for (;;) {
    acquire(&pi->lock);
    while (pi->nread == pi->nwrite && pi->writeopen) {
      if (killed(p)) {
        release(&pi->lock);
        return -1;
      }
      sleep_prepare(&pi->nread);
      release(&pi->lock);
      sleep();
      acquire(&pi->lock);
    }
    int available = pi->nwrite - pi->nread;
    release(&pi->lock);
    if (!available)
      return 0;

    struct pipebuf buf =
      pin_pipebuf(p, addr, n < available ? n : available, PTE_W);
    if (!buf.size)
      return -1;

    acquire(&pi->lock);
    // Consume only bytes that are still queued after resolving the buffer.
    available = pi->nwrite - pi->nread;
    int count = buf.size < available ? buf.size : available;
    for (int i = 0; i < count; i++)
      *pipebuf_byte(&buf, i) = pi->data[pi->nread++ % PIPESIZE];
    if (count)
      wakeup(&pi->nwrite);
    release(&pi->lock);
    unpin_pipebuf(&buf);
    if (count)
      return count;
  }
}
