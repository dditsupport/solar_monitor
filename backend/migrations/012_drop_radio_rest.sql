-- Migration 012 — drop the radio-rest maintenance settings
--
-- Run once (phpMyAdmin -> SQL), AFTER uploading the matching backend files
-- (api/ingest.php, api/manage_devices.php, dashboard/devices.php): until then
-- those still read these columns and would fail.
--
-- Firmware 1.2.2 removed the periodic "radio rest" (Wi-Fi and BLE taken
-- off-air on a timer) and with it the two server-pushed settings below. The
-- stuck-Wi-Fi recovery that used it now simply reconnects Wi-Fi, with nothing
-- to configure. Safe to run again: IF EXISTS (MariaDB).

ALTER TABLE device_meta
  DROP COLUMN IF EXISTS radio_rest_interval_sec,
  DROP COLUMN IF EXISTS radio_rest_duration_sec;
