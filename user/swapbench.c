#include "kernel/types.h"
#include "kernel/swap.h"
#include "user/user.h"

#define PAGE_SIZE    4096
#define PAGE_WORDS   (PAGE_SIZE / sizeof(uint))
#define WORKLOAD_MIB 256
#define HOT_PAGES    64
#define HASH_SEED    14695981039346656037ULL
#define HASH_PRIME   1099511628211ULL

static void
fail(char *message)
{
  fprintf(2, "swapbench: FAIL: %s\n", message);
  exit(1);
}

static void
belady(int frames)
{
  static const int trace[] = {1, 2, 3, 4, 1, 2, 5, 1, 2, 3, 4, 5};
  struct swap_stat stats;
  char *heap = sbrk(0);
  int padding = (-(uint64)heap) % PAGE_SIZE;
  if (sbrklazy(padding) == (char *)-1)
    fail("heap alignment");
  volatile char *base = sbrklazy(5 * PAGE_SIZE);
  if (base == (char *)-1 || swap_limit((void *)base, 5, frames) < 0)
    fail("setting the trace's resident frame limit");
  if (swap_policy(POLICY_FIFO) < 0)
    fail("selecting FIFO");

  int seen[5] = {0};
  int cold = 0;
  for (uint i = 0; i < sizeof(trace) / sizeof(trace[0]); i++) {
    int page = trace[i] - 1;
    volatile char *value = base + page * PAGE_SIZE;
    if (!seen[page]) {
      seen[page] = 1;
      cold++;
      *value = trace[i];
    } else if (*value != trace[i]) {
      fail("Belady trace data changed");
    }
  }
  if (swap_stats(&stats) < 0)
    fail("reading Belady counters");

  uint64 faults = cold + stats.region_page_faults;
  int expected = frames == 3 ? 9 : 10;
  if (faults != expected || stats.swap_in_count != stats.region_page_faults)
    fail("unexpected FIFO fault total");
  printf("BELADY frames=%d references=%d cold=%d swap_faults=%lu faults=%lu\n",
         frames, (int)(sizeof(trace) / sizeof(trace[0])), cold,
         stats.region_page_faults, faults);
  exit(0);
}

static void
benchmark(int policy, char *policy_name, char *workload)
{
  int locality = strcmp(workload, "locality") == 0;
  uint pages = WORKLOAD_MIB * 1024 * 1024 / PAGE_SIZE;
  struct swap_stat stats;

  // Every policy starts with the same FIFO warmup and page contents.
  if (swap_policy(POLICY_FIFO) < 0)
    fail("selecting warmup policy");
  char *heap = sbrk(0);
  int padding = (-(uint64)heap) % PAGE_SIZE;
  if (sbrklazy(padding) == (char *)-1)
    fail("heap alignment");
  volatile uint *memory = (volatile uint *)sbrklazy(pages * PAGE_SIZE);
  if ((char *)memory == (char *)-1 || swap_limit((void *)memory, pages, 0) < 0)
    fail("reserving the 256 MiB workload");

  uint64 expected = HASH_SEED;
  for (uint page = 0; page < pages; page++) {
    for (uint word = 0; word < PAGE_WORDS; word++) {
      uint value = 0xa5a50000U ^ (page * 2654435761U) ^ (word * 2246822519U);
      memory[page * PAGE_WORDS + word] = value;
      expected = (expected ^ value) * HASH_PRIME;
    }
  }
  if (swap_stats(&stats) < 0 || stats.swap_out_count == 0)
    fail("warmup did not use swap");
  if (swap_policy(policy) < 0)
    fail("selecting the measurement policy");

  uint64 checksum = HASH_SEED;
  uint references = 0;
  for (uint page = 0; page < pages; page++) {
    if (locality) {
      uint hot = page % HOT_PAGES;
      if (memory[hot * PAGE_WORDS] != (0xa5a50000U ^ (hot * 2654435761U)))
        fail("hot page data changed");
      references++;
    }
    for (uint word = 0; word < PAGE_WORDS; word++)
      checksum = (checksum ^ memory[page * PAGE_WORDS + word]) * HASH_PRIME;
    references++;
  }

  if (checksum != expected)
    fail("256 MiB checksum mismatch");
  if (swap_stats(&stats) < 0 || stats.current_policy != policy ||
      stats.region_page_faults == 0 || stats.swap_in_count == 0 ||
      stats.swap_out_count == 0 || stats.region_page_faults > references)
    fail("unexpected swap counters during measurement");
  printf("SWAPBENCH %s %s %d %u %lu %lu %lu %lu %lx\n", policy_name, workload,
         WORKLOAD_MIB, references, stats.region_page_faults,
         stats.swap_in_count, stats.swap_out_count, stats.used_slots, checksum);
}

int
main(int argc, char **argv)
{
  if (argc != 3)
    fail(
      "usage: swapbench fifo|clock|lru scan|locality, or swapbench belady 3|4");
  if (strcmp(argv[1], "belady") == 0) {
    if (strcmp(argv[2], "3") != 0 && strcmp(argv[2], "4") != 0)
      fail("Belady requires 3 or 4 frames");
    belady(atoi(argv[2]));
  }

  int policy;
  if (strcmp(argv[1], "fifo") == 0)
    policy = POLICY_FIFO;
  else if (strcmp(argv[1], "clock") == 0)
    policy = POLICY_CLOCK;
  else if (strcmp(argv[1], "lru") == 0)
    policy = POLICY_LRU;
  else
    fail("unknown policy");
  if (strcmp(argv[2], "scan") != 0 && strcmp(argv[2], "locality") != 0)
    fail("unknown workload");
  benchmark(policy, argv[1], argv[2]);
  exit(0);
}
