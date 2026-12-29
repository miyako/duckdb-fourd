//===----------------------------------------------------------------------===//
// fourd-duckdb: registration
//
// Copyright (c) 2026 Keisuke Miyako
// SPDX-License-Identifier: MIT
//===----------------------------------------------------------------------===//
#include "fourd_extension.hpp"

#include "fourd_catalog.hpp"
#include "fourd_scan.hpp"
#include "fourd_storage.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// Secret
//===--------------------------------------------------------------------===//
static unique_ptr<BaseSecret> CreateSecret(ClientContext &, CreateSecretInput &input) {
	auto result = make_uniq<KeyValueSecret>(vector<string>(), Identifier("fourd"), Identifier("config"), input.name);
	for (auto &key : FourdOptions::Keys()) {
		result->TrySetValue(Identifier(key), input);
	}
	result->redact_keys = {Identifier("password")};
	// say now what is wrong, not at the first ATTACH
	FourdOptions::Parse(string(), result.get());
	return std::move(result);
}

//===--------------------------------------------------------------------===//
// fourd_clear_cache
//===--------------------------------------------------------------------===//
struct ClearCacheState : public GlobalTableFunctionState {
	bool finished = false;
};

static unique_ptr<FunctionData> ClearCacheBind(ClientContext &, TableFunctionBindInput &,
                                               vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types.push_back(LogicalType::BOOLEAN);
	names.emplace_back("Success");
	return make_uniq<TableFunctionData>();
}

static unique_ptr<GlobalTableFunctionState> ClearCacheInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<ClearCacheState>();
}

static void ClearCache(ClientContext &context, TableFunctionInput &input, DataChunk &) {
	auto &state = input.global_state->Cast<ClearCacheState>();
	if (state.finished) {
		return;
	}
	state.finished = true;
	for (auto &database : DatabaseManager::Get(context).GetDatabases(context)) {
		auto &catalog = database->GetCatalog();
		if (catalog.GetCatalogType() == FourdCatalog::TYPE) {
			catalog.Cast<FourdCatalog>().ClearCache();
		}
	}
}

//===--------------------------------------------------------------------===//
// Load
//===--------------------------------------------------------------------===//
static void CheckAtLeastOne(ClientContext &, SetScope, Value &value) {
	if (value.IsNull() || value.GetValue<uint64_t>() == 0) {
		throw InvalidInputException("The value must be at least 1");
	}
}

static void LoadInternal(ExtensionLoader &loader) {
	loader.SetDescription("Attach 4D databases and query them, read only");

	SecretType secret;
	secret.name = "fourd";
	secret.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
	secret.default_provider = "config";
	loader.RegisterSecretType(secret);
	CreateSecretFunction create_secret = {"fourd", "config", CreateSecret, {}};
	for (auto &key : FourdOptions::Keys()) {
		create_secret.named_parameters[Identifier(key)] = LogicalType::VARCHAR;
	}
	loader.RegisterFunction(create_secret);

	loader.RegisterFunction(FourdScan::GetPublicFunction());
	loader.RegisterFunction(FourdQuery::GetFunction());
	loader.RegisterFunction(
	    TableFunction(Identifier("fourd_clear_cache"), {}, ClearCache, ClearCacheBind, ClearCacheInit));

	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	StorageExtension::Register(config, FourdCatalog::TYPE, FourdStorage::Create());
	OptimizerExtension::Register(config, FourdScan::GetOptimizer());

	config.AddExtensionOption(Identifier("fourd_page_size"),
	                          "Rows to ask 4D for at a time, unless the connection sets page_size",
	                          LogicalType::UBIGINT, Value::UBIGINT(STANDARD_VECTOR_SIZE), CheckAtLeastOne);
	config.AddExtensionOption(Identifier("fourd_pushdown"), "Send filters and LIMIT to 4D", LogicalType::BOOLEAN,
	                          Value::BOOLEAN(true));
	config.AddExtensionOption(Identifier("fourd_connection_limit"),
	                          "The most connections to open to one 4D server; scans share them above that",
	                          LogicalType::UBIGINT, Value::UBIGINT(4), CheckAtLeastOne);
	config.AddExtensionOption(Identifier("fourd_debug_show_queries"), "Print the SQL that is sent to 4D",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(false));
}

void FourdExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string FourdExtension::Name() {
	return "fourd";
}

std::string FourdExtension::Version() const {
#ifdef EXT_VERSION_FOURD
	return EXT_VERSION_FOURD;
#else
	return "";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(fourd, loader) {
	duckdb::LoadInternal(loader);
}
}
