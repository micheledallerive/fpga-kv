import lynxTypes::*;
import kvDefs::*;

module kv_ctrl_slave (
    input  logic        aclk,
    input  logic        aresetn,
    AXI4L.s             axi_ctrl,

    output logic        cmd_valid,
    output kv_op_t  cmd_op,
    output kv_key_t cmd_key,
    output logic [VADDR_BITS-1:0] mem_addr,
    output logic [PID_BITS-1:0] tid,
    output logic [BLOCK_BYTES_BITS-1:0] block_bytes,
    output logic [KV_CACHE_MAX_SETS_BITS:0] num_sets,
    output logic [63:0] pin_granularity,
    output kv_request_metadata_t req_metadata,

    input  kv_status_t  status

);

/////////////////////////////////////
//          CONSTANTS             //
///////////////////////////////////
localparam integer N_REGS = 9;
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

logic ctrl_reg_wren;
assign ctrl_reg_wren = axi_wready && axi_ctrl.wvalid && axi_awready && axi_ctrl.awvalid;

localparam integer REG_CTRL = 0;
localparam integer REG_KEY = 1;
localparam integer REG_STATUS = 2;
localparam integer REG_HBM_ADDR = 3;
localparam integer REG_CTID = 4;
localparam integer REG_BLOCK_BYTES = 5;
localparam integer REG_NUM_SETS = 6;
localparam integer REG_PIN_GRANULARITY = 7; // How many ticks a single "pin period" is
localparam integer REQ_REQ_METADATA = 8;

// Write register
always_ff @(posedge aclk) begin
    if (aresetn == 1'b0) begin
      registers <= 0;
      cmd_valid <= 1'b0;
    end
    else begin
        cmd_valid <= 1'b0;
        if (ctrl_reg_wren) begin
          if (axi_awaddr[ADDR_LSB+:ADDR_MSB] == REG_CTRL) cmd_valid <= 1'b1;
          for (int i = 0; i < (AXIL_DATA_BITS/8); i++) begin
            if(axi_ctrl.wstrb[i]) begin
              registers[axi_awaddr[ADDR_LSB+:ADDR_MSB]][(i*8)+:8] <= axi_ctrl.wdata[(i*8)+:8];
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
        if (axi_araddr[ADDR_LSB+:ADDR_MSB] == REG_STATUS)
            axi_rdata[2:0] <= status;
        else if (axi_araddr[ADDR_LSB+:ADDR_MSB] < N_REGS)
            axi_rdata <= registers[axi_araddr[ADDR_LSB+:ADDR_MSB]];
    end
end

always_comb begin
  cmd_op = kv_op_t'(registers[REG_CTRL][2:0]);
  cmd_key = registers[REG_KEY][KEY_BITS-1:0];
  mem_addr = registers[REG_HBM_ADDR][VADDR_BITS-1:0];
  tid = registers[REG_CTID][PID_BITS-1:0];
  block_bytes = registers[REG_BLOCK_BYTES][BLOCK_BYTES_BITS-1:0];
  num_sets = registers[REG_NUM_SETS][KV_CACHE_MAX_SETS_BITS:0];
  pin_granularity = registers[REG_PIN_GRANULARITY];
  req_metadata = kv_request_metadata_t'(registers[REQ_REQ_METADATA][$bits(kv_request_metadata_t)-1:0]);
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

