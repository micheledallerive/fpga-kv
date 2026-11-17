import lynxTypes::*;
import kvDefs::*;

module kv_cache (
    input  logic        aclk,
    input  logic        aresetn,
    input  logic        cmd_valid,
    input  logic [2:0]  cmd_op,
    input  logic [KEY_BITS-1:0] cmd_key,
    input  logic [VADDR_BITS-1:0] mem_addr,
    input  logic [63:0] mem_len, // Ignored for now, we assume mem_len == 
    input  logic [PID_BITS-1:0] tid,
    output logic [2:0]  status,

    metaIntf.m sq_rd,
    metaIntf.m sq_wr,
    metaIntf.s cq_rd,
    metaIntf.s cq_wr,

    AXI4SR.s axis_host_recv,
    AXI4SR.m axis_host_send,
    AXI4SR.s axis_card_recv,
    AXI4SR.m axis_card_send
);

localparam logic [3:0] OP_PUT = 1, OP_GET = 2, OP_EXISTS = 3, OP_REMOVE = 4, OP_CLEAR = 5;
localparam logic [2:0] ST_BUSY = 0, ST_OK = 1, ST_FULL = 2, ST_DATA = 3, ST_MISS = 4;

localparam integer N_SLOTS = 128;
localparam integer SLOT_BITS = $clog2(N_SLOTS);

localparam integer VALUE_BYTES = 1024;
localparam integer NUM_BEATS = VALUE_BYTES / 64;
localparam integer BEAT_BITS = $clog2(NUM_BEATS);

logic [KEY_BITS-1:0] key_C;
logic [KV_CACHE_SETS_BITS-1:0] key_index;


logic clr_valid;
logic index_ready;

logic index_lookup_ready;
logic index_wr_ready;

logic index_lookup_valid;
logic [KV_CACHE_SETS_BITS-1:0] index_lookup_set;

logic index_lookup_done;
logic index_lookup_hit;
logic [KV_CACHE_ASSOC_BITS-1:0] index_hit_assoc;
logic index_has_free;
logic [KV_CACHE_ASSOC_BITS-1:0] index_free_assoc;

logic index_wr_valid;
logic [KV_CACHE_SETS_BITS-1:0] index_wr_set;
logic [KV_CACHE_ASSOC_BITS-1:0] index_wr_assoc;
logic index_wr_entry_valid;
logic [KEY_BITS-1:0] index_wr_key;

kv_index #(
  .N_ASSOC_BITS(KV_CACHE_ASSOC_BITS),
  .N_SETS_BITS(KV_CACHE_SETS_BITS)
) cache_ram_index (
  .aclk (aclk),
  .aresetn (aresetn),
  .clr_valid (clr_valid),
  .ready (index_ready),

  .lookup_ready (index_lookup_ready),
  .wr_ready (index_wr_ready),

  // Lookup
  .lookup_valid (index_lookup_valid),
  .lookup_set (index_lookup_set),
  .lookup_key (key_C),
  .lookup_done (index_lookup_done),
  .lookup_hit (index_lookup_hit),
  .hit_assoc (index_hit_assoc),
  .has_free (index_has_free),
  .free_assoc (index_free_assoc),

  // Write one way
  .wr_valid (index_wr_valid),
  .wr_set (index_wr_set),
  .wr_assoc (index_wr_assoc),
  .wr_entry_valid (index_wr_entry_valid),
  .wr_key (index_wr_key)
);

logic store_valid;
logic store_write;
logic [VADDR_BITS-1:0] store_vaddr;

logic store_ready;
logic store_done;

kv_store #(
  .PAYLOAD_LEN(VALUE_BYTES)
) cache_hbm_store (
  .aclk (aclk),
  .aresetn (aresetn),

  .valid (store_valid),
  .ready (store_ready),
  .write (store_write),
  .done (store_done),
  .vaddr (store_vaddr),
  .tid (tid),

  .sq_rd,
  .sq_wr,
  .cq_rd,
  .cq_wr,
  .axis_host_recv,
  .axis_host_send,
  .axis_card_recv,
  .axis_card_send
);

logic hash_in_valid;
logic hash_out_valid;

kv_hash #(
  .OUT_BITS(KV_CACHE_SETS_BITS)
) hashing (
  .aclk,
  .in_valid(hash_in_valid),
  .in_data(key_C),
  .out_data(key_index),
  .out_valid(hash_out_valid)
);

typedef enum logic [3:0] {
  S_IDLE,        // wait for cmd_valid from kv_ctrl_slave
  S_HASH,        // kv_hash: in_valid pulse, wait out_valid -> set
  S_LOOKUP,      // kv_index: lookup_valid pulse, wait lookup_done
  S_DECIDE,      // choose the next step from op, hit and has_free
  S_STORE,       // kv_store: one 1 KiB HBM read or write, wait done
  S_INDEX_WR,    // kv_index: wr_valid pulse (1 cycle)
  S_CLEAR,       // kv_index: clr_valid pulse
  S_CLEAR_WAIT,  // wait ready
  S_DONE         // write status, back to S_IDLE
} state_t;

state_t state = S_IDLE;

`define KV_SLOT_VADDR(way) \
  (mem_addr + VADDR_BITS'({key_index, way, {VALUE_BYTES_BITS{1'b0}}}))

always_ff @(posedge aclk) begin
  if (aresetn == 1'b0) begin
    state <= S_IDLE;
    status <= ST_OK;
    index_lookup_valid <= 1'b0;
    hash_in_valid <= 1'b0;
    index_wr_valid <= 1'b0;
    store_valid <= 1'b0;
    clr_valid <= 1'b0;
  end else begin
    case (state)
      S_IDLE: begin
        if (cmd_valid) begin
          status <= ST_BUSY;
          if (cmd_op == OP_CLEAR) begin
            clr_valid <= 1'b1;
            state <= S_CLEAR;
          end else begin
            key_C <= cmd_key;
            state <= S_HASH;
          end
        end
      end
      S_HASH: begin
        hash_in_valid <= 1'b1;
        if (hash_out_valid) begin
          hash_in_valid <= 1'b0;
          index_lookup_valid <= 1'b1;
          index_lookup_set <= key_index;
          state <= S_LOOKUP;
        end
      end
      S_LOOKUP: begin
        if (index_lookup_valid && index_lookup_ready) index_lookup_valid <= 1'b0;
        if (index_lookup_done) state <= S_DECIDE;
      end
      S_DECIDE: begin
        case (cmd_op) 
          OP_EXISTS: begin
            if (index_lookup_hit) status <= ST_OK;
            else status <= ST_MISS;
            state <= S_DONE;
          end
          OP_REMOVE: begin
            if (!index_lookup_hit) begin
              status <= ST_MISS;
              state <= S_DONE;
            end else begin
              index_wr_set <= key_index;
              index_wr_assoc <= index_hit_assoc;
              index_wr_entry_valid <= 1'b0;
              index_wr_key <= '0;
              index_wr_valid <= 1'b1;
              state <= S_INDEX_WR;
            end 
          end
          OP_GET: begin
            if (!index_lookup_hit) begin
              status <= ST_MISS;
              state <= S_DONE;
            end else begin
              store_write <= 1'b0;
              index_wr_assoc <= index_hit_assoc;
              store_vaddr <= `KV_SLOT_VADDR(index_hit_assoc);
              store_valid <= 1'b1;
              state <= S_STORE;
            end
          end
          OP_PUT: begin
            if (index_lookup_hit) begin
              index_wr_assoc <= index_hit_assoc;
              store_vaddr <= `KV_SLOT_VADDR(index_hit_assoc);
              store_write <= 1'b1;
              store_valid <= 1'b1;
              state <= S_STORE;
            end else if (index_has_free) begin
              index_wr_assoc <= index_free_assoc;
              store_vaddr <= `KV_SLOT_VADDR(index_free_assoc);
              store_write <= 1'b1;
              store_valid <= 1'b1;
              state <= S_STORE;
            end else begin
              status <= ST_FULL;
              state <= S_DONE;
            end
          end
          default: begin
            status <= ST_OK;
            state <= S_DONE;
          end
        endcase
      end
      S_STORE: begin
        if (store_valid && store_ready) begin
          store_valid <= 1'b0;
          status <= ST_DATA;
        end
        if (store_done) begin
          if (store_write) begin
            index_wr_set <= key_index;
            index_wr_entry_valid <= 1'b1;
            index_wr_key <= key_C;
            index_wr_valid <= 1'b1;
            state <= S_INDEX_WR;
          end else begin
            status <= ST_OK;
            state <= S_DONE;
          end
        end
      end
      S_INDEX_WR: begin
        if (index_wr_valid && index_wr_ready) begin
          index_wr_valid <= 1'b0;
          status <= ST_OK;
          state  <= S_DONE;
        end
      end
      S_CLEAR: begin
        if (clr_valid && index_ready) begin
          clr_valid <= 1'b0;
          state <= S_CLEAR_WAIT;
        end
      end
      S_CLEAR_WAIT: begin
        if (index_ready) begin
          status <= ST_OK;
          state <= S_DONE;
        end
      end
      S_DONE: begin
        state <= S_IDLE;
      end
    default:;
    endcase
  end
end

endmodule

