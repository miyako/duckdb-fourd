//===----------------------------------------------------------------------===//
// fourd-duckdb: the catalogue of an attached 4D database
//
// Copyright (c) 2026 Keisuke Miyako
// SPDX-License-Identifier: MIT
//===----------------------------------------------------------------------===//
#pragma once

#include "fourd_scan.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/transaction/transaction.hpp"

namespace duckdb {

class FourdTableEntry;

//! What 4D's catalogue said at one time. Never changes; fourd_clear_cache() makes the next query load a new one.
struct FourdSnapshot : public enable_shared_from_this<FourdSnapshot> {
	~FourdSnapshot();

	idx_t version = 0;
	vector<unique_ptr<FourdTableEntry>> tables;
	case_insensitive_map_t<idx_t> index;
};

//! 4D knows nothing of this transaction. It only keeps the snapshots alive that its queries have used.
class FourdTransaction : public Transaction {
public:
	FourdTransaction(TransactionManager &manager, ClientContext &context) : Transaction(manager, context) {
	}
	void Keep(const shared_ptr<FourdSnapshot> &snapshot);

private:
	std::mutex lock;
	vector<shared_ptr<FourdSnapshot>> snapshots;
};

class FourdTableEntry : public TableCatalogEntry {
public:
	FourdTableEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateTableInfo &info, FourdSnapshot &snapshot,
	                shared_ptr<FourdTable> table);

	const ColumnList &GetColumns() const override {
		return columns;
	}
	unique_ptr<BaseStatistics> GetStatistics(ClientContext &context, column_t column_id) override;
	TableFunction GetScanFunction(ClientContext &context, unique_ptr<FunctionData> &bind_data) override;
	TableStorageInfo GetStorageInfo(ClientContext &context) override;
	virtual_column_map_t GetVirtualColumns() const override {
		return FourdScan::VirtualColumns();
	}
	vector<column_t> GetRowIdColumns() const override {
		return {};
	}

private:
	ColumnList columns;
	FourdSnapshot &snapshot;
	shared_ptr<FourdTable> table;
};

class FourdSchemaEntry : public SchemaCatalogEntry {
public:
	FourdSchemaEntry(Catalog &catalog, CreateSchemaInfo &info) : SchemaCatalogEntry(catalog, info) {
	}

	optional_ptr<CatalogEntry> CreateTable(CatalogTransaction, BoundCreateTableInfo &) override;
	optional_ptr<CatalogEntry> CreateFunction(CatalogTransaction, CreateFunctionInfo &) override;
	optional_ptr<CatalogEntry> CreateIndex(CatalogTransaction, CreateIndexInfo &, TableCatalogEntry &) override;
	optional_ptr<CatalogEntry> CreateView(CatalogTransaction, CreateViewInfo &) override;
	optional_ptr<CatalogEntry> CreateSequence(CatalogTransaction, CreateSequenceInfo &) override;
	optional_ptr<CatalogEntry> CreateTableFunction(CatalogTransaction, CreateTableFunctionInfo &) override;
	optional_ptr<CatalogEntry> CreateCopyFunction(CatalogTransaction, CreateCopyFunctionInfo &) override;
	optional_ptr<CatalogEntry> CreatePragmaFunction(CatalogTransaction, CreatePragmaFunctionInfo &) override;
	optional_ptr<CatalogEntry> CreateType(CatalogTransaction, CreateTypeInfo &) override;
	void Alter(CatalogTransaction, AlterInfo &) override;
	void DropEntry(ClientContext &, DropInfo &) override;

	void Scan(ClientContext &context, CatalogType type, const std::function<void(CatalogEntry &)> &callback) override;
	void Scan(CatalogType type, const std::function<void(CatalogEntry &)> &callback) override;
	optional_ptr<CatalogEntry> LookupEntry(CatalogTransaction transaction, const EntryLookupInfo &lookup) override;
};

class FourdCatalog : public Catalog {
public:
	static constexpr const char *TYPE = "fourd";

	FourdCatalog(AttachedDatabase &db, shared_ptr<FourdPool> pool);
	~FourdCatalog() override;

	const shared_ptr<FourdPool> &GetPool() const {
		return pool;
	}
	//! The catalogue, loaded if it is not known
	shared_ptr<FourdSnapshot> GetSnapshot(ClientContext &context);
	void ClearCache();
	//! Every attempt to write ends here
	[[noreturn]] static void ThrowReadOnly(const string &action);

	void Initialize(bool load_builtin) override;
	string GetCatalogType() override {
		return TYPE;
	}
	optional_idx GetCatalogVersion(ClientContext &context) override;
	optional_ptr<CatalogEntry> CreateSchema(CatalogTransaction transaction, CreateSchemaInfo &info) override;
	void ScanSchemas(ClientContext &context, std::function<void(SchemaCatalogEntry &)> callback) override;
	optional_ptr<SchemaCatalogEntry> LookupSchema(CatalogTransaction transaction, const EntryLookupInfo &lookup,
	                                              OnEntryNotFound if_not_found) override;
	void DropSchema(ClientContext &context, DropInfo &info) override;

	PhysicalOperator &PlanCreateTableAs(ClientContext &, PhysicalPlanGenerator &, LogicalCreateTable &,
	                                    PhysicalOperator &) override;
	PhysicalOperator &PlanInsert(ClientContext &, PhysicalPlanGenerator &, LogicalInsert &,
	                             optional_ptr<PhysicalOperator>) override;
	PhysicalOperator &PlanDelete(ClientContext &, PhysicalPlanGenerator &, LogicalDelete &,
	                             PhysicalOperator &) override;
	PhysicalOperator &PlanUpdate(ClientContext &, PhysicalPlanGenerator &, LogicalUpdate &,
	                             PhysicalOperator &) override;

	DatabaseSize GetDatabaseSize(ClientContext &context) override;
	bool InMemory() override {
		return false;
	}
	//! Shown by duckdb_databases(): the server, never the password
	string GetDBPath() override {
		return pool->Options().Display();
	}

private:
	shared_ptr<FourdPool> pool;
	unique_ptr<FourdSchemaEntry> main_schema;
	//! Held while the catalogue is loaded, so that it is loaded once
	std::mutex load_lock;
	std::mutex snapshot_lock;
	shared_ptr<FourdSnapshot> snapshot;
	idx_t next_version = 1;
};

} // namespace duckdb
