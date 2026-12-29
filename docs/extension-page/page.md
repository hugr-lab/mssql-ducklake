---
description: DuckLake with its catalog in Microsoft SQL Server or Azure SQL.
license: MIT
docs: https://hugr-lab.com/docs/mssql-ducklake/
note: Replaces the stock ducklake extension: the two cannot be loaded together.
---

## A data lake whose catalog is in your SQL Server

DuckLake keeps the data in Parquet files and everything about it, such as tables, snapshots and statistics, in a
database. With this extension that database can be SQL Server, which you may already run, back up and monitor.

### 1. Attach the lake

```sql
ATTACH 'ducklake:mssql:Server=sql.corp;Database=lake_meta;User Id=lake;Password=...'
  AS lake (DATA_PATH 's3://lake/data/');
```

### 2. Use it like any DuckLake

```sql
CREATE TABLE lake.orders AS
  FROM 'orders/*.parquet';
UPDATE lake.orders SET amount = 0 WHERE id = 7;
-- as it was before the update; in a new lake that is version 1
SELECT sum(amount) FROM lake.orders AT (VERSION => 1);
```

The first `ATTACH` creates the catalog in an empty database. Every later one opens it. The data path
can be a local folder too. For S3, create a
[DuckDB secret](https://duckdb.org/docs/current/core_extensions/httpfs/s3api) first.

## What you get

- **All of DuckLake.** Snapshots and time travel, schema changes, partitions, `UPDATE`, `DELETE`
  and `MERGE`, and the maintenance functions.
- **One less database to run.** No PostgreSQL only for the catalog.
- **Several writers at once.** Many DuckDB processes can work on the same lake.
- **Fast enough for many tables.** Our benchmark with 500 tables took 0.63 of the time it took
  with the catalog in PostgreSQL, on equal servers.
  [How we measured](https://hugr-lab.com/docs/mssql-ducklake/performance/).

## Good to know

- It is experimental.
- It replaces the stock `ducklake` extension, which cannot be loaded beside it. Load
  `mssql_ducklake` before the first `ATTACH 'ducklake:...'`, or DuckDB loads the stock one.
- It is tested with SQL Server 2025. SQL Server 2019 is the oldest that can work, because the catalog needs a UTF-8
  collation. Azure SQL is expected to work but is not tested yet.
- A server with a self-signed certificate needs `TrustServerCertificate=yes` in the connection string.
- Fabric Warehouse and Azure Synapse dedicated pools cannot hold the catalog.
- The login needs to create and change tables in its schema:
  [what the server and the login need](https://hugr-lab.com/docs/mssql-ducklake/catalog/requirements/).
