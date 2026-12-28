// One stock's order book, reduced to the question "what is the best bid and offer?"
//
// Three structures, all in on-chip memory:
//  * an order table: reference number -> side, price, shares. Each order has two
//    possible places, in two halves of the table, and goes to the emptier one.
//    With a single choice, unlucky places overflow when the table is half empty.
//    `order_hash` works out the places before an update gets here.
//  * a price ladder: total shares at each of 4096 one-cent steps, per side
//  * a two-level bitmap of the non-empty steps, so the next best price after the
//    current one empties is found in a few steps and not by scanning
//
// Orders priced outside the 4096-cent window are remembered but not on the ladder.
//
// An update takes 12 cycles. If the best price emptied, finding the next one takes 7
// more, or 13 if it is far away. A replace is a removal and an insertion, so it takes
// two passes. Bursts wait in the queue in front of this module.
//
// Every step is short on purpose. A read takes three cycles after the address: one for
// the memory, one for a register at its output (which can be inside the memory block),
// and one for the way across the chip, since large memories are spread out. Most
// registers are written in every cycle, whether or not the value is needed, because
// "write only now" signals to hundreds of registers are slow. This works because their
// inputs do not change until after the step that uses them.
module order_book #(
    parameter int SET_W = 16  // two halves of 2^SET_W sets of 4: 524,288 orders
) (
    input  logic        clk,
    input  logic        rst,
    input  logic [31:0] base_price,

    input  logic        op_valid,
    input  trader_pkg::book_op_t    op_in,
    input  logic [1:0][SET_W-1:0] ref_sets,  // where op_in.ref_num may be
    input  logic [1:0][SET_W-1:0] new_sets,  // where op_in.new_ref may go
    output logic        op_ready,

    // The quote keeps its value for at least 10 cycles after `quote_valid`.
    output logic             quote_valid,  // a pulse for every finished book update
    output trader_pkg::quote_t           quote,
    output logic [trader_pkg::SEQ_W-1:0] quote_seq,
    output logic             market_open,

    output logic        ready,        // memories have been cleared after reset
    output logic        table_full,   // pulses: from here on the book is wrong
    output logic        unknown_ref
);
  localparam int HALF  = 4;         // ways in each half
  localparam int WAYS  = 2 * HALF;
  localparam int TAG_W = trader_pkg::REF_W - SET_W;
  localparam int ENTRY_W = 1 + TAG_W + 1 + 1 + trader_pkg::IDX_W + trader_pkg::SHARE_W;
  // Long enough to clear the largest of the memories.
  localparam int CLEAR_W = (SET_W > trader_pkg::IDX_W + 1) ? SET_W : trader_pkg::IDX_W + 1;

  typedef struct packed {
    logic               used;
    logic [TAG_W-1:0]   tag;
    logic               side;
    logic               on_ladder;
    logic [trader_pkg::IDX_W-1:0]   idx;
    logic [trader_pkg::SHARE_W-1:0] shares;
  } entry_t;

  typedef enum logic [4:0] {
    CLEAR, IDLE,
    // One pass: remove shares from an order, or insert one.
    READ, GET, CARRY, MATCH, PICK, DECIDE, STORE, LEVEL_GET, LEVEL_CARRY, ADD, COMMIT,
    // The best price emptied. First the bitmap word, then the bit in it, then its shares.
    WORD_1, WORD_2, WORD_ADDR, WORD_READ, WORD_GET, WORD_CARRY, BIT_1, BIT_2,
    BEST_ADDR, BEST_READ, BEST_GET, BEST_CARRY, BEST_SET
  } state_e;
  state_e state, next;
  logic   idle, committing;  // the same as comparing `state`, but ready in advance

  trader_pkg::book_op_t op;
  logic [1:0][SET_W-1:0] op_ref_sets, op_new_sets;
  logic     adding;       // the current pass inserts an order
  logic     second_pass;  // the insertion of a replace is still to come; known by GET
  logic     emptied, pass_done;
  always_ff @(posedge clk) second_pass <= op.op == trader_pkg::OP_REPLACE && !adding;

  // ---- order table ----
  logic [1:0][SET_W-1:0]   tbl_raddr, tbl_waddr;  // one per half
  logic [WAYS-1:0]         tbl_we;
  entry_t                  tbl_wdata;
  logic [WAYS*ENTRY_W-1:0] tbl_rdata, tbl_ram_q, tbl_q;
  for (genvar w = 0; w < WAYS; w++) begin : g_way
    bram #(.W(ENTRY_W), .AW(SET_W)) u_way (
        .clk, .we(tbl_we[w]), .waddr(tbl_waddr[w/HALF]), .wdata(tbl_wdata),
        .raddr(tbl_raddr[w/HALF]), .rdata(tbl_rdata[w*ENTRY_W+:ENTRY_W]));
  end
  // Read throughout the pass. The result changes only once the pass writes to it.
  // (For a new order, both places are the same.)
  always_ff @(posedge clk)
    if (idle) tbl_raddr <= ref_sets;
    else if (state == ADD) tbl_raddr <= op_new_sets;  // in case there is a second pass

  // ---- price ladder ----
  // Its write port and that of the bitmap have registers in front, so they write in
  // the cycle after COMMIT. The next read is at least two cycles later.
  logic               ladder_we;
  logic [trader_pkg::IDX_W:0]     lvl_raddr, lvl_waddr;  // {side, index}
  logic [trader_pkg::LEVEL_W-1:0] lvl_rdata, lvl_wdata, lvl_ram_q, lvl_q;
  bram #(.W(trader_pkg::LEVEL_W), .AW(trader_pkg::IDX_W + 1)) u_ladder (
      .clk, .we(ladder_we), .waddr(lvl_waddr), .wdata(lvl_wdata), .raddr(lvl_raddr),
      .rdata(lvl_rdata));

  // ---- bitmap ----
  logic [1:0][63:0] summary;        // per side: which words are not zero
  logic [6:0]       word_waddr, word_raddr;  // {side, index[11:6]}
  logic [63:0]      word_wdata, word_rdata;
  bram #(.W(64), .AW(7)) u_words (
      .clk, .we(ladder_we), .waddr(word_waddr), .wdata(word_wdata), .raddr(word_raddr),
      .rdata(word_rdata));

  // Highest set bit of 8.
  function automatic logic [2:0] highest8(input logic [7:0] x);
    highest8[2] = |x[7:4];
    highest8[1] = |x[7:6] || (x[5:4] == '0 && |x[3:2]);
    highest8[0] = x[7] || (!x[6] && x[5]) || (!x[6] && !x[4] && x[3]) ||
                  (!x[6] && !x[4] && !x[2] && x[1]);
  endfunction

  // Highest set bit of 64 for bids, lowest for asks, in two cycles: first the answer
  // within each group of 8, then which group. Searching from the other end is the same
  // as flipping the word. There is one of these for the summary and one for a word.
  logic                 a_side;
  logic [63:0]          word_ram_q, a_word;  // from memory
  logic [63:0]          rest;     // or, if there is one: the word after this update
  logic                 use_rest;
  logic [1:0][63:0]     find_in;
  logic [1:0][7:0]      find_any;
  logic [1:0][7:0][2:0] find_bit;
  logic [1:0][5:0]      find_out;
  always_comb begin
    for (int i = 0; i < 64; i++) begin
      find_in[0][i] = a_side ? summary[1][63-i] : summary[0][i];
      find_in[1][i] = use_rest ? (a_side ? rest[63-i] : rest[i])
                               : (a_side ? a_word[63-i] : a_word[i]);
    end
    for (int k = 0; k < 2; k++)
      find_out[k] = {highest8(find_any[k]), find_bit[k][highest8(find_any[k])]} ^ {{3{a_side}}, 3'd0};
  end
  always_ff @(posedge clk)
    for (int k = 0; k < 2; k++)
      for (int g = 0; g < 8; g++) begin
        find_any[k][g] <= |find_in[k][8*g+:8];
        find_bit[k][g] <= highest8(find_in[k][8*g+:8]) ^ {3{a_side}};
      end

  // ---- price to window index: (price - base) / 100, exact ----
  // Ready well before DECIDE needs it.
  logic [32:0] p0_offset, p1_offset;
  logic        p2_in_range, p3_in_range;
  logic [16:0] p2_quarter, p3_quarter, p3_check;
  logic [34:0] p2_product;
  logic [trader_pkg::IDX_W-1:0] p2_idx, p3_idx;
  assign p2_idx = p2_product[33:22];
  always_ff @(posedge clk) begin
    p0_offset   <= {1'b0, op.price} - {1'b0, base_price};
    p1_offset   <= p0_offset;
    p2_in_range <= p1_offset < 33'd409600 && p1_offset[1:0] == 2'd0;
    p2_quarter  <= p1_offset[18:2];
    p2_product  <= p1_offset[18:2] * 18'd167773;  // divides by 25, exactly, for 17-bit inputs
    p3_in_range <= p2_in_range;
    p3_quarter  <= p2_quarter;
    p3_idx      <= p2_idx;
    p3_check    <= {1'b0, p2_idx, 4'd0} + {2'b0, p2_idx, 3'd0} + {5'd0, p2_idx};  // times 25
  end
  logic p3_on_ladder;  // a whole number of cents, and inside the window
  assign p3_on_ladder = p3_in_range && p3_quarter == p3_check;

  // ---- MATCH and PICK: find the order, or a free place for it ----
  localparam int TAG_HI = TAG_W / 2, TAG_LO = TAG_W - TAG_HI;  // compared separately
  logic [WAYS-1:0]     used, match_hi, match_lo, match, ins_way;
  assign match = match_hi & match_lo;
  logic [1:0][HALF-1:0] free_way;    // one free way in each half, one-hot
  logic [1:0][2:0]     used_count;
  logic                hit, has_free;
  entry_t              found, found_next;
  always_comb begin
    for (int w = 0; w < WAYS; w++) used[w] = tbl_q[w*ENTRY_W+ENTRY_W-1];  // the top bit
    found_next = '0;
    for (int w = 0; w < WAYS; w++)
      found_next = found_next | (tbl_q[w*ENTRY_W+:ENTRY_W] & {ENTRY_W{match[w]}});
  end
  always_ff @(posedge clk) begin
    tbl_ram_q <= tbl_rdata;
    tbl_q     <= tbl_ram_q;
    // MATCH
    for (int w = 0; w < WAYS; w++) begin  // the tag comes right after `used`
      match_hi[w] <= used[w] && tbl_q[w*ENTRY_W+ENTRY_W-1-TAG_HI+:TAG_HI] ==
                                op.ref_num[trader_pkg::REF_W-1-:TAG_HI];
      match_lo[w] <= tbl_q[w*ENTRY_W+ENTRY_W-1-TAG_W+:TAG_LO] == op.ref_num[SET_W+:TAG_LO];
    end
    for (int h = 0; h < 2; h++) begin
      used_count[h] <= {2'd0, used[h*HALF]} + {2'd0, used[h*HALF+1]} + {2'd0, used[h*HALF+2]} +
                       {2'd0, used[h*HALF+3]};
      free_way[h]   <= ~used[h*HALF+:HALF] & (used[h*HALF+:HALF] + 1'b1);  // lowest zero
    end
    // PICK
    hit      <= match != '0;
    found    <= found_next;
    has_free <= !(used_count[0][2] && used_count[1][2]);  // a half holds 4
    ins_way  <= (used_count[1] < used_count[0]) ? {free_way[1], 4'd0} : {4'd0, free_way[0]};
  end

  // ---- DECIDE and STORE: what this pass does, and the order table ----
  logic                a_on_ladder, a_all;   // the whole order goes
  logic [trader_pkg::IDX_W-1:0]    a_idx;
  logic [trader_pkg::SHARE_W-1:0]  a_left, a_shares;
  logic [63:0]         a_mask;              // the bit of a_idx in its bitmap word, by ADD
  logic [7:0]          mask_group, mask_bit;
  logic [CLEAR_W-1:0]  clear_addr;
  logic                decided_side;
  logic [trader_pkg::IDX_W-1:0]    decided_idx;
  // The side of a replacement is not in the message, but the order it replaces had one,
  // and `a_side` still has it from the first pass.
  assign decided_side = !adding ? found.side : (op.op == trader_pkg::OP_REPLACE) ? a_side : op.flag;
  assign decided_idx  = adding ? p3_idx : found.idx;
  always_ff @(posedge clk) begin
    if (state == DECIDE) begin  // these are needed until the end of the pass
      a_side      <= decided_side;
      a_on_ladder <= adding ? p3_on_ladder : found.on_ladder;
      a_idx       <= decided_idx;
    end
    a_all       <= op.op != trader_pkg::OP_REDUCE || op.shares >= found.shares;
    a_left      <= found.shares - op.shares;

    a_shares <= (adding || !a_all) ? op.shares : found.shares;
    mask_group <= 8'd1 << a_idx[5:3];
    mask_bit   <= 8'd1 << a_idx[2:0];
    for (int i = 0; i < 64; i++) a_mask[i] <= mask_group[i[5:3]] && mask_bit[i[2:0]];
    tbl_we   <= (state == CLEAR) ? '1 : (state != STORE) ? '0 : adding ? ins_way : match;
    if (state == CLEAR) begin
      tbl_waddr <= {2{clear_addr[SET_W-1:0]}};
      tbl_wdata <= '0;
    end else if (adding) begin
      tbl_waddr <= op_new_sets;
      tbl_wdata <= {1'b1, op.new_ref[trader_pkg::REF_W-1:SET_W], a_side, a_on_ladder, a_idx, op.shares};
    end else begin
      tbl_waddr <= op_ref_sets;
      tbl_wdata <= {!a_all, found.tag, found.side, found.on_ladder, found.idx, a_left};
    end
  end

  // ---- ADD and COMMIT: the price ladder ----
  logic [1:0]              best_valid;  // index 0 is the bid, 1 the ask
  logic [1:0][trader_pkg::IDX_W-1:0]   best_idx;
  logic [1:0][trader_pkg::LEVEL_W-1:0] best_shares;
  logic                a_better, a_is_best;  // against the best price so far
  logic                a_alive, alive_hi, alive_mid, alive_lo;  // the price still has shares
  logic                a_others;             // so do others in the same bitmap word
  logic [trader_pkg::LEVEL_W-1:0] a_new, a_wide;
  logic [63:0]         word_new;
  assign a_wide   = {{(trader_pkg::LEVEL_W-trader_pkg::SHARE_W){1'b0}}, a_shares};
  assign word_new = a_alive ? a_word | a_mask : a_word & ~a_mask;
  always_ff @(posedge clk) begin
    lvl_ram_q <= lvl_rdata;
    lvl_q     <= lvl_ram_q;
    word_ram_q <= word_rdata;
    a_word    <= word_ram_q;
    rest      <= word_new;
    use_rest  <= committing;
    a_better  <= !best_valid[a_side] ||
                 (a_side ? a_idx < best_idx[a_side] : a_idx > best_idx[a_side]);
    a_is_best <= best_valid[a_side] && a_idx == best_idx[a_side];
    a_new     <= adding ? lvl_q + a_wide : lvl_q - a_wide;
    alive_hi  <= lvl_q[trader_pkg::LEVEL_W-1:trader_pkg::SHARE_W] != '0;
    alive_mid <= adding ? (lvl_q[trader_pkg::SHARE_W-1:10] | a_shares[trader_pkg::SHARE_W-1:10]) != '0
                        : lvl_q[trader_pkg::SHARE_W-1:10] != a_shares[trader_pkg::SHARE_W-1:10];
    alive_lo  <= adding ? (lvl_q[9:0] | a_shares[9:0]) != '0 : lvl_q[9:0] != a_shares[9:0];
    a_others  <= (a_word & ~a_mask) != '0;
  end
  assign a_alive   = alive_hi || alive_mid || alive_lo;
  assign emptied   = a_on_ladder && a_is_best && !a_alive;
  assign pass_done = (committing && !emptied) || state == BEST_SET;

  // ---- memory addresses ----
  logic [5:0]    f_word;
  logic [trader_pkg::IDX_W-1:0] f_idx;
  logic          f_any;
  always_ff @(posedge clk) begin
    // The same values as a_side with a_idx, or with f_word and f_idx, but in registers
    // of their own that can sit next to the memories.
    if (state == DECIDE) begin
      lvl_raddr  <= {decided_side, decided_idx};
      word_raddr <= {decided_side, decided_idx[11:6]};
    end
    if (state == WORD_ADDR) word_raddr[5:0] <= f_word;
    if (state == BEST_ADDR) lvl_raddr[trader_pkg::IDX_W-1:0] <= f_idx;

    ladder_we  <= state == CLEAR || (committing && a_on_ladder);
    lvl_waddr  <= (state == CLEAR) ? clear_addr[trader_pkg::IDX_W:0] : {a_side, a_idx};
    lvl_wdata  <= (state == CLEAR) ? '0 : a_new;
    word_waddr <= (state == CLEAR) ? clear_addr[6:0] : {a_side, a_idx[11:6]};
    word_wdata <= (state == CLEAR) ? '0 : word_new;
  end

  always_comb begin
    quote.bid_valid  = best_valid[0];
    quote.bid_idx    = best_idx[0];
    quote.bid_shares = best_shares[0];
    quote.ask_valid  = best_valid[1];
    quote.ask_idx    = best_idx[1];
    quote.ask_shares = best_shares[1];
  end
  logic in_session, stock_trading;
  assign market_open = in_session && stock_trading;
  assign op_ready    = idle;
  assign ready       = state != CLEAR;

  // ---- the sequence of steps ----
  logic cleared;
  logic failed;  // the order does not exist, or there is no place for a new one
  assign failed = adding ? !has_free : !hit;
  always_comb begin
    next = state;
    case (state)
      CLEAR:     if (cleared) next = IDLE;
      IDLE:      if (op_valid) next = READ;
      READ:      next = (op.op == trader_pkg::OP_SESSION || op.op == trader_pkg::OP_HALT) ? IDLE : GET;
      GET:       next = CARRY;
      CARRY:     next = MATCH;
      MATCH:     next = PICK;
      PICK:      next = DECIDE;
      DECIDE:    next = failed ? IDLE : STORE;
      STORE:     next = LEVEL_GET;
      LEVEL_GET: next = LEVEL_CARRY;
      LEVEL_CARRY: next = ADD;
      ADD:       next = COMMIT;
      // Often the next best price is in the same word, which we already have.
      COMMIT:    next = !emptied ? (second_pass ? READ : IDLE) : a_others ? BIT_1 : WORD_1;
      WORD_1:    next = WORD_2;
      WORD_2:    next = WORD_ADDR;
      WORD_ADDR: next = WORD_READ;
      WORD_READ: next = WORD_GET;
      WORD_GET:  next = WORD_CARRY;
      WORD_CARRY: next = BIT_1;
      BIT_1:     next = BIT_2;
      BIT_2:     next = BEST_ADDR;
      BEST_ADDR: next = BEST_READ;
      BEST_READ: next = BEST_GET;
      BEST_GET:  next = BEST_CARRY;
      BEST_CARRY: next = BEST_SET;
      BEST_SET:  next = second_pass ? READ : IDLE;
      default:   next = CLEAR;
    endcase
  end

  // One bit per bitmap word: where COMMIT has to update the summary.
  logic [1:0][63:0] slot;
  logic [15:0]      slot_group;
  logic [7:0]       slot_bit;
  always_ff @(posedge clk) begin
    slot_group <= a_on_ladder ? 16'd1 << {a_side, a_idx[11:9]} : 16'd0;
    slot_bit   <= 8'd1 << a_idx[8:6];
    for (int k = 0; k < 2; k++)
      for (int i = 0; i < 64; i++) slot[k][i] <= slot_group[{k[0], i[5:3]}] && slot_bit[i[2:0]];
    if (committing)
      for (int k = 0; k < 2; k++)
        for (int i = 0; i < 64; i++) if (slot[k][i]) summary[k][i] <= a_others || a_alive;
    if (rst) summary <= '0;
  end

  always_ff @(posedge clk) begin
    state       <= next;
    idle        <= next == IDLE;
    committing  <= next == COMMIT;
    clear_addr  <= clear_addr + 1'b1;
    cleared     <= &clear_addr;
    quote_valid <= pass_done && !second_pass;
    table_full  <= state == DECIDE && failed && adding;
    unknown_ref <= state == DECIDE && failed && !adding;

    if (idle) begin
      op          <= op_in;
      op_ref_sets <= ref_sets;
      op_new_sets <= new_sets;
      adding      <= op_in.op == trader_pkg::OP_ADD;
    end
    if (state == READ && op.op == trader_pkg::OP_SESSION) in_session <= op.flag;
    if (state == READ && op.op == trader_pkg::OP_HALT) stock_trading <= op.flag;

    if (committing && a_on_ladder) begin
      if (adding && a_better) begin
        best_valid[a_side] <= 1'b1;
        best_idx[a_side]   <= a_idx;
      end
      if (a_is_best || (adding && a_better)) best_shares[a_side] <= a_new;
    end
    if (state == BEST_SET) begin
      best_valid[a_side]  <= f_any;
      best_idx[a_side]    <= f_idx;
      best_shares[a_side] <= lvl_q;
    end

    if (committing) begin
      f_word  <= a_idx[11:6];
      f_any   <= 1'b1;
    end
    if (state == WORD_2) begin
      f_word <= find_out[0];
      f_any  <= find_any[0] != '0;
    end
    if (state == BIT_2) f_idx <= {f_word, find_out[1]};

    if (state == ADD) quote_seq <= op.seq;
    if (pass_done) adding <= 1'b1;  // now insert the replacement, if this was a replace

    if (rst) begin
      state         <= CLEAR;
      idle          <= 1'b0;
      committing    <= 1'b0;
      clear_addr    <= '0;
      cleared       <= 1'b0;
      best_valid    <= '0;
      in_session    <= 1'b0;
      stock_trading <= 1'b0;
      quote_valid   <= 1'b0;
    end
  end
endmodule
