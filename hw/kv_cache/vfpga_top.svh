import lynxTypes::*;

// Control path: CPU -> CSRs -> FSM
logic        cmd_valid;     // one-cycle pulse when the CPU writes Control
logic [2:0]  cmd_op;        // 1 = Put, 2 = Get, 3 = Exists, 4 = Remove
logic [63:0] cmd_key;       // last value written to Key
logic [2:0]  status;        // 0 = Busy, 1 = Ok, 2 = Full, 3 = DataTransfer, 4 = Miss
logic [VADDR_BITS-1:0] mem_addr; // HBM address of the cache
logic [63:0] mem_len; // Length in bytes of the HBM allocation
logic [PID_BITS-1:0] tid; // Coyote thread ID

kv_ctrl_slave inst_ctrl (
    .aclk      (aclk),
    .aresetn   (aresetn),
    .axi_ctrl  (axi_ctrl),
    .cmd_valid (cmd_valid),
    .cmd_op    (cmd_op),
    .cmd_key   (cmd_key),
    .mem_addr  (mem_addr),
    .mem_len   (mem_len),
    .tid       (tid),
    .status    (status)
);

// Data path: PUT beats in on axis_host_recv[0], GET beats out on axis_host_send[0]
kv_cache inst_cache (
    .aclk      (aclk),
    .aresetn   (aresetn),
    .cmd_valid (cmd_valid),
    .cmd_op    (cmd_op),
    .cmd_key   (cmd_key),
    .mem_addr  (mem_addr),
    .mem_len   (mem_len),
    .tid       (tid),
    .status    (status),
    .sq_rd (sq_rd),
    .sq_wr (sq_wr),
    .cq_rd (cq_rd),
    .cq_wr (cq_wr),
    .axis_host_recv (axis_host_recv[0]),
    .axis_host_send (axis_host_send[0]),
    .axis_card_recv (axis_card_recv[0]),
    .axis_card_send (axis_card_send[0])
);

// Unused ports
always_comb notify.tie_off_m();
