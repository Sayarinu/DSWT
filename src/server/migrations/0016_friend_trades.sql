-- Invitations and previews never hold assets. Only a confirmed Submit creates
-- an offer. Its permanent room binding keeps it out of the public queue.
CREATE TABLE dswt.friend_rooms (
    code text PRIMARY KEY CHECK (code ~ '^[0-9a-f]{10}$'),
    allow_custom boolean NOT NULL,
    expires_at timestamptz NOT NULL DEFAULT (clock_timestamp() + interval '10 minutes'),
    closed boolean NOT NULL DEFAULT false,
    sealed boolean NOT NULL DEFAULT false
);
CREATE TABLE dswt.friend_members (
    code text NOT NULL REFERENCES dswt.friend_rooms,
    guest boolean NOT NULL,
    save_id dswt.id NOT NULL REFERENCES dswt.save_identities,
    trainer bytea NOT NULL CHECK (octet_length(trainer) = 16),
    preview bytea CHECK (octet_length(preview) = 136),
    slot smallint CHECK (slot BETWEEN 0 AND 5),
    level smallint CHECK (level BETWEEN 1 AND 100),
    PRIMARY KEY (code, guest),
    UNIQUE (code, save_id),
    CHECK ((preview IS NULL) = (slot IS NULL) AND (preview IS NULL) = (level IS NULL))
);
CREATE INDEX friend_members_owner ON dswt.friend_members(save_id);
CREATE TABLE dswt.friend_offers (
    trade_id dswt.id PRIMARY KEY,
    code text NOT NULL,
    save_id dswt.id NOT NULL,
    UNIQUE (code, save_id),
    FOREIGN KEY (code) REFERENCES dswt.friend_rooms(code),
    FOREIGN KEY (trade_id, save_id) REFERENCES dswt.offers(trade_id, save_id)
);
-- Membership can expire after the preview retention period. Check it when the
-- permanent binding is made, while both confirmation and cancellation hold the room lock.
CREATE FUNCTION dswt.require_friend_member() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF NOT EXISTS (SELECT FROM dswt.friend_members WHERE code=NEW.code AND save_id=NEW.save_id) THEN
        RAISE EXCEPTION 'confirmation outside friend room' USING ERRCODE = '23514';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER require_friend_member BEFORE INSERT ON dswt.friend_offers
    FOR EACH ROW EXECUTE FUNCTION dswt.require_friend_member();
CREATE TRIGGER immutable_row BEFORE UPDATE OR DELETE ON dswt.friend_offers
    FOR EACH ROW EXECUTE FUNCTION dswt.reject_change();
CREATE TRIGGER retain_table BEFORE TRUNCATE ON dswt.friend_offers
    FOR EACH STATEMENT EXECUTE FUNCTION dswt.reject_change();
CREATE TRIGGER audit_rows AFTER INSERT ON dswt.friend_offers
    FOR EACH ROW EXECUTE FUNCTION dswt.audit_row('trade_id');

-- Lobby commands have their own sequence. They cannot fence a journaled
-- inventory mutation or advance an older game's reconciliation cursor.
CREATE TABLE dswt.friend_commands (
    save_id dswt.id NOT NULL REFERENCES dswt.save_identities,
    counter dswt.u64 NOT NULL CHECK (counter > 0),
    operation_id dswt.id NOT NULL,
    request_hash dswt.digest NOT NULL,
    outcome bytea NOT NULL CHECK (octet_length(outcome) = 166),
    recorded_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    PRIMARY KEY (save_id, counter),
    UNIQUE (save_id, operation_id)
);
CREATE TABLE dswt.friend_cursors (
    save_id dswt.id PRIMARY KEY REFERENCES dswt.save_identities,
    next_counter dswt.u64 NOT NULL CHECK (next_counter > 1)
);
CREATE INDEX friend_command_age ON dswt.friend_commands(recorded_at);
CREATE INDEX friend_room_expiry ON dswt.friend_rooms(expires_at);

ALTER FUNCTION dswt.valid_initial(name,jsonb) RENAME TO valid_initial_before_rooms;
CREATE FUNCTION dswt.valid_initial(table_name name, image jsonb) RETURNS boolean LANGUAGE sql IMMUTABLE AS $$
    SELECT CASE WHEN table_name = 'friend_rooms' THEN image->'closed' = 'false' AND image->'sealed' = 'false'
        ELSE dswt.valid_initial_before_rooms(table_name, image) END
$$;
ALTER FUNCTION dswt.valid_transition(name,jsonb,jsonb) RENAME TO valid_transition_before_rooms;
CREATE FUNCTION dswt.valid_transition(table_name name, before_image jsonb, after_image jsonb)
RETURNS boolean LANGUAGE sql IMMUTABLE AS $$
    SELECT CASE WHEN table_name = 'friend_rooms' THEN
        before_image - ARRAY['closed','sealed'] = after_image - ARRAY['closed','sealed']
        AND (before_image->'closed' = after_image->'closed' OR after_image->'closed' = 'true')
        AND (before_image->'sealed' = after_image->'sealed' OR
            (before_image->'closed' = 'false' AND after_image->'closed' = 'false' AND after_image->'sealed' = 'true'))
        ELSE dswt.valid_transition_before_rooms(table_name, before_image, after_image) END
$$;
CREATE TRIGGER guard_initial BEFORE INSERT ON dswt.friend_rooms
    FOR EACH ROW EXECUTE FUNCTION dswt.guard_initial();
CREATE TRIGGER guard_transition BEFORE UPDATE ON dswt.friend_rooms
    FOR EACH ROW EXECUTE FUNCTION dswt.guard_transition();
CREATE TRIGGER retain_table BEFORE TRUNCATE ON dswt.friend_rooms
    FOR EACH STATEMENT EXECUTE FUNCTION dswt.reject_change();
CREATE TRIGGER audit_rows AFTER INSERT OR UPDATE ON dswt.friend_rooms
    FOR EACH ROW EXECUTE FUNCTION dswt.audit_row('code');
CREATE UNIQUE INDEX friend_code_issued ON dswt.audit_journal((row_key->>'code'))
    WHERE table_name = 'friend_rooms' AND before_image IS NULL;
CREATE INDEX friend_room_history ON dswt.audit_journal(row_key,sequence)
    WHERE table_name = 'friend_rooms';
CREATE INDEX friend_event_history ON dswt.audit_journal(table_name,row_key)
    WHERE table_name IN ('matches','trade_events');

CREATE FUNCTION dswt.friend_retention() RETURNS interval LANGUAGE sql IMMUTABLE AS $$
    SELECT interval '7 days'
$$;
-- A tombstone removes only the replay projection. Issued codes and every
-- transition remain in the append-only journal. Escrow bindings retain rooms.
CREATE FUNCTION dswt.retire_friend_room() RETURNS trigger LANGUAGE plpgsql
SET search_path = pg_catalog SET timezone = 'UTC' AS $$
BEGIN
    IF OLD.expires_at > statement_timestamp() - dswt.friend_retention() THEN
        RAISE EXCEPTION 'friend room inside retention window' USING ERRCODE = '23514';
    END IF;
    INSERT INTO dswt.audit_journal(table_name,row_key,before_image,after_image)
        VALUES (TG_TABLE_NAME,jsonb_build_object('code',OLD.code),to_jsonb(OLD),'null');
    RETURN OLD;
END $$;
CREATE TRIGGER retire_room BEFORE DELETE ON dswt.friend_rooms
    FOR EACH ROW EXECUTE FUNCTION dswt.retire_friend_room();

CREATE FUNCTION dswt.prune_friend_rooms() RETURNS void LANGUAGE plpgsql AS $$
DECLARE cutoff timestamptz := statement_timestamp() - dswt.friend_retention();
BEGIN
    DELETE FROM dswt.friend_commands WHERE recorded_at <= cutoff;
    DELETE FROM dswt.friend_members m USING dswt.friend_rooms r WHERE r.code=m.code AND r.expires_at <= cutoff;
    DELETE FROM dswt.friend_rooms r WHERE r.expires_at <= cutoff AND NOT EXISTS
        (SELECT FROM dswt.friend_offers f WHERE f.code=r.code);
END $$;

-- Reconstruct the room at the audited event, including the original deadline.
-- A later close or the passage of wall time cannot justify an earlier return.
CREATE FUNCTION dswt.friend_authorized(room_code text, event_table name, event_key jsonb) RETURNS boolean
LANGUAGE sql STABLE AS $$
    SELECT CASE WHEN event_table = 'matches' THEN (r.image->>'sealed')::boolean AND NOT (r.image->>'closed')::boolean
        ELSE (r.image->>'closed')::boolean OR (NOT (r.image->>'sealed')::boolean AND
            (r.image->>'expires_at')::timestamptz <= e.recorded_at) END
    FROM dswt.audit_journal e CROSS JOIN LATERAL (
        SELECT after_image AS image FROM dswt.audit_journal
        WHERE table_name='friend_rooms' AND row_key=jsonb_build_object('code',room_code)
            AND sequence < e.sequence ORDER BY sequence DESC LIMIT 1
    ) r WHERE e.table_name=event_table AND e.row_key=event_key
$$;
CREATE FUNCTION dswt.friend_return(trade uuid) RETURNS boolean LANGUAGE sql STABLE AS $$
    SELECT EXISTS (SELECT FROM dswt.friend_offers f JOIN dswt.friend_rooms r USING(code)
        WHERE f.trade_id = trade AND (r.closed OR (NOT r.sealed AND r.expires_at <= statement_timestamp())))
$$;
CREATE FUNCTION dswt.close_friend_offer() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF NEW.operation_id IS NULL AND NOT dswt.friend_return(NEW.trade_id) AND NOT EXISTS
        (SELECT FROM dswt.offer_screenings WHERE trade_id = NEW.trade_id AND refused) THEN
        RETURN NULL;
    END IF;
    UPDATE dswt.friend_rooms SET closed = true WHERE code =
        (SELECT code FROM dswt.friend_offers WHERE trade_id = NEW.trade_id);
    RETURN NULL;
END $$;
-- A server-initiated return needs an independent cause before it can close
-- the other side. An owner cancellation already has an authenticated operation.
CREATE TRIGGER close_friend_offer AFTER INSERT ON dswt.trade_events
    FOR EACH ROW WHEN (NEW.kind = 4) EXECUTE FUNCTION dswt.close_friend_offer();

-- Both sides of a friend match must have confirmed the same immutable pair.
ALTER FUNCTION dswt.validate_match(dswt.matches) RENAME TO validate_trade_match;
CREATE FUNCTION dswt.validate_match(item dswt.matches) RETURNS void LANGUAGE plpgsql AS $$
DECLARE first_code text; second_code text;
BEGIN
    PERFORM dswt.validate_trade_match(item);
    SELECT code INTO first_code FROM dswt.friend_offers WHERE trade_id = item.first_trade_id;
    SELECT code INTO second_code FROM dswt.friend_offers WHERE trade_id = item.second_trade_id;
    IF first_code IS DISTINCT FROM second_code OR (first_code IS NOT NULL AND NOT EXISTS
        (SELECT WHERE dswt.friend_authorized(first_code,'matches',jsonb_build_object('match_id',item.match_id)))) THEN
        RAISE EXCEPTION 'invalid friend match' USING ERRCODE = '23514';
    END IF;
END $$;

CREATE OR REPLACE FUNCTION dswt.validate_event(item dswt.trade_events) RETURNS void LANGUAGE plpgsql AS $$
DECLARE operation dswt.operations; valid boolean;
BEGIN
    IF item.operation_id IS NOT NULL THEN
        SELECT * INTO operation FROM dswt.operations
            WHERE save_id = item.save_id AND operation_id = item.operation_id;
        IF NOT FOUND OR operation.event_sequence <> item.sequence OR ((item.kind = 6) <> (operation.result <> 1))
            OR (item.kind <> 6 AND operation.opcode <> CASE item.kind WHEN 2 THEN 2 WHEN 4 THEN 4 ELSE 6 END) THEN
            RAISE EXCEPTION 'event operation is inconsistent' USING ERRCODE = '23514';
        END IF;
    ELSIF item.kind = 4 AND NOT EXISTS (SELECT 1 FROM dswt.offer_screenings
            WHERE trade_id = item.trade_id AND refused) AND NOT EXISTS
            (SELECT FROM dswt.friend_offers WHERE trade_id=item.trade_id AND
                dswt.friend_authorized(code,'trade_events',jsonb_build_object('save_id',item.save_id,'sequence',item.sequence))) THEN
        RAISE EXCEPTION 'server return has no refused screening' USING ERRCODE = '23514';
    END IF;
    IF item.kind = 2 THEN
        SELECT EXISTS (SELECT 1 FROM dswt.offers WHERE trade_id = item.trade_id
            AND save_id = item.save_id AND offered_asset_id = item.asset_id) INTO valid;
        IF NOT valid THEN
            RAISE EXCEPTION 'submission event has wrong asset' USING ERRCODE = '23514';
        END IF;
    ELSIF item.kind IN (3, 4) THEN
        SELECT delivery_kind = CASE item.kind WHEN 3 THEN 1 ELSE 2 END INTO valid
            FROM dswt.receipts WHERE receipt_id = item.receipt_id;
        IF valid IS DISTINCT FROM true THEN
            RAISE EXCEPTION 'event delivery kind is inconsistent' USING ERRCODE = '23514';
        END IF;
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
        'identity_variants', 'offer_destinations', 'offer_screenings', 'refusals', 'offer_preferences',
        'gts_listings', 'gts_searches', 'gts_exchanges', 'friend_offers', 'friend_rooms'];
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
        IF item.table_name = 'friend_rooms' AND item.after_image = 'null'::jsonb THEN
            IF previous IS NULL OR (previous->>'expires_at')::timestamptz > item.recorded_at - dswt.friend_retention() THEN
                RAISE EXCEPTION 'invalid room retirement' USING ERRCODE = '23514';
            END IF;
            DELETE FROM pg_temp.wt_replay_rows WHERE table_name=item.table_name AND row_key=item.row_key;
            row_count := row_count + 1;
            CONTINUE;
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

REVOKE ALL ON dswt.friend_rooms, dswt.friend_members, dswt.friend_offers, dswt.friend_commands, dswt.friend_cursors FROM PUBLIC;
REVOKE ALL ON FUNCTION dswt.friend_return(uuid), dswt.close_friend_offer(),
    dswt.validate_match(dswt.matches), dswt.prune_friend_rooms(), dswt.retire_friend_room() FROM PUBLIC;
