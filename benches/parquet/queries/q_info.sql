SET threads = 1;
SELECT 'rows=' || num_rows::VARCHAR || ' row_groups=' || num_row_groups::VARCHAR
    || ' columns=' || (SELECT count(*) FROM parquet_schema('data/trips_snappy.parquet') WHERE column_id >= 1)::VARCHAR
    || ' version=' || format_version::VARCHAR
FROM parquet_file_metadata('data/trips_snappy.parquet')
UNION ALL
SELECT line FROM (
  SELECT 'col=' || name || ' type=' || type || ' rep=' || repetition_type AS line
  FROM parquet_schema('data/trips_snappy.parquet')
  WHERE column_id >= 1
  ORDER BY column_id
);
