// Decides whether to trade. The same rules as src/trigger.hpp, in four steps:
// multiply, add up, compare, decide.
//
// The quote stays the same for all four, because the book needs longer than that for
// its next update, so later steps can still look at it directly. For the same reason
// the position is always up to date again before the next decision.
module trigger (
    input  logic               clk,
    input  logic               rst,
    input  trader_pkg::config_t            cfg,
    input  logic               adjust,        // software corrects the position
    input  logic signed [31:0] adjust_by,

    input  logic               quote_valid,
    input  trader_pkg::quote_t             quote,
    input  logic [trader_pkg::SEQ_W-1:0]   quote_seq,
    input  logic               market_open,
    input  logic               stop,          // the book is not sound: never trade

    output logic               fire,
    output logic               fire_sell,
    output logic [trader_pkg::IDX_W-1:0]   fire_idx,
    output logic [trader_pkg::SEQ_W-1:0]   fire_seq,
    output logic signed [32:0] position
);
  localparam int PROD_W = trader_pkg::LEVEL_W + 8;
  typedef enum logic [1:0] {FLAT, BUY, SELL} side_e;

  logic signed [32:0] qty, limit;
  assign qty   = {13'd0, cfg.order_shares};
  assign limit = {1'b0, cfg.max_position};

  // ---- 1: multiply, in two halves ----
  logic        v1, open1, both1, above1, buy_price_ok, sell_price_ok;
  logic [trader_pkg::IDX_W-1:0] spread1;
  logic [23:0] need_bid_lo, need_bid_hi, need_ask_lo, need_ask_hi;
  // ---- 2: add up ----
  logic        v2, open2, usable2;
  logic [PROD_W-1:0] need_bid, need_ask;
  // ---- 3: compare ----
  logic        v3, open3, buy3, sell3;
  logic [7:0] ratio;  // a copy that can sit next to the multipliers
  always_ff @(posedge clk) begin
    ratio         <= cfg.ratio;
    v1            <= quote_valid && !rst;
    open1         <= market_open;  // what it was when this quote was made
    both1         <= quote.bid_valid && quote.ask_valid;
    above1        <= quote.ask_idx > quote.bid_idx;
    spread1       <= quote.ask_idx - quote.bid_idx;
    need_bid_lo   <= quote.ask_shares[15:0] * ratio;
    need_bid_hi   <= quote.ask_shares[31:16] * ratio;
    need_ask_lo   <= quote.bid_shares[15:0] * ratio;
    need_ask_hi   <= quote.bid_shares[31:16] * ratio;
    buy_price_ok  <= quote.ask_idx >= cfg.min_idx && quote.ask_idx <= cfg.max_idx;
    sell_price_ok <= quote.bid_idx >= cfg.min_idx && quote.bid_idx <= cfg.max_idx;

    v2       <= v1 && !rst;
    open2    <= open1;
    usable2  <= both1 && above1 && spread1 <= cfg.max_spread;
    need_bid <= {need_bid_hi, 16'd0} + {16'd0, need_bid_lo};
    need_ask <= {need_ask_hi, 16'd0} + {16'd0, need_ask_lo};

    v3    <= v2 && !rst;
    open3 <= open2;
    buy3  <= usable2 && {8'd0, quote.bid_shares} >= need_bid;
    sell3 <= usable2 && {8'd0, quote.ask_shares} >= need_ask;
  end

  // ---- 4: decide ----
  side_e now, last;
  logic  can_buy, can_sell;
  assign now = buy3 ? BUY : sell3 ? SELL : FLAT;
  always_ff @(posedge clk) begin
    fire      <= v3 && open3 && cfg.enable && !stop && now != last && !rst &&
                 ((now == BUY && buy_price_ok && can_buy) || (now == SELL && sell_price_ok && can_sell));
    fire_sell <= !buy3;
    fire_idx  <= buy3 ? quote.ask_idx : quote.bid_idx;
    fire_seq  <= quote_seq;
    if (v3) last <= now;
    if (rst) last <= FLAT;
  end

  // ---- position and limits, over several cycles ----
  logic [1:0] buy_fits, sell_fits;
  logic signed [32:0] order_delta, adjust_delta, delta, after_buy, after_sell, neg_limit, neg_qty;
  always_ff @(posedge clk) begin
    // An adjustment is a change, not a new value, so neither update is ever lost.
    neg_qty      <= -qty;
    order_delta  <= !fire ? 33'sd0 : fire_sell ? neg_qty : qty;
    adjust_delta <= adjust ? {adjust_by[31], adjust_by} : 33'sd0;
    delta        <= order_delta + adjust_delta;
    position   <= position + delta;
    after_buy  <= position + qty;
    after_sell <= position - qty;
    neg_limit  <= -limit;
    buy_fits   <= {after_buy <= limit, after_buy >= neg_limit};
    sell_fits  <= {after_sell <= limit, after_sell >= neg_limit};
    can_buy    <= &buy_fits;
    can_sell   <= &sell_fits;
    if (rst) begin
      order_delta  <= '0;
      adjust_delta <= '0;
      delta    <= '0;
      position <= '0;
    end
  end
endmodule
