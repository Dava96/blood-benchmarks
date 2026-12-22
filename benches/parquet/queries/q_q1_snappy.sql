SET threads = 1;
SELECT 'count=' || count(*)::VARCHAR
    || ' amount_cents=' || coalesce(sum(amount_cents)::HUGEINT::VARCHAR, 'null')
    || ' tip_cents=' || coalesce(sum(tip_cents)::HUGEINT::VARCHAR, 'null')
FROM read_parquet('data/trips_snappy.parquet')
WHERE vendor = 3 AND flag = 1;
