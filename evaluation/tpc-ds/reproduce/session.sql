-- Planner settings used for every query (PostgreSQL defaults, stated
-- explicitly so that a non-default postgresql.conf does not change the plans).
SET max_parallel_workers_per_gather = 2;
SET parallel_setup_cost = 1000;
SET parallel_tuple_cost = 0.1;
SET min_parallel_table_scan_size = '8MB';
SET min_parallel_index_scan_size = '512kB';
SET work_mem = '4MB';
SET join_collapse_limit = 8;
SET from_collapse_limit = 8;
SET geqo = on;
SET jit = off;
