-- SVCLOC identifies the console and cartridge but carries no save PID.
ALTER TABLE dswt.wfc_tokens ADD COLUMN game_code varchar(4);
ALTER TABLE dswt.wfc_login_addresses
    ADD COLUMN game_code varchar(4),
    ADD COLUMN logged_in_at timestamptz NOT NULL DEFAULT clock_timestamp(),
    ADD COLUMN service_token_hash bytea,
    ADD COLUMN receipt_key uuid NOT NULL DEFAULT gen_random_uuid();
CREATE UNIQUE INDEX wfc_validation_token ON dswt.wfc_login_addresses(service_token_hash)
    WHERE service_token_hash IS NOT NULL;
