// Only for measuring clock speed: gives the design registered inputs and outputs
// through a few pins, so the tools time its logic and not the wires to 300 pins.
module timing_top #(
    parameter int SET_W = 11
) (
    input  logic clk,
    input  logic si,
    output logic so
);
  localparam int N = 64 + 8 + 2 + 1 + 4 + 32 + 1;
  logic [N-1:0] chain, in;
  logic [63:0] tx_data;
  logic [7:0]  tx_keep;
  logic tx_valid, tx_last, ready, stale, market_open, quote_valid;
  logic [6:0] errors;
  trader_pkg::quote_t quote;
  logic [trader_pkg::SEQ_W-1:0] quote_seq;
  logic signed [32:0] position;
  trader_top #(.SET_W(SET_W), .SPILL_W(11)) dut (
      .clk, .rst(in[0]), .rx_data(in[64:1]), .rx_keep(in[72:65]), .rx_valid(in[73]),
      .rx_last(in[74]), .cfg_we(in[75]), .cfg_addr(in[79:76]), .cfg_data(in[111:80]), .tx_data,
      .tx_keep, .tx_valid, .tx_last, .ready, .stale, .errors, .market_open, .quote_valid, .quote,
      .quote_seq, .position);
  localparam int M = 64 + 8 + 6 + 7 + trader_pkg::QUOTE_BITS + trader_pkg::SEQ_W + 33;
  logic [M-1:0] out;
  always_ff @(posedge clk) begin
    chain <= {chain[N-2:0], si};
    in    <= chain;
    out   <= out[0] ? {tx_data, tx_keep, tx_valid, tx_last, ready, stale, market_open, quote_valid,
                       errors, quote, quote_seq, position} : {1'b1, out[M-1:1]};
    so    <= ^out[7:0];
  end
endmodule
