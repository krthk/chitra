-- 007: whose iCloud library this is, so signing in to another Apple Account can't mix
-- two libraries. A digest of the account's dsid, never the Apple ID. Empty means not
-- known yet: the next account that signs in becomes the owner.
-- skip-if: SELECT 1 FROM pragma_table_info('sources') WHERE name = 'account_id'

ALTER TABLE sources ADD COLUMN account_id TEXT NOT NULL DEFAULT '';
