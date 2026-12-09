# clickhouse-native

A Ruby driver for [ClickHouse](https://clickhouse.com/) that speaks the native TCP binary protocol via a C++ extension wrapping the official [clickhouse-cpp](https://github.com/ClickHouse/clickhouse-cpp) client.

Compared to HTTP-based gems it's faster (binary blocks, columnar decode instead of HTTP + JSON parsing) and it preserves ClickHouse types end-to-end instead of round-tripping through JSON strings.

## Installation

Add to your Gemfile:

```ruby
gem "clickhouse-native"
```

Precompiled native gems are published for:

- `x86_64-linux-gnu`, `aarch64-linux-gnu`
- `x86_64-darwin`, `arm64-darwin`

For Ruby ABIs 3.3, 3.4, 4.0. On those platforms `gem install` drops in a prebuilt `.bundle` / `.so` with no compiler toolchain required.

On anything else, `gem install` falls back to compiling the vendored clickhouse-cpp from source. You'll need:

- CMake 3.15+
- A C++17 compiler
- Ruby ≥ 3.3

```
# macOS
brew install cmake

# Debian/Ubuntu
sudo apt-get install -y cmake build-essential

# Alpine
apk add --no-cache cmake build-base linux-headers
```

### Installing from a git source

The vendored clickhouse-cpp lives in a git submodule. Bundler does **not** fetch submodules for `git:` dependencies unless you add `submodules: true`:

```ruby
gem "clickhouse-native", git: "https://github.com/umbrellio/clickhouse-native.git", submodules: true
```

(Without it the build aborts with "clickhouse-cpp submodule not found"; `extconf.rb` will try to fetch it for you when run inside a git checkout, but `submodules: true` is the reliable way.)

## Quick start

```ruby
require "clickhouse_native"

client = ClickhouseNative::Client.new(
  host: "localhost",
  port: 9000,
  database: "default",
  user: "default",
  password: "",
)

client.ping                        # => true
client.server_version              # => "25.3.1"

client.query_value("SELECT 1 + 1") # => 2

client.query("SELECT number AS n FROM numbers(3)")
# => [{ n: 0 }, { n: 1 }, { n: 2 }]

client.execute(<<~SQL)
  CREATE TABLE events (
    id         UInt64,
    user       LowCardinality(String),
    tags       Array(String),
    happened   DateTime64(6, 'UTC')
  ) ENGINE = MergeTree ORDER BY id
SQL

client.insert("events", [
  { id: 1, user: "alice", tags: %w[login web],   happened: Time.now.utc },
  { id: 2, user: "bob",   tags: %w[signup],      happened: Time.now.utc },
])

client.query_each("SELECT * FROM events ORDER BY id") do |row|
  puts row.inspect
end

client.close
```

## Connection options

`ClickhouseNative::Client.new` accepts keyword arguments only:

| kwarg         | default       | notes                                               |
| ------------- | ------------- | --------------------------------------------------- |
| `host:`       | `"localhost"` |                                                     |
| `port:`       | `9000`        | native TCP port (not 8123)                          |
| `database:`   | `"default"`   |                                                     |
| `user:`       | `"default"`   |                                                     |
| `password:`   | `""`          |                                                     |
| `compression:`| `:none`       | `:none`, `:lz4`, or `:zstd`                         |
| `logger:`     | `nil`         | any `Logger`-compatible object (see [Logging](#logging)) |
| `ping_before_query:` | `true` | ping and transparently reconnect a dead socket before each query (see [Connection resilience](#connection-resilience)) |
| `tcp_keepalive:` | `true`     | enable OS-level TCP keepalive on the socket          |
| `retry_timeout:` | `1`        | seconds to back off before each reconnect attempt    |

`Pool.new` additionally accepts:

| kwarg           | default | notes                                                    |
| --------------- | ------- | -------------------------------------------------------- |
| `pool_size:`    | `5`     |                                                          |
| `pool_timeout:` | `5`     | seconds                                                  |
| `settings:`     | `{}`    | session settings applied to every client in the pool (see [Session settings](#session-settings)) |

## Connection resilience

Long-lived pooled connections get closed out from under you — ClickHouse's `idle_connection_timeout`, a load balancer recycling idle sockets, or a server restart. The next use of such a socket would otherwise fail with `ConnectionError: closed: ...` (the errno in the message is whatever stale value was left in the thread — `Success`, `Operation now in progress`, etc. — and is not meaningful).

By default the driver defends against this:

- **`ping_before_query`** sends a lightweight ping before each query. If the socket is dead, the driver reconnects (re-running the handshake) and retries the ping before the real query runs, so a stale connection is repaired transparently instead of surfacing an error.
- **`tcp_keepalive`** enables OS-level TCP keepalive so idle sockets are kept warm and dead peers are detected sooner.
- **`retry_timeout`** bounds the back-off (in seconds) before each reconnect attempt.

`Pool#with` additionally retries once on `ConnectionError` as a backstop for the residual race where a socket dies between the ping and the query.

The per-query ping adds one round-trip per query. Set `ping_before_query: false` to opt out and manage staleness yourself (e.g. via `#reset_connection`).

## API

### `#execute(sql, settings: {})`

Runs DDL/DML and discards any result. Returns `nil`. Releases the GVL for the duration of the server round-trip.

```ruby
client.execute("CREATE TABLE t (id UInt64) ENGINE = Memory")
client.execute("INSERT INTO t VALUES (1), (2)")
```

### `#query(sql, settings: {})`

Buffers the full result into an `Array<Hash>` with symbol keys:

```ruby
client.query("SELECT 1 AS a, 'x' AS b")
# => [{ a: 1, b: "x" }]
```

Returns `[]` for empty results. Releases the GVL for the duration of the server round-trip, taking it back only to build each block's rows. Use `#query_each` for large results, which hands rows to your block as they arrive instead of buffering them all.

### `#query_value(sql, settings: {})`

Returns the first cell of the first row, or `nil` if there are no rows. Releases the GVL like `#query`.

```ruby
client.query_value("SELECT count() FROM events")   # => 1337
client.query_value("SELECT 1 WHERE 0")             # => nil
```

### `#query_each(sql, settings: {}, &block)`

Streams rows one block at a time, yielding each row hash to the block. Does **not** materialise the full result in memory. The GVL is released while ClickHouse is delivering bytes; it's reacquired only to run your block.

```ruby
client.query_each("SELECT number FROM numbers(10_000_000)") do |row|
  process(row[:number])
end
```

Raising from inside the block (or `throw`-ing past it) aborts the query cleanly — the socket is reset and the client stays usable for the next call.

### Per-query settings

All four read/exec methods (`#execute`, `#query`, `#query_value`, `#query_each`) accept a `settings:` hash that's sent alongside the SQL as ClickHouse session settings — equivalent to URL query params on the HTTP protocol, or a transient `SETTINGS` clause scoped to this single request.

```ruby
client.query("SELECT * FROM events", settings: { final: 1 })
client.query_value("SELECT count() FROM events", settings: { max_threads: 1 })
client.execute("OPTIMIZE TABLE events FINAL", settings: { mutations_sync: 2 })
```

Keys may be Symbols or Strings. Values go through `#to_s` on the wire; `true` / `false` render as `"1"` / `"0"`. The same setting is also available pool-wide via `Pool.new(settings: ...)` for session-default values — per-call `settings:` is the right tool when only a specific query needs the override.

`#insert` does not accept a per-call `settings:` argument, but a pool's `Pool.new(settings: ...)` defaults *are* carried into inserts (they're applied to the generated INSERT query), so insert-time tuning like `insert_quorum` or `max_insert_threads` belongs there. For a one-off override, use `#execute` to run an explicit `INSERT ... SETTINGS k=v VALUES ...` statement.

### `#insert(table, rows, columns: nil, db_name: nil, types: nil)`

Bulk block insert. `rows` can be either:

- `Array<Hash>` — keys are column names (symbols or strings). Defaults `columns:` to `rows.first.keys`.
- `Array<Array>` — positional. Defaults `columns:` to every column in the table's DDL order.

```ruby
client.insert("events", [
  { id: 1, user: "a", tags: [],    happened: Time.now.utc },
  { id: 2, user: "b", tags: %w[x], happened: Time.now.utc },
])

# Subset of columns (hash keys not in the schema would raise ArgumentError):
client.insert(
  "events",
  [{ id: 1, user: "a" }],
  columns: %w[id user],
)

# Positional rows, cross-database:
client.insert("events", [[1, "a", [], Time.now.utc]], db_name: "analytics")
```

Without `types:`, `#insert` issues a `DESCRIBE TABLE` to learn the column types. The result is memoized per `(table, db_name)` on the client, so repeated inserts into the same table don't re-run the lookup. After `ALTER TABLE`, call `#clear_schema_cache` (with no args to drop everything, or `table:` / `db_name:` to drop a single entry).

If you already know the types (e.g. you're driving from a schema you control), pass them to skip the round-trip entirely:

```ruby
client.insert(
  "events",
  rows,
  columns: %w[id user tags happened],
  types: %w[UInt64 LowCardinality(String) Array(String) DateTime64(6,'UTC')],
)
```

Returns the number of rows inserted. An empty `rows` array is a no-op and returns `0` without touching the server.

### `#describe_table(table, db_name: nil)`

Shortcut for `DESCRIBE TABLE`. Returns the decoded rows (symbol-keyed).

```ruby
client.describe_table("events").map { |c| [c[:name], c[:type]] }
# => [["id", "UInt64"], ["user", "LowCardinality(String)"], ...]
```

### `#ping` / `#server_version`

```ruby
client.ping            # => true (raises ConnectionError on failure)
client.server_version  # => "25.3.1"
```

### `#reset_connection` / `#close`

`reset_connection` tears the TCP socket; clickhouse-cpp re-establishes it on the next operation. `close` releases the underlying `Client` permanently — further calls raise `ClickhouseNative::ConnectionError`.

## Connection pooling

`ClickhouseNative::Pool` wraps [`connection_pool`](https://github.com/mperham/connection_pool) and exposes the same surface as `Client` (minus `close` / `reset_connection`), plus `#host`, `#port`, `#database` attr readers so callers can introspect a pool's endpoint without checking out a connection. Because the extension releases the GVL during I/O, N threads on a pool of size N scale roughly linearly on I/O-bound work.

```ruby
pool = ClickhouseNative::Pool.new(
  host: "localhost", port: 9000,
  pool_size: 8, pool_timeout: 5,
)

pool.query_value("SELECT 1")   # checks out a client, runs, checks it back in

pool.with do |client|          # for multi-statement work on one connection
  client.execute("CREATE TEMPORARY TABLE t (n UInt64) ENGINE = Memory")
  client.insert("t", [{ n: 1 }, { n: 2 }])
  client.query("SELECT sum(n) FROM t")
end
```

### Session settings

Pass `settings:` to `Pool.new` to apply ClickHouse settings to every query the pool runs — equivalent to sending `?key=value` URL params on every HTTP request. They ride each query as per-query settings rather than a one-time session `SET`, so they survive a transparent [reconnect](#connection-resilience) instead of reverting to server defaults on the new socket.

```ruby
pool = ClickhouseNative::Pool.new(
  host: "localhost", port: 9000,
  settings: {
    allow_experimental_analyzer: 1,
    do_not_merge_across_partitions_select_final: 1,
    max_execution_time: 60,
  },
)
```

An unknown setting name is rejected by the server (the settings are sent as important), so a typo fails loudly rather than being silently ignored. A per-call `settings:` on an individual `#query` / `#execute` overrides the pool default for that query.

## Type mapping

### Decoding (ClickHouse → Ruby)

| ClickHouse                          | Ruby                                                 |
| ----------------------------------- | ---------------------------------------------------- |
| `Int8`…`Int64`, `UInt8`…`UInt64`    | `Integer`                                            |
| `Float32`, `Float64`                | `Float`                                              |
| `Decimal`, `Decimal32/64/128`       | `BigDecimal` (scale preserved)                       |
| `String`                            | `String` (UTF-8)                                     |
| `FixedString(N)`                    | `String` (UTF-8, NUL-padded to N)                    |
| `Date`, `Date32`                    | `Date`                                               |
| `DateTime`                          | `Time` (UTC)                                         |
| `DateTime64(P, 'UTC')`              | `Time` (UTC, sub-second precision preserved up to µs)|
| `Array(T)`                          | `Array`                                              |
| `Nullable(T)`                       | `T` or `nil`                                         |
| `LowCardinality(String)`            | `String`                                             |
| `LowCardinality(Nullable(String))`  | `String` or `nil`                                    |
| `Map(K, V)`                         | `Hash`                                               |
| `Tuple(T1, T2, ...)`                | `Array`                                              |
| `Enum8`, `Enum16`                   | `Symbol` (the enum name)                             |
| `Bool`, `Nullable(Bool)`            | `true` / `false` (or `nil`)                          |
| `JSON`, `JSON(...)`                 | `Hash` (parsed from JSON text)                       |

`Dynamic`, `Variant`, and other experimental CH 24.x+ types raise `ClickhouseNative::UnsupportedTypeError` on decode.

`JSON` is supported via clickhouse-cpp's experimental string-backed `ColumnJSON`, and **requires ClickHouse 25.x or newer** — the string wire format it relies on (`output_format_native_write_json_as_string`) does not exist on 24.x, and 24.x's experimental JSON uses an incompatible on-wire serialization. Reading a `JSON` column requires the server to serialize it as a string (`output_format_native_write_json_as_string=1`); the gem sets this automatically on every read path, so it just works. A value comes back as a parsed `Hash`. Note that ClickHouse renders *dynamically*-typed JSON leaves as strings — the number `1` round-trips as `"1"`, while booleans and nulls stay native, and explicitly *typed* paths (e.g. `JSON(a UInt32)`) keep their type. This mirrors `toJSONString(col)` on the server.

`Bool` is returned as Ruby `true` / `false` at the top level of a column. clickhouse-cpp normalises `Bool` to `UInt8` internally, so the gem relies on the declared wire type preserved by the in-tree patch under `ext/clickhouse_native/patches/`. Nested occurrences (`Array(Bool)`, `Map(_, Bool)`, `Tuple(..., Bool, ...)`) are decoded as their underlying `UInt8`.

### Encoding (Ruby → ClickHouse, for `#insert`)

- Integer/Float/BigDecimal/String are accepted for the matching numeric and string columns.
- `Symbol` is coerced to `String` (useful for `LowCardinality(String)` dictionaries like `:eur`, `:gbp`).
- `true` / `false` coerce to `1` / `0` for `Bool` (stored as `UInt8`).
- `Time`, `DateTime`, numeric epoch seconds, and ISO-8601 strings are all accepted for `DateTime` / `DateTime64`. Naked timestamp strings with no trailing timezone (e.g. `"2026-04-22 10:30:00"`) are interpreted as UTC.
- `Date` / `Time` / `String` / `Integer` epoch are accepted for `Date` / `Date32`; only the calendar day is stored.
- `nil` on a non-`Nullable` column is silently coerced to the column's default (zero / empty string / empty array) — mirrors the HTTP gem's `JSONEachRow` behaviour. For strict semantics, use a `Nullable(T)` column.
- `LowCardinality(String)` and `LowCardinality(Nullable(String))` inserts are supported. Numeric `LowCardinality` dictionaries are not.
- `JSON` columns accept a `Hash` / `Array` (serialized with `#to_json`) or a `String` (used verbatim as JSON text). `nil` becomes `{}` — an empty JSON object, since ClickHouse rejects empty strings — or SQL `NULL` on a `Nullable(JSON)` column. Creating a `JSON` column needs `enable_json_type = 1` on the `CREATE TABLE` (pass it via `execute(sql, settings: { enable_json_type: 1 })`); inserting the data does not.
- Arbitrary `Tuple` and other structural types are not yet supported for `#insert` — they decode fine, but inserting raises `EncoderError`.

## Errors

All errors inherit from `ClickhouseNative::Error`.

| class                 | raised when                                                 |
| --------------------- | ----------------------------------------------------------- |
| `ConnectionError`     | socket errors, host unreachable, calling on a closed client |
| `TimeoutError`        | a network-level timeout (subclass of `ConnectionError`)     |
| `ProtocolError`       | malformed server frames                                     |
| `ServerError`         | server-side `DB::Exception` — carries `#server_code`, `#server_name`, `#server_stacktrace` |
| `EncoderError`        | a Ruby value can't be encoded for a given column type       |
| `DecoderError`        | malformed data from the server                              |
| `UnsupportedTypeError`| decoding a CH type we don't yet map (subclass of `DecoderError`) |

After a `ServerError` (or any decoder/encoder error), the client auto-resets its socket before re-raising, so you can keep using it:

```ruby
begin
  client.query("SELECT no_such_function()")
rescue ClickhouseNative::ServerError => e
  e.server_code    # => 46
  e.server_name    # => "DB::Exception"
end
client.query_value("SELECT 1")  # => 1
```

## Logging

Pass any `Logger`-compatible object as `logger:` to `Client.new` or `Pool.new`. Every SQL statement logs a Sequel-style line at `:debug` with the elapsed time; errors log at `:error`.

```ruby
client = ClickhouseNative::Client.new(**opts, logger: Rails.logger)
client.query("SELECT 1")
# DEBUG -- : (0.421ms) SELECT 1
```

## Concurrency

The extension releases the GVL around every blocking `clickhouse-cpp` call — `execute`, `query`, `query_value`, `query_each`, `insert_block`, `ping`, and the connect in `Client.new` and `#reset_connection` — so a `Pool` of size N genuinely runs N concurrent ClickHouse queries from N Ruby threads, and no single call can stall unrelated threads.

`benchmark/threaded.rb` demonstrates this with a `SELECT sleep(0.1)` workload. Example output:

```
serial (16 jobs):          1.612s
parallel ( 2 threads, 16 jobs): 0.815s  (1.98x vs serial)
parallel ( 4 threads, 16 jobs): 0.410s  (3.93x vs serial)
parallel ( 8 threads, 16 jobs): 0.208s  (7.75x vs serial)
parallel (16 threads, 16 jobs): 0.110s  (14.64x vs serial)
```

The readers that build Ruby objects take the GVL back for each result block and drop it again, so other threads keep running throughout a long read rather than only between queries. `#query_value` is the exception: it stops taking the GVL back once it holds its cell, since there is nothing left to build.

The calls that carry a query — `execute`, `query`, `query_value`, `query_each` and `insert_block` — are also interruptible. A `Thread#kill` or `Timeout` runs the call's unblock function, which cancels the query in flight, so the kill lands promptly instead of waiting the read out, and the connection it was using is discarded rather than handed back mid-reply. That comes from the unblock function rather than from retaking the GVL: `#execute` never retakes it and is interruptible just the same.

`Client.new`, `#ping` and `#reset_connection` register no unblock function — there is no in-flight query to cancel — so a kill or timeout during one of those waits for the underlying syscall to return.

A single `Client` is **not** thread-safe — always go through a `Pool` for concurrent work.

## Development

```
git clone --recursive https://github.com/tycooon/clickhouse-native
cd clickhouse-native
bundle install
docker compose up -d clickhouse
bundle exec rake compile
bundle exec rspec
```

Benchmarks (require the `clickhouse` and `click_house` gems from `Gemfile.release`):

```
bundle exec ruby benchmark/compare.rb    # vs HTTP gem
bundle exec ruby benchmark/threaded.rb   # GVL release / scaling
```

## License

Apache-2.0. The vendored clickhouse-cpp and its transitive contribs (absl, cityhash, lz4, zstd) ship under their own upstream licenses.

## Authors

Created by Claude AI with some help of Yuri Smirnov.

<a href="https://github.com/umbrellio/">
<img style="float: left;" src="https://umbrellio.github.io/Umbrellio/supported_by_umbrellio.svg" alt="Supported by Umbrellio" width="439" height="72">
</a>

## TLS (ClickHouse Cloud, port 9440)

TLS is opt-in at build time because it needs the OpenSSL headers:

```sh
# Debian/Ubuntu: apt-get install -y libssl-dev
CLICKHOUSE_NATIVE_WITH_OPENSSL=1 bundle install
# or: gem install clickhouse-native -- --with-openssl[=/openssl/prefix]
# or: bundle config set build.clickhouse-native --with-openssl
```

The extension links `libssl`/`libcrypto` dynamically, so the runtime image needs
`libssl3` (and `ca-certificates` to verify public CAs such as ClickHouse Cloud's).
`ClickhouseNative::OPENSSL` / `ClickhouseNative::OPENSSL_VERSION` tell what was built.
Precompiled platform gems are built without OpenSSL; to use TLS install the
source gem (`force_ruby_platform: true` for this gem, or a git source).

```ruby
ClickhouseNative::Pool.new(
  host: "xxx.clickhouse.cloud", port: 9440, secure: true,
  ssl: { ca_file: "/etc/ssl/my-ca.pem", min_tls: "1.2" }, # all ssl keys optional
)
```

`ssl:` keys: `ca_file` (String or Array), `ca_path`, `verify` (default `true`; `false`
skips all certificate checks, testing only), `sni` (default `true`), `min_tls`
(`"1.2"`/`"1.3"`), `use_default_ca` (default `true`). `ssl:` alone implies `secure: true`;
`secure: true` defaults the port to 9440 in `Client.new`. The server certificate chain
and host name are both verified; a name or CA mismatch raises
`ClickhouseNative::TLSError` (a `ConnectionError`). `secure:`/`ssl:` on a gem built
without OpenSSL raise `ClickhouseNative::TLSUnavailableError`.
Connecting by IP address only verifies if the certificate carries a matching IP SAN.
