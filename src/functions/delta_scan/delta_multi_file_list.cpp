#include "functions/delta_scan/delta_scan.hpp"
#include "functions/delta_scan/delta_multi_file_list.hpp"
#include "functions/delta_scan/delta_multi_file_reader.hpp"
#include "storage/delta_catalog.hpp"

#include "duckdb/common/local_file_system.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/operator/multiply.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/optimizer/filter_combiner.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/planner/table_filter.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/parser/constraint.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"

#include <regex>
#include <algorithm>
#include <cstdlib>

#include "duckdb/planner/constraints/bound_not_null_constraint.hpp"

namespace duckdb {

static string url_decode(string input) {
	string result;
	result.reserve(input.size());
	char ch;
	for (idx_t i = 0; i < input.length(); i++) {
		if (int(input[i]) == 37) {
			unsigned int ii;
			sscanf(input.substr(i + 1, 2).c_str(), "%x", &ii);
			ch = static_cast<char>(ii);
			result += ch;
			i += 2;
		} else {
			result += input[i];
		}
	}
	return result;
}

static string ParseAccountNameFromEndpoint(const string &endpoint) {
	if (!StringUtil::StartsWith(endpoint, "https://")) {
		return "";
	}
	auto result = endpoint.find('.', 8);
	if (result == endpoint.npos) {
		return "";
	}
	return endpoint.substr(8, result - 8);
}

static string parseFromConnectionString(const string &connectionString, const string &key) {
	std::regex pattern(key + "=([^;]+)(?=;|$)");
	std::smatch matches;
	if (std::regex_search(connectionString, matches, pattern) && matches.size() > 1) {
		// The second match ([1]) contains the access key
		return matches[1].str();
	}
	return "";
}

static ffi::ExclusiveEngineBuilder *CreateBuilder(ClientContext &context, const string &path) {
	ffi::ExclusiveEngineBuilder *builder;

	// For "regular" paths we early out with the default builder config
	if (!StringUtil::StartsWith(path, "s3://") && !StringUtil::StartsWith(path, "gcs://") &&
	    !StringUtil::StartsWith(path, "gs://") && !StringUtil::StartsWith(path, "r2://") &&
	    !StringUtil::StartsWith(path, "azure://") && !StringUtil::StartsWith(path, "az://") &&
	    !StringUtil::StartsWith(path, "abfs://") && !StringUtil::StartsWith(path, "abfss://")) {
		auto interface_builder_res =
		    ffi::get_engine_builder(KernelUtils::ToDeltaString(path), DuckDBEngineError::AllocateError);

		ffi::ExclusiveEngineBuilder *return_value;
		auto res = KernelUtils::TryUnpackResult(interface_builder_res, return_value);
		if (res.HasError()) {
			res.Throw();
		}
		// Use multi-threaded tokio executor (required for checkpoint support)
		return_value = ffi::builder_with_multithreaded_executor(return_value, 0, 0);
		return return_value;
	}

	string bucket;
	string path_in_bucket;
	string secret_type;

	if (StringUtil::StartsWith(path, "s3://")) {
		auto end_of_container = path.find('/', 5);

		if (end_of_container == string::npos) {
			throw IOException("Invalid s3 url passed to delta scan: %s", path);
		}
		bucket = path.substr(5, end_of_container - 5);
		path_in_bucket = path.substr(end_of_container);
		secret_type = "s3";
	} else if (StringUtil::StartsWith(path, "gcs://")) {
		auto end_of_container = path.find('/', 6);

		if (end_of_container == string::npos) {
			throw IOException("Invalid gcs url passed to delta scan: %s", path);
		}
		bucket = path.substr(6, end_of_container - 6);
		path_in_bucket = path.substr(end_of_container);
		secret_type = "gcs";
	} else if (StringUtil::StartsWith(path, "gs://")) {
		auto end_of_container = path.find('/', 5);

		if (end_of_container == string::npos) {
			throw IOException("Invalid gcs url passed to delta scan: %s", path);
		}
		bucket = path.substr(5, end_of_container - 5);
		path_in_bucket = path.substr(end_of_container);
		secret_type = "gcs";
	} else if (StringUtil::StartsWith(path, "r2://")) {
		auto end_of_container = path.find('/', 5);

		if (end_of_container == string::npos) {
			throw IOException("Invalid gcs url passed to delta scan: %s", path);
		}
		bucket = path.substr(5, end_of_container - 5);
		path_in_bucket = path.substr(end_of_container);
		secret_type = "r2";
	} else if ((StringUtil::StartsWith(path, "azure://")) || (StringUtil::StartsWith(path, "abfss://"))) {
		auto end_of_container = path.find('/', 8);

		if (end_of_container == string::npos) {
			throw IOException("Invalid azure url passed to delta scan: %s", path);
		}
		bucket = path.substr(8, end_of_container - 8);
		path_in_bucket = path.substr(end_of_container);
		secret_type = "azure";
	} else if (StringUtil::StartsWith(path, "az://")) {
		auto end_of_container = path.find('/', 5);

		if (end_of_container == string::npos) {
			throw IOException("Invalid azure url passed to delta scan: %s", path);
		}
		bucket = path.substr(5, end_of_container - 5);
		path_in_bucket = path.substr(end_of_container);
		secret_type = "azure";
	} else if (StringUtil::StartsWith(path, "abfs://")) {
		auto end_of_container = path.find('/', 7);

		if (end_of_container == string::npos) {
			throw IOException("Invalid azure url passed to delta scan: %s", path);
		}
		bucket = path.substr(8, end_of_container - 8);
		path_in_bucket = path.substr(end_of_container);
		secret_type = "azure";
	}

	auto &secret_manager = SecretManager::Get(context);
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	auto secret_match = secret_manager.LookupSecret(transaction, path, secret_type);
	// One reader over the matched secret, shared by the scheme decision below and the option mapping after it
	optional_ptr<const KeyValueSecret> matched_secret;
	unique_ptr<KeyValueSecretReader> matched_secret_reader;
	if (secret_match.HasMatch()) {
		matched_secret = &dynamic_cast<const KeyValueSecret &>(*secret_match.secret_entry->secret);
		matched_secret_reader = make_uniq<KeyValueSecretReader>(*matched_secret, *context.client_data->file_opener);
	}

	// A GCS bearer token only reaches object_store's native GCS store; the S3-compatible endpoint
	// has no bearer auth mode. So the credential decides the scheme: a bearer keeps gs://, while
	// HMAC interoperability keys and the no-secret case keep the existing s3:// rewrite.
	string bearer_token;
	if (secret_type == "gcs" && matched_secret_reader) {
		matched_secret_reader->TryGetSecretKey("bearer_token", bearer_token);
	}
	const bool gcs_bearer = !bearer_token.empty();

	// We need to substitute DuckDB's usage of s3 and r2 paths because delta kernel needs to just interpret them as s3
	// protocol servers. GCS goes the same way unless a bearer token sends it to the native store, where gcs:// has to
	// be spelled gs:// because that is the only form GoogleCloudStorageBuilder::with_url recognizes.
	string cleaned_path;
	if (StringUtil::StartsWith(path, "r2://")) {
		cleaned_path = "s3://" + path.substr(5);
	} else if (StringUtil::StartsWith(path, "gs://")) {
		cleaned_path = gcs_bearer ? path : "s3://" + path.substr(5);
	} else if (StringUtil::StartsWith(path, "gcs://")) {
		cleaned_path = (gcs_bearer ? string("gs://") : string("s3://")) + path.substr(6);
	} else {
		cleaned_path = path;
	}

	auto interface_builder_res =
	    ffi::get_engine_builder(KernelUtils::ToDeltaString(cleaned_path), DuckDBEngineError::AllocateError);

	auto res = KernelUtils::TryUnpackResult(interface_builder_res, builder);
	if (res.HasError()) {
		res.Throw();
	}

	// No secret: nothing left to do here!
	if (!secret_match.HasMatch()) {
		if (StringUtil::StartsWith(path, "r2://") || StringUtil::StartsWith(path, "gs://") ||
		    StringUtil::StartsWith(path, "gcs://")) {
			throw NotImplementedException(
			    "Can not scan a gcs:// gs:// or r2:// url without a secret providing its endpoint currently. Please "
			    "create an R2 or GCS secret containing the credentials for this endpoint and try again.");
		}

		// Use multi-threaded tokio executor (required for checkpoint support)
		builder = ffi::builder_with_multithreaded_executor(builder, 0, 0);
		return builder;
	}
	const auto &kv_secret = *matched_secret;
	auto &secret_reader = *matched_secret_reader;

	// Here you would need to add the logic for setting the builder options for Azure
	// This is just a placeholder and will need to be replaced with the actual logic
	// builder_with_option consumes the builder it is given and hands back the updated one; on error the
	// kernel has already dropped it, so the caller's handle is cleared rather than left dangling.
	auto set_option = [](ffi::ExclusiveEngineBuilder *&builder, const string &key, const string &value) {
		ffi::ExclusiveEngineBuilder *updated;
		auto err = KernelUtils::TryUnpackResult(
		    ffi::builder_with_option(builder, KernelUtils::ToDeltaString(key), KernelUtils::ToDeltaString(value)),
		    updated);
		if (err.HasError()) {
			builder = nullptr;
			err.Throw();
		}
		builder = updated;
	};

	if (gcs_bearer) {
		// GoogleConfigKey::BearerToken arrived in object_store 0.14 (kernel v0.30); older versions drop the unknown
		// key without an error, so the request goes out without the token: do not backport below kernel v0.30.
		// The token is static: it is the pre-issued OAuth token (as Unity Catalog vends for GCP), and nothing here
		// refreshes it when it expires.
		set_option(builder, "bearer_token", bearer_token);

		// ENDPOINT (an emulator or private endpoint) becomes the native store's base URL, with USE_SSL choosing the
		// scheme as on the S3 path. REGION and URL_STYLE mean nothing to the native GCS API (and may hold httpfs
		// defaults), so they are ignored.
		string endpoint;
		bool use_ssl = true;
		secret_reader.TryGetSecretKey("endpoint", endpoint);
		secret_reader.TryGetSecretKey("use_ssl", use_ssl);
		if (!endpoint.empty()) {
			if (!StringUtil::StartsWith(endpoint, "https://") && !StringUtil::StartsWith(endpoint, "http://")) {
				endpoint = (use_ssl ? "https://" : "http://") + endpoint;
			}
			if (StringUtil::StartsWith(endpoint, "http://")) {
				set_option(builder, "allow_http", "true");
			}
			set_option(builder, "google_base_url", endpoint);
		}
	} else if (secret_type == "s3" || secret_type == "gcs" || secret_type == "r2") {
		string key_id, secret, session_token, region, endpoint, url_style;
		bool use_ssl = true;
		secret_reader.TryGetSecretKey("key_id", key_id);
		secret_reader.TryGetSecretKey("secret", secret);
		secret_reader.TryGetSecretKey("session_token", session_token);
		secret_reader.TryGetSecretKey("region", region);
		secret_reader.TryGetSecretKey("endpoint", endpoint);
		secret_reader.TryGetSecretKey("url_style", url_style);
		secret_reader.TryGetSecretKey("use_ssl", use_ssl);

		if (key_id.empty() && secret.empty()) {
			set_option(builder, "skip_signature", "true");
		}

		if (!key_id.empty()) {
			set_option(builder, "aws_access_key_id", key_id);
		}
		if (!secret.empty()) {
			set_option(builder, "aws_secret_access_key", secret);
		}
		if (!session_token.empty()) {
			set_option(builder, "aws_session_token", session_token);
		}
		if (!endpoint.empty() && endpoint != "s3.amazonaws.com") {
			if (!StringUtil::StartsWith(endpoint, "https://") && !StringUtil::StartsWith(endpoint, "http://")) {
				if (use_ssl) {
					endpoint = "https://" + endpoint;
				} else {
					endpoint = "http://" + endpoint;
				}
			}

			if (StringUtil::StartsWith(endpoint, "http://")) {
				set_option(builder, "allow_http", "true");
			}
			set_option(builder, "aws_endpoint", endpoint);
		} else if (StringUtil::StartsWith(path, "gs://") || StringUtil::StartsWith(path, "gcs://")) {
			set_option(builder, "aws_endpoint", "https://storage.googleapis.com");
		}
		if (secret_type == "s3") {
			if (!url_style.empty() && url_style == "vhost") {
				set_option(builder, "aws_virtual_hosted_style_request", "true");
			}
		}
		set_option(builder, "aws_region", region);

	} else if (secret_type == "azure") {
		// azure seems to be super complicated as we need to cover duckdb azure plugin and delta RS builder
		// and both require different settings
		string connection_string, account_name, endpoint, client_id, client_secret, tenant_id, chain;
		secret_reader.TryGetSecretKey("connection_string", connection_string);
		secret_reader.TryGetSecretKey("account_name", account_name);
		secret_reader.TryGetSecretKey("endpoint", endpoint);
		secret_reader.TryGetSecretKey("client_id", client_id);
		secret_reader.TryGetSecretKey("client_secret", client_secret);
		secret_reader.TryGetSecretKey("tenant_id", tenant_id);
		secret_reader.TryGetSecretKey("chain", chain);

		if (!account_name.empty() && account_name == "onelake") {
			set_option(builder, "use_fabric_endpoint", "true");
		}

		auto provider = kv_secret.GetProvider();
		if (provider == "access_token") {
			// Authentication option 0:
			// https://docs.rs/object_store/latest/object_store/azure/enum.AzureConfigKey.html#variant.Token
			string access_token;
			secret_reader.TryGetSecretKey("access_token", access_token);
			if (access_token.empty()) {
				throw InvalidInputException("No access_token value not found in secret provider!");
			}
			set_option(builder, "bearer_token", access_token);
		} else if (provider == "credential_chain") {
			// Authentication option 1a: using the cli authentication
			if (chain.find("cli") != std::string::npos) {
				set_option(builder, "use_azure_cli", "true");
			}
			// Authentication option 1b: using a workload_identity w/ AZURE_FEDERATED_TOKEN_FILE
			// as required trigger. Fail if common vars client_id or tenant_id missing.
			// Explicitly forward workload identity vars so object_store selects
			// WorkloadIdentityOAuthProvider instead of falling back to IMDS
			if (chain.find("workload_identity") != std::string::npos) {
				auto env_fed_token = FileSystem::GetEnvVariable("AZURE_FEDERATED_TOKEN_FILE");
				auto env_client_id = FileSystem::GetEnvVariable("AZURE_CLIENT_ID");
				auto env_tenant_id = FileSystem::GetEnvVariable("AZURE_TENANT_ID");
				if (!env_fed_token.empty()) {
					if (env_client_id.empty() || env_tenant_id.empty()) {
						throw InvalidInputException("Azure workload_identity requires AZURE_CLIENT_ID and "
						                            "AZURE_TENANT_ID in environment.");
					} else {
						set_option(builder, "federated_token_file", env_fed_token);
						set_option(builder, "azure_client_id", env_client_id);
						set_option(builder, "azure_tenant_id", env_tenant_id);
					}
				}
			}
			// Authentication option 1c: non-cli credential chains will just "hope for the best" technically since we
			// are using the default credential chain provider duckDB and delta-kernel-rs should find the same auth
		} else if (!connection_string.empty() && connection_string != "NULL") {
			// Authentication option 2: a connection string based on account key
			auto account_key = parseFromConnectionString(connection_string, "AccountKey");
			account_name = parseFromConnectionString(connection_string, "AccountName");
			// Authentication option 2: a connection string based on account key
			if (!account_name.empty() && !account_key.empty()) {
				set_option(builder, "account_key", account_key);
			} else {
				// Authentication option 2b: a connection string based on SAS token
				endpoint = parseFromConnectionString(connection_string, "BlobEndpoint");
				if (account_name.empty()) {
					account_name = ParseAccountNameFromEndpoint(endpoint);
				}
				auto sas_token = parseFromConnectionString(connection_string, "SharedAccessSignature");
				if (!sas_token.empty()) {
					set_option(builder, "sas_token", sas_token);
				}
			}
		} else if (provider == "service_principal") {
			if (!client_id.empty()) {
				set_option(builder, "azure_client_id", client_id);
			}
			if (!client_secret.empty()) {
				set_option(builder, "azure_client_secret", client_secret);
			}
			if (!tenant_id.empty()) {
				set_option(builder, "azure_tenant_id", tenant_id);
			}
		} else {
			// Authentication option 3: no authentication, just an account name
			set_option(builder, "azure_skip_signature", "true");
		}
		// Set the use_emulator option for when the azurite test server is used
		if (account_name == "devstoreaccount1" || connection_string.find("devstoreaccount1") != string::npos) {
			set_option(builder, "use_emulator", "true");
		}
		if (!account_name.empty()) {
			set_option(builder, "account_name", account_name); // needed for delta RS builder
		}
		if (!endpoint.empty()) {
			set_option(builder, "azure_endpoint", endpoint);
		}
		set_option(builder, "container_name", bucket);
	}
	// Use multi-threaded tokio executor (required for checkpoint support)
	builder = ffi::builder_with_multithreaded_executor(builder, 0, 0);
	return builder;
}

KernelExternEngine CreateDeltaEngine(ClientContext &context, const string &path) {
	auto interface_builder = CreateBuilder(context, path);
	ffi::SharedExternEngine *engine;
	auto res = KernelUtils::TryUnpackResult(ffi::builder_build(interface_builder), engine);
	if (res.HasError()) {
		res.Throw();
	}
	return KernelExternEngine(engine);
}

struct KernelPartitionVisitorData {
	vector<string> partitions;
	ErrorData err_data;
};

static void KernelPartitionStringVisitor(ffi::NullableCvoid engine_context, ffi::KernelStringSlice slice) {
	auto data = static_cast<KernelPartitionVisitorData *>(engine_context);
	data->partitions.push_back(KernelUtils::FromDeltaString(slice));
}

//! `mapped`: the kernel names the field a value goes after by its physical name when the table uses column mapping
static unordered_map<idx_t, Value>
FindPartitionValues(ParsedExpression &transformation, const vector<DeltaMultiFileColumnDefinition> &cols, bool mapped) {
	if (transformation.Cast<FunctionExpression>().FunctionName() != "delta_kernel_transform_expression") {
		throw IOException("Unexpected function of root expression returned by delta kernel: %s",
		                  transformation.Cast<FunctionExpression>().FunctionName());
	}

	unordered_map<idx_t, Value> res;

	// Iterate the children of the transform
	for (auto &child : transformation.Cast<FunctionExpression>().GetArguments()) {
		auto &transform_op = child.GetExpression().Cast<FunctionExpression>();
		if (transform_op.FunctionName() != "delta_transform_op") {
			throw IOException("Unexpected function for delta_transform_op returned by delta kernel: %s",
			                  child.GetExpression().Cast<FunctionExpression>().FunctionName());
		}

		// kind: "prepend" | "field" | "append" (see MakeStructPatchOp in delta_utils.cpp).
		// keep_input/optional only apply to kind == "field".
		string kind;
		bool keep_input = false;
		bool optional = false;
		string field_name;
		bool has_field_name = false;
		vector<Value> values;

		for (auto &transform_op_child : transform_op.GetArguments()) {
			if (transform_op_child.GetExpression().GetExpressionType() == ExpressionType::COMPARE_EQUAL) {
				auto name = transform_op_child.GetExpression()
				                .Cast<ComparisonExpression>()
				                .Left()
				                .Cast<ColumnRefExpression>()
				                .GetName();
				auto &comparison = transform_op_child.GetExpression().Cast<ComparisonExpression>();
				Value value;
				if (!KernelUtils::TryGetLiteralValue(comparison.Right(), value)) {
					throw InternalException("Unexpected value for delta_transform_op returned by delta kernel: %s",
					                        transform_op_child.GetExpression().ToString());
				}

				if (name == "kind") {
					kind = value.ToString();
				} else if (name == "keep_input") {
					keep_input = value.GetValue<bool>();
				} else if (name == "optional") {
					optional = value.GetValue<bool>();
				} else if (name == "field_name") {
					if (!value.IsNull()) {
						field_name = value.ToString();
						has_field_name = true;
					}
				} else {
					throw InternalException("Unexpected name for delta_transform_op returned by delta kernel: %s",
					                        name);
				}
			} else {
				Value value;
				if (!KernelUtils::TryGetLiteralValue(transform_op_child.GetExpression(), value)) {
					throw NotImplementedException(
					    "Unexpected expression for delta_transform_op returned by delta kernel: %s",
					    transform_op_child.GetExpression().ToString());
				}
				values.push_back(std::move(value));
			}
		}

		/// |kind    |keep_input? |meaning|
		/// |-|-|-|
		/// |prepend |   *        | Prepend a (possibly empty) list of expressions to the output
		/// |append  |   *        | Append a (possibly empty) list of expressions to the output
		/// |field   |  YES       | Insert a (possibly empty) list of expressions after the named input field
		/// |field   |  NO        | Replace the named input field with a (possibly empty) list of expressions
		// TODO: broken for multiple transform expressions?
		idx_t index_to_insert = 0;
		if (kind == "append") {
			index_to_insert = cols.size();
		} else if (kind == "field" && has_field_name) {
			bool found = false;
			for (idx_t i = 0; i < cols.size(); ++i) {
				const auto &kernel_name =
				    mapped && !cols[i].physical_name.empty() ? cols[i].physical_name : cols[i].name.GetIdentifierName();
				if (StringUtil::CIEquals(field_name, kernel_name)) {
					index_to_insert = keep_input ? i + 1 : i;
					found = true;
					break;
				}
			}
			if (!found && optional) {
				continue;
			}
			// Kernel names a column of the table's own schema, so a miss means the names are compared in the wrong
			// vocabulary; carrying on would put the values on column 0 and leave their own columns NULL
			if (!found) {
				throw IOException("Delta kernel transform names column '%s', which is not in the table schema",
				                  field_name);
			}
		}

		for (idx_t i = 0; i < values.size(); ++i) {
			res[index_to_insert + i] = values[i];
		}
	}

	return res;
}

// True if the path starts with a URI scheme and "://" (RFC 3986: ALPHA *( ALPHA / DIGIT / "+" / "-" / "." )), e.g.
// "s3://", "abfss://" or "file://". Characters a relative add.path may hold before a ':' (like '=' or '/' in
// partition directories) are not allowed in a scheme, so those stay relative.
static bool HasUriScheme(const string &path) {
	auto pos = path.find("://");
	if (pos == string::npos || pos == 0 || !StringUtil::CharacterIsAlpha(path[0])) {
		return false;
	}
	for (idx_t i = 1; i < pos; i++) {
		auto c = path[i];
		if (!StringUtil::CharacterIsAlphaNumeric(c) && c != '+' && c != '-' && c != '.') {
			return false;
		}
	}
	return true;
}

void ScanDataCallBack::VisitCallbackInternal(ffi::NullableCvoid engine_context, ffi::KernelStringSlice path,
                                             int64_t size, int64_t mod_time, const ffi::Stats *stats,
                                             const ffi::CDvInfo *dv_info, const ffi::Expression *transform) {
	auto context = (ScanDataCallBack *)engine_context;
	auto &snapshot = context->snapshot;

	auto path_string = snapshot.GetPath();
	auto sub_path = KernelUtils::FromDeltaString(path);
	// add.path is relative to the table root, or an absolute path or URI (e.g. shallow clones, #74). "file:/abs" (no
	// "//") is the Hadoop spelling of a local absolute path.
	if ((StringUtil::StartsWith(sub_path, "/") && sub_path.find('/', 1) != std::string::npos) ||
	    HasUriScheme(sub_path) || StringUtil::StartsWith(sub_path, "file:/")) {
		path_string = sub_path;
	} else {
		StringUtil::RTrim(path_string, "/");
		path_string += "/" + sub_path;
	}
	path_string = url_decode(path_string);

	// First we append the file to our resolved files
	snapshot.resolved_files.emplace_back(DeltaMultiFileList::ToDuckDBPath(path_string));
	snapshot.metadata.emplace_back(make_uniq<DeltaFileMetaData>());

	D_ASSERT(snapshot.resolved_files.size() == snapshot.metadata.size());

	// Initialize the file metadata
	snapshot.metadata.back()->delta_snapshot_version = snapshot.version;
	snapshot.metadata.back()->file_number = snapshot.resolved_files.size() - 1;
	if (stats) {
		snapshot.metadata.back()->cardinality = stats->num_records;
	}

	if (dv_info->has_vector) {
		// Fetch the deletion vector
		auto selection_vector_res = ffi::selection_vector_from_dv(dv_info->info, snapshot.extern_engine.get(),
		                                                          KernelUtils::ToDeltaString(snapshot.root_path));

		ffi::KernelBoolSlice selection_vector;
		auto res = KernelUtils::TryUnpackResult(selection_vector_res, selection_vector);
		if (res.HasError()) {
			context->error = res;
			return;
		}
		if (selection_vector.ptr) {
			snapshot.metadata.back()->selection_vector = selection_vector;
			// true keeps a row, false deletes it, and rows past the end of the vector are kept
			for (idx_t i = 0; i < selection_vector.len; i++) {
				snapshot.metadata.back()->deleted_rows += !selection_vector.ptr[i];
			}
		}
	}

	// Lookup all columns for potential hits in the constant map
	if (transform) {
		auto parsed_transformation_expression = KernelExpressionVisitor::ToParsedExpression(transform);

		if (!parsed_transformation_expression) {
			context->error = ErrorData(ExceptionType::IO,
			                           "Failed to parse transformation expression from delta kernel: null returned");
			return;
		}
		if (parsed_transformation_expression->size() != 1 ||
		    parsed_transformation_expression->front()->GetExpressionType() != ExpressionType::FUNCTION) {
			context->error =
			    ErrorData(ExceptionType::IO,
			              "Failed to fetch partitions from delta kernel transform: Transform is unknown expression");
			return;
		}

		auto transform_partitions =
		    FindPartitionValues(*(*parsed_transformation_expression)[0], snapshot.global_columns,
		                        snapshot.column_mapping_mode != DeltaColumnMappingMode::NONE);

		identifier_map_t<Value> constant_map;
		for (idx_t i = 0; i < snapshot.partitions.size(); ++i) {
			const auto &partition_id = context->snapshot.partition_ids[i];
			const auto &partition_name = context->snapshot.partitions[i];

			constant_map[Identifier(partition_name)] = transform_partitions[partition_id];
		}
		snapshot.metadata.back()->partition_map = std::move(constant_map);
		snapshot.metadata.back()->transform_expression =
		    std::move(parsed_transformation_expression); // FIXME: currently not used
	} else {
		if (!snapshot.partitions.empty()) {
			context->error = ErrorData(ExceptionType::IO,
			                           "Failed to fetch partitions from delta kernel transform! Transform is empty");
			return;
		}
	}
}

void ScanDataCallBack::VisitCallback(ffi::NullableCvoid engine_context, ffi::KernelStringSlice path, int64_t size,
                                     int64_t mod_time, const ffi::Stats *stats, const ffi::CDvInfo *dv_info,
                                     const ffi::Expression *transform, const ffi::CStringMap *partition_values) {
	try {
		return VisitCallbackInternal(engine_context, path, size, mod_time, stats, dv_info, transform);
	} catch (std::runtime_error &e) {
		auto context = (ScanDataCallBack *)engine_context;
		context->error = ErrorData(e);
	}
}

void ScanDataCallBack::VisitData(ffi::NullableCvoid engine_context,
                                 ffi::Handle<ffi::SharedScanMetadata> scan_metadata_raw) {
	// scan_metadata_next transfers ownership; visit_scan_metadata only borrows it.
	KernelScanMetadata scan_metadata(scan_metadata_raw);
	auto scandata_cb = static_cast<ScanDataCallBack *>(engine_context);
	auto res = ffi::visit_scan_metadata(scan_metadata.get(), scandata_cb->snapshot.extern_engine.get(), engine_context,
	                                    VisitCallback);
	bool ok;
	auto err = KernelUtils::TryUnpackResult(res, ok);
	if (err.HasError()) {
		scandata_cb->error = err;
	}
}

DeltaMultiFileList::DeltaMultiFileList(ClientContext &context_p, const string &path_p, idx_t version_p,
                                       optional_ptr<const DeltaMultiFileList> previous)
    : SimpleMultiFileList({ToDeltaPath(path_p)}), version(version_p) {
	// delta-kernel resolves the table location using its own file and HTTP I/O, outside of the file systems of DuckDB,
	// so check the file access settings here before that happens
	if (!DBConfig::GetConfig(context_p).CanAccessFile(ToDuckDBPath(path_p), FileType::FILE_TYPE_DIR)) {
		throw PermissionException("Cannot access \"%s\" - file system operations are disabled by configuration",
		                          path_p);
	}
	unique_lock<mutex> lck(lock);

	if (previous) {
		old_snapshot = previous->snapshot;
	}
	client_ctx = weak_ptr<ClientContext>(context_p.shared_from_this());
}

string DeltaMultiFileList::GetPath() const {
	return paths[0].path;
}

string DeltaMultiFileList::ToDuckDBPath(const string &raw_path) {
	// "file://localhost/abs" names the local "/abs"
	if (StringUtil::StartsWith(raw_path, "file://localhost/")) {
		return raw_path.substr(16);
	}
	// "file:///abs" (empty host); any other host keeps its old mapping, "file://host/abs" -> "host/abs"
	if (StringUtil::StartsWith(raw_path, "file://")) {
		return raw_path.substr(7);
	}
	// "file:/abs", the Hadoop spelling
	if (StringUtil::StartsWith(raw_path, "file:/")) {
		return raw_path.substr(5);
	}
	return raw_path;
}

string DeltaMultiFileList::ToDeltaPath(const string &raw_path) {
	string path;
	if (StringUtil::StartsWith(raw_path, "./")) {
		LocalFileSystem fs;
		path = fs.JoinPath(fs.GetWorkingDirectory(), raw_path.substr(2));
		path = "file://" + path;
	} else {
		path = raw_path;
	}

	// Paths always end in a slash (kernel likes it that way for now)
	if (path[path.size() - 1] != '/') {
		path = path + '/';
	}

	return path;
}

//! Only a bare "char(n)"/"varchar(n)" bounds the field itself. Anything else wraps the width in a nested type, and
//! stays unset so callers refuse the write instead of ignoring the bound.
static optional_idx ParseCharVarcharWidth(const string &declared_type) {
	auto lower = StringUtil::Lower(declared_type);
	string prefix;
	if (StringUtil::StartsWith(lower, "char(")) {
		prefix = "char(";
	} else if (StringUtil::StartsWith(lower, "varchar(")) {
		prefix = "varchar(";
	} else {
		return optional_idx();
	}
	if (lower.back() != ')') {
		return optional_idx();
	}
	auto digits = lower.substr(prefix.size(), lower.size() - prefix.size() - 1);
	if (digits.empty()) {
		return optional_idx();
	}
	for (const auto c : digits) {
		if (!StringUtil::CharacterIsDigit(c)) {
			return optional_idx();
		}
	}
	idx_t width;
	if (!TryCast::Operation<string_t, idx_t>(string_t(digits), width) || width == 0) {
		return optional_idx();
	}
	return optional_idx(width);
}

static bool HasNestedCharVarcharType(const vector<DeltaMultiFileColumnDefinition> &columns) {
	for (auto &col : columns) {
		if (!col.char_varchar_type.empty() || HasNestedCharVarcharType(col.children)) {
			return true;
		}
	}
	return false;
}

static void ExtractStringWidthBounds(vector<DeltaStringWidthBound> &bounds,
                                     const vector<DeltaMultiFileColumnDefinition> &columns) {
	for (idx_t col_id = 0; col_id < columns.size(); col_id++) {
		auto &col = columns[col_id];
		auto nested = HasNestedCharVarcharType(col.children);
		if (col.char_varchar_type.empty() && !nested) {
			continue;
		}

		DeltaStringWidthBound bound;
		bound.column_index = col_id;
		bound.declared_type = col.char_varchar_type;
		if (!nested && col.type.id() == LogicalTypeId::VARCHAR) {
			bound.max_length = ParseCharVarcharWidth(col.char_varchar_type);
		}
		bounds.push_back(std::move(bound));
	}
}

static void ExtractNotNullConstraints(vector<NestedNotNullConstraint> &constraints,
                                      const vector<DeltaMultiFileColumnDefinition> &columns,
                                      idx_t index = DConstants::INVALID_INDEX, const string &parent_path = "") {
	idx_t col_id = 0;
	for (auto &col : columns) {
		// Traverse struct
		// Quoted as the parquet writer names stats paths, an inner quote doubled
		auto quoted = "\"" + StringUtil::Replace(col.name.GetIdentifierName(), "\"", "\"\"") + "\"";
		string field_path = parent_path.empty() ? quoted : parent_path + "." + quoted;
		idx_t index_to_set = index == DConstants::INVALID_INDEX ? col_id++ : index;

		if (!col.nullable) {
			constraints.push_back(NestedNotNullConstraint(LogicalIndex(index_to_set), field_path));
		}

		if (col.type.id() == LogicalTypeId::STRUCT) {
			ExtractNotNullConstraints(constraints, col.children, index_to_set, field_path);
		}
	}
}

static bool ExtractHasNullConstraintsInArrays(const vector<DeltaMultiFileColumnDefinition> &columns,
                                              bool in_array = false) {
	for (auto &col : columns) {
		if (col.type.id() == LogicalTypeId::ARRAY || col.type.id() == LogicalTypeId::LIST) {
			if (!col.nullable) {
				return true;
			}
		}

		// Traverse nested types
		if (col.type.id() == LogicalTypeId::STRUCT || col.type.id() == LogicalTypeId::MAP ||
		    col.type.id() == LogicalTypeId::LIST || col.type.id() == LogicalTypeId::ARRAY) {
			if (ExtractHasNullConstraintsInArrays(col.children, true)) {
				return true;
			}
		}
	}

	return false;
}

void DeltaMultiFileList::Bind(vector<LogicalType> &return_types, vector<Identifier> &names) {
	unique_lock<mutex> lck(lock);

	if (have_bound) {
		for (const auto &field : global_columns) {
			names.push_back(Identifier(field.name));
			return_types.push_back(field.type);
		}
		return;
	}

	EnsureSnapshotInitialized();

	vector<DeltaMultiFileColumnDefinition> visited_schema;
	{
		auto snapshot_ref = snapshot->GetLockingRef();
		visited_schema =
		    KernelSchemaVisitor::ToColumnDefinitions(extern_engine.get(), snapshot_ref.GetPtr(), column_mapping_mode);
	}

	for (const auto &field : visited_schema) {
		names.push_back(Identifier(field.name));
		return_types.push_back(field.type);
	}

	// Store the bound names for resolving the complex filter pushdown later
	have_bound = true;

	ExtractNotNullConstraints(this->not_null_constraints, visited_schema);
	has_null_constraints_in_arrays = ExtractHasNullConstraintsInArrays(visited_schema);
	ExtractStringWidthBounds(this->string_width_bounds, visited_schema);

	this->global_columns = std::move(visited_schema);
}

OpenFileInfo DeltaMultiFileList::GetFileInternal(idx_t i) const {
	EnsureScanInitialized();

	// We already have this file
	if (i < resolved_files.size()) {
		return resolved_files[i];
	}

	if (files_exhausted) {
		return OpenFileInfo();
	}

	ScanDataCallBack callback_context(*this);

	while (i >= resolved_files.size()) {
		auto have_scan_data_res =
		    ffi::scan_metadata_next(scan_data_iterator.get(), &callback_context, ScanDataCallBack::VisitData);

		if (callback_context.error.HasError()) {
			callback_context.error.Throw();
		}

		bool have_scan_data;
		auto scan_data_res = KernelUtils::TryUnpackResult<bool>(have_scan_data_res, have_scan_data);
		if (scan_data_res.HasError()) {
			throw IOException("Failed to unpack scan data from kernel: %s", scan_data_res.RawMessage());
		}

		// kernel has indicated that we have no more data to scan
		if (!have_scan_data) {
			files_exhausted = true;
			return OpenFileInfo();
		}
	}

	return resolved_files[i];
}

idx_t DeltaMultiFileList::GetTotalFileCountInternal() const {
	idx_t i = resolved_files.size();
	while (!GetFileInternal(i).path.empty()) {
		i++;
	}
	return resolved_files.size();
}

OpenFileInfo DeltaMultiFileList::GetFile(idx_t i) const {
	// TODO: profile this: we should be able to use atomics here to optimize
	unique_lock<mutex> lck(lock);
	return GetFileInternal(i);
}

// Kernel refuses a catalog-managed table without max_catalog_version -- its newest commit may be
// catalog-tracked and not yet backfilled. Catch that kernel/API error, and rephrase it for users.
ffi::Handle<ffi::SharedSnapshot>
DeltaMultiFileList::BuildSnapshot(ffi::Handle<ffi::ExclusiveSnapshotBuilder> builder) const {
	ffi::Handle<ffi::SharedSnapshot> built;
	auto res = KernelUtils::TryUnpackResult(ffi::snapshot_builder_build(builder), built);
	if (res.HasError()) {
		if (KernelUtils::IsMissingMaxCatalogVersion(res)) {
			throw InvalidInputException(
			    "Table at '%s' is a catalog-managed Delta table: reading it directly from storage would skip "
			    "commits that are only tracked by the catalog. Attach the catalog that owns it instead (e.g. "
			    "ATTACH '<catalog>' AS <name> (TYPE unity_catalog)) and query it through that catalog.",
			    paths[0].path);
		}
		res.Throw();
	}
	return built;
}

// req: this.lock must already be owned
ffi::Handle<ffi::ExclusiveSnapshotBuilder> DeltaMultiFileList::CreateSnapshotBuilder(ffi::KernelStringSlice path_slice,
                                                                                     idx_t target_version,
                                                                                     bool &using_incremental) const {
	ffi::Handle<ffi::ExclusiveSnapshotBuilder> builder;
	using_incremental = false;

	if (old_snapshot) {
		auto old_snapshot_ref = old_snapshot->GetLockingRef();
		auto old_version = ffi::version(old_snapshot_ref.GetPtr());
		if (target_version == DConstants::INVALID_INDEX || target_version >= old_version) {
			// Going forward (or HEAD): use old snapshot as hint
			using_incremental = true;
			builder =
			    TryUnpackKernelResult(ffi::get_snapshot_builder_from(old_snapshot_ref.GetPtr(), extern_engine.get()));
		} else {
			// Going backward: kernel rejects builder_from for older versions
			builder = TryUnpackKernelResult(ffi::get_snapshot_builder(path_slice, extern_engine.get()));
		}
	} else {
		builder = TryUnpackKernelResult(ffi::get_snapshot_builder(path_slice, extern_engine.get()));
	}

	if (target_version != DConstants::INVALID_INDEX) {
		builder = ffi::snapshot_builder_with_version(builder, target_version);
	}
	if (delta_log_path) {
		builder = TryUnpackKernelResult(ffi::snapshot_builder_with_log_tail(builder, delta_log_path->GetFFIPtr()));
	}
	if (max_catalog_version >= 0) {
		builder = ffi::snapshot_builder_with_max_catalog_version(builder, static_cast<uint64_t>(max_catalog_version));
	}

	return builder;
}

idx_t DeltaMultiFileList::VersionAsOf(ClientContext &context, SharedKernelSnapshot &head,
                                      ffi::KernelStringSlice path_slice, int64_t timestamp_ms) const {
	DeltaRejectFutureTimestamp(context, timestamp_ms);

	idx_t head_version;
	ffi::FfiCommitAt commit;
	{
		auto head_ref = head.GetLockingRef();
		head_version = ffi::version(head_ref.GetPtr());
		commit = TryUnpackKernelResult(ffi::latest_version_as_of(head_ref.GetPtr(), extern_engine.get(), timestamp_ms,
		                                                         ffi::FfiHistoryCommitType::Recreatable));
	}
	auto resolved = static_cast<idx_t>(commit.version);

	// The commit's own timestamp is what makes this readable after the fact: it is the gap between what
	// was asked for and what was read, and it says whether the table has in-commit timestamps (exact)
	// or is falling back to file modification times (approximate).
	DUCKDB_LOG_INTERNAL(context, "delta.TimeTravel", LogLevel::LOG_DEBUG,
	                    "Timestamp %s resolved to version %s committed at %s; head is version %s for '%s'",
	                    DeltaFormatEpochMs(timestamp_ms), to_string(resolved), DeltaFormatEpochMs(commit.timestamp),
	                    to_string(head_version), string(path_slice.ptr, path_slice.len));
	return resolved;
}

// req: this.lock must already be owned
idx_t DeltaMultiFileList::ResolveTimestamp(ClientContext &context, ffi::KernelStringSlice path_slice,
                                           int64_t timestamp_ms) const {
	// Refused here as well as in VersionAsOf, so a timestamp the table cannot have reached costs no listing.
	DeltaRejectFutureTimestamp(context, timestamp_ms);

	// The kernel searches the version range the snapshot spans, so a HEAD snapshot has to exist before
	// the timestamp can name anything. Seeded from old_snapshot when there is one, so this reads only
	// the commits after it rather than replaying the whole log.
	bool using_incremental = false;
	auto head_builder = CreateSnapshotBuilder(path_slice, DConstants::INVALID_INDEX, using_incremental);
	DUCKDB_LOG_INTERNAL(context, "delta.DeltaMultiFileList", LogLevel::LOG_DEBUG,
	                    "Loading snapshot for '%s': version=HEAD, log_tail=%s, incremental=%s",
	                    string(path_slice.ptr, path_slice.len), delta_log_path ? "true" : "false",
	                    using_incremental ? "true" : "false");
	auto head = make_shared_ptr<SharedKernelSnapshot>(BuildSnapshot(head_builder));

	auto resolved = VersionAsOf(context, *head, path_slice, timestamp_ms);
	if (resolved == ffi::version(head->GetLockingRef().GetPtr())) {
		snapshot = std::move(head);
	}
	return resolved;
}

idx_t DeltaMultiFileList::ResolveTimestampWithin(ClientContext &context, timestamp_tz_t timestamp) const {
	unique_lock<mutex> lck(lock);
	EnsureSnapshotInitialized();
	auto path_slice = KernelUtils::ToDeltaString(paths[0].path);
	return VersionAsOf(context, *snapshot, path_slice, DeltaTimestampToEpochMs(timestamp));
}

void DeltaMultiFileList::InitializeSnapshot() const {
	// D_ASSERT(lock.is_locked())  -- no such check available; could use recursive mutex
	D_ASSERT(!client_ctx.expired());
	auto client_ctx_shared = client_ctx.lock();
	auto path_slice = KernelUtils::ToDeltaString(paths[0].path);

	extern_engine = CreateDeltaEngine(*client_ctx_shared, paths[0].path);

	if (!snapshot && has_requested_timestamp) {
		version = ResolveTimestamp(*client_ctx_shared, path_slice, requested_timestamp_ms);
	}

	if (!snapshot) {
		bool using_incremental = false;
		auto builder = CreateSnapshotBuilder(path_slice, version, using_incremental);

		DUCKDB_LOG_INTERNAL(*client_ctx_shared, "delta.DeltaMultiFileList", LogLevel::LOG_DEBUG,
		                    "Loading snapshot for '%s': version=%s, log_tail=%s, incremental=%s",
		                    string(path_slice.ptr, path_slice.len),
		                    version == DConstants::INVALID_INDEX ? "HEAD" : to_string(version),
		                    delta_log_path ? "true" : "false", using_incremental ? "true" : "false");
		snapshot = make_shared_ptr<SharedKernelSnapshot>(BuildSnapshot(builder));

		auto snapshot_ref = snapshot->GetLockingRef();
		if (version == DConstants::INVALID_INDEX) {
			this->version = ffi::version(snapshot_ref.GetPtr());
		} else if (ffi::version(snapshot_ref.GetPtr()) != version) {
			throw InvalidInputException("Snapshot version does not match requested version");
		}
	}

	{
		auto snapshot_ref = snapshot->GetLockingRef();
		column_mapping_mode = KernelUtils::ReadColumnMappingMode(snapshot_ref.GetPtr());
	}
	initialized_snapshot = true;
}

void DeltaMultiFileList::InitializeScan() const {
	auto snapshot_ref = snapshot->GetLockingRef();

	// Create Scan
	PredicateVisitor visitor(global_columns, &table_filters);
	scan = TryUnpackKernelResult(ffi::scan(snapshot_ref.GetPtr(), extern_engine.get(), &visitor, nullptr));

	if (visitor.error_data.HasError()) {
		throw IOException("Failed to initialize Scan for Delta table at '%s'. Original error: '%s'", paths[0].path,
		                  visitor.error_data.Message());
	}

	// Get table path
	auto ptr = ffi::scan_table_root(scan.get(), [](ffi::KernelStringSlice kernel_str) -> ffi::NullableCvoid {
		string *test = new string;
		*test = KernelUtils::FromDeltaString(kernel_str);
		return test;
	});
	root_path = *static_cast<string *>(ptr);
	delete static_cast<string *>(ptr);

	// Create scan data iterator
	scan_data_iterator = TryUnpackKernelResult(ffi::scan_metadata_iter_init(extern_engine.get(), scan.get()));

	// Load partitions
	auto partition_count = ffi::get_partition_column_count(snapshot_ref.GetPtr());
	if (partition_count > 0) {
		KernelStringSliceIterator string_slice_iterator(ffi::get_partition_columns(snapshot_ref.GetPtr()));

		KernelPartitionVisitorData data;
		while (string_slice_next(string_slice_iterator.get(), &data, KernelPartitionStringVisitor)) {
		}
		partitions = data.partitions;

		for (auto &partition : partitions) {
			for (idx_t i = 0; i < global_columns.size(); i++) {
				if (partition == global_columns[i].name) {
					partition_ids.push_back(i);
					break;
				}
			}
		}

		if (partitions.size() != partition_ids.size()) {
			throw IOException("Failed to map partitions to columns");
		}
	}

	lazy_loaded_schema =
	    KernelSchemaVisitor::ToColumnDefinitions(extern_engine.get(), scan.get(), true, column_mapping_mode);
	resolve_by_field_id = DeltaMultiFileColumnDefinition::ResolveByFieldId(lazy_loaded_schema, column_mapping_mode);

	DeltaMultiFileColumnDefinition::Print(lazy_loaded_schema, "lazy_loaded_schema");

	initialized_scan = true;
}

void DeltaMultiFileList::EnsureSnapshotInitialized() const {
	if (!initialized_snapshot) {
		InitializeSnapshot();
	}
}

void DeltaMultiFileList::EnsureScanInitialized() const {
	EnsureSnapshotInitialized();
	if (!initialized_scan) {
		InitializeScan();
	}
}

unique_ptr<DeltaMultiFileList> DeltaMultiFileList::PushdownInternal(ClientContext &context, TableFilterSet &new_filters,
                                                                    const vector<ColumnIndex> &column_indexes) const {
	auto filtered_list = make_uniq<DeltaMultiFileList>(context, paths[0].path, version);

	DeltaTableFilters result_filter_set;

	// Add pre-existing filters
	for (auto &entry : table_filters) {
		result_filter_set.PushFilter(entry.first, entry.second->Copy());
	}

	// Add new filters
	for (auto &entry : new_filters) {
		auto &column_index = column_indexes[entry.GetIndex()];
		// A filter on an extracted field names only the top-level column, and would replace the field-path form
		// of the same filter that an earlier pass already pushed
		if (column_index.IsPushdownExtract()) {
			continue;
		}
		auto column_id = column_index.GetPrimaryIndex();
		if (column_id < global_columns.size()) {
			auto &filter =
			    ExpressionFilter::GetExpressionFilter(entry.Filter(), "DeltaMultiFileList::PushdownInternal");
			result_filter_set.PushFilter(column_id, filter.Copy());
		}
	}

	// TODO clean up this mess with a copy constructor?

	filtered_list->table_filters = std::move(result_filter_set);
	filtered_list->global_columns = global_columns;
	filtered_list->lazy_loaded_schema = lazy_loaded_schema;

	// Copy over the snapshot, this avoids reparsing metadata
	{
		unique_lock<mutex> lck(lock);
		filtered_list->snapshot = snapshot;
	}

	return filtered_list;
}

static DeltaFilterPushdownMode GetDeltaFilterPushdownMode(ClientContext &context, const MultiFileOptions &options) {
	auto res = options.custom_options.find("pushdown_filters");
	if (res != options.custom_options.end()) {
		auto str = res->second.GetValue<string>();
		return DeltaEnumUtils::FromString(str);
	}

	return DEFAULT_PUSHDOWN_MODE;
}
unique_ptr<MultiFileList> DeltaMultiFileList::ComplexFilterPushdown(ClientContext &context,
                                                                    const MultiFileOptions &options,
                                                                    MultiFilePushdownInfo &info,
                                                                    vector<unique_ptr<Expression>> &filters) const {
	auto pushdown_mode = GetDeltaFilterPushdownMode(context, options);
	if (pushdown_mode == DeltaFilterPushdownMode::NONE || pushdown_mode == DeltaFilterPushdownMode::DYNAMIC_ONLY) {
		return nullptr;
	}

	FilterCombiner combiner(context);

	if (filters.empty()) {
		return nullptr;
	}

	for (auto riter = filters.rbegin(); riter != filters.rend(); ++riter) {
		combiner.AddFilter(riter->get()->Copy());
	}

	vector<FilterPushdownResult> pushdown_results;
	auto filter_set = combiner.GenerateTableScanFilters(info.column_indexes, pushdown_results);
	if (!filter_set.HasFilters()) {
		return nullptr;
	}

	auto filtered_list = PushdownInternal(context, filter_set, info.column_indexes);

	ReportFilterPushdown(context, *filtered_list, info.column_ids, "constant", info);

	return std::move(filtered_list);
}

void DeltaMultiFileList::ReportFilterPushdown(ClientContext &context, DeltaMultiFileList &new_list,
                                              const vector<column_t> &column_ids, const char *pushdown_type,
                                              optional_ptr<MultiFilePushdownInfo> mfr_info) const {
	auto &logger = Logger::Get(context);
	auto log_level = LogLevel::LOG_INFO;
	auto delta_log_type = "delta.FilterPushdown";

	// This function both reports the filter pushdown to the explain output (regular pushdown only) and the logger (both
	// regular and dynamic)
	bool should_log = logger.ShouldLog(delta_log_type, log_level);
	bool should_report_explain_output = mfr_info != nullptr && QueryProfiler::Get(context).IsEnabled();

	// We should neither log, nor report explain output: we're done here!
	if (!should_report_explain_output && !should_log) {
		return;
	}

	Value result;
	if (!context.TryGetCurrentSetting("delta_scan_explain_files_filtered", result)) {
		throw InternalException("Failed to find 'delta_scan_explain_files_filtered' option!");
	}
	bool delta_scan_explain_files_filtered = result.GetValue<bool>();

	// Report the filter counts
	idx_t old_total = DConstants::INVALID_INDEX;
	idx_t new_total = DConstants::INVALID_INDEX;
	if (delta_scan_explain_files_filtered) {
		// FIXME: This weird call is due to the MultiFileReader::GetTotalFileCount method being non const: API should be
		// reworked to clean this up
		{
			unique_lock<mutex> lck(lock);
			EnsureScanInitialized();
			old_total = GetTotalFileCountInternal();
		}
		new_total = new_list.GetTotalFileCount();

		if (should_report_explain_output) {
			// Filter pushdown can run multiple times for one query (e.g. RemoveUnusedColumns re-runs it on the
			// already-filtered list), so old_total shrinks across passes. Keep the largest (the true pre-filter total).
			if (!mfr_info->extra_info.total_files.IsValid() ||
			    old_total > mfr_info->extra_info.total_files.GetIndex()) {
				mfr_info->extra_info.total_files = old_total;
			}

			// Likewise keep the smallest post-filter count across passes (the most files skipped).
			if (!mfr_info->extra_info.filtered_files.IsValid() ||
			    new_total < mfr_info->extra_info.filtered_files.GetIndex()) {
				mfr_info->extra_info.filtered_files = new_total;
			}
		}
	}

	// Collect a filter set's rendered strings, sorted for deterministic output (the underlying map is unordered).
	auto collect_filter_strings = [&](const DeltaTableFilters &tf) {
		vector<string> result;
		for (auto &entry : tf) {
			auto column_id = entry.first;
			if (column_id < global_columns.size()) {
				result.push_back(entry.second->ToString(global_columns[column_id].name.GetIdentifierName()));
			}
		}
		std::sort(result.begin(), result.end());
		return result;
	};

	auto to_value_list = [](const vector<string> &strings) {
		vector<Value> values;
		for (auto &s : strings) {
			values.push_back(Value(s));
		}
		return Value::LIST(LogicalType::VARCHAR, values);
	};

	// Report the pre- and post-pushdown filters
	auto old_filters_value = to_value_list(collect_filter_strings(table_filters));
	auto new_filter_strings = collect_filter_strings(new_list.table_filters);
	auto filters_value = to_value_list(new_filter_strings);

	if (should_report_explain_output) {
		string files_string;
		for (auto &filter : new_filter_strings) {
			files_string += filter + "\n";
		}
		mfr_info->extra_info.file_filters = files_string.substr(0, files_string.size() - 1);
	}

	if (should_log) {
		child_list_t<Value> struct_fields;
		struct_fields.emplace_back("path", Value(GetPath()));
		struct_fields.emplace_back("type", Value(pushdown_type));
		struct_fields.emplace_back("filters_before", old_filters_value);
		struct_fields.emplace_back("filters_after", filters_value);
		if (new_total != DConstants::INVALID_INDEX) {
			struct_fields.emplace_back("files_before", Value::BIGINT(old_total));
			struct_fields.emplace_back("files_after", Value::BIGINT(new_total));
		}
		auto struct_value = Value::STRUCT(struct_fields);
		logger.WriteLog(delta_log_type, log_level, struct_value.ToString());
	}
}

//! True if the dynamic pushdown can skip `filter` because it matches the one already pushed down for its column.
//! This is a pruning-only heuristic, a workaround for a core limitation.
//! ExpressionFilter::Equals ends in ScalarFunctionCallbacks::operator==, which compares callback pointers. The
//! comparisons that this extension's FilterCombiner builds in the constant pushdown point at this extension's copy of
//! the comparison callbacks, while the scan hands over the same filters with the host's copy, so Equals is false for
//! identical filters. Fall back to the rendered filter: ExpressionFilter::DebugToString also prints the child of an
//! optional filter, which the plain expression rendering hides in bind data. The rendering could still collide for
//! filters that differ only in data it does not print; then this pass misses some file pruning, but the scan keeps
//! its row filters, so the rows returned do not change.
static bool IsSamePushedDownFilter(const ExpressionFilter &filter, const ExpressionFilter &pushed_down) {
	if (filter.Equals(pushed_down)) {
		return true;
	}
	return filter.column_indexes == pushed_down.column_indexes &&
	       filter.expr->GetReturnType() == pushed_down.expr->GetReturnType() &&
	       filter.DebugToString() == pushed_down.DebugToString();
}

unique_ptr<MultiFileList>
DeltaMultiFileList::DynamicFilterPushdown(MultiFileDynamicPushdownInfo &dynamic_pushdown_info) const {
	auto &options = dynamic_pushdown_info.options;
	auto &names = dynamic_pushdown_info.column_names;
	auto &types = dynamic_pushdown_info.column_types;
	auto &column_ids = dynamic_pushdown_info.column_ids;
	auto &context = dynamic_pushdown_info.context;
	auto &filters = dynamic_pushdown_info.filters;

	auto pushdown_mode = GetDeltaFilterPushdownMode(context, options);
	if (pushdown_mode == DeltaFilterPushdownMode::NONE || pushdown_mode == DeltaFilterPushdownMode::CONSTANT_ONLY) {
		return nullptr;
	}

	if (!filters.HasFilters()) {
		return nullptr;
	}

	TableFilterSet filters_copy;
	for (auto &entry : filters) {
		auto proj_id = entry.GetIndex();
		auto &filter =
		    ExpressionFilter::GetExpressionFilter(entry.Filter(), "DeltaMultiFileList::DynamicFilterPushdown");
		if (dynamic_pushdown_info.column_indexes[proj_id].IsPushdownExtract()) {
			continue;
		}
		auto column_id = column_ids[proj_id];
		auto previously_pushed_down_filter = table_filters.TryGetFilterByColumnIndex(column_id);
		if (previously_pushed_down_filter && IsSamePushedDownFilter(filter, *previously_pushed_down_filter)) {
			// Skip filters that we already have pushed down
			continue;
		}
		filters_copy.PushFilter(proj_id, filter.Copy());
	}

	if (filters_copy.HasFilters()) {
		auto new_snap = PushdownInternal(context, filters_copy, dynamic_pushdown_info.column_indexes);
		ReportFilterPushdown(context, *new_snap, column_ids, "dynamic", nullptr);
		return std::move(new_snap);
	}

	return nullptr;
}

vector<OpenFileInfo> DeltaMultiFileList::GetAllFiles() const {
	unique_lock<mutex> lck(lock);
	idx_t i = resolved_files.size();
	// TODO: this can probably be improved
	while (!GetFileInternal(i).path.empty()) {
		i++;
	}
	return resolved_files;
}

FileExpandResult DeltaMultiFileList::GetExpandResult() const {
	// We avoid exposing the ExpandResult to DuckDB here because we want to materialize the Snapshot as late as
	// possible: materializing too early (GetExpandResult is called *before* filter pushdown by the Parquet scanner),
	// will lead into needing to create 2 scans of the snapshot TODO: we need to investigate if this is actually a
	// sensible decision with some benchmarking, its currently based on intuition.
	return FileExpandResult::MULTIPLE_FILES;
}

idx_t DeltaMultiFileList::GetTotalFileCount() const {
	unique_lock<mutex> lck(lock);
	return GetTotalFileCountInternal();
}

unique_ptr<NodeStatistics> DeltaMultiFileList::GetCardinality(ClientContext &context) const {
	// This also ensures all files are expanded
	auto total_file_count = DeltaMultiFileList::GetTotalFileCount();

	// TODO: internalize above
	unique_lock<mutex> lck(lock);

	if (total_file_count == 0) {
		return make_uniq<NodeStatistics>(0, 0);
	}

	idx_t total_tuple_count = 0;
	bool have_any_stats = false;
	for (auto &metadatum : metadata) {
		if (metadatum->cardinality != DConstants::INVALID_INDEX) {
			have_any_stats = true;
			total_tuple_count += metadatum->cardinality;
		}
	}

	if (have_any_stats) {
		return make_uniq<NodeStatistics>(total_tuple_count, total_tuple_count);
	}

	return nullptr;
}

bool DeltaMultiFileList::TryGetPartitionStats(vector<PartitionStatistics> &result) const {
	result.clear();
	unique_lock<mutex> lck(lock);

	// A pushed-down filter prunes files by their stats, and the scan applies it again to the rows of the files it
	// keeps, so the rows of the remaining files are not the rows the scan returns
	if (table_filters.HasFilters()) {
		return false;
	}

	// Expand all files from the log: no data file is opened
	GetTotalFileCountInternal();

	vector<PartitionStatistics> stats_per_file;
	stats_per_file.reserve(metadata.size());
	for (auto &file : metadata) {
		// The count is not known from the log
		if (file->cardinality == DConstants::INVALID_INDEX || file->deleted_rows > file->cardinality) {
			return false;
		}
		PartitionStatistics stats;
		stats.count = file->cardinality - file->deleted_rows;
		stats.count_type = CountType::COUNT_EXACT;
		stats_per_file.push_back(std::move(stats));
	}
	result = std::move(stats_per_file);
	return true;
}

idx_t DeltaMultiFileList::GetVersion() {
	unique_lock<mutex> lck(lock);
	EnsureSnapshotInitialized();
	return version;
}

void DeltaMultiFileList::Pin(const DeltaTimeTravelSpec &spec) {
	unique_lock<mutex> lck(lock);
	if (initialized_snapshot) {
		throw InternalException("DeltaMultiFileList::Pin called after the snapshot was initialized");
	}
	// Taking the whole spec at once is what keeps a version and a timestamp from both being set: one
	// call, one kind, and the other is cleared.
	if (spec.IsTimestamp()) {
		version = DConstants::INVALID_INDEX;
		has_requested_timestamp = true;
		requested_timestamp_ms = DeltaTimestampToEpochMs(spec.GetTimestamp());
	} else if (spec.IsVersion()) {
		version = spec.GetVersion();
		has_requested_timestamp = false;
	}
}

DeltaFileMetaData &DeltaMultiFileList::GetMetaData(idx_t index) const {
	unique_lock<mutex> lck(lock);
	if (index >= metadata.size()) {
		throw InternalException("Attempted to fetch metadata for nonexistent file in DeltaMultiFileList");
	}
	return *metadata[index];
}

vector<string> DeltaMultiFileList::GetPartitionColumns() {
	unique_lock<mutex> lck(lock);
	EnsureScanInitialized();
	return partitions;
}

vector<DeltaMultiFileColumnDefinition> &DeltaMultiFileList::GetLazyLoadedGlobalColumns() const {
	unique_lock<mutex> lck(lock);
	EnsureScanInitialized();
	return lazy_loaded_schema;
}

vector<DeltaStringWidthBound> DeltaMultiFileList::GetStringWidthBounds() const {
	unique_lock<mutex> lck(lock);
	EnsureSnapshotInitialized();
	if (!have_bound) {
		// Every table entry binds first, so this is unreachable today. Visit the schema anyway rather than fall
		// through to an empty result: a width check that silently finds no bounds is the one failure we cannot see.
		auto snapshot_ref = snapshot->GetLockingRef();
		auto visited_schema =
		    KernelSchemaVisitor::ToColumnDefinitions(extern_engine.get(), snapshot_ref.GetPtr(), column_mapping_mode);
		vector<DeltaStringWidthBound> bounds;
		ExtractStringWidthBounds(bounds, visited_schema);
		return bounds;
	}
	return string_width_bounds;
}

bool DeltaMultiFileList::VariantShreddingEnabled() const {
	unique_lock<mutex> lck(lock);
	EnsureSnapshotInitialized();
	auto snapshot_ref = snapshot->GetLockingRef();
	// Case-insensitive like Spark's boolean table properties
	return StringUtil::CIEquals(KernelUtils::ReadTableProperty(snapshot_ref.GetPtr(), "delta.enableVariantShredding"),
	                            "true");
}

bool DeltaMultiFileList::AllowsColumnDefaults() const {
	unique_lock<mutex> lck(lock);
	EnsureSnapshotInitialized();
	auto snapshot_ref = snapshot->GetLockingRef();
	return KernelUtils::HasWriterFeature(snapshot_ref.GetPtr(), "allowColumnDefaults");
}

vector<NestedNotNullConstraint> DeltaMultiFileList::GetNestedNotNullConstraints() const {
	unique_lock<mutex> lck(lock);
	EnsureScanInitialized();
	return not_null_constraints;
}

bool DeltaMultiFileList::HasNullConstraintsInArrays() const {
	unique_lock<mutex> lck(lock);
	EnsureScanInitialized();
	return has_null_constraints_in_arrays;
};

bool DeltaMultiFileList::UsesColumnMapping() const {
	unique_lock<mutex> lck(lock);
	EnsureSnapshotInitialized();
	return column_mapping_mode != DeltaColumnMappingMode::NONE;
}

bool DeltaMultiFileList::ResolvesByFieldId() const {
	unique_lock<mutex> lck(lock);
	EnsureScanInitialized();
	return resolve_by_field_id;
}

} // namespace duckdb
