#ifndef SWAP_H
#define SWAP_H

#define SWAP_MIB 256

#define POLICY_FIFO  0
#define POLICY_CLOCK 1
#define POLICY_LRU   2

struct swap_stat {
  int current_policy;
  uint64 page_faults; // Successful faults on swapped pages.
  uint64 swap_out_count;
  uint64 swap_in_count;
  uint64 used_slots;
  uint64 free_pages;
  uint64 region_page_faults; // Faults in the caller's swap_limit range.
};

void swap_set_policy(int);
int swap_get_policy(void);
void swap_record_page_fault(void);
void swap_get_stats(struct swap_stat *);

#endif
