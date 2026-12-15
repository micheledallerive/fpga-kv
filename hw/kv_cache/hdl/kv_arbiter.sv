import lynxTypes::*;

module kv_arbiter #(
  parameter integer N_ID,
  parameter integer DATA_BITS = AXI_DATA_BITS
) (
  input logic aclk,
  input logic aresetn,

  metaIntf.s req_q[N_ID],
  metaIntf.m req
);

localparam integer N_ID_BITS = (N_ID > 1) ? $clog2(N_ID) : 1;

logic [N_ID_BITS-1:0] rr_ptr;
logic [N_ID_BITS-1:0] selected;
logic found;

logic [N_ID-1:0] valid_snk;
logic [N_ID-1:0] ready_snk;
logic [DATA_BITS-1:0] data_snk[N_ID];

for (genvar i = 0; i < N_ID; ++i) begin : gen_io
  assign valid_snk[i] = req_q[i].valid;
  assign data_snk[i] = req_q[i].data;
  assign req_q[i].ready = ready_snk[i];
end

// Round-robin selection
always_comb begin
  selected = '0;
  found = 1'b0;

  for (int i = 0; i < N_ID; ++i) begin
    int unsigned idx;
    idx = rr_ptr + i;
    if (idx >= N_ID) idx = idx - N_ID;

    if (valid_snk[idx]) begin
      selected = N_ID_BITS'(idx);
      found = 1'b1;
      break;
    end
  end
end

// Forward selected request
always_comb begin
  req.valid = found;
  req.data = data_snk[selected];

  ready_snk = '0;
  if (found) ready_snk[selected] = req.ready;
end

// Update priority
always_ff @(posedge aclk) begin
  if (!aresetn) begin
    rr_ptr <= '0;
  end else if (found) begin
    if (req.ready) begin
      rr_ptr <= (selected == N_ID - 1) ? '0 : selected + 1'b1;
    end else begin
      rr_ptr <= selected;
    end
  end
end

endmodule
