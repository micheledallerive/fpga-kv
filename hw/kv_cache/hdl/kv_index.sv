import kvDefs::*;

module kv_index (
  input logic aclk,
  input logic aresetn,
  input logic clr_valid,
  input logic [KV_CACHE_PIN_BITS-1:0] pin_tick,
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

localparam integer RAM_ADDR_BITS = KV_CACHE_MAX_SETS_BITS;
localparam integer RAM_DATA_BITS = KV_INDEX_ENTRY_BITS;
localparam integer RAM_LATENCY = 2;

logic ram_en;
logic ram_we[KV_CACHE_ASSOC];
logic [RAM_ADDR_BITS-1:0] ram_addr;
kv_index_entry_t ram_input[KV_CACHE_ASSOC];
kv_index_entry_t ram_output[KV_CACHE_ASSOC];

function automatic logic is_lease_alive(input kv_index_entry_t e);
  logic [KV_CACHE_PIN_BITS-1:0] left;
  left = e.lease_exp - pin_tick;
  return e.leased && left <= KV_CACHE_PIN_DURATION;
endfunction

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

logic nru_en;
logic nru_we;
logic [RAM_ADDR_BITS-1:0] nru_addr;
logic [KV_CACHE_ASSOC-1:0] nru_input;
logic [KV_CACHE_ASSOC-1:0] nru_output;

uram_sp_c #(
  .ADDR_BITS(RAM_ADDR_BITS),
  .DATA_BITS(1 * KV_CACHE_ASSOC)
) uram_index_nru (
  .clk (aclk),
  .a_en (nru_en),
  .a_we (nru_we),
  .a_addr (nru_addr),
  .a_data_in (nru_input),
  .a_data_out (nru_output)
);


function automatic logic [KV_CACHE_ASSOC-1:0] nru_use(
  input logic [KV_CACHE_ASSOC-1:0]      ref_bits,
  input logic [KV_CACHE_ASSOC_BITS-1:0] way,
  input logic bit_value
);
  if (bit_value) begin
    logic [KV_CACHE_ASSOC-1:0] used;
    used      = ref_bits;
    used[way] = 1'b1;
    return (used == '1) ? (KV_CACHE_ASSOC'(1) << way) : used;
  end else return (ref_bits & ~(KV_CACHE_ASSOC'(1) << way));
endfunction

typedef enum logic [2:0] { S_IDLE, S_READ, S_WRITE, S_PIN, S_TOUCH, S_CLEAR, S_SCRUB } state_t;
state_t state = S_IDLE;


// SCRUB state
logic scrub_valid;
logic scrub_ready;
logic [RAM_ADDR_BITS-1:0] scrub_set;
logic [RAM_ADDR_BITS-1:0] scrub_set_C;

always_comb begin
  ready = state == S_IDLE && !scrub_valid;
  scrub_ready = state == S_IDLE;
  lookup_req.ready = state == S_IDLE && !scrub_valid;
  wr.ready = state == S_IDLE && !lookup_req.valid && !scrub_valid;
end

// READ state
kv_index_lookup_req_t read_request_C;
logic [1:0] wait_cnt = '0;

// WRITE state
kv_index_wr_t wr_request_C;

// TOUCH state
logic [KV_CACHE_ASSOC-1:0] nru_read_value_C;
logic [RAM_ADDR_BITS-1:0] nru_set_C;
logic [KV_CACHE_ASSOC_BITS-1:0] nru_assoc_C;
logic nru_bit_value;

// CLEAR state
logic [RAM_ADDR_BITS-1:0] clr_addr;

kv_index_scrub inst_scrub (
  .aclk,
  .aresetn,
  .pin_tick,
  .scrub_valid,
  .scrub_ready,
  .scrub_set
);

always_comb begin
  ram_en = 1'b0;
  for (int i = 0; i < KV_CACHE_ASSOC; ++i) begin
    ram_we[i] = '0;
    ram_input[i] = '0;
  end
  ram_addr = '0;

  nru_en = 1'b0;
  nru_we = 1'b0;
  nru_addr = nru_set_C;
  nru_input = 1'b0;
  
  case (state)
    S_IDLE: begin
    end
    S_READ: begin
      ram_en = 1'b1;
      for (int i = 0; i < KV_CACHE_ASSOC; ++i) ram_we[i] = '0;
      ram_addr = read_request_C.set;

      nru_en = 1'b1;
      nru_we = 1'b0;
    end
    S_PIN: begin
      ram_en = 1'b1;
      ram_we[lookup_rsp.data.hit_assoc] = 1'b1;
      ram_addr = read_request_C.set;
      ram_input[lookup_rsp.data.hit_assoc] = ram_output[lookup_rsp.data.hit_assoc];
      ram_input[lookup_rsp.data.hit_assoc].leased = 1'b1;
      ram_input[lookup_rsp.data.hit_assoc].lease_exp = pin_tick + KV_CACHE_PIN_DURATION;

      if (read_request_C.touch) begin
        nru_en = 1'b1;
        nru_we = 1'b1;
        nru_input = nru_use(nru_read_value_C, nru_assoc_C, nru_bit_value);
      end
    end
    S_TOUCH: begin
      nru_en = 1'b1;
      nru_we = 1'b1;
      nru_input = nru_use(nru_read_value_C, nru_assoc_C, nru_bit_value);
    end
    S_WRITE: begin
      ram_en = 1'b1;
      ram_we[wr_request_C.assoc] = 1'b1;
      ram_addr = wr_request_C.set;
      ram_input[wr_request_C.assoc].valid = wr_request_C.entry_valid;
      ram_input[wr_request_C.assoc].key = wr_request_C.key;
      
      nru_en = 1'b1;
      nru_we = 1'b0;
    end
    S_CLEAR: begin
      ram_en = 1'b1;
      for (int i = 0; i < KV_CACHE_ASSOC; ++i) begin
        ram_we[i] = 1'b1;
        ram_input[i] = '0;
      end
      ram_addr = clr_addr;

      nru_en = 1'b1;
      nru_we = 1'b1;
      nru_input = '0;
      nru_addr = clr_addr;
    end
    S_SCRUB: begin
      ram_en = 1'b1;
      ram_addr = scrub_set_C;
      if (wait_cnt == RAM_LATENCY) begin
        for (int i = 0; i < KV_CACHE_ASSOC; ++i) begin
          ram_we[i] = ram_output[i].leased && !is_lease_alive(ram_output[i]);
          ram_input[i] = ram_output[i];
          ram_input[i].leased = 1'b0;
        end
      end
    end
    default:;
  endcase
end

always_ff @(posedge aclk) begin
  if (aresetn == 1'b0) begin
    state <= S_IDLE;
    lookup_rsp.valid <= 1'b0;
  end else begin
    lookup_rsp.valid <= 1'b0;
    case (state)
      S_IDLE: begin
        wait_cnt <= '0;
        if (scrub_valid) begin
          scrub_set_C <= scrub_set;
          state <= S_SCRUB;
        end 
        else if (lookup_req.valid && lookup_req.ready) begin
          // accept new read request
          // ...
          read_request_C <= lookup_req.data;
          nru_set_C <= lookup_req.data.set;
          state <= S_READ;
        end
        else if (wr.valid && wr.ready) begin
          wr_request_C <= wr.data;
          nru_set_C <= wr.data.set;
          nru_assoc_C <= wr.data.assoc;
          state <= S_WRITE;
        end
        else if (clr_valid) begin
          clr_addr <= '0;
          state <= S_CLEAR;
        end 
      end
      S_READ: begin
        if (wait_cnt == RAM_LATENCY) begin
          lookup_rsp.data.hit <= 1'b0;
          lookup_rsp.data.has_free <= 1'b0;
          lookup_rsp.data.has_evict <= 1'b0;
          state <= S_IDLE;

          nru_read_value_C <= nru_output;
          for (int i = 0; i < KV_CACHE_ASSOC; ++i) begin
            if (ram_output[i].valid && ram_output[i].key == read_request_C.key) begin
              lookup_rsp.data.hit <= 1'b1;
              lookup_rsp.data.hit_assoc <= i;

              nru_assoc_C <= i;
              nru_bit_value <= 1'b1;
              if (read_request_C.pin)
                state <= S_PIN;
              else if (read_request_C.touch)
                state <= S_TOUCH;
              else
                state <= S_IDLE;
            end
            if (!ram_output[i].valid)begin
              lookup_rsp.data.has_free <= 1'b1;
              lookup_rsp.data.free_assoc <= i;
            end
            if (!is_lease_alive(ram_output[i])) begin
              lookup_rsp.data.has_evict <= 1'b1;
              lookup_rsp.data.evict_assoc <= i;
            end
          end
          for (int i = 0; i < KV_CACHE_ASSOC; ++i) begin
            if (!nru_output[i] && !is_lease_alive(ram_output[i])) begin
              lookup_rsp.data.has_evict <= 1'b1;
              lookup_rsp.data.evict_assoc <= i;
            end
          end
          lookup_rsp.valid <= 1'b1;
        end else wait_cnt <= wait_cnt + 1;
      end
      S_TOUCH: begin
        state <= S_IDLE;
      end
      S_PIN: begin
        state <= S_IDLE;
      end
      S_WRITE: begin
        if (wait_cnt == RAM_LATENCY) begin
          nru_read_value_C <= nru_output;
          nru_bit_value <= wr_request_C.entry_valid;
          state <= S_TOUCH;
        end else wait_cnt <= wait_cnt + 1;
      end
      S_CLEAR: begin
        if (clr_addr == 2**RAM_ADDR_BITS - 1) begin
          state <= S_IDLE;
        end else clr_addr <= clr_addr + 1;
      end
      S_SCRUB: begin
        if (wait_cnt == RAM_LATENCY) state <= S_IDLE;
        else wait_cnt <= wait_cnt + 1;
      end
    endcase
  end
end


endmodule

