CREATE TABLE dswt.offer_preferences (
    trade_id dswt.id PRIMARY KEY REFERENCES dswt.offers,
    allow_custom boolean NOT NULL,
    requires_custom boolean NOT NULL,
    CHECK (allow_custom OR NOT requires_custom)
);
CREATE TRIGGER immutable_row BEFORE UPDATE OR DELETE ON dswt.offer_preferences
    FOR EACH ROW EXECUTE FUNCTION dswt.reject_change();
CREATE TRIGGER retain_table BEFORE TRUNCATE ON dswt.offer_preferences
    FOR EACH STATEMENT EXECUTE FUNCTION dswt.reject_change();
CREATE TRIGGER audit_rows AFTER INSERT ON dswt.offer_preferences
    FOR EACH ROW EXECUTE FUNCTION dswt.audit_row('trade_id');
INSERT INTO dswt.offer_preferences SELECT trade_id, false, false FROM dswt.offers;

CREATE FUNCTION dswt.check_offer_preference() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF NOT EXISTS (SELECT 1 FROM dswt.offer_preferences WHERE trade_id = NEW.trade_id) THEN
        RAISE EXCEPTION 'offer has no preference' USING ERRCODE = '23514';
    END IF;
    RETURN NULL;
END $$;
CREATE CONSTRAINT TRIGGER offer_preference AFTER INSERT ON dswt.offers
    DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION dswt.check_offer_preference();
REVOKE ALL ON dswt.offer_preferences FROM PUBLIC;
REVOKE ALL ON FUNCTION dswt.check_offer_preference() FROM PUBLIC;

CREATE FUNCTION dswt.custom_match(first_allows boolean, first_requires boolean,
    second_allows boolean, second_requires boolean) RETURNS boolean
LANGUAGE sql IMMUTABLE STRICT AS $$
    SELECT (first_allows OR NOT second_requires) AND (second_allows OR NOT first_requires)
$$;

CREATE OR REPLACE FUNCTION dswt.validate_match(item dswt.matches) RETURNS void LANGUAGE plpgsql AS $$
BEGIN
    PERFORM dswt.validate_offer(item.first_trade_id);
    PERFORM dswt.validate_offer(item.second_trade_id);
    IF NOT EXISTS (SELECT 1 FROM dswt.offers a JOIN dswt.offers b
        ON b.trade_id = item.second_trade_id
        JOIN dswt.receipts ar ON ar.receipt_id = a.receipt_id
        JOIN dswt.receipts br ON br.receipt_id = b.receipt_id
        WHERE a.trade_id = item.first_trade_id AND a.save_id <> b.save_id
            AND a.state IN (2, 4) AND b.state IN (2, 4)
            AND ar.match_id = item.match_id AND br.match_id = item.match_id) THEN
        RAISE EXCEPTION 'match must commit both distinct owners' USING ERRCODE = '23514';
    END IF;
    IF NOT EXISTS (SELECT 1 FROM dswt.offer_preferences a
        JOIN dswt.offer_preferences b ON b.trade_id = item.second_trade_id
        WHERE a.trade_id = item.first_trade_id
          AND dswt.custom_match(a.allow_custom, a.requires_custom, b.allow_custom, b.requires_custom)) THEN
        RAISE EXCEPTION 'match requires both players to accept their delivery' USING ERRCODE = '23514';
    END IF;
    RETURN;
END $$;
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
        'identity_variants', 'offer_destinations', 'offer_screenings', 'refusals', 'offer_preferences'];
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
        IF (item.before_image IS NULL AND dswt.valid_initial(item.table_name, item.after_image) IS NOT TRUE)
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
    PERFORM dswt.verify_foreign_keys();
    PERFORM dswt.validate_offer(trade_id) FROM dswt.offers;
    PERFORM dswt.validate_event(e) FROM dswt.trade_events e;
    PERFORM dswt.validate_match(m) FROM dswt.matches m;
    PERFORM dswt.validate_acknowledgement(a) FROM dswt.acknowledgements a;
    DROP TABLE pg_temp.wt_replay_rows;
    RETURN row_count;
END $$;
