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

  metaIntf.m sq_wr,
  AXI4SR.m axis_host_send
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

logic sq_wr_valid = 1'b0;
logic axis_host_send_valid = 1'b0;

always_comb begin
  cpl.tag = req_C.tag;
  cpl.phase = phase[req_C.qid];
  cpl.status = 8'(req_C.status);
  cpl.reserved = '0;

  sq_wr.valid = sq_wr_valid;
  sq_wr.data = 0;
  sq_wr.data.opcode = LOCAL_WRITE;
  sq_wr.data.strm = STRM_HOST;
  sq_wr.data.dest = 0;
  sq_wr.data.pid = queue_ctid[req_C.qid];
  sq_wr.data.vaddr = cq_base[req_C.qid] + slot[req_C.qid] * 8;
  sq_wr.data.len = 8;
  sq_wr.data.last = 0;

  axis_host_send.tvalid = axis_host_send_valid;
  axis_host_send.tdata = '0;
  axis_host_send.tdata[63:0] = cpl;
  axis_host_send.tkeep = 64'hFF;
  axis_host_send.tid = '0;
  axis_host_send.tlast = 1'b1;
end

logic sq_wr_done = 1'b0;
logic host_send_done = 1'b0;

always_ff @(posedge aclk) begin
  if (!aresetn) begin
    for (int i = 0; i < KV_NUM_SQS; ++i) begin
      phase[i] <= 1'b1;
      slot[i] <= '0;
    end
    sq_wr_done <= 1'b0;
    host_send_done <= 1'b0;
    state <= S_IDLE;
    sq_wr_valid <= 1'b0;
    axis_host_send_valid <= 1'b0;
  end else begin
    case (state)
      S_IDLE: begin
        if (cpl_req.valid && cpl_req.ready) begin
          // Accept new cpl req
          req_C <= cpl_req.data;

          sq_wr_done <= 1'b0;
          host_send_done <= 1'b0;

          sq_wr_valid <= 1'b1;
          axis_host_send_valid <= 1'b1;

          state <= S_WRITE;
        end
      end
      S_WRITE: begin
        if (sq_wr.valid && sq_wr.ready) begin
          sq_wr_valid <= 1'b0;
          sq_wr_done <= 1'b1;
        end
        if (axis_host_send_valid && axis_host_send.tready) begin
          axis_host_send_valid <= 1'b0;
          host_send_done <= 1'b1;
        end
        if (sq_wr_done && host_send_done) begin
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
