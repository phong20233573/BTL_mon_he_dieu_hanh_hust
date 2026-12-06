#include "kernel/types.h"
#include "kernel/swap.h"
#include "user/user.h"

#define PGSIZE         4096
#define WORDS_PER_PAGE (PGSIZE / sizeof(uint))
#define PRESSURE_PAGES (132 * 1024 * 1024 / PGSIZE)

static void
check(char *name, int condition)
{
  printf("[%s] %s\n", condition ? "PASS" : "FAIL", name);
  if (!condition)
    exit(1);
}

static uint
pattern(int page, int word)
{
  return 0xa5a50000U ^ ((uint)page * 2654435761U) ^ ((uint)word * 2246822519U);
}

static struct swap_stat
get_stats(void)
{
  struct swap_stat stats;
  if (swap_stats(&stats) < 0)
    check("read swap statistics", 0);
  return stats;
}

static volatile uint *
page_at(char *base, int page)
{
  return (volatile uint *)(base + (uint64)page * PGSIZE);
}

static char *
allocate_and_fill(int pages)
{
  char *base = sbrk(pages * PGSIZE);
  check("allocate requested pages", base != (char *)-1);
  for (int page = 0; page < pages; page++) {
    volatile uint *data = page_at(base, page);
    for (uint word = 0; word < WORDS_PER_PAGE; word++)
      data[word] = pattern(page, word);
  }
  return base;
}

static int
verify_page(char *base, int page)
{
  volatile uint *data = page_at(base, page);
  for (uint word = 0; word < WORDS_PER_PAGE; word++) {
    uint expected = pattern(page, word);
    uint actual = data[word];
    if (expected != actual) {
      printf("page %d word %u: expected %x, got %x\n", page, word, expected,
             actual);
      return 0;
    }
  }
  return 1;
}

static void
test_api(void)
{
  struct swap_stat initial = get_stats();
  check("valid swap_stats pointer", 1);
  check("set Clock policy", swap_policy(POLICY_CLOCK) == 0);
  struct swap_stat clock = get_stats();
  check("Clock and reset counters",
        clock.current_policy == POLICY_CLOCK && clock.page_faults == 0 &&
          clock.swap_out_count == 0 && clock.swap_in_count == 0);
  check("set LRU policy", swap_policy(POLICY_LRU) == 0);
  struct swap_stat lru = get_stats();
  check("LRU and reset counters",
        lru.current_policy == POLICY_LRU && lru.page_faults == 0 &&
          lru.swap_out_count == 0 && lru.swap_in_count == 0);
  check("reject unsupported policies",
        swap_policy(-1) == -1 && swap_policy(3) == -1 && swap_policy(99) == -1);
  check("reject invalid stats pointers",
        swap_stats(0) == -1 &&
          swap_stats((struct swap_stat *)0x80000000L) == -1 &&
          swap_stats((struct swap_stat *)0x3FFFFFFFFFL) == -1);
  char *base = sbrklazy(2 * PGSIZE);
  check("reserve range for swap_limit", base != (char *)-1);
  check("reject misaligned swap_limit", swap_limit(base + 1, 1, 1) == -1);
  check("reject range beyond heap", swap_limit(base, 3, 0) == -1);
  check("reject negative frame limit", swap_limit(base, 2, -1) == -1);
  check("reject frame limit larger than range", swap_limit(base, 2, 3) == -1);
  check("set valid frame limit", swap_limit(base, 2, 1) == 0);
  *page_at(base, 0) = pattern(0, 0);
  check("reject limit on a resident range", swap_limit(base, 2, 1) == -1);
  check("disable frame limit", swap_limit(0, 0, 0) == 0);
  check("release range for swap_limit", sbrk(-2 * PGSIZE) != (char *)-1);
  check("restore original policy", swap_policy(initial.current_policy) == 0);
}

static void
test_lru(void)
{
  struct swap_stat initial = get_stats();
  int padding = (-(uint64)sbrk(0)) % PGSIZE;
  check("align the recency test range", sbrklazy(padding) != (char *)-1);

  int policies[] = {POLICY_FIFO, POLICY_LRU};
  for (int i = 0; i < 2; i++) {
    char *base = sbrklazy(3 * PGSIZE);
    check("reserve three lazy pages with two resident frames",
          base != (char *)-1 && swap_limit(base, 3, 2) == 0);
    check("select the recency test policy", swap_policy(policies[i]) == 0);

    *page_at(base, 0) = 11;
    *page_at(base, 1) = 22;
    // Two ticks leave at least one sampling interval between accesses.
    pause(2);
    check("revisit the oldest allocated page", *page_at(base, 0) == 11);
    pause(2);
    *page_at(base, 2) = 33;

    struct swap_stat before = get_stats();
    check("the third page forced one eviction", before.swap_out_count == 1);
    check("the revisited page still contains its original data",
          *page_at(base, 0) == 11);
    struct swap_stat after = get_stats();
    uint64 faults = after.region_page_faults - before.region_page_faults;
    if (policies[i] == POLICY_FIFO) {
      check("FIFO evicted the oldest allocated page", faults == 1);
    } else {
      check("LRU kept the more recently accessed page", faults == 0);
      check("the least recently accessed page survived swap",
            *page_at(base, 1) == 22);
      check("LRU evicted the least recently accessed page",
            get_stats().region_page_faults == after.region_page_faults + 1);
    }
    check("release the recency test range", sbrk(-3 * PGSIZE) != (char *)-1);
  }
  check("restore original policy", swap_policy(initial.current_policy) == 0);
}

static void
test_memory(int pages, char *mode)
{
  int basic = strcmp(mode, "basic") == 0;
  struct swap_stat before = get_stats();
  char *base = allocate_and_fill(pages);
  struct swap_stat filled = get_stats();

  if (!basic) {
    check("swap-out occurred", filled.swap_out_count > before.swap_out_count);
    if (strcmp(mode, "out") == 0)
      return;
  }

  int last = pages - 1;
  if (strcmp(mode, "in") == 0 && pages > 16)
    last = 15;
  int intact = 1;
  for (int page = last; page >= 0; page--) {
    if (!verify_page(base, page)) {
      intact = 0;
      break;
    }
  }
  check("page contents preserved", intact);
  if (!basic) {
    struct swap_stat readback = get_stats();
    check("swap-in occurred", readback.swap_in_count > filled.swap_in_count);
  }
}

static void
test_reuse(int pages)
{
  char *heap = sbrk(0);
  int padding = (-(uint64)heap) % PGSIZE;
  check("align lazy test range", sbrklazy(padding) != (char *)-1);
  struct swap_stat before = get_stats();
  for (int run = 0; run < 2; run++) {
    char *base = sbrklazy(pages * PGSIZE);
    check("reserve lazy test range", base != (char *)-1);
    check("limit residency to two frames", swap_limit(base, pages, 2) == 0);

    // This small range evicts only its own pages, so system-wide slot
    // counters measure its allocations without interference from the shell.
    for (int page = 0; page < pages; page++)
      *page_at(base, page) = pattern(page, 0);
    struct swap_stat used = get_stats();
    check("allocated swap slots",
          used.used_slots == before.used_slots + pages - 2);
    check("release heap", sbrk(-pages * PGSIZE) != (char *)-1);
    struct swap_stat after = get_stats();
    check("all test slots released", after.used_slots == before.used_slots);
  }
}

static void
test_pipe_swapped(void)
{
  enum { N = 64, PRESSURE = 132 * 1024 * 1024 };
  int fd[2];
  check("prepare FIFO and pipe",
        swap_policy(POLICY_FIFO) == 0 && pipe(fd) == 0);

  uint64 brk = (uint64)sbrk(0);
  int padding = (-brk) % PGSIZE;
  check("align pipe buffers", sbrk(padding) != (char *)-1);
  char *buf = sbrk(4 * PGSIZE);
  check("allocate pipe buffers", buf != (char *)-1);
  char *src = buf + PGSIZE - N / 2;
  char *dst = buf + 3 * PGSIZE - N / 2;
  for (int i = 0; i < N; i++) {
    src[i] = i + 11;
    dst[i] = 0;
  }

  struct swap_stat before = get_stats();
  check("create swap pressure", sbrk(PRESSURE) != (char *)-1);
  struct swap_stat filled = get_stats();
  check("FIFO evicted old pages",
        filled.swap_out_count >= before.swap_out_count + 4);

  check("pipe wrote all bytes across a page boundary",
        write(fd[1], src, N) == N);
  struct swap_stat after_write = get_stats();
  check("pipe write restored both source pages",
        after_write.swap_in_count >= filled.swap_in_count + 2);

  check("pipe rejected an invalid destination",
        read(fd[0], (void *)0x80000000L, 1) == -1);
  struct swap_stat before_read = get_stats();
  check("pipe read all bytes across a page boundary", read(fd[0], dst, N) == N);
  struct swap_stat after_read = get_stats();
  check("pipe read restored both destination pages",
        after_read.swap_in_count >= before_read.swap_in_count + 2);

  int intact = 1;
  for (int i = 0; intact && i < N; i++)
    intact = dst[i] == i + 11;
  check("pipe data survived swap and the rejected read", intact);
  close(fd[0]);
  close(fd[1]);
}

static void
test_pressure(int pages)
{
  check("select FIFO", swap_policy(POLICY_FIFO) == 0);
  char *base = allocate_and_fill(pages);
  struct swap_stat filled = get_stats();
  check("pressure uses swap", filled.used_slots > 0);

  int fds[2];
  check("open pipe", pipe(fds) == 0);
  check("write swapped source to pipe",
        write(fds[1], base, sizeof(uint)) == sizeof(uint));
  int received = read(fds[0], base + PGSIZE, sizeof(uint));
  close(fds[0]);
  close(fds[1]);
  check("pipe transfers swapped user buffers",
        received == sizeof(uint) && *page_at(base, 1) == pattern(0, 0));
  *page_at(base, 1) = pattern(1, 0);

  int pid = fork();
  if (pid == 0)
    exit(verify_page(base, 0) && verify_page(base, pages - 1) ? 42 : 1);
  check("fork while swapping", pid > 0);
  int *status = (int *)(base + 2 * PGSIZE);
  check("wait copies child status into user page",
        wait(status) == pid && *status == 42);
  check("parent data survived fork", verify_page(base, pages - 1));
}

// Keep all four workers' allocations live together, then verify each
// worker's private data while the other workers are accessing theirs.
static void
test_concurrent(void)
{
  enum { WORKERS = 4, PAGES = 40 * 1024 * 1024 / PGSIZE };
  int ready[2], start[2];
  check("open worker synchronization pipes",
        pipe(ready) == 0 && pipe(start) == 0);
  struct swap_stat before = get_stats();

  for (int worker = 0; worker < WORKERS; worker++) {
    int pid = fork();
    if (pid == 0) {
      close(ready[0]);
      close(start[1]);
      char *base = sbrklazy(PAGES * PGSIZE);
      if (base == (char *)-1)
        exit(1);
      for (int page = 0; page < PAGES; page++)
        *page_at(base, page) = pattern(worker * PAGES + page, 0);

      if (write(ready[1], "r", 1) != 1)
        exit(1);
      close(ready[1]);
      char token;
      if (read(start[0], &token, 1) != 1)
        exit(1);
      close(start[0]);

      for (int page = 0; page < PAGES; page++) {
        if (*page_at(base, page) != pattern(worker * PAGES + page, 0))
          exit(1);
      }
      exit(0);
    }
    check("start a concurrent worker", pid > 0);
  }

  close(ready[1]);
  close(start[0]);
  for (int worker = 0; worker < WORKERS; worker++) {
    char token;
    check("worker populated its 40 MiB region", read(ready[0], &token, 1) == 1);
  }
  close(ready[0]);
  struct swap_stat filled = get_stats();
  check("simultaneous allocations caused swap-out",
        filled.swap_out_count > before.swap_out_count);
  check("release all four workers",
        write(start[1], "ssss", WORKERS) == WORKERS);
  close(start[1]);
  for (int worker = 0; worker < WORKERS; worker++) {
    int status = -1;
    check("worker data survived concurrent swapping",
          wait(&status) > 0 && status == 0);
  }
  struct swap_stat finished = get_stats();
  check("workers caused swap-in",
        finished.swap_in_count > filled.swap_in_count);
}

static int
parse_pages(char *arg)
{
  int pages = 0;
  int max = 0x7fffffff / PGSIZE;
  for (; *arg; arg++) {
    int digit = *arg - '0';
    if (digit < 0 || digit > 9 || pages > (max - digit) / 10)
      return -1;
    pages = pages * 10 + digit;
  }
  return pages;
}

int
main(int argc, char **argv)
{
  if (argc < 2 || argc > 3) {
    fprintf(
      2,
      "usage: my_test api|basic|out|in|integrity|reuse|pressure|pipe|lru|concurrent|resources [pages]\n");
    exit(1);
  }

  char *mode = argv[1];
  if (strcmp(mode, "api") == 0) {
    test_api();
  } else if (strcmp(mode, "pipe") == 0) {
    test_pipe_swapped();
  } else if (strcmp(mode, "lru") == 0) {
    test_lru();
  } else if (strcmp(mode, "concurrent") == 0) {
    test_concurrent();
  } else if (strcmp(mode, "resources") == 0) {
    struct swap_stat stats = get_stats();
    printf("RESOURCES free_pages=%lu used_slots=%lu\n", stats.free_pages,
           stats.used_slots);
  } else {
    int basic = strcmp(mode, "basic") == 0;
    int reuse = strcmp(mode, "reuse") == 0;
    int pressure = strcmp(mode, "pressure") == 0;
    int pages =
      argc == 3 ? parse_pages(argv[2]) : (basic || reuse ? 8 : PRESSURE_PAGES);
    if (pages < 1 || ((reuse || pressure) && pages < 3) ||
        (reuse && pages > 1024))
      check("invalid page count", 0);

    if (reuse)
      test_reuse(pages);
    else if (pressure)
      test_pressure(pages);
    else if (basic || strcmp(mode, "out") == 0 || strcmp(mode, "in") == 0 ||
             strcmp(mode, "integrity") == 0)
      test_memory(pages, mode);
    else
      check("unknown test", 0);
  }
  printf("ALL MY_TESTS PASSED\n");
  exit(0);
}
