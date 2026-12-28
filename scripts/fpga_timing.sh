#!/usr/bin/env bash
# How fast can the FPGA design's clock run? The design needs 156.25 MHz, which is
# 6.4 ns per cycle.
#
#   scripts/fpga_timing.sh [SET_W] [layouts]
#
# yosys turns the design into logic cells, and nextpnr places them on a real chip
# (Lattice ECP5-85F, which free tools support). Placement starts from a random
# layout, so the result varies: this tries several (4 by default) and shows them all.
# The best one counts, because only one layout is ever loaded onto a chip.
#
# The order table is much smaller here than in simulation, because this chip has far
# less memory than the ones used for trading.
#
# nextpnr: uv tool install yowasp-nextpnr-ecp5
set -euo pipefail
cd "$(dirname "$0")/.."
sets=${1:-11} layouts=${2:-4}
out=build/synth; mkdir -p "$out"  # inside the project: yowasp tools cannot see /tmp
sources="rtl/trader_pkg.sv $(ls rtl/*.sv | grep -v trader_pkg | tr '\n' ' ') rtl/synth/timing_top.sv"
if [ ! -s "$out/$sets.json" ] || [ -n "$(find rtl -name '*.sv' -newer "$out/$sets.json")" ]; then
  yosys -q -l "$out/yosys-$sets.log" -p "read_verilog -sv $sources; chparam -set SET_W $sets timing_top;
    synth_ecp5 -abc9 -top timing_top; tee -o $out/stat-$sets.txt stat; write_json $out/tmp.json" >/dev/null
  scripts/pack_ram_registers.py "$out/tmp.json" "$out/packed.json" > "$out/pack-$sets.txt"
  mv "$out/packed.json" "$out/$sets.json"
fi
echo "order table: $((8 << sets)) orders"
grep -E ' (LUT4|CCU2C|TRELLIS_FF|DP16KD|MULT18X18D|TRELLIS_DPR16X4)$' "$out/stat-$sets.txt"
cat "$out/pack-$sets.txt"

pnr=${NEXTPNR:-$(command -v nextpnr-ecp5 || command -v yowasp-nextpnr-ecp5 || true)}
if [ -z "$pnr" ]; then
  echo "nextpnr-ecp5 is not installed, so the design was not placed on a chip"
  exit 0
fi
place() {
  "$pnr" --85k --package CABGA381 --speed 8 --freq 156.25 --seed "$1" --timing-allow-fail ${PNR_ARGS:-} \
    --json "$out/$sets.json" --report "$out/report-$1.json" --detailed-timing-report -q \
    --log "$out/pnr-$1.log" >/dev/null 2>&1 || { echo "layout $1: nextpnr failed, see $out/pnr-$1.log"; return; }
  echo "layout $1: $(grep -oE '[0-9.]+ MHz \((PASS|FAIL)' "$out/pnr-$1.log" | tail -1 | tr -d '(')"
}
export -f place; export pnr out sets PNR_ARGS
seq "$layouts" | xargs -P 4 -I{} bash -c 'place {}' | sort -t: -k2 -rn
