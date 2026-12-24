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
  //vì hàm xử lý là void nên ta cần truyền đối số.argint() là hàm lấy đối số từ user từ thanh ghi trapframe
  argint(0, &n);// Lấy đối số đầu tiên của hệ thống gọi sbrk, là số byte mà tiến trình muốn tăng hoặc giảm bộ nhớ của nó. Giá trị này được lưu trong biến n.
  argint(1, &t);// Lấy đối số thứ hai của hệ thống gọi sbrk, là kiểu cấp phát bộ nhớ. Giá trị này được lưu trong biến t. Nếu t là SBRK_EAGER, bộ nhớ sẽ được cấp phát ngay lập tức; nếu t là SBRK_LAZY, bộ nhớ sẽ được cấp phát khi cần thiết.
  addr = myproc()->sz;//

  if (t == SBRK_EAGER || n < 0) {
    if (growproc(n) < 0) {
      return -1;//không xin được bộ nhớ, bị trả về -1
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
  return addr;// trả về địa chỉ cũ, tức điểm bắt đầu của vùng bộ nhớ mới được cấp phát. Nếu cấp phát thất bại, trả về -1. Điều này nhằm cho phép tiến trình biết được địa chỉ bắt đầu của vùng bộ nhớ mới được cấp phát.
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
