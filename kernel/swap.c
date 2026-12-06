#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "spinlock.h"
#include "swap.h"

#define SWAP_SLOTS (SWAP_MIB * 1024 * 1024 / PGSIZE)

static struct spinlock swap_lock;
static uchar bitmap[(SWAP_SLOTS + 7) / 8];
static uint next_slot;
static struct swap_stat stats;

void
swap_init(void)
{
  initlock(&swap_lock, "swap");
  stats.current_policy = POLICY_FIFO;
  printk("Swap initialized: %d slots\n", SWAP_SLOTS);
}

void
swap_set_policy(int policy)
{
  acquire(&swap_lock);
  stats.current_policy = policy;
  stats.page_faults = 0;
  stats.swap_out_count = 0;
  stats.swap_in_count = 0;
  release(&swap_lock);
}

// Victim selection and policy changes are serialized by the VM lock.
int
swap_get_policy(void)
{
  return stats.current_policy;
}

void
swap_get_stats(struct swap_stat *st)
{
  acquire(&swap_lock);
  *st = stats;
  release(&swap_lock);
}

void
swap_record_page_fault(void)
{
  acquire(&swap_lock);
  stats.page_faults++;
  release(&swap_lock);
}

int
swap_alloc(int swapin)
{
  acquire(&swap_lock);
  // Keep a slot for swapping in a page when RAM is also full.
  if (stats.used_slots >= SWAP_SLOTS - !swapin) {
    release(&swap_lock);
    return -1;
  }
  while (bitmap[next_slot / 8] & (1 << (next_slot % 8)))
    next_slot = (next_slot + 1) % SWAP_SLOTS;
  uint slot = next_slot;
  bitmap[slot / 8] |= 1 << (slot % 8);
  next_slot = (slot + 1) % SWAP_SLOTS;
  stats.used_slots++;
  release(&swap_lock);
  return slot;
}

void
swap_free(uint slot)
{
  acquire(&swap_lock);
  if (slot >= SWAP_SLOTS || !(bitmap[slot / 8] & (1 << (slot % 8))))
    panic("swap_free");
  bitmap[slot / 8] &= ~(1 << (slot % 8));
  if (stats.used_slots == SWAP_SLOTS)
    next_slot = slot;
  stats.used_slots--;
  release(&swap_lock);
}

void
swap_out(uint slot, void *page)
{
  virtio_swap_rw(page, slot, 1);
  acquire(&swap_lock);
  stats.swap_out_count++;
  release(&swap_lock);
}

void
swap_in(uint slot, void *page)
{
  virtio_swap_rw(page, slot, 0);
  acquire(&swap_lock);
  stats.swap_in_count++;
  release(&swap_lock);
}
