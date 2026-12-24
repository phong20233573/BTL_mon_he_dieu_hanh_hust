// Physical page allocator for user pages and kernel memory.
#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

// Leave pages available for kernel allocations that cannot wait for swap I/O.
#define KERNEL_RESERVE 32// Số lượng trang vật lý được giữ lại cho các cấp phát bộ nhớ của kernel, đảm bảo rằng kernel luôn có đủ bộ nhớ để hoạt động ngay cả khi hệ thống đang sử dụng swap.
// đây cũng là giới hạn số lượng frame ram trong tiến trình, nhằm test nhanh cơ chế swap. Nếu tiến trình vượt quá giới hạn này, sẽ chọn một frame để swap ra ổ đĩa.
extern char end[];

struct run {
  struct run *next; //Đại diện cho một trang bộ nhớ vật lý (4KB) đang rảnh rỗi.
};

static struct {
  struct spinlock lock;//Khi hệ điều hành chạy đa nhân (ví dụ CPUS=3), nhiều CPU có thể gọi kalloc() hoặc kfree() cùng lúc; khóa này đảm bảo tại một thời điểm chỉ có 1 CPU được sửa đổi danh sách,
  struct run *freelist;//Danh sách liên kết các trang rảnh rỗi. Mỗi nút trong danh sách là một struct run, chứa con trỏ đến trang rảnh rỗi tiếp theo.
  uint freepages;
} kmem; //Đại diện cho bộ nhớ vật lý được quản lý bởi bộ cấp phát trang vật lý. Nó bao gồm một khóa spinlock để đồng bộ hóa truy cập, một danh sách liên kết các trang rảnh rỗi và số lượng trang rảnh rỗi hiện tại.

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
