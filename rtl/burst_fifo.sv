// A queue that is fast when nearly empty and deep when it has to be.
//
// Normally everything passes through the small queue in front, with no delay from
// the big memory. When that is full, new entries spill into block RAM, and move to
// the front as space appears there. Until the spill is empty again, every new entry
// has to go through it too, or it would overtake older ones.
//
// The decisions use counts that are a cycle old, always erring on the safe side: a few
// places stay unused, and the spill may be used a little longer than necessary.
module burst_fifo #(
    parameter int W        = 8,
    parameter int FRONT_AW = 4,
    parameter int SPILL_AW = 10
) (
    input  logic              clk,
    input  logic              rst,
    input  logic              push,
    input  logic [W-1:0]      din,
    input  logic              pop,
    output logic              valid,
    output logic [W-1:0]      head,
    output logic              overflow,  // a pulse: an entry was lost
    output logic [SPILL_AW:0] peak       // most entries ever in the spill
);
  typedef enum logic [2:0] {WAIT, READ, LOAD, CARRY, MOVE, REST} state_e;
  state_e state;

  logic [SPILL_AW:0] wr, rd, count;
  logic              spilling, waiting, spill_full, front_full, spill_we;
  logic [W-1:0]      rdata, ram_q, moved;
  assign spill_we = push && (spilling || front_full) && !spill_full;

  // Written a cycle later, which is still long before `waiting` makes anyone read it.
  logic                spill_we_q;
  logic [SPILL_AW-1:0] spill_waddr;
  logic [W-1:0]        spill_wdata;
  always_ff @(posedge clk) begin
    spill_we_q  <= spill_we;
    spill_waddr <= wr[SPILL_AW-1:0];
    spill_wdata <= din;
  end
  bram #(.W(W), .AW(SPILL_AW)) u_spill (
      .clk, .we(spill_we_q), .waddr(spill_waddr), .wdata(spill_wdata), .raddr(rd[SPILL_AW-1:0]),
      .rdata);

  // While `spilling`, only MOVE adds to the front queue, so the space seen in WAIT is
  // still there in MOVE.
  logic front_push, front_overflow, moving;
  assign front_push = moving || (push && !spilling && !front_full);
  fifo #(.W(W), .AW(FRONT_AW)) u_front (
      .clk, .rst, .push(front_push), .din(moving ? moved : din), .pop, .valid, .head,
      .nearly_full(front_full), .overflow(front_overflow));

  logic lost;
  assign overflow = lost || front_overflow;
  always_ff @(posedge clk) begin
    lost       <= push && (spilling || front_full) && spill_full;
    count      <= wr - rd;
    waiting    <= wr != rd;
    spill_full <= count > (SPILL_AW+1)'((1 << SPILL_AW) - 8);
    if (count > peak) peak <= count;
    if (spill_we) wr <= wr + 1'b1;
    ram_q   <= rdata;
    moved   <= ram_q;
    moving  <= state == CARRY;

    // Empty for certain: `waiting` is about the previous cycle, and nothing was added
    // since then.
    if (spill_we) spilling <= 1'b1;
    else if (state == WAIT && !waiting && !spill_we_q) spilling <= 1'b0;

    case (state)
      WAIT: if (waiting && !front_full) state <= READ;
      READ: state <= LOAD;
      LOAD: state <= CARRY;
      CARRY: state <= MOVE;
      MOVE: begin
        rd    <= rd + 1'b1;
        state <= REST;
      end
      default: state <= WAIT;  // `waiting` catches up with the new `rd`
    endcase
    if (rst) begin
      state    <= WAIT;
      wr       <= '0;
      rd       <= '0;
      count    <= '0;
      peak     <= '0;
      lost     <= 1'b0;
      spilling <= 1'b0;
      moving   <= 1'b0;
    end
  end
endmodule
