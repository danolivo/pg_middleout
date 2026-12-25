--
-- KeyedLookup: a correlated SubPlan is decorrelated, executed once and hashed
-- by its correlation keys.
--
-- Each explained case is followed by the executed one, as in the other tests.
--

LOAD 'pg_middleout';

-- Isolate KeyedLookup from Memoize
SET pg_middleout.memoize_subplan = 'off';
SET pg_middleout.force_keyed_lookup = 'on';
SET random_page_cost = 4.0;

CREATE TABLE kl_posts (id int, owner int, score int, tag text);
INSERT INTO kl_posts
  SELECT g, g % 4, g % 5, 't' || (g % 3) FROM generate_series(1, 12) g;
INSERT INTO kl_posts VALUES (NULL, 0, 0, NULL);

CREATE TABLE kl_comments (id int, postid int, bigpost bigint, tag text);
INSERT INTO kl_comments
  SELECT g, g % 8, g % 8, 't' || (g % 2) FROM generate_series(1, 40) g;
INSERT INTO kl_comments VALUES (100, NULL, NULL, NULL);
ANALYZE kl_posts, kl_comments;

-- Plain aggregate: a missing key gets count(*) over an empty input
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT count(*) FROM kl_comments c WHERE c.postid = p.id) AS n
FROM kl_posts p ORDER BY p.id;
SELECT p.id, (SELECT count(*) FROM kl_comments c WHERE c.postid = p.id) AS n
FROM kl_posts p ORDER BY p.id;

-- The original plan runs once, for the first miss
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF)
SELECT p.id, (SELECT count(*) FROM kl_comments c WHERE c.postid = p.id) AS n
FROM kl_posts p;

-- A grouped subquery has no row for a missing key
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT sum(c.id) FROM kl_comments c WHERE c.postid = p.id
              GROUP BY c.postid) AS s
FROM kl_posts p ORDER BY p.id;
SELECT p.id, (SELECT sum(c.id) FROM kl_comments c WHERE c.postid = p.id
              GROUP BY c.postid) AS s
FROM kl_posts p ORDER BY p.id;

-- No aggregation: rows are returned as they are
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT c.tag FROM kl_comments c WHERE c.id = p.id) AS ctag
FROM kl_posts p ORDER BY p.id;
SELECT p.id, (SELECT c.tag FROM kl_comments c WHERE c.id = p.id) AS ctag
FROM kl_posts p ORDER BY p.id;

-- An expression on the outer side is not a key
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT c.tag FROM kl_comments c WHERE c.id = p.id * 3)
FROM kl_posts p;

-- More than one row is an error only for a key that is asked for
SELECT p.id, (SELECT c.id FROM kl_comments c WHERE c.postid = p.id)
FROM kl_posts p WHERE p.id > 8 ORDER BY p.id;
SELECT p.id, (SELECT c.id FROM kl_comments c WHERE c.postid = p.id)
FROM kl_posts p WHERE p.id = 3;

-- EXISTS over groups: core can't turn it into a hashed SubPlan
EXPLAIN (COSTS OFF)
SELECT p.id FROM kl_posts p
WHERE EXISTS (SELECT 1 FROM kl_comments c WHERE c.postid = p.id AND c.id > 20
              GROUP BY c.tag HAVING count(*) > 2)
   OR p.owner = 0
ORDER BY p.id;
SELECT p.id FROM kl_posts p
WHERE EXISTS (SELECT 1 FROM kl_comments c WHERE c.postid = p.id AND c.id > 20
              GROUP BY c.tag HAVING count(*) > 2)
   OR p.owner = 0
ORDER BY p.id;

-- Correlated IN
EXPLAIN (COSTS OFF)
SELECT p.id FROM kl_posts p
WHERE p.score IN (SELECT c.id FROM kl_comments c WHERE c.postid = p.owner)
   OR p.id = 1
ORDER BY p.id;
SELECT p.id FROM kl_posts p
WHERE p.score IN (SELECT c.id FROM kl_comments c WHERE c.postid = p.owner)
   OR p.id = 1
ORDER BY p.id;

-- ARRAY keeps the order of the rows within a key
EXPLAIN (COSTS OFF)
SELECT p.id, ARRAY(SELECT c.id FROM kl_comments c WHERE c.postid = p.id
                   ORDER BY c.id DESC) AS ids
FROM kl_posts p ORDER BY p.id;
SELECT p.id, ARRAY(SELECT c.id FROM kl_comments c WHERE c.postid = p.id
                   ORDER BY c.id DESC) AS ids
FROM kl_posts p ORDER BY p.id;

-- Two keys, one of them an expression; the rest of WHERE stays in place
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT count(*) FROM kl_comments c
              WHERE c.postid = p.id AND c.id % 4 = p.owner AND c.id > 5) AS n
FROM kl_posts p ORDER BY p.id;
SELECT p.id, (SELECT count(*) FROM kl_comments c
              WHERE c.postid = p.id AND c.id % 4 = p.owner AND c.id > 5) AS n
FROM kl_posts p ORDER BY p.id;

-- Cross-type key: bigint = integer
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT max(c.id) FROM kl_comments c WHERE c.bigpost = p.id) AS m
FROM kl_posts p ORDER BY p.id;
SELECT p.id, (SELECT max(c.id) FROM kl_comments c WHERE c.bigpost = p.id) AS m
FROM kl_posts p ORDER BY p.id;

-- Text key
SELECT p.tag, (SELECT count(*) FROM kl_comments c WHERE c.tag = p.tag) AS n
FROM kl_posts p GROUP BY p.tag ORDER BY p.tag;

-- A sublink inside the decorrelated query gets a later plan_id
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT count(*) FROM kl_comments c
              WHERE c.postid = p.id
                AND c.id IN (SELECT id FROM kl_posts WHERE score = 1)) AS n
FROM kl_posts p ORDER BY p.id;
SELECT p.id, (SELECT count(*) FROM kl_comments c
              WHERE c.postid = p.id
                AND c.id IN (SELECT id FROM kl_posts WHERE score = 1)) AS n
FROM kl_posts p ORDER BY p.id;

--
-- Not applied
--

-- Correlation by inequality
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT count(*) FROM kl_comments c WHERE c.postid < p.id)
FROM kl_posts p;

-- LIMIT works across keys
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT c.id FROM kl_comments c WHERE c.postid = p.id
              ORDER BY c.id LIMIT 1)
FROM kl_posts p;

-- Volatile functions
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT count(*) FROM kl_comments c
              WHERE c.postid = p.id AND random() >= 0)
FROM kl_posts p;

-- The target list could fail for rows of other keys (int4pl can overflow)
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT c.id + 1 FROM kl_comments c WHERE c.id = p.id)
FROM kl_posts p;

-- HAVING over a plain aggregate: a rejected group is not a missing key
EXPLAIN (COSTS OFF)
SELECT p.id, (SELECT count(*) FROM kl_comments c WHERE c.postid = p.id
              HAVING count(*) < 5)
FROM kl_posts p;

-- References to the grandparent query
EXPLAIN (COSTS OFF)
SELECT p.id FROM kl_posts p
WHERE p.score = (SELECT max(q.score) FROM kl_posts q
                 WHERE q.owner = p.owner
                   AND EXISTS (SELECT 1 FROM kl_comments c
                               WHERE c.postid = q.id AND c.id = p.id));

RESET pg_middleout.force_keyed_lookup;
RESET pg_middleout.memoize_subplan;
DROP TABLE kl_posts, kl_comments;
