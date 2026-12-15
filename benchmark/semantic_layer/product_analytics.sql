-- Product analytics benchmark: events, identities and identity merges in a local DuckLake, the semantic view of
-- the recommended production model and its identity_events_hourly materialization.
-- Usage (from an empty directory, with a release build that has DuckLake):
--   SV_PA_EVENTS=10000000 duckdb -unsigned < benchmark/semantic_layer/product_analytics.sql
-- creates ./product_analytics.ducklake and ./product_analytics_data; the semantic view lives in the session, so
-- scripts/bench_product_analytics.py runs this file and then times the queries in the same session.
-- SV_PA_EVENTS is the number of events (default 10,000,000): there are
-- events / 100 identities, events / 50 distinct_ids, events / 10 sessions, over 90 days from 2026-01-01 (UTC).
SET TimeZone = 'UTC';
SET VARIABLE events = COALESCE(TRY_CAST(getenv('SV_PA_EVENTS') AS BIGINT), 10000000);
SET VARIABLE identities = GREATEST(getvariable('events') // 100, 10);
SET VARIABLE distinct_ids = GREATEST(getvariable('events') // 50, 20);
SET VARIABLE sessions = GREATEST(getvariable('events') // 10, 100);

ATTACH 'ducklake:product_analytics.ducklake' AS pa (DATA_PATH 'product_analytics_data');

-- a session belongs to one distinct_id, starts at a random second of the 90 days and lasts under 30 minutes; ~10
-- events per session. distinct_id d belongs to identity d % identities; every 20th distinct_id was merged into
-- another identity (see the overrides)
CREATE TABLE pa.main.events AS
SELECT uuid, session_start + to_seconds(hash(uuid * 3) % 1800) AS "timestamp",
       ['$pageview', '$pageview', '$pageview', 'Clicked', 'Signed Up'][(hash(uuid * 5) % 5)::BIGINT + 1] AS event,
       'd' || did AS distinct_id, 'i' || (did % getvariable('identities')) AS identity_uuid, 's' || session AS session_id
FROM (
  SELECT range AS uuid, range % getvariable('sessions') AS session,
         hash(range % getvariable('sessions')) % getvariable('distinct_ids') AS did,
         TIMESTAMPTZ '2026-01-01 00:00:00+00'
           + to_seconds(hash((range % getvariable('sessions')) * 11) % (90 * 86400 - 1800)) AS session_start
  FROM range(getvariable('events')));

CREATE TABLE pa.main.identity_distinct_id_overrides AS
SELECT 'd' || range AS distinct_id,
       'i' || ((range + 1) % getvariable('identities')) AS identity_uuid,
       1::BIGINT AS version
FROM range(0, getvariable('distinct_ids'), 20);

CREATE TABLE pa.main.identities AS
SELECT 'i' || range AS uuid, range % 3 = 0 AS is_identified
FROM range(getvariable('identities'));

CREATE SEMANTIC VIEW product_analytics
  TABLES (
    events     AS pa.main.events PRIMARY KEY (uuid) TIME ("timestamp"),
    overrides  AS (SELECT distinct_id, arg_max(identity_uuid, version) AS identity_uuid
                   FROM pa.main.identity_distinct_id_overrides GROUP BY distinct_id) PRIMARY KEY (distinct_id),
    identities AS pa.main.identities PRIMARY KEY (uuid))
  RELATIONSHIPS (
    events (distinct_id)            REFERENCES overrides,
    events (resolved_identity_uuid) REFERENCES identities)
  FACTS (
    PRIVATE events.resolved_identity_uuid AS COALESCE(overrides.identity_uuid, events.identity_uuid))
  DIMENSIONS (
    events.distinct_id        AS events.distinct_id,
    events.identity_uuid      AS events.identity_uuid,
    events.utc_hour           AS date_trunc('hour', timezone('UTC', events."timestamp")),
    identities.uuid           AS identities.uuid,
    identities.is_identified  AS identities.is_identified,
    identities.first_event_at AS min(events."timestamp"),
    identities.last_event_at  AS max(events."timestamp"),
    identities.visits         AS count(DISTINCT events.session_id))
  METRICS (
    events.event_count AS count(*),
    events.visits      AS count(DISTINCT events.session_id),
    events.first_event_at AS min(events."timestamp"),
    events.last_event_at  AS max(events."timestamp"),
    events.people      AS count(DISTINCT identities.uuid));

.timer on
ALTER SEMANTIC VIEW product_analytics ADD MATERIALIZATION identity_events_hourly IN pa
  AS DIMENSIONS events.distinct_id, events.identity_uuid, events.utc_hour
     METRICS events.event_count, events.visits, events.first_event_at, events.last_event_at;
.timer off
