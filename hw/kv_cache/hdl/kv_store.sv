import kvDefs::*;
import lynxTypes::*;

module kv_store #(parameter integer PAYLOAD_LEN) (
  input logic aclk,
  input logic aresetn,

  input logic valid,
  output logic ready,
  input logic write,
  output logic done,

  input logic [VADDR_BITS-1:0] vaddr,
  input logic [PID_BITS-1:0] tid,

  metaIntf.m sq_rd,
  metaIntf.m sq_wr,
  metaIntf.s cq_rd,
  metaIntf.s cq_wr,

  AXI4SR.s axis_host_recv,
  AXI4SR.m axis_host_send,
  AXI4SR.s axis_card_recv,
  AXI4SR.m axis_card_send
);

localparam integer N_BEATS = PAYLOAD_LEN / 64;
localparam integer N_BEATS_BITS = $clog2(N_BEATS);

logic [N_BEATS_BITS-1:0] wr_beat_cnt = 1'b0;
logic wr_active = 1'b0;

logic [N_BEATS_BITS-1:0] rd_beat_cnt = 1'b0;
logic rd_active = 1'b0;

always_comb begin
  axis_card_send.tdata = axis_host_recv.tdata;
  axis_card_send.tkeep = axis_host_recv.tkeep;
  axis_card_send.tid = tid;
  axis_card_send.tlast = (wr_beat_cnt == N_BEATS - 1);
  axis_card_send.tvalid = axis_host_recv.tvalid && wr_active;
  axis_host_recv.tready = axis_card_send.tready && wr_active;

  axis_host_send.tdata = axis_card_recv.tdata;
  axis_host_send.tkeep = axis_card_recv.tkeep;
  axis_host_send.tid = tid;
  axis_host_send.tlast = (rd_beat_cnt == N_BEATS - 1);
  axis_host_send.tvalid = axis_card_recv.tvalid && rd_active;
  axis_card_recv.tready = axis_host_send.tready && rd_active;
end

logic busy_C = 1'b0;
logic write_C;
logic [VADDR_BITS-1:0] vaddr_C;
logic req_sent_C;

assign ready = !busy_C;

always_comb begin
  sq_wr.data        = 0;
  sq_wr.data.opcode = LOCAL_WRITE;
  sq_wr.data.strm   = STRM_CARD;
  sq_wr.data.dest   = 0;
  sq_wr.data.pid    = tid;
  sq_wr.data.vaddr  = vaddr_C;
  sq_wr.data.len    = PAYLOAD_LEN;
  sq_wr.data.last   = 1'b1;
  sq_wr.valid       = busy_C && write_C && !req_sent_C;

  sq_rd.data        = 0;
  sq_rd.data.opcode = LOCAL_READ;
  sq_rd.data.strm   = STRM_CARD;
  sq_rd.data.dest   = 0;
  sq_rd.data.pid    = tid;
  sq_rd.data.vaddr  = vaddr_C;
  sq_rd.data.len    = PAYLOAD_LEN;
  sq_rd.data.last   = 1'b1;
  sq_rd.valid       = busy_C && !write_C && !req_sent_C;

  cq_wr.ready = 1'b1;
  cq_rd.ready = 1'b1;
end

logic ack_recvd = 1'b0;

always_ff @(posedge aclk) begin
  done <= 1'b0;
  if (aresetn == 1'b0) begin
    busy_C <= 1'b0;
    wr_active <= 1'b0;
    rd_active <= 1'b0;
    done <= 1'b0;
  end else if (ready && valid) begin
    busy_C    <= 1'b1;
    write_C   <= write;
    vaddr_C   <= vaddr;
    wr_active <= write;
    rd_active <= !write;
    req_sent_C <= 1'b0;
    ack_recvd <= 1'b0;
    wr_beat_cnt <= '0;
    rd_beat_cnt <= '0;
  end else if (busy_C) begin
    if ((write_C && sq_wr.ready && sq_wr.valid) || (!write_C && sq_rd.ready && sq_rd.valid))
      req_sent_C <= 1'b1;
    if (axis_card_send.tvalid && axis_card_send.tready) begin
      wr_beat_cnt <= wr_beat_cnt + 1;
      if (wr_beat_cnt == N_BEATS - 1)
        wr_active <= 1'b0;
    end
    if (axis_host_send.tvalid && axis_host_send.tready) begin
      rd_beat_cnt <= rd_beat_cnt + 1;
      if (rd_beat_cnt == N_BEATS - 1)
        rd_active <= 1'b0;
    end
    if ((write_C && cq_wr.valid && !cq_wr.data.host) || (!write_C && cq_rd.valid && !cq_rd.data.host))
      ack_recvd <= 1'b1;
    if (req_sent_C && ack_recvd && ((write_C && !wr_active) || (!write_C && !rd_active))) begin
      done <= 1'b1;
      busy_C <= 1'b0;
    end
  end
end

endmodule
