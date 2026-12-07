#include "delta_functions.hpp"
#include "functions/delta_scan/delta_scan.hpp"
#include "functions/delta_scan/delta_multi_file_list.hpp"
#include "functions/delta_scan/delta_multi_file_reader.hpp"

#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/common/multi_file/multi_file_states.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/function/partition_stats.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/parser/expression/function_expression.hpp"

namespace duckdb {

DeltaFilterPushdownMode DeltaEnumUtils::FromString(const string &str) {
	auto str_to_lower = StringUtil::Lower(str);
	if (str_to_lower == "none") {
		return DeltaFilterPushdownMode::NONE;
	}
	if (str_to_lower == "all") {
		return DeltaFilterPushdownMode::ALL;
	}
	if (str_to_lower == "constant_only") {
		return DeltaFilterPushdownMode::CONSTANT_ONLY;
	}
	if (str_to_lower == "dynamic_only") {
		return DeltaFilterPushdownMode::DYNAMIC_ONLY;
	}
	throw InvalidInputException("Unknown Filter pushdown mode: %s", str);
}

string DeltaEnumUtils::ToString(const DeltaFilterPushdownMode &mode) {
	switch (mode) {
	case DeltaFilterPushdownMode::NONE:
		return "none";
	case DeltaFilterPushdownMode::ALL:
		return "all";
	case DeltaFilterPushdownMode::DYNAMIC_ONLY:
		return "dynamic_only";
	case DeltaFilterPushdownMode::CONSTANT_ONLY:
		return "constant_only";
	default:
		throw InvalidInputException("Unknown delta pushdown mode: %s", mode);
	}
}

static InsertionOrderPreservingMap<string> DeltaFunctionToString(TableFunctionToStringInput &input) {
	InsertionOrderPreservingMap<string> result;

	if (input.table_function.function_info) {
		auto &table_info = input.table_function.function_info->Cast<DeltaFunctionInfo>();
		result["Table"] = table_info.table_name;
	}

	return result;
}

virtual_column_map_t DeltaVirtualColumns(ClientContext &, optional_ptr<FunctionData> bind_data_p) {
	virtual_column_map_t result;
	result.insert(
	    make_pair(MultiFileReader::COLUMN_IDENTIFIER_FILENAME, TableColumn("filename", LogicalType::VARCHAR)));
	result.insert(make_pair(MultiFileReader::COLUMN_IDENTIFIER_FILE_ROW_NUMBER,
	                        TableColumn("file_row_number", LogicalType::BIGINT)));
	result.insert(make_pair(COLUMN_IDENTIFIER_ROW_ID, TableColumn("rowid", LogicalType::BIGINT)));
	result.insert(make_pair(COLUMN_IDENTIFIER_EMPTY, TableColumn("", LogicalType::BOOLEAN)));

	result.insert(make_pair(DeltaMultiFileReader::DELTA_FILE_NUMBER_COLUMN_ID,
	                        TableColumn("delta_file_number", LogicalType::UBIGINT)));

	auto &bind_data = bind_data_p->Cast<MultiFileBindData>();
	bind_data.virtual_columns = result;
	return result;
}

static void DeltaScanSerialize(Serializer &serializer, const optional_ptr<FunctionData> bind_data,
                               const BoundTableFunction &function) {
	throw NotImplementedException("DeltaScan serialization not implemented");
}

static unique_ptr<FunctionData> DeltaScanDeserialize(Deserializer &deserializer, BoundTableFunction &function) {
	throw NotImplementedException("DeltaScan deserialization not implemented");
}

// An extracted field is converted to its table type inside the parquet reader, out of reach of the rewrite that reads
// a naive (e.g. INT96) timestamp as UTC, and of the extension's casts that read a Delta interval's INT32 months or
// INT64 micros (a filter on `s.gap` then fails or compares the raw number). So a column with a timestamptz or a
// Delta interval anywhere in it is read whole.
static bool DeltaScanSupportsPushdownExtract(const FunctionData &bind_data_p, const LogicalIndex &col_idx) {
	auto &bind_data = bind_data_p.Cast<MultiFileBindData>();
	auto &type = bind_data.columns[col_idx.index].type;
	if (!StructType::IsStruct(type) && type.id() != LogicalTypeId::VARIANT) {
		return false;
	}
	return !TypeVisitor::Contains(type, LogicalTypeId::TIMESTAMP_TZ) &&
	       !TypeVisitor::Contains(type, LogicalTypeId::INTERVAL);
}

// Replaces the hook of the parquet scan: the row counts in Parquet footers do not account for deletion vectors
static vector<PartitionStatistics> DeltaScanGetPartitionStats(ClientContext &context, GetPartitionStatsInput &input) {
	auto &bind_data = input.bind_data->Cast<MultiFileBindData>();
	vector<PartitionStatistics> result;
	bind_data.file_list->Cast<DeltaMultiFileList>().TryGetPartitionStats(result);
	return result;
}

TableFunctionSet DeltaFunctions::GetDeltaScanFunction(ExtensionLoader &loader) {
	// Parquet extension needs to be loaded for this to make sense
	auto &instance = loader.GetDatabaseInstance();
	ExtensionHelper::AutoLoadExtension(instance, "parquet");

	// The delta_scan function is constructed by grabbing the parquet scan from the Catalog, then injecting the
	// DeltaMultiFileReader into it to create a Delta-based multi file read
	auto &parquet_scan = loader.GetTableFunction("parquet_scan");
	auto parquet_scan_copy = parquet_scan.functions;

	parquet_scan_copy.ApplyToFunctions([](TableFunction &function) {
		// Register the MultiFileReader as the driver for reads
		function.get_multi_file_reader = DeltaMultiFileReader::CreateInstance;

		// Unset all of these: they are either broken, very inefficient.
		// TODO: implement/fix these
		function.serialize = DeltaScanSerialize;
		function.deserialize = DeltaScanDeserialize;
		function.statistics = nullptr;
		function.table_scan_progress = nullptr;
		function.get_bind_info = nullptr;
		function.get_virtual_columns = DeltaVirtualColumns;
		function.supports_pushdown_extract = DeltaScanSupportsPushdownExtract;
		function.get_partition_stats = DeltaScanGetPartitionStats;
		function.late_materialization = false;

		function.to_string = DeltaFunctionToString;

		// Schema param is just confusing here, so the options are rebuilt without it
		auto &signature = function.GetSignature();
		signature.ExtendTypedKwargs([](TypedKwargs &options) {
			TypedKwargs without_schema;
			for (auto &option : options.GetOptions()) {
				if (option.name == "schema") {
					continue;
				}
				without_schema.Add(option.name, option.type);
				for (auto &alias : option.aliases) {
					without_schema.Alias(alias);
				}
			}
			options = std::move(without_schema);
		});

		signature.ExtendTypedKwargs([&](TypedKwargs &options) {
			options.Add("pushdown_partition_info", LogicalType::BOOLEAN)
			    .Add("pushdown_filters", LogicalType::VARCHAR)
			    .Add("version", LogicalType::UBIGINT)
			    .Add("timestamp", LogicalType::TIMESTAMP_TZ)
			    .Add("log_tail", KernelUtils::GetLogPathType())
			    .Add("max_catalog_version", LogicalType::BIGINT);
		});

		function.SetName("delta_scan");
	});

	parquet_scan_copy.SetName("delta_scan");
	return parquet_scan_copy;
}

} // namespace duckdb
