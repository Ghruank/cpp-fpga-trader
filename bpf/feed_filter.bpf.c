// Runs in the kernel's network driver for every arriving packet, before the
// kernel has allocated anything for it. Feed packets go straight to our program's
// memory; everything else carries on to the normal network stack.
#include <linux/bpf.h>
#include <linux/if_ether.h>
#include <linux/in.h>
#include <linux/ip.h>
#include <linux/udp.h>

#include <bpf/bpf_endian.h>
#include <bpf/bpf_helpers.h>

struct {
  __uint(type, BPF_MAP_TYPE_XSKMAP);
  __uint(max_entries, 64);
  __type(key, __u32);
  __type(value, __u32);
} sockets SEC(".maps");

const volatile __u16 feed_port = 26400;

SEC("xdp")
int feed_filter(struct xdp_md *ctx) {
  void *data = (void *)(long)ctx->data;
  void *end = (void *)(long)ctx->data_end;

  struct ethhdr *eth = data;
  struct iphdr *ip = (void *)(eth + 1);
  struct udphdr *udp = (void *)(ip + 1);
  if ((void *)(udp + 1) > end) return XDP_PASS;
  if (eth->h_proto != bpf_htons(ETH_P_IP) || ip->protocol != IPPROTO_UDP) return XDP_PASS;
  // Only the common case: no IP options, and not a fragment.
  if (ip->ihl != 5 || (ip->frag_off & bpf_htons(0x3FFF))) return XDP_PASS;
  if (udp->dest != bpf_htons(feed_port)) return XDP_PASS;

  return bpf_redirect_map(&sockets, ctx->rx_queue_index, XDP_PASS);
}

char LICENSE[] SEC("license") = "GPL";
