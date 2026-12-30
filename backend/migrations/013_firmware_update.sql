-- Migration 013 — firmware updates over Wi-Fi (firmware 1.3.0+)
--
-- Run once (phpMyAdmin -> SQL). Until it has run, uploads work as before and
-- the Devices page offers no updates. Safe to run again: IF NOT EXISTS (MariaDB).
--
--   fw_variant   hardware variant the device reports; decides which file it gets
--   ota_slot     free app slot it reports, in bytes; 0 = needs a USB upload first
--   ota_version  version an admin asked this device to install; NULL = none
--   ota_result   how the last update went: ok:<v>, rolled_back:<v>, error:<why>
--   ota_at       when that was reported

ALTER TABLE device_meta
  ADD COLUMN IF NOT EXISTS fw_variant  VARCHAR(24)  NULL AFTER fw_version,
  ADD COLUMN IF NOT EXISTS ota_slot    INT UNSIGNED NULL AFTER fw_variant,
  ADD COLUMN IF NOT EXISTS ota_version VARCHAR(24)  NULL AFTER ota_slot,
  ADD COLUMN IF NOT EXISTS ota_result  VARCHAR(40)  NULL AFTER ota_version,
  ADD COLUMN IF NOT EXISTS ota_at      DATETIME     NULL AFTER ota_result;
