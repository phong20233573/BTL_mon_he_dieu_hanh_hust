#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/swap.h"
#include "user/user.h"

#define TEST_MB     140
#define EXTRA_MB    16
#define TEST_SIZE   (TEST_MB * 1024 * 1024)
#define EXTRA_SIZE  (EXTRA_MB * 1024 * 1024)
#define PAGE_SIZE   4096
#define TEST_CYCLES 2

static int
fill_and_check(char *memory, int cycle, int pages)
{
  int errors = 0;

  for (int i = 0; i < pages; i++)
    memory[i * PAGE_SIZE] = (char)((i + cycle * 37) % 251);

  if (swap_fault_inject(0, 1) < 0)
    return -1;

  for (int i = 0; i < pages; i++) {
    char expected = (char)((i + cycle * 37) % 251);
    if (memory[i * PAGE_SIZE] != expected) {
      errors++;
      if (errors <= 10)
        printf("ERROR cycle %d page %d: expected %d, got %d\n", cycle, i,
               expected, memory[i * PAGE_SIZE]);
    }
  }

  return errors;
}

static int
test_exit_releases_slots(uint64 baseline_slots)
{
  int child;
  int status;
  int pages = TEST_SIZE / PAGE_SIZE;
  struct swap_stat stats;

  child = fork();
  if (child < 0) {
    printf("ERROR: fork failed in exit cleanup test\n");
    return -1;
  }

  if (child == 0) {
    char *memory = sbrk(TEST_SIZE);
    if (memory == (char *)-1)
      exit(1);

    for (int i = 0; i < pages; i++)
      memory[i * PAGE_SIZE] = (char)(i % 251);

    if (swap_stats(&stats) < 0 || stats.used_slots <= baseline_slots)
      exit(1);
    exit(0);
  }

  if (wait(&status) != child || status != 0) {
    printf("ERROR: child process failed in exit cleanup test\n");
    return -1;
  }

  printf("SWAPTEST_EXIT_PID=%d\n", child);
  if (swap_dump() < 0) {
    printf("ERROR: could not inspect swap owners after process exit\n");
    return -1;
  }

  printf("Process exit cleanup completed\n");
  return 0;
}

int
main(void)
{
  char *memory;
  int pages = TEST_SIZE / PAGE_SIZE;
  int errors = 0;
  uint64 slots_before_unmap;
  struct swap_stat initial, before, stats;

  printf("=== SWAP TEST START ===\n");
  if (swap_stats(&initial) < 0) {
    printf("ERROR: could not read initial swap statistics\n");
    exit(1);
  }

  for (int cycle = 0; cycle < TEST_CYCLES; cycle++) {
    if (swap_stats(&before) < 0) {
      printf("ERROR: could not read swap statistics before cycle %d\n", cycle);
      exit(1);
    }

    printf("Cycle %d/%d: allocating and touching %d MB...\n", cycle + 1,
           TEST_CYCLES, TEST_MB);
    memory = sbrk(TEST_SIZE);
    if (memory == (char *)-1) {
      printf("ERROR: sbrk failed in cycle %d\n", cycle + 1);
      exit(1);
    }

    int fill_result = fill_and_check(memory, cycle, pages);
    if (fill_result < 0) {
      printf("ERROR: could not configure read fault in cycle %d\n", cycle + 1);
      exit(1);
    }
    errors += fill_result;
    if (swap_stats(&stats) < 0 ||
        stats.read_fault_count <= before.read_fault_count ||
        stats.used_slots <= before.used_slots ||
        stats.swap_out_count <= before.swap_out_count) {
      printf("ERROR: swap fault or swap-out consistency failed in cycle %d\n",
             cycle + 1);
      exit(1);
    }

    if (swap_fault_inject(1, 1) < 0) {
      printf("ERROR: could not configure write fault in cycle %d\n", cycle + 1);
      exit(1);
    }
    char *extra = sbrk(EXTRA_SIZE);
    if (extra == (char *)-1) {
      printf("Cycle %d: write-fault allocation was safely rejected\n",
             cycle + 1);
    } else if (sbrk(-EXTRA_SIZE) == (char *)-1) {
      printf("ERROR: failed to release write-fault test memory in cycle %d\n",
             cycle + 1);
      exit(1);
    }
    if (swap_stats(&stats) < 0 ||
        stats.write_fault_count <= before.write_fault_count) {
      printf("ERROR: write fault was not consumed in cycle %d\n", cycle + 1);
      exit(1);
    }
    if (stats.swap_in_count <= before.swap_in_count) {
      printf("ERROR: reading pages did not swap pages in during cycle %d\n",
             cycle + 1);
      exit(1);
    }
    printf("Fault counters cycle %d: write=%d read=%d\n", cycle + 1,
           (int)(stats.write_fault_count - before.write_fault_count),
           (int)(stats.read_fault_count - before.read_fault_count));
    slots_before_unmap = stats.used_slots;

    if (sbrk(-TEST_SIZE) == (char *)-1) {
      printf("ERROR: failed to release memory in cycle %d\n", cycle + 1);
      exit(1);
    }
    if (swap_stats(&stats) < 0 || stats.used_slots >= slots_before_unmap) {
      printf("ERROR: unmapping leaked swap slots in cycle %d\n", cycle + 1);
      exit(1);
    }
    printf("SWAPTEST_UNMAP_PID=%d START=%p END=%p\n", getpid(), memory,
           memory + TEST_SIZE);
    if (swap_dump() < 0) {
      printf("ERROR: could not inspect swap owners after unmap\n");
      exit(1);
    }
    printf("Cycle %d passed; swap slots in use: %d\n", cycle + 1,
           (int)stats.used_slots);
  }

  if (test_exit_releases_slots(initial.used_slots) < 0)
    exit(1);

  if (swap_stats(&stats) < 0 ||
      stats.swap_out_count <= initial.swap_out_count ||
      stats.swap_in_count <= initial.swap_in_count) {
    printf("ERROR: swap counters did not record the completed cycles\n");
    exit(1);
  }

  if (errors == 0)
    printf("=== SWAP TEST PASSED ===\n");
  else
    printf("=== SWAP TEST FAILED (%d data errors) ===\n", errors);

  exit(errors == 0 ? 0 : 1);
}
