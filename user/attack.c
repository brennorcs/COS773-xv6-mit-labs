#include "kernel/types.h"
#include "kernel/fcntl.h"
#include "user/user.h"
#include "kernel/riscv.h"

int
main(int argc, char *argv[])
{
  char *prefix = "very very secret pw is:   ";
  int npages = 100;
  char *p = sbrk(PGSIZE * npages);

  if (p == (char *)-1) {
    exit(1);
  }

  for (int i = 0; i < npages * PGSIZE; i += PGSIZE) {
    if (memcmp(p + i + 8, prefix, 24) == 0) {
      write(2, p + i + 32, 8);
      exit(0);
    }
  }

  exit(1);
}
