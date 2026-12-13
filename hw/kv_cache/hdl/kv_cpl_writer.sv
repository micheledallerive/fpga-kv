import kvDefs::*;
import lynxTypes::VADDR_BITS, lynxTypes::PID_BITS;

module kv_cpl_writer (
  input logic aclk,
  input logic aresetn,

  metaIntf.s cpl_req, // STYPE `kv_cpl_req_t`

  input logic [VADDR_BITS-1:0] cq_base[KV_NUM_SQS],
  input logic [4:0] cq_size_bits [KV_NUM_SQS],
  input logic [PID_BITS-1:0] queue_ctid[KV_NUM_SQS],
  input logic [KV_NUM_SQS-1:0] cq_reset,

  metaIntf.m dma_cmd
);

typedef enum {
  S_IDLE,
  S_WRITE
} state_t;

state_t state = S_IDLE;

always_comb begin
  cpl_req.ready = state == S_IDLE;
end

kv_cpl_req_t req_C;
kv_cpl_t cpl;

logic [7:0] phase[KV_NUM_SQS];
logic [31:0] slot[KV_NUM_SQS];

always_comb begin
  cpl.tag = req_C.tag;
  cpl.phase = phase[req_C.qid];
  cpl.status = 8'(req_C.status);
  cpl.reserved = '0;

  dma_cmd.data = '0;
  dma_cmd.data.op = DMA_INLINE_TO_HOST;
  dma_cmd.data.host_vaddr = cq_base[req_C.qid] + slot[req_C.qid] * 8;
  dma_cmd.data.host_pid = queue_ctid[req_C.qid];
  dma_cmd.data.arg.inline_data = cpl;
end

always_ff @(posedge aclk) begin
  if (!aresetn) begin
    for (int i = 0; i < KV_NUM_SQS; ++i) begin
      phase[i] <= 1'b1;
      slot[i] <= '0;
    end
    state <= S_IDLE;
    dma_cmd.valid <= 1'b0;
  end else begin
    case (state)
      S_IDLE: begin
        if (cpl_req.valid && cpl_req.ready) begin
          // Accept new cpl req
          req_C <= cpl_req.data;

          dma_cmd.valid <= 1'b1;

          state <= S_WRITE;
        end
      end
      S_WRITE: begin
        if (dma_cmd.valid && dma_cmd.ready) begin
          dma_cmd.valid <= 1'b0;
          // Done
          if (((slot[req_C.qid] + 1) & ((1 << cq_size_bits[req_C.qid])-1)) == 0) begin
            phase[req_C.qid] <= phase[req_C.qid] + 1;
            slot[req_C.qid] <= '0;
          end else begin
            slot[req_C.qid] <= slot[req_C.qid] + 1;
          end
          state <= S_IDLE;
        end
      end
      default:;
    endcase
    for (int i = 0; i < KV_NUM_SQS; ++i) begin
      if (cq_reset[i]) begin
        slot[i]  <= '0;
        phase[i] <= 8'd1;
      end
    end
  end
end

endmodule
