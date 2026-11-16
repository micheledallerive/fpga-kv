import lynxTypes::*;

// Control path: CPU -> CSRs -> FSM
logic        cmd_valid;     // one-cycle pulse when the CPU writes Control
logic [2:0]  cmd_op;        // 1 = Put, 2 = Get, 3 = Exists, 4 = Remove
logic [63:0] cmd_key;       // last value written to Key
logic [2:0]  status;        // 0 = Busy, 1 = Ok, 2 = Full, 3 = DataTransfer, 4 = Miss

kv_ctrl_slave inst_ctrl (
    .aclk      (aclk),
    .aresetn   (aresetn),
    .axi_ctrl  (axi_ctrl),
    .cmd_valid (cmd_valid),
    .cmd_op    (cmd_op),
    .cmd_key   (cmd_key),
    .status    (status)
);

// Data path: PUT beats in on axis_host_recv[0], GET beats out on axis_host_send[0]
kv_cache inst_cache (
    .aclk      (aclk),
    .aresetn   (aresetn),
    .cmd_valid (cmd_valid),
    .cmd_op    (cmd_op),
    .cmd_key   (cmd_key),
    .status    (status),
    .s_axis    (axis_host_recv[0]),
    .m_axis    (axis_host_send[0])
);

// Unused ports
always_comb notify.tie_off_m();
always_comb sq_rd.tie_off_m();
always_comb sq_wr.tie_off_m();
always_comb cq_rd.tie_off_s();
always_comb cq_wr.tie_off_s();

