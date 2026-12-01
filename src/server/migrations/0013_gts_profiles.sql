-- A retail player replaces this fixed-size preference record at GTS entry.
-- Keep trainer and mail bytes out of the ownership journal.
CREATE TABLE dswt.gts_profiles (
    owner dswt.gts_pid PRIMARY KEY,
    profile bytea NOT NULL CHECK (octet_length(profile) = 100),
    version bigint NOT NULL DEFAULT nextval('dswt.gts_version')
);

-- A validated upload and its eligibility are written in the same transaction.
-- A missing screening can never expose an older listing to an incompatible game.
CREATE TABLE dswt.gts_listing_destinations (
    owner dswt.gts_pid PRIMARY KEY REFERENCES dswt.gts_listings(owner),
    revision bigint NOT NULL,
    destinations integer NOT NULL CHECK (destinations BETWEEN 1 AND 31)
);
