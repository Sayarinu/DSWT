-- Each direction has its own request and signature. Either acceptance joins the pair.
CREATE TABLE dswt.wfc_buddies (
    requester integer NOT NULL REFERENCES dswt.wfc_profiles,
    recipient integer NOT NULL REFERENCES dswt.wfc_profiles,
    reason varchar(1024) NOT NULL,
    signature varchar(32) NOT NULL CHECK (signature ~ '^[0-9a-f]{32}$'),
    requested_at timestamptz NOT NULL DEFAULT now(),
    authorised boolean NOT NULL DEFAULT false,
    notice_pending boolean NOT NULL DEFAULT false CHECK (NOT notice_pending OR authorised),
    PRIMARY KEY (requester, recipient),
    CHECK (requester <> recipient)
);
CREATE INDEX wfc_pending_expiry ON dswt.wfc_buddies (requested_at) WHERE NOT authorised;
CREATE INDEX wfc_buddy_recipient ON dswt.wfc_buddies (recipient, requester);
CREATE INDEX wfc_search_lastname ON dswt.wfc_profiles (lastname, left(gsbrcd, 4), profileid);
