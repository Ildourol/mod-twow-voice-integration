-- ============================================================================
-- mod-twow-proximity-voice — 001_twow_voice_rollback.sql (characters database)
--
-- STATUS: OPERATOR-APPROVED ONLY — NEVER RUN AUTOMATICALLY.
-- Forward migration: 001_twow_voice_init.sql
-- Forward DDL block SHA-256:
--   f3a5f6088d1b1606e84743f5c1978eaf98b81fc031ac170e70bdc424d46d4060
--
-- Rollback procedure (see README.md and plans/rollback/ROLLBACK_PLAN.md):
--   1. Stop or disable the voice modules in worldserver config:
--        ProximityVoice.Enabled = 0
--        (and disable mod-twow-voice-integration if installed).
--      Tables remain harmlessly unused; this is the preferred first step.
--   2. Back up the characters database (mysqldump --single-transaction).
--   3. Only if full schema removal is explicitly approved, apply the DROP
--      statements below in reverse dependency order on a disposable/test
--      instance first, then production.
--
-- Safety:
--   * No DROP DATABASE, no wildcard, no TRUNCATE.
--   * Only the five twow_voice_* tables created by 001_twow_voice_init.sql.
--   * Does not touch core tables, character_social, or any other module.
-- ============================================================================

DROP TABLE IF EXISTS `twow_voice_speaker_profiles`;
DROP TABLE IF EXISTS `twow_voice_bans`;
DROP TABLE IF EXISTS `twow_voice_mutes`;
DROP TABLE IF EXISTS `twow_voice_account_prefs`;
DROP TABLE IF EXISTS `twow_voice_schema_migrations`;
