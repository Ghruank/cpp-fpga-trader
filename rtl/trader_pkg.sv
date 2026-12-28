// Shared types for the FPGA path.
package trader_pkg;
  localparam int REF_W   = 48;  // order reference bits kept; anything larger is an error
  localparam int SEQ_W   = 48;
  localparam int SHARE_W = 20;  // Nasdaq orders are below 1,000,000 shares
  localparam int IDX_W   = 12;  // the price window covers 4096 one-cent steps
  localparam int LEVEL_W = 32;
  // Widths of the structs below, spelled out because Yosys cannot measure a type.
  localparam int OP_BITS    = 3 + 1 + 2 * REF_W + SHARE_W + 32 + SEQ_W;
  localparam int QUOTE_BITS = 2 * (1 + IDX_W + LEVEL_W);

  typedef enum logic [2:0] {
    OP_ADD, OP_REDUCE, OP_DELETE, OP_REPLACE, OP_SESSION, OP_HALT
  } op_e;

  typedef struct packed {
    op_e                op;
    logic               flag;     // sell side; or, for the last two ops, "open"
    logic [REF_W-1:0]   ref_num;
    logic [REF_W-1:0]   new_ref;
    logic [SHARE_W-1:0] shares;
    logic [31:0]        price;
    logic [SEQ_W-1:0]   seq;
  } book_op_t;

  typedef struct packed {
    logic               bid_valid;
    logic [IDX_W-1:0]   bid_idx;
    logic [LEVEL_W-1:0] bid_shares;
    logic               ask_valid;
    logic [IDX_W-1:0]   ask_idx;
    logic [LEVEL_W-1:0] ask_shares;
  } quote_t;

  typedef struct packed {
    logic               enable;
    logic [15:0]        locate;
    logic [31:0]        base_price;    // price of window index 0, in $0.0001
    logic [7:0]         ratio;
    logic [IDX_W-1:0]   max_spread;    // cents
    logic [SHARE_W-1:0] order_shares;
    logic [IDX_W-1:0]   min_idx;
    logic [IDX_W-1:0]   max_idx;
    logic [31:0]        max_position;
    logic [63:0]        symbol;
  } config_t;
endpackage
