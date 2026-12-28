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

// A resident user frame leads back to its owning page table and virtual page.
struct rmap_entry {
  pagetable_t pagetable;
  uint64 va;
  uint pins;// dùng để đếm số lượng lần trang vật lý được "pin" (khóa) bởi các tiến trình hoặc các phần của hệ thống. Khi một trang vật lý được pin, nó không thể bị hoán đổi ra khỏi bộ nhớ cho đến khi số lượng pin giảm về 0. Điều này đảm bảo rằng các tiến trình hoặc các phần của hệ thống có thể truy cập vào trang vật lý mà không lo bị mất dữ liệu do hoán đổi.
  uint64 last_used;// lưu trữ thời điểm (hoặc số lượng truy cập) cuối cùng mà trang vật lý này được sử dụng. Nó được sử dụng để thực hiện các chính sách quản lý bộ nhớ như Least Recently Used (LRU), nơi các trang ít được sử dụng gần đây sẽ được ưu tiên hoán đổi ra khỏi bộ nhớ khi cần giải phóng không gian.
  struct rmap_entry *next;// con trỏ đến phần tử tiếp theo trong danh sách liên kết của các trang vật lý đang cư trú. Danh sách này được sử dụng để quản lý các trang vật lý và thực hiện các thao tác như tìm kiếm, thêm hoặc xóa các trang vật lý khỏi danh sách.
  struct rmap_entry *prev;
};

static struct rmap_entry frames[NFRAMES];
static struct rmap_entry resident = {.next = &resident, .prev = &resident};// cấu trúc kiểu khóa vòng, nhằm chỉ ra danh sách các trang vật lý mà đã được user ánh xạ bằng pte đang cư trú trong bộ nhớ. Cấu trúc này được sử dụng để quản lý các trang vật lý và thực hiện các thao tác như tìm kiếm, thêm hoặc xóa các trang vật lý khỏi danh sách.
// con trỏ 
static struct rmap_entry *clock_hand = &resident;
static uint64 lru_clock;
static struct sleeplock vm_lock;
static pagetable_t active_user[NCPU];

static struct rmap_entry *
rmap_for(uint64 pa)
{
  return &frames[(pa - KERNBASE) / PGSIZE];
}

static void
rmap_add(uint64 pa, pagetable_t pagetable, uint64 va)
{
  struct rmap_entry *frame = rmap_for(pa);//quy đổi địa chỉ vật lý thành chỉ số trong mảng frames, sau đó lấy con trỏ đến phần tử tương ứng trong mảng frames. Điều này cho phép truy cập và thao tác với thông tin liên quan đến trang vật lý cụ thể.
  if (frame->pagetable)//kiểm tra trường pagetable của phần tử frame. Nếu trường này đã được thiết lập (tức là không phải NULL), điều đó có nghĩa là trang vật lý đã được ánh xạ đến một bảng trang khác và không thể thêm ánh xạ mới cho cùng một trang vật lý.
    panic("rmap_add");
  frame->pagetable = pagetable;
  frame->va = va;
  frame->last_used = ++lru_clock;
  frame->prev = resident.prev;//trong 1 vòng thì resident.prev trỏ tới cuối danh sách, do đó câu lệnh này là đang thêm fram vào danh sách 
  frame->next = &resident;
  resident.prev->next = frame;
  resident.prev = frame;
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
  __atomic_store_n(&active_user[cpuid()], pagetable, __ATOMIC_RELEASE);
  releasesleep(&vm_lock);
}

void
vm_swap_policy(int policy)
{
  acquiresleep(&vm_lock);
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
  if (frame->pins)
    return 0;
  for (int cpu = 0; cpu < NCPU; cpu++)
    if (__atomic_load_n(&active_user[cpu], __ATOMIC_ACQUIRE) ==
        frame->pagetable)
      return 0;
  return 1;
}

static pte_t *walk(pagetable_t, uint64, int, int);

static struct rmap_entry *
choose_victim(struct proc *scope)
{
  if (swap_get_policy() == POLICY_FIFO) {
    for (struct rmap_entry *f = resident.next; f != &resident; f = f->next)
      if (evictable(f, scope))
        return f;
    return 0;
  }

  if (swap_get_policy() == POLICY_LRU) {
    struct rmap_entry *victim = 0;
    for (struct rmap_entry *f = resident.next; f != &resident; f = f->next) {
      if (!evictable(f, scope))
        continue;
      pte_t *pte = walk(f->pagetable, f->va, 0, 0);
      if (*pte & PTE_A) {
        f->last_used = ++lru_clock;
        *pte &= ~PTE_A;
      }
      if (!victim || f->last_used < victim->last_used)
        victim = f;
    }
    return victim;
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
evict_page(int swapin, struct proc *scope)//int swapin là cờ báo hiệu ngữ cảnh gọi hàm (1 nếu đang nạp lại trang từ ổ đĩa lên RAM do Page Fault; 0 nếu đang cấp phát mới bình thường). struct proc *scope là con trỏ đến tiến trình hiện tại, được sử dụng để xác định phạm vi của các trang vật lý có thể bị đẩy ra ngoài. Nếu scope không phải NULL, chỉ các trang vật lý thuộc phạm vi của tiến trình này mới có thể bị đẩy ra ngoài.
{
  int slot = swap_alloc(swapin);// swap alloc đánh dấu slot trống trong bitmap
  if (slot < 0)
    return 0;
  struct rmap_entry *f = choose_victim(scope);//choose_victim(scope) trả về con trỏ f trỏ tới phần tử trong mảng ánh xạ ngược (frames) đại diện cho khung trang sẽ bị đẩy ra ngoài
  if (!f) {
    swap_free(slot);// nếu không tìm thấy khung trang nào để đẩy ra ngoài, giải phóng slot đã cấp phát trước đó bằng swap_free(slot) để tránh lãng phí tài nguyên. Điều này đảm bảo rằng hệ thống không giữ lại các slot trống mà không sử dụng được.
    return 0;
  }

  uint64 pa = KERNBASE + (uint64)(f - frames) * PGSIZE;//địa chỉ vật lý của khung trang được chọn để đẩy ra ngoài. Nó được tính bằng cách lấy địa chỉ cơ sở của bộ nhớ vật lý (KERNBASE) cộng với offset của phần tử f trong mảng frames nhân với kích thước trang (PGSIZE). Điều này cho phép xác định vị trí chính xác của khung trang trong bộ nhớ vật lý.
  pte_t *pte = walk(f->pagetable, f->va, 0, 0);
  if (pte == 0 || (*pte & (PTE_V | PTE_U)) != (PTE_V | PTE_U) ||
      PTE2PA(*pte) != pa)//chỉ cần 1 trong 3 đúng sẽ gọi panic
    panic("swap victim");
  swap_out(slot, (void *)pa);//swap_out(slot, (void *)pa) thực hiện việc ghi dữ liệu từ khung trang vật lý tại địa chỉ pa vào vị trí swap được chỉ định bởi slot. Điều này cho phép giải phóng khung trang vật lý để sử dụng cho các trang khác trong bộ nhớ.
  *pte = PTE_MAKE_SWAP(slot, PTE_FLAGS(*pte));// cập nhật PTE để chỉ ra rằng trang hiện tại đã được hoán đổi ra ngoài và lưu trữ thông tin về vị trí swap (slot) và các cờ quyền truy cập (PTE_FLAGS(*pte)). Điều này cho phép hệ thống biết rằng trang này không còn cư trú trong bộ nhớ vật lý và cần được nạp lại từ swap khi cần thiết.
  rmap_remove(pa);// loại bỏ ánh xạ ngược của khung trang vật lý đã bị đẩy ra ngoài khỏi danh sách resident. Điều này đảm bảo rằng hệ thống không giữ lại thông tin về khung trang vật lý không còn cư trú trong bộ nhớ.
  return (void *)pa;// trả về địa chỉ vật lý của khung trang đã bị đẩy ra ngoài, cho phép các phần khác của hệ thống sử dụng khung trang này cho các mục đích khác, chẳng hạn như cấp phát bộ nhớ mới hoặc nạp lại dữ liệu từ swap khi cần thiết.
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

static void *// hàm này nhằm đặt giới hạn số lượng frame ram trong  tiến trình, nhằm test nhanh cơ chế swap. Nếu tiến trình vượt quá giới hạn này, sẽ chọn một frame để swap ra ổ đĩa.
alloc_user_frame(pagetable_t pagetable, uint64 va, int swapin)//int swapin: Cờ báo hiệu ngữ cảnh gọi hàm (1 nếu đang nạp lại trang từ ổ đĩa lên RAM do Page Fault; 0 nếu đang cấp phát mới bình thường).
{//nếu để swap limit frame =0 thì không giới hạn số lượng frame ram trong tiến trình, nếu >0 thì sẽ giới hạn số lượng frame ram trong tiến trình, nhằm test nhanh cơ chế swap. Nếu tiến trình vượt quá giới hạn này, sẽ chọn một frame để swap ra ổ đĩa.
  struct proc *p = myproc();
  if (p->swap_limit_frames && pagetable == p->pagetable &&
      va >= p->swap_limit_start && va < p->swap_limit_end) {
    int resident_pages = 0;// biến lưu số lượng trang hiện đang cư trú trong phạm vi giới hạn swap của tiến trình. Nó được sử dụng để kiểm tra xem số lượng trang cư trú có vượt quá giới hạn swap hay không.
    for (uint64 a = p->swap_limit_start; a < p->swap_limit_end; a += PGSIZE) {
      pte_t *pte = walk(pagetable, a, 0, 0);
      if (pte && (*pte & PTE_V))
        resident_pages++;
    }
    if (resident_pages >= p->swap_limit_frames)
      return evict_page(swapin, p);//nếu chạm ngưỡng thì chọn trang nạn nhân để swap
  }
  return user_kalloc(swapin);// cấp phát bình thường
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
}//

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
//đầu vào: pagetable là bảng trang gốc của tiến trình, oldsz là kích thước bộ nhớ hiện tại, newsz là kích thước bộ nhớ mới cần cấp phát, xperm là quyền truy cập bổ sung cho các trang mới.
{
  if (newsz <= oldsz)
    return oldsz;// kiểm tra xem kích thước mới có nhỏ hơn hoặc bằng kích thước cũ không. Nếu đúng, trả về kích thước cũ mà không cần cấp phát thêm bộ nhớ.

  uint64 start = PGROUNDUP(oldsz);// làm tròn kích thước cũ lên đến bội số của kích thước trang (PGSIZE) để đảm bảo rằng các trang mới được cấp phát bắt đầu từ địa chỉ hợp lệ.
  acquiresleep(&vm_lock);// khóa sleep được sử dụng để đảm bảo rằng việc cấp phát bộ nhớ không bị gián đoạn bởi các tiến trình khác. Điều này giúp tránh các vấn đề về đồng bộ hóa khi nhiều tiến trình có thể truy cập vào cùng một bảng trang.
  // nếu không có khóa sleep, các tiến trình khác có thể thay đổi bảng trang trong khi tiến trình hiện tại đang cấp phát bộ nhớ, dẫn đến lỗi truy cập bộ nhớ hoặc mất dữ liệu.
  for (uint64 a = start; a < newsz; a += PGSIZE) {
    pte_t *pte = walk(pagetable, a, 1, 1);
    void *mem = pte ? alloc_user_frame(pagetable, a, 0) : 0;
    if (!mem) {
      uvmunmap(pagetable, start, (a - start) / PGSIZE, 1);// nếu không thể cấp phát bộ nhớ cho một trang, giải phóng tất cả các trang đã cấp phát trước đó trong phạm vi từ start đến a. Điều này đảm bảo rằng không có bộ nhớ bị rò rỉ và tiến trình không giữ lại các trang không sử dụng.
      releasesleep(&vm_lock);// giải phóng khóa sleep để cho phép các tiến trình khác truy cập vào bảng trang. Điều này giúp tránh tình trạng deadlock và đảm bảo rằng các tiến trình khác có thể tiếp tục thực hiện các hoạt động liên quan đến bộ nhớ.
      return 0;
    }
    memset(mem, 0, PGSIZE);
    map_user_page(pagetable, a, pte, (uint64)mem, PTE_R | PTE_U | xperm);//hoạt động như mappages, chỉ khác là cho từng frame
  }
  releasesleep(&vm_lock);
  return newsz;// trả về kích thước mới sau khi cấp phát thành công tất cả các trang cần thiết. Điều này cho phép tiến trình biết rằng bộ nhớ đã được cấp phát đầy đủ và có thể sử dụng nó.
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
  uint64 va = PGROUNDDOWN(addr);//nghĩa là user đang truy cập vào địa chỉ ảo này
  pte_t *pte = walk(pagetable, va, 0, 0);// tìm PTE tương ứng với địa chỉ ảo va trong bảng trang pagetable. Nếu không tìm thấy, trả về NULL và không tạo thêm bảng trang mới(alloc=0)
  if (pte && (*pte & PTE_V))// kiểm tra xem PTE có hợp lệ (PTE_V) hay không. Nếu hợp lệ, kiểm tra quyền truy cập của trang bằng cách so sánh các cờ PTE_U (User) và quyền truy cập yêu cầu (access). Nếu cả hai đều đúng, trả về con trỏ pte; ngược lại trả về 0 (truy cập trái phép).
    return !fault && (*pte & (PTE_U | access)) == (PTE_U | access) ? pte : 0;
  if (addr >= sz)// kiểm tra xem địa chỉ ảo addr có nằm ngoài phạm vi bộ nhớ hiện tại của tiến trình (sz) hay không. Nếu addr >= sz, trả về 0 (truy cập trái phép).
    return 0;
//• Cú pháp & ý nghĩa: Đây là toán tử ba ngôi (điều_kiện ? giá_trị_đúng : giá_trị_sai), 
// chỉ chạy khi trang đã có sẵn trong RAM (PTE_V == 1):
	// !fault: Kiểm tra cờ fault bằng 0 (nghĩa là hàm này đang được gọi để kiểm tra truy cập bình thường chứ không phải ép buộc xử lý page fault). Nếu fault != 0 mà trang lại đang hợp lệ (PTE_V == 1), trả về 0 (báo lỗi page fault bất thường / sai quyền).
	//(*pte & (PTE_U | access)) == (PTE_U | access): Phép mặt nạ bit (bitmask) kiểm tra xem trong *pte có bật đồng thời cả cờ PTE_U (User — trang thuộc quyền người dùng, không phải của kernel) và cờ quyền access yêu cầu (ví dụ PTE_R, PTE_W, hoặc PTE_X) hay không.
	//Kết quả: Nếu cả hai vế đều đúng, hàm trả về con trỏ pte hợp lệ; ngược lại trả về 0 (truy cập trái phép).
  if (pte && (*pte & PTE_SWAP)) {// KIỂM TRA PTE có tồn tại không và có phải đang ở trang thái swap hay không
    int flags = PTE_FLAGS(*pte) & (PTE_R | PTE_W | PTE_X | PTE_U);//cờ quyền truy cập của trang được lưu trong PTE_FLAGS(*pte) và chỉ giữ lại các cờ PTE_R, PTE_W, PTE_X và PTE_U. Các cờ này xác định quyền truy cập của trang khi nó được nạp lại từ swap.
    if ((flags & (PTE_U | access)) != (PTE_U | access))//tức là kiểm tra quyền truy cập của trang khi nạp lại từ swap có phù hợp với quyền truy cập yêu cầu hay không. Nếu không phù hợp, trả về 0 (truy cập trái phép).
      return 0;
    uint slot = PTE_SWAP_SLOT(*pte);//lấy số slot trong swap từ PTE_SWAP_SLOT(*pte). Số slot này xác định vị trí của trang trong bộ nhớ swap, nơi dữ liệu của trang đã bị hoán đổi ra ngoài.
    void *mem = alloc_user_frame(pagetable, va, 1);//xin thêm một khung trang vật lý mới để nạp lại trang từ swap. Hàm alloc_user_frame sẽ cấp phát một khung trang vật lý mới và trả về con trỏ đến vùng nhớ đó. Nếu không thể cấp phát, trả về NULL.
    if (!mem)
      return 0;
    swap_in(slot, mem);
    map_user_page(pagetable, va, pte, (uint64)mem, flags);// ánh xạ lại trang vừa nạp từ swap vào bảng trang pagetable với địa chỉ ảo va, sử dụng khung trang vật lý mới mem và các cờ quyền truy cập flags. Điều này đảm bảo rằng tiến trình có thể truy cập vào trang vừa nạp lại từ swap.
    swap_free(slot);
   //Cập nhật bộ đếm thống kê page fault do swap: một bộ đếm toàn cục (swap_record_page_fault()) và một bộ đếm riêng của tiến trình (p->swap_region_faults) nếu trang vừa nạp lại nằm trong vùng đang bị áp swap_limit_*.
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
    *pte |= PTE_A;
    pa = PTE2PA(*pte);
    struct rmap_entry *frame =
        rmap_temporarily_pin(pa, pagetable, PGROUNDDOWN(addr));
    if (swap_get_policy() == POLICY_LRU)
      frame->last_used = ++lru_clock;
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
