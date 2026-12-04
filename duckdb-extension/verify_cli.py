"""Verify an extension through its matching DuckDB CLI (including 2.0 builds).

Requires REDIS_DUCKDB_CLI, REDIS_ADBC_EXTENSION, REDIS_ADBC_LIBRARY and at least
one of REDIS_URI (a Redis Software RAM database) and REDIS_FLEX_URI (a Redis
Software Flex database, read with flex := true, and without it as the driver
under test allows).
Uses disposable databases with Search and cleans up its uniquely named tables.
"""

import csv
import datetime
import decimal
import io
import os
import subprocess
import uuid

import adbc_driver_manager.dbapi
import pyarrow as pa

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
            assert result.returncode and error in result.stderr, (result.stdout, result.stderr)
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


if __name__ == "__main__":
    if not os.environ.get("REDIS_URI") and not os.environ.get("REDIS_FLEX_URI"):
        raise SystemExit("set REDIS_URI, REDIS_FLEX_URI or both")
    if os.environ.get("REDIS_URI"):
        main()
    if os.environ.get("REDIS_FLEX_URI"):
        flex()
