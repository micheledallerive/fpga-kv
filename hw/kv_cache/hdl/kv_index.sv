import kvDefs::*;

/**
 * @brief   Index for the HBM KV cache
 *
 *  @param N_ASSOC      Set associativity
 *  @param N_SETS       Number of sets per associativity
 */
module kv_index #(
  parameter integer N_ASSOC_BITS,
  parameter integer N_SETS_BITS
) (
  input logic aclk,
  input logic aresetn,
  input logic clr_valid,
  output logic ready,

  // Lookup
  input logic lookup_valid,
  output logic lookup_ready,
  input logic [N_SETS_BITS-1:0] lookup_set,
  input logic [KEY_BITS-1:0] lookup_key,
  output logic lookup_done,
  output logic lookup_hit,
  output logic [N_ASSOC_BITS-1:0] hit_assoc,
  output logic has_free,
  output logic [N_ASSOC_BITS-1:0] free_assoc,

  // Write one way
  input logic wr_valid,
  output logic wr_ready,
  input logic [N_SETS_BITS-1:0] wr_set,
  input logic [N_ASSOC_BITS-1:0] wr_assoc,
  input logic wr_entry_valid,
  input logic [KEY_BITS-1:0] wr_key
);

if (KV_INDEX_ENTRY_BITS != 72) begin : g_check_entry
  $error("kv_index_entry_t must be 72 bits (one URAM width), got %0d", $bits(kv_index_entry_t));
end

localparam integer N_ASSOC = 2**N_ASSOC_BITS;
localparam integer N_SETS = 2**N_SETS_BITS;

localparam integer RAM_ADDR_BITS = N_SETS_BITS;
localparam integer RAM_DATA_BITS = KV_INDEX_ENTRY_BITS;
localparam integer RAM_LATENCY = 2;

// We create a ram instance per associativity, each of size N_SETS

logic ram_en;
logic ram_we[N_ASSOC];
logic [RAM_ADDR_BITS-1:0] ram_addr;

kv_index_entry_t ram_input[N_ASSOC];
kv_index_entry_t ram_output[N_ASSOC];

for (genvar i = 0; i < N_ASSOC; ++i) begin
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
    if (clearing_addr == N_SETS-1) clearing <= 1'b0;
  end
end

logic read_waiting = 1'b0;
logic [1:0] wait_cnt = '0;
logic [63:0] lookup_key_C;

assign ready = !clearing;

assign lookup_ready = !read_waiting && !clearing;
assign wr_ready = !clearing && !(lookup_valid && lookup_ready);

always_ff @(posedge aclk) begin
  if (aresetn == 1'b0) begin
    read_waiting <= 1'b0;
    wait_cnt <= '0;
    lookup_key_C <= '0;
    lookup_done <= 1'b0;
  end else begin
    lookup_done <= 1'b0;
    if (lookup_valid && lookup_ready) begin
      read_waiting <= 1'b1;
      wait_cnt <= '0;
      lookup_key_C <= lookup_key;
    end else if (read_waiting) begin
      if (wait_cnt == RAM_LATENCY - 1) begin
        lookup_hit <= 1'b0;
        has_free <= 1'b0;
        for (int i = 0; i < N_ASSOC; ++i) begin
          if (ram_output[i].valid && ram_output[i].key == lookup_key_C) begin
            lookup_hit <= 1'b1;
            hit_assoc <= i;
          end
          if (!ram_output[i].valid)begin
            has_free <= 1'b1;
            free_assoc <= i;
          end
        end
        lookup_done <= 1'b1;
        read_waiting <= 1'b0;
      end else wait_cnt <= wait_cnt + 1;
    end
  end
end

always_comb begin
  ram_en = read_waiting;
  ram_addr = '0;
  for (int i = 0; i < N_ASSOC; ++i) begin
    ram_we[i] = 1'b0;
    ram_input[i] = 'b0;
  end

  if (clearing) begin
    ram_en = 1'b1;
    ram_addr = clearing_addr;
    for (int i = 0; i < N_ASSOC; ++i) begin
      ram_we[i] = 1'b1;
    end
  end else if (lookup_valid && lookup_ready) begin
    ram_en = 1'b1;
    ram_addr = lookup_set;
  end else if (wr_valid && wr_ready) begin
    ram_en = 1'b1;
    ram_we[wr_assoc] = 1'b1;
    ram_addr = wr_set;
    ram_input[wr_assoc].valid = wr_entry_valid;
    ram_input[wr_assoc].key = wr_key;
  end
end

endmodule
