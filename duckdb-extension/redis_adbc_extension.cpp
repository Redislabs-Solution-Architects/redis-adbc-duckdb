// Copyright (c) 2026 ADBC Drivers Contributors
// SPDX-License-Identifier: Apache-2.0
#define DUCKDB_EXTENSION_MAIN

#include "redis_adbc_extension.hpp"
#include "adbc.h"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_wrapper.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/function/table/arrow/arrow_duck_schema.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <regex>
#include <thread>

extern "C" {
AdbcStatusCode AdbcDriverRedisInit(int version, void *driver, AdbcError *error);
AdbcStatusCode RedisDuckDBValidateReadQuery(const char *query, AdbcError *error);
}

namespace duckdb {
namespace {

#ifdef REDIS_ADBC_DUCKDB_V2
using RedisColumnName = Identifier;
#else
using RedisColumnName = string;
#endif

// How long a thread waiting on the driver sleeps between checks for a DuckDB
// interrupt.
constexpr auto REDIS_INTERRUPT_POLL = std::chrono::milliseconds(100);

// Driver modes a scan selects. Each is a database option, so schema discovery
// and execution both set it. Managed tables, the default, need none.
struct RedisOptions {
  // The SQL that sets these options, named in error hints: a table function's
  // name, or COPY for the redis_adbc copy format.
  string caller = "redis_adbc_scan";
  // adbc.redis.flex=true: the driver's Redis Software Flex mode, without the
  // detection the driver's default (auto) runs on each new database handle.
  bool flex = false;
  // adbc.redis.live_tables: registered application-owned HASHes in redis_live
  // and named live schemas.
  bool live_tables = false;
  // adbc.redis.foreign_indexes with foreign_indexes_mode=unmanaged: application
  // Search indexes in redis_foreign, registered without copying their HASHes.
  bool unmanaged_foreign_indexes = false;
  // adbc.redis.unconstrained_numeric: the NUMERIC(p,s) that value-dependent
  // NUMERIC result columns get, so the driver describes them at bind and they
  // stream. Empty keeps the driver's refusal to describe them. Only scans,
  // which read result columns, set it.
  string unconstrained_numeric = "NUMERIC(38,16)";
  uint64_t unconstrained_precision = 38;
  uint64_t unconstrained_scale = 16;
};

// Appends to a driver error the redis_adbc option that it names by its
// driver key or schema.
string DescribeDriverError(string message, const RedisOptions &options) {
  auto copy = options.caller == "COPY";
  auto hint = [&](const char *named, const char *copy_option) {
    return copy ? string(" (add ") + copy_option + " to the COPY options)"
                : string(" (pass ") + named + " to " + options.caller + ")";
  };
  // The driver names its own options and schemas; DuckDB callers select
  // them with redis_adbc's named parameters and COPY options.
  if (message.find("adbc.redis.flex=true") != string::npos) {
    message += hint("flex := true", "FLEX true");
  } else if (!options.live_tables && message.find("table \"redis_live\".") != string::npos) {
    message += hint("live_tables := true", "LIVE_TABLES true");
  } else if (!copy && !options.unmanaged_foreign_indexes &&
             message.find("table \"redis_foreign\".") != string::npos) {
    message += hint("foreign_indexes := 'unmanaged'", "");
  } else if (message.find("ExecuteSchema can't describe result column") != string::npos) {
    // The scan binds from ExecuteSchema, so reading the executed result's
    // schema, which the driver suggests, doesn't apply here.
    message += " (redis_adbc_scan needs the schema before it executes: cast the column in the Redis query, "
               "or pass unconstrained_numeric := 'NUMERIC(p,s)')";
  } else if (!options.unconstrained_numeric.empty() && message.find("numeric field overflow") != string::npos &&
             message.find("precision " + to_string(options.unconstrained_precision) + ", scale " +
                          to_string(options.unconstrained_scale)) != string::npos) {
    message += " (redis_adbc_scan reads value-dependent NUMERIC results as unconstrained_numeric := '" +
               options.unconstrained_numeric +
               "': pass a type with more integer digits, or cast the column in the Redis query)";
  }
  return message;
}

struct RedisError {
  AdbcError value = {};
  RedisOptions options;
  RedisError() = default;
  explicit RedisError(const RedisOptions &options) : options(options) {
  }
  ~RedisError() {
    if (value.release) {
      value.release(&value);
    }
  }
  void Check(AdbcStatusCode status) {
    if (status != ADBC_STATUS_OK) {
      string message = value.message ? value.message : "ADBC operation failed";
      throw IOException("redis_adbc: %s", DescribeDriverError(std::move(message), options));
    }
  }
};

// Member destruction releases the stream before the statement, connection and
// database. Flags cover failures part way through initialization, too.
struct RedisSession {
  AdbcDriver driver = {};
  AdbcDatabase database = {};
  AdbcConnection connection = {};
  AdbcStatement statement = {};
  bool database_created = false;
  bool connection_created = false;
  bool statement_created = false;

  // Opens a database, connection and statement with no SQL: an ingestion
  // statement takes its target from statement options instead.
  void Open(const string &uri, const RedisOptions &options) {
    RedisError error(options);
    error.Check(AdbcDriverRedisInit(ADBC_VERSION_1_1_0, &driver, &error.value));
    error.Check(driver.DatabaseNew(&database, &error.value));
    database_created = true;
    error.Check(driver.DatabaseSetOption(&database, "uri", uri.c_str(), &error.value));
    error.Check(driver.DatabaseSetOption(&database, "adbc.redis.stream_results", "true", &error.value));
    if (options.flex) {
      // Users who may not run the driver's detection need it on every open.
      error.Check(driver.DatabaseSetOption(&database, "adbc.redis.flex", "true", &error.value));
    }
    if (options.live_tables) {
      error.Check(driver.DatabaseSetOption(&database, "adbc.redis.live_tables", "true", &error.value));
    }
    if (options.unmanaged_foreign_indexes) {
      // Select the mode before enabling discovery. A scan registers only the
      // redis_foreign tables its query names, not every application index the
      // driver's default discovery would register on each open.
      error.Check(driver.DatabaseSetOption(&database, "adbc.redis.foreign_indexes_mode", "unmanaged", &error.value));
      error.Check(driver.DatabaseSetOption(&database, "adbc.redis.foreign_indexes_discovery", "reference", &error.value));
      error.Check(driver.DatabaseSetOption(&database, "adbc.redis.foreign_indexes", "true", &error.value));
    }
    if (!options.unconstrained_numeric.empty()) {
      // A database option, so the bind's ExecuteSchema and the execution on a
      // fresh connection declare the same type.
      error.Check(driver.DatabaseSetOption(&database, "adbc.redis.unconstrained_numeric",
                                           options.unconstrained_numeric.c_str(), &error.value));
    }
    error.Check(driver.DatabaseInit(&database, &error.value));
    error.Check(driver.ConnectionNew(&connection, &error.value));
    connection_created = true;
    error.Check(driver.ConnectionInit(&connection, &database, &error.value));
    error.Check(driver.StatementNew(&connection, &statement, &error.value));
    statement_created = true;
  }

  void Open(const string &uri, const string &query, const RedisOptions &options) {
    Open(uri, options);
    RedisError error(options);
    error.Check(driver.StatementSetSqlQuery(&statement, query.c_str(), &error.value));
  }

  ~RedisSession() {
    if (statement_created) {
      RedisError error;
      driver.StatementRelease(&statement, &error.value);
    }
    if (connection_created) {
      RedisError error;
      driver.ConnectionRelease(&connection, &error.value);
    }
    if (database_created) {
      RedisError error;
      driver.DatabaseRelease(&database, &error.value);
    }
    if (driver.release) {
      RedisError error;
      driver.release(&driver, &error.value);
    }
  }
};

// Values for the query's $1, $2, … and ? placeholders, in order, which the
// driver receives as one Arrow row.
struct RedisParams {
  bool bound = false;
  vector<LogicalType> types;
  vector<Value> values;
};

struct RedisBindData : TableFunctionData {
  string uri;
  string query;
  RedisOptions options;
  RedisParams params;
  vector<LogicalType> types;
  vector<string> names;
};

struct RedisScanState : GlobalTableFunctionState {
  RedisSession session;
  ArrowArrayStreamWrapper stream;
  ArrowSchemaWrapper schema;
  ArrowTableSchema table;
  bool finished = false;
};

void CheckExternalAccess(ClientContext &context) {
  if (!Settings::Get<EnableExternalAccessSetting>(context)) {
    throw PermissionException("redis_adbc requires enable_external_access=true");
  }
}

// Redis writes commit as the driver runs them: DuckDB's ROLLBACK can't undo
// them, so they are refused inside an explicit transaction.
void CheckAutoCommit(ClientContext &context, const char *what) {
  if (!context.transaction.IsAutoCommit()) {
    throw TransactionException("%s writes to Redis outside DuckDB's transaction, so ROLLBACK could not undo it: run "
                               "it in autocommit mode, outside BEGIN ... COMMIT",
                               what);
  }
}

void CheckUri(const string &uri, const char *what) {
  if (uri.compare(0, 8, "redis://") != 0 && uri.compare(0, 9, "rediss://") != 0) {
    throw InvalidInputException("%s requires a redis:// or rediss:// URI", what);
  }
}

const Value *NamedParameter(TableFunctionBindInput &input, const char *function, const char *name) {
  auto entry = input.named_parameters.find(name);
  if (entry == input.named_parameters.end()) {
    return nullptr;
  }
  if (entry->second.IsNull()) {
    throw InvalidInputException("%s %s must not be NULL", function, name);
  }
  return &entry->second;
}

// Reads the URI and SQL arguments of redis_adbc_scan or redis_adbc_execute.
void BindTarget(TableFunctionBindInput &input, const char *function, string &uri, string &query) {
  if (input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
    throw InvalidInputException("%s URI and query must not be NULL", function);
  }
  uri = input.inputs[0].GetValue<string>();
  query = input.inputs[1].GetValue<string>();
  CheckUri(uri, function);
}

// Reads unconstrained_numeric: NUMERIC(p,s), DECIMAL(p,s) or DEC(p,s), with
// scale 0 if omitted, or '' to keep the driver's refusal. The driver takes up
// to 76 digits, but DuckDB decimals hold at most 38.
void ParseUnconstrainedNumeric(const string &value, RedisOptions &options) {
  options.unconstrained_numeric.clear();
  if (value.empty()) {
    return;
  }
  static const std::regex type(R"(^\s*(?:NUMERIC|DECIMAL|DEC)\s*\(\s*(\d{1,9})\s*(?:,\s*(\d{1,9})\s*)?\)\s*$)",
                               std::regex::icase);
  std::smatch match;
  if (!std::regex_match(value, match, type)) {
    throw InvalidInputException("redis_adbc_scan unconstrained_numeric must be a NUMERIC(p,s) or '', not '%s'", value);
  }
  auto precision = std::stoull(match[1].str());
  auto scale = match[2].matched ? std::stoull(match[2].str()) : 0;
  if (precision < 1 || precision > 38 || scale > precision) {
    throw InvalidInputException("redis_adbc_scan unconstrained_numeric '%s' must have a precision from 1 to 38, "
                                "which DuckDB decimals hold, and a scale no larger than the precision",
                                value);
  }
  options.unconstrained_precision = precision;
  options.unconstrained_scale = scale;
  options.unconstrained_numeric = "NUMERIC(" + to_string(precision) + "," + to_string(scale) + ")";
}

RedisOptions BindOptions(TableFunctionBindInput &input, const char *function) {
  RedisOptions options;
  options.caller = function;
  auto flex = NamedParameter(input, function, "flex");
  options.flex = flex && BooleanValue::Get(*flex);
  auto live_tables = NamedParameter(input, function, "live_tables");
  options.live_tables = live_tables && BooleanValue::Get(*live_tables);
  auto foreign_indexes = NamedParameter(input, function, "foreign_indexes");
  auto mode = foreign_indexes ? StringValue::Get(*foreign_indexes) : string("none");
  // The driver's default managed mode copies the HASHes of every new index a
  // connection discovers; unmanaged mode registers metadata only, so
  // redis_adbc offers only that.
  if (mode == "unmanaged") {
    options.unmanaged_foreign_indexes = true;
  } else if (mode != "none") {
    throw InvalidInputException("%s foreign_indexes must be 'none' or 'unmanaged'", function);
  }
  auto numeric = NamedParameter(input, function, "unconstrained_numeric");
  if (numeric) {
    ParseUnconstrainedNumeric(StringValue::Get(*numeric), options);
  }
  return options;
}

// Reads params := row(v1, v2, ...): one value per placeholder, in order. Its
// default, NULL, binds none.
RedisParams BindParams(TableFunctionBindInput &input, const char *function) {
  RedisParams params;
  auto entry = input.named_parameters.find("params");
  if (entry == input.named_parameters.end() || entry->second.IsNull()) {
    return params;
  }
  auto value = &entry->second;
  if (!StructType::IsStruct(value->type())) {
    throw InvalidInputException("%s params must be a row of values, one per placeholder, for example "
                                "params := row(100, 'US'), not %s",
                                function, value->type().ToString());
  }
  auto &children = StructValue::GetChildren(*value);
  if (children.empty()) {
    throw InvalidInputException("%s params must hold at least one value", function);
  }
  params.bound = true;
  for (auto &child : children) {
    params.types.push_back(child.type());
    params.values.push_back(child);
  }
  return params;
}

// Binds the parameters to a statement as a one-row Arrow batch named $1, $2, …;
// the driver matches them by position.
void BindStatementParams(ClientContext &context, RedisSession &session, const RedisParams &params,
                         const RedisOptions &options) {
  if (!params.bound) {
    return;
  }
  vector<string> names;
  for (idx_t i = 0; i < params.types.size(); i++) {
    names.push_back("$" + to_string(i + 1));
  }
  DataChunk row;
  row.Initialize(Allocator::Get(context), params.types, 1);
  row.SetChildCardinality(1);
  for (idx_t i = 0; i < params.values.size(); i++) {
    row.data[i].SetValue(0, params.values[i]);
  }
  auto properties = context.GetClientProperties();
  ArrowSchemaWrapper schema;
  ArrowArrayWrapper values;
  ArrowConverter::ToArrowSchema(&schema.arrow_schema, params.types, names, properties);
  ArrowConverter::ToArrowArray(row, &values.arrow_array, properties,
                               ArrowTypeExtensionData::GetExtensionTypes(context, params.types));
  // The driver takes the array, and releases the schema once imported, even
  // when it refuses them; the wrappers release whatever it leaves.
  RedisError error(options);
  error.Check(session.driver.StatementBind(&session.statement, &values.arrow_array, &schema.arrow_schema,
                                           &error.value));
}

// Reads an Arrow decimal format, "d:precision,scale[,bitwidth]". Anything else
// returns false and is left to DuckDB's own import to report.
bool ParseArrowDecimal(const string &format, uint64_t &width, uint64_t &scale, uint64_t &bitwidth) {
  if (format.compare(0, 2, "d:") != 0) {
    return false;
  }
  auto parameters = StringUtil::Split(format.substr(2), ",");
  if (parameters.size() != 2 && parameters.size() != 3) {
    return false;
  }
  for (auto &parameter : parameters) {
    if (parameter.empty() || parameter.size() > 9 ||
        !std::all_of(parameter.begin(), parameter.end(), [](char c) { return c >= '0' && c <= '9'; })) {
      return false;
    }
  }
  width = std::stoull(parameters[0]);
  scale = std::stoull(parameters[1]);
  bitwidth = parameters.size() == 3 ? std::stoull(parameters[2]) : 128;
  return true;
}

// DuckDB's DECIMAL holds at most 38 digits in 128 bits, and its Arrow import
// rejects wider decimals without naming the column. The driver returns them
// for PostgreSQL NUMERIC results such as sum(bigint) and avg(bigint).
void CheckDecimals(const string &column, const ArrowSchema &field, bool nested) {
  uint64_t width = 0, scale = 0, bitwidth = 0;
  if (field.format && ParseArrowDecimal(field.format, width, scale, bitwidth) && (width > 38 || bitwidth > 128)) {
    auto cast = scale <= 38 ? "NUMERIC(" + to_string(MinValue<uint64_t>(width, 38)) + "," + to_string(scale) + ")"
                            : string("DOUBLE PRECISION");
    throw NotImplementedException("redis_adbc_scan column \"%s\" %s NUMERIC(%s,%s), which the driver returns as Arrow "
                                  "decimal%s and DuckDB cannot read: DuckDB decimals have at most 38 digits. Cast it "
                                  "in the Redis query, for example CAST(... AS %s)",
                                  column, nested ? "contains" : "is", to_string(width), to_string(scale),
                                  to_string(bitwidth), cast);
  }
  for (int64_t i = 0; i < field.n_children; i++) {
    CheckDecimals(column, *field.children[i], true);
  }
  if (field.dictionary) {
    CheckDecimals(column, *field.dictionary, true);
  }
}

void CheckDecimals(const ArrowSchema &schema) {
  for (int64_t i = 0; i < schema.n_children; i++) {
    auto &field = *schema.children[i];
    CheckDecimals(field.name ? field.name : "column" + to_string(i), field, false);
  }
}

unique_ptr<FunctionData> RedisBind(ClientContext &context, TableFunctionBindInput &input,
                                  vector<LogicalType> &types, vector<RedisColumnName> &names) {
  CheckExternalAccess(context);
  auto result = make_uniq<RedisBindData>();
  BindTarget(input, "redis_adbc_scan", result->uri, result->query);
  result->options = BindOptions(input, "redis_adbc_scan");
  result->params = BindParams(input, "redis_adbc_scan");
  RedisError error(result->options);
  error.Check(RedisDuckDBValidateReadQuery(result->query.c_str(), &error.value));
  RedisSession session;
  session.Open(result->uri, result->query, result->options);
  // The driver types a placeholder from its bound value, so the schema it
  // describes is the one execution with the same values returns.
  BindStatementParams(context, session, result->params, result->options);
  ArrowSchemaWrapper schema;
  error.Check(session.driver.StatementExecuteSchema(&session.statement, &schema.arrow_schema, &error.value));
  CheckDecimals(schema.arrow_schema);
  ArrowTableSchema table;
  ArrowTableFunction::PopulateArrowTableSchema(context, table, schema.arrow_schema);
  for (int64_t i = 0; i < schema.arrow_schema.n_children; i++) {
    auto &field = *schema.arrow_schema.children[i];
    names.emplace_back(field.name ? field.name : "column" + to_string(i));
    result->names.emplace_back(field.name ? field.name : "column" + to_string(i));
    types.emplace_back(table.GetColumns().at(i)->GetDuckType());
  }
  result->types = types;
  return std::move(result);
}

unique_ptr<GlobalTableFunctionState> RedisInit(ClientContext &context, TableFunctionInitInput &input) {
  CheckExternalAccess(context);
  auto &bind = input.bind_data->Cast<RedisBindData>();
  auto result = make_uniq<RedisScanState>();
  result->session.Open(bind.uri, bind.query, bind.options);
  BindStatementParams(context, result->session, bind.params, bind.options);
  RedisError error(bind.options);
  int64_t affected = -1;
  error.Check(result->session.driver.StatementExecuteQuery(&result->session.statement,
              &result->stream.arrow_array_stream, &affected, &error.value));
  result->stream.GetSchema(result->schema);
  CheckDecimals(result->schema.arrow_schema);
  ArrowTableFunction::PopulateArrowTableSchema(context, result->table, result->schema.arrow_schema);
  if (result->schema.arrow_schema.n_children != int64_t(bind.types.size())) {
    throw IOException("redis_adbc result schema changed after binding");
  }
  for (idx_t i = 0; i < bind.types.size(); i++) {
    auto &field = *result->schema.arrow_schema.children[i];
    if (result->table.GetColumns().at(i)->GetDuckType() != bind.types[i] ||
        (field.name ? string(field.name) : "column" + to_string(i)) != bind.names[i]) {
      throw IOException("redis_adbc result schema changed after binding");
    }
  }
  return std::move(result);
}

unique_ptr<LocalTableFunctionState> RedisInitLocal(ExecutionContext &context, TableFunctionInitInput &input,
                                                  GlobalTableFunctionState *) {
  auto result = make_uniq<ArrowScanLocalState>(make_uniq<ArrowArrayWrapper>(), context.client);
  // Projection pushdown is disabled: DuckDB applies projections and filters
  // above the scan. Arrow batches and output columns retain their original order.
  auto &bind = input.bind_data->Cast<RedisBindData>();
  for (idx_t i = 0; i < bind.types.size(); i++) {
    result->column_ids.push_back(i);
  }
  return std::move(result);
}

void RedisScan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
  auto &state = input.global_state->Cast<RedisScanState>();
  auto &local = input.local_state->Cast<ArrowScanLocalState>();
  while (!state.finished && (!local.chunk->arrow_array.release ||
         local.chunk_offset >= idx_t(local.chunk->arrow_array.length))) {
    if (context.IsInterrupted()) {
      throw InterruptException();
    }
    auto next = state.stream.GetNextChunk();
    if (!next->arrow_array.release) {
      state.finished = true;
      break;
    }
    local.Reset();
    local.chunk = std::move(next);
  }
  if (state.finished) {
    output.SetChildCardinality(0);
    return;
  }
  auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE,
                              local.chunk->arrow_array.length - local.chunk_offset);
  output.SetChildCardinality(count);
  ArrowTableFunction::ArrowToDuckDB(local, state.table.GetColumns(), output, false);
  local.chunk_offset += count;
}

//===--------------------------------------------------------------------===//
// redis_adbc_execute: one SQL statement, run with ExecuteUpdate
//===--------------------------------------------------------------------===//
struct RedisExecuteBindData : TableFunctionData {
  string uri;
  string query;
  RedisOptions options;
  RedisParams params;
};

struct RedisExecuteState : GlobalTableFunctionState {
  int64_t affected = -1;
  bool emitted = false;
};

// Runs a blocking driver call on this thread while another thread cancels the
// statement if DuckDB interrupts the query. A cancelled call returns the
// driver's error, which says what it could not confirm was written.
template <class CALL>
AdbcStatusCode RunCancellable(ClientContext &context, RedisSession &session, CALL call) {
  std::mutex lock;
  std::condition_variable changed;
  bool done = false;
  std::thread watcher([&] {
    std::unique_lock<std::mutex> guard(lock);
    bool cancelled = false;
    while (!done) {
      changed.wait_for(guard, REDIS_INTERRUPT_POLL);
      if (!done && !cancelled && context.IsInterrupted()) {
        cancelled = true;
        RedisError error;
        session.driver.StatementCancel(&session.statement, &error.value);
      }
    }
  });
  auto status = call();
  {
    std::lock_guard<std::mutex> guard(lock);
    done = true;
  }
  changed.notify_all();
  watcher.join();
  return status;
}

unique_ptr<FunctionData> RedisExecuteBind(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &types, vector<RedisColumnName> &names) {
  CheckExternalAccess(context);
  CheckAutoCommit(context, "redis_adbc_execute");
  auto result = make_uniq<RedisExecuteBindData>();
  BindTarget(input, "redis_adbc_execute", result->uri, result->query);
  result->options = BindOptions(input, "redis_adbc_execute");
  // A statement's row count needs no result columns described.
  result->options.unconstrained_numeric.clear();
  result->params = BindParams(input, "redis_adbc_execute");
  types.push_back(LogicalType::BIGINT);
  names.emplace_back("rows_affected");
  return std::move(result);
}

// Runs the statement once per execution of the query that calls it; binding
// alone, as in PREPARE or EXPLAIN, runs nothing.
unique_ptr<GlobalTableFunctionState> RedisExecuteInit(ClientContext &context, TableFunctionInitInput &input) {
  CheckExternalAccess(context);
  CheckAutoCommit(context, "redis_adbc_execute");
  auto &bind = input.bind_data->Cast<RedisExecuteBindData>();
  auto result = make_uniq<RedisExecuteState>();
  RedisSession session;
  session.Open(bind.uri, bind.query, bind.options);
  BindStatementParams(context, session, bind.params, bind.options);
  RedisError error(bind.options);
  auto status = RunCancellable(context, session, [&] {
    return session.driver.StatementExecuteQuery(&session.statement, nullptr, &result->affected, &error.value);
  });
  error.Check(status);
  return std::move(result);
}

void RedisExecute(ClientContext &, TableFunctionInput &input, DataChunk &output) {
  auto &state = input.global_state->Cast<RedisExecuteState>();
  if (state.emitted) {
    output.SetChildCardinality(0);
    return;
  }
  state.emitted = true;
  output.SetChildCardinality(1);
  // The driver reports -1 when it can't count the rows, as for DDL.
  output.data[0].SetValue(0, state.affected < 0 ? Value(LogicalType::BIGINT) : Value::BIGINT(state.affected));
}

//===--------------------------------------------------------------------===//
// COPY ... TO 'redis://...' (FORMAT redis_adbc): the driver's bulk ingestion
//===--------------------------------------------------------------------===//
// Batches COPY may queue for the driver before its sink waits.
constexpr idx_t REDIS_INGEST_QUEUED_BATCHES = 8;

// Hands DuckDB's COPY batches to the driver, which reads them as an Arrow
// stream on the ingest thread. The stream and the COPY state share it.
struct RedisIngestChannel {
  std::mutex lock;
  std::condition_variable changed;
  std::deque<ArrowArray> batches;
  // COPY sent every row.
  bool input_done = false;
  // COPY failed or was interrupted: the stream fails, so the driver stops.
  bool aborted = false;
  // ExecuteUpdate returned.
  bool ingest_done = false;
  vector<LogicalType> types;
  vector<string> names;
  ClientProperties properties;
  string last_error;

  ~RedisIngestChannel() {
    for (auto &batch : batches) {
      if (batch.release) {
        batch.release(&batch);
      }
    }
  }
};

RedisIngestChannel &IngestChannel(ArrowArrayStream *stream) {
  return **static_cast<std::shared_ptr<RedisIngestChannel> *>(stream->private_data);
}

int IngestGetSchema(ArrowArrayStream *stream, ArrowSchema *out) {
  auto &channel = IngestChannel(stream);
  try {
    ArrowConverter::ToArrowSchema(out, channel.types, channel.names, channel.properties);
    return 0;
  } catch (std::exception &e) {
    std::lock_guard<std::mutex> guard(channel.lock);
    channel.last_error = e.what();
    return EIO;
  }
}

int IngestGetNext(ArrowArrayStream *stream, ArrowArray *out) {
  auto &channel = IngestChannel(stream);
  std::unique_lock<std::mutex> guard(channel.lock);
  channel.changed.wait(guard, [&] { return channel.aborted || channel.input_done || !channel.batches.empty(); });
  if (channel.aborted) {
    channel.last_error = "the DuckDB COPY failed or was interrupted";
    return ECANCELED;
  }
  if (channel.batches.empty()) {
    out->release = nullptr;
    return 0;
  }
  *out = channel.batches.front();
  channel.batches.pop_front();
  guard.unlock();
  channel.changed.notify_all();
  return 0;
}

const char *IngestGetLastError(ArrowArrayStream *stream) {
  auto &channel = IngestChannel(stream);
  std::lock_guard<std::mutex> guard(channel.lock);
  return channel.last_error.empty() ? nullptr : channel.last_error.c_str();
}

void IngestRelease(ArrowArrayStream *stream) {
  delete static_cast<std::shared_ptr<RedisIngestChannel> *>(stream->private_data);
  stream->private_data = nullptr;
  stream->release = nullptr;
}

struct RedisCopyBindData : TableFunctionData {
  string uri;
  string table;
  string schema;
  string mode;
  RedisOptions options;
  vector<LogicalType> types;
  vector<string> names;
};

struct RedisCopyLocalState : LocalFunctionData {};

struct RedisCopyGlobalState : GlobalFunctionData {
  explicit RedisCopyGlobalState(RedisOptions options_p)
      : options(std::move(options_p)), channel(std::make_shared<RedisIngestChannel>()) {
  }
  ~RedisCopyGlobalState() override {
    StopIngest();
    if (error.release) {
      error.release(&error);
    }
  }

  RedisOptions options;
  RedisSession session;
  std::shared_ptr<RedisIngestChannel> channel;
  ClientProperties properties;
  unordered_map<idx_t, const shared_ptr<ArrowTypeExtensionData>> extension_types;
  std::thread ingest;
  // Set by the ingest thread before it sets channel->ingest_done.
  AdbcStatusCode status = ADBC_STATUS_OK;
  AdbcError error = {};
  // Joins the ingest thread once, for concurrent sinks and the finalize.
  std::mutex finish_lock;
  bool finished = false;
  string failure;

  void RunIngest() {
    AdbcError result = {};
    int64_t rows = -1;
    auto code = session.driver.StatementExecuteQuery(&session.statement, nullptr, &rows, &result);
    {
      std::lock_guard<std::mutex> guard(channel->lock);
      status = code;
      error = result;
      channel->ingest_done = true;
    }
    channel->changed.notify_all();
  }

  // Stops an ingest that COPY abandons: the stream fails at its next batch,
  // and a cancel interrupts a driver waiting on Redis.
  void StopIngest() {
    if (!ingest.joinable()) {
      return;
    }
    bool running;
    {
      std::lock_guard<std::mutex> guard(channel->lock);
      channel->aborted = true;
      running = !channel->ingest_done;
    }
    channel->changed.notify_all();
    if (running) {
      RedisError cancel_error;
      session.driver.StatementCancel(&session.statement, &cancel_error.value);
    }
    ingest.join();
  }

  // Waits for ExecuteUpdate to return, and throws its error.
  void FinishIngest(ClientContext &context) {
    {
      std::unique_lock<std::mutex> guard(channel->lock);
      while (!channel->ingest_done) {
        channel->changed.wait_for(guard, REDIS_INTERRUPT_POLL);
        if (!channel->ingest_done && context.IsInterrupted()) {
          throw InterruptException();
        }
      }
    }
    std::lock_guard<std::mutex> guard(finish_lock);
    if (!finished) {
      finished = true;
      ingest.join();
      if (status != ADBC_STATUS_OK) {
        failure = DescribeDriverError(error.message ? error.message : "ADBC operation failed", options);
      }
      if (error.release) {
        error.release(&error);
      }
    }
    if (!failure.empty()) {
      throw IOException("redis_adbc: %s", failure);
    }
  }

  void Push(ClientContext &context, ArrowArray &batch) {
    std::unique_lock<std::mutex> guard(channel->lock);
    while (!channel->ingest_done && channel->batches.size() >= REDIS_INGEST_QUEUED_BATCHES) {
      channel->changed.wait_for(guard, REDIS_INTERRUPT_POLL);
      if (context.IsInterrupted()) {
        throw InterruptException();
      }
    }
    if (channel->ingest_done) {
      // The driver stopped reading, normally because it failed.
      guard.unlock();
      FinishIngest(context);
      throw IOException("redis_adbc: the driver finished ingesting before COPY sent every row");
    }
    channel->batches.push_back(batch);
    batch.release = nullptr;
    guard.unlock();
    channel->changed.notify_all();
  }
};

const vector<Value> *FindCopyOption(const CopyInfo &info, const char *name) {
  auto entry = info.options.find(name);
  return entry == info.options.end() ? nullptr : &entry->second;
}

string CopyStringOption(const CopyInfo &info, const char *name) {
  auto values = FindCopyOption(info, name);
  if (!values) {
    return string();
  }
  if (values->size() != 1 || (*values)[0].IsNull()) {
    throw InvalidInputException("COPY option %s for FORMAT redis_adbc needs one value", StringUtil::Upper(name));
  }
  return (*values)[0].ToString();
}

bool CopyBoolOption(const CopyInfo &info, const char *name) {
  auto values = FindCopyOption(info, name);
  if (!values) {
    return false;
  }
  if (values->empty()) {
    return true;
  }
  if (values->size() != 1 || (*values)[0].IsNull()) {
    throw InvalidInputException("COPY option %s for FORMAT redis_adbc needs one value", StringUtil::Upper(name));
  }
  return BooleanValue::Get((*values)[0].DefaultCastAs(LogicalType::BOOLEAN));
}

void RedisCopyOptions(ClientContext &, CopyOptionsInput &input) {
  input.options["table"] = CopyOption(LogicalType::VARCHAR, CopyOptionMode::WRITE_ONLY);
  input.options["schema"] = CopyOption(LogicalType::VARCHAR, CopyOptionMode::WRITE_ONLY);
  input.options["mode"] = CopyOption(LogicalType::VARCHAR, CopyOptionMode::WRITE_ONLY);
  input.options["flex"] = CopyOption(LogicalType::BOOLEAN, CopyOptionMode::WRITE_ONLY);
  input.options["live_tables"] = CopyOption(LogicalType::BOOLEAN, CopyOptionMode::WRITE_ONLY);
}

unique_ptr<FunctionData> RedisCopyBind(ClientContext &context, CopyFunctionBindInput &input,
                                      const vector<RedisColumnName> &names, const vector<LogicalType> &types) {
  CheckExternalAccess(context);
  CheckAutoCommit(context, "COPY ... (FORMAT redis_adbc)");
  auto result = make_uniq<RedisCopyBindData>();
  result->uri = input.info.file_path;
  CheckUri(result->uri, "COPY ... TO (FORMAT redis_adbc)");
  result->table = CopyStringOption(input.info, "table");
  if (result->table.empty()) {
    throw InvalidInputException("COPY ... (FORMAT redis_adbc) needs TABLE, the name of the Redis table to write");
  }
  result->schema = CopyStringOption(input.info, "schema");
  auto mode = StringUtil::Lower(CopyStringOption(input.info, "mode"));
  if (mode.empty()) {
    // ADBC's default: fail rather than add to or replace an existing table.
    mode = "create";
  }
  if (mode != "create" && mode != "append" && mode != "replace" && mode != "create_append") {
    throw InvalidInputException("COPY option MODE for FORMAT redis_adbc must be 'create', 'append', 'replace' or "
                                "'create_append', not '%s'",
                                mode);
  }
  result->mode = "adbc.ingest.mode." + mode;
  result->options.caller = "COPY";
  result->options.unconstrained_numeric.clear();
  result->options.flex = CopyBoolOption(input.info, "flex");
  result->options.live_tables = CopyBoolOption(input.info, "live_tables");
  for (auto &name : names) {
#ifdef REDIS_ADBC_DUCKDB_V2
    result->names.push_back(name.GetIdentifierName());
#else
    result->names.push_back(name);
#endif
  }
  result->types = types;
  return std::move(result);
}

// Starts one ingest per COPY: it binds the stream and runs ExecuteUpdate on
// the ingest thread, which reads batches as COPY's sinks push them.
unique_ptr<GlobalFunctionData> RedisCopyInitGlobal(ClientContext &context, FunctionData &bind_p,
                                                   const string &file_path) {
  CheckExternalAccess(context);
  CheckAutoCommit(context, "COPY ... (FORMAT redis_adbc)");
  auto &bind = bind_p.Cast<RedisCopyBindData>();
  if (file_path != bind.uri) {
    // DuckDB names other paths only for its file-splitting options.
    throw NotImplementedException("COPY ... (FORMAT redis_adbc) writes one Redis table: PARTITION_BY, "
                                  "PER_THREAD_OUTPUT, FILE_SIZE_BYTES and USE_TMP_FILE are not supported");
  }
  auto result = make_uniq<RedisCopyGlobalState>(bind.options);
  result->properties = context.GetClientProperties();
  result->extension_types = ArrowTypeExtensionData::GetExtensionTypes(context, bind.types);
  auto &channel = *result->channel;
  channel.types = bind.types;
  channel.names = bind.names;
  channel.properties = result->properties;

  auto &session = result->session;
  session.Open(bind.uri, bind.options);
  RedisError error(bind.options);
  error.Check(session.driver.StatementSetOption(&session.statement, "adbc.ingest.mode", bind.mode.c_str(),
                                                &error.value));
  if (!bind.schema.empty()) {
    error.Check(session.driver.StatementSetOption(&session.statement, "adbc.ingest.target_db_schema",
                                                  bind.schema.c_str(), &error.value));
  }
  error.Check(session.driver.StatementSetOption(&session.statement, "adbc.ingest.target_table", bind.table.c_str(),
                                                &error.value));
  ArrowArrayStream stream = {};
  stream.get_schema = IngestGetSchema;
  stream.get_next = IngestGetNext;
  stream.get_last_error = IngestGetLastError;
  stream.release = IngestRelease;
  stream.private_data = new std::shared_ptr<RedisIngestChannel>(result->channel);
  // The driver takes the stream; one it refuses is left here to release.
  auto status = session.driver.StatementBindStream(&session.statement, &stream, &error.value);
  if (stream.release) {
    stream.release(&stream);
  }
  error.Check(status);
  auto &state = *result;
  result->ingest = std::thread([&state] { state.RunIngest(); });
  return std::move(result);
}

unique_ptr<LocalFunctionData> RedisCopyInitLocal(ExecutionContext &, FunctionData &) {
  return make_uniq<RedisCopyLocalState>();
}

void RedisCopySink(ExecutionContext &context, FunctionData &, GlobalFunctionData &gstate_p, LocalFunctionData &,
                   DataChunk &input) {
  if (input.size() == 0) {
    return;
  }
  auto &state = gstate_p.Cast<RedisCopyGlobalState>();
  ArrowArrayWrapper batch;
  ArrowConverter::ToArrowArray(input, &batch.arrow_array, state.properties, state.extension_types);
  state.Push(context.client, batch.arrow_array);
}

void RedisCopyCombine(ExecutionContext &, FunctionData &, GlobalFunctionData &, LocalFunctionData &) {
}

// Ends the stream and waits for the driver: COPY succeeds only once the
// ingest has.
void RedisCopyFinalize(ClientContext &context, FunctionData &, GlobalFunctionData &gstate_p) {
  auto &state = gstate_p.Cast<RedisCopyGlobalState>();
  {
    std::lock_guard<std::mutex> guard(state.channel->lock);
    state.channel->input_done = true;
  }
  state.channel->changed.notify_all();
  state.FinishIngest(context);
}

CopyFunctionExecutionMode RedisCopyExecutionMode(bool preserve_insertion_order, bool) {
  return preserve_insertion_order ? CopyFunctionExecutionMode::REGULAR_COPY_TO_FILE
                                  : CopyFunctionExecutionMode::PARALLEL_COPY_TO_FILE;
}

void LoadRedis(ExtensionLoader &loader) {
  TableFunction scan("redis_adbc_scan", {LogicalType::VARCHAR, LogicalType::VARCHAR},
                     RedisScan, RedisBind, RedisInit, RedisInitLocal);
#ifdef REDIS_ADBC_DUCKDB_V2
  scan.GetSignature().AddKeywordOnly("flex", LogicalType::BOOLEAN, Value::BOOLEAN(false));
  scan.GetSignature().AddKeywordOnly("live_tables", LogicalType::BOOLEAN, Value::BOOLEAN(false));
  scan.GetSignature().AddKeywordOnly("foreign_indexes", LogicalType::VARCHAR, Value("none"));
  scan.GetSignature().AddKeywordOnly("unconstrained_numeric", LogicalType::VARCHAR, Value("NUMERIC(38,16)"));
  scan.GetSignature().AddKeywordOnly("params", LogicalType::ANY, Value());
#else
  scan.named_parameters["flex"] = LogicalType::BOOLEAN;
  scan.named_parameters["live_tables"] = LogicalType::BOOLEAN;
  scan.named_parameters["foreign_indexes"] = LogicalType::VARCHAR;
  scan.named_parameters["unconstrained_numeric"] = LogicalType::VARCHAR;
  scan.named_parameters["params"] = LogicalType::ANY;
#endif
  scan.projection_pushdown = false;
  scan.filter_pushdown = false;
  loader.RegisterFunction(scan);

  TableFunction execute("redis_adbc_execute", {LogicalType::VARCHAR, LogicalType::VARCHAR}, RedisExecute,
                        RedisExecuteBind, RedisExecuteInit);
#ifdef REDIS_ADBC_DUCKDB_V2
  execute.GetSignature().AddKeywordOnly("flex", LogicalType::BOOLEAN, Value::BOOLEAN(false));
  execute.GetSignature().AddKeywordOnly("live_tables", LogicalType::BOOLEAN, Value::BOOLEAN(false));
  execute.GetSignature().AddKeywordOnly("foreign_indexes", LogicalType::VARCHAR, Value("none"));
  execute.GetSignature().AddKeywordOnly("params", LogicalType::ANY, Value());
#else
  execute.named_parameters["flex"] = LogicalType::BOOLEAN;
  execute.named_parameters["live_tables"] = LogicalType::BOOLEAN;
  execute.named_parameters["foreign_indexes"] = LogicalType::VARCHAR;
  execute.named_parameters["params"] = LogicalType::ANY;
#endif
  execute.projection_pushdown = false;
  execute.filter_pushdown = false;
  loader.RegisterFunction(execute);

  CopyFunction copy("redis_adbc");
  copy.copy_options = RedisCopyOptions;
  copy.copy_to_bind = RedisCopyBind;
  copy.copy_to_initialize_global = RedisCopyInitGlobal;
  copy.copy_to_initialize_local = RedisCopyInitLocal;
  copy.copy_to_sink = RedisCopySink;
  copy.copy_to_combine = RedisCopyCombine;
  copy.copy_to_finalize = RedisCopyFinalize;
  copy.execution_mode = RedisCopyExecutionMode;
  loader.RegisterFunction(copy);

  loader.SetDescription("Read, write and ingest Redis SQL tables through an embedded Arrow ADBC driver");
}
} // namespace

void RedisAdbcExtension::Load(ExtensionLoader &loader) {
  LoadRedis(loader);
}
} // namespace duckdb

extern "C" {
DUCKDB_CPP_EXTENSION_ENTRY(redis_adbc, loader) {
  duckdb::LoadRedis(loader);
}
}
