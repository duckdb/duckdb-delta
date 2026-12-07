//===----------------------------------------------------------------------===//
//                         DuckDB
//
// functions/delta_scan/delta_multi_file_list.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "delta_time_travel.hpp"

#include "delta_functions.hpp"
#include "delta_utils.hpp"
#include "functions/delta_scan/delta_multi_file_list.hpp"

#include "duckdb/common/multi_file/multi_file_reader.hpp"
#include "duckdb/common/multi_file/multi_file_data.hpp"
#include "duckdb/common/multi_file/multi_file_list.hpp"
#include "duckdb/function/partition_stats.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"

namespace duckdb {

//! Builds a kernel engine for a table path, applying the DuckDB secret matching that path. Callable
//! before any snapshot exists, which is what the CREATE TABLE path needs.
KernelExternEngine CreateDeltaEngine(ClientContext &context, const string &path);

struct DeltaFileMetaData {
	DeltaFileMetaData() {};

	// No copying pls
	DeltaFileMetaData(const DeltaFileMetaData &) = delete;
	DeltaFileMetaData &operator=(const DeltaFileMetaData &) = delete;

	~DeltaFileMetaData() {
		if (selection_vector.ptr) {
			ffi::free_bool_slice(selection_vector);
		}
	}

	idx_t delta_snapshot_version = DConstants::INVALID_INDEX;
	idx_t file_number = DConstants::INVALID_INDEX;
	idx_t cardinality = DConstants::INVALID_INDEX;
	ffi::KernelBoolSlice selection_vector = {nullptr, 0};

	identifier_map_t<Value> partition_map;

	//! The number of rows the deletion vector deletes: true keeps a row, false deletes it
	idx_t DeletedRowCount() const {
		idx_t deleted_rows = 0;
		for (idx_t i = 0; i < selection_vector.len; i++) {
			deleted_rows += !selection_vector.ptr[i];
		}
		return deleted_rows;
	}

	unique_ptr<vector<unique_ptr<ParsedExpression>>> transform_expression;
};

struct DeltaTableFilters {
	using filter_set_t = unordered_map<idx_t, unique_ptr<ExpressionFilter>>;
	using iterator = filter_set_t::iterator;
	using const_iterator = filter_set_t::const_iterator;

public:
	bool HasFilters() const {
		return !table_filters.empty();
	}
	void PushFilter(column_t column_idx, unique_ptr<ExpressionFilter> table_filter) {
		table_filters[column_idx] = std::move(table_filter);
	}
	optional_ptr<const ExpressionFilter> TryGetFilterByColumnIndex(column_t column_idx) const {
		auto entry = table_filters.find(column_idx);
		if (entry == table_filters.end()) {
			return nullptr;
		}
		return entry->second.get();
	}

	iterator begin() { // NOLINT: match stl API
		return table_filters.begin();
	}
	iterator end() { // NOLINT: match stl API
		return table_filters.end();
	}
	const_iterator begin() const { // NOLINT: match stl API
		return table_filters.begin();
	}
	const_iterator end() const { // NOLINT: match stl API
		return table_filters.end();
	}

private:
	filter_set_t table_filters;
};

// Constraint only for internal delta extension use
// Todo: refactor to use duckdb constraint classes, updating the DuckDB side NotNullConstraint
class NestedNotNullConstraint {
public:
	explicit NestedNotNullConstraint(LogicalIndex index_p, string path_p) : index(index_p), path(path_p) {
	}
	LogicalIndex index;
	string path;
};

//! A CHAR(n)/VARCHAR(n) width declared on a top-level column via `__CHAR_VARCHAR_TYPE_STRING` field metadata
struct DeltaStringWidthBound {
	//! Index into the table's top-level columns
	idx_t column_index;
	//! Verbatim metadata value, e.g. "char(5)". Empty when only a descendant of this column declares a width
	string declared_type;
	//! Bound in codepoints. Unset when the width sits on a field nested inside declared_type, e.g. "array<char(5)>"
	optional_idx max_length;
};

//! The DeltaMultiFileList implements the MultiFileList API to allow injecting it into the regular DuckDB parquet scan
class DeltaMultiFileList : public SimpleMultiFileList {
	friend struct ScanDataCallBack;

public:
	DeltaMultiFileList(ClientContext &context, const string &path, idx_t version,
	                   optional_ptr<const DeltaMultiFileList> previous = nullptr);
	string GetPath() const;
	static string ToDuckDBPath(const string &raw_path);
	static string ToDeltaPath(const string &raw_path);

	//! MultiFileList API
public:
	void Bind(vector<LogicalType> &return_types, vector<Identifier> &names);
	unique_ptr<MultiFileList> ComplexFilterPushdown(ClientContext &context, const MultiFileOptions &options,
	                                                MultiFilePushdownInfo &info,
	                                                vector<unique_ptr<Expression>> &filters) const override;

	unique_ptr<MultiFileList> DynamicFilterPushdown(MultiFileDynamicPushdownInfo &pushdown_info) const override;

	unique_ptr<DeltaMultiFileList> PushdownInternal(ClientContext &context, TableFilterSet &new_filters,
	                                                const vector<ColumnIndex> &column_indexes) const;

	vector<OpenFileInfo> GetAllFiles() const override;
	FileExpandResult GetExpandResult() const override;
	idx_t GetTotalFileCount() const override;
	unique_ptr<NodeStatistics> GetCardinality(ClientContext &context) const override;
	//! One exact row count per file, from the log alone: its stats row count less its deleted rows. Leaves `result`
	//! empty and returns false when the log cannot answer: a filter was pushed down, a file has no row count, or a
	//! deletion vector reaches past the end of its file.
	bool TryGetPartitionStats(vector<PartitionStatistics> &result) const;
	DeltaFileMetaData &GetMetaData(idx_t index) const;
	idx_t GetVersion();
	//! Pin what this list will read. A timestamp is resolved against the log when the snapshot is
	//! built; a version is used as-is. Passing the whole spec is what keeps the two from both being set.
	void Pin(const DeltaTimeTravelSpec &spec);
	//! The version `timestamp` names, searching no further than this list's snapshot: commits after it
	//! cannot change the answer.
	idx_t ResolveTimestampWithin(ClientContext &context, timestamp_tz_t timestamp) const;
	vector<string> GetPartitionColumns();

	vector<DeltaMultiFileColumnDefinition> &GetLazyLoadedGlobalColumns() const;
	vector<NestedNotNullConstraint> GetNestedNotNullConstraints() const;
	bool HasNullConstraintsInArrays() const;
	vector<DeltaStringWidthBound> GetStringWidthBounds() const;
	//! The `delta.enableVariantShredding` table property: shredded VARIANT files are allowed only when it is true.
	bool VariantShreddingEnabled() const;
	//! The protocol lists the `allowColumnDefaults` writer feature: columns may carry a DEFAULT expression.
	bool AllowsColumnDefaults() const;

	//! True for `id` mode tables. Initializes the scan.
	bool ResolvesByFieldId() const;
	//! The table's column mapping mode is `name` or `id`, with the protocol feature that makes it count. Initializes
	//! the snapshot.
	bool UsesColumnMapping() const;

protected:
	//! Get the i-th expanded file
	OpenFileInfo GetFile(idx_t i) const override;

protected:
	OpenFileInfo GetFileInternal(idx_t i) const;
	idx_t GetTotalFileCountInternal() const;
	void InitializeSnapshot() const;
	void InitializeScan() const;

	//! Restates the kernel's catalog-managed refusal in terms the caller can act on
	ffi::Handle<ffi::SharedSnapshot> BuildSnapshot(ffi::Handle<ffi::ExclusiveSnapshotBuilder> builder) const;

	//! Builder for `target_version` (INVALID_INDEX for HEAD), with log tail and catalog bounds applied
	ffi::Handle<ffi::ExclusiveSnapshotBuilder>
	CreateSnapshotBuilder(ffi::KernelStringSlice path_slice, idx_t target_version, bool &using_incremental) const;

	//! The version `timestamp_ms` names, adopting the HEAD snapshot built on the way when it already is
	//! the answer. Requires extern_engine.
	idx_t ResolveTimestamp(ClientContext &context, ffi::KernelStringSlice path_slice, int64_t timestamp_ms) const;
	//! The version `timestamp_ms` names among the commits up to `head`. Requires extern_engine.
	idx_t VersionAsOf(ClientContext &context, SharedKernelSnapshot &head, ffi::KernelStringSlice path_slice,
	                  int64_t timestamp_ms) const;

	void EnsureSnapshotInitialized() const;
	void EnsureScanInitialized() const;

	void ReportFilterPushdown(ClientContext &context, DeltaMultiFileList &new_list, const vector<column_t> &column_ids,
	                          const char *log_type, optional_ptr<MultiFilePushdownInfo> mfr_info) const;

public: // TODO: clean up
	template <class T>
	T TryUnpackKernelResult(ffi::ExternResult<T> result) const {
		T return_value;
		auto res = KernelUtils::TryUnpackResult<T>(result, return_value);
		if (res.HasError()) {
			res.Throw();
		}
		return return_value;
	}

	mutable KernelExternEngine extern_engine;
	mutable shared_ptr<SharedKernelSnapshot> snapshot;

	mutable unique_ptr<DeltaLogPathArray> delta_log_path;
	mutable int64_t max_catalog_version = -1;

protected:
	// Note: Nearly this entire class is mutable because it represents a lazily expanded list of files that is logically
	//       const, but not physically.
	mutable mutex lock;
	mutable idx_t version;

	//! Time travel by timestamp, in milliseconds since the unix epoch (the delta protocol's unit)
	mutable bool has_requested_timestamp = false;
	mutable int64_t requested_timestamp_ms = 0;

	//! Delta Kernel Structures
	mutable shared_ptr<SharedKernelSnapshot> old_snapshot;

	mutable KernelScan scan;
	mutable KernelScanDataIterator scan_data_iterator;

	mutable vector<string> partitions;
	mutable vector<idx_t> partition_ids;

	//! Root path of the table, necessary for certain kernel calls
	mutable string root_path;

	//! Current file list resolution state
	mutable bool initialized_snapshot = false;
	mutable bool initialized_scan = false;
	mutable bool files_exhausted = false;

	//! Metadata map for files
	mutable vector<unique_ptr<DeltaFileMetaData>> metadata;

	mutable vector<OpenFileInfo> resolved_files;
	mutable DeltaTableFilters table_filters;

	mutable vector<DeltaStringWidthBound> string_width_bounds;
	mutable vector<NestedNotNullConstraint> not_null_constraints;
	mutable bool has_null_constraints_in_arrays = false;

	//! Global schema: NOTE: this might be missing some things
	vector<DeltaMultiFileColumnDefinition> global_columns;

	bool have_bound = false;

	weak_ptr<ClientContext> client_ctx;

	// The schema containing the proper column identifiers, lazily loaded to avoid prematurely initializing the kernel
	// scan
	mutable vector<DeltaMultiFileColumnDefinition> lazy_loaded_schema;

	// Read once with the snapshot; a table property, so it cannot change underneath a scan
	mutable DeltaColumnMappingMode column_mapping_mode = DeltaColumnMappingMode::NONE;

	mutable bool resolve_by_field_id = false;
};

// Callback for the ffi::kernel_scan_data_next callback
struct ScanDataCallBack {
	explicit ScanDataCallBack(const DeltaMultiFileList &snapshot_p) : snapshot(snapshot_p) {
	}
	static void VisitData(ffi::NullableCvoid engine_context, ffi::Handle<ffi::SharedScanMetadata> scan_metadata);
	static void VisitCallback(ffi::NullableCvoid engine_context, struct ffi::KernelStringSlice path, int64_t size,
	                          int64_t mod_time, const ffi::Stats *stats, const ffi::CDvInfo *dv_info,
	                          const ffi::Expression *transform, const struct ffi::CStringMap *partition_values);
	static void VisitCallbackInternal(ffi::NullableCvoid engine_context, struct ffi::KernelStringSlice path,
	                                  int64_t size, int64_t mod_time, const ffi::Stats *stats,
	                                  const ffi::CDvInfo *dv_info, const ffi::Expression *transform);

	const DeltaMultiFileList &snapshot;
	ErrorData error;
};

} // namespace duckdb
