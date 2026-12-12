/* One dependent data load or indirect code-page call per iteration.
 * Usage: tlb_pages {d|i|m} pages iterations. Fixed permutation and 4 KiB pages. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

extern const char code_pages[];
__asm__(
    ".pushsection .text\n.balign 4096\n.globl code_pages\ncode_pages:\n"
    ".rept 512\nret\n.balign 4096\n.endr\n.popsection");

int main(int argc, char** argv) {
  if (argc != 4 || sysconf(_SC_PAGESIZE) != 4096)
    return 2;
  unsigned pages = strtoul(argv[2], NULL, 10), iterations = strtoul(argv[3], NULL, 10);
  char mode = argv[1][0];
  if (!pages || pages > 512 || !iterations || (mode != 'd' && mode != 'i' && mode != 'm'))
    return 2;
  size_t bytes = 4096UL * pages;
  char* data = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (data == MAP_FAILED || madvise(data, bytes, MADV_NOHUGEPAGE))
    return 2;
  unsigned order[512], seed = 1;
  for (unsigned i = 0; i < pages; ++i)
    order[i] = i;
  for (unsigned n = pages; n > 1; --n) {
    seed = seed * 1664525u + 1013904223u;
    unsigned j = seed % n, t = order[n - 1];
    order[n - 1] = order[j];
    order[j] = t;
  }
  /* Vary line offset to avoid making the D-cache set the bottleneck. */
  for (unsigned i = 0; i < pages; ++i) {
    unsigned page = order[i];
    *(unsigned*)(data + 4096UL * page + 64 * (page % 63)) = order[(i + 1) % pages];
  }
  if (pages > 1) {
    /* One unaligned load and store crossing a real page boundary. */
    __asm__ volatile("movq $1, 4092(%0)\nmovq 4092(%0), %%rax" : : "r"(data) : "rax", "memory");
  }
  unsigned page = order[0], position = 0;
  for (unsigned i = 0; i < iterations; ++i) {
    if (mode != 'd')
      ((void (*)(void))(code_pages + 4096UL * page))();
    if (mode != 'i')
      page = *(volatile unsigned*)(data + 4096UL * page + 64 * (page % 63));
    else {
      if (++position == pages)
        position = 0;
      page = order[position];
    }
  }
  printf("%u\n", page);
  return munmap(data, bytes) != 0;
}
