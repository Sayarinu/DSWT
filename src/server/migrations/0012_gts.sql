-- A profile's current row doubles as its last checkpoint receipt. Replacing a
-- deposit allocates a fresh revision even when every uploaded byte is the same.
CREATE SEQUENCE dswt.gts_version AS bigint;
CREATE DOMAIN dswt.gts_pid AS bigint CHECK (VALUE BETWEEN 1 AND 4294967295);

CREATE TABLE dswt.gts_listings (
    owner dswt.gts_pid PRIMARY KEY,
    generation smallint NOT NULL CHECK (generation IN (4, 5)),
    revision bigint NOT NULL UNIQUE DEFAULT nextval('dswt.gts_version'),
    version bigint NOT NULL DEFAULT nextval('dswt.gts_version'),
    state text NOT NULL CHECK (state IN ('pending','listed','reserved','traded','returned','collected','expired')),
    expires_at timestamptz NOT NULL,
    posted_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    post_hash bytea NOT NULL CHECK (octet_length(post_hash) = 32),
    core bytea NOT NULL CHECK (octet_length(core) = 136),
    party bytea NOT NULL,
    padding bytea NOT NULL,
    metadata bytea NOT NULL,
    CHECK ((generation = 4 AND octet_length(party) = 236 AND octet_length(metadata) = 56)
        OR (generation = 5 AND octet_length(party) = 220 AND octet_length(metadata) = 60)),
    CHECK (octet_length(party) + octet_length(padding) = 236),
    species integer GENERATED ALWAYS AS (get_byte(metadata,0) + 256 * get_byte(metadata,1)) STORED,
    gender integer GENERATED ALWAYS AS (get_byte(metadata,2)) STORED,
    level integer GENERATED ALWAYS AS (get_byte(metadata,3)) STORED,
    country integer GENERATED ALWAYS AS (get_byte(metadata, CASE generation WHEN 4 THEN 50 ELSE 52 END)) STORED
);
CREATE INDEX gts_search ON dswt.gts_listings (generation, species, posted_at DESC, revision DESC)
    WHERE state IN ('listed','reserved');

-- The cartridge echoes only the selected PID. Retain its last search (at most
-- seven hits per requester/generation) across worker and database restarts.
CREATE TABLE dswt.gts_searches (
    requester dswt.gts_pid NOT NULL,
    generation smallint NOT NULL CHECK (generation IN (4,5)),
    targets bigint[] NOT NULL,
    revisions bigint[] NOT NULL,
    version bigint NOT NULL DEFAULT nextval('dswt.gts_version'),
    CHECK (cardinality(targets) <= 7 AND cardinality(revisions) = cardinality(targets)),
    PRIMARY KEY (requester, generation)
);

-- Keep the exact first reply after finish and after the depositor collects.
-- A searcher's next successful exchange replaces its completed receipt.
CREATE TABLE dswt.gts_exchanges (
    searcher dswt.gts_pid PRIMARY KEY,
    generation smallint NOT NULL CHECK (generation IN (4,5)),
    target dswt.gts_pid NOT NULL CHECK (target <> searcher),
    revision bigint NOT NULL UNIQUE,
    version bigint NOT NULL DEFAULT nextval('dswt.gts_version'),
    attempt bigint NOT NULL UNIQUE DEFAULT nextval('dswt.gts_version'),
    reserved_until timestamptz NOT NULL,
    finished boolean NOT NULL DEFAULT false,
    request_hash bytea NOT NULL CHECK (octet_length(request_hash) = 32),
    reply bytea NOT NULL,
    arrival bytea NOT NULL,
    core bytea NOT NULL CHECK (octet_length(core) = 136),
    CHECK (octet_length(reply) = CASE generation WHEN 4 THEN 292 ELSE 296 END
       AND octet_length(arrival) = octet_length(reply))
);

-- Lock the listing before touching its receipt. A cancellation names the exact
-- attempt so that a stale request cannot release a later reservation.
CREATE FUNCTION dswt.refresh_gts_listing(pid bigint, cancel_attempt bigint) RETURNS bigint
LANGUAGE plpgsql SET search_path = pg_catalog AS $$
DECLARE
    listing dswt.gts_listings;
    next_state text;
    changed bigint;
BEGIN
    SELECT * INTO listing FROM dswt.gts_listings WHERE owner = pid FOR UPDATE;
    IF NOT FOUND THEN RETURN NULL; END IF;
    IF listing.state = 'reserved' THEN
        DELETE FROM dswt.gts_exchanges WHERE target = pid AND revision = listing.revision
            AND NOT finished AND (reserved_until <= clock_timestamp() OR attempt = cancel_attempt);
        IF NOT FOUND THEN RETURN NULL; END IF;
        next_state := CASE WHEN listing.expires_at <= clock_timestamp() THEN 'expired' ELSE 'listed' END;
    ELSIF listing.state IN ('pending','listed') AND listing.expires_at <= clock_timestamp() THEN
        next_state := 'expired';
    ELSE
        RETURN NULL;
    END IF;
    UPDATE dswt.gts_listings SET state = next_state, version = nextval('dswt.gts_version')
        WHERE owner = pid RETURNING version INTO changed;
    RETURN changed;
END $$;

REVOKE ALL ON FUNCTION dswt.refresh_gts_listing(bigint,bigint) FROM PUBLIC;

CREATE TRIGGER audit_rows AFTER INSERT OR UPDATE ON dswt.gts_listings
    FOR EACH ROW EXECUTE FUNCTION dswt.audit_row('owner');
CREATE TRIGGER audit_rows AFTER INSERT OR UPDATE ON dswt.gts_searches
    FOR EACH ROW EXECUTE FUNCTION dswt.audit_row('requester','generation');
CREATE TRIGGER audit_rows AFTER INSERT OR UPDATE ON dswt.gts_exchanges
    FOR EACH ROW EXECUTE FUNCTION dswt.audit_row('searcher');
CREATE TRIGGER retain_table BEFORE TRUNCATE ON dswt.gts_listings
    FOR EACH STATEMENT EXECUTE FUNCTION dswt.reject_change();
CREATE TRIGGER retain_table BEFORE TRUNCATE ON dswt.gts_searches
    FOR EACH STATEMENT EXECUTE FUNCTION dswt.reject_change();
CREATE TRIGGER retain_table BEFORE TRUNCATE ON dswt.gts_exchanges
    FOR EACH STATEMENT EXECUTE FUNCTION dswt.reject_change();
CREATE TRIGGER retain_rows BEFORE DELETE ON dswt.gts_listings
    FOR EACH ROW EXECUTE FUNCTION dswt.reject_change();
CREATE TRIGGER retain_rows BEFORE DELETE ON dswt.gts_searches
    FOR EACH ROW EXECUTE FUNCTION dswt.reject_change();

-- A released attempt is physically removed so a new reservation can be made.
-- JSON null records its deletion in the append-only journal (SQL NULL denotes
-- a missing preimage). Retain the last finished receipt until its replacement.
CREATE FUNCTION dswt.audit_gts_release() RETURNS trigger LANGUAGE plpgsql
SECURITY DEFINER SET search_path = pg_catalog SET timezone = 'UTC' SET bytea_output = 'hex' AS $$
BEGIN
    IF OLD.finished THEN
        RAISE EXCEPTION 'finished GTS receipt cannot be deleted' USING ERRCODE = '23514';
    END IF;
    INSERT INTO dswt.audit_journal(table_name,row_key,before_image,after_image)
        VALUES (TG_TABLE_NAME,jsonb_build_object('searcher',OLD.searcher),to_jsonb(OLD),'null'::jsonb);
    RETURN NULL;
END $$;
CREATE TRIGGER audit_release AFTER DELETE ON dswt.gts_exchanges
    FOR EACH ROW EXECUTE FUNCTION dswt.audit_gts_release();

CREATE FUNCTION dswt.valid_gts_event(kind name, prior jsonb, image jsonb) RETURNS boolean
LANGUAGE sql IMMUTABLE AS $$
    SELECT CASE
        WHEN image = 'null'::jsonb THEN kind = 'gts_exchanges' AND prior->>'finished' = 'false'
        WHEN prior IS NULL THEN CASE kind
            WHEN 'gts_listings' THEN image->>'state' = 'pending'
            WHEN 'gts_exchanges' THEN image->>'finished' = 'false'
            ELSE kind = 'gts_searches' END
        WHEN kind = 'gts_searches' THEN prior->'requester' = image->'requester'
            AND prior->'generation' = image->'generation'
        WHEN kind = 'gts_exchanges' THEN prior->'searcher' = image->'searcher' AND CASE
            WHEN image->'attempt' <> prior->'attempt' THEN prior->>'finished' = 'true' AND image->>'finished' = 'false'
            ELSE (image - ARRAY['finished','version','reserved_until']) = (prior - ARRAY['finished','version','reserved_until'])
                AND prior->>'finished' = 'false' END
        WHEN kind = 'gts_listings' THEN prior->'owner' = image->'owner' AND CASE
            WHEN prior->'revision' <> image->'revision' THEN image->>'state' = 'pending'
                AND prior->>'state' IN ('pending','returned','expired','collected')
            WHEN prior->>'state' = 'reserved' AND image->>'state' = 'traded' THEN
                prior->'generation' = image->'generation' AND prior->'post_hash' = image->'post_hash'
            ELSE (prior - ARRAY['state','version','expires_at']) = (image - ARRAY['state','version','expires_at'])
                AND (prior->'state' = image->'state'
                    OR (prior->>'state',image->>'state') IN (('pending','listed'),('pending','expired'),
                        ('listed','reserved'),('listed','expired'),('listed','returned'),
                        ('reserved','listed'),('reserved','expired'),('traded','collected'))) END
        ELSE false END
$$;
REVOKE ALL ON FUNCTION dswt.audit_gts_release(), dswt.valid_gts_event(name,jsonb,jsonb) FROM PUBLIC;

CREATE OR REPLACE FUNCTION dswt.verify_replay() RETURNS bigint LANGUAGE plpgsql
SET search_path = pg_catalog SET timezone = 'UTC' SET bytea_output = 'hex' AS $$
DECLARE
    item record;
    previous jsonb;
    projection_name text;
    different boolean;
    row_count bigint := 0;
    allowed_tables text[] := ARRAY['save_identities', 'payloads', 'offers', 'ownership',
        'matches', 'receipts', 'operations', 'trade_events', 'acknowledgements', 'matcher_attempts',
        'identity_variants', 'offer_destinations', 'offer_screenings', 'refusals', 'offer_preferences',
        'gts_listings', 'gts_searches', 'gts_exchanges'];
BEGIN
    CREATE TEMP TABLE wt_replay_rows (
        table_name name, row_key jsonb, row_data jsonb, PRIMARY KEY (table_name, row_key)
    ) ON COMMIT DROP;
    FOR item IN SELECT * FROM dswt.audit_journal ORDER BY sequence LOOP
        IF item.version <> 1 OR NOT item.table_name = ANY(allowed_tables) THEN
            RAISE EXCEPTION 'unsupported replay event' USING ERRCODE = '23514';
        END IF;
        SELECT row_data INTO previous FROM pg_temp.wt_replay_rows
            WHERE wt_replay_rows.table_name = item.table_name AND row_key = item.row_key;
        IF previous IS DISTINCT FROM item.before_image THEN
            RAISE EXCEPTION 'replay preimage mismatch' USING ERRCODE = '23514';
        END IF;
        IF item.table_name IN ('gts_listings','gts_searches','gts_exchanges') THEN
            IF dswt.valid_gts_event(item.table_name,item.before_image,item.after_image) IS NOT TRUE THEN
                RAISE EXCEPTION 'invalid GTS replay transition' USING ERRCODE = '23514';
            END IF;
            IF item.after_image = 'null'::jsonb THEN
                DELETE FROM pg_temp.wt_replay_rows r WHERE r.table_name=item.table_name AND r.row_key=item.row_key;
                row_count := row_count + 1;
                CONTINUE;
            END IF;
        ELSIF (item.before_image IS NULL AND dswt.valid_initial(item.table_name, item.after_image) IS NOT TRUE)
            OR (item.before_image IS NOT NULL AND dswt.valid_transition(
                item.table_name, item.before_image, item.after_image) IS NOT TRUE) THEN
            RAISE EXCEPTION 'invalid replay transition' USING ERRCODE = '23514';
        END IF;
        INSERT INTO pg_temp.wt_replay_rows VALUES (item.table_name, item.row_key, item.after_image)
            ON CONFLICT (table_name, row_key) DO UPDATE SET row_data = EXCLUDED.row_data;
        row_count := row_count + 1;
    END LOOP;
    FOREACH projection_name IN ARRAY allowed_tables LOOP
        EXECUTE format('SELECT EXISTS ((SELECT to_jsonb(t) FROM dswt.%I t EXCEPT ALL SELECT row_data FROM pg_temp.wt_replay_rows WHERE table_name = $1) UNION ALL (SELECT row_data FROM pg_temp.wt_replay_rows WHERE table_name = $1 EXCEPT ALL SELECT to_jsonb(t) FROM dswt.%I t))', projection_name, projection_name)
            INTO different USING projection_name;
        IF different THEN
            RAISE EXCEPTION 'replay projection mismatch' USING ERRCODE = '23514';
        END IF;
    END LOOP;
    IF EXISTS (SELECT 1 FROM dswt.save_identities i
        LEFT JOIN (SELECT save_id, count(*) AS events, max(sequence) AS last_event FROM dswt.trade_events GROUP BY save_id) e USING (save_id)
        LEFT JOIN (SELECT save_id, count(*) AS operations, max(counter) AS last_counter FROM dswt.operations GROUP BY save_id) o USING (save_id)
        WHERE i.event_highwater = 0 OR i.event_highwater <> coalesce(e.events, 0)
            OR i.event_highwater <> coalesce(e.last_event, 0)
            OR i.next_counter <> coalesce(o.operations, 0) + 1
            OR i.next_counter <> coalesce(o.last_counter, 0) + 1) THEN
        RAISE EXCEPTION 'replay checkpoint history is incomplete' USING ERRCODE = '23514';
    END IF;
    IF EXISTS (SELECT 1 FROM dswt.save_identities i
        WHERE NOT EXISTS (SELECT 1 FROM dswt.identity_variants v WHERE v.save_id = i.save_id)) THEN
        RAISE EXCEPTION 'replay identity variant is missing' USING ERRCODE = '23514';
    END IF;
    IF EXISTS (SELECT 1 FROM dswt.offers o
        WHERE NOT EXISTS (SELECT 1 FROM dswt.offer_destinations d WHERE d.trade_id = o.trade_id)) THEN
        RAISE EXCEPTION 'replay offer destinations are missing' USING ERRCODE = '23514';
    END IF;
    IF EXISTS (SELECT 1 FROM dswt.offers o
        WHERE NOT EXISTS (SELECT 1 FROM dswt.offer_preferences p WHERE p.trade_id = o.trade_id)) THEN
        RAISE EXCEPTION 'replay offer preference is missing' USING ERRCODE = '23514';
    END IF;
    IF EXISTS (SELECT 1 FROM
        (SELECT owner,generation,revision FROM dswt.gts_listings WHERE state='reserved') l
        FULL JOIN (SELECT target,generation,revision FROM dswt.gts_exchanges WHERE NOT finished) e
            ON (l.owner,l.generation,l.revision) = (e.target,e.generation,e.revision)
        WHERE l.owner IS NULL OR e.target IS NULL) THEN
        RAISE EXCEPTION 'GTS reservation and receipt disagree' USING ERRCODE = '23514';
    END IF;
    PERFORM dswt.verify_foreign_keys();
    PERFORM dswt.validate_offer(trade_id) FROM dswt.offers;
    PERFORM dswt.validate_event(e) FROM dswt.trade_events e;
    PERFORM dswt.validate_match(m) FROM dswt.matches m;
    PERFORM dswt.validate_acknowledgement(a) FROM dswt.acknowledgements a;
    DROP TABLE pg_temp.wt_replay_rows;
    RETURN row_count;
END $$;
