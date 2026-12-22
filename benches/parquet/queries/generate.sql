-- Deterministic Apache Parquet benchmark and parity corpus generator (DuckDB v1.5.5).
-- Run from benches/parquet/: mkdir -p data && duckdb -f queries/generate.sql
SET threads = 4;

CREATE TEMP TABLE trips AS
SELECT
  i::BIGINT AS id,
  (1 + ((i * 7 + (i // 13)) % 16))::INTEGER AS vendor,
  (100 + ((i * 1103515245 + 12345) & 4194303))::BIGINT AS amount_cents,
  ((i * 214013 + 2531011) & 4095)::BIGINT AS tip_cents,
  (((i * 2654435761) & 1048575)::DOUBLE / 16384.0) AS distance,
  CASE WHEN ((i * 3 + (i // 17)) % 5 = 0) THEN 1::INTEGER ELSE 0::INTEGER END AS flag,
  'tag_' || ((i * 31) % 64)::VARCHAR AS tag
FROM range(0, 10000000) t(i);

COPY trips TO 'data/trips_uncompressed.parquet' (FORMAT PARQUET, COMPRESSION UNCOMPRESSED, ROW_GROUP_SIZE 1000000, PARQUET_VERSION V1);
COPY trips TO 'data/trips_snappy.parquet'       (FORMAT PARQUET, COMPRESSION SNAPPY,       ROW_GROUP_SIZE 1000000, PARQUET_VERSION V1);
COPY trips TO 'data/trips_zstd.parquet'         (FORMAT PARQUET, COMPRESSION ZSTD,         ROW_GROUP_SIZE 1000000, PARQUET_VERSION V1);

CREATE TEMP TABLE trips_null AS
SELECT
  i::BIGINT AS id,
  CASE WHEN (i % 19 = 0) THEN NULL ELSE (1 + ((i * 7 + (i // 13)) % 16))::INTEGER END AS vendor,
  CASE WHEN (i % 11 = 0) THEN NULL ELSE (100 + ((i * 1103515245 + 12345) & 4194303))::BIGINT END AS amount_cents,
  CASE WHEN (i % 13 = 0) THEN NULL ELSE ((i * 214013 + 2531011) & 4095)::BIGINT END AS tip_cents,
  CASE WHEN (i % 23 = 0) THEN NULL ELSE (((i * 2654435761) & 1048575)::DOUBLE / 16384.0) END AS distance,
  CASE WHEN (i % 29 = 0) THEN NULL WHEN ((i * 3 + (i // 17)) % 5 = 0) THEN 1::INTEGER ELSE 0::INTEGER END AS flag,
  CASE WHEN (i % 17 = 0) THEN NULL ELSE 'tag_' || ((i * 31) % 64)::VARCHAR END AS tag
FROM range(0, 500000) t(i);

COPY trips_null TO 'data/trips_null_uncompressed.parquet' (FORMAT PARQUET, COMPRESSION UNCOMPRESSED, ROW_GROUP_SIZE 100000, PARQUET_VERSION V1);
COPY trips_null TO 'data/trips_null_snappy.parquet'       (FORMAT PARQUET, COMPRESSION SNAPPY,       ROW_GROUP_SIZE 100000, PARQUET_VERSION V1);
COPY trips_null TO 'data/trips_null_zstd.parquet'         (FORMAT PARQUET, COMPRESSION ZSTD,         ROW_GROUP_SIZE 100000, PARQUET_VERSION V1);
COPY trips_null TO 'data/trips_null_gzip.parquet'         (FORMAT PARQUET, COMPRESSION GZIP,         ROW_GROUP_SIZE 100000, PARQUET_VERSION V1);
COPY trips_null TO 'data/trips_null_v2_snappy.parquet'    (FORMAT PARQUET, COMPRESSION SNAPPY,       ROW_GROUP_SIZE 100000, PARQUET_VERSION V2);
