// Copyright (c) 2026 ADBC Drivers Contributors
// SPDX-License-Identifier: Apache-2.0
#define DUCKDB_EXTENSION_MAIN

#include "redis_adbc_extension.hpp"
#include "adbc.h"
#include "redis_adbc_driver.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_wrapper.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/function/table/arrow/arrow_duck_schema.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/settings.hpp"

#include <algorithm>
#include <regex>

namespace duckdb {
namespace {

const redis_adbc::DriverFunctions &Driver() {
  string error;
  auto functions = redis_adbc::LoadDriver(error);
  if (!functions) {
    throw IOException("redis_adbc: %s", error);
  }
  return *functions;
}

#ifdef REDIS_ADBC_DUCKDB_V2
using RedisColumnName = Identifier;
#else
using RedisColumnName = string;
#endif

// Driver modes a scan selects. Each is a database option, so schema discovery
// and execution both set it. Managed tables, the default, need none.
struct RedisOptions {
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
  // stream. Empty keeps the driver's refusal to describe them.
  string unconstrained_numeric = "NUMERIC(38,16)";
  uint64_t unconstrained_precision = 38;
  uint64_t unconstrained_scale = 16;
};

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
      // The driver names its own options and schemas; DuckDB callers select
      // them with redis_adbc_scan's named parameters.
      if (message.find("adbc.redis.flex=true") != string::npos) {
        message += " (pass flex := true to redis_adbc_scan)";
      } else if (!options.live_tables && message.find("table \"redis_live\".") != string::npos) {
        message += " (pass live_tables := true to redis_adbc_scan)";
      } else if (!options.unmanaged_foreign_indexes && message.find("table \"redis_foreign\".") != string::npos) {
        message += " (pass foreign_indexes := 'unmanaged' to redis_adbc_scan)";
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
      throw IOException("redis_adbc: %s", message);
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

  void Open(const string &uri, const string &query, const RedisOptions &options) {
    RedisError error(options);
    error.Check(Driver().init(ADBC_VERSION_1_1_0, &driver, &error.value));
    error.Check(driver.DatabaseNew(&database, &error.value));
    database_created = true;
    error.Check(driver.DatabaseSetOption(&database, "uri", uri.c_str(), &error.value));
    error.Check(driver.DatabaseSetOption(&database, "adbc.redis.stream_results", "true", &error.value));
    // Keep unqualified queries in public and require opt-in for live tables.
    error.Check(driver.DatabaseSetOption(&database, "adbc.redis.default_schema", "public", &error.value));
    error.Check(driver.DatabaseSetOption(&database, "adbc.redis.live_tables",
                                         options.live_tables ? "true" : "false", &error.value));
    if (options.flex) {
      // Users who may not run the driver's detection need it on every open.
      error.Check(driver.DatabaseSetOption(&database, "adbc.redis.flex", "true", &error.value));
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
    // Set the integration before ConnectionInit opens Redis sockets. Older
    // drivers reject unknown options, so use a separate error for this call.
    {
      RedisError identity_error(options);
      auto status = driver.DatabaseSetOption(&database, "adbc.redis.client_integration", "duckdb",
                                             &identity_error.value);
      if (status != ADBC_STATUS_NOT_IMPLEMENTED) {
        identity_error.Check(status);
      }
    }
    error.Check(driver.ConnectionNew(&connection, &error.value));
    connection_created = true;
    error.Check(driver.ConnectionInit(&connection, &database, &error.value));
    error.Check(driver.StatementNew(&connection, &statement, &error.value));
    statement_created = true;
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

const Value *NamedParameter(TableFunctionBindInput &input, const char *name) {
  auto entry = input.named_parameters.find(name);
  if (entry == input.named_parameters.end()) {
    return nullptr;
  }
  if (entry->second.IsNull()) {
    throw InvalidInputException("redis_adbc_scan %s must not be NULL", name);
  }
  return &entry->second;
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

RedisOptions BindOptions(TableFunctionBindInput &input) {
  RedisOptions options;
  auto flex = NamedParameter(input, "flex");
  options.flex = flex && BooleanValue::Get(*flex);
  auto live_tables = NamedParameter(input, "live_tables");
  options.live_tables = live_tables && BooleanValue::Get(*live_tables);
  auto foreign_indexes = NamedParameter(input, "foreign_indexes");
  auto mode = foreign_indexes ? StringValue::Get(*foreign_indexes) : string("none");
  // The driver's default managed mode copies the HASHes of every new index a
  // connection discovers; unmanaged mode registers metadata only, so a
  // read-only scan offers only that.
  if (mode == "unmanaged") {
    options.unmanaged_foreign_indexes = true;
  } else if (mode != "none") {
    throw InvalidInputException("redis_adbc_scan foreign_indexes must be 'none' or 'unmanaged'");
  }
  auto numeric = NamedParameter(input, "unconstrained_numeric");
  if (numeric) {
    ParseUnconstrainedNumeric(StringValue::Get(*numeric), options);
  }
  return options;
}

// Reads params := row(v1, v2, ...): one value per placeholder, in order. Its
// default, NULL, binds none.
RedisParams BindParams(TableFunctionBindInput &input) {
  RedisParams params;
  auto entry = input.named_parameters.find("params");
  if (entry == input.named_parameters.end() || entry->second.IsNull()) {
    return params;
  }
  auto value = &entry->second;
  if (!StructType::IsStruct(value->type())) {
    throw InvalidInputException("redis_adbc_scan params must be a row of values, one per placeholder, for "
                                "example params := row(100, 'US'), not %s",
                                value->type().ToString());
  }
  auto &children = StructValue::GetChildren(*value);
  if (children.empty()) {
    throw InvalidInputException("redis_adbc_scan params must hold at least one value");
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
  if (input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
    throw InvalidInputException("redis_adbc_scan URI and query must not be NULL");
  }
  auto result = make_uniq<RedisBindData>();
  result->options = BindOptions(input);
  result->params = BindParams(input);
  result->uri = input.inputs[0].GetValue<string>();
  result->query = input.inputs[1].GetValue<string>();
  if (result->uri.compare(0, 8, "redis://") != 0 && result->uri.compare(0, 9, "rediss://") != 0) {
    throw InvalidInputException("redis_adbc_scan requires a redis:// or rediss:// URI");
  }
  RedisError error(result->options);
  error.Check(Driver().validate_read_query(result->query.c_str(), &error.value));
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

void LoadRedis(ExtensionLoader &loader) {
  // Load the driver now, so a system that can't run it fails LOAD instead of
  // the first scan.
  Driver();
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
  loader.SetDescription("Read Redis SQL results through an embedded Arrow ADBC driver");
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
