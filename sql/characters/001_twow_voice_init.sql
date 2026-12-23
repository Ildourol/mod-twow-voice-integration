-- ============================================================================
-- mod-twow-proximity-voice — 001_twow_voice_init.sql (characters database)
-- Target: MariaDB 10.x+ / InnoDB / utf8mb4
--
-- STATUS: PROPOSED ADDITIVE MIGRATION — NOT AUTO-EXECUTED BY THIS MODULE.
-- Zero live database operations were run in Phase 02. Apply only after explicit
-- operator approval and backup, preferably against a disposable MariaDB instance
-- first (TEST-DB-01).
--
-- Properties:
--   * Additive only: CREATE TABLE IF NOT EXISTS, no DROP/TRUNCATE/DELETE/UPDATE.
--   * Zero destructive defaults: cloud audio/LLM opt-ins default 0; proximity
--     voice_enabled defaults 0 (explicit ".voice optin on" required); no seed rows.
--   * Safe defaults match docs/database/MARIADB_SCHEMA_PROPOSAL.md verbatim.
--   * Explicit ledger row records the SHA-256 checksum of the DDL block below.
--
-- Checksum verification:
--   The checksum in twow_voice_schema_migrations.migration_id =
--   '001_twow_voice_init' is SHA-256 over the exact UTF-8 bytes between the
--   TWV-CHECKSUM-BEGIN and TWV-CHECKSUM-END markers (inclusive, LF line endings).
--   Recompute before applying if this file is ever modified.
--
-- Rollback: see 001_twow_voice_rollback.sql (operator-approved only; disable
-- modules first; tables are harmless while unused).
-- ============================================================================

-- TWV-CHECKSUM-BEGIN
CREATE TABLE IF NOT EXISTS `twow_voice_schema_migrations` (
  `migration_id` VARCHAR(64) NOT NULL,
  `checksum_sha256` CHAR(64) NOT NULL,
  `applied_at` TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  PRIMARY KEY (`migration_id`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS `twow_voice_account_prefs` (
  `account_id` INT UNSIGNED NOT NULL,
  `preset_mode` VARCHAR(16) NOT NULL DEFAULT 'hybrid',
  `cloud_audio_opt_in` TINYINT(1) NOT NULL DEFAULT 0,
  `cloud_llm_opt_in` TINYINT(1) NOT NULL DEFAULT 0,
  `disclosure_version` VARCHAR(32) NOT NULL DEFAULT '',
  `opted_in_at` TIMESTAMP NULL DEFAULT NULL,
  `spatial_enabled` TINYINT(1) NOT NULL DEFAULT 1,
  `voice_enabled` TINYINT(1) NOT NULL DEFAULT 0,
  `updated_at` TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (`account_id`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS `twow_voice_mutes` (
  `owner_guid` BIGINT UNSIGNED NOT NULL,
  `muted_guid` BIGINT UNSIGNED NOT NULL,
  `created_at` TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  PRIMARY KEY (`owner_guid`, `muted_guid`),
  KEY `idx_muted_guid` (`muted_guid`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS `twow_voice_bans` (
  `account_id` INT UNSIGNED NOT NULL,
  `reason` VARCHAR(255) NOT NULL DEFAULT '',
  `banned_by` INT UNSIGNED NOT NULL DEFAULT 0,
  `expires_at` TIMESTAMP NULL DEFAULT NULL,
  `created_at` TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  PRIMARY KEY (`account_id`),
  KEY `idx_expires_at` (`expires_at`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS `twow_voice_speaker_profiles` (
  `speaker_key` VARCHAR(64) NOT NULL,
  `slot_id` VARCHAR(32) NOT NULL,
  `variant_id` TINYINT UNSIGNED NOT NULL DEFAULT 0,
  `catalog_version` SMALLINT UNSIGNED NOT NULL DEFAULT 1,
  `updated_at` TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (`speaker_key`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
-- TWV-CHECKSUM-END

INSERT INTO `twow_voice_schema_migrations` (`migration_id`, `checksum_sha256`)
VALUES ('001_twow_voice_init', 'f3a5f6088d1b1606e84743f5c1978eaf98b81fc031ac170e70bdc424d46d4060')
ON DUPLICATE KEY UPDATE `checksum_sha256` = 'f3a5f6088d1b1606e84743f5c1978eaf98b81fc031ac170e70bdc424d46d4060';
