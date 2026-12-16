-- Product analytics queries over the data of setup.sql, each as a semantic query (run from the sources and from the
-- identity_events_hourly materialization) and as handwritten SQL over pa.analytics, which returns the same rows.
-- The range is the last 30 days of the data: 2026-11-01 to 2026-12-01 UTC. A `-- set:` line runs before a query,
-- and `-- same as:` reuses the queries of another.

-- name: q1_active_people
-- The identified people active in the range, by last seen: a page of 50 with their events, visits, last country and
-- city, the identified and anonymous counts, and a sparkline of the page's people (their events per day of the range).
-- semantic
WITH people AS (
  SELECT uuid, is_identified, created_at, last_event_at AS last_at, event_count AS events, visits, last_country AS country, last_city AS city
  FROM SEMANTIC_VIEW(product_analytics
    DIMENSIONS identities.uuid, identities.is_identified, identities.created_at
    METRICS events.event_count, events.visits, events.last_event_at, events.last_country, events.last_city
    WHERE events."timestamp" >= TIMESTAMPTZ '2026-11-01 00:00:00+00' AND events."timestamp" <= TIMESTAMPTZ '2026-12-01 00:00:00+00')
),
counts AS (
  SELECT count(*) FILTER (WHERE is_identified) AS identified, count(*) FILTER (WHERE NOT is_identified) AS anonymous
  FROM people
),
page AS (
  SELECT * FROM people
  WHERE is_identified
  ORDER BY last_at DESC NULLS LAST, uuid
  LIMIT 50
),
bars AS (
  SELECT uuid, string_agg(concat_ws(':', day, events), ',' ORDER BY day) AS bars
  FROM SEMANTIC_VIEW(product_analytics
    DIMENSIONS identities.uuid, date_trunc('day', events."timestamp") AS day METRICS events.event_count AS events
    WHERE events."timestamp" >= TIMESTAMPTZ '2026-11-01 00:00:00+00' AND events."timestamp" <= TIMESTAMPTZ '2026-12-01 00:00:00+00'
      AND identities.uuid IN (SELECT uuid FROM page))
  GROUP BY uuid
)
SELECT identified, anonymous, page.uuid, page.is_identified, identities.distinct_ids, page.created_at, identities.traits::VARCHAR, last_at, visits, events, bars, country, city
FROM counts
LEFT JOIN page ON true
LEFT JOIN bars USING (uuid)
LEFT JOIN pa.analytics.identities AS identities ON identities.uuid = page.uuid
ORDER BY last_at DESC NULLS LAST, page.uuid
-- handwritten
WITH activity AS (
  SELECT
    identity_uuid AS uuid,
    count(*) AS events,
    count(DISTINCT nullif(session_id, '')) AS visits,
    max(timestamp) AS last_at,
    arg_max(nullif(country, ''), timestamp) AS country,
    arg_max(nullif(city, ''), timestamp) AS city
  FROM pa.analytics.events
  WHERE timestamp >= TIMESTAMPTZ '2026-11-01 00:00:00+00' AND timestamp <= TIMESTAMPTZ '2026-12-01 00:00:00+00'
  GROUP BY identity_uuid
),
people AS (
  SELECT identities.uuid, is_identified, distinct_ids, created_at, traits, last_at, events, visits, country, city
  FROM pa.analytics.identities AS identities
  JOIN activity USING (uuid)
),
counts AS (
  SELECT count(*) FILTER (WHERE is_identified) AS identified, count(*) FILTER (WHERE NOT is_identified) AS anonymous
  FROM people
),
page AS (
  SELECT * FROM people
  WHERE is_identified
  ORDER BY last_at DESC NULLS LAST, uuid
  LIMIT 50
),
bars AS (
  SELECT uuid, string_agg(concat_ws(':', day, events), ',' ORDER BY day) AS bars
  FROM (
    SELECT identity_uuid AS uuid, date_trunc('day', timestamp) AS day, count(*) AS events
    FROM pa.analytics.events
    WHERE timestamp >= TIMESTAMPTZ '2026-11-01 00:00:00+00' AND timestamp <= TIMESTAMPTZ '2026-12-01 00:00:00+00'
      AND identity_uuid IN (SELECT uuid FROM page)
    GROUP BY ALL
  )
  GROUP BY uuid
)
SELECT identified, anonymous, page.uuid, is_identified, distinct_ids, created_at, traits::VARCHAR, last_at, visits, events, bars, country, city
FROM counts
LEFT JOIN page ON true
LEFT JOIN bars USING (uuid)
ORDER BY last_at DESC NULLS LAST, page.uuid

-- name: q2_people_over_time
-- Active, new (created in the period) and returning (created before it) identified people of the range and of the 30
-- days before it, and of each day of the range. Each person has one creation time, so the semantic query sums the
-- people of its groups exactly.
-- semantic
WITH current AS (
  SELECT coalesce(sum(people), 0) AS active, coalesce(sum(people) FILTER (WHERE is_new), 0) AS new, coalesce(sum(people) FILTER (WHERE is_returning), 0) AS returners
  FROM SEMANTIC_VIEW(product_analytics
    DIMENSIONS identities.created_at >= TIMESTAMPTZ '2026-11-01 00:00:00+00' AND identities.created_at <= TIMESTAMPTZ '2026-12-01 00:00:00+00' AS is_new,
               identities.created_at < TIMESTAMPTZ '2026-11-01 00:00:00+00' AS is_returning
    METRICS events.people
    WHERE events."timestamp" >= TIMESTAMPTZ '2026-11-01 00:00:00+00' AND events."timestamp" <= TIMESTAMPTZ '2026-12-01 00:00:00+00' AND identities.is_identified)
),
prior AS (
  SELECT coalesce(sum(people), 0) AS active, coalesce(sum(people) FILTER (WHERE is_new), 0) AS new, coalesce(sum(people) FILTER (WHERE is_returning), 0) AS returners
  FROM SEMANTIC_VIEW(product_analytics
    DIMENSIONS identities.created_at >= TIMESTAMPTZ '2026-10-02 00:00:00+00' AND identities.created_at <= TIMESTAMPTZ '2026-11-01 00:00:00+00' AS is_new,
               identities.created_at < TIMESTAMPTZ '2026-10-02 00:00:00+00' AS is_returning
    METRICS events.people
    WHERE events."timestamp" >= TIMESTAMPTZ '2026-10-02 00:00:00+00' AND events."timestamp" < TIMESTAMPTZ '2026-11-01 00:00:00+00' AND identities.is_identified)
),
days AS (
  SELECT unnest(generate_series(date_trunc('day', TIMESTAMPTZ '2026-11-01 00:00:00+00'), TIMESTAMPTZ '2026-12-01 00:00:00+00', INTERVAL 1 day)) AS day
),
daily AS (
  SELECT day, sum(people) AS active, sum(people) FILTER (WHERE is_new AND created_day = day) AS new, sum(people) FILTER (WHERE NOT is_new) AS returners
  FROM SEMANTIC_VIEW(product_analytics
    DIMENSIONS date_trunc('day', events."timestamp") AS day, date_trunc('day', identities.created_at) AS created_day,
               identities.created_at >= TIMESTAMPTZ '2026-11-01 00:00:00+00' AS is_new
    METRICS events.people
    WHERE events."timestamp" >= TIMESTAMPTZ '2026-11-01 00:00:00+00' AND events."timestamp" <= TIMESTAMPTZ '2026-12-01 00:00:00+00' AND identities.is_identified)
  GROUP BY day
)
SELECT 'total' AS kind, NULL AS day, active, new, returners FROM current
UNION ALL
SELECT 'prior_total', NULL, active, new, returners FROM prior
UNION ALL
SELECT 'day', day, coalesce(active, 0), coalesce(new, 0), coalesce(returners, 0)
FROM days
LEFT JOIN daily USING (day)
ORDER BY day NULLS FIRST, kind
-- handwritten
WITH events AS (
  SELECT identity_uuid AS uuid, timestamp, created_at
  FROM pa.analytics.events
  JOIN pa.analytics.identities AS identities ON identities.uuid = identity_uuid
  WHERE timestamp >= TIMESTAMPTZ '2026-10-02 00:00:00+00' AND timestamp <= TIMESTAMPTZ '2026-12-01 00:00:00+00' AND is_identified
),
periods AS (
  SELECT uuid, created_at, if(timestamp >= TIMESTAMPTZ '2026-11-01 00:00:00+00', TIMESTAMPTZ '2026-11-01 00:00:00+00', TIMESTAMPTZ '2026-10-02 00:00:00+00') AS period
  FROM events
  GROUP BY ALL
),
days AS (
  SELECT unnest(generate_series(date_trunc('day', TIMESTAMPTZ '2026-11-01 00:00:00+00'), TIMESTAMPTZ '2026-12-01 00:00:00+00', INTERVAL 1 day)) AS day
),
daily AS (
  SELECT DISTINCT uuid, created_at, date_trunc('day', timestamp) AS day
  FROM events
  WHERE timestamp >= TIMESTAMPTZ '2026-11-01 00:00:00+00'
)
SELECT 'total' AS kind, NULL AS day,
  count(*) FILTER (WHERE period = TIMESTAMPTZ '2026-11-01 00:00:00+00'),
  count(*) FILTER (WHERE period = TIMESTAMPTZ '2026-11-01 00:00:00+00' AND created_at >= TIMESTAMPTZ '2026-11-01 00:00:00+00' AND created_at <= TIMESTAMPTZ '2026-12-01 00:00:00+00'),
  count(*) FILTER (WHERE period = TIMESTAMPTZ '2026-11-01 00:00:00+00' AND created_at < TIMESTAMPTZ '2026-11-01 00:00:00+00')
FROM periods
UNION ALL
SELECT 'prior_total', NULL,
  count(*) FILTER (WHERE period = TIMESTAMPTZ '2026-10-02 00:00:00+00'),
  count(*) FILTER (WHERE period = TIMESTAMPTZ '2026-10-02 00:00:00+00' AND created_at >= TIMESTAMPTZ '2026-10-02 00:00:00+00' AND created_at <= TIMESTAMPTZ '2026-11-01 00:00:00+00'),
  count(*) FILTER (WHERE period = TIMESTAMPTZ '2026-10-02 00:00:00+00' AND created_at < TIMESTAMPTZ '2026-10-02 00:00:00+00')
FROM periods
UNION ALL
SELECT 'day', day, count(uuid), count(uuid) FILTER (WHERE created_at >= TIMESTAMPTZ '2026-11-01 00:00:00+00' AND date_trunc('day', created_at) = day), count(uuid) FILTER (WHERE created_at < TIMESTAMPTZ '2026-11-01 00:00:00+00')
FROM days
LEFT JOIN daily USING (day)
GROUP BY day
ORDER BY day NULLS FIRST, kind

-- name: q3_people_over_time_paris
-- q2 with the days of Europe/Paris: the materialization stores UTC hours, which serve the days of any whole-hour zone.
-- set: SET TimeZone = 'Europe/Paris'
-- same as: q2_people_over_time

-- name: q4_person_activity
-- One person's events and visits per day over the 26 weeks to the end of the data.
-- semantic
SELECT day, event_count AS events, visits
FROM SEMANTIC_VIEW(product_analytics
  DIMENSIONS CAST(events."timestamp" AS DATE) AS day METRICS events.event_count, events.visits
  WHERE identities.uuid = 'i42' AND events."timestamp" >= date_trunc('week', TIMESTAMPTZ '2026-12-01 00:00:00+00') - INTERVAL 25 WEEK)
ORDER BY day
-- handwritten
SELECT timestamp::DATE AS day, count(*) AS events, count(DISTINCT nullif(session_id, '')) AS visits
FROM pa.analytics.events
WHERE identity_uuid = 'i42' AND timestamp >= date_trunc('week', TIMESTAMPTZ '2026-12-01 00:00:00+00') - INTERVAL 25 WEEK
GROUP BY day
ORDER BY day
