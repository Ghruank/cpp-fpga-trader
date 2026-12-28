#!/usr/bin/env bash
# Run the feed server and the engine on two ends of a virtual network cable.
#
#   scripts/net_run.sh socket FILE [server options] [-- engine options]
#   sudo scripts/net_run.sh xdp FILE [server options] [-- engine options]
#
# Everything happens in private network namespaces: the machine's own network is
# never touched, and the kernel removes it all when this script exits. AF_XDP
# needs real root, because it loads a program into the kernel.
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
build=${BUILD_DIR:-$root/build}
[ $# -ge 2 ] || { sed -n '2,6p' "$0"; exit 2; }

if [ -z "${TRADER_INSIDE:-}" ]; then
  export TRADER_INSIDE=1
  # Real root needs no user namespace, and inside one it could not read files
  # that belong to other users.
  [ "$(id -u)" != 0 ] || exec unshare --net --mount "$0" "$@"
  [ "$1" != xdp ] || { echo "AF_XDP needs root: run this with sudo" >&2; exit 1; }
  exec unshare --user --map-root-user --net --mount "$0" "$@"
fi

transport=$1 file=$2; shift 2
server_args=() engine_args=()
while [ $# -gt 0 ] && [ "$1" != -- ]; do server_args+=("$1"); shift; done
[ $# -gt 0 ] && shift && engine_args=("$@")

mount -t tmpfs none /run            # a private place for "ip netns" to keep state
ip netns add trader
ip link add name exch0 type veth peer name trade0 netns trader
ip addr add 10.77.0.1/24 dev exch0
ip link set lo up
ip link set exch0 up
ip -n trader addr add 10.77.0.2/24 dev trade0
ip -n trader link set lo up
ip -n trader link set trade0 up

stamps=$(mktemp -p /dev/shm trader.XXXXXX)
log=$(mktemp)
engine_pid=""
trap 'kill $engine_pid 2>/dev/null || true; rm -f "$stamps" "$log"' EXIT

# Fast cores for the two busy loops; the service thread gets a slow one.
ip netns exec trader "$build/engine" --transport "$transport" --interface trade0 \
  --local 10.77.0.2 --server 10.77.0.1 --stamps "$stamps" --cpu "${ENGINE_CPU:-0}" \
  --check "$file" "${engine_args[@]}" >"$log" 2>&1 &
engine_pid=$!
for _ in $(seq 100); do
  grep -q ready "$log" && break
  kill -0 $engine_pid 2>/dev/null || { cat "$log"; exit 1; }
  sleep 0.1
done

"$build/feed_server" "$file" --local 10.77.0.1 --stamps "$stamps" \
  --cpu "${SERVER_CPU:-2}" --service-cpu "${SERVICE_CPU:-4}" "${server_args[@]}"
status=0
wait $engine_pid || status=$?
engine_pid=""
cat "$log"
exit $status
