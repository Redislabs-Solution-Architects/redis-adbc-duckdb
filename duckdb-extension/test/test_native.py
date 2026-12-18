"""Integration checks for the compiled extension against a disposable Redis.

REDIS_ADBC_EXTENSION=/absolute/path/redis_adbc.duckdb_extension \
REDIS_ADBC_LIBRARY=/absolute/path/libadbc_driver_redis.so \
REDIS_URI=rediss://default:<password>@localhost:6379/0 python -m pytest duckdb-extension/test -q

Live HASH and unmanaged table tests write application HASHes with redis-py;
SSL_CERT_FILE names the TLS CA.
"""

import datetime
import decimal
import json
import os
import uuid

import adbc_driver_manager.dbapi
import duckdb
import pyarrow as pa
import pytest
import redis


@pytest.fixture
def db():
    extension = os.environ.get("REDIS_ADBC_EXTENSION")
    if not extension:
        pytest.skip("set REDIS_ADBC_EXTENSION to a compiled extension")
    with duckdb.connect(config={"allow_unsigned_extensions": True}) as conn:
        conn.execute("LOAD '" + extension.replace("'", "''") + "'")
        yield conn


@pytest.fixture
def uri():
    value = os.environ.get("REDIS_URI")
    if not value:
        pytest.skip("set REDIS_URI to a disposable Redis with Search")
    return value


@pytest.fixture
def data(uri):
    library = os.environ["REDIS_ADBC_LIBRARY"]
    name = "duckdb_native_" + uuid.uuid4().hex
    with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs={"uri": uri}, autocommit=True) as conn:
        with conn.cursor() as cur:
            batch = pa.table({
                "id": pa.array(range(10003), type=pa.int64()),
                "label": [None if i % 17 == 0 else f"row-{i}-é" for i in range(10003)],
                "flag": [i % 2 == 0 for i in range(10003)],
                "amount": pa.array([decimal.Decimal("123.45")] * 10003, type=pa.decimal128(12, 2)),
                "day": pa.array([datetime.date(2026, 10, 20)] * 10003, type=pa.date32()),
            })
            cur.adbc_ingest(name, batch, mode="create", db_schema_name="public")
            try:
                yield name, batch
            finally:
                cur.execute(f'DROP TABLE public."{name}"')


@pytest.fixture
def flex_uri():
    value = os.environ.get("REDIS_FLEX_URI")
    if not value:
        pytest.skip("set REDIS_FLEX_URI to a disposable Redis Software Flex database with Search")
    return value


@pytest.fixture
def flex_data(flex_uri):
    library = os.environ["REDIS_ADBC_LIBRARY"]
    name = "duckdb_flex_" + uuid.uuid4().hex
    db_kwargs = {"uri": flex_uri, "adbc.redis.flex": "true"}
    with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs=db_kwargs, autocommit=True) as conn:
        with conn.cursor() as cur:
            batch = pa.table({
                "id": pa.array(range(2003), type=pa.int64()),
                "label": [None if i % 17 == 0 else f"row-{i}-é" for i in range(2003)],
            })
            cur.adbc_ingest(name, batch, mode="create", db_schema_name="public")
            try:
                yield name, batch
            finally:
                cur.execute(f'DROP TABLE public."{name}"')


def keyed_rows(prefix, count=2003):
    return pa.table({
        "id": pa.array(range(count), type=pa.int64()),
        "label": [None if i % 17 == 0 else f"row-{i}-é" for i in range(count)],
        "__key": [f"{prefix}{i}" for i in range(count)],
    })


@pytest.fixture
def app(uri):
    """A plain Redis client: the application side of live and unmanaged tables."""
    options = {"decode_responses": True}
    if uri.startswith("rediss://") and os.environ.get("SSL_CERT_FILE"):
        options["ssl_ca_certs"] = os.environ["SSL_CERT_FILE"]
    with redis.Redis.from_url(uri, **options) as client:
        yield client


@pytest.fixture
def live_data(uri):
    library = os.environ["REDIS_ADBC_LIBRARY"]
    suffix = uuid.uuid4().hex
    name, prefix = "duckdb_live_" + suffix, f"duckdb:live:{suffix}:"
    db_kwargs = {"uri": uri, "adbc.redis.live_tables": "true"}
    with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs=db_kwargs, autocommit=True) as conn:
        with conn.cursor() as cur:
            batch = keyed_rows(prefix)
            cur.adbc_statement.set_options(**{"adbc.redis.ingest.live_source": json.dumps({"prefix": prefix})})
            cur.adbc_ingest(name, batch, mode="create", db_schema_name="redis_live")
            try:
                yield name, prefix, batch.drop_columns(["__key"])
            finally:
                cur.execute(f"DELETE FROM redis_live.{name}")
                cur.execute(f"DROP TABLE redis_live.{name}")


@pytest.fixture
def unmanaged_data(uri, app):
    library = os.environ["REDIS_ADBC_LIBRARY"]
    suffix = uuid.uuid4().hex
    name, prefix = "duckdb_unmanaged_" + suffix, f"duckdb:unmanaged:{suffix}:"
    index = name  # application-owned Search index
    with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs={"uri": uri}, autocommit=True) as conn:
        with conn.cursor() as cur:
            batch = keyed_rows(prefix)
            source = {"prefix": prefix, "index": index}
            cur.adbc_statement.set_options(**{"adbc.redis.ingest.unmanaged_source": json.dumps(source)})
            cur.adbc_ingest(name, batch, mode="create", db_schema_name="public")
            try:
                yield name, prefix, index, batch.drop_columns(["__key"])
            finally:
                cur.execute(f"DELETE FROM public.{name}")
                cur.execute(f"DROP TABLE public.{name}")
                app.execute_command("FT.DROPINDEX", index)
                foreign_kwargs = {"uri": uri, "adbc.redis.foreign_indexes_mode": "unmanaged",
                                  "adbc.redis.foreign_indexes": "true"}
                with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs=foreign_kwargs, autocommit=True) as foreign:
                    with foreign.cursor() as foreign_cur:
                        foreign_cur.execute(f"DROP TABLE IF EXISTS redis_foreign.{index}")


def scan(db, uri, sql, prefix="SELECT * FROM", suffix="", flex=False, options=""):
    if flex:
        options += ", flex := true"
    return db.execute(f"{prefix} redis_adbc_scan(?, ?{options}) {suffix}", [uri, sql])


def test_streamed_values_and_types(db, uri, data):
    name, expected = data
    actual = scan(db, uri, f"SELECT * FROM public.{name} ORDER BY id").to_arrow_table()
    assert actual.column_names == expected.column_names
    assert actual.to_pylist() == expected.to_pylist()
    assert actual.schema == expected.schema


def test_projection_filter_count_join_and_early_close(db, uri, data):
    name, _ = data
    query = f"SELECT * FROM public.{name}"
    assert scan(db, uri, query, "SELECT count(*) FROM").fetchall() == [(10003,)]
    assert scan(db, uri, query, "SELECT label, id FROM", "WHERE id=42").fetchall() == [("row-42-é", 42)]
    assert scan(db, uri, query, suffix="LIMIT 0").fetchall() == []
    assert len(scan(db, uri, query, suffix="LIMIT 1").fetchall()) == 1
    assert scan(db, uri, query, "SELECT s.id, x.label FROM", "s JOIN (VALUES (42,'answer')) x(id,label) USING (id)").fetchall() == [(42, "answer")]
    assert scan(db, uri, f"SELECT * FROM public.{name} WHERE id < 0").fetchall() == []
    # Finish another complete fetch after early stream termination.
    assert scan(db, uri, query, "SELECT sum(id) FROM").fetchall() == [(10003 * 10002 // 2,)]


@pytest.mark.parametrize("sql", [
    "CREATE TABLE should_not_exist (id integer)",
    "INSERT INTO should_not_exist VALUES (1)",
    "SELECT 1; DROP TABLE should_not_exist",
    "SELECT 1; SELECT 2",
    "", "-- empty",
])
def test_rejects_non_read_queries_before_connecting(db, sql):
    with pytest.raises(duckdb.Error, match="exactly one SELECT|empty query"):
        scan(db, "redis://127.0.0.1:1/0", sql).fetchall()


@pytest.mark.parametrize("uri,sql", [(None, "SELECT 1"), ("redis://localhost", None), ("https://localhost", "SELECT 1")])
def test_invalid_arguments(db, uri, sql):
    with pytest.raises(duckdb.Error, match="must not be NULL|requires a redis"):
        scan(db, uri, sql).fetchall()


def test_select_cte_and_prepared_reexecution(db, uri):
    assert scan(db, uri, "WITH x AS (SELECT 7 AS n) SELECT n FROM x UNION ALL SELECT 8").fetchall() == [(7,), (8,)]
    quoted_uri = "'" + uri.replace("'", "''") + "'"
    db.execute(f"PREPARE q AS SELECT * FROM redis_adbc_scan({quoted_uri}, 'SELECT 42 AS n')")
    assert db.execute("EXECUTE q").fetchall() == [(42,)]
    assert db.execute("EXECUTE q").fetchall() == [(42,)]


def driver_detects_flex(uri):
    """Whether a connection that leaves adbc.redis.flex unset uses Flex mode.

    Drivers that detect Search on Flex when connecting report the mode that a
    connection uses. Earlier drivers, such as v0.0.32, don't know the
    connection option.
    """
    library = os.environ["REDIS_ADBC_LIBRARY"]
    with adbc_driver_manager.dbapi.connect(driver=library, db_kwargs={"uri": uri}, autocommit=True) as conn:
        try:
            return conn.adbc_connection.get_option("adbc.redis.flex") == "true"
        except adbc_driver_manager.Error as error:
            if error.status_code != adbc_driver_manager.AdbcStatusCode.NOT_FOUND:
                raise
            return False


def test_flex_mode_reads_flex_tables(db, flex_uri, flex_data):
    name, expected = flex_data
    query = f"SELECT * FROM public.{name}"
    actual = scan(db, flex_uri, query + " ORDER BY id", flex=True).to_arrow_table()
    assert actual.to_pylist() == expected.to_pylist()
    assert scan(db, flex_uri, query, "SELECT count(*), sum(id) FROM", flex=True).fetchall() == [(2003, 2003 * 2002 // 2)]
    assert scan(db, flex_uri, query, "SELECT label FROM", "WHERE id=42", flex=True).fetchall() == [("row-42-é",)]
    if driver_detects_flex(flex_uri):
        # Without the opt-in the driver detects Flex at connect.
        assert scan(db, flex_uri, query + " ORDER BY id").to_arrow_table().to_pylist() == expected.to_pylist()
    else:
        # Earlier drivers need the opt-in on every open.
        with pytest.raises(duckdb.Error, match="pass flex := true to redis_adbc_scan"):
            scan(db, flex_uri, query).fetchall()


@pytest.mark.parametrize("value,error", [("NULL", "flex must not be NULL"), ("'maybe'", "Could not convert")])
def test_invalid_flex_option(db, value, error):
    with pytest.raises(duckdb.Error, match=error):
        db.execute(f"SELECT * FROM redis_adbc_scan('redis://127.0.0.1:1/0', 'SELECT 1', flex := {value})").fetchall()


def test_live_tables_read_application_hashes(db, uri, app, live_data):
    name, prefix, expected = live_data
    query = f"SELECT * FROM redis_live.{name}"
    live = ", live_tables := true"
    actual = scan(db, uri, query + " ORDER BY id", options=live).to_arrow_table()
    assert actual.to_pylist() == expected.to_pylist()
    assert actual.schema == expected.schema
    assert scan(db, uri, query, "SELECT count(*), sum(id) FROM", options=live).fetchall() == [(2003, 2003 * 2002 // 2)]
    key_query = f"SELECT __key, label FROM redis_live.{name} WHERE id = 42"
    assert scan(db, uri, key_query, options=live).fetchall() == [(f"{prefix}42", "row-42-é")]
    # Scans read the application's HASHes, so a direct write shows in the next scan.
    app.hset(f"{prefix}42", "label", "app-write")
    assert scan(db, uri, query, "SELECT label FROM", "WHERE id=42", options=live).fetchall() == [("app-write",)]
    with pytest.raises(duckdb.Error, match="pass live_tables := true to redis_adbc_scan"):
        scan(db, uri, query).fetchall()


def test_unmanaged_tables_and_foreign_indexes(db, uri, app, unmanaged_data):
    name, prefix, index, expected = unmanaged_data
    # A registered unmanaged table needs no scan option.
    query = f"SELECT * FROM public.{name}"
    actual = scan(db, uri, query + " ORDER BY id").to_arrow_table()
    assert actual.to_pylist() == expected.to_pylist()
    assert actual.schema == expected.schema
    app.hset(f"{prefix}42", "label", "app-write")
    assert scan(db, uri, query, "SELECT label FROM", "WHERE id=42").fetchall() == [("app-write",)]
    # The same application index, discovered and registered in redis_foreign.
    foreign = ", foreign_indexes := 'unmanaged'"
    count = f"SELECT count(*) AS n FROM redis_foreign.{index}"
    assert scan(db, uri, count, options=foreign).fetchall() == [(2003,)]
    lookup = f"SELECT label FROM redis_foreign.{index} WHERE __key = '{prefix}42'"
    assert scan(db, uri, lookup, options=foreign).fetchall() == [("app-write",)]
    with pytest.raises(duckdb.Error, match="pass foreign_indexes := 'unmanaged' to redis_adbc_scan"):
        scan(db, uri, count).fetchall()


@pytest.mark.parametrize("option,error", [
    ("live_tables := NULL", "live_tables must not be NULL"),
    ("live_tables := 'maybe'", "Could not convert"),
    ("foreign_indexes := NULL", "foreign_indexes must not be NULL"),
    ("foreign_indexes := 'managed'", "foreign_indexes must be 'none' or 'unmanaged'"),
    # The embedded driver receives both options. Drivers up to v0.0.35 refuse
    # live tables in Flex mode before dialing; later drivers support them and dial.
    ("flex := true, live_tables := true", "Flex mode does not support live tables|connection refused"),
])
def test_invalid_table_mode_options(db, option, error):
    with pytest.raises(duckdb.Error, match=error):
        db.execute(f"SELECT * FROM redis_adbc_scan('redis://u:p@127.0.0.1:1/0', 'SELECT 1', {option})").fetchall()


def test_external_access_disabled(db):
    db.execute("SET enable_external_access=false")
    with pytest.raises(duckdb.Error, match="enable_external_access"):
        scan(db, "redis://127.0.0.1:1/0", "SELECT 1").fetchall()


def test_connection_failure_releases_partial_handles(db):
    for _ in range(3):
        with pytest.raises(duckdb.Error):
            scan(db, "redis://127.0.0.1:1/0?dial_timeout=100ms", "SELECT 1").fetchall()


def test_stream_error_then_successful_query(db, uri, data):
    name, _ = data
    with pytest.raises(duckdb.Error, match="division by zero"):
        scan(db, uri, f"SELECT CASE WHEN id=3000 THEN 1/0 ELSE id END AS n FROM public.{name}").fetchall()
    assert scan(db, uri, "SELECT 42 AS n").fetchall() == [(42,)]


def test_wide_decimal_names_the_column_and_a_cast(db, uri):
    with pytest.raises(duckdb.NotImplementedException,
                       match=r'column "x" is NUMERIC\(76,0\), .*decimal256.*CAST\(\.\.\. AS NUMERIC\(38,0\)\)'):
        scan(db, uri, "SELECT CAST(1 AS NUMERIC(76,0)) AS x").fetchall()
    # The rejected bind released its connection; the next scan works.
    assert scan(db, uri, "SELECT CAST(1 AS NUMERIC(38,0)) AS x").fetchall() == [(decimal.Decimal(1),)]


def test_prepared_statement_rejects_column_widened_past_38_digits(db, uri):
    name = "duckdb_decimal_" + uuid.uuid4().hex
    with adbc_driver_manager.dbapi.connect(driver=os.environ["REDIS_ADBC_LIBRARY"], db_kwargs={"uri": uri}, autocommit=True) as conn:
        with conn.cursor() as cur:
            cur.execute(f"CREATE TABLE public.{name} (n numeric(38,0))")
            try:
                quoted_uri = "'" + uri.replace("'", "''") + "'"
                db.execute(f"PREPARE wide_q AS SELECT * FROM redis_adbc_scan({quoted_uri}, 'SELECT * FROM public.{name}')")
                cur.execute(f"DROP TABLE public.{name}")
                cur.execute(f"CREATE TABLE public.{name} (n numeric(76,0))")
                # Execution checks the new schema before DuckDB imports it.
                with pytest.raises(duckdb.NotImplementedException, match=r'column "n" is NUMERIC\(76,0\)'):
                    db.execute("EXECUTE wide_q").fetchall()
            finally:
                cur.execute(f"DROP TABLE public.{name}")


def test_prepared_statement_detects_changed_schema(db, uri):
    name = "duckdb_schema_" + uuid.uuid4().hex
    with adbc_driver_manager.dbapi.connect(driver=os.environ["REDIS_ADBC_LIBRARY"], db_kwargs={"uri": uri}, autocommit=True) as conn:
        with conn.cursor() as cur:
            cur.execute(f"CREATE TABLE public.{name} (id integer)")
            try:
                quoted_uri = "'" + uri.replace("'", "''") + "'"
                db.execute(f"PREPARE schema_q AS SELECT * FROM redis_adbc_scan({quoted_uri}, 'SELECT * FROM public.{name}')")
                cur.execute(f"DROP TABLE public.{name}")
                cur.execute(f"CREATE TABLE public.{name} (id text)")
                with pytest.raises(duckdb.Error, match="schema changed"):
                    db.execute("EXECUTE schema_q").fetchall()
            finally:
                cur.execute(f"DROP TABLE public.{name}")
