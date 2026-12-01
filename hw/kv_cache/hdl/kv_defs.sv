package kvDefs;
  import lynxTypes::LEN_BITS;

  typedef enum logic [2:0] { OP_PUT = 1, OP_GET, OP_EXISTS, OP_REMOVE, OP_CLEAR } kv_op_t;
  typedef enum logic [2:0] { ST_BUSY = 0, ST_OK, ST_FULL, ST_DATA, ST_MISS } kv_status_t;
  
  typedef struct packed {
    logic pin;
  } kv_request_metadata_t;

  localparam integer KEY_BITS = 64;
  localparam integer KEY_INDEX_BITS = 32;
  
  localparam integer BLOCK_BYTES_BITS = LEN_BITS;

  typedef logic [KEY_BITS-1:0] kv_key_t;
  
  localparam integer KV_CACHE_PIN_BITS = 6;
  localparam integer KV_CACHE_PIN_DURATION = 32; // [now, now + 32] lease is valid

  // Must be 72 bits
  typedef struct packed {
    logic valid;
    kv_key_t key;
    logic leased;
    logic [KV_CACHE_PIN_BITS-1:0] lease_exp;
  } kv_index_entry_t;

  localparam integer KV_INDEX_ENTRY_BITS = $bits(kv_index_entry_t);

  localparam integer KV_CACHE_MAX_ENTRIES = 1024 * 64;
  localparam integer KV_CACHE_MAX_ENTRIES_BITS = $clog2(KV_CACHE_MAX_ENTRIES);
  localparam integer KV_CACHE_ASSOC = 32;
  localparam integer KV_CACHE_ASSOC_BITS = $clog2(KV_CACHE_ASSOC);

  localparam integer KV_CACHE_MAX_SETS = KV_CACHE_MAX_ENTRIES / KV_CACHE_ASSOC;
  localparam integer KV_CACHE_MAX_SETS_BITS = $clog2(KV_CACHE_MAX_SETS);
  localparam integer KV_CACHE_MAX_SETS_BITS_BITS = $clog2(KV_CACHE_MAX_SETS_BITS + 1);

  typedef struct packed {
    logic [KV_CACHE_MAX_SETS_BITS-1:0]  set;
    logic [KV_CACHE_ASSOC_BITS-1:0] assoc;
    logic entry_valid;
    kv_key_t key;
  } kv_index_wr_t;

  typedef struct packed {
    logic [KV_CACHE_MAX_SETS_BITS-1:0] set;
    kv_key_t key;
    logic touch;
    logic pin;
  } kv_index_lookup_req_t;

  typedef struct packed {
    logic hit;
    logic [KV_CACHE_ASSOC_BITS-1:0] hit_assoc;
    logic has_free;
    logic [KV_CACHE_ASSOC_BITS-1:0] free_assoc;
    logic has_evict; // Bc of pinning, there might be no room for eviction
    logic [KV_CACHE_ASSOC_BITS-1:0] evict_assoc;
  } kv_index_lookup_rsp_t;

endpackage
