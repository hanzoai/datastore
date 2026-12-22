@0xd92a630ebcf0c250;

# Hanzo Datastore — native Pure-PQ ZAP (Zero-copy Application Protocol) data plane.
#
# Canonical service-to-service ingest/query interface served over fail-closed
# Pure-PQ mTLS 1.3 (ML-KEM-1024 / X25519MLKEM768 + FIPS 204 ML-DSA-65) on the
# ZAP port (default 9996). Every RPC authenticates against Datastore's native
# Session::authenticate / IAM credential path (no hardcoded default user) and
# executes off the KJ event loop on a bounded C++ worker pool.

$import "/zap/c++.zap".namespace("DB::Zap");

struct AuthCredentials {
  # Per-call or session-scoped credentials authenticated via ClickHouse/Datastore
  # native Session::authenticate (Basic username/password, IAM JWT/bearer token,
  # or mTLS client certificate identity).
  user @0 :Text;
  password @1 :Text;
  token @2 :Text;
  database @3 :Text;
}

struct ColumnChunk {
  # One typed column slice in a columnar batch ingest frame (hanzo-ds/go & o11y).
  name @0 :Text;
  type @1 :Text;
  data @2 :Data;
}

struct ColumnarBatch {
  # Columnar batch payload for high-throughput streaming ingest (hanzo-ds/go & o11y).
  # Callers may supply either pre-encoded `payload` (e.g. Native, RowBinary,
  # JSONEachRow, ArrowStream) or explicit typed `columns` + `rowCount`.
  database @0 :Text;
  table @1 :Text;
  format @2 :Text;
  rowCount @3 :UInt64;
  columns @4 :List(ColumnChunk);
  payload @5 :Data;
  auth @6 :AuthCredentials;
}

interface BatchInsertStream {
  # Pipelined streaming columnar batch insert session. Multiple `pushBatch` calls
  # pipeline over a single Pure-PQ mTLS ZAP connection and execute concurrently on
  # the bounded worker pool.
  pushBatch @0 (batch :ColumnarBatch) -> (written :UInt64);
  finish @1 () -> (totalWritten :UInt64);
}

interface QueryResultStream {
  # Streaming query result reader with bounded backpressure chunks.
  nextChunk @0 (maxBytes :UInt32 = 1048576) -> (chunk :Data, done :Bool, rowsRead :UInt64);
  cancel @1 () -> ();
}

interface Datastore {
  # Bootstrap capability of the ZAP data plane.

  insert @0 (database :Text, table :Text, format :Text, rows :Data, auth :AuthCredentials)
         -> (written :UInt64);
  # Append `rows` (encoded in `format` — e.g. "JSONEachRow", "RowBinary",
  # "Native") to `database`.`table`. Returns the number of rows written.

  execQuery @1 (sql :Text, format :Text, auth :AuthCredentials)
            -> (result :Data);
  # Execute `sql` and return the result set serialized in `format`.

  authenticate @2 (auth :AuthCredentials)
               -> (authenticated :Bool, user :Text);
  # Verify credentials once per connection and bind the verified identity to this
  # capability for subsequent pipelined RPCs.

  openInsertStream @3 (database :Text, table :Text, format :Text, auth :AuthCredentials)
                   -> (stream :BatchInsertStream);
  # Open a streaming columnar batch insert session for `database`.`table`.

  insertColumnarBatch @4 (batch :ColumnarBatch)
                      -> (written :UInt64);
  # Insert a single columnar batch off the event loop.

  streamQuery @5 (sql :Text, format :Text, auth :AuthCredentials)
              -> (stream :QueryResultStream);
  # Execute `sql` asynchronously on the worker pool and return a streaming reader
  # that emits result chunks incrementally without blocking the KJ event loop.
}
