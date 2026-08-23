#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "net.h"

// xv6's ethernet and IP addresses
static uint8 local_mac[ETHADDR_LEN] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static uint32 local_ip = MAKE_IP_ADDR(10, 0, 2, 15);

// qemu host's ethernet address.
static uint8 host_mac[ETHADDR_LEN] = { 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02 };

struct rx_pkt {
  char *buf;           // original kalloc'd page
  char *payload;       // pointer to UDP payload within buf
  int len;             // UDP payload length
  uint32 src_ip;       // host byte order
  uint16 src_port;     // host byte order
  struct rx_pkt *next;
};

struct sock {
  struct spinlock lock;
  int port;
  int count;           // number of queued packets
  struct rx_pkt *head;
  struct rx_pkt *tail;
  struct sock *next;
};

static struct sock *sockets = 0;
static struct spinlock sockets_lock;

void
netinit(void)
{
  initlock(&sockets_lock, "sockets_lock");
}

//
// bind(int port)
// prepare to receive UDP packets address to the port,
// i.e. allocate any queues &c needed.
//
uint64
sys_bind(void)
{
  int port;
  argint(0, &port);

  acquire(&sockets_lock);
  for(struct sock *s = sockets; s != 0; s = s->next){
    if(s->port == port){
      release(&sockets_lock);
      return -1; // already bound
    }
  }

  struct sock *s = (struct sock *)kalloc();
  if(s == 0){
    release(&sockets_lock);
    return -1;
  }
  memset(s, 0, PGSIZE);
  initlock(&s->lock, "sock");
  s->port = port;
  s->count = 0;
  s->head = s->tail = 0;
  s->next = sockets;
  sockets = s;

  release(&sockets_lock);
  return 0;
}

//
// unbind(int port)
// release any resources previously created by bind(port);
// from now on UDP packets addressed to port should be dropped.
//
uint64
sys_unbind(void)
{
  int port;
  argint(0, &port);

  acquire(&sockets_lock);
  struct sock **pp = &sockets;
  while(*pp != 0){
    struct sock *s = *pp;
    if(s->port == port){
      *pp = s->next;
      release(&sockets_lock);

      acquire(&s->lock);
      struct rx_pkt *p = s->head;
      while(p != 0){
        struct rx_pkt *next = p->next;
        kfree(p->buf);
        p = next;
      }
      release(&s->lock);
      kfree(s);
      return 0;
    }
    pp = &s->next;
  }
  release(&sockets_lock);
  return 0;
}

//
// recv(int dport, int *src, short *sport, char *buf, int maxlen)
// if there's a received UDP packet already queued that was
// addressed to dport, then return it.
// otherwise wait for such a packet.
//
// sets *src to the IP source address.
// sets *sport to the UDP source port.
// copies up to maxlen bytes of UDP payload to buf.
// returns the number of bytes copied,
// and -1 if there was an error.
//
// dport, *src, and *sport are host byte order.
// bind(dport) must previously have been called.
//
uint64
sys_recv(void)
{
  int dport;
  uint64 src_addr, sport_addr, buf_addr;
  int maxlen;

  argint(0, &dport);
  argaddr(1, &src_addr);
  argaddr(2, &sport_addr);
  argaddr(3, &buf_addr);
  argint(4, &maxlen);

  acquire(&sockets_lock);
  struct sock *s = 0;
  for(struct sock *cur = sockets; cur != 0; cur = cur->next){
    if(cur->port == dport){
      s = cur;
      break;
    }
  }
  release(&sockets_lock);

  if(s == 0)
    return -1;

  acquire(&s->lock);
  while(s->head == 0){
    if(killed(myproc())){
      release(&s->lock);
      return -1;
    }
    sleep(s, &s->lock);
  }

  struct rx_pkt *pkt = s->head;
  s->head = pkt->next;
  if(s->head == 0)
    s->tail = 0;
  s->count--;

  release(&s->lock);

  struct proc *p = myproc();
  int copylen = pkt->len < maxlen ? pkt->len : maxlen;

  if(copyout(p->pagetable, buf_addr, pkt->payload, copylen) < 0 ||
     copyout(p->pagetable, src_addr, (char *)&pkt->src_ip, sizeof(uint32)) < 0 ||
     copyout(p->pagetable, sport_addr, (char *)&pkt->src_port, sizeof(uint16)) < 0){
    kfree(pkt->buf);
    return -1;
  }

  kfree(pkt->buf);
  return copylen;
}

// This code is lifted from FreeBSD's ping.c, and is copyright by the Regents
// of the University of California.
static unsigned short
in_cksum(const unsigned char *addr, int len)
{
  int nleft = len;
  const unsigned short *w = (const unsigned short *)addr;
  unsigned int sum = 0;
  unsigned short answer = 0;

  /*
   * Our algorithm is simple, using a 32 bit accumulator (sum), we add
   * sequential 16 bit words to it, and at the end, fold back all the
   * carry bits from the top 16 bits into the lower 16 bits.
   */
  while (nleft > 1)  {
    sum += *w++;
    nleft -= 2;
  }

  /* mop up an odd byte, if necessary */
  if (nleft == 1) {
    *(unsigned char *)(&answer) = *(const unsigned char *)w;
    sum += answer;
  }

  /* add back carry outs from top 16 bits to low 16 bits */
  sum = (sum & 0xffff) + (sum >> 16);
  sum += (sum >> 16);
  /* guaranteed now that the lower 16 bits of sum are correct */

  answer = ~sum; /* truncate to 16 bits */
  return answer;
}

//
// send(int sport, int dst, int dport, char *buf, int len)
//
uint64
sys_send(void)
{
  struct proc *p = myproc();
  int sport;
  int dst;
  int dport;
  uint64 bufaddr;
  int len;

  argint(0, &sport);
  argint(1, &dst);
  argint(2, &dport);
  argaddr(3, &bufaddr);
  argint(4, &len);

  int total = len + sizeof(struct eth) + sizeof(struct ip) + sizeof(struct udp);
  if(total > PGSIZE)
    return -1;

  char *buf = kalloc();
  if(buf == 0){
    printf("sys_send: kalloc failed\n");
    return -1;
  }
  memset(buf, 0, PGSIZE);

  struct eth *eth = (struct eth *) buf;
  memmove(eth->dhost, host_mac, ETHADDR_LEN);
  memmove(eth->shost, local_mac, ETHADDR_LEN);
  eth->type = htons(ETHTYPE_IP);

  struct ip *ip = (struct ip *)(eth + 1);
  ip->ip_vhl = 0x45; // version 4, header length 4*5
  ip->ip_tos = 0;
  ip->ip_len = htons(sizeof(struct ip) + sizeof(struct udp) + len);
  ip->ip_id = 0;
  ip->ip_off = 0;
  ip->ip_ttl = 100;
  ip->ip_p = IPPROTO_UDP;
  ip->ip_src = htonl(local_ip);
  ip->ip_dst = htonl(dst);
  ip->ip_sum = in_cksum((unsigned char *)ip, sizeof(*ip));

  struct udp *udp = (struct udp *)(ip + 1);
  udp->sport = htons(sport);
  udp->dport = htons(dport);
  udp->ulen = htons(len + sizeof(struct udp));

  char *payload = (char *)(udp + 1);
  if(copyin(p->pagetable, payload, bufaddr, len) < 0){
    kfree(buf);
    printf("send: copyin failed\n");
    return -1;
  }

  e1000_transmit(buf, total);

  return 0;
}

void
ip_rx(char *buf, int len)
{
  // don't delete this printf; make grade depends on it.
  static int seen_ip = 0;
  if(seen_ip == 0)
    printf("ip_rx: received an IP packet\n");
  seen_ip = 1;

  if(len < sizeof(struct eth) + sizeof(struct ip) + sizeof(struct udp)){
    kfree(buf);
    return;
  }

  struct eth *eth = (struct eth *)buf;
  struct ip *ip = (struct ip *)(eth + 1);

  if(ip->ip_p != IPPROTO_UDP){
    kfree(buf);
    return;
  }

  struct udp *udp = (struct udp *)(ip + 1);
  uint16 dport = ntohs(udp->dport);
  uint16 sport = ntohs(udp->sport);
  uint32 src_ip = ntohl(ip->ip_src);
  uint16 ulen = ntohs(udp->ulen);

  if(ulen < sizeof(struct udp) || len < sizeof(struct eth) + sizeof(struct ip) + ulen){
    kfree(buf);
    return;
  }

  int payload_len = ulen - sizeof(struct udp);
  char *payload = (char *)(udp + 1);

  acquire(&sockets_lock);
  struct sock *s = 0;
  for(struct sock *cur = sockets; cur != 0; cur = cur->next){
    if(cur->port == dport){
      s = cur;
      break;
    }
  }
  release(&sockets_lock);

  if(s == 0){
    kfree(buf);
    return;
  }

  acquire(&s->lock);
  if(s->count >= 16){
    release(&s->lock);
    kfree(buf);
    return;
  }

  struct rx_pkt *pkt = (struct rx_pkt *)(buf + PGSIZE - sizeof(struct rx_pkt));

  pkt->buf = buf;
  pkt->payload = payload;
  pkt->len = payload_len;
  pkt->src_ip = src_ip;
  pkt->src_port = sport;
  pkt->next = 0;

  if(s->tail != 0){
    s->tail->next = pkt;
  } else {
    s->head = pkt;
  }
  s->tail = pkt;
  s->count++;

  wakeup(s);
  release(&s->lock);
}

//
// send an ARP reply packet to tell qemu to map
// xv6's ip address to its ethernet address.
// this is the bare minimum needed to persuade
// qemu to send IP packets to xv6; the real ARP
// protocol is more complex.
//
void
arp_rx(char *inbuf)
{
  static int seen_arp = 0;

  if(seen_arp){
    kfree(inbuf);
    return;
  }
  printf("arp_rx: received an ARP packet\n");
  seen_arp = 1;

  struct eth *ineth = (struct eth *) inbuf;
  struct arp *inarp = (struct arp *) (ineth + 1);

  char *buf = kalloc();
  if(buf == 0)
    panic("send_arp_reply");
  
  struct eth *eth = (struct eth *) buf;
  memmove(eth->dhost, ineth->shost, ETHADDR_LEN); // ethernet destination = query source
  memmove(eth->shost, local_mac, ETHADDR_LEN); // ethernet source = xv6's ethernet address
  eth->type = htons(ETHTYPE_ARP);

  struct arp *arp = (struct arp *)(eth + 1);
  arp->hrd = htons(ARP_HRD_ETHER);
  arp->pro = htons(ETHTYPE_IP);
  arp->hln = ETHADDR_LEN;
  arp->pln = sizeof(uint32);
  arp->op = htons(ARP_OP_REPLY);

  memmove(arp->sha, local_mac, ETHADDR_LEN);
  arp->sip = htonl(local_ip);
  memmove(arp->tha, ineth->shost, ETHADDR_LEN);
  arp->tip = inarp->sip;

  e1000_transmit(buf, sizeof(*eth) + sizeof(*arp));

  kfree(inbuf);
}

void
net_rx(char *buf, int len)
{
  struct eth *eth = (struct eth *) buf;

  if(len >= sizeof(struct eth) + sizeof(struct arp) &&
     ntohs(eth->type) == ETHTYPE_ARP){
    arp_rx(buf);
  } else if(len >= sizeof(struct eth) + sizeof(struct ip) &&
     ntohs(eth->type) == ETHTYPE_IP){
    ip_rx(buf, len);
  } else {
    kfree(buf);
  }
}
