import lynxTypes::*;
import kvDefs::*;

module kv_queues (
  input logic aclk,
  input logic aresetn,

  metaIntf.s req_push[KV_NUM_SQS], // STYPE `kv_req_t`
  metaIntf.m req // STYPE `kv_req_t`
);

metaIntf #(.STYPE(kv_req_t)) req_q[KV_NUM_SQS] (.aclk, .aresetn);

for (genvar i = 0; i < KV_NUM_SQS; ++i) begin : gen_queues
  meta_queue #(
    .DATA_BITS($bits(kv_req_t))
   ) inst_desc_queue (
    .aclk   (aclk),
    .aresetn(aresetn),
    .s_meta (req_push[i]),
    .m_meta (req_q[i])
  );
end

meta_arbiter #(
  .N_ID     (KV_NUM_SQS),
  .N_ID_BITS(QID_BITS),
  .DATA_BITS($bits(kv_req_t))
 ) queue_rr_arbiter (
  .aclk   (aclk),
  .aresetn(aresetn),
  .s_meta (req_q),
  .m_meta (req),
  .id_out ()
);

endmodule
