-- A new successful GP login replaces the previous address for this save.
CREATE TABLE dswt.wfc_login_addresses (
    profileid integer PRIMARY KEY REFERENCES dswt.wfc_profiles ON DELETE CASCADE,
    address inet NOT NULL,
    expires_at timestamptz NOT NULL
);
CREATE INDEX wfc_login_address_expiry ON dswt.wfc_login_addresses (expires_at);
