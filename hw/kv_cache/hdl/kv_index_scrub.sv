import kvDefs::*;

module kv_index_scrub #(
  parameter integer GAP_CYCLES = 64   // cycles between two set requests, must be >= 2
) (
  input  logic aclk,
  input  logic aresetn,
  input  logic [KV_CACHE_PIN_BITS-1:0] pin_tick,

  output logic scrub_valid,
  input  logic scrub_ready,
  output logic [KV_CACHE_MAX_SETS_BITS-1:0] scrub_set
);

logic busy;
logic [KV_CACHE_PIN_BITS-1:0] tick_C;
logic [KV_CACHE_MAX_SETS_BITS-1:0] set_C;
logic [$clog2(GAP_CYCLES)-1:0] gap;

assign scrub_valid = busy && gap == '0;
assign scrub_set   = set_C;

always_ff @(posedge aclk) begin
  if (aresetn == 1'b0) begin
    busy   <= 1'b0;
    tick_C <= pin_tick;
    set_C  <= '0;
    gap    <= '0;
  end else if (!busy) begin
    // Start a pass on every tick change. A change during a pass starts the next pass right after it.
    if (pin_tick != tick_C) begin
      tick_C <= pin_tick;
      set_C  <= '0;
      busy   <= 1'b1;
    end
  end else if (gap != '0) begin
    gap <= gap - 1;
  end else if (scrub_ready) begin
    gap <= GAP_CYCLES - 1;
    if (set_C == KV_CACHE_MAX_SETS - 1) busy <= 1'b0;
    else set_C <= set_C + 1;
  end
end

endmodule
