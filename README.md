# redis_adbc for DuckDB

`redis_adbc` embeds the Redis ADBC driver and Go runtime in one native DuckDB
extension. It provides a streaming table function:

```sql
SELECT * FROM redis_adbc_scan(
    'redis://localhost:6379/0',
    'SELECT id, country FROM public.orders WHERE id > 100'
);
```

`params := row(...)` binds values to the query's placeholders; see
[Bound parameters](#bound-parameters). `redis_adbc` reads only. It is not
Query.Farm's `adbc_scanner`, a separate extension that can also reach Redis
through this driver; see [redis_adbc or adbc_scanner](#redis_adbc-or-adbc_scanner).

Extension versions match the embedded driver release: `v0.0.34` embeds Redis
ADBC driver `v0.0.34`, and the extension-only releases `v0.0.34-1` and
`v0.0.34-2` embed the same driver. There are three ways to install it:

- **Community registry.** `INSTALL redis_adbc FROM community; LOAD redis_adbc;`
  installs the registry's DuckDB 2.0.1 build of the commit its entry names, where
  a build exists for your exact engine and platform. Each release needs a
  registry update; see [Community registry](#community-registry).
- **[GitHub releases](https://github.com/Redislabs-Solution-Architects/redis-adbc-duckdb/releases).**
  Versioned, checksummed unsigned binaries for Linux amd64/arm64 and macOS
  arm64, each for the exact DuckDB version in its name: 2.0.1 for releases after
  `v0.0.32`, 2.0.0 for `v0.0.32` and earlier. Load them with unsigned extensions
  enabled (`duckdb -unsigned`).
- **From source**, for local development. Load the built file the same way.

**Recommended Redis configuration:** Redis Search (Query Engine) enabled
and query performance factor (QPF) set to **4×** where supported.
Search is required; 4× QPF is recommended for concurrent query performance
and needs sufficient server CPU capacity. Configure these on the Redis server;
see [server requirements](https://github.com/redis/redis-adbc-driver/blob/main/docs/driver-reference.md#server-requirements).

## redis_adbc or adbc_scanner

Two DuckDB extensions reach Redis through the same Redis ADBC driver. They are
separate projects with different SQL: functions and options from one don't
work in the other.

| | `redis_adbc` (this repository) | Query.Farm `adbc_scanner` |
|---|---|---|
| What it is | A Redis-only extension with the driver built in | A general ADBC client that loads any ADBC driver at runtime |
| Install | `INSTALL redis_adbc FROM community`, nothing else | Query.Farm's signed repository, plus the Redis driver library installed separately |
| Versions | Each release embeds one driver release | The extension and the driver are installed and upgraded separately |
| SQL | `redis_adbc_scan(uri, sql, ...)` | `ATTACH '...' AS r (TYPE adbc, driver 'redis')`, then `r.public.orders`, `adbc_scan`, `adbc_execute` and `adbc_insert` |
| Reads | One SELECT per scan, streamed, with bound parameters | Attached tables, read in parallel from `READ_ONLY` attachments, or SQL through `adbc_scan` |
| Writes | None | DDL, DML, `INSERT INTO`, `CREATE TABLE AS` and Arrow ingestion |

Use `redis_adbc` to query Redis from DuckDB with nothing else to install. Use
`adbc_scanner` to attach Redis as a DuckDB catalog or to write to it; the
driver's [DuckDB guide](https://github.com/redis/redis-adbc-driver/blob/main/docs/duckdb.md)
covers it. Neither has multi-statement transactions, because the driver commits
each statement. This repository builds and tests only `redis_adbc`.

## DuckDB 2.0 build

This submission targets DuckDB **2.0.1**, the latest DuckDB release, using the
community registry's exact source commit
`8d78114e90a53823803660bf821f6073ac87da8c` (`v2.0.1`) and its `v2.0-cyanoptera`
extension tools (`c551a048`). The `duckdb` and `extension-ci-tools` submodules
pin those exact commits. The registry descriptor's `repo.ref` selects
its published source; repository migration requires a registry descriptor update. See [community submission #3157](https://github.com/duckdb/community-extensions/pull/3157).

Requires CMake, Ninja or Make, a C/C++17 compiler, Python 3, and network access
to fetch the pinned Go 1.27.5 toolchain and Go modules. Linux amd64/arm64 and
macOS amd64/arm64 are build targets; Windows and WebAssembly are excluded.
macOS requires version 15 or newer. No Go installation is required: CMake
downloads a platform-specific archive from go.dev and verifies its SHA-256.

```sh
git clone https://github.com/Redislabs-Solution-Architects/redis-adbc-duckdb.git
cd redis-adbc-duckdb
git submodule update --init --depth 1 driver duckdb extension-ci-tools
git submodule update --init --recursive --depth 1 duckdb extension-ci-tools
OVERRIDE_GIT_DESCRIBE=v2.0.1 GEN=ninja make release
```

Output: `build/release/extension/redis_adbc/redis_adbc.duckdb_extension`.
Use the matching DuckDB 2.0 engine built from the pinned `duckdb` submodule.
The extension needs no ADBC driver manager, separate driver library, driver
manifest, or `adbc_scanner` extension at runtime.

On Linux the loadable extension carries the driver as a separate Go shared
library inside its own file. Go's runtime uses initial-exec TLS, so glibc must
place the TLS block of the library containing it in a small static reserve.
Linked into the extension, Go would bring the extension's whole block,
jemalloc's 2.6 KiB from DuckDB included, and overflow that reserve
([#26](https://github.com/Redislabs-Solution-Architects/redis-adbc-duckdb/issues/26)).
At `LOAD` the extension writes the driver library to an anonymous in-memory
file (`memfd`) and loads it from there. If the system forbids executable
memfds or doesn't mount `/proc`, it uses a private file in `$TMPDIR` (default
`/tmp`) instead, removed once loaded, which then must allow executables. The
in-memory copy keeps about 56 MB resident in each DuckDB process that loads the
extension. macOS builds, and the static extension built into DuckDB itself,
link the driver directly. Linux builds fail if the driver library's TLS block
is over 512 bytes or the extension uses initial-exec TLS, so the extension
links DuckDB's prebuilt libraries as well as a DuckDB built from source.

For a quick build against an existing DuckDB checkout:

```sh
cmake -S /path/to/duckdb -B build/duckdb -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DOVERRIDE_GIT_DESCRIBE=v2.0.1 \
  -DDUCKDB_EXTENSION_CONFIGS="$PWD/extension_config.cmake" \
  -DBUILD_UNITTESTS=OFF -DBUILD_SHELL=OFF -DEXTENSION_STATIC_BUILD=OFF
cmake --build build/duckdb --target redis_adbc_loadable_extension
```

This quick build resolves DuckDB symbols from the host process. Distributable
builds should use the standard `make release` path, which embeds DuckDB's
required symbols as configured by its extension build tools.

## Behavior and limits

- Requires Redis Search, including for constant queries. Redis Cloud, Redis
  Software and Redis 8.x with Search are supported by the driver; Valkey and
  Redis 7.2 derivatives are unsupported. Redis Software Flex is read in the
  driver's Flex mode, which `flex := true` selects and the embedded driver also
  detects when connecting (see [Redis Flex](#redis-flex)).
- Each driver release can change the driver's Redis Function library. An ACL
  user without `+function|load` needs a trusted setup user to run the driver's
  `doctor` with the embedded driver's version before scanning; see the driver's
  [setup](https://github.com/redis/redis-adbc-driver/blob/v0.0.34/docs/setup.md).
- The query must be exactly one SELECT. SELECT CTEs and set operations work;
  DDL, DML, transaction commands, and scripts are rejected before connecting.
  The Redis driver's parser and supported SQL determine accepted syntax.
- Schema discovery connects to Redis and describes the query without executing
  it. Execution opens a fresh connection and checks that the result schema
  still matches. A prepared statement can execute repeatedly. There is no
  snapshot spanning schema discovery and execution.
- When the embedded driver supports client identity, it sends Redis
  [`CLIENT SETINFO`](https://redis.io/docs/latest/commands/client-setinfo/)
  during schema discovery and execution. For example, `LIB-NAME` can be
  `adbc-redis(go-redis,managed,duckdb)` or
  `adbc-redis(arrow,unmanaged,duckdb)`, depending on the transport and the
  driver's connection mode. `LIB-VER` is the embedded driver's release version
  or `development` for an untagged driver override. Redis records the metadata
  when the scan's ACL user has `+client|setinfo`.
- Arrow batches are streamed, including NULLs and supported decimal/date types.
  Each scan has one consumer thread and owns its connection. LIMIT/close and
  errors release the Arrow stream, statement, connection, and database.
- DuckDB decimals have at most 38 digits. As in PostgreSQL, the driver returns
  `sum()` and `avg()` over BIGINT as `NUMERIC`: `NUMERIC(38,0)` and
  `NUMERIC(35,16)`, which DuckDB reads exactly. (v0.0.32 declared them as
  `NUMERIC(76,0)` and `NUMERIC(76,16)`,
  [redis/redis-adbc-driver#823](https://github.com/redis/redis-adbc-driver/issues/823).)
  `NUMERIC` results wider than 38 digits arrive as Arrow decimal256, for
  example `sum()` over `NUMERIC(p,s)` with p of 20 or more, and the scan
  rejects them with an error that names the column and a cast. Cast in the
  Redis query, for example `CAST(sum(x) AS NUMERIC(38,2))`, or compute the
  aggregate in DuckDB.
- An unconstrained `NUMERIC` result, such as `CAST(x AS NUMERIC) / 3`, takes
  its precision and scale from its values, so the driver can't describe it
  before executing
  ([redis/redis-adbc-driver#824](https://github.com/redis/redis-adbc-driver/issues/824)).
  The scan reads such result columns as `NUMERIC(38,16)` by setting the
  driver's `adbc.redis.unconstrained_numeric`
  ([redis/redis-adbc-driver#857](https://github.com/redis/redis-adbc-driver/issues/857)),
  which converts each one as a cast to that type would, so the results can
  stream. Values round to 16 decimal places, half away from zero, and keep only
  the digits the expression computes: `max(CAST(v AS NUMERIC) / 3)` over a
  BIGINT holding 2^62 reads as `1537228672809129301.3333333330000000`. A value
  with more than 22 integer digits fails with `numeric field overflow`. Only
  the returned columns are converted; `WHERE`, subqueries and the expressions
  inside the query see exact values. Pass
  `unconstrained_numeric := 'NUMERIC(p,s)'` for another type, with a precision
  from 1 to 38, or `unconstrained_numeric := ''` to keep the driver's refusal,
  which fails the scan at schema discovery with an error that names the column;
  then cast it in the Redis query, for example `CAST(x / 3 AS NUMERIC(38,9))`.
  Extensions before v0.0.34-1 don't set the option and always fail these
  scans. Declared `NUMERIC(p,s)` columns and explicit casts are unchanged, and
  so are such values inside `ARRAY` or `ROW` results: they are
  `NUMERIC(76,16)`, which the scan rejects with the decimal error.
- SQL inside the function runs in the Redis driver and may use Search pushdown.
  DuckDB applies surrounding filters, projections, joins and aggregates locally.
  Put predicates in the remote SQL when remote execution matters.
- `redis_adbc` reads only: there are no ATTACH catalogs, writes, ingestion or
  transactions. For catalogs and writes, use `adbc_scanner`; see
  [redis_adbc or adbc_scanner](#redis_adbc-or-adbc_scanner).
- `rediss://` uses the driver's TLS verification. Credentials in URI literals
  can appear in DuckDB query history/profiling. Use client parameters and Redis
  ACLs appropriate to the data. `enable_external_access=false` rejects scans.

## Bound parameters

`params := row(...)` binds one value to each of the query's `$1`, `$2`, … or
`?` placeholders, in order:

```sql
SELECT * FROM redis_adbc_scan(
    'redis://localhost:6379/0',
    'SELECT id, country FROM public.orders WHERE id > $1 AND country = $2',
    params := row(100, 'US')
);
```

- The values reach the driver as one Arrow row, not as SQL text, so a quote in
  a value is data, not SQL.
- A placeholder takes its value's type. Schema discovery binds the same row,
  so `DESCRIBE` and the scan agree.
- `params` takes `row(...)` or a struct. A bare value or a list is refused, and
  `NULL`, the default, binds nothing. A placeholder left without a value fails
  with the driver's error.
- Extensions before v0.0.34-2 don't accept `params`.
- DuckDB's own prepared parameters can fill the row, and each `EXECUTE` binds
  its values:
  `PREPARE q AS SELECT * FROM redis_adbc_scan('redis://localhost:6379/0', 'SELECT * FROM public.orders WHERE id = $1', params := row(?)); EXECUTE q(42);`

## Table modes

The embedded driver has [three table modes](https://github.com/redis/redis-adbc-driver/tree/v0.0.34#how-tables-and-snapshots-work),
which differ in who owns the HASHes and the Search index. Managed tables, and
unmanaged tables registered through adoption or Arrow creation, need no option.
Live HASH tables and unmanaged foreign indexes each have a keyword-only option:

| Mode | HASHes / index owned by | Schema | Scan option |
|---|---|---|---|
| Managed (default) | Driver / driver | The table's schema, such as `public` | None |
| Live HASH tables | Application / driver | `redis_live` or a named live schema | `live_tables := true` |
| Unmanaged, registered | Application / application | The registration's schema | None |
| Unmanaged foreign indexes | Application / application | `redis_foreign` | `foreign_indexes := 'unmanaged'` |

```sql
SELECT * FROM redis_adbc_scan(
    'rediss://user:password@localhost:12000/0',
    'SELECT __key, name FROM redis_live.users WHERE age > 30',
    live_tables := true
);

SELECT * FROM redis_adbc_scan(
    'rediss://user:password@localhost:12000/0',
    'SELECT count(*) FROM redis_foreign."idx:users"',
    foreign_indexes := 'unmanaged'
);
```

- Both options apply to schema discovery and execution, and they combine.
  Without its option, a scan of `redis_live` or `redis_foreign` fails and names
  the option. Named live schemas need `live_tables := true` too.
- Live and unmanaged scans read the application's current HASH values. They
  have no managed statement snapshot, so concurrent application writes can
  interleave with a scan. `__key` holds the original Redis key and is excluded
  from `SELECT *`.
- `live_tables := true` sets the driver's `adbc.redis.live_tables`. Register
  collections with the driver's `redis-adbc live register`, live SQL DDL or live
  Arrow creation; see [live HASH tables](https://github.com/redis/redis-adbc-driver/blob/v0.0.34/docs/live-hash-tables.md).
  Live tables in Flex mode need driver (and extension) v0.0.36 or later.
  Earlier drivers reject `flex := true, live_tables := true`, and also
  `live_tables := true` alone on a Flex database that they detect when
  connecting. From v0.0.36, a live table created in Flex mode gets a plain
  index, and a default-mode connection refuses it, so read it with
  `flex := true, live_tables := true` (or with `live_tables := true` alone on a
  Flex database that the driver detects); see
  [Redis Flex](https://github.com/redis/redis-adbc-driver/blob/v0.0.36/docs/redis-flex.md#live-hash-tables).
- `foreign_indexes := 'unmanaged'` sets `adbc.redis.foreign_indexes_mode=unmanaged`,
  `adbc.redis.foreign_indexes_discovery=reference` and
  `adbc.redis.foreign_indexes=true`. A scan then registers only the
  `redis_foreign` tables its query names, the first time one is read; other
  application indexes stay unregistered, so `information_schema` lists only
  indexes that have been read. Registration writes driver metadata only; source
  HASHes and indexes are not changed. An index registered as a managed foreign
  copy fails the scans that name it until that registration is dropped, because
  the driver does not switch modes; other scans are unaffected. (Extensions
  before v0.0.34-1 register every new index on each connection, and v0.0.32
  also failed every such scan while any managed copy existed,
  [redis/redis-adbc-driver#811](https://github.com/redis/redis-adbc-driver/issues/811).)
  See [unmanaged tables](https://github.com/redis/redis-adbc-driver/blob/v0.0.34/docs/unmanaged-tables.md).
- A foreign table's columns are set when it is registered: the index's
  attributes plus the fields found in a sample of up to 128 of its HASHes. They
  don't follow later changes until the registration is refreshed through the
  driver (`adbc.redis.foreign_indexes_refresh=true`), which a scan cannot
  request. A field the application starts writing afterwards doesn't appear as a
  column, and a changed index definition makes scans of the table fail. A value
  outside the sample that doesn't fit its column's inferred type can also fail a
  query. New values in existing fields need no refresh.
- In Flex mode, `foreign_indexes := 'unmanaged'` reads an application's HASH
  Search index. The embedded driver can also create unmanaged tables in Flex
  mode (v0.0.32 could not); the Flex checks here cover the application index.
- `'none'`, the default, leaves discovery off. The driver's managed
  foreign-index mode is not offered: it copies the HASHes of every newly
  discovered index when a connection opens, and the copies need refreshes
  that a read-only scan cannot request.

## Redis Flex

`flex := true` selects the embedded driver's Redis Software Flex mode
(`adbc.redis.flex=true`) for both schema discovery and execution, without detection:

```sql
SELECT * FROM redis_adbc_scan(
    'rediss://user:password@localhost:12000/0',
    'SELECT id, country FROM public.orders WHERE id > 100',
    flex := true
);
```

Without it, the embedded driver detects the mode (its default,
`adbc.redis.flex=auto`), so a scan reads Flex tables too. Detection tries to
create an empty `adbc:flex-probe:<uuid>` index with a SORTABLE field: Search on
Flex refuses it, so the connection uses Flex mode, and RAM Search accepts it, so
the driver drops it and uses default mode. Each scan opens two database handles,
one for schema discovery and one for execution, and each detects once, RAM
databases included. A user who may not run `FT.CREATE` and `FT.DROPINDEX` on
`adbc:flex-probe:*` keys, such as a read-only user, gets default mode without an
ACL denial and needs `flex := true` on Flex. Detection recognizes Search's disk
indexes (`search_on_bigstore`), not Flex storage itself, so a Flex database
whose Search keeps RAM indexes gets default mode. See the driver's
[Redis Flex](https://github.com/redis/redis-adbc-driver/blob/v0.0.34/docs/redis-flex.md#selecting-the-mode)
guide. Extensions up to `v0.0.32` embed the driver's experimental Flex stopgap,
which has no detection: tables created in Flex mode need `flex := true` on every
scan.

- Flex mode supports Redis Flex v2 with Search on disk. It is validated on Redis
  Software Flex; Redis Cloud Flex is unvalidated. It requires RESP3, plain
  NUMERIC and TAG Search support, and `noeviction`.
- A Flex-mode connection first runs a capability probe: it creates a plain
  index and writes, searches, reads and deletes one HASH under
  `adbc:flex-probe:*`. A user who may not run the probe, such as a read-only
  user, skips it and still reads Flex tables.
- Filtering, sorting and aggregation that Search on Flex can't serve run in the
  driver, so broad reads cost more than on a RAM database; no performance
  parity is claimed.

## Tests

Use disposable Redis Software with active, verified 4x QPF; tests create and drop unique tables.
The test fixture uses a separately built ADBC library only to seed test data and,
for Flex, to ask which mode the driver uses without the option.
The extension reads through its embedded driver.

```sh
make -C driver/go redis-up build
python -m pip install pyarrow adbc-driver-manager redis
REDIS_DUCKDB_CLI="$PWD/build/release/duckdb" \
REDIS_ADBC_EXTENSION="$PWD/build/release/extension/redis_adbc/redis_adbc.duckdb_extension" \
REDIS_ADBC_LIBRARY="$PWD/driver/go/build/libadbc_driver_redis.so" \
bash driver/go/software-setup.sh --exec python "$PWD/duckdb-extension/verify_cli.py"
```

Use `.dylib` for the fixture library on macOS. Offline argument-validation
SQLLogicTests are in `test/sql/redis_adbc.test` and run through `make test`.

The Flex checks run when `REDIS_FLEX_URI` names a disposable Redis Software
Flex database with active, verified 4x QPF, such as the one
`driver/go/flex-setup.sh` creates. They seed a table in the driver's Flex mode
and read it with `flex := true`. They then scan it without the option and
expect what the driver under test does: an error naming `flex := true` from
v0.0.32 and earlier, and the same rows from drivers that detect Flex. Next,
they write HASHes and a Search index with redis-py and read the index as an
unmanaged foreign index. They also check live tables in Flex mode: drivers up
to v0.0.35 must refuse them, and from v0.0.36 the checks create a live table in
Flex mode and read it with `flex := true, live_tables := true`. Set
`REDIS_URI` as well to run both sets:

```sh
make -C driver/go build
(cd driver/go && ./flex-setup.sh) && source driver/go/build/flex-test.env
REDIS_DUCKDB_CLI="$PWD/build/release/duckdb" \
REDIS_ADBC_EXTENSION="$PWD/build/release/extension/redis_adbc/redis_adbc.duckdb_extension" \
REDIS_ADBC_LIBRARY="$PWD/driver/go/build/libadbc_driver_redis.so" \
python duckdb-extension/verify_cli.py
```

`flex-setup.sh` requests the cluster only once, so it can stop just after the
container turns healthy, before the management API is ready. It then fails with
`curl: (22)` or `timed out waiting for the cluster`. Run it again: it continues
from the container's current state.

The CLI harness checks 13 managed-table scenarios against the matching 2.0
engine. Next come 22 decimal-result scenarios: NUMERIC results wider than 38
digits and the casts that read them, and unconstrained NUMERIC results. Those
are read with the default `unconstrained_numeric`, another type and `''`, and
cover rounding, overflow, `LIMIT 0`, explicit casts and nested values. The checks
of `sum()` and `avg()` over BIGINT expect what the driver under test declares. A
decimal256 result must be rejected with the hint; a decimal128 result must be
read exactly. Then it checks 7 live-table and 6 unmanaged-table scenarios, the
latter including an unmanaged foreign index, and 6 foreign-index discovery
scenarios: a scan registers only the index it names, never an index shaped like
the driver's Flex probe, and a managed copy of another index fails only the
scans that name it. Last come 10 bound-parameter scenarios: `$1` and `?`
placeholders, values that contain quotes, the types schema discovery reports,
NULL, DuckDB `PREPARE`, and refusals. The
managed, live and unmanaged sets check physical column types and every value in
10,003 rows. The live and unmanaged checks write application HASHes
with redis-py, which trusts `SSL_CERT_FILE` (set by `software-setup.sh`), and
afterwards remove their HASHes, indexes and registrations. CI runs it on Linux
amd64/arm64 and builds/tests the extension offline on macOS arm64. After the
RAM checks, each Linux leg removes that cluster and starts a fresh Flex
database in its own Compose project. CI creates the cluster itself first,
retrying until the node accepts the request, and then runs `flex-setup.sh`,
which creates the database and verifies 4x QPF. The leg then runs the 7 Flex
scenarios; the Flex table-mode scenarios, 6 with v0.0.32, 8 with v0.0.33 to
v0.0.35 (which detect Flex and refuse live tables) and 6 from v0.0.36; and,
from v0.0.36, 7 Flex live-table scenarios. It records each result in the job
summary. Pull requests run the Linux amd64 leg
only. The Flex checks block releases like every other check: the extension
documents `flex := true`, so a driver release that breaks Flex reads is not
published, and the failed release opens an issue. The harness does not
depend on the availability of a matching Python DuckDB wheel. The separate
`duckdb-extension/test/test_native.py` tests can also be run when a Python DuckDB wheel matching
the extension's engine version is available.

## Driver source and releases

The `driver` submodule pins the exact Redis ADBC source used for both the embedded
archive and runtime fixtures, and follows the latest completed driver release.
Push, pull request and release builds always use the pin. The nightly scheduled
run instead builds and tests the latest upstream driver `main`, so a driver
change that breaks the extension shows up before it is released. A failed
nightly opens an issue labeled `driver-main-nightly` that links the run and
names the driver commit and the failed jobs and steps. Later failures comment
on it, and the next passing nightly closes it. Its `dev`
artifacts are not release artifacts; `DRIVER_REVISION` records the driver
commit actually built. A manual run can test another driver branch or tag
through the `driver_ref` input. Drivers before v0.0.34 refuse the
`adbc.redis.unconstrained_numeric` option that scans set by default, so with
them only scans passing `unconstrained_numeric := ''` work. The source
was extracted from `redis/redis-adbc-driver` at
`cacae16c637bd5459a43f9e794e8c80f7fafa08f`; existing Apache-2.0 notices are retained.
Initialize driver without recursively checking out its historical submodules.

Each driver release gets a matching extension release with the same version:
extension `v0.0.34` embeds driver `v0.0.34`. The daily `Driver release`
workflow takes the latest `adbc-driver-redis` version on PyPI, which is
published only after the driver's own release gates pass. It builds and tests
the extension with that driver tag on Linux amd64/arm64 and macOS arm64. Only if
every platform passes does it move the pin to that tag, tag this repository and
publish the archives. It skips a version that is already released and never
moves the pin backwards or past a deliberately newer pin. If any part of a run
fails (finding the release, any platform's build or tests, or publishing), it
opens an issue labeled `driver-release-failure` that links the run and names
the failed jobs and steps. Later failures of the same release comment on that
issue, and the next run that completes without failures closes it. The release commits
its version (`EXTENSION_VERSION` and the extension's `Version()`) together with
any pin move, and tags that commit. As a result, the tagged source, its archives
and registry builds of it all report the release version; development builds
report the latest release's version. (`v0.0.31` predates this: its tagged
source still declares the old `v0.1.0` placeholder, which only its release
archives override.) Publishing a GitHub release by hand builds and attaches the same artifacts, for
example `vX.Y.Z-N` for an extension-only fix between driver releases. Each
archive includes engine/platform, extension and driver revisions, and an
adjacent SHA-256 checksum.

`INSTALL redis_adbc FROM community` is built separately by the DuckDB community
registry from the commit its entry names, so each release also needs a registry
pull request; see [Community registry](#community-registry). The `adbc_scanner`
guide and its tests stay in the driver repository; see
[redis_adbc or adbc_scanner](#redis_adbc-or-adbc_scanner).

Upstream extraction and migration review: [redis-adbc-driver #489](https://github.com/redis/redis-adbc-driver/pull/489).

## Community registry

The `duckdb/community-extensions` entry `extensions/redis_adbc/description.yml`
names this repository and the exact commit the registry builds for DuckDB 2.0.1
(`repo.ref`). [registry/description.yml](registry/description.yml) mirrors the
latest submitted entry. Each extension release needs a pull request there that
sets `extension.version` and `repo.ref` to the release version and its tagged
commit. The registry's own CI and review then decide when the new build is
published.

The registry builds with DuckDB's `_extension_distribution.yml` workflow, not
this repository's CI, and links DuckDB's prebuilt libraries when it can
download them. A registry build that passes can still fail to load in a DuckDB
release, as [#26](https://github.com/Redislabs-Solution-Architects/redis-adbc-duckdb/issues/26)
showed. The `Registry build` workflow
([registry-build.yml](.github/workflows/registry-build.yml)) runs the same
distribution workflow with the registry's settings on pull requests and on
`main`, then loads each Linux and macOS arm64 binary in the official DuckDB
2.0.1 CLI and Python package and calls into its embedded driver. Pull
requests build and load `linux_amd64` only, because the distribution workflow
reduces pull request builds to that platform. Run it on a release tag before
submitting that release to the registry.

The daily `Driver release` workflow tracks this step for the latest extension
release, whether the workflow or a person published it. While the registry
entry names an older commit, an issue titled "Update the community registry to
vX.Y.Z" and labeled `community-registry` stays open, with the full entry to
submit. The workflow closes it once the registry's build of an entry that
includes the release has deployed, and a newer release supersedes it. An issue
closed by hand stays closed. If the check itself fails, the run opens a
"Community registry check failed" issue labeled `driver-release-failure`.

The registry serves `v0.0.34-1` (`281393b`), from
[duckdb/community-extensions#3916](https://github.com/duckdb/community-extensions/pull/3916).
It merged and [deployed](https://github.com/duckdb/community-extensions/actions/runs/48086814320)
on 2026-12-08, and `registry/description.yml` mirrors that entry. It replaced
`v0.0.34` (`5a81f28`,
[duckdb/community-extensions#3891](https://github.com/duckdb/community-extensions/pull/3891)),
which [deployed](https://github.com/duckdb/community-extensions/actions/runs/47660566134)
on 2026-12-06. `v0.0.34` was the first release with `live_tables` and
`foreign_indexes`, so from then on its `extended_description` says that
application HASHes can be read in place. Before that, the registry served
`v0.0.32` (`be51560`,
[duckdb/community-extensions#3853](https://github.com/duckdb/community-extensions/pull/3853)),
deployed on 2026-12-03. That replaced `v0.0.31` (`055dfaa`,
[duckdb/community-extensions#3815](https://github.com/duckdb/community-extensions/pull/3815)),
which predates version stamping, so DuckDB reported its version as `v0.1.0`.
