// Block RAM: one write port, one read port, data one cycle after the address.
//
// Reading an address in the same cycle as writing it gives garbage. Memory on a chip
// can promise more than that, but only with extra logic at its output, which is
// where time is shortest. Simulation returns wrong data on purpose, so any design
// that relies on the result fails its tests.
module bram #(
    parameter int W  = 32,
    parameter int AW = 10
) (
    input  logic          clk,
    input  logic          we,
    input  logic [AW-1:0] waddr,
    input  logic [W-1:0]  wdata,
    input  logic [AW-1:0] raddr,
    output logic [W-1:0]  rdata
);
  (* no_rw_check *) logic [W-1:0] mem [0:(1<<AW)-1];
  always_ff @(posedge clk) begin
    if (we) mem[waddr] <= wdata;
    rdata <= mem[raddr];
`ifndef SYNTHESIS
    if (we && waddr == raddr) rdata <= ~wdata;
`endif
  end
endmodule
