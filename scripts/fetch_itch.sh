#!/usr/bin/env bash
# Fetch a Nasdaq ITCH 5.0 sample day, or just the start of one, and unpack it.
#
#   scripts/fetch_itch.sh                         first 400 MiB, every stock
#   scripts/fetch_itch.sh -n all -s AAPL,MSFT     whole day, only these stocks
#
#   -f FILE   remote file (default S112825-v50.txt.gz)
#   -n MIB    compressed MiB to fetch, or "all"
#   -s LIST   keep only these stocks (needs build/itch_filter)
#   -c N      parallel connections
#   -d        delete the compressed chunks afterwards
#
# The server is slow per connection, so the file is split into chunks fetched in
# parallel. Finished chunks are kept, so rerunning resumes where it stopped.
set -euo pipefail

file=S112825-v50.txt.gz mib=400 symbols="" conns=8 delete=0
while getopts f:n:s:c:d opt; do
  case $opt in
    f) file=$OPTARG ;; n) mib=$OPTARG ;; s) symbols=$OPTARG ;;
    c) conns=$OPTARG ;; d) delete=1 ;; *) exit 2 ;;
  esac
done
url="https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/$file"
root="$(cd "$(dirname "$0")/.." && pwd)"
parts="$root/data/parts-$file"
out="$root/data/${file%%-*}${symbols:+-symbols}.itch"
chunk=$((8 * 1024 * 1024))
mkdir -p "$parts"

total=$(curl -sSI --fail "$url" | tr -d '\r' | awk 'tolower($1)=="content-length:"{print $2}')
if [ "$mib" = all ] || [ $((mib * 1024 * 1024)) -ge "$total" ]; then
  want=$total whole=1
else
  want=$((mib * 1024 * 1024)) whole=0
fi
count=$(((want + chunk - 1) / chunk))
[ $whole = 1 ] || want=$((count * chunk))

fetch_chunk() {
  local i=$1 url=$2 parts=$3 chunk=$4 want=$5
  local path start end have
  path=$(printf '%s/%05d' "$parts" "$i")
  start=$((i * chunk))
  end=$((start + chunk < want ? start + chunk : want))
  for _ in $(seq 12); do
    have=$(stat -c %s "$path" 2>/dev/null || echo 0)
    [ "$have" -ge $((end - start)) ] && break
    curl -sS --fail --connect-timeout 15 --speed-limit 2000 --speed-time 20 \
      -r "$((start + have))-$((end - 1))" "$url" >>"$path" || sleep 3
  done
  [ "$(stat -c %s "$path")" -eq $((end - start)) ] || { echo "chunk $i is incomplete" >&2; return 1; }
}
export -f fetch_chunk
seq 0 $((count - 1)) |
  xargs -P "$conns" -I{} bash -c 'fetch_chunk "$@"' _ {} "$url" "$parts" "$chunk" "$want"

keep() { if [ -n "$symbols" ]; then "$root/build/itch_filter" "$symbols"; else cat; fi; }
log=$(mktemp)
seq 0 $((count - 1)) | xargs printf "$parts/%05d\n" | xargs cat |
  { gzip -dc 2>"$log" || true; } | keep >"$out.tmp"
# Cutting a gzip stream short makes gzip report "unexpected end of file" once it
# has written everything it could. That is expected for a prefix, never for a
# whole file, whose built-in checksum must also match.
if [ -s "$log" ] && { [ $whole = 1 ] || ! grep -q 'unexpected end of file' "$log"; }; then
  cat "$log" >&2; exit 1
fi
rm -f "$log"
mv "$out.tmp" "$out"
[ $delete = 0 ] || rm -r "$parts"
ls -l "$out"
