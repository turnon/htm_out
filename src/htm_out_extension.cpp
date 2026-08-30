#define DUCKDB_EXTENSION_MAIN

#include "htm_out_extension.hpp"
#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/function/scalar_function.hpp"
#include <duckdb/parser/parsed_data/create_scalar_function_info.hpp>

// OpenSSL linked through vcpkg
#include <openssl/opensslv.h>

namespace duckdb {

//===--------------------------------------------------------------------===//
// HTML COPY TO
// Registering a CopyFunction named "html" makes `COPY ... TO 'xxx.html'`
// write the query result as an HTML <table> document.
//===--------------------------------------------------------------------===//

struct HTMLWriteBindData : public FunctionData {
	vector<string> names;
	vector<LogicalType> types;
	string file_path;

	unique_ptr<FunctionData> Copy() const override {
		auto result = make_uniq<HTMLWriteBindData>();
		result->names = names;
		result->types = types;
		result->file_path = file_path;
		return std::move(result);
	}

	bool Equals(const FunctionData &other) const override {
		return other.Cast<HTMLWriteBindData>().file_path == file_path;
	}
};

struct HTMLWriteGlobalState : public GlobalFunctionData {
	unique_ptr<FileHandle> handle;
	idx_t row_count = 0;
};

static string HTMLEscape(const string &input) {
	string result;
	result.reserve(input.size());
	for (const char c : input) {
		switch (c) {
		case '&':
			result += "&amp;";
			break;
		case '<':
			result += "&lt;";
			break;
		case '>':
			result += "&gt;";
			break;
		case '"':
			result += "&quot;";
			break;
		case '\'':
			result += "&#39;";
			break;
		default:
			result += c;
			break;
		}
	}
	return result;
}

static unique_ptr<FunctionData> HTMLWriteBind(ClientContext &context, CopyFunctionBindInput &input,
                                              const vector<string> &names, const vector<LogicalType> &sql_types) {
	auto bind_data = make_uniq<HTMLWriteBindData>();
	bind_data->names = names;
	bind_data->types = sql_types;
	bind_data->file_path = input.info.file_path;
	return std::move(bind_data);
}

static unique_ptr<LocalFunctionData> HTMLWriteInitializeLocal(ExecutionContext &context, FunctionData &bind_data) {
	// Per-thread state is not needed, but DuckDB dereferences the local state before
	// calling copy_to_sink, so return a valid (empty) LocalFunctionData.
	return make_uniq<LocalFunctionData>();
}

static unique_ptr<GlobalFunctionData> HTMLWriteInitializeGlobal(ClientContext &context, FunctionData &bind_data,
                                                                const string &file_path) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto &bind = bind_data.Cast<HTMLWriteBindData>();

	auto global_state = make_uniq<HTMLWriteGlobalState>();
	// FILE_FLAGS_FILE_CREATE_NEW -> error when the file already exists,
	// matching COPY's default OVERWRITE_OR_ERROR semantics.
	global_state->handle =
	    fs.OpenFile(file_path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);

	string header = "<!DOCTYPE html>\n<html>\n<head>\n<meta charset=\"utf-8\">\n<title>" + HTMLEscape(bind.file_path) +
	                "</title>\n</head>\n<body>\n";
	header += "<table border=\"1\">\n<thead>\n<tr>";
	for (const auto &name : bind.names) {
		header += "<th>" + HTMLEscape(name) + "</th>";
	}
	header += "</tr>\n</thead>\n<tbody>\n";
	fs.Write(*global_state->handle, (void *)header.data(), static_cast<int64_t>(header.size()));
	return std::move(global_state);
}

static void HTMLWriteSink(ExecutionContext &context, FunctionData &bind_data, GlobalFunctionData &global_state,
                          LocalFunctionData &local_state, DataChunk &input) {
	auto &fs = FileSystem::GetFileSystem(context.client);
	auto &global = global_state.Cast<HTMLWriteGlobalState>();

	for (idx_t row_idx = 0; row_idx < input.size(); row_idx++) {
		string row = "<tr>";
		for (idx_t col_idx = 0; col_idx < input.ColumnCount(); col_idx++) {
			auto &column = input.data[col_idx];
			auto value = column.GetValue(row_idx);
			row += "<td>" + HTMLEscape(value.IsNull() ? "NULL" : value.ToString()) + "</td>";
		}
		row += "</tr>\n";
		global.row_count++;
		fs.Write(*global.handle, (void *)row.data(), static_cast<int64_t>(row.size()));
	}
}

static void HTMLWriteFinalize(ClientContext &context, FunctionData &bind_data, GlobalFunctionData &global_state) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto &global = global_state.Cast<HTMLWriteGlobalState>();
	string footer = "</tbody>\n</table>\n</body>\n</html>\n";
	fs.Write(*global.handle, (void *)footer.data(), static_cast<int64_t>(footer.size()));
}

//===--------------------------------------------------------------------===//
// Template demo scalar functions
//===--------------------------------------------------------------------===//

inline void HtmOutScalarFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &name_vector = args.data[0];
	UnaryExecutor::Execute<string_t, string_t>(name_vector, result, args.size(), [&](string_t name) {
		return StringVector::AddString(result, "...........🦆 " + name.GetString());
	});
}

inline void HtmOutOpenSSLVersionScalarFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &name_vector = args.data[0];
	UnaryExecutor::Execute<string_t, string_t>(name_vector, result, args.size(), [&](string_t name) {
		return StringVector::AddString(result, "HtmOut " + name.GetString() + ", my linked OpenSSL version is " +
		                                           OPENSSL_VERSION_TEXT);
	});
}

static void LoadInternal(ExtensionLoader &loader) {
	// Register the HTML copy function: `COPY ... TO 'xxx.html'`
	CopyFunction html_copy_function("html");
	html_copy_function.copy_to_bind = HTMLWriteBind;
	html_copy_function.copy_to_initialize_local = HTMLWriteInitializeLocal;
	html_copy_function.copy_to_initialize_global = HTMLWriteInitializeGlobal;
	html_copy_function.copy_to_sink = HTMLWriteSink;
	html_copy_function.copy_to_finalize = HTMLWriteFinalize;
	html_copy_function.extension = "html";
	// Force single-threaded sink: HTMLWriteSink appends directly to one file handle.
	html_copy_function.execution_mode = [](bool preserve_insertion_order, bool supports_batch_index) {
		return CopyFunctionExecutionMode::REGULAR_COPY_TO_FILE;
	};
	loader.RegisterFunction(html_copy_function);

	// Register a scalar function
	auto htm_out_scalar_function =
	    ScalarFunction("htm_out", {LogicalType::VARCHAR}, LogicalType::VARCHAR, HtmOutScalarFun);

	loader.RegisterFunction(htm_out_scalar_function);

	// Register another scalar function
	auto htm_out_openssl_version_scalar_function = ScalarFunction("htm_out_openssl_version", {LogicalType::VARCHAR},
	                                                             LogicalType::VARCHAR, HtmOutOpenSSLVersionScalarFun);
	loader.RegisterFunction(htm_out_openssl_version_scalar_function);
}

void HtmOutExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}
std::string HtmOutExtension::Name() {
	return "htm_out";
}

std::string HtmOutExtension::Version() const {
#ifdef EXT_VERSION_HTM_OUT
	return EXT_VERSION_HTM_OUT;
#else
	return "";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(htm_out, loader) {
	duckdb::LoadInternal(loader);
}
}
