// The complete fast path: market data frames in, order frames out.
//
// Software sets it up and supervises it through the configuration port, and can
// switch it off, but takes no part in any single decision.
module trader_top #(
    // Sized from the busiest of 18 popular stocks on 28 November 2025: NVIDIA had
    // 235,020 orders open at once, and 1,283 updates waiting in the worst burst.
    parameter int SET_W   = 16,  // 8 << SET_W orders
    parameter int SPILL_W = 12   // 1 << SPILL_W waiting updates
) (
    input  logic        clk,
    input  logic        rst,

    input  logic [63:0] rx_data,
    input  logic [7:0]  rx_keep,
    input  logic        rx_valid,
    input  logic        rx_last,

    output logic [63:0] tx_data,
    output logic [7:0]  tx_keep,
    output logic        tx_valid,
    output logic        tx_last,

    input  logic        cfg_we,
    input  logic [3:0]  cfg_addr,
    input  logic [31:0] cfg_data,

    // What software can watch.
    output logic               ready,
    output logic               stale,       // something was lost: no more trading
    output logic [6:0]         errors,      // why
    output logic [SPILL_W:0]   queue_peak,  // the longest burst so far
    output logic               market_open,
    output logic               quote_valid,
    output trader_pkg::quote_t             quote,
    output logic [trader_pkg::SEQ_W-1:0]   quote_seq,
    output logic signed [32:0] position
);
  trader_pkg::config_t cfg;
  always_ff @(posedge clk) begin
    if (cfg_we)
      case (cfg_addr)
        4'd0:  cfg.enable         <= cfg_data[0];
        4'd1:  cfg.locate         <= cfg_data[15:0];
        4'd2:  cfg.base_price     <= cfg_data;
        4'd3:  cfg.ratio          <= cfg_data[7:0];
        4'd4:  cfg.max_spread     <= cfg_data[trader_pkg::IDX_W-1:0];
        4'd5:  cfg.order_shares   <= cfg_data[trader_pkg::SHARE_W-1:0];
        4'd6:  cfg.min_idx        <= cfg_data[trader_pkg::IDX_W-1:0];
        4'd7:  cfg.max_idx        <= cfg_data[trader_pkg::IDX_W-1:0];
        4'd8:  cfg.max_position   <= cfg_data;
        4'd9:  cfg.symbol[63:32]  <= cfg_data;
        4'd10: cfg.symbol[31:0]   <= cfg_data;
        default: ;  // 11 adjusts the position, below
      endcase
    if (rst) cfg.enable <= 1'b0;
  end

  logic               msg_valid, gap, malformed;
  logic [38*8-1:0]    msg;
  logic [trader_pkg::SEQ_W-1:0]   msg_seq;
  itch_framer u_framer (
      .clk, .rst, .in_data(rx_data), .in_keep(rx_keep), .in_valid(rx_valid), .in_last(rx_last),
      .msg_valid, .msg, .msg_seq, .gap, .malformed);

  logic     dec_valid, too_big;
  trader_pkg::book_op_t dec_op;
  itch_decoder u_decoder (
      .clk, .rst, .locate(cfg.locate), .msg_valid, .msg, .msg_seq,
      .op_valid(dec_valid), .op(dec_op), .too_big);

  // The places an order may have in the book's table are worked out here, on the way
  // into the queue, and travel along with it.
  logic     op_valid, op_ready, queue_overflow;
  trader_pkg::book_op_t op;
  logic [1:0][SET_W-1:0] dec_ref_sets, dec_new_sets, ref_sets, new_sets;
  order_hash #(.SET_W(SET_W)) u_hash_ref (.ref_num(dec_op.ref_num), .sets(dec_ref_sets));
  order_hash #(.SET_W(SET_W)) u_hash_new (.ref_num(dec_op.new_ref), .sets(dec_new_sets));
  burst_fifo #(.W(trader_pkg::OP_BITS + 4 * SET_W), .SPILL_AW(SPILL_W)) u_queue (
      .clk, .rst, .push(dec_valid), .din({dec_op, dec_ref_sets, dec_new_sets}), .pop(op_ready),
      .valid(op_valid), .head({op, ref_sets, new_sets}), .overflow(queue_overflow),
      .peak(queue_peak));

  logic table_full, unknown_ref;
  order_book #(.SET_W(SET_W)) u_book (
      .clk, .rst, .base_price(cfg.base_price), .op_valid, .op_in(op), .ref_sets, .new_sets,
      .op_ready, .quote_valid, .quote, .quote_seq, .market_open, .ready, .table_full, .unknown_ref);

  logic             fire, fire_sell, tx_overflow;
  logic [trader_pkg::IDX_W-1:0] fire_idx;
  logic [trader_pkg::SEQ_W-1:0] fire_seq;
  trigger u_trigger (
      .clk, .rst, .cfg, .adjust(cfg_we && cfg_addr == 4'd11), .adjust_by(cfg_data),
      .quote_valid, .quote, .quote_seq, .market_open, .stop(stale),
      .fire, .fire_sell, .fire_idx, .fire_seq, .position);
  order_tx u_tx (
      .clk, .rst, .cfg, .fire, .fire_sell, .fire_idx, .fire_seq,
      .out_data(tx_data), .out_keep(tx_keep), .out_valid(tx_valid), .out_last(tx_last),
      .overflow(tx_overflow));

  // Any of these means our book may no longer match the exchange's. The only safe
  // reaction is to stop until software has rebuilt it.
  always_ff @(posedge clk) begin
    errors <= errors | {tx_overflow, unknown_ref, table_full, queue_overflow, too_big, malformed, gap};
    if (rst) errors <= '0;
  end
  assign stale = errors != '0;
endmodule
