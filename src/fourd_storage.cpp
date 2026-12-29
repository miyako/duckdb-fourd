//===----------------------------------------------------------------------===//
// duckdb-fourd: ATTACH
//
// Copyright (c) 2026 Keisuke Miyako
// SPDX-License-Identifier: MIT
//===----------------------------------------------------------------------===//
#include "fourd_storage.hpp"

#include "fourd_catalog.hpp"

#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/transaction/transaction_manager.hpp"

namespace duckdb {

//! **Nothing here reaches 4D.** Each scan sees what is committed when it runs.
class FourdTransactionManager : public TransactionManager {
public:
	explicit FourdTransactionManager(AttachedDatabase &db) : TransactionManager(db) {
	}
	Transaction &StartTransaction(ClientContext &context) override {
		auto transaction = make_uniq<FourdTransaction>(*this, context);
		auto &result = *transaction;
		std::lock_guard<std::mutex> guard(lock);
		transactions[result] = std::move(transaction);
		return result;
	}
	ErrorData CommitTransaction(ClientContext &, Transaction &transaction) override {
		Remove(transaction);
		return ErrorData();
	}
	void RollbackTransaction(Transaction &transaction) override {
		Remove(transaction);
	}
	void Checkpoint(ClientContext &, bool) override {
	}

private:
	void Remove(Transaction &transaction) {
		std::lock_guard<std::mutex> guard(lock);
		transactions.erase(transaction);
	}

	std::mutex lock;
	reference_map_t<Transaction, unique_ptr<FourdTransaction>> transactions;
};

shared_ptr<FourdPool> FourdStorage::Connect(ClientContext &context, const string &connection_string,
                                            const string &secret_name) {
	if (!Settings::Get<EnableExternalAccessSetting>(context)) {
		throw PermissionException("Connecting to 4D is disabled: enable_external_access is off");
	}
	auto &secrets = SecretManager::Get(context);
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	auto secret = secrets.GetSecretByName(transaction, secret_name.empty() ? "__default_fourd" : secret_name);
	if (!secret && !secret_name.empty()) {
		throw BinderException("There is no secret named \"%s\"", secret_name);
	}
	optional_ptr<const KeyValueSecret> values;
	if (secret) {
		if (secret->secret->GetType() != Identifier(FourdCatalog::TYPE)) {
			throw BinderException("The secret \"%s\" is not of TYPE fourd", secret_name);
		}
		values = dynamic_cast<const KeyValueSecret *>(secret->secret.get());
	}
	return make_shared_ptr<FourdPool>(FourdOptions::Parse(connection_string, values));
}

shared_ptr<FourdPool> FourdStorage::GetAttached(ClientContext &context, const string &name) {
	auto catalog = Catalog::GetCatalogEntry(context, Identifier(name));
	if (!catalog) {
		throw BinderException("No attached database is named \"%s\"", name);
	}
	if (catalog->GetCatalogType() != FourdCatalog::TYPE) {
		throw BinderException("The attached database \"%s\" is not a 4D database", name);
	}
	return catalog->Cast<FourdCatalog>().GetPool();
}

static unique_ptr<Catalog> Attach(optional_ptr<StorageExtensionInfo>, ClientContext &context, AttachedDatabase &db,
                                  const string &name, AttachInfo &info, AttachOptions &options) {
	string secret;
	for (auto &option : options.options) {
		if (!StringUtil::CIEquals(option.first, "secret")) {
			throw BinderException("Unknown option \"%s\" for ATTACH with TYPE fourd. Settings of the connection go "
			                      "into the connection string or a secret",
			                      option.first);
		}
		secret = option.second.ToString();
	}
	if (options.access_mode == AccessMode::READ_WRITE && !info.options.empty()) {
		for (auto &option : info.options) {
			if (AttachOptions::OptionSetting(option.first) == AttachOptions::OptionSetting("read_only")) {
				throw BinderException("A 4D database can only be attached READ_ONLY");
			}
		}
	}
	if (options.access_mode != AccessMode::READ_ONLY) {
		DUCKDB_LOG_WARNING(context, StringUtil::Format("The 4D database \"%s\" is attached read only: duckdb-fourd "
		                                               "never writes. Add READ_ONLY to ATTACH to say so",
		                                               name));
		db.SetReadOnlyDatabase();
	}
	auto pool = FourdStorage::Connect(context, info.path, secret);
	pool->Check(context);
	return make_uniq<FourdCatalog>(db, std::move(pool));
}

static unique_ptr<TransactionManager> CreateTransactionManager(optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
                                                               Catalog &) {
	return make_uniq<FourdTransactionManager>(db);
}

shared_ptr<StorageExtension> FourdStorage::Create() {
	auto result = make_shared_ptr<StorageExtension>();
	result->attach = Attach;
	result->create_transaction_manager = CreateTransactionManager;
	return result;
}

} // namespace duckdb
