import lynxTypes::*;
import kvDefs::*;

// Control path: CPU -> CSRs -> FSM
logic        cmd_valid;     // one-cycle pulse when the CPU writes Control
kv_op_t  cmd_op;
logic [63:0] cmd_key;       // last value written to Key
kv_status_t  status;
logic [VADDR_BITS-1:0] mem_addr; // HBM address of the cache
logic [PID_BITS-1:0] tid; // Coyote thread ID
logic [BLOCK_BYTES_BITS-1:0] block_bytes;
logic [KV_CACHE_MAX_SETS_BITS_BITS - 1:0] set_bits;
logic [63:0] pin_granularity;
kv_request_metadata_t req_metadata;

kv_ctrl_slave inst_ctrl (
    .aclk        (aclk),
    .aresetn     (aresetn),
    .axi_ctrl    (axi_ctrl),
    .cmd_valid   (cmd_valid),
    .cmd_op      (cmd_op),
    .cmd_key     (cmd_key),
    .mem_addr    (mem_addr),
    .tid         (tid),
    .block_bytes (block_bytes),
    .set_bits    (set_bits),
    .pin_granularity (pin_granularity),
    .req_metadata (req_metadata),
    .status      (status)
);

// Data path: PUT beats in on axis_host_recv[0], GET beats out on axis_host_send[0]
kv_cache inst_cache (
    .aclk        (aclk),
    .aresetn     (aresetn),
    .cmd_valid   (cmd_valid),
    .cmd_op      (cmd_op),
    .cmd_key     (cmd_key),
    .mem_addr    (mem_addr),
    .tid         (tid),
    .block_bytes (block_bytes),
    .set_bits    (set_bits),
    .pin_granularity (pin_granularity),
    .req_metadata (req_metadata),
    .status      (status),
    .sq_rd (sq_rd),
    .sq_wr (sq_wr),
    .cq_rd (cq_rd),
    .cq_wr (cq_wr),
    .axis_host_recv (axis_host_recv[0]),
    .axis_host_send (axis_host_send[0]),
    .axis_card_recv (axis_card_recv),
    .axis_card_send (axis_card_send)
);

// Unused ports
always_comb notify.tie_off_m();
