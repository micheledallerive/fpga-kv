import lynxTypes::*;

module kv_cache (
    input  logic        aclk,
    input  logic        aresetn,
    input  logic        cmd_valid,
    input  logic [2:0]  cmd_op,
    input  logic [63:0] cmd_key,
    output logic [2:0]  status,
    AXI4SR.s            s_axis,     // PUT: 16 beats in
    AXI4SR.m            m_axis      // GET: 16 beats out
);

localparam logic [2:0] OP_PUT = 1, OP_GET = 2, OP_EXISTS = 3, OP_REMOVE = 4;
localparam logic [2:0] ST_BUSY = 0, ST_OK = 1, ST_FULL = 2, ST_DATA = 3, ST_MISS = 4;

localparam integer N_SLOTS = 128;
localparam integer SLOT_BITS = $clog2(N_SLOTS);

localparam integer VALUE_BYTES = 1024;
localparam integer NUM_BEATS = VALUE_BYTES / 64;
localparam integer BEAT_BITS = $clog2(NUM_BEATS);


logic [63:0] keys[N_SLOTS];
logic [N_SLOTS-1:0] valid;

logic ram_en;
logic [63:0] ram_we;
logic [SLOT_BITS+BEAT_BITS-1:0] ram_addr;
logic [511:0] ram_rd;

ram_sp_c #(.ADDR_BITS(SLOT_BITS + BEAT_BITS), .DATA_BITS(512)) inst_values (
  .clk (aclk),
  .a_en(ram_en),
  .a_we(ram_we),
  .a_addr(ram_addr),
  .a_data_in(s_axis.tdata),
  .a_data_out(ram_rd)
);

logic hit;
logic [SLOT_BITS-1 : 0] hit_slot;
logic has_free;
logic [SLOT_BITS-1:0] free_slot;

always_comb begin
  hit = 1'b0;
  hit_slot = '0;
  has_free = 1'b0;
  free_slot = '0;

  for (integer i = 0; i < N_SLOTS; i++) begin
    if (valid[i] && keys[i] == cmd_key) begin
      hit = 1'b1;
      hit_slot = i[SLOT_BITS-1:0];
    end
  end
  for (integer i = 0; i < N_SLOTS; i++) begin
    if (!valid[i]) begin
      has_free = 1'b1;
      free_slot = i[SLOT_BITS-1:0]; 
      break;
    end
  end
end


typedef enum logic [1:0] {S_IDLE, S_PUT, S_GET_READ, S_GET_SEND} state_t;
state_t state = S_IDLE;

localparam integer RAM_LATENCY = 2;

logic [SLOT_BITS-1:0] slot;
logic [BEAT_BITS-1:0] beat;
logic [63:0] key_q;
logic [1:0] wait_cnt;

always_comb begin
  ram_addr = {slot,beat};
  ram_en = (state == S_PUT && s_axis.tvalid) || (state == S_GET_READ);
  ram_we = (state == S_PUT) ? '1 : '0;

  s_axis.tready = (state == S_PUT);

  m_axis.tvalid = (state == S_GET_SEND);
  m_axis.tdata = ram_rd;
  m_axis.tkeep = '1;
  m_axis.tlast = (beat == NUM_BEATS - 1);
  m_axis.tid = '0;
end

always_ff @(posedge aclk) begin
  if (aresetn == 1'b0) begin
    state <= S_IDLE;
    status <= ST_OK;
    valid <= '0;
  end else begin
    case (state)
      S_IDLE:
        if (cmd_valid) begin
          case (cmd_op)
            OP_EXISTS:
              status <= hit ? ST_OK : ST_MISS;
            OP_REMOVE: begin
              if (hit) valid[hit_slot] <= '0;
              status <= hit ? ST_OK : ST_MISS;
            end
            OP_PUT:
              if (!hit && !has_free) begin
                status <= ST_FULL;
              end else begin
                slot <= hit ? hit_slot : free_slot;
                key_q <= cmd_key;
                beat <= 0;
                status <= ST_DATA;
                state <= S_PUT;
              end
            OP_GET: begin
              if (!hit) begin
                status <= ST_MISS;
              end else begin
                slot <= hit_slot;
                key_q <= cmd_key;
                wait_cnt <= 0;
                beat <= 0;
                status <= ST_DATA;
                state <= S_GET_READ;
              end
            end
            default:;
          endcase
        end
        S_PUT:begin
        if (s_axis.tvalid) begin
          beat <= beat + 1;
          if (beat == NUM_BEATS - 1) begin
            keys[slot] <= key_q;
            valid[slot] <= 1'b1;
            status <= ST_OK;
            state <= S_IDLE;
          end
        end
      end
      S_GET_READ: begin
        wait_cnt <= wait_cnt + 1;
        if (wait_cnt == RAM_LATENCY - 1) state <= S_GET_SEND;
      end
      S_GET_SEND: begin
        if (m_axis.tready) begin
          if (beat == NUM_BEATS - 1) begin
            status <= ST_OK;
            state <= S_IDLE;
          end else begin
            beat <= beat + 1;
            wait_cnt <= 0;
            state <= S_GET_READ;
          end
        end
      end
      default:;
    endcase
  end
end

endmodule

