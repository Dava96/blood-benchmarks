SET threads = 1;
SELECT 'col=amount_cents count=' || count(amount_cents)::VARCHAR || ' sum=' || sum(amount_cents)::HUGEINT::VARCHAR
FROM read_parquet('data/trips_uncompressed.parquet');
