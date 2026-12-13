import lynxTypes::*;
import kvDefs::*;

module kv_axi_ctrl_parser (
    input  logic        aclk,
    input  logic        aresetn,
    AXI4L.s             axi_ctrl,

    // Configuration
    output logic [VADDR_BITS-1:0] mem_addr,
    output logic [PID_BITS-1:0] tid,
    output logic [BLOCK_BYTES_BITS-1:0] block_bytes,
    output logic [KV_CACHE_MAX_SETS_BITS:0] num_sets,
    output logic [63:0]  pin_granularity,
    
    // Admin commands (e.g. CLEAR)
    output logic         admin_cmd_valid,
    output kv_admin_op_t admin_cmd_op,
    input  kv_status_t   admin_cmd_status,

    // Queues
    metaIntf.m req_push[KV_NUM_SQS], // STYPE `kv_req_t`
    output logic [VADDR_BITS-1:0] cq_base[KV_NUM_SQS], 
    output logic [4:0] cq_size_bits[KV_NUM_SQS],
    output logic [KV_NUM_SQS-1:0] cq_reset,
    output logic [PID_BITS-1:0] queue_ctid[KV_NUM_SQS]
);

/////////////////////////////////////
//          CONSTANTS             //
///////////////////////////////////

localparam integer REG_HBM_ADDR = 0;
localparam integer REG_CTID = 1;
localparam integer REG_BLOCK_BYTES = 2;
localparam integer REG_NUM_SETS = 3;
localparam integer REG_PIN_GRANULARITY = 4; // How many ticks a single "pin period" is
localparam integer REG_ADMIN_CTRL = 5;
localparam integer REG_ADMIN_STATUS = 6;
localparam integer REG_LAST_UNUSED = 7;
localparam integer REG_GLOBAL_END = 2**$clog2(REG_LAST_UNUSED+1); // Excluded

localparam integer REG_Q_REQ_KEY = 0;
localparam integer REG_Q_REQ_ADDR = 1;
localparam integer REG_Q_REQ_CMD = 2;
localparam integer REG_Q_REQ_METADATA= 3;
localparam integer REG_Q_CTID = 4;
localparam integer REG_Q_CQBASE = 5;
localparam integer REG_Q_CQSIZELOG2 = 6;
localparam integer REG_Q_LAST_UNUSED = 7;
localparam integer Q_STRIDE = 8;

localparam integer N_REGS = REG_GLOBAL_END + KV_NUM_SQS * Q_STRIDE;

localparam integer ADDR_MSB = $clog2(N_REGS);
localparam integer ADDR_LSB = $clog2(AXIL_DATA_BITS/8);
localparam integer AXI_ADDR_BITS = ADDR_LSB + ADDR_MSB;

/////////////////////////////////////
//          REGISTERS             //
///////////////////////////////////
// Internal AXI registers
logic [AXI_ADDR_BITS-1:0] axi_awaddr;
logic axi_awready;
logic [AXI_ADDR_BITS-1:0] axi_araddr;
logic axi_arready;
logic [1:0] axi_bresp;
logic axi_bvalid;
logic axi_wready;
logic [AXIL_DATA_BITS-1:0] axi_rdata;
logic [1:0] axi_rresp;
logic axi_rvalid;
logic aw_en;

logic [N_REGS-1:0][AXIL_DATA_BITS-1:0] registers;

function automatic logic [AXIL_DATA_BITS-1:0] queue_register(input logic [QID_BITS-1:0] qid, input logic [$clog2(N_REGS)-1:0] register);
  return registers[REG_GLOBAL_END + qid * Q_STRIDE + register];
endfunction

logic ctrl_reg_wren;
assign ctrl_reg_wren = axi_wready && axi_ctrl.wvalid && axi_awready && axi_ctrl.awvalid;

logic request_submit_valid;
logic [QID_BITS-1:0] request_qid;
kv_req_t kv_request;

logic [ADDR_MSB-1:0] axi_write_register;
logic [ADDR_MSB-1:0] axi_read_register;
assign axi_write_register = axi_awaddr[ADDR_LSB+:ADDR_MSB];
assign axi_read_register = axi_araddr[ADDR_LSB+:ADDR_MSB];

for (genvar g = 0; g < KV_NUM_SQS; g++) begin : gen_req_push
  assign req_push[g].valid = request_submit_valid && (request_qid == g);
  assign req_push[g].data  = kv_request;
end

// Write register
always_ff @(posedge aclk) begin
    if (aresetn == 1'b0) begin
      registers <= 0;
      admin_cmd_valid <= 1'b0;
      request_submit_valid <= 1'b0;
      cq_reset <= '0;
    end
    else begin
        request_submit_valid <= 1'b0;
        admin_cmd_valid <= 1'b0;
        cq_reset <= '0;
        if (ctrl_reg_wren && axi_write_register < N_REGS) begin
          for (int i = 0; i < (AXIL_DATA_BITS/8); i++) begin
            if(axi_ctrl.wstrb[i]) begin
              registers[axi_write_register][(i*8)+:8] <= axi_ctrl.wdata[(i*8)+:8];
            end
          end
          if (axi_write_register < REG_GLOBAL_END) begin
            if (axi_write_register == REG_ADMIN_CTRL) admin_cmd_valid <= 1'b1;
          end else begin
            if (axi_write_register[$clog2(Q_STRIDE)-1:0] == REG_Q_REQ_CMD) begin
              request_submit_valid <= 1'b1;
              request_qid <= QID_BITS'((axi_write_register - REG_GLOBAL_END) >> $clog2(Q_STRIDE));
            end
            if (axi_write_register[$clog2(Q_STRIDE)-1:0] == REG_Q_CQBASE || axi_write_register[$clog2(Q_STRIDE)-1:0] == REG_Q_CQSIZELOG2) begin
              cq_reset[QID_BITS'((axi_write_register - REG_GLOBAL_END) >> $clog2(Q_STRIDE))] <= 1'b1;
            end
          end
        end
    end
end

logic ctrl_reg_rden;
assign ctrl_reg_rden = axi_arready && axi_ctrl.arvalid && !axi_rvalid;

// Read register
always_ff @(posedge aclk) begin
    if (aresetn == 1'b0) begin axi_rdata <= '0; end
    else if (ctrl_reg_rden) begin
        axi_rdata <= '0;
        if (axi_read_register == REG_ADMIN_STATUS)
            axi_rdata[2:0] <= admin_cmd_status;
        else if (axi_read_register < N_REGS)
            axi_rdata <= registers[axi_araddr[ADDR_LSB+:ADDR_MSB]];
    end
end

always_comb begin
  mem_addr = registers[REG_HBM_ADDR][VADDR_BITS-1:0];
  tid = registers[REG_CTID][PID_BITS-1:0];
  block_bytes = registers[REG_BLOCK_BYTES][BLOCK_BYTES_BITS-1:0];
  num_sets = registers[REG_NUM_SETS][KV_CACHE_MAX_SETS_BITS:0];
  pin_granularity = registers[REG_PIN_GRANULARITY];

  admin_cmd_op = kv_admin_op_t'(registers[REG_ADMIN_CTRL][0:0]);

  for (int i = 0; i < KV_NUM_SQS; ++i) begin
    cq_base[i] = queue_register(i, REG_Q_CQBASE)[VADDR_BITS-1:0];
    cq_size_bits[i] = queue_register(i, REG_Q_CQSIZELOG2)[4:0];
    queue_ctid[i] = queue_register(i, REG_Q_CTID)[PID_BITS-1:0];
  end

  kv_request.qid = request_qid;
  kv_request.ctid = queue_ctid[request_qid];
  kv_request.desc.op = kv_op_t'(queue_register(request_qid, REG_Q_REQ_CMD)[2:0]);
  kv_request.desc.key = kv_key_t'(queue_register(request_qid, REG_Q_REQ_KEY));
  kv_request.desc.addr = VADDR_BITS'(queue_register(request_qid, REG_Q_REQ_ADDR));
  kv_request.desc.req_meta = kv_request_metadata_t'(queue_register(request_qid, REG_Q_REQ_METADATA)[$bits(kv_request_metadata_t)-1:0]);
end

/////////////////////////////////////
//     STANDARD AXI CONTROL       //
///////////////////////////////////
// NOT TO BE EDITED

// I/O
assign axi_ctrl.awready = axi_awready;
assign axi_ctrl.arready = axi_arready;
assign axi_ctrl.bresp = axi_bresp;
assign axi_ctrl.bvalid = axi_bvalid;
assign axi_ctrl.wready = axi_wready;
assign axi_ctrl.rdata = axi_rdata;
assign axi_ctrl.rresp = axi_rresp;
assign axi_ctrl.rvalid = axi_rvalid;

// awready and awaddr
always_ff @(posedge aclk) begin
  if ( aresetn == 1'b0 )
    begin
      axi_awready <= 1'b0;
      axi_awaddr <= 0;
      aw_en <= 1'b1;
    end 
  else
    begin    
      if (~axi_awready && axi_ctrl.awvalid && axi_ctrl.wvalid && aw_en)
        begin
          axi_awready <= 1'b1;
          aw_en <= 1'b0;
          axi_awaddr <= axi_ctrl.awaddr;
        end
      else if (axi_ctrl.bready && axi_bvalid)
        begin
          aw_en <= 1'b1;
          axi_awready <= 1'b0;
        end
      else           
        begin
          axi_awready <= 1'b0;
        end
    end 
end  

// arready and araddr
always_ff @(posedge aclk) begin
  if ( aresetn == 1'b0 )
    begin
      axi_arready <= 1'b0;
      axi_araddr  <= 0;
    end 
  else
    begin    
      if (~axi_arready && axi_ctrl.arvalid)
        begin
          axi_arready <= 1'b1;
          axi_araddr  <= axi_ctrl.araddr;
        end
      else
        begin
          axi_arready <= 1'b0;
        end
    end 
end    

// bvalid and bresp
always_ff @(posedge aclk) begin
  if ( aresetn == 1'b0 )
    begin
      axi_bvalid  <= 0;
      axi_bresp   <= 2'b0;
    end 
  else
    begin    
      if (axi_awready && axi_ctrl.awvalid && ~axi_bvalid && axi_wready && axi_ctrl.wvalid)
        begin
          axi_bvalid <= 1'b1;
          axi_bresp  <= 2'b0;
        end                   
      else
        begin
          if (axi_ctrl.bready && axi_bvalid) 
            begin
              axi_bvalid <= 1'b0; 
            end  
        end
    end
end

// wready
always_ff @(posedge aclk) begin
  if ( aresetn == 1'b0 )
    begin
      axi_wready <= 1'b0;
    end 
  else
    begin    
      if (~axi_wready && axi_ctrl.wvalid && axi_ctrl.awvalid && aw_en )
        begin
          axi_wready <= 1'b1;
        end
      else
        begin
          axi_wready <= 1'b0;
        end
    end 
end  

// rvalid and rresp
always_ff @(posedge aclk) begin
  if ( aresetn == 1'b0 )
    begin
      axi_rvalid <= 0;
      axi_rresp  <= 0;
    end 
  else
    begin    
      if (axi_arready && axi_ctrl.arvalid && ~axi_rvalid)
        begin
          axi_rvalid <= 1'b1;
          axi_rresp  <= 2'b0;
        end   
      else if (axi_rvalid && axi_ctrl.rready)
        begin
          axi_rvalid <= 1'b0;
        end                
    end
end    

endmodule

