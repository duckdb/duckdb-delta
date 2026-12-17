#pragma once

#include "generated_delta_kernel_ffi.hpp"
#define DEFINE_DEFAULT_ENGINE_BASE 1
#include "delta_kernel_ffi.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/enums/set_scope.hpp"
#include "duckdb/logging/logging.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/common/multi_file/multi_file_data.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/planner/filter/struct_filter.hpp"
#include <iostream>

#include "duckdb/planner/tableref/bound_at_clause.hpp"

// TODO: clean up this file as we go

namespace duckdb {
class DatabaseInstance;

// Allocator for errors that the kernel might throw
struct DuckDBEngineError : ffi::EngineError {
	// Allocate a DuckDBEngineError, function ptr passed to kernel for error allocation
	static ffi::EngineError *AllocateError(ffi::FFIKernelError etype, ffi::KernelStringSlice msg);
	static ffi::EngineError *AllocateError(ffi::FFIKernelError etype, const string &msg);
	// Convert a kernel error enum to a string
	static string KernelErrorEnumToString(ffi::FFIKernelError err);

	// Return the error as a string (WARNING: consumes the object by calling `delete this`)
	string IntoString();

	// The error message from Kernel
	string error_message;
};

//! Object to pass catalog information about a table's latest log entries to the kernel
struct DeltaLogPathArray {
	DeltaLogPathArray(Value val);

	// Construct the FFI safe (non-owning) object for kernel to read the log path
	ffi::LogPathArray GetFFIPtr();

	// For passing to ffi
	unique_ptr<StringHeap> string_heap;
	vector<ffi::FfiLogPath> log_entries;
};

// Mirrors the Delta protocol's `delta.columnMapping.mode` table property.
// Determines how readers resolve logical columns to parquet columns:
//   ID   -> resolve by parquet field_id
//   NAME -> resolve by physical name
//   NONE -> resolve by display (logical) name
enum class DeltaColumnMappingMode { NONE, ID, NAME };

//! Delta decimals have at most 38 digits of precision (PROTOCOL.md, "Primitive Types": "The precision and scale can
//! be up to 38"). Kernel enforces that limit and takes precision and scale as a u8; DuckDB's DECIMAL can be wider.
struct DeltaDecimal {
	static constexpr idx_t MAX_PRECISION = 38;

	//! Whether DECIMAL `type` fits a Delta decimal
	static bool IsSupported(const LogicalType &type);
	//! Whether a precision and scale that kernel hands over form a Delta decimal
	static bool IsSupported(idx_t precision, idx_t scale);
	//! The precision of DECIMAL `type` as kernel takes it. Throws for a decimal Delta cannot have, so that a precision
	//! is never narrowed into a different, valid one on its way into kernel's u8.
	static uint8_t Precision(const LogicalType &type);
	//! The reason a decimal Delta cannot have is refused, without a trailing period
	static string LimitMessage();
};

struct KernelUtils {
	// LogicalType of the delta_scan `log_tail` parameter: the catalog's ratified-but-unbackfilled commits.
	static LogicalType GetLogPathType();
	static ffi::KernelStringSlice ToDeltaString(const string &str);
	static string FromDeltaString(const struct ffi::KernelStringSlice slice);
	//! Reads the value of a literal, or of a cast over a literal, as produced by ConstantExpression::FromValue
	static bool TryGetLiteralValue(const ParsedExpression &expr, Value &result);
	static vector<bool> FromDeltaBoolSlice(const struct ffi::KernelBoolSlice slice);
	//! Did kernel refuse to load a catalog-managed table for lack of a max catalog version?
	static bool IsMissingMaxCatalogVersion(const ErrorData &error);
	//! Does the snapshot's protocol name the catalogManaged feature (or its catalogOwned-preview predecessor)?
	static bool IsCatalogManaged(ffi::SharedSnapshot *snapshot);
	//! A schema field's metadata value typed as kernel holds it: BIGINT, VARCHAR, BOOLEAN, or JSON for any other
	//! JSON (a JSON null included); nothing when the key is absent. Compare whole types, never ids: JSON is a
	//! VARCHAR with an alias.
	static optional<Value> FetchFromMetadataMap(ffi::Handle<ffi::SharedExternEngine> engine,
	                                            const ffi::CMetadataMap *map, const string &key);
	// Read `delta.columnMapping.mode` from the snapshot's table-property
	// configuration. Returns NONE when the property is absent or `"none"`, or the protocol lacks the feature.
	static DeltaColumnMappingMode ReadColumnMappingMode(ffi::SharedSnapshot *snapshot);
	//! A table property from the snapshot's configuration, as written in the log; empty when absent.
	static string ReadTableProperty(ffi::SharedSnapshot *snapshot, const string &key);
	//! Is `feature` among the protocol's writer features? Always false for a protocol below writer version 7.
	static bool HasWriterFeature(ffi::SharedSnapshot *snapshot, const string &feature);

	static void *StringAllocationNew(const struct ffi::KernelStringSlice slice) {
		return new string(slice.ptr, slice.len);
	}

	// Unpacks (and frees) a kernel result, either storing the result in out_value, or setting error_data
	template <class T>
	static ErrorData TryUnpackResult(ffi::ExternResult<T> result, T &out_value) {
		if (result.tag == ffi::ExternResult<T>::Tag::Err) {
			if (result.err._0) {
				auto error_cast = static_cast<DuckDBEngineError *>(result.err._0);
				return ErrorData(ExceptionType::IO, error_cast->IntoString());
			}
			return ErrorData(ExceptionType::IO, StringUtil::Format("Unknown Delta kernel error"));
		}
		if (result.tag == ffi::ExternResult<T>::Tag::Ok) {
			out_value = result.ok._0;
			return {};
		}
		return ErrorData(ExceptionType::IO, "Invalid Delta kernel ExternResult");
	}

	template <class T>
	static ffi::OptionalValue<T> OptionalSome(T &val) {
		ffi::OptionalValue<T> some = {};
		some.tag = ffi::OptionalValue<T>::Tag::Some;
		some.some = {val};
		return some;
	}

	template <class T>
	static ffi::OptionalValue<T> OptionalNone() {
		ffi::OptionalValue<T> none = {};
		none.tag = ffi::OptionalValue<T>::Tag::None;
		return none;
	}

	static vector<unique_ptr<ParsedExpression>>
	UnpackTransformExpression(const vector<unique_ptr<ParsedExpression>> &parsed_expression);
};

class KernelExpressionVisitor : public ffi::EngineExpressionVisitor {
	using FieldList = vector<unique_ptr<ParsedExpression>>;

public:
	static unique_ptr<vector<unique_ptr<ParsedExpression>>>
	ToParsedExpression(const ffi::Handle<ffi::SharedExpression> *expression);
	static unique_ptr<vector<unique_ptr<ParsedExpression>>>
	ToParsedExpression(const ffi::Handle<ffi::SharedPredicate> *predicate);
	static unique_ptr<vector<unique_ptr<ParsedExpression>>> ToParsedExpression(const ffi::Expression *expression);
	static ffi::EngineExpressionVisitor CreateVisitor(KernelExpressionVisitor &state);

private:
	unordered_map<uintptr_t, unique_ptr<FieldList>> inflight_lists;
	uintptr_t next_id = 1;

	ErrorData error;

	// Literals
	template <typename CPP_TYPE, Value (*CREATE_VALUE_FUN)(CPP_TYPE)>
	static ffi::VisitLiteralFn<CPP_TYPE> VisitPrimitiveLiteral() {
		return (ffi::VisitLiteralFn<CPP_TYPE>)&VisitPrimitiveLiteral<CPP_TYPE, CREATE_VALUE_FUN>;
	}
	template <typename CPP_TYPE, typename CREATE_VALUE_FUN>
	static void VisitPrimitiveLiteral(void *state, uintptr_t sibling_list_id, CPP_TYPE value) {
		auto state_cast = static_cast<KernelExpressionVisitor *>(state);
		auto duckdb_value = CREATE_VALUE_FUN(value);
		auto expression = ConstantExpression::FromValue(duckdb_value);
		state_cast->AppendToList(sibling_list_id, std::move(expression));
	}

	static void VisitPrimitiveLiteralBool(void *state, uintptr_t sibling_list_id, bool value);
	static void VisitPrimitiveLiteralByte(void *state, uintptr_t sibling_list_id, int8_t value);
	static void VisitPrimitiveLiteralShort(void *state, uintptr_t sibling_list_id, int16_t value);
	static void VisitPrimitiveLiteralInt(void *state, uintptr_t sibling_list_id, int32_t value);
	static void VisitPrimitiveLiteralLong(void *state, uintptr_t sibling_list_id, int64_t value);
	static void VisitPrimitiveLiteralFloat(void *state, uintptr_t sibling_list_id, float value);
	static void VisitPrimitiveLiteralDouble(void *state, uintptr_t sibling_list_id, double value);

	static void VisitTimestampLiteral(void *state, uintptr_t sibling_list_id, int64_t value);
	static void VisitTimestampNtzLiteral(void *state, uintptr_t sibling_list_id, int64_t value);
	static void VisitDateLiteral(void *state, uintptr_t sibling_list_id, int32_t value);
	static void VisitStringLiteral(void *state, uintptr_t sibling_list_id, ffi::KernelStringSlice value);
	static void VisitBinaryLiteral(void *state, uintptr_t sibling_list_id, const uint8_t *buffer, uintptr_t len);
	static void VisitNullLiteral(void *state, uintptr_t sibling_list_id, uint8_t type_tag, uint8_t precision,
	                             uint8_t scale);
	static void VisitArrayLiteral(void *state, uintptr_t sibling_list_id, uintptr_t child_id);
	static void VisitStructLiteral(void *data, uintptr_t sibling_list_id, uintptr_t child_field_list_value,
	                               uintptr_t child_value_list_id);
	static void VisitDecimalLiteral(void *state, uintptr_t sibling_list_id, int64_t value_ms, uint64_t value_ls,
	                                uint8_t precision, uint8_t scale);
	static void VisitColumnExpression(void *state, uintptr_t sibling_list_id, const ffi::KernelStringSlice *parts,
	                                  uintptr_t parts_len);
	static void VisitIntervalYearMonthLiteral(void *state, uintptr_t sibling_list_id, int32_t months);
	static void VisitIntervalDayTimeLiteral(void *state, uintptr_t sibling_list_id, int64_t micros);
	static void VisitStructExpression(void *state, uintptr_t sibling_list_id, uintptr_t child_list_id);
	static void VisitStructPatchExpression(void *data, uintptr_t sibling_list_id, uintptr_t input_path_list_id,
	                                       uintptr_t prepended_field_list_id, uintptr_t field_patch_list_id,
	                                       uintptr_t appended_field_list_id);
	static void VisitFieldPatch(void *data, uintptr_t sibling_list_id, ffi::KernelStringSlice field_name,
	                            uintptr_t insertion_expr_list_id, bool keep_input, bool optional);
	static unique_ptr<ParsedExpression> MakeStructPatchOp(const string &kind, const string *field_name,
	                                                      FieldList &&insertions, bool keep_input, bool optional);
	static void VisitNotExpression(void *state, uintptr_t sibling_list_id, uintptr_t child_list_id);
	static void VisitIsNullExpression(void *state, uintptr_t sibling_list_id, uintptr_t child_list_id);
	static void VisitLiteralMap(void *data, uintptr_t sibling_list_id, uintptr_t key_list_id, uintptr_t value_list_id);
	static void VisitOpaqueExpression(void *data, uintptr_t sibling_list_id,
	                                  ffi::Handle<ffi::SharedOpaqueExpressionOp> op, uintptr_t child_list_id);
	static void VisitOpaquePredicate(void *data, uintptr_t sibling_list_id,
	                                 ffi::Handle<ffi::SharedOpaquePredicateOp> op, uintptr_t child_list_id);
	static void VisitUnknown(void *data, uintptr_t sibling_list_id, ffi::KernelStringSlice name);
	static void VisitParseJsonExpression(void *data, uintptr_t sibling_list_id, uintptr_t child_list_id,
	                                     ffi::Handle<ffi::SharedSchema> output_schema);

	template <ExpressionType EXPRESSION_TYPE, typename EXPRESSION_TYPENAME>
	static ffi::VisitJunctionFn VisitUnaryExpression() {
		return &VisitVariadicExpression<EXPRESSION_TYPE, EXPRESSION_TYPENAME>;
	}
	template <ExpressionType EXPRESSION_TYPE, typename EXPRESSION_TYPENAME>
	static ffi::VisitJunctionFn VisitBinaryExpression() {
		return &VisitBinaryExpression<EXPRESSION_TYPE, EXPRESSION_TYPENAME>;
	}
	template <ExpressionType EXPRESSION_TYPE, typename EXPRESSION_TYPENAME>
	static ffi::VisitJunctionFn VisitVariadicExpression() {
		return &VisitVariadicExpression<EXPRESSION_TYPE, EXPRESSION_TYPENAME>;
	}

	template <ExpressionType EXPRESSION_TYPE, typename EXPRESSION_TYPENAME>
	static void VisitVariadicExpression(void *state, uintptr_t sibling_list_id, uintptr_t child_list_id) {
		auto state_cast = static_cast<KernelExpressionVisitor *>(state);
		auto children = state_cast->TakeFieldList(child_list_id);
		if (!children) {
			state_cast->AppendToList(sibling_list_id, ConstantExpression::Integer(42));
			return;
		}
		unique_ptr<ParsedExpression> expression = make_uniq<EXPRESSION_TYPENAME>(EXPRESSION_TYPE, std::move(*children));
		state_cast->AppendToList(sibling_list_id, std::move(expression));
	}

	static void VisitAdditionExpression(void *state, uintptr_t sibling_list_id, uintptr_t child_list_id);
	static void VisitSubtractionExpression(void *state, uintptr_t sibling_list_id, uintptr_t child_list_id);
	static void VisitDivideExpression(void *state, uintptr_t sibling_list_id, uintptr_t child_list_id);
	static void VisitCoalesceExpression(void *state, uintptr_t sibling_list_id, uintptr_t child_list_id);
	static void VisitMultiplyExpression(void *state, uintptr_t sibling_list_id, uintptr_t child_list_id);

	template <ExpressionType EXPRESSION_TYPE, typename EXPRESSION_TYPENAME>
	static void VisitBinaryExpression(void *state, uintptr_t sibling_list_id, uintptr_t child_list_id) {
		auto state_cast = static_cast<KernelExpressionVisitor *>(state);
		auto children = state_cast->TakeFieldList(child_list_id);
		if (!children) {
			state_cast->AppendToList(sibling_list_id, ConstantExpression::Integer(42));
			return;
		}

		if (children->size() != 2) {
			state_cast->AppendToList(sibling_list_id, ConstantExpression::Integer(42));
			state_cast->error =
			    ErrorData("INCORRECT SIZE IN VISIT_BINARY_EXPRESSION" + EnumUtil::ToString(EXPRESSION_TYPE));
			return;
		}

		auto &lhs = children->at(0);
		auto &rhs = children->at(1);
		unique_ptr<ParsedExpression> expression =
		    make_uniq<EXPRESSION_TYPENAME>(EXPRESSION_TYPE, std::move(lhs), std::move(rhs));
		state_cast->AppendToList(sibling_list_id, std::move(expression));
	}

	static void VisitComparisonExpression(void *state, uintptr_t sibling_list_id, uintptr_t child_list_id);

	// List functions
	static uintptr_t MakeFieldList(KernelExpressionVisitor *state, uintptr_t capacity_hint);
	void AppendToList(uintptr_t id, unique_ptr<ParsedExpression> child);
	uintptr_t MakeFieldListImpl(uintptr_t capacity_hint);
	unique_ptr<FieldList> TakeFieldList(uintptr_t id);
};

// TODO once nullability upstreamed in duckdb remove this class
struct DeltaMultiFileColumnDefinition : public MultiFileColumnDefinition {
	DeltaMultiFileColumnDefinition(const string &name, const LogicalType &type, bool nullable_p)
	    : MultiFileColumnDefinition(name, type), children(), nullable(nullable_p) {
	}

	static vector<MultiFileColumnDefinition> ConvertToBase(vector<DeltaMultiFileColumnDefinition> col_def) {
		vector<MultiFileColumnDefinition> res;
		for (auto &col : col_def) {
			res.push_back(col.ToBaseColdef());
		}
		return res;
	}

	MultiFileColumnDefinition ToBaseColdef() {
		auto res = MultiFileColumnDefinition(name, type);

		for (auto &child : children) {
			res.children.push_back(child.ToBaseColdef());
		}

		res.default_expression = default_expression->Copy();
		res.identifier = identifier;

		return res;
	}

	//! A file conforms to id mode when every one of its columns carries a parquet field id
	static bool AllHaveFieldIds(const vector<MultiFileColumnDefinition> &columns) {
		for (auto &column : columns) {
			if (column.identifier.IsNull() || column.identifier.type().id() != LogicalTypeId::INTEGER) {
				return false;
			}
		}
		return true;
	}

	//! Whether every column of the file has a schema column of that physical (or logical) name, so name matching
	//! resolves the whole file rather than part of it
	static bool CoveredByNames(const vector<MultiFileColumnDefinition> &file_columns,
	                           const vector<DeltaMultiFileColumnDefinition> &schema, bool physical) {
		case_insensitive_set_t names;
		for (auto &column : schema) {
			names.insert(physical ? column.physical_name : column.name.GetIdentifierName());
		}
		for (auto &column : file_columns) {
			if (names.find(column.name.GetIdentifierName()) == names.end()) {
				return false;
			}
		}
		return true;
	}

	//! The kernel pairs a list element and a map's key and value by position, not by id. When neither the log
	//! nor the file names an id for them, both sides derive the same one from the parent's: the parent's id
	//! for the first position, its complement for the second. Real ids are non-negative, so nothing collides.
	static int32_t ContainerChildFieldId(int32_t parent_id, idx_t position) {
		return position == 0 ? parent_id : ~parent_id;
	}

	//! Works on the scan schema and on the parquet reader's columns alike, down through structs, whose fields carry
	//! ids of their own. The parquet reader puts a `key_value` struct between a map and its entries; the schema does
	//! not.
	template <class COLUMN>
	static void FillContainerChildIds(COLUMN &column) {
		if (column.type.id() == LogicalTypeId::STRUCT) {
			for (auto &child : column.children) {
				FillContainerChildIds(child);
			}
			return;
		}
		if (column.identifier.IsNull()) {
			return;
		}
		vector<COLUMN *> entries;
		switch (column.type.id()) {
		case LogicalTypeId::LIST:
			entries.push_back(&column.children[0]);
			break;
		case LogicalTypeId::MAP: {
			auto &kv = column.children.size() == 1 ? column.children[0].children : column.children;
			for (auto &entry : kv) {
				entries.push_back(&entry);
			}
			break;
		}
		default:
			return;
		}
		auto parent_id = column.identifier.template GetValue<int32_t>();
		for (idx_t i = 0; i < entries.size(); i++) {
			if (entries[i]->identifier.IsNull()) {
				entries[i]->identifier = Value::INTEGER(ContainerChildFieldId(parent_id, i));
			}
			FillContainerChildIds(*entries[i]);
		}
	}

	//! DuckDB's FieldIdMapper needs an identifier on every column it visits, nested ones included. In id mode
	//! the protocol puts one on every field and the visitor derives the synthetic container children's, so a
	//! column without one is a malformed schema, not a case to fall back from.
	static bool ResolveByFieldId(const vector<DeltaMultiFileColumnDefinition> &schema,
	                             DeltaColumnMappingMode mapping_mode) {
		if (mapping_mode != DeltaColumnMappingMode::ID) {
			return false;
		}
		for (const auto &col : schema) {
			if (!col.HasFieldIdsRecursive()) {
				throw InvalidInputException("Column '%s' has no column mapping id, which id mode requires",
				                            col.name.GetIdentifierName());
			}
		}
		return true;
	}

	static void Print(vector<DeltaMultiFileColumnDefinition> schema, const string &name) {
		return;
		idx_t nest_level = 0;
		printf("\nSchema '%s':\n", name.c_str());
		for (auto &col : schema) {
			col.Print(nest_level);
		}
	}
	void Print(idx_t nest_level) {
		string prefix = StringUtil::Repeat("  ", nest_level) + "- ";
		printf("%s%s %s (identifier: %s)\n", prefix.c_str(), name.c_str(), type.ToString().c_str(),
		       identifier.ToString().c_str());
		for (auto &child : children) {
			child.Print(nest_level + 1);
		}
	}

	//! True when this column and every one of its children carry an INTEGER field id identifier
	bool HasFieldIdsRecursive() const {
		if (identifier.IsNull() || identifier.type().id() != LogicalTypeId::INTEGER) {
			return false;
		}
		for (const auto &child : children) {
			if (!child.HasFieldIdsRecursive()) {
				return false;
			}
		}
		return true;
	}

	//! Swap field_id identifiers for the physical name, or clear them so the name-matching reader falls
	//! back to the display name.
	void UseNameIdentifiers(bool physical) {
		identifier = physical && !physical_name.empty() ? Value(physical_name) : Value();
		for (auto &child : children) {
			child.UseNameIdentifiers(physical);
		}
	}

	vector<DeltaMultiFileColumnDefinition> children;
	bool nullable = true;
	//! Verbatim `__CHAR_VARCHAR_TYPE_STRING` field metadata, e.g. "char(5)" or "array<varchar(5)>": a width the Delta
	//! type system cannot express, which Spark enforces client-side and the kernel does not interpret at all.
	string char_varchar_type;

	//! Column-mapping identity. A write needs both; a read resolves through `identifier`, and only a file
	//! without field ids is matched by physical name.
	string physical_name;
	optional_idx field_id;

	//! Either half alone still means the column is mapped: writing it under its logical name, or without its
	//! id, produces a file a mapped reader resolves against nothing.
	bool IsColumnMapped() const {
		return !physical_name.empty() || field_id.IsValid();
	}
};

// KernelSchemaVisitor is used to parse the schema of a Delta table from the Kernel
class KernelSchemaVisitor {
public:
	KernelSchemaVisitor(ffi::Handle<ffi::SharedExternEngine> engine_p, DeltaColumnMappingMode mapping_mode_p)
	    : engine(engine_p), mapping_mode(mapping_mode_p) {};

	static vector<DeltaMultiFileColumnDefinition> ToColumnDefinitions(ffi::Handle<ffi::SharedExternEngine> engine,
	                                                                  ffi::SharedSnapshot *snapshot,
	                                                                  DeltaColumnMappingMode mapping_mode);
	static vector<DeltaMultiFileColumnDefinition> ToColumnDefinitions(ffi::Handle<ffi::SharedExternEngine> engine,
	                                                                  ffi::SharedScan *state, bool logical,
	                                                                  DeltaColumnMappingMode mapping_mode);
	//! Visits `schema`, which stays the caller's to free
	static vector<DeltaMultiFileColumnDefinition> ToColumnDefinitions(ffi::Handle<ffi::SharedExternEngine> engine,
	                                                                  ffi::Handle<ffi::SharedSchema> schema,
	                                                                  DeltaColumnMappingMode mapping_mode);

private:
	unordered_map<uintptr_t, vector<DeltaMultiFileColumnDefinition>> inflight_lists;
	uintptr_t next_id = 1;

	ffi::SharedExternEngine *engine = nullptr;
	DeltaColumnMappingMode mapping_mode = DeltaColumnMappingMode::NONE;
	ErrorData error;
	//! The refused type, its path from the top-level column down, and the field list its outermost part is in
	string refused_type;
	//! Why it is refused, and as which error
	string refused_reason;
	ExceptionType refused_exception = ExceptionType::NOT_IMPLEMENTED;
	vector<string> refused_path;
	uintptr_t refused_list_id = 0;

	static ffi::EngineSchemaVisitor CreateSchemaVisitor(KernelSchemaVisitor &state);

	typedef void(SimpleTypeVisitorFunction)(void *, uintptr_t, ffi::KernelStringSlice, bool is_nullable,
	                                        const ffi::CMetadataMap *metadata);

	//! Sets `identifier` for the active mode, see DeltaColumnMappingMode: the INTEGER field id, the physical
	//! name, or nothing, which the name mapper reads as the display name.
	//! Called from kernel's schema callbacks, so a bad annotation is recorded, never thrown: an exception
	//! unwinding through the Rust frames aborts the process.
	static void ApplyDeltaColumnMapping(KernelSchemaVisitor *state, const ffi::CMetadataMap *metadata,
	                                    DeltaMultiFileColumnDefinition &col_def) {
		// The two keys carry the same number: the kernel derives `parquet.field.id` from
		// `delta.columnMapping.id` when it builds a physical schema. Read whichever the schema at hand
		// spells it with.
		auto id = KernelUtils::FetchFromMetadataMap(state->engine, metadata, "delta.columnMapping.id");
		if (!id) {
			id = KernelUtils::FetchFromMetadataMap(state->engine, metadata, "parquet.field.id");
		}
		if (id) {
			if (id->type() != LogicalType::BIGINT || id->GetValue<int64_t>() < 0 ||
			    id->GetValue<int64_t>() > NumericLimits<int32_t>::Maximum()) {
				state->RecordError(ExceptionType::INVALID_INPUT,
				                   StringUtil::Format("Column '%s' has the column mapping id %s, which is not an "
				                                      "integer between 0 and %d",
				                                      col_def.name.GetIdentifierName(), id->ToSQLString(),
				                                      NumericLimits<int32_t>::Maximum()));
				return;
			}
			col_def.field_id = optional_idx(id->GetValue<int64_t>());
		}
		auto name = KernelUtils::FetchFromMetadataMap(state->engine, metadata, "delta.columnMapping.physicalName");
		if (name) {
			if (name->type() != LogicalType::VARCHAR || StringValue::Get(*name).empty()) {
				state->RecordError(ExceptionType::INVALID_INPUT,
				                   StringUtil::Format("Column '%s' has the physical name %s, which is not a "
				                                      "non-empty string",
				                                      col_def.name.GetIdentifierName(), name->ToSQLString()));
				return;
			}
			col_def.physical_name = StringValue::Get(*name);
		}

		// Resolve `col_def.identifier` per the active mode, not just whichever metadata key happens to be
		// present -- the kernel emits both id and physicalName whenever column mapping is enabled at all.
		switch (state->mapping_mode) {
		case DeltaColumnMappingMode::ID:
			if (id) {
				// INTEGER, not BIGINT: MultiFileColumnDefinition::GetIdentifierFieldId requires it
				col_def.identifier = Value::INTEGER(NumericCast<int32_t>(id->GetValue<int64_t>()));
			}
			break;
		case DeltaColumnMappingMode::NAME:
			if (name) {
				col_def.identifier = *name;
			}
			break;
		case DeltaColumnMappingMode::NONE:
			break;
		}
		auto char_varchar = KernelUtils::FetchFromMetadataMap(state->engine, metadata, "__CHAR_VARCHAR_TYPE_STRING");
		if (char_varchar) {
			if (char_varchar->type() != LogicalType::VARCHAR) {
				state->RecordError(ExceptionType::INVALID_INPUT,
				                   StringUtil::Format("Column '%s' has the CHAR/VARCHAR annotation %s, which is not "
				                                      "a string",
				                                      col_def.name.GetIdentifierName(), char_varchar->ToSQLString()));
				return;
			}
			col_def.char_varchar_type = StringValue::Get(*char_varchar);
		}
		col_def.default_expression = ConstantExpression::FromValue(Value(col_def.type));
	}

	// A synthetic child (list element, map key/value) carries no column mapping id of its own. IcebergCompat
	// writers record one in the parent's `delta.columnMapping.nested.ids` ({"<physical>.element": 3, ...});
	// other writers record nothing, and FillContainerChildIds derives one.
	// The id becomes the child's `field_id` in either mode, since a writer must put it in the file; it becomes the
	// `identifier` only in `id` mode: `name`-mode tables carry `nested.ids` too (UniForm requires them), and the
	// name mapper reads every identifier as a VARCHAR.
	static void ApplyNestedFieldIds(KernelSchemaVisitor *state, const ffi::CMetadataMap *metadata,
	                                const DeltaMultiFileColumnDefinition &parent, DeltaMultiFileColumnDefinition &child,
	                                const string &suffix) {
		if (state->mapping_mode == DeltaColumnMappingMode::NONE) {
			return;
		}
		auto nested_ids = KernelUtils::FetchFromMetadataMap(state->engine, metadata, "delta.columnMapping.nested.ids");
		if (!nested_ids || nested_ids->type().id() != LogicalTypeId::VARCHAR) {
			return;
		}
		if (parent.physical_name.empty()) {
			return;
		}
		const auto &nested = StringValue::Get(*nested_ids);
		// The full key: a bare `.key":` would also match `<name>.value.key":` of a nested map
		auto needle = "\"" + parent.physical_name + suffix + "\":";
		auto pos = nested.find(needle);
		if (pos == string::npos) {
			return;
		}
		pos += needle.size();
		auto end = pos;
		while (end < nested.size() && nested[end] >= '0' && nested[end] <= '9') {
			end++;
		}
		if (end > pos) {
			auto digits = nested.substr(pos, end - pos);
			auto id = Value(digits).DefaultTryCastAs(LogicalType::INTEGER);
			if (!id) {
				state->RecordError(ExceptionType::INVALID_INPUT,
				                   StringUtil::Format("Column '%s' has the nested column mapping id %s for '%s', which "
				                                      "is not an integer between 0 and %d",
				                                      parent.name.GetIdentifierName(), digits,
				                                      parent.physical_name + suffix,
				                                      NumericLimits<int32_t>::Maximum()));
				return;
			}
			child.field_id = optional_idx(NumericCast<idx_t>(id->GetValue<int32_t>()));
			if (state->mapping_mode == DeltaColumnMappingMode::ID) {
				child.identifier = *id;
			}
		}
	}

	//! A container below a struct field has no metadata of its own: the field's `nested.ids` holds the ids of every
	//! list element and map key and value under it, down to the next struct, keyed by their path from the field
	static void ApplyNestedFieldIdsBelow(KernelSchemaVisitor *state, const ffi::CMetadataMap *metadata,
	                                     const DeltaMultiFileColumnDefinition &field,
	                                     DeltaMultiFileColumnDefinition &container, const string &path) {
		vector<pair<idx_t, string>> children;
		if (container.type.id() == LogicalTypeId::LIST) {
			children.emplace_back(0, ".element");
		} else if (container.type.id() == LogicalTypeId::MAP) {
			children.emplace_back(0, ".key");
			children.emplace_back(1, ".value");
		}
		for (auto &child : children) {
			auto &child_def = container.children[child.first];
			auto child_path = path + child.second;
			ApplyNestedFieldIds(state, metadata, field, child_def, child_path);
			ApplyNestedFieldIdsBelow(state, metadata, field, child_def, child_path);
		}
	}

	template <LogicalTypeId TypeId>
	static SimpleTypeVisitorFunction *VisitSimpleType() {
		return (SimpleTypeVisitorFunction *)&VisitSimpleTypeImpl<TypeId>;
	}
	template <LogicalTypeId TypeId>
	static void VisitSimpleTypeImpl(KernelSchemaVisitor *state, uintptr_t sibling_list_id, ffi::KernelStringSlice name,
	                                bool is_nullable, const ffi::CMetadataMap *metadata) {
		DeltaMultiFileColumnDefinition col_def(KernelUtils::FromDeltaString(name), TypeId, is_nullable);
		ApplyDeltaColumnMapping(state, metadata, col_def);

		state->AppendToList(sibling_list_id, name, std::move(col_def));
	}

	static void VisitDecimal(KernelSchemaVisitor *state, uintptr_t sibling_list_id, ffi::KernelStringSlice name,
	                         bool is_nullable, const ffi::CMetadataMap *metadata, uint8_t precision, uint8_t scale);
	static uintptr_t MakeFieldList(KernelSchemaVisitor *state, uintptr_t capacity_hint);
	static void VisitStruct(KernelSchemaVisitor *state, uintptr_t sibling_list_id, ffi::KernelStringSlice name,
	                        bool is_nullable, const ffi::CMetadataMap *metadata, uintptr_t child_list_id);
	static void VisitArray(KernelSchemaVisitor *state, uintptr_t sibling_list_id, ffi::KernelStringSlice name,
	                       bool is_nullable, const ffi::CMetadataMap *metadata, uintptr_t child_list_id);
	static void VisitMap(KernelSchemaVisitor *state, uintptr_t sibling_list_id, ffi::KernelStringSlice name,
	                     bool is_nullable, const ffi::CMetadataMap *metadata, uintptr_t child_list_id);
	static void VisitVariant(KernelSchemaVisitor *state, uintptr_t sibling_list_id, ffi::KernelStringSlice name,
	                         bool is_nullable, const ffi::CMetadataMap *metadata);
	static void VisitIntervalYearMonth(KernelSchemaVisitor *state, uintptr_t sibling_list_id,
	                                   ffi::KernelStringSlice name, bool is_nullable,
	                                   const ffi::CMetadataMap *metadata);
	static void VisitIntervalDayTime(KernelSchemaVisitor *state, uintptr_t sibling_list_id, ffi::KernelStringSlice name,
	                                 bool is_nullable, const ffi::CMetadataMap *metadata);
	static void VisitGeometry(KernelSchemaVisitor *state, uintptr_t sibling_list_id, ffi::KernelStringSlice name,
	                          bool is_nullable, const ffi::CMetadataMap *metadata, ffi::KernelStringSlice crs);
	static void VisitGeography(KernelSchemaVisitor *state, uintptr_t sibling_list_id, ffi::KernelStringSlice name,
	                           bool is_nullable, const ffi::CMetadataMap *metadata, ffi::KernelStringSlice crs,
	                           ffi::KernelStringSlice algorithm);
	static void VisitUserDefined(KernelSchemaVisitor *state, uintptr_t sibling_list_id, ffi::KernelStringSlice name,
	                             bool is_nullable, const ffi::CMetadataMap *metadata, uintptr_t child_list_id,
	                             ffi::FfiNullableStringMap annotation);
	//! Records the first error of a visit; it is raised once the visit is over
	void RecordError(ExceptionType type, const string &message);
	//! Appends a column of a type with no visitor of its own
	void VisitTyped(uintptr_t sibling_list_id, ffi::KernelStringSlice name, bool is_nullable,
	                const ffi::CMetadataMap *metadata, const LogicalType &type);
	//! Records that a column has a type DuckDB cannot read yet, or the given reason and error type, unless an error is
	//! recorded already
	void RefuseType(uintptr_t sibling_list_id, ffi::KernelStringSlice name, const string &type_name,
	                const string &reason = "which DuckDB cannot read yet",
	                ExceptionType exception = ExceptionType::NOT_IMPLEMENTED);
	//! Prepends a container's name to the refused field's path when the refusal is among its children
	void ExtendRefusedPath(uintptr_t child_list_id, uintptr_t sibling_list_id, ffi::KernelStringSlice name,
	                       bool list_or_map);
	//! Sets the error to the refusal message for the path recorded so far
	void SetRefusalError();
	//! False, with an error recorded unless one already is, when a container does not have the expected child count
	bool HasChildren(ffi::KernelStringSlice name, const vector<DeltaMultiFileColumnDefinition> &children,
	                 idx_t expected);

	uintptr_t MakeFieldListImpl(uintptr_t capacity_hint);
	void AppendToList(uintptr_t id, ffi::KernelStringSlice name, DeltaMultiFileColumnDefinition &&child);
	vector<DeltaMultiFileColumnDefinition> TakeFieldList(uintptr_t id);
};

// RAII wrapper that returns ownership of a kernel pointer to kernel when it goes out of
// scope. Similar to std::unique_ptr. but does not define operator->() and does not require the
// kernel type to be complete.
template <typename KernelType>
struct UniqueKernelPointer {
	UniqueKernelPointer() : ptr(nullptr), free(nullptr) {
	}

	// Takes ownership of a pointer with associated deleter.
	UniqueKernelPointer(KernelType *ptr, void (*free)(KernelType *)) : ptr(ptr), free(free) {
	}

	// movable but not copyable
	UniqueKernelPointer(UniqueKernelPointer &&other) : ptr(other.ptr) {
		other.ptr = nullptr;
	}
	UniqueKernelPointer &operator=(UniqueKernelPointer &&other) {
		std::swap(ptr, other.ptr);
		std::swap(free, other.free);
		return *this;
	}
	UniqueKernelPointer(const UniqueKernelPointer &) = delete;
	UniqueKernelPointer &operator=(const UniqueKernelPointer &) = delete;

	~UniqueKernelPointer() {
		if (ptr && free) {
			free(ptr);
		}
	}

	KernelType *release() {
		auto copy = ptr;
		ptr = nullptr;
		return copy;
	}

	KernelType *get() const {
		return ptr;
	}

private:
	KernelType *ptr;
	void (*free)(KernelType *) = nullptr;
};

// Syntactic sugar around the different kernel types
template <typename KernelType, void (*DeleteFunction)(KernelType *)>
struct TemplatedUniqueKernelPointer : public UniqueKernelPointer<KernelType> {
	TemplatedUniqueKernelPointer() : UniqueKernelPointer<KernelType>() {};
	TemplatedUniqueKernelPointer(KernelType *ptr) : UniqueKernelPointer<KernelType>(ptr, DeleteFunction) {};
};

typedef TemplatedUniqueKernelPointer<ffi::SharedSnapshot, ffi::free_snapshot> KernelSnapshot;
typedef TemplatedUniqueKernelPointer<ffi::SharedExternEngine, ffi::free_engine> KernelExternEngine;
typedef TemplatedUniqueKernelPointer<ffi::SharedScan, ffi::free_scan> KernelScan;
typedef TemplatedUniqueKernelPointer<ffi::SharedScanMetadata, ffi::free_scan_metadata> KernelScanMetadata;
typedef TemplatedUniqueKernelPointer<ffi::StringSliceIterator, ffi::free_string_slice_data> KernelStringSliceIterator;
typedef TemplatedUniqueKernelPointer<ffi::SharedScanMetadataIterator, ffi::free_scan_metadata_iter>
    KernelScanDataIterator;
typedef TemplatedUniqueKernelPointer<ffi::ExclusiveUpdateTableTransaction, ffi::free_update_table_txn>
    KernelExclusiveTransaction;
typedef TemplatedUniqueKernelPointer<ffi::ExclusiveEngineData, ffi::free_engine_data> KernelEngineData;

template <typename KernelType, void (*DeleteFunction)(KernelType *)>
struct SharedKernelPointer;

// A reference to a SharedKernelPointer, only 1 can be handed out at the same time
template <typename KernelType, void (*DeleteFunction)(KernelType *)>
struct SharedKernelRef {
	friend struct SharedKernelPointer<KernelType, DeleteFunction>;

public:
	KernelType *GetPtr() {
		return owning_pointer.kernel_ptr.get();
	}
	~SharedKernelRef() {
		owning_pointer.lock.unlock();
	}

protected:
	SharedKernelRef(SharedKernelPointer<KernelType, DeleteFunction> &owning_pointer_p)
	    : owning_pointer(owning_pointer_p) {
		owning_pointer.lock.lock();
	}

protected:
	// The pointer that owns this ref
	SharedKernelPointer<KernelType, DeleteFunction> &owning_pointer;
};

// Wrapper around ffi objects to share between threads
template <typename KernelType, void (*DeleteFunction)(KernelType *)>
struct SharedKernelPointer {
	friend struct SharedKernelRef<KernelType, DeleteFunction>;

public:
	SharedKernelPointer(TemplatedUniqueKernelPointer<KernelType, DeleteFunction> unique_kernel_ptr)
	    : kernel_ptr(unique_kernel_ptr) {
	}
	SharedKernelPointer(KernelType *ptr) : kernel_ptr(ptr) {
	}
	SharedKernelPointer() {
	}

	SharedKernelPointer(SharedKernelPointer &&other) : SharedKernelPointer() {
		other.lock.lock();
		lock.lock();
		kernel_ptr = std::move(other.kernel_ptr);
		lock.lock();
		other.lock.lock();
	}

	// Returns a reference to the underlying kernel object. The SharedKernelPointer to this object will be locked for
	// the lifetime of this reference
	SharedKernelRef<KernelType, DeleteFunction> GetLockingRef() {
		return SharedKernelRef<KernelType, DeleteFunction>(*this);
	}

protected:
	TemplatedUniqueKernelPointer<KernelType, DeleteFunction> kernel_ptr;
	mutex lock;
};

typedef SharedKernelPointer<ffi::SharedSnapshot, ffi::free_snapshot> SharedKernelSnapshot;
struct DeltaTableFilters;

class PredicateVisitor : public ffi::EnginePredicate {
public:
	PredicateVisitor(const vector<DeltaMultiFileColumnDefinition> &columns,
	                 optional_ptr<const DeltaTableFilters> filters);

	ErrorData error_data;

private:
	unordered_map<string, optional_ptr<const ExpressionFilter>> column_filters;
	// Top-level column types, keyed by the same name as column_filters, used to reject filters whose subject is a bare
	// reference to a nested (struct/list/map) column - the path to the scalar leaf is not recoverable in that form.
	unordered_map<string, LogicalType> column_types;

	static uintptr_t VisitPredicate(PredicateVisitor *predicate, ffi::KernelExpressionVisitorState *state);

	uintptr_t VisitConstantFilter(const vector<string> &col_path, ExpressionType comparison_type, const Value &value,
	                              ffi::KernelExpressionVisitorState *state);
	uintptr_t VisitFilterExpression(const string &col_name, const Expression &expr,
	                                ffi::KernelExpressionVisitorState *state);

	uintptr_t VisitIsNull(const vector<string> &col_path, ffi::KernelExpressionVisitorState *state);
	uintptr_t VisitIsNotNull(const vector<string> &col_path, ffi::KernelExpressionVisitorState *state);

	uintptr_t VisitFilter(const string &col_name, const ExpressionFilter &filter,
	                      ffi::KernelExpressionVisitorState *state);
};

// Singleton class to forward logs to DuckDB
class LoggerCallback {
public:
	//! The Callback for the DuckDB setting to hook up Delta Kernel Logging to the DuckDB logger
	static void DuckDBSettingCallBack(ClientContext &context, SetScope scope, Value &parameter);

	//! Singleton GetInstance
	static LoggerCallback &GetInstance();
	static void Initialize(DatabaseInstance &db);
	static bool TryLog(const char *type_, LogLevel level, const string &msg);
	static void CallbackEvent(ffi::Event log_line);

	static LogLevel GetDuckDBLogLevel(ffi::Level);

protected:
	LoggerCallback() {
	}

	mutex lock;
	weak_ptr<DatabaseInstance> db;
	atomic<bool> enabled {false};
};

} // namespace duckdb
