// Picks the fields out of a message and drops everything about other stocks.
module itch_decoder (
    input  logic             clk,
    input  logic             rst,
    input  logic [15:0]      locate,
    input  logic             msg_valid,
    input  logic [38*8-1:0]  msg,
    input  logic [trader_pkg::SEQ_W-1:0] msg_seq,

    output logic     op_valid,
    output trader_pkg::book_op_t op,
    output logic     too_big  // a pulse: a field does not fit our narrower types
);
  // The ITCH message starts after the 2-byte length. Numbers are big-endian.
  function automatic logic [7:0] char_at(input logic [38*8-1:0] m, input int at);
    char_at = m[8*(at+2)+:8];
  endfunction
  function automatic logic [31:0] word_at(input logic [38*8-1:0] m, input int at);
    word_at = {m[8*(at+2)+:8], m[8*(at+3)+:8], m[8*(at+4)+:8], m[8*(at+5)+:8]};
  endfunction

  logic [7:0]  kind;
  logic        ours, known;
  logic        is_add, is_replace, is_reduce, is_delete, is_halt, is_session;
  logic [63:0] ref_num, new_ref;
  logic [31:0] shares, price;
  trader_pkg::op_e what;
  logic        flag;

  always_comb begin
    kind       = char_at(msg, 0);
    ours       = {char_at(msg, 1), char_at(msg, 2)} == locate;
    is_add     = kind == "A" || kind == "F";
    is_replace = kind == "U";
    is_reduce  = kind == "E" || kind == "C" || kind == "X";
    is_delete  = kind == "D";
    is_halt    = kind == "H";
    is_session = kind == "S";  // about the whole market: there is no stock to match
    known      = is_session ? (char_at(msg, 11) == "Q" || char_at(msg, 11) == "M")
                            : (is_add || is_replace || is_reduce || is_delete || is_halt);
    what       = is_add ? trader_pkg::OP_ADD : is_replace ? trader_pkg::OP_REPLACE :
                 is_reduce ? trader_pkg::OP_REDUCE : is_halt ? trader_pkg::OP_HALT :
                 is_session ? trader_pkg::OP_SESSION : trader_pkg::OP_DELETE;
    flag       = is_session ? char_at(msg, 11) == "Q" :
                 is_halt ? char_at(msg, 19) == "T" : char_at(msg, 19) != "B";
    ref_num    = {word_at(msg, 11), word_at(msg, 15)};
    // A new order is also "the order that goes into the table" of a replace.
    new_ref    = is_replace ? {word_at(msg, 19), word_at(msg, 23)} : ref_num;
    // Fields a message does not have are garbage here, and the book ignores them.
    shares     = is_replace ? word_at(msg, 27) : is_add ? word_at(msg, 20) : word_at(msg, 19);
    price      = is_replace ? word_at(msg, 31) : word_at(msg, 32);
  end

  logic valid, for_us;
  assign op_valid = valid && for_us;
  logic has_ref, has_shares, ref_big, new_big, shares_big;
  always_ff @(posedge clk) begin
    valid      <= msg_valid && known && !rst;
    for_us     <= is_session || ours;
    op.op      <= what;
    op.flag    <= flag;
    op.ref_num <= ref_num[trader_pkg::REF_W-1:0];
    op.new_ref <= new_ref[trader_pkg::REF_W-1:0];
    op.shares  <= shares[trader_pkg::SHARE_W-1:0];
    op.price   <= price;
    op.seq     <= msg_seq;

    has_ref    <= !is_halt && !is_session;
    has_shares <= is_add || is_replace || is_reduce;
    ref_big    <= ref_num[63:trader_pkg::REF_W] != '0;
    new_big    <= new_ref[63:trader_pkg::REF_W] != '0;
    shares_big <= shares[31:trader_pkg::SHARE_W] != '0;
    too_big    <= op_valid && !rst && ((has_ref && (ref_big || new_big)) || (has_shares && shares_big));
  end
endmodule
