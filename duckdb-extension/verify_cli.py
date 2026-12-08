"""Verify an extension through its matching DuckDB CLI (including 2.0 builds).

Requires REDIS_DUCKDB_CLI, REDIS_ADBC_EXTENSION, REDIS_ADBC_LIBRARY and at least
one of REDIS_URI (a Redis Software RAM database) and REDIS_FLEX_URI (a Redis
Software Flex database, read with flex := true, and without it as the driver
under test allows).
On REDIS_URI it also reads the driver's live HASH and unmanaged tables, writing
their application HASHes with redis-py (SSL_CERT_FILE names the TLS CA).
Uses disposable databases with Search and cleans up its uniquely named tables,
HASHes and indexes.
"""

import csv
import datetime
import decimal
import io
import json
import os
import subprocess
import uuid
from itertools import batched

import adbc_driver_manager.dbapi
import pyarrow as pa
import redis

ROWS = 10003


def literal(value):
    return "'" + value.replace("'", "''") + "'"


def fixture_table():
    return pa.table({
        "id": pa.array(range(ROWS), type=pa.int64()),
        "label": [None if i % 17 == 0 else f"row-{i}-é" for i in range(ROWS)],
        "flag": [i % 2 == 0 for i in range(ROWS)],
        "amount": pa.array([decimal.Decimal("123.45")] * ROWS, type=pa.decimal128(12, 2)),
        "day": pa.array([datetime.date(2026, 10, 20)] * ROWS, type=pa.date32()),
    })


def keyed_fixture(prefix):
    """The fixture rows with explicit keys for application-owned HASHes."""
    return fixture_table().append_column("__key", pa.array([f"{prefix}{i}" for i in range(ROWS)]))


def application_client(uri):
    """A plain Redis client: the application side of live and unmanaged tables."""
    options = {"decode_responses": True}
    if uri.startswith("rediss://") and os.environ.get("SSL_CERT_FILE"):
        options["ssl_ca_certs"] = os.environ["SSL_CERT_FILE"]
    return redis.Redis.from_url(uri, **options)


def cli_runner():
    cli = os.environ["REDIS_DUCKDB_CLI"]
    extension = os.environ["REDIS_ADBC_EXTENSION"]

    def run(sql, error=None):
        result = subprocess.run(
            [cli, "-unsigned", "-csv", "-noheader", "-nullvalue", "<NULL>",
             "-c", f"LOAD {literal(extension)}; " + sql],
            capture_output=True, text=True, timeout=60,
        )
        if error:
            errors = [error] if isinstance(error, str) else error
            assert result.returncode and all(e in result.stderr for e in errors), (result.stdout, result.stderr)
            return
        assert result.returncode == 0, (result.stdout, result.stderr)
        return list(csv.reader(io.StringIO(result.stdout)))

    return run


def check_fixture(run, source):
    schema = run(f"DESCRIBE SELECT * FROM {source}")
    assert [(row[0], row[1]) for row in schema] == [
        ("id", "BIGINT"), ("label", "VARCHAR"), ("flag", "BOOLEAN"),
        ("amount", "DECIMAL(12,2)"), ("day", "DATE"),
    ], schema
    rows = run(f"SELECT * FROM {source} ORDER BY id")
    assert len(rows) == ROWS
    for i, row in enumerate(rows):
        assert row == [str(i), "<NULL>" if i % 17 == 0 else f"row-{i}-é",
                       str(i % 2 == 0).lower(), "123.45", "2026-10-20"], (i, row)


def main():
    uri = os.environ["REDIS_URI"]
    library = os.environ["REDIS_ADBC_LIBRARY"]
    name = "duckdb_cli_" + uuid.uuid4().hex
    run = cli_runner()

    with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs={"uri": uri}, autocommit=True) as conn:
        with conn.cursor() as cur:
            cur.adbc_ingest(name, fixture_table(), mode="create")
            source = f"redis_adbc_scan({literal(uri)}, 'SELECT * FROM public.{name}')"
            try:
                check_fixture(run, source)
                assert run(f"SELECT count(*),sum(id) FROM {source}") == [[str(ROWS), str(ROWS * (ROWS - 1) // 2)]]
                assert run(f"SELECT label,id FROM {source} WHERE id=42") == [["row-42-é", "42"]]
                assert run(f"SELECT s.id,x.label FROM {source} s JOIN (VALUES (42,'answer')) x(id,label) USING(id)") == [["42", "answer"]]
                assert run(f"SELECT * FROM {source} LIMIT 0") == []
                assert len(run(f"SELECT * FROM {source} LIMIT 1")) == 1
                assert run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, 'WITH x AS (SELECT 7 AS n) SELECT n FROM x UNION ALL SELECT 8')") == [["7"], ["8"]]
                run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, 'SELECT 1; DROP TABLE public.{name}')", error="exactly one SELECT")
                run(f"SET enable_external_access=false; SELECT * FROM {source}", error="enable_external_access")
                run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, 'SELECT CASE WHEN id=3000 THEN 1/0 ELSE id END AS n FROM public.{name}')", error="division by zero")
                assert run(f"PREPARE q AS SELECT * FROM redis_adbc_scan({literal(uri)},'SELECT 42 AS n'); EXECUTE q; EXECUTE q") == [["42"], ["42"]]
                assert run(f"SELECT count(*) FROM {source}") == [[str(ROWS)]]
                print(f"13 CLI scenarios passed; physical types and every value in {ROWS:,} rows verified")
            finally:
                cur.execute(f"DROP TABLE public.{name}")


def decimal_results():
    """Remote NUMERIC results wider than DuckDB's 38-digit DECIMAL.

    The scan rejects decimals wider than 38 digits with an error that names the
    column and a cast, and the casts it suggests stay exact past the BIGINT
    range. Whether sum(bigint) and avg(bigint) are that wide depends on the
    driver under test: v0.0.32 declares them as NUMERIC(76,0) and
    NUMERIC(76,16), in Arrow decimal256, and v0.0.33 and later as
    NUMERIC(38,0) and NUMERIC(35,16) (redis/redis-adbc-driver#823). So the
    checks ask the fixture library, which CI builds from the same driver as the
    extension.
    An unconstrained NUMERIC takes its type from its values, so the driver
    can't describe it before executing (redis/redis-adbc-driver#824). The scan
    declares one with the driver's adbc.redis.unconstrained_numeric
    (redis/redis-adbc-driver#857): unconstrained_numeric, NUMERIC(38,16) by
    default, or '' for the refusal, which asks for a cast.
    """
    uri = os.environ["REDIS_URI"]
    library = os.environ["REDIS_ADBC_LIBRARY"]
    name = "duckdb_decimal_" + uuid.uuid4().hex
    run = cli_runner()
    big = 2 ** 62

    def scan(query, numeric=None):
        option = "" if numeric is None else f", unconstrained_numeric := {literal(numeric)}"
        return f"redis_adbc_scan({literal(uri)}, {literal(query)}{option})"

    def describe(query, numeric=None):
        return [row[:2] for row in run(f"DESCRIBE SELECT * FROM {scan(query, numeric)}")]

    def expect(cur, query, column, integer):
        """Check a driver-typed aggregate whose exact value is `integer`."""
        declared = cur.adbc_execute_schema(query).field(0).type
        if pa.types.is_decimal256(declared):
            run(f"DESCRIBE SELECT * FROM {scan(query)}",
                error=[f'column "{column}" is NUMERIC({declared.precision},{declared.scale})',
                       f"CAST(... AS NUMERIC(38,{declared.scale}))"])
        else:
            assert pa.types.is_decimal128(declared), declared
            duck = f"DECIMAL({declared.precision},{declared.scale})"
            assert [row[:2] for row in run(f"DESCRIBE SELECT * FROM {scan(query)}")] == [[column, duck]]
            value = f"{integer}.{'0' * declared.scale}" if declared.scale else str(integer)
            assert run(f"SELECT * FROM {scan(query)}") == [[value]]
        return declared

    with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs={"uri": uri}, autocommit=True) as conn:
        with conn.cursor() as cur:
            cur.adbc_ingest(name, pa.table({"v": pa.array([big] * 3, type=pa.int64())}), mode="create")
            try:
                run(f"SELECT * FROM {scan(f'SELECT CAST(v AS NUMERIC(76,0)) AS s FROM public.{name}')}",
                    error='redis_adbc_scan column "s" is NUMERIC(76,0), which the driver returns as Arrow decimal256 '
                          'and DuckDB cannot read: DuckDB decimals have at most 38 digits. Cast it in the Redis '
                          'query, for example CAST(... AS NUMERIC(38,0))')
                sum_type = expect(cur, f"SELECT sum(v) AS s FROM public.{name}", "s", 3 * big)
                avg_type = expect(cur, f"SELECT avg(v) AS a FROM public.{name}", "a", big)
                # DuckDB decimals have at most 38 digits after the point, too.
                run(f"SELECT * FROM {scan('SELECT CAST(1.5 AS NUMERIC(76,40)) AS x')}",
                    error=['column "x" is NUMERIC(76,40)', "CAST(... AS DOUBLE PRECISION)"])
                run(f"SELECT * FROM {scan('SELECT 1 AS n, ARRAY[CAST(1 AS NUMERIC(76,0))] AS x')}",
                    error=['column "x" contains NUMERIC(76,0)', "CAST(... AS NUMERIC(38,0))"])
                # The suggested casts: exact where BIGINT would overflow.
                exact = scan(f"SELECT CAST(sum(v) AS NUMERIC(38,0)) AS s, CAST(avg(v) AS NUMERIC(38,16)) AS a FROM public.{name}")
                assert [row[:2] for row in run(f"DESCRIBE SELECT * FROM {exact}")] == [["s", "DECIMAL(38,0)"], ["a", "DECIMAL(38,16)"]]
                assert run(f"SELECT * FROM {exact}") == [[str(3 * big), f"{big}.0000000000000000"]]
                assert run(f"SELECT * FROM {scan('SELECT CAST(CAST(1.5 AS NUMERIC(76,40)) AS DOUBLE PRECISION) AS x')}") == [["1.5"]]
                # Narrower NUMERIC results need no cast.
                assert run(f"SELECT * FROM {scan('SELECT CAST(1 AS NUMERIC(20,2)) AS x')}") == [["1.00"]]
                # A value-dependent NUMERIC gets unconstrained_numeric, by default
                # NUMERIC(38,16), as if cast to it: the quotient keeps the digits
                # the division computes (nine here) and pads them to the scale.
                third = f"SELECT max(CAST(v AS NUMERIC) / 3) AS x FROM public.{name}"
                assert describe(third) == [["x", "DECIMAL(38,16)"]]
                assert run(f"SELECT * FROM {scan(third)}") == [[f"{big // 3}.3333333330000000"]]
                assert describe(f"{third} LIMIT 0") == [["x", "DECIMAL(38,16)"]]
                assert run(f"SELECT count(*) FROM {scan(f'{third} LIMIT 0')}") == [["0"]]
                assert describe(third, "NUMERIC(38,9)") == [["x", "DECIMAL(38,9)"]]
                assert run(f"SELECT * FROM {scan(third, 'NUMERIC(38,9)')}") == [[f"{big // 3}.333333333"]]
                # Halves round away from zero.
                quarter = "SELECT CAST(1 AS NUMERIC) / 4 AS x, CAST(-1 AS NUMERIC) / 4 AS y"
                assert run(f"SELECT * FROM {scan(quarter, 'dec(5,1)')}") == [["0.3", "-0.3"]]
                # More integer digits than the type holds fail, naming the parameter.
                wide = f"SELECT max(CAST(v AS NUMERIC) * 10000 / 1) AS x FROM public.{name}"
                run(f"SELECT * FROM {scan(wide)}",
                    error=["numeric field overflow", "unconstrained_numeric := 'NUMERIC(38,16)'"])
                assert run(f"SELECT * FROM {scan(wide, 'NUMERIC(38,0)')}") == [[str(big * 10000)]]
                # Explicit casts and declared types are unchanged; nested values
                # keep the driver's 76-digit fallback.
                cast = f"SELECT CAST(max(CAST(v AS NUMERIC) / 3) AS NUMERIC(38,9)) AS x, sum(v) AS s FROM public.{name}"
                assert describe(cast) == [["x", "DECIMAL(38,9)"], ["s", f"DECIMAL({sum_type.precision},0)"]]
                run(f"SELECT * FROM {scan('SELECT ARRAY[CAST(1 AS NUMERIC) / 3] AS x')}",
                    error=['column "x" contains NUMERIC(76,16)'])
                # '' keeps the driver's refusal, and the cast it asks for is exact.
                run(f"SELECT * FROM {scan(third, '')}",
                    error=['result column "x": an unconstrained NUMERIC', "cast the column in the Redis query",
                           "or pass unconstrained_numeric := 'NUMERIC(p,s)'"])
                assert run(f"SELECT * FROM {scan(cast, '')}") == [[f"{big // 3}.333333333", str(3 * big)]]
                print(f"22 decimal-result CLI scenarios passed; the driver returns sum(bigint) as {sum_type} "
                      f"and avg(bigint) as {avg_type}")
            finally:
                cur.execute(f"DROP TABLE public.{name}")


def live_tables():
    """Read a live HASH table: application-owned HASHes, driver-owned index."""
    uri = os.environ["REDIS_URI"]
    library = os.environ["REDIS_ADBC_LIBRARY"]
    suffix = uuid.uuid4().hex
    name = "duckdb_live_" + suffix
    prefix = f"duckdb:live:{suffix}:"
    run = cli_runner()
    app = application_client(uri)
    db_kwargs = {"uri": uri, "adbc.redis.live_tables": "true"}

    with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs=db_kwargs, autocommit=True) as conn:
        with conn.cursor() as cur:
            cur.adbc_statement.set_options(**{"adbc.redis.ingest.live_source": json.dumps({"prefix": prefix})})
            cur.adbc_ingest(name, keyed_fixture(prefix), mode="create", db_schema_name="redis_live")
            table = f"SELECT * FROM redis_live.{name}"
            source = f"redis_adbc_scan({literal(uri)}, {literal(table)}, live_tables := true)"
            try:
                check_fixture(run, source)
                assert run(f"SELECT count(*),sum(id) FROM {source}") == [[str(ROWS), str(ROWS * (ROWS - 1) // 2)]]
                remote = literal(f"SELECT __key, label FROM redis_live.{name} WHERE id = 42")
                assert run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, {remote}, live_tables := true)") == [[f"{prefix}42", "row-42-é"]]
                # Scans read the application's HASHes, so a direct write shows in the next scan.
                app.hset(f"{prefix}42", "label", "app-write")
                assert run(f"SELECT label FROM {source} WHERE id=42") == [["app-write"]]
                assert run(f"PREPARE q AS SELECT count(*) FROM {source}; EXECUTE q; EXECUTE q") == [[str(ROWS)], [str(ROWS)]]
                # redis_live needs the opt-in; the error names the DuckDB parameter.
                run(f"SELECT count(*) FROM redis_adbc_scan({literal(uri)}, {literal(table)})", error="pass live_tables := true to redis_adbc_scan")
                run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, 'DELETE FROM redis_live.{name}', live_tables := true)", error="exactly one SELECT")
                print(f"7 live-table CLI scenarios passed; physical types and every value in {ROWS:,} rows verified")
            finally:
                # DELETE removes the application HASHes; DROP then unregisters the
                # table and removes its driver-owned index.
                cur.execute(f"DELETE FROM redis_live.{name}")
                cur.execute(f"DROP TABLE redis_live.{name}")


def unmanaged_tables():
    """Read an unmanaged table, directly and as an unmanaged foreign index."""
    uri = os.environ["REDIS_URI"]
    library = os.environ["REDIS_ADBC_LIBRARY"]
    suffix = uuid.uuid4().hex
    name = "duckdb_unmanaged_" + suffix
    prefix = f"duckdb:unmanaged:{suffix}:"
    index = name  # application-owned Search index
    run = cli_runner()
    app = application_client(uri)
    foreign_kwargs = {"uri": uri, "adbc.redis.foreign_indexes_mode": "unmanaged", "adbc.redis.foreign_indexes": "true"}

    with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs={"uri": uri}, autocommit=True) as conn:
        with conn.cursor() as cur:
            # Creates the HASHes, an application index and an unmanaged registration.
            cur.adbc_statement.set_options(**{"adbc.redis.ingest.unmanaged_source": json.dumps({"prefix": prefix, "index": index})})
            cur.adbc_ingest(name, keyed_fixture(prefix), mode="create", db_schema_name="public")
            table = f"SELECT * FROM public.{name}"
            # A registered unmanaged table needs no scan option.
            source = f"redis_adbc_scan({literal(uri)}, {literal(table)})"
            try:
                check_fixture(run, source)
                assert run(f"SELECT count(*),sum(id) FROM {source}") == [[str(ROWS), str(ROWS * (ROWS - 1) // 2)]]
                app.hset(f"{prefix}42", "label", "app-write")
                assert run(f"SELECT label FROM {source} WHERE id=42") == [["app-write"]]
                # The same application index, discovered and registered in redis_foreign.
                count = literal(f"SELECT count(*) AS n FROM redis_foreign.{index}")
                assert run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, {count}, foreign_indexes := 'unmanaged')") == [[str(ROWS)]]
                lookup = literal(f"SELECT __key, label FROM redis_foreign.{index} WHERE __key = '{prefix}42'")
                assert run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, {lookup}, foreign_indexes := 'unmanaged')") == [[f"{prefix}42", "app-write"]]
                # redis_foreign needs the opt-in; the error names the DuckDB parameter.
                run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, {count})", error="pass foreign_indexes := 'unmanaged' to redis_adbc_scan")
                print(f"6 unmanaged-table CLI scenarios passed; physical types and every value in {ROWS:,} rows verified")
            finally:
                # DELETE removes the application HASHes and DROP the registration.
                # The application index and its foreign registration go last.
                cur.execute(f"DELETE FROM public.{name}")
                cur.execute(f"DROP TABLE public.{name}")
                app.execute_command("FT.DROPINDEX", index)
                with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs=foreign_kwargs, autocommit=True) as foreign:
                    with foreign.cursor() as foreign_cur:
                        foreign_cur.execute(f"DROP TABLE IF EXISTS redis_foreign.{index}")


def foreign_discovery():
    """Foreign-index discovery registers only what a scan names.

    redis_adbc_scan(..., foreign_indexes := 'unmanaged') sets the driver's
    adbc.redis.foreign_indexes_discovery=reference (redis/redis-adbc-driver#811).
    The other application indexes stay unregistered, and so does an index shaped
    like the driver's Flex detection probe, which the driver never treats as an
    application index (redis/redis-adbc-driver#812). A managed foreign copy of
    another index fails only scans that name it.
    """
    uri = os.environ["REDIS_URI"]
    library = os.environ["REDIS_ADBC_LIBRARY"]
    suffix = uuid.uuid4().hex
    read, other, copied = (f"duckdb_discovery_{role}_{suffix}" for role in ("read", "other", "copied"))
    probe = f"adbc:flex-probe:{uuid.uuid4()}"
    run = cli_runner()
    app = application_client(uri)
    unmanaged = {"uri": uri, "adbc.redis.foreign_indexes_mode": "unmanaged", "adbc.redis.foreign_indexes": "true",
                 "adbc.redis.foreign_indexes_discovery": "existing"}
    managed = {"uri": uri, "adbc.redis.foreign_indexes": "true", "adbc.redis.foreign_indexes_discovery": "reference"}

    def registered():
        with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs=unmanaged, autocommit=True) as conn:
            with conn.cursor() as cur:
                cur.execute("SELECT table_name FROM information_schema.tables WHERE table_schema = 'redis_foreign'")
                return {row[0] for row in cur.fetchall()} & {read, other, copied, probe}

    # Shaped like the driver's probe: an empty HASH index with a SORTABLE NUMERIC field.
    app.execute_command("FT.CREATE", probe, "ON", "HASH", "PREFIX", 1, probe + ":", "SCHEMA", "n", "NUMERIC", "SORTABLE")
    for index in (read, other, copied):
        app.execute_command("FT.CREATE", index, "ON", "HASH", "PREFIX", 1, index + ":", "SCHEMA", "n", "NUMERIC")
        writes = app.pipeline(transaction=False)
        for i in range(3):
            writes.hset(f"{index}:{i}", "n", i)
        writes.execute()
    try:
        # A managed foreign copy of another index, written by a managed-mode reader.
        with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs=managed, autocommit=True) as conn:
            with conn.cursor() as cur:
                cur.execute(f"SELECT count(*) FROM redis_foreign.{copied}")
                assert cur.fetchall() == [(3,)]

        def scan(table, column="count(*)"):
            query = literal(f"SELECT {column} FROM redis_foreign.{table}")
            return f"SELECT * FROM redis_adbc_scan({literal(uri)}, {query}, foreign_indexes := 'unmanaged')"

        assert run(scan(read)) == [["3"]]
        assert run(scan(read, "sum(n)")) == [["3"]]
        # Only the index the scans named is registered: not the other application
        # index, nor the probe-shaped one, and the managed copy stays managed.
        assert registered() == {read, copied}, registered()
        run(scan(f'"{probe}"'), error="does not exist")
        run(scan(copied), error="ownership mode differs")
        assert registered() == {read, copied}, registered()
        print("6 foreign-index discovery CLI scenarios passed")
    finally:
        for index in (read, other, copied):
            for keys in batched(app.scan_iter(f"{index}:*", count=1000), 1000):
                app.delete(*keys)
            app.execute_command("FT.DROPINDEX", index)
        app.execute_command("FT.DROPINDEX", probe)
        # Unmanaged registrations, including any a failed check left behind.
        with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs=unmanaged, autocommit=True) as conn:
            with conn.cursor() as cur:
                for table in (read, other, f'"{probe}"'):
                    cur.execute(f"DROP TABLE IF EXISTS redis_foreign.{table}")
        # redis_foreign is read-only in managed mode: an explicit refresh removes
        # the copy of an index that no longer exists.
        with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs=managed, autocommit=True) as conn:
            conn.adbc_connection.set_options(**{"adbc.redis.foreign_indexes_refresh": "true"})


def driver_detects_flex(library, uri):
    """Whether a connection that leaves adbc.redis.flex unset uses Flex mode.

    Drivers that detect Search on Flex when connecting report the mode that a
    connection uses. Earlier drivers, such as v0.0.32, don't know the
    connection option, and their default mode refuses tables created in Flex
    mode.
    """
    with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs={"uri": uri}, autocommit=True) as conn:
        try:
            return conn.adbc_connection.get_option("adbc.redis.flex") == "true"
        except adbc_driver_manager.Error as error:
            if error.status_code != adbc_driver_manager.AdbcStatusCode.NOT_FOUND:
                raise
            return False


def flex():
    """Read a table created in the driver's Flex mode."""
    uri = os.environ["REDIS_FLEX_URI"]
    library = os.environ["REDIS_ADBC_LIBRARY"]
    name = "duckdb_flex_" + uuid.uuid4().hex
    run = cli_runner()
    db_kwargs = {"uri": uri, "adbc.redis.flex": "true"}

    with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs=db_kwargs, autocommit=True) as conn:
        with conn.cursor() as cur:
            cur.adbc_ingest(name, fixture_table(), mode="create")
            table = f"SELECT * FROM public.{name}"
            source = f"redis_adbc_scan({literal(uri)}, {literal(table)}, flex := true)"
            try:
                check_fixture(run, source)
                assert run(f"SELECT count(*),sum(id) FROM {source}") == [[str(ROWS), str(ROWS * (ROWS - 1) // 2)]]
                assert run(f"SELECT label,id FROM {source} WHERE id=42") == [["row-42-é", "42"]]
                remote = literal(f"SELECT label, id FROM public.{name} WHERE id = 42")
                assert run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, {remote}, flex := true)") == [["row-42-é", "42"]]
                assert run(f"PREPARE q AS SELECT count(*) FROM {source}; EXECUTE q; EXECUTE q") == [[str(ROWS)], [str(ROWS)]]
                unset = f"redis_adbc_scan({literal(uri)}, {literal(table)})"
                if driver_detects_flex(library, uri):
                    # Without the opt-in the driver detects Flex at connect and
                    # reads the table in Flex mode.
                    check_fixture(run, unset)
                else:
                    # Earlier drivers need the opt-in on every open; the error
                    # names the DuckDB parameter.
                    run(f"SELECT count(*) FROM {unset}", error="pass flex := true to redis_adbc_scan")
                run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, 'SELECT 1; DROP TABLE public.{name}', flex := true)", error="exactly one SELECT")
                print(f"7 Flex CLI scenarios passed; physical types and every value in {ROWS:,} rows verified")
            finally:
                cur.execute(f"DROP TABLE public.{name}")


def flex_table_modes():
    """Read an application index as an unmanaged foreign index in Flex mode.

    The application writes its HASHes and its own Search index with redis-py,
    which works with every driver (v0.0.32 can't create unmanaged collections
    in Flex mode: its row-discovery index has a TAG NOINDEX field, which Flex
    disk indexes reject). Live tables are refused in Flex mode.
    """
    uri = os.environ["REDIS_FLEX_URI"]
    library = os.environ["REDIS_ADBC_LIBRARY"]
    suffix = uuid.uuid4().hex
    index = "duckdb_flex_app_" + suffix
    prefix = f"duckdb:flex:app:{suffix}:"
    run = cli_runner()
    app = application_client(uri)
    detects = driver_detects_flex(library, uri)
    foreign_kwargs = {"uri": uri, "adbc.redis.flex": "true",
                      "adbc.redis.foreign_indexes_mode": "unmanaged", "adbc.redis.foreign_indexes": "true"}

    # Create the index first, so each HSET is indexed as it is written.
    app.execute_command("FT.CREATE", index, "ON", "HASH", "PREFIX", 1, prefix, "SCHEMA", "id", "NUMERIC")
    try:
        writes = app.pipeline(transaction=False)
        for i in range(ROWS):
            writes.hset(f"{prefix}{i}", mapping={"id": i, **({} if i % 17 == 0 else {"label": f"row-{i}-é"})})
        writes.execute()
        table = f"SELECT * FROM redis_foreign.{index}"
        source = f"redis_adbc_scan({literal(uri)}, {literal(table)}, flex := true, foreign_indexes := 'unmanaged')"
        schema = run(f"DESCRIBE SELECT * FROM {source}")
        assert [(row[0], row[1]) for row in schema] == [("id", "BIGINT"), ("label", "VARCHAR")], schema
        rows = run(f"SELECT * FROM {source} ORDER BY id")
        assert rows == [[str(i), "<NULL>" if i % 17 == 0 else f"row-{i}-é"] for i in range(ROWS)]
        assert run(f"SELECT count(*),sum(id) FROM {source}") == [[str(ROWS), str(ROWS * (ROWS - 1) // 2)]]
        # Scans read the application's HASHes, so a direct write shows in the next scan.
        app.hset(f"{prefix}42", "label", "app-write")
        lookup = literal(f"SELECT __key, label FROM redis_foreign.{index} WHERE __key = '{prefix}42'")
        assert run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, {lookup}, flex := true, foreign_indexes := 'unmanaged')") == [[f"{prefix}42", "app-write"]]
        # redis_foreign needs the opt-in; the error names the DuckDB parameter.
        run(f"SELECT count(*) FROM redis_adbc_scan({literal(uri)}, {literal(table)}, flex := true)",
            error="pass foreign_indexes := 'unmanaged' to redis_adbc_scan")
        if detects:
            # The driver detects Flex at connect, so foreign_indexes alone reads the index.
            unset = f"redis_adbc_scan({literal(uri)}, {literal(table)}, foreign_indexes := 'unmanaged')"
            assert run(f"SELECT count(*) FROM {unset}") == [[str(ROWS)]]
        # Live tables are refused in Flex mode, before any table is read: with
        # flex := true, and also without it on drivers that detect Flex.
        run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, 'SELECT 1', flex := true, live_tables := true)",
            error="Flex mode does not support live tables")
        if detects:
            run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, 'SELECT 1', live_tables := true)",
                error="Flex mode does not support live tables")
        print(f"{8 if detects else 6} Flex table-mode CLI scenarios passed; physical types and every value in {ROWS:,} rows verified")
    finally:
        # The application's HASHes and index go first, then the foreign registration.
        for keys in batched(app.scan_iter(f"{prefix}*", count=1000), 1000):
            app.delete(*keys)
        app.execute_command("FT.DROPINDEX", index)
        with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs=foreign_kwargs, autocommit=True) as foreign:
            with foreign.cursor() as foreign_cur:
                foreign_cur.execute(f"DROP TABLE IF EXISTS redis_foreign.{index}")


def bound_params():
    """Bind query parameters with params := row(...), as one Arrow row."""
    uri = os.environ["REDIS_URI"]
    library = os.environ["REDIS_ADBC_LIBRARY"]
    name = "duckdb_params_" + uuid.uuid4().hex
    run = cli_runner()

    def scan(query, params=None):
        option = "" if params is None else f", params := {params}"
        return f"redis_adbc_scan({literal(uri)}, {literal(query)}{option})"

    with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs={"uri": uri}, autocommit=True) as conn:
        with conn.cursor() as cur:
            cur.adbc_ingest(name, fixture_table(), mode="create")
            try:
                by_id = f"SELECT label, id FROM public.{name} WHERE id = $1"
                assert run(f"SELECT * FROM {scan(by_id, 'row(42)')}") == [["row-42-é", "42"]]
                # ? placeholders are numbered as they appear.
                between = f"SELECT id FROM public.{name} WHERE id > ? AND id < ? ORDER BY id"
                assert run(f"SELECT * FROM {scan(between, 'row(10, 13)')}") == [["11"], ["12"]]
                # A value stays a value: quotes in it are not SQL.
                by_label = f"SELECT id FROM public.{name} WHERE label = $1"
                assert run(f"SELECT * FROM {scan(by_label, 'row(' + literal('row-42-é') + ')')}") == [["42"]]
                injection = "row(" + literal("' OR 1=1 --") + ")"
                assert run(f"SELECT count(*) FROM {scan(by_label, injection)}") == [["0"]]
                # A placeholder takes its bound value's type, so the schema is
                # described before execution.
                typed = "SELECT $1 AS n, $2 AS s, $3 AS b, $4 AS d, $5 AS day"
                values = "row(42::BIGINT, 'é', true, 1.25::DECIMAL(12,2), DATE '2026-10-20')"
                assert [row[:2] for row in run(f"DESCRIBE SELECT * FROM {scan(typed, values)}")] == [
                    ["n", "BIGINT"], ["s", "VARCHAR"], ["b", "BOOLEAN"], ["d", "DECIMAL(12,2)"], ["day", "DATE"]]
                assert run(f"SELECT * FROM {scan(typed, values)}") == [["42", "é", "true", "1.25", "2026-10-20"]]
                assert run(f"SELECT * FROM {scan('SELECT $1 IS NULL AS n', 'row(NULL::VARCHAR)')}") == [["true"]]
                # DuckDB's own prepared parameters can feed the row.
                assert run(f"PREPARE q AS SELECT * FROM {scan(by_id, 'row(?)')}; EXECUTE q(42); EXECUTE q(43)") == [
                    ["row-42-é", "42"], ["row-43-é", "43"]]
                run(f"SELECT * FROM {scan(by_id)}", error="none are bound")
                run(f"SELECT * FROM {scan(by_id, '42')}", error="params must be a row of values")
                run(f"SELECT * FROM {scan(f'DELETE FROM public.{name} WHERE id = $1', 'row(42)')}", error="exactly one SELECT")
                assert run(f"SELECT count(*) FROM {scan(f'SELECT * FROM public.{name}')}") == [[str(ROWS)]]
                print("10 bound-parameter CLI scenarios passed")
            finally:
                cur.execute(f"DROP TABLE public.{name}")


def writes():
    """Run DDL and DML with redis_adbc_execute, in autocommit."""
    uri = os.environ["REDIS_URI"]
    library = os.environ["REDIS_ADBC_LIBRARY"]
    name = "duckdb_writes_" + uuid.uuid4().hex
    run = cli_runner()

    def execute(statement, params=None):
        option = "" if params is None else f", params := {params}"
        return f"SELECT * FROM redis_adbc_execute({literal(uri)}, {literal(statement)}{option})"

    def rows():
        query = literal(f"SELECT id, label FROM public.{name} ORDER BY id")
        return run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, {query})")

    created = False
    try:
        created = True
        assert run(execute(f"CREATE TABLE public.{name} (id bigint, label text)")) == [["<NULL>"]]
        assert run(execute(f"INSERT INTO public.{name} VALUES ($1, $2)", "row(1, 'a')")) == [["1"]]
        assert run(execute(f"INSERT INTO public.{name} VALUES (2, 'b'), (3, 'c')")) == [["2"]]
        assert run(execute(f"UPDATE public.{name} SET label = $1 WHERE id >= $2", "row('z', 2)")) == [["2"]]
        assert rows() == [["1", "a"], ["2", "z"], ["3", "z"]]
        assert run(execute(f"DELETE FROM public.{name} WHERE id = $1", "row(3)")) == [["1"]]
        # Binding and EXPLAIN run nothing; each execution runs the statement once.
        run(f"EXPLAIN {execute(f'DELETE FROM public.{name}')}")
        insert = execute(f"INSERT INTO public.{name} VALUES ($1, $2)", "row(?, ?)")
        assert run(f"PREPARE w AS {insert}; EXECUTE w(10, 'x'); EXECUTE w(11, 'y')") == [["1"], ["1"]]
        assert rows() == [["1", "a"], ["2", "z"], ["10", "x"], ["11", "y"]]
        assert run(f"CALL redis_adbc_execute({literal(uri)}, {literal(f'DELETE FROM public.{name} WHERE id > 9')})") == [["2"]]
        # DuckDB's ROLLBACK couldn't undo a Redis write.
        run(f"BEGIN; {execute(f'DELETE FROM public.{name}')}", error="outside BEGIN ... COMMIT")
        run(f"SET enable_external_access=false; {execute(f'DELETE FROM public.{name}')}", error="enable_external_access")
        run(execute(f"INSERT INTO public.{name}_missing VALUES (1)"), error="redis_adbc:")
        assert rows() == [["1", "a"], ["2", "z"]]
        assert run(execute(f"DROP TABLE public.{name}")) == [["<NULL>"]]
        created = False
        print("13 write CLI scenarios passed")
    finally:
        if created:
            with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs={"uri": uri}, autocommit=True) as conn:
                with conn.cursor() as cur:
                    cur.execute(f"DROP TABLE IF EXISTS public.{name}")


def ingestion():
    """Ingest DuckDB rows with COPY ... (FORMAT redis_adbc), the driver's bulk ingest."""
    uri = os.environ["REDIS_URI"]
    library = os.environ["REDIS_ADBC_LIBRARY"]
    suffix = uuid.uuid4().hex
    name, empty, parallel, failed, stopped = (
        f"duckdb_ingest_{role}_{suffix}" for role in ("rows", "empty", "parallel", "failed", "stopped"))
    run = cli_runner()
    source = (f"SELECT i::BIGINT AS id, CASE WHEN i % 17 = 0 THEN NULL ELSE 'row-' || i || '-é' END AS label, "
              f"i % 2 = 0 AS flag, 123.45::DECIMAL(12,2) AS amount, DATE '2026-10-20' AS day FROM range({ROWS}) t(i)")

    def copy(query, table, options=""):
        return f"COPY ({query}) TO {literal(uri)} (FORMAT redis_adbc, TABLE {literal(table)}{options})"

    def count(table):
        query = literal(f"SELECT count(*) FROM public.{table}")
        return run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, {query})")

    try:
        run(copy(source, name))
        check_fixture(run, f"redis_adbc_scan({literal(uri)}, 'SELECT * FROM public.{name}')")
        # The default mode, create, refuses an existing table.
        run(copy(source, name), error="redis_adbc:")
        run(copy(source, name, ", MODE 'append', SCHEMA 'public'"))
        assert count(name) == [[str(2 * ROWS)]]
        run(copy("SELECT 1::BIGINT AS id, 'one' AS label, true AS flag, 1.00::DECIMAL(12,2) AS amount, "
                 "DATE '2026-10-20' AS day", name, ", MODE 'replace'"))
        assert count(name) == [["1"]]
        # An input that fails part way publishes nothing.
        boom = source.replace("i::BIGINT AS id", "CASE WHEN i = 5000 THEN error('boom') ELSE i END::BIGINT AS id")
        run(copy(boom, name, ", MODE 'append'"), error="boom")
        assert count(name) == [["1"]]
        run(copy(boom, failed), error="boom")
        run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, 'SELECT * FROM public.{failed}')", error="redis_adbc:")
        # create runs with no rows, too.
        run(copy("SELECT 1::BIGINT AS id WHERE false", empty, ", MODE 'create_append'"))
        assert count(empty) == [["0"]]
        # Parallel sinks share one ingest.
        run("SET preserve_insertion_order=false; SET threads=4; " +
            copy("SELECT i::BIGINT AS id FROM range(200000) t(i)", parallel))
        query = literal(f"SELECT count(*), sum(id) FROM public.{parallel}")
        assert run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, {query})") == [["200000", str(200000 * 199999 // 2)]]
        run(f"BEGIN; {copy(source, name, ', MODE ' + literal('append'))}", error="outside BEGIN ... COMMIT")
        run(copy(source, name, ", PER_THREAD_OUTPUT"), error="Failed to create directory")
        assert count(name) == [["1"]]
        # An interrupt stops the driver's ingest, which then publishes nothing.
        endless = "SELECT i::BIGINT AS id, repeat('x', 200) AS pad FROM range(20000000) t(i)"
        run(f"SET max_execution_time=3000; {copy(endless, stopped)}", error="maximum execution time")
        run(f"SELECT * FROM redis_adbc_scan({literal(uri)}, 'SELECT * FROM public.{stopped}')", error="redis_adbc:")
        print(f"14 ingestion CLI scenarios passed; physical types and every value in {ROWS:,} ingested rows verified")
    finally:
        with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs={"uri": uri}, autocommit=True) as conn:
            with conn.cursor() as cur:
                for table in (name, empty, parallel, failed, stopped):
                    cur.execute(f"DROP TABLE IF EXISTS public.{table}")


if __name__ == "__main__":
    if not os.environ.get("REDIS_URI") and not os.environ.get("REDIS_FLEX_URI"):
        raise SystemExit("set REDIS_URI, REDIS_FLEX_URI or both")
    if os.environ.get("REDIS_URI"):
        main()
        decimal_results()
        live_tables()
        unmanaged_tables()
        foreign_discovery()
        bound_params()
        writes()
        ingestion()
    if os.environ.get("REDIS_FLEX_URI"):
        flex()
        flex_table_modes()
