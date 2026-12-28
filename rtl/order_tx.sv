// Turns a decision into an Ethernet frame holding an OUCH 5.0 "Enter Order",
// eight bytes per clock. Everything but four fields is fixed in advance.
module order_tx #(
    parameter logic [47:0] DST_MAC = 48'h02_00_00_00_00_01,
    parameter logic [47:0] SRC_MAC = 48'h02_00_00_00_00_02,
    parameter logic [31:0] SRC_IP  = {8'd10, 8'd77, 8'd0, 8'd2},
    parameter logic [31:0] DST_IP  = {8'd10, 8'd77, 8'd0, 8'd1},
    parameter logic [15:0] PORT    = 16'd26402
) (
    input  logic             clk,
    input  logic             rst,
    input  trader_pkg::config_t          cfg,
    input  logic             fire,
    input  logic             fire_sell,
    input  logic [trader_pkg::IDX_W-1:0] fire_idx,
    input  logic [trader_pkg::SEQ_W-1:0] fire_seq,

    output logic [63:0] out_data,
    output logic [7:0]  out_keep,
    output logic        out_valid,
    output logic        out_last,
    output logic        overflow
);
  localparam int FRAME = 14 + 20 + 8 + 47;  // Ethernet, IP, UDP, OUCH = 89 bytes
  localparam int BEATS = (FRAME + 7) / 8;

  // The IP header never changes, so neither does its checksum.
  function automatic logic [15:0] ip_checksum();
    logic [31:0] sum;
    sum = 32'h4500 + 32'(FRAME - 14) + 32'h4000 + 32'h4011 + {16'd0, SRC_IP[31:16]} +
          {16'd0, SRC_IP[15:0]} + {16'd0, DST_IP[31:16]} + {16'd0, DST_IP[15:0]};
    sum = {16'd0, sum[31:16]} + {16'd0, sum[15:0]};
    sum = {16'd0, sum[31:16]} + {16'd0, sum[15:0]};
    ip_checksum = ~sum[15:0];
  endfunction
  localparam logic [15:0] CHECKSUM = ip_checksum();
  localparam logic [15:0] IP_LEN  = 16'(FRAME - 14);
  localparam logic [15:0] UDP_LEN = 16'(FRAME - 34);

  localparam int ORDER_BITS = 32 + 1 + trader_pkg::IDX_W + trader_pkg::SEQ_W;
  typedef struct packed {
    logic [31:0]      user_ref;
    logic             sell;
    logic [trader_pkg::IDX_W-1:0] idx;
    logic [trader_pkg::SEQ_W-1:0] seq;
  } order_t;

  logic [31:0] orders;
  order_t      head;
  logic        waiting, sending, start, done, unused;
  logic [3:0]  beat, next;
  // Orders can come faster than frames leave, so a few may wait here.
  fifo #(.W(ORDER_BITS), .AW(3)) u_queue (
      .clk, .rst, .push(fire), .din({orders, fire_sell, fire_idx, fire_seq}),
      .pop(done), .valid(waiting), .head(head), .nearly_full(unused), .overflow(overflow));
  // A frame starts in the same cycle as the decision. That is possible because its
  // first 40 bytes are always the same, which leaves time to prepare the rest.
  assign start = !sending && (fire || waiting);
  assign done  = sending && beat == 4'(BEATS - 1);
  always_ff @(posedge clk) begin
    if (fire) orders <= orders + 32'd1;
    if (sending) begin
      beat <= next;
      next <= next + 4'd1;
    end
    if (start) begin
      sending <= 1'b1;
      beat    <= 4'd0;
      next    <= 4'd1;
    end
    if (done) sending <= 1'b0;
    if (rst) begin
      orders  <= 32'd1;
      sending <= 1'b0;
    end
  end

  function automatic logic [7:0] hex(input logic [3:0] n);
    hex = (n < 4'd10) ? 8'h30 + {4'd0, n} : 8'h37 + {4'd0, n};
  endfunction

  logic [31:0]              price, cents_100;
  logic [14*8-1:0]          cause;
  logic                     sell;
  logic [trader_pkg::IDX_W-1:0] idx;
  logic [31:0]              user_ref;
  logic [55:0]              seq56;
  logic [FRAME*8-1:0]       text;   // first byte on the wire in the top bits
  logic [BEATS*8-1:0][7:0]  bytes;
  // First used in beat 5, when they have long settled.
  assign seq56 = 56'(head.seq);
  always_ff @(posedge clk) begin
    idx       <= head.idx;
    cents_100 <= 32'(idx) * 32'd100;
    price     <= cfg.base_price + cents_100;
    sell      <= head.sell;
    user_ref  <= head.user_ref;
    for (int i = 0; i < 14; i++) cause[8*i+:8] <= hex(seq56[4*i+:4]);
  end
  always_comb begin
    text = {DST_MAC, SRC_MAC, 16'h0800,
            16'h4500, IP_LEN, 16'h0000, 16'h4000, 16'h4011, CHECKSUM, SRC_IP, DST_IP,
            PORT, PORT, UDP_LEN, 16'h0000,
            "O", user_ref, sell ? 8'h53 : 8'h42, 32'(cfg.order_shares), cfg.symbol,
            32'd0, price, "3YPNN", cause, 16'd0};
    bytes = '0;
    for (int i = 0; i < FRAME; i++) bytes[i] = text[8*(FRAME-1-i)+:8];
  end
  // `beat` is on the wire now, `next` goes out in the next cycle.
  always_ff @(posedge clk) begin
    out_data  <= start ? bytes[7:0] : bytes[{next, 3'd0}+:8];
    out_valid <= (start || (sending && !done)) && !rst;
    out_last  <= sending && next == 4'(BEATS - 1);
    out_keep  <= (sending && next == 4'(BEATS - 1)) ? 8'((1 << (FRAME - 8 * (BEATS - 1))) - 1) : 8'hFF;
  end
endmodule
