#!/usr/bin/env python3
"""Moves registers into the block RAMs that feed them.

    pack_ram_registers.py IN.json OUT.json

Every block RAM on the ECP5 has optional registers at its outputs. Using them
instead of ordinary ones saves the long way from the memory to a logic cell, and
the design behaves exactly the same. Commercial tools do this by themselves; yosys
does not.

A memory is only changed if every output in use goes to one plain register and
nowhere else: same clock, always enabled, never reset.
"""
import collections
import json
import sys


def is_plain(ff, ram_clock):
    p, c = ff["parameters"], ff["connections"]
    return (ff["type"] == "TRELLIS_FF" and c["CLK"] == ram_clock and p.get("CLKMUX", "CLK") == "CLK"
            and p.get("CEMUX", "1").strip() == "1" and p.get("LSRMUX", "LSR") == "LSR"
            and c.get("LSR", ["0"]) == ["0"] and p.get("REGSET", "RESET") == "RESET" and "M" not in c)


def main(source, target):
    with open(source) as f:
        design = json.load(f)
    top = next(m for m in design["modules"].values() if int(m["attributes"].get("top", "0"), 2))
    cells = top["cells"]

    loads = collections.defaultdict(list)  # net -> [(cell, port)]
    for name, cell in cells.items():
        for port, bits in cell["connections"].items():
            if cell["port_directions"][port] == "input":
                for bit in bits:
                    loads[bit].append((name, port))
    for name, port in top["ports"].items():
        for bit in port["bits"]:
            if port["direction"] != "input":
                loads[bit].append((None, name))

    changed = moved = 0
    kept = []
    rams = [(n, c) for n, c in cells.items() if c["type"] == "DP16KD"]
    for name, ram in rams:
        wide = int(ram["parameters"]["DATA_WIDTH_B"], 2) == 36  # then both halves are one port
        for sides in (["AB"] if wide else ["A", "B"]):
            used = [(p, bits[0]) for p, bits in ram["connections"].items()
                    if p[:2] == "DO" and p[2] in sides and bits and loads[bits[0]]]
            if not used:
                continue
            clock = ram["connections"]["CLKB" if wide else "CLK" + sides]
            registers = {}
            for port, net in used:
                if len(loads[net]) == 1 and loads[net][0][1] == "DI" and is_plain(cells[loads[net][0][0]], clock):
                    registers[port] = loads[net][0][0]
            if len(registers) != len(used) or any(ram["parameters"]["REGMODE_" + s] != "NOREG" for s in sides):
                kept.append(name)
                continue
            for port, register in registers.items():
                ram["connections"][port] = cells.pop(register)["connections"]["Q"]
            for s in sides:
                ram["parameters"]["REGMODE_" + s] = "OUTREG"
                ram["connections"]["OCE" + s] = ["1"]
            changed += 1
            moved += len(registers)

    with open(target, "w") as f:
        json.dump(design, f)
    print(f"moved {moved} registers into {changed} of {len(rams)} block RAMs")
    if kept:
        print("not possible for:", ", ".join(kept[:5]), "..." if len(kept) > 5 else "")


if __name__ == "__main__":
    main(*sys.argv[1:])
