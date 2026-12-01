import kvDefs::*;

module kv_pin_counter (
  input  logic aclk,
  input  logic aresetn,
  input  logic [63:0] pin_granularity,
  output logic [KV_CACHE_PIN_BITS-1:0] pin_tick
); 

logic [63:0] cnt;

always_ff @(posedge aclk) begin
  if (!aresetn) begin
    cnt <= '0;
    pin_tick <= '0;
  end else if (cnt == pin_granularity) begin
    cnt <= '0;
    pin_tick <= pin_tick + 1;
  end else cnt <= cnt + 1;
end

endmodule
