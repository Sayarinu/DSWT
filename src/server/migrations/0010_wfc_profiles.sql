-- The console supplies its WFC ID. GP uses a separate signed 32-bit user ID.
CREATE TABLE dswt.wfc_users (
    userid integer GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    nas_id varchar(13) NOT NULL UNIQUE CHECK (nas_id ~ '^[0-9]{13}$'),
    salt text NOT NULL,
    verifier text NOT NULL
);

-- gsbrcd includes the shared game code and this save's player ID.
CREATE TABLE dswt.wfc_profiles (
    profileid integer GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    userid integer NOT NULL REFERENCES dswt.wfc_users,
    gsbrcd varchar(11) NOT NULL,
    lastname varchar(30) NOT NULL DEFAULT '',
    UNIQUE (userid, gsbrcd)
);

CREATE TABLE dswt.wfc_tokens (
    token_hash bytea PRIMARY KEY CHECK (octet_length(token_hash) = 32),
    profileid integer NOT NULL REFERENCES dswt.wfc_profiles,
    challenge varchar(8) NOT NULL,
    uses smallint NOT NULL DEFAULT 0 CHECK (uses BETWEEN 0 AND 3),
    expires_at timestamptz NOT NULL DEFAULT (now() + interval '2 minutes')
);
CREATE INDEX wfc_token_expiry ON dswt.wfc_tokens (expires_at);
