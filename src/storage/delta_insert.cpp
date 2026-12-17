#include "storage/delta_insert.hpp"
#include "duckdb/common/type_visitor.hpp"

#include "duckdb/common/sorting/hashed_sort.hpp"
#include "duckdb/common/path.hpp"
#include "duckdb/common/crypto/md5.hpp"

#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/catalog/catalog_entry/copy_function_catalog_entry.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/planner/operator/logical_copy_to_file.hpp"
#include "functions/delta_scan/delta_scan.hpp"
#include "duckdb/execution/physical_operator_states.hpp"

#include "storage/delta_catalog.hpp"
#include "storage/delta_transaction.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "storage/delta_table_entry.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/function/scalar/string_common.hpp"
#include "functions/delta_scan/delta_multi_file_list.hpp"
#include "storage/delta_create_table.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/common/to_string.hpp"

namespace duckdb {

DeltaInsert::DeltaInsert(PhysicalPlan &plan, LogicalOperator &op, TableCatalogEntry &table,
                         physical_index_vector_t<idx_t> column_index_map_p)
    : PhysicalOperator(plan, PhysicalOperatorType::EXTENSION, op.types, 1), table(&table),
      column_index_map(std::move(column_index_map_p)) {
}

DeltaInsert::DeltaInsert(PhysicalPlan &plan, vector<LogicalType> types, idx_t estimated_cardinality,
                         shared_ptr<DeltaCreateTableAsState> create_state_p)
    : PhysicalOperator(plan, PhysicalOperatorType::EXTENSION, std::move(types), estimated_cardinality), table(nullptr),
      create_state(std::move(create_state_p)) {
}

DeltaInsert::~DeltaInsert() = default;

//===--------------------------------------------------------------------===//
// CREATE TABLE AS state
//===--------------------------------------------------------------------===//
//! What a CREATE TABLE AS or COPY TO holds from planning to its commit, and what it removes if it never commits.
//! Shared by the operator and the cleanup that runs when the query ends.
struct DeltaCreateTableAsState {
	DeltaCreateTableAsState(string path_p, string statement_p)
	    : path(std::move(path_p)), statement(std::move(statement_p)),
	      write_uuid(UUID::ToString(UUID::GenerateRandomUUID())) {
	}

	string path;
	string statement;
	//! Every data file this write makes carries it in its name, so a failed write can find what it wrote even when the
	//! copy failed before reporting a file
	string write_uuid;
	unique_ptr<DeltaCreateTableTransaction> transaction;
	//! The new table's columns as the files name them, from the create transaction
	vector<DeltaMultiFileColumnDefinition> write_columns;
	//! Whether this statement made the table directory, and so may remove it again
	bool created_directory = false;
	bool commit_attempted = false;
	bool committed = false;

	//! Removes what an uncommitted write left: its data files, the directories they emptied, an empty
	//! `_delta_log`, and the table directory if this statement made it. Best effort: a failure is logged, never thrown.
	void CleanUp(ClientContext &context);
};

void DeltaCreateTableAsState::CleanUp(ClientContext &context) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto table_path = Path::FromString(Path::Normalize(path));
	try {
		// A commit that reported an error may still have written version 0, and then its files are the table's. The
		// files are named for this write, so version 0 names them exactly when it is ours; a table another writer
		// created first does not.
		if (commit_attempted && DeltaTableExistsAt(context, path)) {
			auto version_zero = table_path.Join("_delta_log").Join("00000000000000000000.json").ToString();
			if (fs.FileExists(version_zero)) {
				auto handle = fs.OpenFile(version_zero, FileOpenFlags::FILE_FLAGS_READ);
				string content(NumericCast<size_t>(handle->GetFileSize()), '\0');
				handle->Read(&content[0], content.size());
				if (content.find(write_uuid) != string::npos) {
					DUCKDB_LOG_INTERNAL(context, "delta.CreateTable", LogLevel::LOG_WARNING,
					                    "%s at '%s' reported an error, but its version 0 was written: the table "
					                    "exists, with its files",
					                    statement, path);
					return;
				}
			}
		}
		auto canonical = [](const Path &p) {
			return p.GetBase() + p.GetPath();
		};
		unordered_set<string> directories;
		idx_t removed = 0;
		for (auto &file : fs.Glob(table_path.Join("**").Join("*" + write_uuid + "*").ToString())) {
			removed += fs.TryRemoveFile(file.path);
			auto parent = Path::FromString(file.path).Parent();
			if (canonical(parent) != canonical(table_path)) {
				directories.insert(parent.ToString());
			}
		}
		if (table_path.IsLocal()) {
			for (auto &directory : directories) {
				TryRemoveEmptyDirectory(fs, directory);
			}
			TryRemoveEmptyDirectory(fs, table_path.Join("_delta_log").ToString());
			if (created_directory) {
				TryRemoveEmptyDirectory(fs, table_path.ToString());
			}
		}
		DUCKDB_LOG_INTERNAL(context, "delta.CreateTable", LogLevel::LOG_DEBUG,
		                    "%s at '%s' did not commit: removed the %s data files it wrote", statement, path,
		                    to_string(removed));
	} catch (std::exception &ex) {
		DUCKDB_LOG_INTERNAL(context, "delta.CreateTable", LogLevel::LOG_WARNING,
		                    "%s at '%s' failed, and removing the files it wrote failed too: %s", statement, path,
		                    ErrorData(ex).Message());
	}
}

//! Runs the cleanup when the query that planned or ran the write ends without its commit
class DeltaCreateTableAsCleanup : public ClientContextState {
public:
	explicit DeltaCreateTableAsCleanup(shared_ptr<DeltaCreateTableAsState> state_p) : state(std::move(state_p)) {
	}

	static string Key(const DeltaCreateTableAsState &state) {
		return "delta_create_table_as_" + state.write_uuid;
	}

	static void Register(ClientContext &context, const shared_ptr<DeltaCreateTableAsState> &state) {
		context.GetContext().GetRegisteredState().Insert(Key(*state),
		                                                 make_shared_ptr<DeltaCreateTableAsCleanup>(state));
	}

	void QueryEnd(ClientContext &context, optional_ptr<ErrorData> error) override {
		if (!state->committed) {
			// A failed query leaves the context interrupted, which would stop the cleanup's first file listing
			auto interrupt_state = context.interrupt_state.load();
			context.SuppressInterrupts();
			state->CleanUp(context);
			context.interrupt_state = interrupt_state;
		}
		context.GetContext().GetRegisteredState().Remove(Key(*state));
	}

private:
	shared_ptr<DeltaCreateTableAsState> state;
};

//===--------------------------------------------------------------------===//
// States
//===--------------------------------------------------------------------===//
class DeltaInsertGlobalState : public GlobalSinkState {
public:
	explicit DeltaInsertGlobalState(const DeltaTableEntry &table)
	    : table_name(table.name), not_null_constraints(table.GetNotNullConstraints()) {
		table.ThrowOnUnsupportedFieldForInserting();

		columns = table.snapshot->GetLazyLoadedGlobalColumns();
		column_mapped = table.snapshot->UsesColumnMapping();
	};
	//! A new table: its columns from the create transaction, and no constraints
	DeltaInsertGlobalState(string table_name_p, vector<DeltaMultiFileColumnDefinition> columns_p, bool column_mapped_p)
	    : table_name(std::move(table_name_p)), columns(std::move(columns_p)), column_mapped(column_mapped_p) {
	}

	string table_name;

	vector<DeltaDataFile> written_files;

	vector<DeltaMultiFileColumnDefinition> columns;
	//! Whether the copy wrote `columns` under their physical names
	bool column_mapped = false;

	idx_t insert_count = 0;

	// Fields in the table with not null constraints. These
	case_insensitive_map_t<vector<NestedNotNullConstraint>> not_null_constraints;
};

//! Whether the column definitions name any column by a physical name, so that the files must too
static bool AnyColumnMapped(const vector<DeltaMultiFileColumnDefinition> &columns) {
	for (auto &col : columns) {
		if (col.IsColumnMapped()) {
			return true;
		}
	}
	return false;
}

unique_ptr<GlobalSinkState> DeltaInsert::GetGlobalSinkState(ClientContext &context) const {
	if (!create_state) {
		const auto &delta_table = table->Cast<DeltaTableEntry>();
		return make_uniq<DeltaInsertGlobalState>(delta_table);
	}
	auto &state = *create_state;
	if (!state.transaction || !state.transaction->IsOpen()) {
		// A prepared statement run again: its create transaction is spent
		if (DeltaTableExistsAt(context, state.path)) {
			throw CatalogException("%s creates a new Delta table, but '%s' already holds one: choose another path",
			                       state.statement, state.path);
		}
		throw InvalidInputException("%s at '%s' ran once already, and its plan cannot run again: prepare the "
		                            "statement again",
		                            state.statement, state.path);
	}
	// Planning may have been a query of its own (PREPARE), whose end removed the directory again
	state.created_directory |= EnsureTableDirectory(context, state.path);
	DeltaCreateTableAsCleanup::Register(context, create_state);
	return make_uniq<DeltaInsertGlobalState>(state.path, state.write_columns, AnyColumnMapped(state.write_columns));
}

//===--------------------------------------------------------------------===//
// Sink
//===--------------------------------------------------------------------===//
static string ParseQuotedValue(const string &input, idx_t &pos) {
	if (pos >= input.size() || input[pos] != '"') {
		throw InvalidInputException("Failed to parse quoted value - expected a quote");
	}
	string result;
	pos++;
	for (; pos < input.size(); pos++) {
		if (input[pos] == '"') {
			pos++;
			// check if this is an escaped quote
			if (pos < input.size() && input[pos] == '"') {
				// escaped quote
				result += '"';
				continue;
			}
			return result;
		}
		result += input[pos];
	}
	throw InvalidInputException("Failed to parse quoted value - unterminated quote");
}

static vector<string> ParseQuotedList(const string &input, char list_separator) {
	vector<string> result;
	if (input.empty()) {
		return result;
	}
	idx_t pos = 0;
	while (true) {
		result.push_back(ParseQuotedValue(input, pos));
		if (pos >= input.size()) {
			break;
		}
		if (input[pos] != list_separator) {
			throw InvalidInputException("Failed to parse list - expected a %s", string(1, list_separator));
		}
		pos++;
	}
	return result;
}

static DeltaColumnStats ParseColumnStats(const vector<Value> col_stats) {
	DeltaColumnStats column_stats;
	for (idx_t stats_idx = 0; stats_idx < col_stats.size(); stats_idx++) {
		auto &stats_children = StructValue::GetChildren(col_stats[stats_idx]);
		auto &stats_name = StringValue::Get(stats_children[0]);
		auto &stats_value = StringValue::Get(stats_children[1]);
		if (stats_name == "min") {
			D_ASSERT(!column_stats.has_min);
			column_stats.min = stats_value;
			column_stats.has_min = true;
		} else if (stats_name == "max") {
			D_ASSERT(!column_stats.has_max);
			column_stats.max = stats_value;
			column_stats.has_max = true;
		} else if (stats_name == "null_count") {
			D_ASSERT(!column_stats.has_null_count);
			column_stats.has_null_count = true;
			column_stats.null_count = StringUtil::ToUnsigned(stats_value);
		} else if (stats_name == "column_size_bytes") {
			column_stats.column_size_bytes = StringUtil::ToUnsigned(stats_value);
		} else if (stats_name == "has_nan") {
			column_stats.has_contains_nan = true;
			column_stats.contains_nan = stats_value == "true";
		} else if (stats_name == "num_values") {
			D_ASSERT(!column_stats.has_num_values);
			column_stats.has_num_values = true;
			column_stats.num_values = StringUtil::ToUnsigned(stats_value);
		} else if (stats_name == "min_is_exact" || stats_name == "max_is_exact") {
			// Parquet reports these false only for strings cut off at the writer's stats size limit, which
			// PROTOCOL.md (Per-file Statistics, note 1) keeps inside tightBounds=true -- bounds stay tight.
			// Thus accept and drop.
			continue;
		} else if (stats_name == "nan_count") {
			// `has_nan` beside it carries everything Delta records about NaN, so the count is dropped.
			continue;
		} else if (stats_name == "variant_type") {
			//! Should be handled elsewhere
			continue;
		} else {
			throw NotImplementedException("Unsupported stats type \"%s\" in DeltaInsert::Sink()", stats_name);
		}
	}
	return column_stats;
}

//! The parquet writer's key for a nested column's own id in `field_ids` (`FieldID::DUCKDB_FIELD_ID`)
static constexpr const char *FIELD_ID_KEY = "__duckdb_field_id";

//! The name a column, or a struct field, takes in the file of a column-mapped table
static string WrittenName(const DeltaMultiFileColumnDefinition &col) {
	return col.physical_name.empty() ? col.name.GetIdentifierName() : col.physical_name;
}

//! The type a column of a column-mapped table is written as: every struct field under its physical name
static LogicalType WrittenType(const DeltaMultiFileColumnDefinition &col) {
	switch (col.type.id()) {
	case LogicalTypeId::STRUCT: {
		child_list_t<LogicalType> children;
		for (auto &child : col.children) {
			children.emplace_back(Identifier(WrittenName(child)), WrittenType(child));
		}
		return LogicalType::STRUCT(std::move(children));
	}
	case LogicalTypeId::LIST:
		return LogicalType::LIST(WrittenType(col.children[0]));
	case LogicalTypeId::MAP:
		return LogicalType::MAP(WrittenType(col.children[0]), WrittenType(col.children[1]));
	default:
		return col.type;
	}
}

//! `type` with every struct unnamed: a cast to it and on to the written type matches fields by position, where a cast
//! between two named structs matches them by name and the physical names match none of the logical ones
static LogicalType UnnamedType(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::STRUCT: {
		vector<LogicalType> children;
		for (auto &child : StructType::GetChildTypes(type)) {
			children.push_back(UnnamedType(child.second));
		}
		return LogicalType::TUPLE(std::move(children));
	}
	case LogicalTypeId::LIST:
		return LogicalType::LIST(UnnamedType(ListType::GetChildType(type)));
	case LogicalTypeId::MAP:
		return LogicalType::MAP(UnnamedType(MapType::KeyType(type)), UnnamedType(MapType::ValueType(type)));
	default:
		return type;
	}
}

//! The `field_ids` copy option entry for one column, as the parquet writer reads it: the id alone for a leaf, else
//! `__duckdb_field_id` beside the entries of the fields below. A list's element and a map's key and value take an id
//! only from the log's `delta.columnMapping.nested.ids`; without one they get none, as Spark writes them.
static optional<Value> FieldIdTree(const DeltaMultiFileColumnDefinition &col) {
	// Checked cast: the protocol's ids are 32-bit, so a wider one means a malformed log, not a value to truncate
	// silently into a different column's id
	optional<Value> id;
	if (col.field_id.IsValid()) {
		id = Value::INTEGER(NumericCast<int32_t>(col.field_id.GetIndex()));
	}
	child_list_t<Value> children;
	auto add_child = [&](const string &name, const DeltaMultiFileColumnDefinition &child) {
		auto tree = FieldIdTree(child);
		if (tree) {
			children.emplace_back(Identifier(name), std::move(*tree));
		}
	};
	switch (col.type.id()) {
	case LogicalTypeId::STRUCT:
		for (auto &child : col.children) {
			add_child(WrittenName(child), child);
		}
		break;
	case LogicalTypeId::LIST:
		add_child("element", col.children[0]);
		break;
	case LogicalTypeId::MAP:
		add_child("key", col.children[0]);
		add_child("value", col.children[1]);
		break;
	default:
		break;
	}
	if (children.empty()) {
		return id;
	}
	if (id) {
		children.insert(children.begin(), make_pair(Identifier(FIELD_ID_KEY), std::move(*id)));
	}
	return Value::STRUCT(std::move(children));
}

//! The components of a struct field's path as the file names them, from its logical path below `col`
static vector<string> WrittenPath(const DeltaMultiFileColumnDefinition &col, const vector<string> &logical_path) {
	vector<string> result {WrittenName(col)};
	reference<const DeltaMultiFileColumnDefinition> current(col);
	for (idx_t i = 1; i < logical_path.size(); i++) {
		optional_ptr<const DeltaMultiFileColumnDefinition> next;
		for (auto &child : current.get().children) {
			if (child.name.GetIdentifierName() == logical_path[i]) {
				next = &child;
				break;
			}
		}
		if (!next) {
			throw InternalException("Delta column \"%s\" has no field \"%s\"", col.name.GetIdentifierName(),
			                        logical_path[i]);
		}
		result.push_back(WrittenName(*next));
		current = *next;
	}
	return result;
}

//! The log's stats object nests struct fields and nothing else, so a path is recordable only if
//! every step of it is a struct field and it ends on a scalar. A path via map or list fails;
//! Parquet names those segments itself, `m.key_value.value`.
static bool StatsPathIsRecordable(const LogicalType &column_type, const vector<string> &path) {
	reference<const LogicalType> current(column_type);
	for (idx_t i = 1; i < path.size(); i++) {
		if (current.get().id() != LogicalTypeId::STRUCT) {
			return false;
		}
		bool found = false;
		for (auto &child : StructType::GetChildTypes(current.get())) {
			if (child.first == path[i]) {
				current = child.second;
				found = true;
				break;
			}
		}
		if (!found) {
			// "Shouldn't happen": ret true => ParseInnerType fails loudly w/ "did not find expected child"
			return true;
		}
	}
	return !current.get().IsNested();
}

//! The table column the copy wrote as `written_name`: on a column-mapped table the copy names columns, stats and
//! partition values by their physical names
static optional_ptr<const DeltaMultiFileColumnDefinition> FindWrittenColumn(const DeltaInsertGlobalState &global_state,
                                                                            const string &written_name) {
	for (auto &col : global_state.columns) {
		const auto &name = global_state.column_mapped ? WrittenName(col) : col.name.GetIdentifierName();
		if (name == written_name) {
			return &col;
		}
	}
	return nullptr;
}

//! Refuses a temporal partition value that Delta readers cannot parse back: they read four-digit years (Spark's range
//! is 0001-9999) and have no infinity. `kind` names the Delta type in the message; `in_utc` says the year is UTC's.
static void ThrowIfPartitionValueOutOfRange(const string &column_name, const string &copy_value, const char *kind,
                                            bool finite, int32_t year, bool in_utc = false) {
	if (!finite) {
		throw InvalidInputException("Delta partition column '%s' cannot hold the value '%s': a Delta %s partition "
		                            "value must be finite",
		                            column_name, copy_value, kind);
	}
	if (year < 1 || year > 9999) {
		throw InvalidInputException("Delta partition column '%s' cannot hold the value '%s': a Delta %s partition "
		                            "value must lie in the years 0001 to 9999%s",
		                            column_name, copy_value, kind, in_utc ? " (UTC)" : "");
	}
}

//! The copy renders a TIMESTAMPTZ partition value with DuckDB's text cast, without ICU, so always in UTC with a `+00`
//! suffix: kernel cannot parse that, so every later read of the table would fail. PROTOCOL.md allows a value without
//! a zone, to be read in the writer's time zone (Spark reads it in its own session's), or one in ISO 8601 adjusted to
//! UTC, which it recommends. The second is unambiguous, and it is what kernel's writer and Spark write.
static string DeltaTimestampPartitionValue(const string &copy_value, const string &column_name) {
	timestamp_t instant;
	bool has_offset = false;
	string_t zone("", 0);
	auto result =
	    Timestamp::TryConvertTimestampTZ(copy_value.c_str(), copy_value.size(), instant, true, has_offset, zone);
	if (result != TimestampCastResult::SUCCESS || !zone.Empty()) {
		throw InternalException("Delta partition column '%s': cannot read back the partition value '%s'", column_name,
		                        copy_value);
	}
	auto finite = Value::IsFinite(instant);
	auto parts = finite ? Timestamp::GetComponents(instant) : TimestampComponents {};
	ThrowIfPartitionValueOutOfRange(column_name, copy_value, "timestamp", finite, parts.year, true);
	return StringUtil::Format("%04d-%02d-%02dT%02d:%02d:%02d.%06dZ", parts.year, parts.month, parts.day, parts.hour,
	                          parts.minute, parts.second, parts.microsecond);
}

//! A DATE or TIMESTAMP (timestamp_ntz) partition value is written as the copy renders it, which is the protocol's form
//! for the years 0001-9999; outside them (BC, years above 9999, infinity) kernel cannot parse it, so refuse it as for
//! TIMESTAMPTZ
static void ThrowIfNaiveTemporalPartitionValueOutOfRange(const LogicalType &type, const string &copy_value,
                                                         const string &column_name) {
	auto value = Value(copy_value).DefaultCastAs(type);
	if (type.id() == LogicalTypeId::DATE) {
		auto date = value.GetValue<date_t>();
		auto finite = Value::IsFinite(date);
		ThrowIfPartitionValueOutOfRange(column_name, copy_value, "date", finite, finite ? Date::ExtractYear(date) : 0);
		return;
	}
	auto timestamp = value.GetValue<timestamp_t>();
	auto finite = Value::IsFinite(timestamp);
	ThrowIfPartitionValueOutOfRange(column_name, copy_value, "timestamp_ntz", finite,
	                                finite ? Timestamp::GetComponents(timestamp).year : 0);
}

static void AddWrittenFiles(DeltaInsertGlobalState &global_state, DataChunk &chunk) {
	for (idx_t r = 0; r < chunk.size(); r++) {
		DeltaDataFile data_file;
		data_file.file_name = chunk.GetValue(0, r).GetValue<string>();
		data_file.row_count = chunk.GetValue(1, r).GetValue<idx_t>();
		data_file.file_size_bytes = chunk.GetValue(2, r).GetValue<idx_t>();
		data_file.footer_size = chunk.GetValue(3, r).GetValue<idx_t>();
		// extract the column stats
		auto column_stats = chunk.GetValue(4, r);
		auto &map_children = MapValue::GetChildren(column_stats);

		global_state.insert_count += data_file.row_count;

		for (idx_t col_idx = 0; col_idx < map_children.size(); col_idx++) {
			auto &struct_children = StructValue::GetChildren(map_children[col_idx]);
			auto &col_name = StringValue::Get(struct_children[0]);
			auto &col_stats = MapValue::GetChildren(struct_children[1]);
			auto column_names = ParseQuotedList(col_name, '.');
			auto stats = ParseColumnStats(col_stats);

			// The copy reports stats under the names it was given, which on a column-mapped table are the
			// physical ones -- and that is also how the log wants them keyed, so they pass through untouched.
			// Constraints and messages resolve on the logical name, which would otherwise miss silently and
			// stop enforcing the constraint.
			auto column = FindWrittenColumn(global_state, column_names[0]);
			if (!column) {
				throw InternalException("Column %s not found in table %s", StringUtil::Join(column_names, "."),
				                        global_state.table_name);
			}
			auto coltype = global_state.column_mapped ? WrittenType(*column) : column->type;
			auto logical_name = column->name.GetIdentifierName();

			if (stats.has_null_count && stats.null_count > 0) {
				auto constraint = global_state.not_null_constraints.find(logical_name);
				if (constraint != global_state.not_null_constraints.end()) {
					// We may have a not null constraint for this col, it's not nested so it
					if (column_names.size() == 1) {
						throw ConstraintException("NOT NULL constraint failed: %s.%s", global_state.table_name,
						                          logical_name);
					}

					// Check paths: constraints name the logical path, stats the written one
					for (auto &constr : constraint->second) {
						auto logical_path = ParseQuotedList(constr.path, '.');
						auto written_path =
						    global_state.column_mapped ? WrittenPath(*column, logical_path) : logical_path;
						if (column_names == written_path) {
							throw ConstraintException("NOT NULL constraint failed: %s.%s", global_state.table_name,
							                          StringUtil::Join(logical_path, "."));
						}
					}
				}
			}

			// Skip types whose stats we don't yet support
			if (!StatsPathIsRecordable(coltype, column_names)) {
				continue;
			}

			stats.root_type = coltype;

			// Push the columns stats into the datafile
			data_file.column_stats.push_back({std::move(column_names), std::move(stats)});
		}

		// extract the partition info
		auto partition_info = chunk.GetValue(5, r);
		if (!partition_info.IsNull()) {
			auto &partition_children = MapValue::GetChildren(partition_info);
			for (idx_t col_idx = 0; col_idx < partition_children.size(); col_idx++) {
				auto &struct_children = StructValue::GetChildren(partition_children[col_idx]);

				DeltaPartition file_partition_info;
				file_partition_info.partition_column = StringValue::Get(struct_children[0]);
				// The kernel reads a null map value as a null partition and "" as the empty string. The
				// protocol's "an empty string for any type translates to a null partition value" cannot
				// hold for STRING columns, where "" is itself a legal value.
				if (!struct_children[1].IsNull()) {
					file_partition_info.partition_value = StringValue::Get(struct_children[1]);
					auto column = FindWrittenColumn(global_state, file_partition_info.partition_column);
					if (!column) {
						throw InternalException("Partition column %s not found in table %s",
						                        file_partition_info.partition_column, global_state.table_name);
					}
					if (column->type.id() == LogicalTypeId::TIMESTAMP_TZ) {
						file_partition_info.partition_value = DeltaTimestampPartitionValue(
						    *file_partition_info.partition_value, column->name.GetIdentifierName());
					} else if (column->type.id() == LogicalTypeId::DATE ||
					           column->type.id() == LogicalTypeId::TIMESTAMP) {
						ThrowIfNaiveTemporalPartitionValueOutOfRange(column->type, *file_partition_info.partition_value,
						                                             column->name.GetIdentifierName());
					}
				}
				data_file.partition_values.push_back(std::move(file_partition_info));
			}
		}

		global_state.written_files.push_back(std::move(data_file));
	}
}

SinkResultType DeltaInsert::Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const {
	auto &global_state = input.global_state.Cast<DeltaInsertGlobalState>();

	// The PhysicalCopyToFile reports one row per file written, so a partitioned write arrives as several.
	AddWrittenFiles(global_state, chunk);

	return SinkResultType::NEED_MORE_INPUT;
}

//===--------------------------------------------------------------------===//
// GetDataInternal
//===--------------------------------------------------------------------===//
SourceResultType DeltaInsert::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
                                              OperatorSourceInput &input) const {
	auto &global_state = sink_state->Cast<DeltaInsertGlobalState>();
	auto value = Value::BIGINT(global_state.insert_count);
	chunk.SetCardinality(1);
	chunk.SetValue(0, 0, value);
	return SourceResultType::FINISHED;
}
//===--------------------------------------------------------------------===//
// Finalize
//===--------------------------------------------------------------------===//
SinkFinalizeType DeltaInsert::Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
                                       OperatorSinkFinalizeInput &input) const {
	auto &global_state = input.global_state.Cast<DeltaInsertGlobalState>();

	if (create_state) {
		// Version 0 commits here, at the end of the statement, with every file the copy wrote: the table appears with
		// its rows or not at all
		auto &state = *create_state;
		auto &fs = FileSystem::GetFileSystem(context);
		for (auto &file : global_state.written_files) {
			auto handle = fs.OpenFile(file.file_name, FileOpenFlags::FILE_FLAGS_READ);
			file.last_modified_time = handle->file_system.GetLastModifiedTime(*handle);
		}
		state.transaction->AddFiles(context, global_state.written_files);
		state.commit_attempted = true;
		try {
			state.transaction->Commit(context);
		} catch (std::exception &ex) {
			// Another writer created a table at the path between the plan's check and this commit. The probe must
			// not replace the commit's error, so it fails quietly.
			ErrorData commit_error(ex);
			bool taken = false;
			try {
				taken = DeltaTableExistsAt(context, state.path);
			} catch (...) {
			}
			if (taken) {
				throw CatalogException("%s creates a new Delta table, but '%s' already holds one, created while this "
				                       "statement ran: choose another path (%s)",
				                       state.statement, state.path, commit_error.RawMessage());
			}
			commit_error.Throw();
		}
		state.committed = true;
		return SinkFinalizeType::READY;
	}

	auto &transaction = DeltaTransaction::Get(context, table->catalog);
	vector<string> filenames;
	transaction.Append(context, global_state.written_files);

	return SinkFinalizeType::READY;
}

//===--------------------------------------------------------------------===//
// GetData
//===--------------------------------------------------------------------===//

//===--------------------------------------------------------------------===//
// Helpers
//===--------------------------------------------------------------------===//
string DeltaInsert::GetName() const {
	return table ? "DELTA_INSERT" : "DELTA_CREATE_TABLE_AS";
}

InsertionOrderPreservingMap<string> DeltaInsert::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	if (table) {
		result["Table Name"] = table->name.GetIdentifierName();
	} else {
		result["Table Path"] = create_state->path;
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Plan
//===--------------------------------------------------------------------===//
static optional_ptr<CopyFunctionCatalogEntry> TryGetCopyFunction(DatabaseInstance &db, const string &name) {
	D_ASSERT(!name.empty());
	auto &system_catalog = Catalog::GetSystemCatalog(db);
	auto data = CatalogTransaction::GetSystemTransaction(db);
	auto &schema = system_catalog.GetSchema(data, Identifier::DefaultSchema());
	return schema.GetEntry(data, CatalogType::COPY_FUNCTION_ENTRY, Identifier(name))->Cast<CopyFunctionCatalogEntry>();
}

namespace {

struct DeltaStringWidthCheckData : public FunctionData {
	DeltaStringWidthCheckData(string column_name_p, string declared_type_p, idx_t max_length_p)
	    : column_name(std::move(column_name_p)), declared_type(std::move(declared_type_p)), max_length(max_length_p) {
	}

	string column_name;
	string declared_type;
	idx_t max_length;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<DeltaStringWidthCheckData>(column_name, declared_type, max_length);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<DeltaStringWidthCheckData>();
		return column_name == other.column_name && declared_type == other.declared_type &&
		       max_length == other.max_length;
	}
};

//! Reject rather than truncate: Spark re-checks the width on every rewrite, so a truncating write would trade silent
//! data loss for a table the reference writer later refuses.
void DeltaStringWidthCheck(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &info = state.expr.Cast<BoundFunctionExpression>().BindInfo()->Cast<DeltaStringWidthCheckData>();

	UnifiedVectorFormat input;
	args.data[0].ToUnifiedFormat(input);
	auto strings = UnifiedVectorFormat::GetData<string_t>(input);
	for (idx_t i = 0; i < args.size(); i++) {
		auto idx = input.sel->get_index(i);
		if (!input.validity.RowIsValid(idx)) {
			continue;
		}
		// Codepoints, matching both Spark's char/varchar length and DuckDB's length()
		auto length = Length<string_t, idx_t>(strings[idx]);
		if (length > info.max_length) {
			throw InvalidInputException("Delta column \"%s\" is declared as %s, but the value being written is %llu "
			                            "characters long. Delta records this width as __CHAR_VARCHAR_TYPE_STRING "
			                            "field metadata; writing a longer value produces a table that Spark rejects.",
			                            info.column_name, info.declared_type, length);
		}
	}
	result.Reference(args.data[0]);
}

//! Deliberately not registered in the catalog: it exists only inside a physical plan built here, so there is no name
//! to resolve and no user-facing function to misuse. Registering it would add surface, not safety.
ScalarFunction GetStringWidthCheckFunction() {
	ScalarFunction function("delta_check_string_width", {LogicalType::VARCHAR}, LogicalType::VARCHAR,
	                        DeltaStringWidthCheck);
	function.SetFallible();
	return function;
}

//! `part-` and 16 hex digits of a hash over the partition values, so each partition keeps one directory across writes,
//! as a hive directory would, without the column's physical name in it. ToSQLString keeps NULL and the string 'NULL'
//! apart.
static void DeltaPartitionDirectory(DataChunk &args, ExpressionState &state, Vector &result) {
	for (idx_t row = 0; row < args.size(); row++) {
		MD5Context md5;
		for (idx_t col = 0; col < args.ColumnCount(); col++) {
			md5.Add("\x1f");
			md5.Add(args.GetValue(col, row).ToSQLString());
		}
		result.SetValue(row, Value("part-" + md5.FinishHex().substr(0, 16)));
	}
}

//! Not registered in the catalog, for the same reason as GetStringWidthCheckFunction
static ScalarFunction GetPartitionDirectoryFunction(const vector<LogicalType> &partition_types) {
	return ScalarFunction("delta_partition_directory", partition_types, LogicalType::VARCHAR, DeltaPartitionDirectory);
}

} // namespace

//! Adapts the insert child plan to what the parquet copy expects. Any further per-column rewrite on the write path
//! belongs here, between the child and the copy: the sink only ever sees the copy's written-file summary, never data.
static PhysicalOperator &PlanInsertProjection(ClientContext &context, PhysicalPlanGenerator &planner,
                                              PhysicalOperator &child, const ColumnList &columns,
                                              const vector<DeltaStringWidthBound> &width_bounds,
                                              const vector<LogicalType> &written_types) {
	auto types = child.GetTypes();
	if (width_bounds.empty() && types == written_types) {
		return child;
	}

	if (types.size() != columns.PhysicalColumnCount()) {
		// The binder resolves the child into table order and width, so this should not fire; refuse the write rather
		// than rewrite columns we cannot line up.
		throw BinderException("Cannot write to Delta table: the insert produces %llu columns but the table has %llu",
		                      types.size(), columns.PhysicalColumnCount());
	}

	vector<unique_ptr<Expression>> expressions;
	for (idx_t i = 0; i < types.size(); i++) {
		expressions.push_back(make_uniq<BoundReferenceExpression>(types[i], i));
	}

	for (const auto &width_bound : width_bounds) {
		auto &column = columns.GetColumn(PhysicalIndex(width_bound.column_index));
		if (!width_bound.max_length.IsValid()) {
			auto declared =
			    width_bound.declared_type.empty()
			        ? "has a nested field declaring a CHAR/VARCHAR width"
			        : StringUtil::Format("declares the width %s on a nested field", width_bound.declared_type);
			throw NotImplementedException("Delta column \"%s\" %s, which duckdb-delta cannot enforce on write yet. "
			                              "Refusing the write rather than committing values Spark would reject.",
			                              column.Name().GetIdentifierName(), declared);
		}

		vector<unique_ptr<Expression>> check_children;
		check_children.push_back(std::move(expressions[width_bound.column_index]));
		expressions[width_bound.column_index] = make_uniq<BoundFunctionExpression>(
		    BoundScalarFunction(GetStringWidthCheckFunction()), std::move(check_children),
		    make_uniq<DeltaStringWidthCheckData>(column.Name().GetIdentifierName(), width_bound.declared_type,
		                                         width_bound.max_length.GetIndex()));
	}

	for (idx_t i = 0; i < types.size(); i++) {
		if (types[i] == written_types[i]) {
			continue;
		}
		auto unnamed = BoundCastExpression::AddCastToType(context, std::move(expressions[i]), UnnamedType(types[i]));
		expressions[i] = BoundCastExpression::AddCastToType(context, std::move(unnamed), written_types[i]);
	}

	auto &projection =
	    planner.Make<PhysicalProjection>(written_types, std::move(expressions), child.estimated_cardinality);
	projection.children.push_back(child);
	return projection;
}

//! DuckDB's parquet writer stores INTERVAL as a 12-byte FIXED_LEN_BYTE_ARRAY, which Spark cannot read; Spark stores a
//! year-month value as INT32 months and a day-time value as INT64 micros. Until the insert writes those, refuse it.
static void ThrowIfIntervalIsWritten(const ColumnList &columns) {
	for (auto &column : columns.Physical()) {
		if (TypeVisitor::Contains(column.Type(), LogicalTypeId::INTERVAL)) {
			throw NotImplementedException("Delta INSERT does not support column \"%s\" of type %s yet: writing Delta "
			                              "intervals is not implemented",
			                              column.Name().GetIdentifierName(), column.Type().ToString());
		}
	}
}

//! The parquet writer reads a struct field named FIELD_ID_KEY in `field_ids` as its parent's id, matching
//! case-insensitively, so a field written under that name would lose its id and give the parent the wrong one. Renaming
//! it, or writing it without an id, would contradict the log, so the write is refused.
static void ThrowIfFieldIdKeyIsWritten(const DeltaMultiFileColumnDefinition &col) {
	for (auto &child : col.children) {
		if (col.type.id() == LogicalTypeId::STRUCT && StringUtil::CIEquals(WrittenName(child), FIELD_ID_KEY)) {
			throw NotImplementedException("Delta column \"%s\" has a field written as \"%s\", a name DuckDB's parquet "
			                              "writer reserves for field ids; writing to this table is not supported",
			                              col.name.GetIdentifierName(), WrittenName(child));
		}
		ThrowIfFieldIdKeyIsWritten(child);
	}
}

//! The cast to the written type pairs struct fields by position, so the catalog and the scan schema must list them in
//! the same order; top-level columns are paired by name instead
static void ThrowIfStructFieldsDiffer(const LogicalType &catalog_type, const DeltaMultiFileColumnDefinition &col) {
	switch (catalog_type.id()) {
	case LogicalTypeId::STRUCT: {
		auto &fields = StructType::GetChildTypes(catalog_type);
		bool same = fields.size() == col.children.size();
		for (idx_t i = 0; same && i < fields.size(); i++) {
			same = fields[i].first.GetIdentifierName() == col.children[i].name.GetIdentifierName();
		}
		if (!same) {
			throw InternalException("Delta column \"%s\" has the fields %s in the catalog but not in the scan schema",
			                        col.name.GetIdentifierName(), catalog_type.ToString());
		}
		for (idx_t i = 0; i < fields.size(); i++) {
			ThrowIfStructFieldsDiffer(fields[i].second, col.children[i]);
		}
		break;
	}
	case LogicalTypeId::LIST:
		ThrowIfStructFieldsDiffer(ListType::GetChildType(catalog_type), col.children[0]);
		break;
	case LogicalTypeId::MAP:
		ThrowIfStructFieldsDiffer(MapType::KeyType(catalog_type), col.children[0]);
		ThrowIfStructFieldsDiffer(MapType::ValueType(catalog_type), col.children[1]);
		break;
	default:
		break;
	}
}

//! Rewrites the parquet column names and struct fields to their physical names and attaches the field ids, for a
//! table that uses column mapping. `schema` is the table's columns as the write must name them.
static void ApplyColumnMappingToWriteSchema(const vector<DeltaMultiFileColumnDefinition> &schema,
                                            const string &table_name, CopyInfo &info, vector<string> &names,
                                            vector<LogicalType> &types) {
	unordered_map<string, const_reference<DeltaMultiFileColumnDefinition>> by_logical_name;
	bool mapped = false;
	for (auto &col : schema) {
		by_logical_name.emplace(col.name.GetIdentifierName(), col);
		mapped |= col.IsColumnMapped();
	}
	if (!mapped) {
		return;
	}

	child_list_t<Value> field_ids;
	for (idx_t i = 0; i < names.size(); i++) {
		// Paired by name rather than by position: the two schemas are visited separately -- this one from the
		// scan, `names` from the catalog entry's bind -- and pairing them positionally would silently write a
		// column under its neighbour's identity if they ever diverged.
		auto entry = by_logical_name.find(names[i]);
		if (entry == by_logical_name.end()) {
			throw InternalException("Delta column \"%s\" is missing from the write schema of table %s", names[i],
			                        table_name);
		}
		auto &col = entry->second.get();
		ThrowIfStructFieldsDiffer(types[i], col);
		ThrowIfFieldIdKeyIsWritten(col);
		names[i] = WrittenName(col);
		types[i] = WrittenType(col);
		auto tree = FieldIdTree(col);
		if (tree) {
			// Keyed by whatever this column is actually written as, so the two cannot drift
			field_ids.emplace_back(names[i], std::move(*tree));
		}
	}

	if (!field_ids.empty()) {
		info.options["field_ids"] = {Value::STRUCT(std::move(field_ids))};
	}
}

namespace {

//! Where and how a write lays out the table's files, from a snapshot (INSERT) or a create transaction (CTAS, COPY)
struct DeltaWriteTarget {
	//! Where the copy writes, normalized
	string path;
	string table_name;
	//! The table's columns as the write must name them: physical names and field ids when column mapped
	vector<DeltaMultiFileColumnDefinition> write_columns;
	bool column_mapped = false;
	//! Indexes of the partition columns among the table's columns
	vector<idx_t> partition_columns;
	//! Whether the data files carry the partition columns too
	bool write_partition_columns = true;
	//! Name partition directories `part-<hash>` rather than `<column>=<value>`: a column-mapped table
	bool hash_partition_directories = false;
	vector<DeltaStringWidthBound> width_bounds;
	bool variant_shredding = false;
	//! Goes into every file name; random when empty
	string write_uuid;
};

} // namespace

//! Plans the parquet copy of `child` into the files of a Delta table; the operator above it records them in the log
static PhysicalOperator &PlanDeltaCopy(ClientContext &context, PhysicalPlanGenerator &planner, PhysicalOperator &child,
                                       const ColumnList &columns, const DeltaWriteTarget &target,
                                       idx_t estimated_cardinality) {
	// Create Copy Info
	auto info = make_uniq<CopyInfo>();
	info->file_path = target.path;
	info->format = "parquet";
	info->is_from = false;

	// Get Parquet Copy function
	auto copy_fun = TryGetCopyFunction(*context.db, "parquet");
	if (!copy_fun) {
		throw MissingExtensionException("Did not find parquet copy function required to write to delta table");
	}

	auto names_to_write = columns.GetColumnNames();
	auto types_to_write = columns.GetColumnTypes();

	if (target.column_mapped) {
		ApplyColumnMappingToWriteSchema(target.write_columns, target.table_name, *info, names_to_write, types_to_write);
	}

	// Delta allows shredded VARIANT files only when delta.enableVariantShredding is true; otherwise write unshredded.
	// A shredding type of 'NULL' tells the parquet writer to leave the column unshredded.
	if (!target.variant_shredding) {
		child_list_t<Value> shredding;
		for (idx_t i = 0; i < types_to_write.size(); i++) {
			if (types_to_write[i].id() == LogicalTypeId::VARIANT) {
				shredding.emplace_back(names_to_write[i], Value("NULL"));
			}
		}
		if (!shredding.empty()) {
			info->options["shredding"] = {Value::STRUCT(std::move(shredding))};
		}
	}

	CopyFunctionBindInput bind_input(*info);

	// The copy function sees only the columns that reach the files
	auto bound_names = LogicalCopyToFile::GetNamesWithoutPartitions(
	    StringsToIdentifiers(names_to_write), target.partition_columns, target.write_partition_columns);
	auto bound_types = LogicalCopyToFile::GetTypesWithoutPartitions(types_to_write, target.partition_columns,
	                                                                target.write_partition_columns);
	auto function_data = copy_fun->function.copy_to_bind(context, bind_input, bound_names, bound_types);

	auto &physical_copy = planner.Make<PhysicalCopyToFile>(
	    GetCopyFunctionReturnLogicalTypes(CopyFunctionReturnType::WRITTEN_FILE_STATISTICS), copy_fun->function,
	    std::move(function_data), estimated_cardinality);
	auto &physical_copy_ref = physical_copy.Cast<PhysicalCopyToFile>();

	auto current_write_uuid =
	    target.write_uuid.empty() ? UUID::ToString(UUID::GenerateRandomUUID()) : target.write_uuid;

	physical_copy_ref.use_tmp_file = false;
	if (!target.partition_columns.empty()) {
		physical_copy_ref.filename_pattern.SetFilenamePattern("duckdb_" + current_write_uuid + "_{i}");
		physical_copy_ref.file_path = target.path;
		physical_copy_ref.partition_output = true;
		physical_copy_ref.partition_columns = target.partition_columns;
		physical_copy_ref.write_empty_file = true;
		// Hive directories would carry the physical names, long and meaningless to a reader of the path. The log holds
		// the partition values either way, so the directory name is ours to choose.
		if (target.hash_partition_directories) {
			vector<LogicalType> partition_types;
			vector<unique_ptr<Expression>> partition_refs;
			for (idx_t i = 0; i < target.partition_columns.size(); i++) {
				auto &type = types_to_write[target.partition_columns[i]];
				partition_types.push_back(type);
				partition_refs.push_back(make_uniq<BoundReferenceExpression>(type, i));
			}
			physical_copy_ref.partition_path_expression =
			    make_uniq<BoundFunctionExpression>(BoundScalarFunction(GetPartitionDirectoryFunction(partition_types)),
			                                       std::move(partition_refs), nullptr);
		}
	} else {
		physical_copy_ref.file_path =
		    Path::FromString(target.path).Join("duckdb-" + current_write_uuid + ".parquet").ToString();
		physical_copy_ref.partition_output = false;
		physical_copy_ref.write_empty_file = false;
	}

	physical_copy_ref.file_extension = "parquet";
	physical_copy_ref.overwrite_mode = CopyOverwriteMode::COPY_OVERWRITE_OR_IGNORE;
	physical_copy_ref.per_thread_output = false;
	physical_copy_ref.return_type = CopyFunctionReturnType::WRITTEN_FILE_STATISTICS;
	physical_copy_ref.write_partition_columns = target.write_partition_columns;
	physical_copy_ref.children.push_back(
	    PlanInsertProjection(context, planner, child, columns, target.width_bounds, types_to_write));
	physical_copy_ref.names = StringsToIdentifiers(names_to_write);
	physical_copy_ref.expected_types = types_to_write;
	physical_copy_ref.hive_file_pattern = !physical_copy_ref.partition_path_expression;
	return physical_copy;
}

PhysicalOperator &DeltaCatalog::PlanInsert(ClientContext &context, PhysicalPlanGenerator &planner, LogicalInsert &op,
                                           optional_ptr<PhysicalOperator> plan) {
	if (op.return_chunk) {
		throw BinderException("RETURNING clause not yet supported for insertion into Delta table");
	}
	if (op.on_conflict_info.action_type != OnConflictAction::THROW) {
		throw BinderException("ON CONFLICT clause not yet supported for insertion into Delta table");
	}
	// A pinned attach hands out the schema's entry, not one the transaction owns, so the write would have no table
	// entry to commit to. VERSION and TIMESTAMP attaches are read-only and refused at the append instead.
	if (UseCachedSnapshot() && access_mode != AccessMode::READ_ONLY) {
		throw NotImplementedException("INSERT into a Delta table attached with PIN_SNAPSHOT is not supported: "
		                              "attach it without PIN_SNAPSHOT to write to it");
	}

	// Lookup table here:
	optional_ptr<DeltaTableEntry> table_entry;
	if (child_catalog_mode) {
		// In child catalog mode, the LogicalInsert will not actually contain the table entry, so we need to look it up
		// here
		CatalogEntryRetriever retriever(context);
		EntryLookupInfo lookup_info(CatalogType::TABLE_ENTRY, Identifier(default_table));
		auto default_table_entry =
		    LookupEntry(retriever, default_schema, lookup_info, OnEntryNotFound::THROW_EXCEPTION);
		table_entry = default_table_entry.entry->Cast<DeltaTableEntry>();
	} else {
		table_entry = op.table.Cast<DeltaTableEntry>();
	}

	// The table entry carries no DEFAULT, so the binder fills an omitted column with NULL instead of the table's
	// default. Refused per table, not per statement, like the kernel's refusal of `generatedColumns`.
	if (table_entry->snapshot->AllowsColumnDefaults()) {
		throw NotImplementedException("Delta table \"%s\" uses the 'allowColumnDefaults' writer feature (column "
		                              "DEFAULT values), which duckdb-delta cannot write yet. Refusing the write "
		                              "rather than committing NULL where the table's default belongs.",
		                              table_entry->name.GetIdentifierName());
	}

	auto &columns = table_entry->GetColumns();
	ThrowIfVariantIsNested(columns, "Delta INSERT");
	ThrowIfIntervalIsWritten(columns);

	DeltaWriteTarget target;
	target.path = Path::Normalize(table_entry->snapshot->GetPath());
	target.table_name = table_entry->name.GetIdentifierName();

	auto partitions = table_entry->snapshot->GetPartitionColumns();
	if (!partitions.empty()) {
		auto column_names = columns.GetColumnNames();
		for (int64_t i = 0; i < partitions.size(); i++) {
			for (int64_t j = 0; j < column_names.size(); j++) {
				if (column_names[j] == partitions[i]) {
					// Reading such a table stays as it is; only writing new partition values is refused
					ThrowIfPartitionTypeUnwritable(
					    column_names[j], columns.GetColumn(LogicalIndex(NumericCast<idx_t>(j))).Type(), "Delta INSERT");
					target.partition_columns.push_back(j);
					break;
				}
			}
		}
	}

	// Without the protocol feature, readers ignore the mapping annotations, so the file must not use them either.
	// The snapshot schema is the one the sink resolves its stats against too -- one source of truth for physical
	// names at both ends of the write. The kernel's write context is the more direct answer but is not usable
	// here: for a partitioned table it takes the partition values, which are not known until the copy runs.
	if (table_entry->snapshot->UsesColumnMapping()) {
		target.write_columns = table_entry->snapshot->GetLazyLoadedGlobalColumns();
		target.column_mapped = AnyColumnMapped(target.write_columns);
		target.hash_partition_directories = true;
	}
	target.width_bounds = table_entry->snapshot->GetStringWidthBounds();
	target.variant_shredding = table_entry->snapshot->VariantShreddingEnabled();

	auto &physical_copy = PlanDeltaCopy(context, planner, *plan, columns, target, op.estimated_cardinality);

	auto &insert = planner.Make<DeltaInsert>(op, *table_entry, op.column_index_map);

	// Note: this is quite hacky, in the current setup we are expecting the op.table entry to be the entry in the parent
	//       catalog. We pass through the pointer to this table entry because we need this on commit.
	if (parent_commit) {
		auto &delta_transaction = Transaction::Get(context, table_entry->catalog).Cast<DeltaTransaction>();
		delta_transaction.SetParentTableEntry(op.table);
	}

	insert.children.push_back(physical_copy);
	return insert;
}

PhysicalOperator &DeltaInsert::PlanCreateTableAs(ClientContext &context, PhysicalPlanGenerator &planner,
                                                 PhysicalOperator &child, DeltaCreateTableRequest request,
                                                 const string &statement, idx_t estimated_cardinality,
                                                 const DeltaCreateTableTransaction::CommitterFactory &committer) {
	// The callers refused the columns already (ThrowIfDeltaCannotCreateThenWrite); nothing exists on disk yet
	if (DeltaTableExistsAt(context, request.path)) {
		throw CatalogException("%s creates a new Delta table, but '%s' already holds one: choose another path",
		                       statement, request.path);
	}
	auto child_types = child.GetTypes();
	auto column_types = request.columns.GetColumnTypes();
	if (child_types != column_types) {
		throw InternalException("%s: the query's types differ from the new table's columns", statement);
	}

	auto state = make_shared_ptr<DeltaCreateTableAsState>(request.path, statement);
	// From here on, the end of the query undoes what the statement did, unless it committed
	DeltaCreateTableAsCleanup::Register(context, state);
	state->created_directory = EnsureTableDirectory(context, request.path);
	request.data_change = true;
	state->transaction = make_uniq<DeltaCreateTableTransaction>(context, request, committer);

	DeltaWriteTarget target;
	target.path = Path::Normalize(request.path);
	target.table_name = request.path;
	target.write_uuid = state->write_uuid;
	state->write_columns = state->transaction->GetWriteColumns(context);
	target.write_columns = state->write_columns;
	target.column_mapped = AnyColumnMapped(target.write_columns);
	target.hash_partition_directories = target.column_mapped;
	auto column_names = request.columns.GetColumnNames();
	for (auto &partition_column : request.partition_columns) {
		auto entry = std::find(column_names.begin(), column_names.end(), partition_column);
		if (entry == column_names.end()) {
			throw InternalException("%s: partition column '%s' is not a column of the new table", statement,
			                        partition_column);
		}
		target.partition_columns.push_back(NumericCast<idx_t>(entry - column_names.begin()));
	}
	// On a mapped table the files hold the partition columns only where the table's features require it, as kernel's
	// physical write schema says; otherwise kernel gives a partition column no field id, and the files leave it out,
	// as Spark writes them; readers take its values from the log
	target.write_partition_columns = !target.column_mapped || state->transaction->PartitionColumnsMaterialized();

	auto &physical_copy = PlanDeltaCopy(context, planner, child, request.columns, target, estimated_cardinality);
	auto &insert = planner.Make<DeltaInsert>(vector<LogicalType> {LogicalType::BIGINT}, estimated_cardinality, state);
	insert.children.push_back(physical_copy);
	return insert;
}

} // namespace duckdb
