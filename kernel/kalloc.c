// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

void freerange(void *pa_start, void *pa_end);

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run {
  struct run *next;
};

struct chunk_hdr {
  struct run *next_page;  // offset 0: standard freelist next pointer
  struct run *chunk_tail; // offset 8: tail of this 64-page chunk
  struct run *next_chunk; // offset 16: next 64-page chunk in list
};

struct kmem {
  struct spinlock lock;
  struct run *freelist;    // local un-chunked pages
  int local_count;         // count of local un-chunked pages (0..63)
  struct run *chunk_head;  // head of 64-page pre-assembled chunks list
  int nchunks;             // count of 64-page chunks
  int nfree;               // total free pages
};

struct kmem kmems[NCPU];

void
kinit()
{
  for(int i = 0; i < NCPU; i++){
    initlock(&kmems[i].lock, "kmem");
    kmems[i].freelist = 0;
    kmems[i].local_count = 0;
    kmems[i].chunk_head = 0;
    kmems[i].nchunks = 0;
    kmems[i].nfree = 0;
  }
  freerange(end, (void*)PHYSTOP);
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char*)PGROUNDUP((uint64)pa_start);
  for(; p + PGSIZE <= (char*)pa_end; p += PGSIZE)
    kfree(p);
}

static inline void
pack_chunk_if_needed(int id)
{
  while(kmems[id].local_count >= 64) {
    struct run *head = kmems[id].freelist;
    struct run *tail = head;
    for(int i = 0; i < 63; i++)
      tail = tail->next;

    kmems[id].freelist = tail->next;
    tail->next = 0;
    kmems[id].local_count -= 64;

    struct chunk_hdr *hdr = (struct chunk_hdr*)head;
    hdr->chunk_tail = tail;
    hdr->next_chunk = kmems[id].chunk_head;
    kmems[id].chunk_head = head;
    kmems[id].nchunks++;
  }
}

// Free the page of physical memory pointed at by pa,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(void *pa)
{
  struct run *r;

  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run*)pa;

  push_off();
  int id = cpuid();
  acquire(&kmems[id].lock);

  r->next = kmems[id].freelist;
  kmems[id].freelist = r;
  kmems[id].local_count++;
  kmems[id].nfree++;

  pack_chunk_if_needed(id);

  release(&kmems[id].lock);
  pop_off();
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r = 0;

  push_off();
  int id = cpuid();

  acquire(&kmems[id].lock);
  r = kmems[id].freelist;
  if(r) {
    kmems[id].freelist = r->next;
    kmems[id].local_count--;
    kmems[id].nfree--;
  } else if(kmems[id].nchunks > 0) {
    struct chunk_hdr *hdr = (struct chunk_hdr*)kmems[id].chunk_head;
    struct run *head = (struct run*)hdr;
    struct run *tail = hdr->chunk_tail;
    struct run *next_c = hdr->next_chunk;

    kmems[id].chunk_head = next_c;
    kmems[id].nchunks--;

    r = head;
    kmems[id].freelist = head->next;
    kmems[id].local_count = 63;
    kmems[id].nfree--;
    tail->next = 0;
  }
  release(&kmems[id].lock);

  if(!r) {
    int start_offset = (id + (int)r_time()) % NCPU;
    for(int i = 0; i < NCPU; i++) {
      int target = (start_offset + i) % NCPU;
      if(target == id || kmems[target].nfree <= 0)
        continue;

      acquire(&kmems[target].lock);
      if(kmems[target].nchunks > 0) {
        struct chunk_hdr *hdr = (struct chunk_hdr*)kmems[target].chunk_head;
        struct run *head = (struct run*)hdr;
        struct run *tail = hdr->chunk_tail;
        struct run *next_c = hdr->next_chunk;

        kmems[target].chunk_head = next_c;
        kmems[target].nchunks--;
        kmems[target].nfree -= 64;
        release(&kmems[target].lock);

        r = head;
        if(head->next) {
          acquire(&kmems[id].lock);
          tail->next = kmems[id].freelist;
          kmems[id].freelist = head->next;
          kmems[id].local_count += 63;
          kmems[id].nfree += 63;
          pack_chunk_if_needed(id);
          release(&kmems[id].lock);
        }
        break;
      } else if(kmems[target].freelist) {
        struct run *head = kmems[target].freelist;
        struct run *tail = head;
        int nstolen = 1;
        while(tail->next && nstolen < 64) {
          tail = tail->next;
          nstolen++;
        }
        kmems[target].freelist = tail->next;
        kmems[target].local_count -= nstolen;
        kmems[target].nfree -= nstolen;
        tail->next = 0;
        release(&kmems[target].lock);

        r = head;
        if(head->next) {
          acquire(&kmems[id].lock);
          tail->next = kmems[id].freelist;
          kmems[id].freelist = head->next;
          kmems[id].local_count += (nstolen - 1);
          kmems[id].nfree += (nstolen - 1);
          pack_chunk_if_needed(id);
          release(&kmems[id].lock);
        }
        break;
      }
      release(&kmems[target].lock);
    }
  }

  pop_off();

  if(r)
    memset((char*)r, 5, PGSIZE); // fill with junk
  return (void*)r;
}
