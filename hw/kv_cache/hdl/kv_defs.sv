package kvDefs;

  localparam integer KEY_BITS = 64;
  localparam integer KEY_INDEX_BITS = 32;

  localparam integer VALUE_BYTES = 1024;
  localparam integer VALUE_BYTES_BITS = $clog2(VALUE_BYTES);

  // Must be 72 bits
  typedef struct packed {
    logic [6:0] pad;
    logic valid;
    logic [KEY_BITS-1:0] key;
  } kv_index_entry_t;

  localparam integer KV_INDEX_ENTRY_BITS = $bits(kv_index_entry_t);

  localparam integer KV_CACHE_ENTRIES = 1024 * 128;
  localparam integer KV_CACHE_ENTRIES_BITS = $clog2(KV_CACHE_ENTRIES);
  localparam integer KV_CACHE_ASSOC = 32;
  localparam integer KV_CACHE_ASSOC_BITS = $clog2(KV_CACHE_ASSOC);

  localparam integer KV_CACHE_SETS = KV_CACHE_ENTRIES / KV_CACHE_ASSOC;
  localparam integer KV_CACHE_SETS_BITS = $clog2(KV_CACHE_SETS);

endpackage
