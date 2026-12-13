import lynxTypes::*;
import kvDefs::*;

module kv_cache (
    input  logic         aclk,
    input  logic         aresetn,

    input  logic [VADDR_BITS-1:0] mem_addr,
    input  logic [PID_BITS-1:0] tid,
    input  logic [BLOCK_BYTES_BITS-1:0] block_bytes,
    input  logic [KV_CACHE_MAX_SETS_BITS:0] num_sets,
    input  logic [63:0] pin_granularity,
    
    input  logic         admin_cmd_valid,
    input  kv_admin_op_t admin_cmd_op,
    output kv_status_t   admin_cmd_status,

    metaIntf.s kv_req, // STYPE `kv_req_t`
    metaIntf.m cpl_res,

    metaIntf.m sq_rd,
    metaIntf.m sq_wr,
    metaIntf.s cq_rd,
    metaIntf.s cq_wr,

    AXI4SR.s axis_host_recv,
    AXI4SR.m axis_host_send,
    AXI4SR.s axis_card_recv[N_CARD_AXI],
    AXI4SR.m axis_card_send[N_CARD_AXI]
);

kv_req_desc_t req_desc_C;
logic [PID_BITS-1:0] req_ctid_C;
kv_cpl_req_t cpl_req_C;

logic admin_pending;
kv_admin_op_t admin_op_C;

logic [KV_CACHE_MAX_SETS_BITS-1:0] key_index;

logic clr_valid;
logic index_ready;

metaIntf #(.STYPE(kv_index_wr_t)) index_wr (.aclk, .aresetn);
metaIntf #(.STYPE(kv_index_lookup_req_t)) index_lookup_req (.aclk, .aresetn);
metaIntf #(.STYPE(kv_index_lookup_rsp_t)) index_lookup_rsp (.aclk, .aresetn);

typedef enum logic [3:0] {
  S_IDLE,        // wait for cmd_valid
  S_HASH,        // kv_hash: in_valid pulse, wait out_valid -> set
  S_LOOKUP,      // kv_index: lookup_valid pulse, wait lookup_done
  S_DECIDE,      // choose the next step from op, hit and has_free
  S_STORE,       // kv_store: one 1 KiB HBM read or write, wait done
  S_INDEX_WR,    // kv_index: wr_valid pulse (1 cycle)
  S_CLEAR,       // kv_index: clr_valid pulse
  S_CLEAR_WAIT,  // wait ready
  S_ADMIN_DONE,
  S_SUBMIT_CPL,
  S_REQ_DONE         // write status, back to S_IDLE
} state_t;

state_t state = S_IDLE;

always_comb begin 
  index_lookup_rsp.ready = 1'b1;
  index_lookup_req.data.set = key_index;
  index_lookup_req.data.key = req_desc_C.key;
  index_lookup_req.data.touch = (req_desc_C.op == OP_GET || req_desc_C.op == OP_PUT);
  index_lookup_req.data.pin = req_desc_C.req_meta.pin;

  index_wr.data.set = key_index;
  index_wr.data.key = req_desc_C.key;

  kv_req.ready = (state == S_IDLE) && !admin_pending;
  cpl_res.data = cpl_req_C;
end

logic [KV_CACHE_PIN_BITS-1:0] pin_tick;

kv_pin_counter cache_pin_counter (
  .aclk,
  .aresetn,
  .pin_granularity,
  .pin_tick
);

kv_index cache_ram_index (
  .aclk (aclk),
  .aresetn (aresetn),
  .clr_valid (clr_valid),
  .pin_tick (pin_tick),
  .ready (index_ready),

  .lookup_req (index_lookup_req),
  .lookup_rsp (index_lookup_rsp),

  // Write one way
  .wr (index_wr)
);

logic store_valid;
logic store_write;
logic [VADDR_BITS-1:0] store_vaddr;

logic store_ready;
logic store_done;

kv_store cache_hbm_store (
  .aclk (aclk),
  .aresetn (aresetn),

  .valid (store_valid),
  .ready (store_ready),
  .write (store_write),
  .done (store_done),
  .vaddr (store_vaddr),
  .tid (tid),

  .block_bytes (block_bytes),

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

logic [KV_CACHE_ASSOC_BITS-1:0] put_assoc;
assign put_assoc = index_lookup_rsp.data.hit ? index_lookup_rsp.data.hit_assoc :
                   index_lookup_rsp.data.has_free ? index_lookup_rsp.data.free_assoc :
                   index_lookup_rsp.data.evict_assoc;

kv_hash hashing (
  .aclk,
  .in_valid(hash_in_valid),
  .in_data(req_desc_C.key),
  .out_data(key_index),
  .num_sets(num_sets),
  .out_valid(hash_out_valid)
);

`define KV_SLOT_VADDR(way) \
  (mem_addr + VADDR_BITS'({key_index, way}) * VADDR_BITS'(block_bytes))

always_ff @(posedge aclk) begin
  if (aresetn == 1'b0) begin
    state <= S_IDLE;
    admin_cmd_status <= ST_OK;
    index_lookup_req.valid <= 1'b0;
    cpl_res.valid <= 1'b0;
    hash_in_valid <= 1'b0;
    index_wr.valid <= 1'b0;
    store_valid <= 1'b0;
    clr_valid <= 1'b0;
    admin_pending <= 1'b0;
    admin_op_C <= kv_admin_op_t'(0);
  end else begin
    case (state)
      S_IDLE: begin
        if (admin_pending) begin
          admin_pending <= 1'b0;
          if (admin_op_C == OP_CLEAR) begin
            clr_valid <= 1'b1;
            state <= S_CLEAR;
          end
          else
            admin_cmd_status <= ST_OK;
        end else if (kv_req.valid && kv_req.ready) begin
          req_desc_C <= kv_req.data.desc;
          req_ctid_C <= kv_req.data.ctid;
          cpl_req_C.qid <= kv_req.data.qid;
          cpl_req_C.tag <= kv_req.data.desc.req_meta.tag;
          state <= S_HASH;
        end
      end
      S_HASH: begin
        hash_in_valid <= 1'b1;
        if (hash_out_valid) begin
          hash_in_valid <= 1'b0;
          index_lookup_req.valid <= 1'b1;
          state <= S_LOOKUP;
        end
      end
      S_LOOKUP: begin
        if (index_lookup_req.valid && index_lookup_req.ready) index_lookup_req.valid <= 1'b0;
        if (index_lookup_rsp.valid) state <= S_DECIDE;
      end
      S_DECIDE: begin
        case (req_desc_C.op) 
          OP_EXISTS: begin
            if (index_lookup_rsp.data.hit) cpl_req_C.status <= ST_OK;
            else cpl_req_C.status <= ST_MISS;
            state <= S_SUBMIT_CPL;
          end
          OP_REMOVE: begin
            if (!index_lookup_rsp.data.hit) begin
              cpl_req_C.status <= ST_MISS;
              state <= S_SUBMIT_CPL;
            end else begin
              index_wr.data.assoc <= index_lookup_rsp.data.hit_assoc;
              index_wr.data.entry_valid <= 1'b0;
              index_wr.valid <= 1'b1;
              state <= S_INDEX_WR;
            end 
          end
          OP_GET: begin
            if (!index_lookup_rsp.data.hit) begin
              cpl_req_C.status <= ST_MISS;
              state <= S_SUBMIT_CPL;
            end else begin
              store_write <= 1'b0;
              index_wr.data.assoc <= index_lookup_rsp.data.hit_assoc;
              store_vaddr <= `KV_SLOT_VADDR(index_lookup_rsp.data.hit_assoc);
              store_valid <= 1'b1;
              state <= S_STORE;
            end
          end
          OP_PUT: begin
            if (!index_lookup_rsp.data.hit && !index_lookup_rsp.data.has_free && !index_lookup_rsp.data.has_evict) begin
              cpl_req_C.status <= ST_FULL;
              state <= S_SUBMIT_CPL;
            end else begin
              index_wr.data.assoc <= put_assoc;
              store_vaddr <= `KV_SLOT_VADDR(put_assoc);
              store_write <= 1'b1;
              store_valid <= 1'b1;
              state <= S_STORE;
            end
          end
          default: begin
            cpl_req_C.status <= ST_OK;
            state <= S_SUBMIT_CPL;
          end
        endcase
      end
      S_STORE: begin
        if (store_valid && store_ready) begin
          store_valid <= 1'b0;
        end
        if (store_done) begin
          if (store_write) begin
            index_wr.data.entry_valid <= 1'b1;
            index_wr.valid <= 1'b1;
            state <= S_INDEX_WR;
          end else begin
            cpl_req_C.status <= ST_OK;
            state <= S_SUBMIT_CPL;
          end
        end
      end
      S_INDEX_WR: begin
        if (index_wr.valid && index_wr.ready) begin
          index_wr.valid <= 1'b0;
          cpl_req_C.status <= ST_OK;
          state  <= S_SUBMIT_CPL;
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
          admin_cmd_status <= ST_OK;
          state <= S_ADMIN_DONE;
        end
      end
      S_ADMIN_DONE: begin
        state <= S_IDLE;
      end
      S_SUBMIT_CPL: begin
        cpl_res.valid <= 1'b1;
        state <= S_REQ_DONE;
      end
      S_REQ_DONE: begin
        if (cpl_res.valid && cpl_res.ready) begin
          cpl_res.valid <= 1'b0;
          state <= S_IDLE;
        end
      end
    default:;
    endcase
    if (admin_cmd_valid) begin
      admin_pending <= 1'b1;
      admin_op_C <= admin_cmd_op;
      admin_cmd_status <= ST_BUSY;
    end
  end
end

endmodule

