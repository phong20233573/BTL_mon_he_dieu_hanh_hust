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

// Set the page replacement policy.
uint64
sys_swap_policy(void)
{
  int policy;

  argint(0, &policy);

  // Kiểm tra miền giá trị hợp lệ:
  // 0: FIFO, 1: CLOCK, 2: AGING_LRU, 3: WORKSET
  if (policy < POLICY_FIFO || policy > POLICY_WORKSET)
    return -1;

  return swap_set_policy(policy);
}

// Return actual Swap statistics to user space.
uint64
sys_swap_stats(void)
{
  uint64 user_addr;
  struct proc *p = myproc();
  struct swap_stat stats;

  argaddr(0, &user_addr);

  // Reject NULL pointer.
  if (user_addr == 0)
    return -1;

  // Get real Swap statistics.
  swap_get_stats(&stats);

  // Copy statistics from Kernel to User space.
  if (copyout(p->pagetable, p->sz, user_addr, (char *)&stats, sizeof(stats)) <
      0)
    return -1;

  return 0;
}

uint64
sys_swap_dump(void)
{
  swap_dump_owners();
  return 0;
}

uint64
sys_swap_fault_inject(void)
{
  int write;
  int count;

  argint(0, &write);
  argint(1, &count);
  if ((write != 0 && write != 1) || count < 0)
    return -1;

  swap_inject_fault(write, (uint)count);
  return 0;
}
