#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "proc.h"
#include "vm.h"
#include "swap.h"
uint64
sys_exit(void)
{
  int n;
  argint(0, &n);
  kexit(n);
  return 0; // not reached
}

uint64
sys_getpid(void)
{
  return myproc()->pid;
}

uint64
sys_fork(void)
{
  return kfork();
}

uint64
sys_wait(void)
{
  uint64 p;
  argaddr(0, &p);
  return kwait(p);
}

uint64
sys_sbrk(void)
{
  uint64 addr;
  int t;
  int n;

  argint(0, &n);
  argint(1, &t);
  addr = myproc()->sz;

  if (t == SBRK_EAGER || n < 0) {
    if (growproc(n) < 0) {
      return -1;
    }
  } else {
    // Lazily allocate memory for this process: increase its memory
    // size but don't allocate memory. If the processes uses the
    // memory, vmfault() will allocate it.
    if (addr + n < addr)
      return -1;
    if (addr + n > TRAPFRAME)
      return -1;
    myproc()->sz += n;
  }
  return addr;
}

uint64
sys_pause(void)
{
  int n;
  uint ticks0;

  argint(0, &n);
  if (n < 0)
    n = 0;
  acquire(&tickslock);
  ticks0 = ticks;
  while (ticks - ticks0 < n) {
    if (killed(myproc())) {
      release(&tickslock);
      return -1;
    }
    sleep_prepare(&ticks);
    release(&tickslock);
    sleep();
    acquire(&tickslock);
  }
  release(&tickslock);
  return 0;
}

uint64
sys_kill(void)
{
  int pid;

  argint(0, &pid);
  return kkill(pid);
}

// return how many clock tick interrupts have occurred
// since start.
uint64
sys_uptime(void)
{
  uint xticks;

  acquire(&tickslock);
  xticks = ticks;
  release(&tickslock);
  return xticks;
}
uint64
sys_swap_policy(void)
{
  int policy;
  argint(0, &policy);

  if (policy != POLICY_FIFO && policy != POLICY_CLOCK && policy != POLICY_LRU)
    return -1;

  vm_swap_policy(policy);
  return 0;
}

uint64
sys_swap_stats(void)
{
  uint64 user_addr;
  struct proc *p = myproc();
  struct swap_stat stat = {0};

  argaddr(0, &user_addr);

  if (user_addr == 0)
    return -1;

  swap_get_stats(&stat);
  stat.free_pages = kfreepages();
  stat.region_page_faults = p->swap_region_faults;

  if (copyout(p->pagetable, p->sz, user_addr, (char *)&stat, sizeof(stat)) < 0)
    return -1;

  return 0;
}

uint64
sys_swap_limit(void)
{
  uint64 base;
  int pages, frames;
  argaddr(0, &base);
  argint(1, &pages);
  argint(2, &frames);
  return vm_swap_limit(base, pages, frames);
}
