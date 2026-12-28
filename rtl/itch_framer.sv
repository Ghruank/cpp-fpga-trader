// Ethernet frames in, ITCH messages out.
//
// Eight bytes arrive every clock cycle (10 Gb/s at 156.25 MHz) and there is no way
// to say "wait". Messages start at any byte position, so one beat can hold the end
// of one message and the start of the next. It can never hold more than that,
// because the shortest message with its length field is 14 bytes.
//
// Where a message ends depends on its length, and where the next length is depends
// on where this message ends. That loop has to close in a single cycle. So the
// first stage reads a length at every possible position before knowing which one is
// real, and the loop only has to pick one.
//
// Two message buffers take turns: while the end of one message is being written
// into the first, the start of the next goes into the second.
module itch_framer #(
    parameter logic [15:0] FEED_PORT = 16'd26400,
    parameter int BYTES = 38  // enough for every field used; the rest is dropped
) (
    input  logic        clk,
    input  logic        rst,
    input  logic [63:0] in_data,   // first byte on the wire in bits 7:0
    input  logic [7:0]  in_keep,
    input  logic        in_valid,
    input  logic        in_last,

    output logic               msg_valid,
    output logic [BYTES*8-1:0] msg,      // 2-byte length, then the message; byte 0 in bits 7:0
    output logic [trader_pkg::SEQ_W-1:0]   msg_seq,
    output logic               gap,       // a pulse: messages are missing
    output logic               malformed  // a pulse: the packet does not add up
);
  localparam logic [7:0] MIN_LEN = 8'd12, MAX_LEN = 8'd200;

  // ---- stage 1: check the headers, read lengths at every position ----
  logic [3:0]  beat;  // stops at 8
  logic        is_feed;
  logic [63:0] pkt_seq, expected;
  logic [15:0] pkt_count;

  logic            q_valid, q_last;
  logic            q_first;           // the headers of a feed packet are complete
  logic            q_next;            // and it is the next one in line
  logic            q_start;           // and it holds at least one message
  logic            q_some, q_many;    // at least one message; at least two
  logic            high_ok;           // the high half of the sequence number is right
  logic [7:0][7:0] in, q_data;
  logic [3:0]      q_bytes;
  // For a length field starting in lane 0 to 6: the bytes still to come after this
  // beat, whether they fit in the next one, and whether the length is nonsense.
  // Entry 7 is unused; a field starting there is split over two beats.
  logic [7:0][7:0] q_rem;
  logic [7:0]      q_fits, q_bad;
  // The same when lane 0 holds the second half of a split length.
  logic [7:0]      q_split_rem;
  logic            q_split_fits, q_split_bad;

  assign in = in_data;
  function automatic logic [3:0] count_bytes(input logic [7:0] keep);
    count_bytes = 4'd0;
    for (int i = 0; i < 8; i++) count_bytes = count_bytes + {3'd0, keep[i]};
  endfunction

  logic [15:0] in_count;
  assign in_count = {in[4], in[5]};
  logic is_next, is_some;
  assign is_next = high_ok && {in[0], in[1], in[2], in[3]} == expected[31:0];
  assign is_some = in_count != 16'd0 && in_count != 16'hFFFF;  // FFFF: end of session

  always_ff @(posedge clk) begin
    q_valid <= in_valid && !rst;
    q_data  <= in_data;
    q_last  <= in_last;
    q_bytes <= count_bytes(in_keep);
    q_first <= in_valid && beat == 4'd7 && is_feed && !rst;
    q_next  <= is_next;
    q_start <= in_valid && beat == 4'd7 && is_feed && is_next && is_some && !rst;
    q_some  <= is_some;
    q_many  <= in_count[15:1] != 15'd0 && in_count != 16'hFFFF;

    for (int i = 0; i < 7; i++) begin
      q_rem[i]  <= in[i+1] + 8'(i) - 8'd6;
      q_fits[i] <= in[i+1] <= 8'd14 - 8'(i);
      q_bad[i]  <= in[i] != 8'd0 || in[i+1] < MIN_LEN || in[i+1] > MAX_LEN;
    end
    q_rem[7]     <= '0;
    q_fits[7]    <= 1'b0;
    q_bad[7]     <= 1'b0;
    q_split_rem  <= in[0] - 8'd7;
    q_split_fits <= in[0] <= 8'd15;
    q_split_bad  <= in[0] < MIN_LEN || in[0] > MAX_LEN;

    if (in_valid) begin
      beat <= in_last ? 4'd0 : (beat == 4'd8) ? 4'd8 : beat + 4'd1;
      case (beat)
        4'd1: is_feed <= {in[4], in[5]} == 16'h0800 && in[6] == 8'h45;  // IPv4
        4'd2: is_feed <= is_feed && in[7] == 8'd17;                     // UDP
        4'd4: is_feed <= is_feed && {in[4], in[5]} == FEED_PORT;
        4'd6: begin
          pkt_seq[63:32] <= {in[4], in[5], in[6], in[7]};
          high_ok        <= {in[4], in[5], in[6], in[7]} == expected[63:32];
        end
        4'd7: begin
          pkt_seq[31:0] <= {in[0], in[1], in[2], in[3]};
          pkt_count     <= in_count;
        end
        default: ;
      endcase
    end
    if (rst) beat <= 4'd0;
  end

  // ---- stage 2: follow the messages through the packet ----
  logic        active;       // inside a packet we accepted
  logic        in_msg;       // the current message's length is known; if not, the
  logic        split;        // field starts in lane 0, or only its second half does
  logic        split_bad;    // the first half was not zero
  logic [7:0]  rem;          // bytes of the message still to come
  logic        fits;         // they are all in this beat
  logic [15:0] left;         // messages still to finish in this packet
  logic        more;         // left > 1
  logic [5:0]  have;         // bytes of the current message already stored
  logic        bank;         // the buffer it is stored in
  logic [1:0][2:0] from;     // for each buffer: the lane its message started in
  logic [trader_pkg::SEQ_W-1:0] seq;

  logic       accept, start, run, ends, reads, bad_len, cut_short;
  logic [2:0] lane;
  always_comb begin
    accept    = q_first && q_next;
    start     = q_start;                  // the first length is in lanes 6 and 7
    run       = start || (active && q_valid);
    ends      = active && q_valid && in_msg && fits;
    lane      = start ? 3'd6 : in_msg ? rem[2:0] : 3'd0;
    reads     = start || !in_msg || (ends && more && rem[3:0] < 4'd7);
    bad_len   = run && reads && ((split && !start && !in_msg) ? (q_split_bad || split_bad) : q_bad[lane]);
    cut_short = q_last && ends && rem[3:0] > q_bytes;
  end

  logic e_valid, e_bad_len, e_cut_short, e_unfinished, e_bank;
  logic [trader_pkg::SEQ_W-1:0] e_seq;
  always_ff @(posedge clk) begin
    if (run) begin
      active <= !q_last && !bad_len && !(ends && !more);
      if (start || !in_msg) begin
        in_msg <= 1'b1;
        split  <= 1'b0;
        rem    <= (split && !start) ? q_split_rem : q_rem[lane];
        fits   <= (split && !start) ? q_split_fits : q_fits[lane];
        have   <= start ? 6'd2 : have + 6'd8;
      end else if (!fits) begin
        rem  <= rem - 8'd8;
        fits <= rem <= 8'd16;
        have <= (have >= 6'd48) ? 6'd48 : have + 6'd8;  // past the stored part
      end else begin
        in_msg    <= rem[3:0] < 4'd7;
        split     <= rem[3:0] == 4'd7;
        split_bad <= q_data[7] != 8'd0;
        rem       <= q_rem[lane];
        fits      <= q_fits[lane];
        have      <= 6'd8 - {2'd0, rem[3:0]};
        bank      <= !bank;
        from[!bank] <= rem[2:0];
        left      <= left - 16'd1;
        more      <= left > 16'd2;
        seq       <= seq + 1'b1;
      end
      if (start) begin
        from[bank] <= 3'd6;
        left       <= pkt_count;
        more       <= q_many;
        seq        <= pkt_seq[trader_pkg::SEQ_W-1:0];
      end
    end
    e_valid      <= ends;
    e_bank       <= bank;
    e_seq        <= seq;
    e_bad_len    <= bad_len;
    e_cut_short  <= cut_short;
    e_unfinished <= run && q_last && !(ends && !more);
    malformed    <= (e_bad_len || e_cut_short || e_unfinished) && !rst;
    if (rst) begin
      active      <= 1'b0;
      bank        <= 1'b0;
      e_valid     <= 1'b0;
      e_bad_len   <= 1'b0;
      e_cut_short <= 1'b0;
      e_unfinished <= 1'b0;
    end
  end

  // ---- stages 2 to 4: line the bytes up, store them, hand the message over ----
  // Byte b of a message that started in lane L is always in lane (b + L) mod 8.
  logic [1:0][7:0][7:0]       r_data;
  logic [1:0][BYTES-1:0]      r_we;
  logic [1:0][BYTES-1:0][7:0] store;
  logic [1:0][2:0]            turn;
  always_comb
    for (int k = 0; k < 2; k++)
      turn[k] = (bank == k[0]) ? (start ? 3'd6 : from[k]) : rem[2:0];

  logic f_valid, f_bank;
  logic [trader_pkg::SEQ_W-1:0] f_seq;
  always_ff @(posedge clk) begin
    for (int k = 0; k < 2; k++) begin
      for (int i = 0; i < 8; i++) r_data[k][i] <= q_data[i[2:0] + turn[k]];
      for (int b = 0; b < BYTES; b++) begin
        if (bank == k[0])
          r_we[k][b] <= start ? b < 2
                              : run && b[5:0] >= have && b[6:0] < {1'b0, have} + 7'd8;
        else  // the start of the next message
          r_we[k][b] <= ends && b < 7 && b[3:0] + rem[3:0] < 4'd8;
        if (r_we[k][b]) store[k][b] <= r_data[k][b[2:0]];
      end
    end
    f_valid   <= e_valid && !e_bad_len && !e_cut_short && !rst;
    f_bank    <= e_bank;
    f_seq     <= e_seq;
    // The very next cycle may already overwrite this buffer.
    msg_valid <= f_valid && !rst;
    msg       <= store[f_bank];
    msg_seq   <= f_seq;
  end

  // ---- is anything missing? ----
  // Packets are at least 8 beats long, so this has time.
  logic        g1_first, g1_accept, g2_first, g2_accept;
  logic [15:0] g1_count;
  logic [63:0] pkt_end;
  always_ff @(posedge clk) begin
    g1_first  <= q_first && !rst;
    g1_accept <= accept && !rst;
    g1_count  <= q_some ? pkt_count : 16'd0;
    g2_first  <= g1_first && !rst;
    g2_accept <= g1_accept && !rst;
    pkt_end   <= pkt_seq + {48'd0, g1_count};
    gap       <= g2_first && !g2_accept && pkt_end > expected && !rst;
    if (g2_accept) expected <= pkt_end;
    if (rst) expected <= 64'd1;
  end
endmodule
