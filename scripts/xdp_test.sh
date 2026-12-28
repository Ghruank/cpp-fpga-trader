#!/usr/bin/env bash
# Compare normal sockets with AF_XDP on the same traffic, then test AF_XDP with
# packet loss. Takes about a minute and a half.
#
#   sudo scripts/xdp_test.sh
#
# Root is needed to load bpf/feed_filter.bpf.c into the kernel. It is attached to
# a virtual cable in a private namespace, never to a real network interface.
set -uo pipefail
cd "$(dirname "$0")/.."
file=${1:-data/tiny.itch}
window=(--from 09:29:58 --until 09:30:30)
for transport in socket xdp; do
  echo "=== $transport, market open in real time"
  scripts/net_run.sh $transport "$file" "${window[@]}"
  echo "exit $?"
done
echo "=== xdp, 5% loss on each feed"
scripts/net_run.sh xdp "$file" --speed 0 --loss 0.05 --until 09:31:00
echo "exit $?"
