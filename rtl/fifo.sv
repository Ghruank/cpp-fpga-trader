// Small queue whose oldest entry is always visible on `head`.
//
// `full` is a cycle old. So an entry may follow another one immediately only while the
// queue is not `nearly_full`.
module fifo #(
    parameter int W  = 8,
    parameter int AW = 6
) (
    input  logic         clk,
    input  logic         rst,
    input  logic         push,
    input  logic [W-1:0] din,
    input  logic         pop,
    output logic         valid,
    output logic [W-1:0] head,
    output logic         nearly_full,  // fewer than 4 places left, one cycle ago
    output logic         overflow      // a pulse: an entry was lost
);
  logic [W-1:0] mem [0:(1<<AW)-1];
  logic [AW:0] wr, rd, count;
  logic full;
  assign count = wr - rd;
  assign head  = mem[rd[AW-1:0]];
  always_ff @(posedge clk) begin
    overflow    <= push && full && !rst;
    full        <= count[AW];
    valid       <= push || count > (AW+1)'(1) || (count == (AW+1)'(1) && !pop);
    nearly_full <= count > (AW+1)'((1 << AW) - 4);
    if (push && !full) begin
      mem[wr[AW-1:0]] <= din;
      wr <= wr + 1'b1;
    end
    if (pop && valid) rd <= rd + 1'b1;
    if (rst) begin
      wr <= '0;
      rd <= '0;
      full  <= 1'b0;
      valid <= 1'b0;
    end
  end
endmodule
