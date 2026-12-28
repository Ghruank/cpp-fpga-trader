// Where an order may be stored: one set in each half of the order table.
//
// Set number = low bits of the reference XOR a scrambled version of the rest. The
// rest is stored as the tag, so set and tag together still identify the reference
// exactly and two orders can never be confused. The scrambling matrix comes from a
// random number generator that runs while the design is compiled; in hardware it is
// only XOR gates.
module order_hash #(
    parameter int SET_W = 16
) (
    input  logic [trader_pkg::REF_W-1:0]  ref_num,
    output logic [1:0][SET_W-1:0]      sets
);
  localparam int TAG_W = trader_pkg::REF_W - SET_W;
  typedef logic [TAG_W-1:0][SET_W-1:0] matrix_t;
  function automatic matrix_t make_matrix(input logic [31:0] seed);
    logic [31:0] x;
    x = seed;
    for (int i = 0; i < TAG_W; i++) begin
      for (int k = 0; k < 32; k++) x = {x[30:0], 1'b0} ^ (x[31] ? 32'h04C11DB7 : 32'd0);
      make_matrix[i] = x[SET_W-1:0];
    end
  endfunction
  localparam matrix_t MATRIX_0 = make_matrix(32'h12345678);
  localparam matrix_t MATRIX_1 = make_matrix(32'h9ABCDEF1);

  function automatic logic [SET_W-1:0] set_of(input logic [trader_pkg::REF_W-1:0] r, input matrix_t matrix);
    set_of = r[SET_W-1:0];
    for (int i = 0; i < TAG_W; i++) if (r[SET_W+i]) set_of = set_of ^ matrix[i];
  endfunction
  assign sets = {set_of(ref_num, MATRIX_1), set_of(ref_num, MATRIX_0)};
endmodule
