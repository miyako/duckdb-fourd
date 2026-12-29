//===----------------------------------------------------------------------===//
// duckdb-fourd: the catalogue of an attached 4D database
//
// Copyright (c) 2026 Keisuke Miyako
// SPDX-License-Identifier: MIT
//===----------------------------------------------------------------------===//
#include "fourd_catalog.hpp"

#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/storage/database_size.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"
#include "duckdb/storage/table_storage_info.hpp"

namespace duckdb {

FourdSnapshot::~FourdSnapshot() {
}

void FourdTransaction::Keep(const shared_ptr<FourdSnapshot> &snapshot) {
	std::lock_guard<std::mutex> guard(lock);
	if (snapshots.empty() || snapshots.back() != snapshot) {
		snapshots.push_back(snapshot);
	}
}

//===--------------------------------------------------------------------===//
// Table
//===--------------------------------------------------------------------===//
FourdTableEntry::FourdTableEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateTableInfo &info,
                                 FourdSnapshot &snapshot, shared_ptr<FourdTable> table_p)
    : TableCatalogEntry(catalog, schema, info), columns(std::move(info.columns)), snapshot(snapshot),
      table(std::move(table_p)) {
}

unique_ptr<BaseStatistics> FourdTableEntry::GetStatistics(ClientContext &, column_t) {
	return nullptr;
}

TableFunction FourdTableEntry::GetScanFunction(ClientContext &, unique_ptr<FunctionData> &bind_data) {
	auto data = make_uniq<FourdScanData>();
	data->pool = catalog.Cast<FourdCatalog>().GetPool();
	data->table = table;
	data->entry = this;
	data->entry_owner = snapshot.shared_from_this();
	bind_data = std::move(data);
	return FourdScan::GetFunction();
}

TableStorageInfo FourdTableEntry::GetStorageInfo(ClientContext &) {
	TableStorageInfo result;
	auto rows = table->row_count.load();
	if (rows >= 0) {
		result.cardinality = idx_t(rows);
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Schema
//===--------------------------------------------------------------------===//
optional_ptr<CatalogEntry> FourdSchemaEntry::CreateTable(CatalogTransaction, BoundCreateTableInfo &) {
	FourdCatalog::ThrowReadOnly("CREATE TABLE");
}
optional_ptr<CatalogEntry> FourdSchemaEntry::CreateFunction(CatalogTransaction, CreateFunctionInfo &) {
	FourdCatalog::ThrowReadOnly("CREATE FUNCTION");
}
optional_ptr<CatalogEntry> FourdSchemaEntry::CreateIndex(CatalogTransaction, CreateIndexInfo &, TableCatalogEntry &) {
	FourdCatalog::ThrowReadOnly("CREATE INDEX");
}
optional_ptr<CatalogEntry> FourdSchemaEntry::CreateView(CatalogTransaction, CreateViewInfo &) {
	FourdCatalog::ThrowReadOnly("CREATE VIEW");
}
optional_ptr<CatalogEntry> FourdSchemaEntry::CreateSequence(CatalogTransaction, CreateSequenceInfo &) {
	FourdCatalog::ThrowReadOnly("CREATE SEQUENCE");
}
optional_ptr<CatalogEntry> FourdSchemaEntry::CreateTableFunction(CatalogTransaction, CreateTableFunctionInfo &) {
	FourdCatalog::ThrowReadOnly("CREATE FUNCTION");
}
optional_ptr<CatalogEntry> FourdSchemaEntry::CreateCopyFunction(CatalogTransaction, CreateCopyFunctionInfo &) {
	FourdCatalog::ThrowReadOnly("CREATE FUNCTION");
}
optional_ptr<CatalogEntry> FourdSchemaEntry::CreatePragmaFunction(CatalogTransaction, CreatePragmaFunctionInfo &) {
	FourdCatalog::ThrowReadOnly("CREATE FUNCTION");
}
optional_ptr<CatalogEntry> FourdSchemaEntry::CreateType(CatalogTransaction, CreateTypeInfo &) {
	FourdCatalog::ThrowReadOnly("CREATE TYPE");
}
void FourdSchemaEntry::Alter(CatalogTransaction, AlterInfo &) {
	FourdCatalog::ThrowReadOnly("ALTER");
}
void FourdSchemaEntry::DropEntry(ClientContext &, DropInfo &) {
	FourdCatalog::ThrowReadOnly("DROP");
}

void FourdSchemaEntry::Scan(ClientContext &context, CatalogType type,
                            const std::function<void(CatalogEntry &)> &callback) {
	if (type != CatalogType::TABLE_ENTRY) {
		return;
	}
	auto snapshot = catalog.Cast<FourdCatalog>().GetSnapshot(context);
	for (auto &table : snapshot->tables) {
		callback(*table);
	}
}

void FourdSchemaEntry::Scan(CatalogType, const std::function<void(CatalogEntry &)> &) {
	throw InternalException("duckdb-fourd: the catalogue cannot be read without a connection");
}

optional_ptr<CatalogEntry> FourdSchemaEntry::LookupEntry(CatalogTransaction transaction,
                                                         const EntryLookupInfo &lookup) {
	if (lookup.GetCatalogType() != CatalogType::TABLE_ENTRY) {
		return nullptr;
	}
	auto snapshot = catalog.Cast<FourdCatalog>().GetSnapshot(transaction.GetContext());
	auto entry = snapshot->index.find(lookup.GetEntryName());
	return entry == snapshot->index.end() ? nullptr : snapshot->tables[entry->second].get();
}

//===--------------------------------------------------------------------===//
// Catalog
//===--------------------------------------------------------------------===//
FourdCatalog::FourdCatalog(AttachedDatabase &db, shared_ptr<FourdPool> pool_p) : Catalog(db), pool(std::move(pool_p)) {
}

FourdCatalog::~FourdCatalog() {
}

void FourdCatalog::ThrowReadOnly(const string &action) {
	throw BinderException("%s is not possible: duckdb-fourd reads 4D databases and never writes to them", action);
}

void FourdCatalog::Initialize(bool) {
	CreateSchemaInfo info;
	main_schema = make_uniq<FourdSchemaEntry>(*this, info);
}

shared_ptr<FourdSnapshot> FourdCatalog::GetSnapshot(ClientContext &context) {
	auto &transaction = Transaction::Get(context, *this).Cast<FourdTransaction>();
	auto current = [&]() {
		std::lock_guard<std::mutex> guard(snapshot_lock);
		return snapshot;
	};
	auto result = current();
	if (!result) {
		std::lock_guard<std::mutex> loading(load_lock);
		result = current();
		if (!result) {
			result = make_shared_ptr<FourdSnapshot>();
			for (auto &table : FourdTable::Load(context, *pool)) {
				if (!result->index.emplace(table->name, result->tables.size()).second) {
					continue;
				}
				CreateTableInfo info(*main_schema, Identifier(table->name));
				for (auto &column : table->columns) {
					info.columns.AddColumn(ColumnDefinition(Identifier(column.name), column.type));
				}
				result->tables.push_back(
				    make_uniq<FourdTableEntry>(*this, *main_schema, info, *result, std::move(table)));
			}
			std::lock_guard<std::mutex> guard(snapshot_lock);
			result->version = next_version++;
			snapshot = result;
		}
	}
	transaction.Keep(result);
	return result;
}

void FourdCatalog::ClearCache() {
	std::lock_guard<std::mutex> guard(snapshot_lock);
	snapshot.reset();
	next_version++;
}

optional_idx FourdCatalog::GetCatalogVersion(ClientContext &) {
	std::lock_guard<std::mutex> guard(snapshot_lock);
	return snapshot ? snapshot->version : next_version;
}

optional_ptr<CatalogEntry> FourdCatalog::CreateSchema(CatalogTransaction, CreateSchemaInfo &) {
	ThrowReadOnly("CREATE SCHEMA");
}

void FourdCatalog::DropSchema(ClientContext &, DropInfo &) {
	ThrowReadOnly("DROP SCHEMA");
}

void FourdCatalog::ScanSchemas(ClientContext &, std::function<void(SchemaCatalogEntry &)> callback) {
	callback(*main_schema);
}

optional_ptr<SchemaCatalogEntry> FourdCatalog::LookupSchema(CatalogTransaction, const EntryLookupInfo &lookup,
                                                            OnEntryNotFound if_not_found) {
	auto &name = lookup.GetEntryIdentifier();
	if (name.empty() || name == Identifier::DefaultSchema()) {
		return main_schema.get();
	}
	if (if_not_found == OnEntryNotFound::RETURN_NULL) {
		return nullptr;
	}
	throw BinderException("A 4D database has one schema, \"main\"");
}

PhysicalOperator &FourdCatalog::PlanCreateTableAs(ClientContext &, PhysicalPlanGenerator &, LogicalCreateTable &,
                                                  PhysicalOperator &) {
	ThrowReadOnly("CREATE TABLE");
}
PhysicalOperator &FourdCatalog::PlanInsert(ClientContext &, PhysicalPlanGenerator &, LogicalInsert &,
                                           optional_ptr<PhysicalOperator>) {
	ThrowReadOnly("INSERT");
}
PhysicalOperator &FourdCatalog::PlanDelete(ClientContext &, PhysicalPlanGenerator &, LogicalDelete &,
                                           PhysicalOperator &) {
	ThrowReadOnly("DELETE");
}
PhysicalOperator &FourdCatalog::PlanUpdate(ClientContext &, PhysicalPlanGenerator &, LogicalUpdate &,
                                           PhysicalOperator &) {
	ThrowReadOnly("UPDATE");
}

DatabaseSize FourdCatalog::GetDatabaseSize(ClientContext &) {
	DatabaseSize result;
	result.wal_size = idx_t(-1); // shown as not known
	return result;
}

} // namespace duckdb
