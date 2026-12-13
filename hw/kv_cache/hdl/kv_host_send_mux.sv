import kvDefs::*;
import lynxTypes::*;

module kv_host_send_mux (
  input logic aclk,
  input logic aresetn,

  metaIntf.s cache_sq_wr,
  metaIntf.s cpl_sq_wr,
  metaIntf.m sq_wr,

  AXI4SR.s cache_host_send,
  AXI4SR.s cpl_host_send,
  AXI4SR.m axis_host_send
);

// sq_wr: the writer when it offers a request, else kv_cache
always_comb begin
  if (cpl_sq_wr.valid) begin
    sq_wr.valid = 1'b1;
    sq_wr.data  = cpl_sq_wr.data;
  end else begin
    sq_wr.valid = cache_sq_wr.valid;
    sq_wr.data  = cache_sq_wr.data;
  end
  cpl_sq_wr.ready   = sq_wr.ready &&  cpl_sq_wr.valid;
  cache_sq_wr.ready = sq_wr.ready && !cpl_sq_wr.valid;
end

// axis_host_send: same rule, all stream fields
always_comb begin
  if (cpl_host_send.tvalid) begin
    axis_host_send.tvalid = 1'b1;
    axis_host_send.tdata  = cpl_host_send.tdata;
    axis_host_send.tkeep  = cpl_host_send.tkeep;
    axis_host_send.tlast  = cpl_host_send.tlast;
    axis_host_send.tid    = cpl_host_send.tid;
  end else begin
    axis_host_send.tvalid = cache_host_send.tvalid;
    axis_host_send.tdata  = cache_host_send.tdata;
    axis_host_send.tkeep  = cache_host_send.tkeep;
    axis_host_send.tlast  = cache_host_send.tlast;
    axis_host_send.tid    = cache_host_send.tid;
  end
  cpl_host_send.tready   = axis_host_send.tready &&  cpl_host_send.tvalid;
  cache_host_send.tready = axis_host_send.tready && !cpl_host_send.tvalid;
end

// synthesis translate_off
assert property (@(posedge aclk) disable iff (!aresetn) !(cpl_sq_wr.valid && cache_sq_wr.valid))
  else $error("sq_wr offered by kv_cache and kv_cpl_writer in the same cycle");
assert property (@(posedge aclk) disable iff (!aresetn) !(cpl_host_send.tvalid && cache_host_send.tvalid))
  else $error("axis_host_send[0] offered by kv_cache and kv_cpl_writer in the same cycle");
// synthesis translate_on

endmodule
