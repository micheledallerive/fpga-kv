import kvDefs::*;

module kv_hash (
    input logic in_valid,
    input logic aclk,
    input kv_key_t in_data,
    input logic [KV_CACHE_MAX_SETS_BITS_BITS-1:0] out_bits,
    output logic [KV_CACHE_MAX_SETS_BITS-1:0] out_data,
    output logic out_valid
);

localparam logic [63:0] MULT = 64'h9E3779B97F4A7C15; // odd: 2^64 / golden ratio

logic in_valid_C;
kv_key_t in_data_C;
logic [63:0]       out_data_C;
logic out_valid_C;

always_ff @(posedge aclk) begin
  in_valid_C <= in_valid;
  in_data_C <= in_data;
  out_data_C  <= in_data_C * MULT;
  out_valid_C <= in_valid_C;
end

assign out_data = KV_CACHE_MAX_SETS_BITS'(out_data_C >> (64 - out_bits));
assign out_valid = out_valid_C;

endmodule
