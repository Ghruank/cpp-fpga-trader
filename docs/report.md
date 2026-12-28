# Report

What was built, what was measured, and what went wrong on the way. How the system works is
in the [README](../README.md).

**In short**

* The FPGA design and the C++ engine agree on every one of 29.4 million quotes and 448,696
  orders, for 18 stocks over a whole trading day.
* The FPGA answers in 147 ns, against about 1,900 ns for the C++ path. The two are not
  measured the same way; see [section 4](#4-the-fpga).
* The FPGA design first reached half the clock speed it needs. It took a redesign to fix,
  and the early estimate had said it was fine.
* The trading strategy loses money at every setting and every speed, including zero latency.

**Conditions.** Software timings come from one laptop (Intel i7-1355U, plugged in, Arch
Linux), pinned to core 0 unless noted. The data is Nasdaq's public sample for 28 November
2025, a half day: trading ran from 9:30 to 13:00. Raw output is in [`results/`](../results).

## 1. The order book

Replaying the same real messages through two designs for the price levels:

| per message | time | instructions | cycles | cache misses | wrong branch guesses |
|---|---|---|---|---|---|
| sorted array, best price at the end | 89 ns | 582 | 351 | 6.9 | 2.1 |
| `std::map` | 125 ns | 225 | 502 | 8.9 | 3.4 |

The array is 1.4 times faster although it executes more than twice the instructions.
Walking an array is many simple steps that the CPU runs side by side. In a tree, the address
of the next node is only known once the current one has arrived from memory, so the CPU
waits.

Decoding a message takes about 7 ns and updating the book about 82. Decoding reads memory in
order, which the CPU fetches ahead of time; the update jumps to an unpredictable place in a
large table.

*This table's raw output was not saved, and the order store changed slightly afterwards. Run
`build/replay_bench data/S112825.itch --cpu 0` to repeat it.*

**The slow messages** matter more than the average, because they tend to come when the market
is busiest. Nanoseconds per message (`results/latency_fast_core.txt`):

| | median | 99% | worst |
|---|---|---|---|
| sorted array | 115 | 483 | 479,938 |
| the same, but always walking level by level | 113 | 807 | 500,648 |
| the same, with an order table that starts small | 107 | 431 | 52,256,702 |
| orders found by direct index, without hashing | 53 | 623 | 214,908 |
| `std::map` and `std::unordered_map` | 116 | 1,503 | 497,160 |

* A table that starts small has a good median and one message that takes 52 ms, when every
  order moves to a bigger table. An average hides that completely.
* Orders far from the best price made the array walk past thousands of levels. Switching to
  binary search after 16 steps cut the 99th percentile from 807 to 483 ns.
* Direct indexing halves the median, but only about a third of the order numbers belong to
  tracked orders, so most of the memory is wasted and it grows all day.

**Interruptions.** On an ordinary Linux system, a pinned core still loses about 1% of its
time to about 1,400 interruptions per second, mostly the kernel's timer. The typical one
costs 2.3 µs and the worst was 1.1 ms (`results/jitter_fast_core.txt`).

## 2. The network

The feed was sent over a virtual network cable between two private namespaces
(`results/network_socket.txt`, `results/network_af_xdp.txt`):

| nanoseconds | median | 99% |
|---|---|---|
| sent → seen by the program, socket | 1,535 | 9,855 |
| sent → seen by the program, AF_XDP | 1,071 | 4,671 |
| seen → books updated, socket run | 147 | 1,407 |
| seen → order sent, socket run | 1,871 | 44,543 |
| seen → order sent, AF_XDP run | 1,935 | 21,503 |

AF_XDP helps on the way in. After that, sending the order is by far the slowest step: it is
still an ordinary `sendto` call through the kernel. The order figures rest on only 137
orders, so their 99th percentile is rough.

**Loss.** With 5% of packets dropped at random on each of the two copies, 257 of 102,999
packets were lost on both, close to the 0.25% that chance predicts. They were requested
again, and the final books and orders matched a direct replay of the file.

## 3. Trading

These experiments cover 18 stocks from 9:35 to 12:55. Costs are $0.0030 per share taken and a
rebate of $0.0020 per share for resting orders.

**The signal is real, and small.** When 90% or more of the shares at the best prices are on
the buying side, the mid price is 0.28 cents higher one second later, on average. About a
quarter of that happens in the first millisecond (`results/backtest_signal.txt`). But the
spread is at least a cent, and taking a price costs half of it immediately.

**The strategy loses.** With a ratio of 4, holding for one second and reacting in 1 µs, it
loses 0.78 cents per share traded, of which 0.30 are fees. It loses at all 20 settings
tried, before fees as well as after. Choosing the best setting on the first half of the day
picked the one that trades least, and that one lost $6,673 on the second half
(`results/backtest_tune.txt`).

**What speed is worth** (`results/backtest_latency.txt`):

| reaction time | orders that find shares | price move after 1 s, cents per share |
|---|---|---|
| 0 | 89.6% | -0.172 |
| 1 µs | 89.1% | -0.180 |
| 10 µs | 86.8% | -0.202 |
| 50 µs | 71.2% | -0.281 |
| 100 µs | 68.1% | -0.307 |
| 1 ms | 58.6% | -0.400 |
| 10 ms | 51.8% | -0.468 |

The first microsecond is worth about 0.008 cents per share. The steepest loss is between 10
and 50 µs, probably because that is when other traders' orders arrive. Speed improves every
trade a little, but it does not turn a losing strategy into a winning one. Total profit is
misleading here: slow orders miss more often, and since the average trade loses, missing
helps.

**Queue positions matter.** Many backtests assume a resting order fills as soon as anyone
trades at its price. Compared with exact queue positions, that shortcut trades 2.2 times as
many shares, and changes the result of a simple market maker from a loss of $4,026 to one of
$26,973 (`results/backtest_queue.txt`). It is not wrong in one predictable direction: in some
stocks the shortcut looks better per share, in others worse.

## 4. The FPGA

**Result.** The first byte of the order leaves 23 clock cycles, or 147 ns, after the last byte
of the message arrives. That is the typical and also the shortest time in all 18 stocks.
Longer times come from waiting behind a burst; the longest was 4,643 cycles, about 30 µs,
in NVIDIA (`results/fpga_full_day.txt`).

The comparison with 1,900 ns for the C++ path is only a rough one. The software was measured
from the moment it saw the packet until its send call was done. The FPGA figure is simulated,
and leaves out the Ethernet hardware on both sides, which adds to it.

**What the first full day broke.** Every test passed on two minutes of three stocks. The first
full day then hit two limits:

* The queue in front of the book held 64 updates. NVIDIA's worst burst needed 748.
* The order table held 131,072 orders. NVIDIA had 235,020 open at once and Tesla 132,088.
  Amazon lost orders with only 87,105 open, because a hash table fails before it is
  completely full.

In each case the FPGA noticed and stopped trading, as intended. It now holds 4,096 updates and
524,288 orders. The worst burst with the final design is 1,283.

**The clock speed.** Data at 10 Gb/s needs 156.25 MHz, or 6.4 ns per cycle. Synthesis
estimated the slowest step of the 12-cycle design at 5.6 ns. Placed on a chip, it took
12.8 ns. The estimate left out the time to read a memory and knew little about the wires,
and in many of the slowest paths the signal spends most of its time travelling.

| design | cycles to the order | best placed clock | layouts tried |
|---|---|---|---|
| first full-day version | 12 | 78 MHz | 1 |
| shorter steps, hashing before the queue | 20 | 113 MHz | 2 |
| more registers on the slowest paths | 21 | 124 MHz | 3 |
| registers on the memories' write side | 21 | 139 MHz | 4 |
| registers packed into the memories | 21 | 136 MHz | 4 |
| an extra cycle to travel after each memory | 23 | 153 MHz | 4 |
| last slow paths shortened | 23 | **167 MHz** | 8 |

Placement starts from a random layout, so results vary and more tries help: the eight layouts
of the final design range from 148 to 167 MHz, and five are fast enough
(`results/fpga_synthesis.txt`). At the clock each can run, the longer design is even slightly
quicker: 12 cycles at 78 MHz take 154 ns, 23 at 156.25 MHz take 147. The price is that each
update keeps the book busy for longer, so bursts pile up higher.

It uses about 4,500 lookup tables, 6,600 registers and 110 memory blocks on a Lattice
ECP5-85F, with an order table of 16,384 orders.

## 5. Everything together

The FPGA design traded against the simulated exchange for the whole day, with software
supervising it, in six runs on five stocks. In every run, the position the FPGA believed it
had matched the exchange's (`results/hybrid_full_day.txt`).

* From the first byte of a packet arriving to the order leaving takes 225 ns at the median.
  That includes the time the packet itself needs to arrive.
* A $200 loss limit switched trading off after 81 seconds in Intel and after 7 in NVIDIA.
  NVIDIA had lost $246 by then: software checks every 100 µs, and positions still have to be
  closed. A limit like this reduces losses but does not cap them exactly.

## 6. What this does not show

* The FPGA design has never run on a physical chip, and the full-size order table was
  simulated but not placed.
* The final design was compared over the whole day with each stock's messages on their own.
  With several stocks mixed in one feed, it was compared on two minutes of three stocks.
* In 47 of the 29.4 million updates, the true best price was outside the range the FPGA
  tracks. There it was compared with the best price inside the range.
* One half day of data says nothing reliable about profits, and other traders do not react to
  our orders in the simulation.
