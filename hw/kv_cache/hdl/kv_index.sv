import kvDefs::*;

/**
 * @brief   Index for the HBM KV cache
 *
 *  @param KV_CACHE_ASSOC      Set associativity
 *  @param KV_CACHE_SETS       Number of sets per associativity
 */
module kv_index (
  input logic aclk,
  input logic aresetn,
  input logic clr_valid,
  output logic ready,

  // Lookup
  metaIntf.s lookup_req,
  metaIntf.m lookup_rsp,

  // Write one way
  metaIntf.s wr
);

if (KV_INDEX_ENTRY_BITS != 72) begin : g_check_entry
  $error("kv_index_entry_t must be 72 bits (one URAM width), got %0d", $bits(kv_index_entry_t));
end

localparam integer RAM_ADDR_BITS = KV_CACHE_SETS_BITS;
localparam integer RAM_DATA_BITS = KV_INDEX_ENTRY_BITS;
localparam integer RAM_LATENCY = 2;

// We create a ram instance per associativity, each of size KV_CACHE_SETS

logic ram_en;
logic ram_we[KV_CACHE_ASSOC];
logic [RAM_ADDR_BITS-1:0] ram_addr;

kv_index_entry_t ram_input[KV_CACHE_ASSOC];
kv_index_entry_t ram_output[KV_CACHE_ASSOC];

for (genvar i = 0; i < KV_CACHE_ASSOC; ++i) begin
  uram_sp_c #(
    .ADDR_BITS(RAM_ADDR_BITS),
    .DATA_BITS(RAM_DATA_BITS)
   ) uram_index_way (
    .clk       (aclk),
    .a_en      (ram_en),
    .a_we      (ram_we[i]),
    .a_addr    (ram_addr),
    .a_data_in (ram_input[i]),
    .a_data_out(ram_output[i])
  );
end

logic clearing;
logic [RAM_ADDR_BITS-1:0] clearing_addr = 0;

always_ff @(posedge aclk) begin
  if (aresetn == 1'b0) begin
    clearing <= 1'b0;
    clearing_addr <= '0;
  end else if (clr_valid && !clearing) begin
    clearing <= 1'b1;
    clearing_addr <= '0;
  end else if (clearing) begin
    clearing_addr <= clearing_addr + 1;
    if (clearing_addr == KV_CACHE_SETS-1) clearing <= 1'b0;
  end
end

logic read_waiting = 1'b0;
logic [1:0] wait_cnt = '0;
logic [63:0] key_C;

always_comb begin 
  ready = !clearing;
  lookup_req.ready = !read_waiting && !clearing;
  wr.ready = !clearing && !(lookup_req.valid && lookup_req.ready);
end

always_ff @(posedge aclk) begin
  if (aresetn == 1'b0) begin
    read_waiting <= 1'b0;
    wait_cnt <= '0;
    key_C <= '0;
    lookup_rsp.valid <= 1'b0;
  end else begin
    lookup_rsp.valid <= 1'b0;
    if (lookup_req.valid && lookup_req.ready) begin
      read_waiting <= 1'b1;
      wait_cnt <= '0;
      key_C <= lookup_req.data.key;
    end else if (read_waiting) begin
      if (wait_cnt == RAM_LATENCY - 1) begin
        lookup_rsp.data.hit <= 1'b0;
        lookup_rsp.data.has_free <= 1'b0;
        for (int i = 0; i < KV_CACHE_ASSOC; ++i) begin
          if (ram_output[i].valid && ram_output[i].key == key_C) begin
            lookup_rsp.data.hit <= 1'b1;
            lookup_rsp.data.hit_assoc <= i;
          end
          if (!ram_output[i].valid)begin
            lookup_rsp.data.has_free <= 1'b1;
            lookup_rsp.data.free_assoc <= i;
          end
        end
        lookup_rsp.valid <= 1'b1;
        read_waiting <= 1'b0;
      end else wait_cnt <= wait_cnt + 1;
    end
  end
end

always_comb begin
  ram_en = read_waiting;
  ram_addr = '0;
  for (int i = 0; i < KV_CACHE_ASSOC; ++i) begin
    ram_we[i] = 1'b0;
    ram_input[i] = 'b0;
  end

  if (clearing) begin
    ram_en = 1'b1;
    ram_addr = clearing_addr;
    for (int i = 0; i < KV_CACHE_ASSOC; ++i) begin
      ram_we[i] = 1'b1;
    end
  end else if (lookup_req.valid && lookup_req.ready) begin
    ram_en = 1'b1;
    ram_addr = lookup_req.data.set;
  end else if (wr.valid && wr.ready) begin
    ram_en = 1'b1;
    ram_we[wr.data.assoc] = 1'b1;
    ram_addr = wr.data.set;
    ram_input[wr.data.assoc].valid = wr.data.entry_valid;
    ram_input[wr.data.assoc].key = wr.data.key;
  end
end

endmodule
