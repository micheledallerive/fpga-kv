import lynxTypes::*;
import kvDefs::*;

logic [VADDR_BITS-1:0] mem_addr; // HBM address of the cache
logic [PID_BITS-1:0] tid; // Coyote thread ID
logic [BLOCK_BYTES_BITS-1:0] block_bytes;
logic [KV_CACHE_MAX_SETS_BITS:0] num_sets;
logic [63:0] pin_granularity;

logic         admin_cmd_valid;
kv_admin_op_t admin_cmd_op;
kv_status_t   admin_cmd_status;

metaIntf #(
    .STYPE(kv_req_t)
 ) req_push[KV_NUM_SQS] (
    .aclk   (aclk),
    .aresetn(aresetn)
);

logic [VADDR_BITS-1:0] cq_base[KV_NUM_SQS];
logic [4:0] cq_size_bits[KV_NUM_SQS];
logic [PID_BITS-1:0] queue_ctid[KV_NUM_SQS];
logic [KV_NUM_SQS-1:0] cq_reset;

kv_axi_ctrl_parser inst_ctrl (
    .aclk        (aclk),
    .aresetn     (aresetn),
    .axi_ctrl    (axi_ctrl),

    .mem_addr    (mem_addr),
    .tid         (tid),
    .block_bytes (block_bytes),
    .num_sets    (num_sets),
    .pin_granularity (pin_granularity),

    .admin_cmd_valid   (admin_cmd_valid),
    .admin_cmd_op      (admin_cmd_op),
    .admin_cmd_status  (admin_cmd_status),

    .req_push,
    .cq_base,
    .cq_size_bits,
    .cq_reset,
    .queue_ctid
);

metaIntf #(
    .STYPE(kv_req_t)
 ) current_request (
    .aclk   (aclk),
    .aresetn(aresetn)
);

kv_queues submission_queues (
    .aclk    (aclk),
    .aresetn (aresetn),
    .req_push(req_push),
    .req     (current_request)
);

metaIntf #(.STYPE(req_t)) cache_sq_wr (.aclk(aclk), .aresetn(aresetn));
metaIntf #(.STYPE(req_t)) cpl_sq_wr   (.aclk(aclk), .aresetn(aresetn));
AXI4SR cache_host_send (.aclk(aclk), .aresetn(aresetn));
AXI4SR cpl_host_send   (.aclk(aclk), .aresetn(aresetn));

kv_host_send_mux send_mux (
    .aclk           (aclk),
    .aresetn        (aresetn),
    .cache_sq_wr    (cache_sq_wr),
    .cpl_sq_wr      (cpl_sq_wr),
    .sq_wr          (sq_wr),
    .cache_host_send(cache_host_send),
    .cpl_host_send  (cpl_host_send),
    .axis_host_send (axis_host_send[0])
);

metaIntf #(
    .STYPE(kv_cpl_req_t)
 ) cpl_strm (
    .aclk   (aclk),
    .aresetn(aresetn)
);

// Data path: PUT beats in on axis_host_recv[0], GET beats out on axis_host_send[0]
kv_cache inst_cache (
    .aclk        (aclk),
    .aresetn     (aresetn),
    .mem_addr    (mem_addr),
    .tid         (tid),
    .block_bytes (block_bytes),
    .num_sets    (num_sets),
    .pin_granularity (pin_granularity),
    .admin_cmd_valid,
    .admin_cmd_op,
    .admin_cmd_status,
    .kv_req (current_request),
    .cpl_res(cpl_strm),
    .sq_rd (sq_rd),
    .sq_wr (cache_sq_wr),
    .cq_rd (cq_rd),
    .cq_wr (cq_wr),
    .axis_host_recv (axis_host_recv[0]),
    .axis_host_send (cache_host_send),
    .axis_card_recv (axis_card_recv),
    .axis_card_send (axis_card_send)
);

kv_cpl_writer cpl_writer (
    .aclk          (aclk),
    .aresetn       (aresetn),
    .cpl_req       (cpl_strm),
    .cq_base       (cq_base),
    .cq_size_bits  (cq_size_bits),
    .queue_ctid    (queue_ctid),
    .cq_reset      (cq_reset),
    .sq_wr         (cpl_sq_wr),
    .axis_host_send(cpl_host_send)
);

// Unused ports
always_comb notify.tie_off_m();
