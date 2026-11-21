import kvDefs::*;
import lynxTypes::*;

module kv_store (
  input logic aclk,
  input logic aresetn,

  input logic valid,
  output logic ready,
  input logic write,
  output logic done,

  input logic [VADDR_BITS-1:0] vaddr,
  input logic [PID_BITS-1:0] tid,

  input logic [BLOCK_BYTES_BITS-1:0] block_bytes,

  metaIntf.m sq_rd,
  metaIntf.m sq_wr,
  metaIntf.s cq_rd,
  metaIntf.s cq_wr,

  AXI4SR.s axis_host_recv,
  AXI4SR.m axis_host_send,
  AXI4SR.s axis_card_recv[N_CARD_AXI],
  AXI4SR.m axis_card_send[N_CARD_AXI]
);

localparam integer N_BEATS_BITS = BLOCK_BYTES_BITS-6;
localparam integer N_CH = N_CARD_AXI;
localparam integer CH_BITS = (N_CH > 1) ? $clog2(N_CH) : 1;

logic [N_BEATS_BITS-1:0] n_beats;
logic [BLOCK_BYTES_BITS-1:0] part_bytes; // bytes per card channel

always_comb begin
  n_beats = N_BEATS_BITS'(block_bytes / 64);
  part_bytes = block_bytes >> $clog2(N_CH);
end

logic [N_BEATS_BITS-1:0] wr_beat_cnt = '0;
logic wr_active = 1'b0;

logic [N_BEATS_BITS-1:0] rd_beat_cnt = '0;
logic rd_active = 1'b0;

// Beat k of a block goes to / comes from card channel k % N_CH
logic [CH_BITS-1:0] ch = '0;

logic [N_CH-1:0] card_send_tready;
logic [N_CH-1:0] card_recv_tvalid;
logic [AXI_DATA_BITS-1:0] card_recv_tdata [N_CH];
logic [AXI_DATA_BITS/8-1:0] card_recv_tkeep [N_CH];

for (genvar i = 0; i < N_CH; ++i) begin : g_card
  always_comb begin
    axis_card_send[i].tdata = axis_host_recv.tdata;
    axis_card_send[i].tkeep = axis_host_recv.tkeep;
    axis_card_send[i].tid = tid;
    axis_card_send[i].tlast = (wr_beat_cnt == n_beats - N_BEATS_BITS'(N_CH - i));
    axis_card_send[i].tvalid = axis_host_recv.tvalid && wr_active && (ch == CH_BITS'(i));
    card_send_tready[i] = axis_card_send[i].tready;

    card_recv_tvalid[i] = axis_card_recv[i].tvalid;
    card_recv_tdata[i] = axis_card_recv[i].tdata;
    card_recv_tkeep[i] = axis_card_recv[i].tkeep;
    axis_card_recv[i].tready = axis_host_send.tready && rd_active && (ch == CH_BITS'(i));
  end
end

always_comb begin
  axis_host_recv.tready = card_send_tready[ch] && wr_active;

  axis_host_send.tdata = card_recv_tdata[ch];
  axis_host_send.tkeep = card_recv_tkeep[ch];
  axis_host_send.tid = tid;
  axis_host_send.tlast = (rd_beat_cnt == n_beats - 1);
  axis_host_send.tvalid = card_recv_tvalid[ch] && rd_active;
end

logic busy_C = 1'b0;
logic write_C;
logic [VADDR_BITS-1:0] vaddr_C;
logic [CH_BITS:0] req_cnt; // card requests sent
logic [CH_BITS:0] ack_cnt; // card completions received

always_comb ready = !busy_C;

always_comb begin
  sq_wr.data        = 0;
  sq_wr.data.opcode = LOCAL_WRITE;
  sq_wr.data.strm   = STRM_CARD;
  sq_wr.data.dest   = DEST_BITS'(req_cnt);
  sq_wr.data.pid    = tid;
  sq_wr.data.vaddr  = vaddr_C + VADDR_BITS'(req_cnt) * VADDR_BITS'(part_bytes);
  sq_wr.data.len    = part_bytes;
  sq_wr.data.last   = 1'b1;
  sq_wr.valid       = busy_C && write_C && (req_cnt < N_CH);

  sq_rd.data        = 0;
  sq_rd.data.opcode = LOCAL_READ;
  sq_rd.data.strm   = STRM_CARD;
  sq_rd.data.dest   = DEST_BITS'(req_cnt);
  sq_rd.data.pid    = tid;
  sq_rd.data.vaddr  = vaddr_C + VADDR_BITS'(req_cnt) * VADDR_BITS'(part_bytes);
  sq_rd.data.len    = part_bytes;
  sq_rd.data.last   = 1'b1;
  sq_rd.valid       = busy_C && !write_C && (req_cnt < N_CH);

  cq_wr.ready = 1'b1;
  cq_rd.ready = 1'b1;
end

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
    req_cnt   <= '0;
    ack_cnt   <= '0;
    wr_beat_cnt <= '0;
    rd_beat_cnt <= '0;
    ch <= '0;
  end else if (busy_C) begin
    if ((write_C && sq_wr.ready && sq_wr.valid) || (!write_C && sq_rd.ready && sq_rd.valid))
      req_cnt <= req_cnt + 1'b1;
    if (axis_host_recv.tvalid && axis_host_recv.tready) begin
      wr_beat_cnt <= wr_beat_cnt + 1'b1;
      ch <= (ch == CH_BITS'(N_CH - 1)) ? '0 : ch + 1'b1;
      if (wr_beat_cnt == n_beats - 1)
        wr_active <= 1'b0;
    end
    if (axis_host_send.tvalid && axis_host_send.tready) begin
      rd_beat_cnt <= rd_beat_cnt + 1'b1;
      ch <= (ch == CH_BITS'(N_CH - 1)) ? '0 : ch + 1'b1;
      if (rd_beat_cnt == n_beats - 1)
        rd_active <= 1'b0;
    end
    if ((write_C && cq_wr.valid && !cq_wr.data.host) || (!write_C && cq_rd.valid && !cq_rd.data.host))
      ack_cnt <= ack_cnt + 1'b1;
    if (req_cnt == N_CH && ack_cnt == N_CH && ((write_C && !wr_active) || (!write_C && !rd_active))) begin
      done <= 1'b1;
      busy_C <= 1'b0;
    end
  end
end

endmodule
