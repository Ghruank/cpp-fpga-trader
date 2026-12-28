# cpp-fpga-trader

A small trading system that reads real Nasdaq market data and sends orders, built twice:
once in **C++ on Linux**, and once as an **FPGA design** in SystemVerilog, simulated clock
cycle by clock cycle. Both see the same packets and must make exactly the same decisions.

The project builds every step between a market update arriving and an order leaving,
measures it, checks it against real data, and then asks whether being fast makes money.

```
                      ┌─ C++: AF_XDP or socket → parser → book → trigger ─┐
ITCH data → replayer ─┤                                                    ├→ exchange → fills, P&L
           (UDP feed) └─ FPGA: parser → book → trigger → order frame ─────┘   simulator
                             ▲
                             └── settings, corrections, off switch ── slow software
```

**Status**

| | |
|---|---|
| FPGA against C++, 18 stocks, a whole trading day | 29,437,553 quotes and 448,696 orders, all identical¹ |
| C++ book against a simple reference book | the same 29,437,553 updates, 0 differences |
| FPGA reaction, last byte in to first byte out | 23 clock cycles, 147 ns at 156.25 MHz |
| FPGA clock, placed on a Lattice ECP5-85F | up to 167 MHz; 156.25 MHz is needed for 10 Gb/s² |
| Tests | 49, also run with address and undefined-behaviour sanitizers |

¹ Within the price range the FPGA tracks. ² Reported by the placement tool, for a smaller
order table; it has not run on a physical chip. See [What is simplified](#what-is-simplified).

**The measurements, trading results and what went wrong along the way are in
[docs/report.md](docs/report.md).**

## How it works

### 1. The market data

Nasdaq publishes every event on its exchange in a format called **ITCH**: an order was
added, partly traded, cancelled, replaced. It does not publish the order book itself.
Everyone who wants to know the best price has to rebuild the book from these events, and
the first to finish knows it first. The project uses Nasdaq's public sample file for
28 November 2025.

The messages travel in **MoldUDP64** packets over UDP, which can lose packets. So the feed
is sent twice, every message has a number, and whatever both copies lose can be requested
again. `src/net/mold.hpp` merges the two copies and repairs the gaps.

### 2. The order book

Two data structures do the work:

* **Orders by number** (`src/order_store.hpp`). Only the first message about an order says
  its stock, side and price. Later ones carry just a number, so each starts with a lookup.
* **Shares by price** (`src/levels.hpp`), one list per side of each stock. This gives the
  best bid (highest buying price) and best offer (lowest selling price).

Several implementations of each can be swapped and compared with `build/replay_bench` and
`build/latency_bench`.

### 3. The decision

The trigger (`src/trigger.hpp`, and again in `rtl/trigger.sv`) is deliberately simple. When
far more shares are waiting to buy than to sell, the price tends to rise next. So if one side
of the best price holds at least 4 times the shares of the other, and the spread is one
cent, it takes the smaller side. It fires once per imbalance and respects price and position
limits. The order is an **OUCH** message, Nasdaq's format for entering orders.

### 4. The two fast paths

**C++.** Packets arrive through a normal socket or through **AF_XDP**, where the kernel
places them in memory shared with the program, which then needs no system call to read them.
A small program inside the kernel (`bpf/feed_filter.bpf.c`) picks out the feed's packets.

**FPGA.** Eight bytes arrive every 6.4 ns, and the design can never ask the sender to wait:

| Module | Job |
|---|---|
| `itch_framer.sv` | Cuts packets into messages, which can start at any byte |
| `itch_decoder.sv` | Turns a message into an operation on the book |
| `order_hash.sv` | Works out where an order may be stored |
| `burst_fifo.sv` | Holds updates that arrive faster than the book handles them |
| `order_book.sv` | Order table, price ladder, and a bitmap to find the next best price |
| `trigger.sv` | The same decision as the C++ trigger |
| `order_tx.sv` | Sends the order as a complete Ethernet frame |

If a packet is missing or damaged, or a table overflows, the book may be wrong. The FPGA
then stops trading by itself, because software would react far too late.

### 5. Everything together

`src/hybrid_sim.cpp` runs the FPGA design against a simulated exchange, with software
supervising it: every 100 µs of market time it corrects the position after orders that did
not trade, adjusts the settings, and switches trading off when a loss limit is reached.

The **exchange simulator** (`src/sim/exchange.hpp`) works out what would have happened to
our orders. ITCH identifies every order, so for a resting order it knows exactly how many
shares are ahead in the queue. `src/backtest.cpp` uses it for four experiments: does the
signal predict anything, how much do honest queue positions matter, what is latency worth,
and do tuned settings survive on unseen data.

## Get started

This was built on Arch Linux. It needs a CPU core or two to spare, 2 GB of disk for the
first data file, and a C++23 compiler.

```sh
sudo pacman -S --needed cmake ninja clang gtest libbpf libxdp verilator yosys perf

cmake -S . -B build -G Ninja && ninja -C build
scripts/fetch_itch.sh                      # every stock until 09:32; downloads 400 MB
build/itch_filter AAPL,INTC,SPY < data/S112825.itch > data/tiny.itch   # sample for tests
cmake -S . -B build && ctest --test-dir build -j4
```

Without the data file, the tests that need real data are left out.

For the trading experiments, fetch the whole day for 18 stocks. This downloads 4.7 GB, keeps
only those stocks (about 1 GB), and resumes if interrupted:

```sh
scripts/fetch_itch.sh -n all -d -s SPY,QQQ,IWM,AAPL,MSFT,NVDA,AMD,INTC,CSCO,TSLA,AMZN,GOOGL,F,T,PFE,BAC,SOFI,MU
```

To place the FPGA design on a chip you also need nextpnr, which is not in the Arch
repositories: `uv tool install yowasp-nextpnr-ecp5`.

`cmake -S . -B build-asan -G Ninja -DSANITIZE=ON` makes a build that also catches memory
errors and undefined behaviour.

## Running it

```sh
build/replay data/S112825.itch AAPL 09:30:05       # a book at a moment in time
build/replay_bench data/S112825.itch --cpu 0       # compare data structures
build/latency_bench data/S112825.itch              # time per message, with the slow ones
build/jitter                                       # what interrupts a pinned core
scripts/net_run.sh socket data/tiny.itch --loss 0.05 --speed 0     # over a virtual network
sudo scripts/xdp_test.sh                           # the same with AF_XDP; needs root
build/fpga_replay data/tiny.itch --symbol INTC     # FPGA against C++, message by message
build/backtest data/S112825-symbols.itch signal    # or queue, latency, tune
build/hybrid_sim data/S112825-symbols.itch --symbol INTC           # everything combined
scripts/fpga_timing.sh 11 8                        # place the design with 8 random layouts
```

The network scripts run in private network namespaces and never touch the machine's own
network.

## How correctness is checked

* The fast order book is compared with a slow, simple one after every update.
* After a network run with lost packets, the engine's books and orders are compared with a
  direct replay of the file.
* Every quote and order from the FPGA is compared with the C++ engine, on real data and on
  random traffic.
* Faults (gaps, damaged packets, bursts that are too long) must make the FPGA stop trading.
* In the combined simulation, the FPGA's idea of its position must match the exchange's.

## What is where

| Part | Files |
|---|---|
| Decoding ITCH messages | `src/itch.hpp` |
| Order book | `src/order_store.hpp`, `src/levels.hpp`, `src/book_builder.hpp` |
| Trading decision, order format | `src/trigger.hpp`, `src/trading_core.hpp`, `src/ouch.hpp` |
| Feed protocol, loss recovery | `src/net/mold.hpp` |
| Sockets and AF_XDP | `src/net/udp.hpp`, `src/net/xdp_receiver.hpp`, `bpf/feed_filter.bpf.c` |
| Programs: exchange side, trader side | `src/feed_server.cpp`, `src/engine.cpp` |
| Exchange simulator, strategies | `src/sim/`, `src/backtest.cpp` |
| FPGA design | `rtl/` (start at `trader_top.sv`) |
| FPGA simulation and checking | `src/fpga/`, `src/fpga_replay.cpp` |
| Everything combined | `src/hybrid_sim.cpp` |
| Measurements | `bench/`, saved output in `results/` |

## What is simplified

* Orders travel in single UDP packets. Real OUCH uses a TCP session with logins.
* The FPGA stops when it misses a packet. Recovering would be the software's job, and is
  not built. The C++ engine does recover.
* The FPGA only tracks a range of 4,096 cents per stock. In 47 of the 29.4 million updates
  the true best price was outside it, and the FPGA used the best one inside.
* FPGA cycle counts are exact; nanoseconds assume a 156.25 MHz clock. Five of eight random
  layouts reach that. Time spent in the Ethernet hardware is not included.
* The order table (524,288 orders, about 35 Mbit) needs a large FPGA. The chip used for the
  clock speed is small, so there the table holds 16,384 orders and the queue 2,048 updates
  instead of 4,096. The full-size design was not placed.
* Before placement, `scripts/pack_ram_registers.py` moves registers into the memory blocks.
  The simulation runs the design as written, not that changed netlist.
* History does not react to our orders, so the simulator answers "would this have traded?"
  and not "how would others have responded?".
* Latencies come from a laptop with a virtual network cable. Compare them with each other,
  not with a trading firm's.
* The data is a single half day, far too little to conclude that a strategy works.
