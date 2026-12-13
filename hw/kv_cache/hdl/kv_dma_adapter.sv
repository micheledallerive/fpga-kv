import kvDefs::*;
import lynxTypes::*;

module kv_dma_adapter #(
  parameter integer NUM_PORTS = 1
) (
  input logic aclk,
  input logic aresetn,

  metaIntf.s cmd[NUM_PORTS], // STYPE `kv_dma_cmd_t`
  output logic [NUM_PORTS-1:0] done,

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
localparam integer NUM_PORTS_BITS = $clog2(NUM_PORTS+1);
localparam integer N_CH = N_CARD_AXI;
localparam integer CH_BITS = (N_CH > 1) ? $clog2(N_CH) : 1;

logic [NUM_PORTS-1:0] valid_snk;
logic [NUM_PORTS-1:0] ready_snk;
kv_dma_cmd_t data_snk[NUM_PORTS-1:0];

for (genvar i = 0; i < NUM_PORTS; ++i) begin : copy_out
  assign valid_snk[i] = cmd[i].valid;
  assign cmd[i].ready = ready_snk[i];
  assign data_snk[i] = kv_dma_cmd_t'(cmd[i].data);
end


logic busy_C = 1'b0;
kv_dma_cmd_t cmd_C;
logic [NUM_PORTS_BITS-1:0] src_port_C;
logic [CH_BITS:0] rd_cnt, wr_cnt;
integer unsigned rd_target, wr_target;
logic [CH_BITS:0] rd_ack_cnt, wr_ack_cnt;

always_comb begin
  ready_snk = '0;
  for (int i = 0; i < NUM_PORTS; ++i) begin
    if (!busy_C && valid_snk[i] == 1'b1) begin
      ready_snk[i] = 1'b1;
      break;
    end
  end
end

logic [N_BEATS_BITS-1:0] n_beats;
logic [BLOCK_BYTES_BITS-1:0] part_bytes;

always_comb begin
  n_beats = N_BEATS_BITS'(block_bytes / 64);
  part_bytes = block_bytes >> $clog2(N_CH);
end

always_comb begin
  rd_target = '0;
  wr_target = '0;
  case (cmd_C.op)
    DMA_HOST_TO_CARD: begin
      rd_target = 1;
      wr_target = N_CH;
    end
    DMA_CARD_TO_HOST: begin
      rd_target = N_CH;
      wr_target = 1;
    end
    DMA_INLINE_TO_HOST: begin
      rd_target = 0;
      wr_target = 1;
    end
    default:;
  endcase
end

always_comb begin
  sq_rd.data = 0;
  sq_rd.data.opcode = LOCAL_READ;
  sq_rd.data.last   = 1'b1;
  if (cmd_C.op == DMA_HOST_TO_CARD) begin    // the one host request
    sq_rd.data.strm  = STRM_HOST;
    sq_rd.data.dest  = 0;
    sq_rd.data.pid   = cmd_C.host_pid;
    sq_rd.data.vaddr = cmd_C.host_vaddr;
    sq_rd.data.len   = block_bytes;
  end else begin                             // card request number rd_cnt
    sq_rd.data.strm  = STRM_CARD;
    sq_rd.data.dest  = DEST_BITS'(rd_cnt);
    sq_rd.data.pid   = tid;
    sq_rd.data.vaddr = cmd_C.arg.card.vaddr + VADDR_BITS'(rd_cnt) * VADDR_BITS'(part_bytes);
    sq_rd.data.len   = part_bytes;
  end
  sq_rd.valid = busy_C && (rd_cnt < rd_target);

  sq_wr.data = 0;
  sq_wr.data.opcode = LOCAL_WRITE;
  sq_wr.data.last = 1'b1;
  if (cmd_C.op == DMA_CARD_TO_HOST || cmd_C.op == DMA_INLINE_TO_HOST) begin
    sq_wr.data.strm = STRM_HOST;
    sq_wr.data.dest = 0;
    sq_wr.data.pid = cmd_C.host_pid;
    sq_wr.data.vaddr = cmd_C.host_vaddr;
    sq_wr.data.len = cmd_C.op == DMA_INLINE_TO_HOST ? 8 : block_bytes;
  end else begin
    sq_wr.data.strm = STRM_CARD;
    sq_wr.data.dest = DEST_BITS'(wr_cnt);
    sq_wr.data.pid = tid;
    sq_wr.data.vaddr = cmd_C.arg.card.vaddr + VADDR_BITS'(wr_cnt) * VADDR_BITS'(part_bytes);
    sq_wr.data.len = part_bytes;
  end
  sq_wr.valid = busy_C && (wr_cnt < wr_target);

  cq_wr.ready = 1'b1;
  cq_rd.ready = 1'b1;
end

logic [N_BEATS_BITS-1:0] wr_beat_cnt = '0;
logic wr_active = 1'b0;

logic [N_BEATS_BITS-1:0] rd_beat_cnt = '0;
logic rd_active = 1'b0;

logic inline_pending = 1'b0;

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

  if (inline_pending) begin
    axis_host_send.tdata = '0;
    axis_host_send.tdata[63:0] = cmd_C.arg.inline_data;
    axis_host_send.tkeep = 64'hFF;
    axis_host_send.tid = tid;
    axis_host_send.tlast = 1'b1;
    axis_host_send.tvalid = 1'b1;
  end else begin
    axis_host_send.tdata = card_recv_tdata[ch];
    axis_host_send.tkeep = card_recv_tkeep[ch];
    axis_host_send.tid = tid;
    axis_host_send.tlast = (rd_beat_cnt == n_beats - 1);
    axis_host_send.tvalid = card_recv_tvalid[ch] && rd_active;
  end
end

always_ff @(posedge aclk) begin
  if (aresetn == 1'b0) begin
    busy_C <= 1'b0;
    cmd_C <= '0;
    done <= '0;
    wr_active <= 1'b0;
    rd_active <= 1'b0;
    inline_pending <= 1'b0;
  end else if (busy_C) begin
    // Completion
    if (rd_ack_cnt == rd_target && wr_ack_cnt == wr_target &&
        !wr_active && !rd_active && !inline_pending) begin
      done[src_port_C] <= 1'b1;
      busy_C <= 1'b0;
    end
    // Requests
    if (sq_rd.valid && sq_rd.ready) rd_cnt <= rd_cnt + 1'b1;
    if (sq_wr.valid && sq_wr.ready) wr_cnt <= wr_cnt + 1'b1;
    // Acks
    if (cq_rd.valid && !cq_rd.data.host) rd_ack_cnt <= rd_ack_cnt + 1'b1;
    if (cq_wr.valid && !cq_wr.data.host) wr_ack_cnt <= wr_ack_cnt + 1'b1;
    // Beats
    if (axis_host_recv.tvalid && axis_host_recv.tready) begin
      wr_beat_cnt <= wr_beat_cnt + 1'b1;
      ch <= (ch == CH_BITS'(N_CH - 1)) ? '0 : ch + 1'b1;
      if (wr_beat_cnt == n_beats - 1)
        wr_active <= 1'b0;
    end
    if (rd_active && axis_host_send.tvalid && axis_host_send.tready) begin
      rd_beat_cnt <= rd_beat_cnt + 1'b1;
      ch <= (ch == CH_BITS'(N_CH - 1)) ? '0 : ch + 1'b1;
      if (rd_beat_cnt == n_beats - 1)
        rd_active <= 1'b0;
    end
    if (inline_pending && axis_host_send.tready)
      inline_pending <= 1'b0;
  end else begin
    done <= '0;
    for (int i = 0; i < NUM_PORTS; ++i) begin
      // Accept
      if (valid_snk[i] && ready_snk[i]) begin
        busy_C <= 1'b1;
        cmd_C <= data_snk[i];
        src_port_C <= NUM_PORTS_BITS'(i);
        rd_cnt <= '0;
        wr_cnt <= '0;
        rd_ack_cnt <= '0;
        wr_ack_cnt <= '0;
        wr_beat_cnt <= '0;
        rd_beat_cnt <= '0;
        ch <= '0;

        wr_active <= data_snk[i].op == DMA_HOST_TO_CARD;
        rd_active <= data_snk[i].op == DMA_CARD_TO_HOST;
        inline_pending <= data_snk[i].op == DMA_INLINE_TO_HOST;

        break;
      end
    end
  end
end

endmodule
