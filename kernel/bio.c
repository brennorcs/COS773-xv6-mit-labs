// Buffer cache.
//
// The buffer cache is a linked list of buf structures holding
// cached copies of disk block contents.  Caching disk blocks
// in memory reduces the number of disk reads and also provides
// a synchronization point for disk blocks used by multiple processes.
//
// Interface:
// * To get a buffer for a particular disk block, call bread.
// * After changing buffer data, call bwrite to write it to disk.
// * When done with the buffer, call brelse.
// * Do not use the buffer after calling brelse.
// * Only one process at a time can use a buffer,
//     so do not keep them longer than necessary.


#include "types.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "riscv.h"
#include "defs.h"
#include "fs.h"
#include "buf.h"

#define NBUCKET 31

struct bucket {
  struct spinlock lock;
  struct buf head;
};

struct {
  struct buf buf[NBUF];
  struct bucket bucket[NBUCKET];
} bcache;

static uint
bhash(uint dev, uint blockno)
{
  return (dev ^ blockno) % NBUCKET;
}

void
binit(void)
{
  for(int i = 0; i < NBUCKET; i++){
    initlock(&bcache.bucket[i].lock, "bcache");
    bcache.bucket[i].head.next = &bcache.bucket[i].head;
    bcache.bucket[i].head.prev = &bcache.bucket[i].head;
  }

  // Distribute buffers evenly across buckets initially
  for(int i = 0; i < NBUF; i++){
    struct buf *b = &bcache.buf[i];
    int bno = i % NBUCKET;
    b->next = bcache.bucket[bno].head.next;
    b->prev = &bcache.bucket[bno].head;
    b->ticks = 0;
    b->refcnt = 0;
    b->dev = 0;
    b->blockno = 0;
    initsleeplock(&b->lock, "buffer");
    bcache.bucket[bno].head.next->prev = b;
    bcache.bucket[bno].head.next = b;
  }
}

// Look through buffer cache for block on device dev.
// If not found, allocate a buffer.
// In either case, return locked buffer.
static struct buf*
bget(uint dev, uint blockno)
{
  struct buf *b;
  uint bno = bhash(dev, blockno);

  acquire(&bcache.bucket[bno].lock);

  // 1. Is the block already cached in bucket bno?
  for(b = bcache.bucket[bno].head.next; b != &bcache.bucket[bno].head; b = b->next){
    if(b->dev == dev && b->blockno == blockno){
      b->refcnt++;
      release(&bcache.bucket[bno].lock);
      acquiresleep(&b->lock);
      return b;
    }
  }

  // 2. Not cached. Look for an unused buffer (refcnt == 0) in THIS bucket (bno) first!
  struct buf *best_b = 0;
  uint min_ticks = 0xffffffff;

  for(b = bcache.bucket[bno].head.next; b != &bcache.bucket[bno].head; b = b->next){
    if(b->refcnt == 0 && b->ticks < min_ticks){
      min_ticks = b->ticks;
      best_b = b;
    }
  }

  if(best_b){
    best_b->dev = dev;
    best_b->blockno = blockno;
    best_b->valid = 0;
    best_b->refcnt = 1;
    release(&bcache.bucket[bno].lock);
    acquiresleep(&best_b->lock);
    return best_b;
  }

  // 3. No unused buffer in bucket bno. Search other buckets for LRU unused buffer.
  for(int j = 0; j < NBUF; j++){
    struct buf *b_cand = &bcache.buf[j];
    if(b_cand->refcnt == 0 && b_cand->ticks < min_ticks){
      min_ticks = b_cand->ticks;
      best_b = b_cand;
    }
  }

  if(!best_b){
    panic("bget: no buffers");
  }

  uint cno = bhash(best_b->dev, best_b->blockno);

  release(&bcache.bucket[bno].lock);

  uint lock1 = bno < cno ? bno : cno;
  uint lock2 = bno < cno ? cno : bno;

  acquire(&bcache.bucket[lock1].lock);
  acquire(&bcache.bucket[lock2].lock);

  // Check if another thread cached (dev, blockno) in bno while bno lock was released
  for(b = bcache.bucket[bno].head.next; b != &bcache.bucket[bno].head; b = b->next){
    if(b->dev == dev && b->blockno == blockno){
      b->refcnt++;
      release(&bcache.bucket[lock1].lock);
      release(&bcache.bucket[lock2].lock);
      acquiresleep(&b->lock);
      return b;
    }
  }

  if(best_b->refcnt == 0 && bhash(best_b->dev, best_b->blockno) == cno){
    // Remove best_b from bucket cno list
    best_b->next->prev = best_b->prev;
    best_b->prev->next = best_b->next;

    // Add best_b to bucket bno list
    best_b->next = bcache.bucket[bno].head.next;
    best_b->prev = &bcache.bucket[bno].head;
    bcache.bucket[bno].head.next->prev = best_b;
    bcache.bucket[bno].head.next = best_b;

    best_b->dev = dev;
    best_b->blockno = blockno;
    best_b->valid = 0;
    best_b->refcnt = 1;

    release(&bcache.bucket[lock1].lock);
    release(&bcache.bucket[lock2].lock);
    acquiresleep(&best_b->lock);
    return best_b;
  }

  release(&bcache.bucket[lock1].lock);
  release(&bcache.bucket[lock2].lock);
  return bget(dev, blockno);
}

// Return a locked buf with the contents of the indicated block.
struct buf*
bread(uint dev, uint blockno)
{
  struct buf *b;

  b = bget(dev, blockno);
  if(!b->valid) {
    virtio_disk_rw(b, 0);
    b->valid = 1;
  }
  return b;
}

// Write b's contents to disk.  Must be locked.
void
bwrite(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("bwrite");
  virtio_disk_rw(b, 1);
}

// Release a locked buffer.
void
brelse(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("brelse");

  releasesleep(&b->lock);

  uint bno = bhash(b->dev, b->blockno);
  acquire(&bcache.bucket[bno].lock);
  b->refcnt--;
  if (b->refcnt == 0) {
    b->ticks = ticks;
  }
  release(&bcache.bucket[bno].lock);
}

void
bpin(struct buf *b) {
  uint bno = bhash(b->dev, b->blockno);
  acquire(&bcache.bucket[bno].lock);
  b->refcnt++;
  release(&bcache.bucket[bno].lock);
}

void
bunpin(struct buf *b) {
  uint bno = bhash(b->dev, b->blockno);
  acquire(&bcache.bucket[bno].lock);
  b->refcnt--;
  release(&bcache.bucket[bno].lock);
}


