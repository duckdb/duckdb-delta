//===----------------------------------------------------------------------===//
//                         DuckDB
//
// storage/delta_transaction.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "delta_utils.hpp"
#include "duckdb/common/enums/access_mode.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/transaction/transaction.hpp"
#include "duckdb/main/context.hpp"

namespace duckdb {
class DeltaCatalog;
class DeltaSchemaEntry;
class DeltaTableEntry;
class DeltaMultiFileList;
class TableFunctionCatalogEntry;
class TableCatalogEntry;
struct DeltaDataFile;
struct DeltaMultiFileColumnDefinition;

enum class DeltaTransactionState { TRANSACTION_NOT_YET_STARTED, TRANSACTION_STARTED, TRANSACTION_FINISHED };

class DeltaTransaction;

//! Makes the client context available to CommitCallback for the duration of a kernel commit call
class CommitContextScope {
public:
	CommitContextScope(DeltaTransaction &transaction, ClientContext &context);
	~CommitContextScope();
	CommitContextScope(const CommitContextScope &) = delete;
	CommitContextScope &operator=(const CommitContextScope &) = delete;

private:
	DeltaTransaction &transaction;
};

class DeltaTransaction : public Transaction {
	friend class CommitContextScope;

public:
	DeltaTransaction(DeltaCatalog &delta_catalog, TransactionManager &manager, Context &context);
	~DeltaTransaction() override;

	void Start();
	void Commit(ClientContext &context);
	void Rollback(ClientContext &context);

	void Append(ClientContext &context, const vector<DeltaDataFile> &append_files);

	void SetTransactionVersion(const string &app_id, idx_t new_version, Value expected_value);

	static DeltaTransaction &Get(ClientContext &context, Catalog &catalog);
	AccessMode GetAccessMode() const;

	bool HasOutstandingAppends() const;

	optional_ptr<DeltaTableEntry> GetTableEntry(idx_t version);

	optional_idx GetTimestampVersion(timestamp_tz_t timestamp) const;
	idx_t SetTimestampVersion(timestamp_tz_t timestamp, idx_t version);

	DeltaTableEntry &InitializeTableEntry(ClientContext &context, DeltaSchemaEntry &schema_entry, idx_t version,
	                                      optional_ptr<const DeltaMultiFileList> old_snapshot);

	//! Removes all outstanding appends and removes the files if possible
	void CleanUpFiles(ClientContext &context);

	//! CGetCommits callback for Unity Catalog managed commits
	//! CCommit callback for Unity Catalog managed commits - returns None on success, Some(error) on failure
	static ffi::OptionalValue<ffi::Handle<ffi::ExclusiveRustString>> CommitCallback(ffi::NullableCvoid context,
	                                                                                ffi::CommitRequest request);

	//! A committer that routes commits through the catalog this table was attached from, for the table id
	//! given at ATTACH (`table_path` stands in when there is none). The caller passes it to a kernel API
	//! that consumes it, or frees it with free_uc_committer. `create` is for a create transaction: kernel writes
	//! version 0 itself and never calls back, so the committer holds no pointer to this transaction.
	ffi::Handle<ffi::MutableCommitter> CreateCatalogCommitter(const string &table_path, bool create = false);

	void SetParentTableEntry(TableCatalogEntry &entry) {
		lock_guard<mutex> guard(lock);
		parent_table_entry = &entry;
	}

protected:
	void InitializeTransaction(ClientContext &context);

private:
	mutable mutex lock;

	//! Cached table entry (without a specified version)
	//! Note: this should be the latest version of the table, pinned at the version of first reading it during this
	//! transaction
	unique_ptr<DeltaTableEntry> table_entry;

	//! Cached table entries at specific versions
	unordered_map<idx_t, unique_ptr<DeltaTableEntry>> versioned_table_entries;

	//! Resolved timestamps by epoch ms, so repeating one does not search the log again
	unordered_map<int64_t, idx_t> timestamp_versions;

	//	DeltaConnection connection;
	DeltaTransactionState transaction_state;

	const AccessMode access_mode;

	vector<DeltaDataFile> outstanding_appends;

	KernelExclusiveTransaction kernel_transaction;

	//! stores a ptr to the table entry that this transaction is writing to
	optional_ptr<DeltaTableEntry> write_entry;

	// Versions registered to this transaction
	struct TransactionVersion {
		idx_t new_version;
		Value expected_version;
	};
	unordered_map<string, TransactionVersion> app_versions;

	//! Whether we should invoke our parent catalog to do the commit or this catalog can do the commit itself
	bool parent_commit = false;
	Identifier parent_catalog_name;
	optional_ptr<TableFunctionCatalogEntry> commit_function;
	string unity_table_id;
	//! Only set while a kernel commit call is running (see CommitContextScope), read by CommitCallback
	optional_ptr<ClientContext> commit_context;
	optional_ptr<TableCatalogEntry> parent_table_entry;

	ErrorData active_error;
};

} // namespace duckdb
