-- Solar Monitor — MySQL schema.
-- Apply once via phpMyAdmin (or `mysql -u <user> -p <db> < schema.sql`).
-- Charset: utf8mb4. Engine: InnoDB (for FK + transactions).

SET NAMES utf8mb4;
SET FOREIGN_KEY_CHECKS = 0;

-- Drop in dependency-safe order if re-running. Comment these out for first install.
-- DROP TABLE IF EXISTS device_commands;
-- DROP TABLE IF EXISTS energy_resets;
-- DROP TABLE IF EXISTS solar_readings;
-- DROP TABLE IF EXISTS ingest_log;
-- DROP TABLE IF EXISTS device_meta;
-- DROP TABLE IF EXISTS energy_devices;
-- DROP TABLE IF EXISTS users;

SET FOREIGN_KEY_CHECKS = 1;

-- ---------------- users ----------------
CREATE TABLE IF NOT EXISTS users (
  id              INT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  username        VARCHAR(32)  NOT NULL UNIQUE,
  password_hash   VARCHAR(255) NOT NULL,
  email           VARCHAR(128) NULL,
  is_admin        TINYINT(1)   NOT NULL DEFAULT 0,
  created_at      TIMESTAMP    NOT NULL DEFAULT CURRENT_TIMESTAMP,
  last_login_at   TIMESTAMP    NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- ---------------- energy_devices ----------------
-- Auto-registered the first time an ingest POST arrives.
-- owner_user_id is set by an admin via the admin panel.
CREATE TABLE IF NOT EXISTS energy_devices (
  device_id       VARCHAR(32)  PRIMARY KEY,
  friendly_name   VARCHAR(64)  NOT NULL,
  location        VARCHAR(128) NULL,
  installed_at    DATE         NULL,
  -- Despite the name (kept to preserve the ingest/app API contract), this now
  -- holds the REPLACED meter's last reading in kWh at install, added to the
  -- dashboard's meter readings so they continue from the old meter instead of
  -- zero. (Period total is a difference and never includes it.)
  -- DECIMAL(12,2) so a real cumulative meter reading fits.
  capacity_kw     DECIMAL(12,2) NULL,
  -- Signed manual correction (kWh) added alongside capacity_kw to the
  -- dashboard's Meter reading card and per-bar readings, so the displayed
  -- cumulative (Old kWh + counter + adjustment) matches the physical solar
  -- generation meter. Set to (actual meter - Meter reading shown).
  adjustment_kwh  DECIMAL(12,2) NOT NULL DEFAULT 0,
  notes           TEXT         NULL,
  owner_user_id   INT UNSIGNED NULL,
  first_seen_at   TIMESTAMP    NOT NULL DEFAULT CURRENT_TIMESTAMP,
  FOREIGN KEY (owner_user_id) REFERENCES users(id) ON DELETE SET NULL,
  KEY idx_owner   (owner_user_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- ---------------- device_meta ----------------
CREATE TABLE IF NOT EXISTS device_meta (
  device_id        VARCHAR(32)  PRIMARY KEY,
  fw_version       VARCHAR(16)  NULL,
  -- Firmware updates over Wi-Fi, see migration 013.
  fw_variant       VARCHAR(24)  NULL,
  ota_slot         INT UNSIGNED NULL,
  ota_version      VARCHAR(24)  NULL,
  ota_result       VARCHAR(40)  NULL,
  ota_at           DATETIME     NULL,
  last_sync_at     TIMESTAMP    NULL,
  last_seq         BIGINT UNSIGNED NOT NULL DEFAULT 0,
  last_boot_id     INT UNSIGNED  NOT NULL DEFAULT 0,
  total_readings   BIGINT UNSIGNED NOT NULL DEFAULT 0,
  -- 0 = no per-device override: ingest.php pushes DEFAULT_LOG_INTERVAL_SEC.
  log_interval_sec INT UNSIGNED  NOT NULL DEFAULT 0,
  -- Latest heap sample (see device_heap_log for the series).
  heap_free        INT UNSIGNED  NULL,
  heap_largest     INT UNSIGNED  NULL,
  heap_min         INT UNSIGNED  NULL,
  heap_at          DATETIME      NULL,
  -- Server-pushed maintenance config. NULL = say nothing, device keeps its
  -- compiled default.
  nightly_reboot_enable     TINYINT(1)       NULL,
  nightly_reboot_start_hour TINYINT UNSIGNED NULL,
  nightly_reboot_end_hour   TINYINT UNSIGNED NULL,
  -- 0 = this device's readings still need scanning for counter drops (see
  -- energy_resets); readings.php does it once on first read.
  resets_scanned            TINYINT(1)       NOT NULL DEFAULT 1,
  FOREIGN KEY (device_id) REFERENCES energy_devices(device_id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- ---------------- device_heap_log ----------------
-- Per-POST heap telemetry. A series, not three columns: free falling steadily
-- is a leak, free flat while largest decays is fragmentation, and only the
-- trend tells them apart.
CREATE TABLE IF NOT EXISTS device_heap_log (
  id           BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  device_id    VARCHAR(32)     NOT NULL,
  sampled_at   DATETIME        NOT NULL,
  boot_id      INT UNSIGNED    NOT NULL DEFAULT 0,
  uptime_sec   INT UNSIGNED    NOT NULL DEFAULT 0,
  heap_free    INT UNSIGNED    NOT NULL,
  heap_largest INT UNSIGNED    NOT NULL,
  heap_min     INT UNSIGNED    NOT NULL,
  -- 'wifi' = sampled by the device around its own POST; 'ble' = read off the
  -- device over GATT during an app relay sync. Different memory contexts (a BLE
  -- sync happens with the radio in a different state, often with Wi-Fi down),
  -- so keep them separable rather than plotting one series.
  source       ENUM('wifi','ble') NOT NULL DEFAULT 'wifi',
  created_at   TIMESTAMP       NOT NULL DEFAULT CURRENT_TIMESTAMP,
  KEY idx_device_time (device_id, sampled_at),
  FOREIGN KEY (device_id) REFERENCES energy_devices(device_id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- ---------------- solar_readings ----------------
-- (device_id, seq) UNIQUE makes duplicate POSTs (firmware retry) a no-op.
CREATE TABLE IF NOT EXISTS solar_readings (
  id              BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  device_id       VARCHAR(32)   NOT NULL,
  seq             BIGINT UNSIGNED NOT NULL,
  wall_time       DATETIME       NOT NULL,
  time_confidence ENUM('exact','approx') NOT NULL DEFAULT 'exact',
  boot_id         INT UNSIGNED   NOT NULL,
  sec_since_boot  INT UNSIGNED   NOT NULL,
  voltage         DECIMAL(6,2)   NOT NULL,
  current_a       DECIMAL(8,3)   NOT NULL,
  power_w         DECIMAL(10,2)  NOT NULL,
  energy_wh       DECIMAL(14,2)  NOT NULL,
  power_factor    DECIMAL(4,3)   NOT NULL,
  frequency_hz    DECIMAL(5,2)   NULL,
  ingested_at     TIMESTAMP      NOT NULL DEFAULT CURRENT_TIMESTAMP,
  UNIQUE KEY uq_device_seq    (device_id, seq),
  KEY idx_device_time          (device_id, wall_time),
  KEY idx_device_date_energy   (device_id, wall_time, energy_wh),
  FOREIGN KEY (device_id) REFERENCES energy_devices(device_id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- ---------------- energy_resets ----------------
-- Every drop of the PZEM's cumulative counter between two readings adjacent in
-- seq order (Reset PZEM command, PZEM swap, rollover at 9,999.99 kWh).
-- readings.php adds wh_before back onto every later reading, so totals and
-- meter readings run on one unbroken counter. Maintained by ingest.php.
CREATE TABLE IF NOT EXISTS energy_resets (
  device_id        VARCHAR(32)     NOT NULL,
  seq_after        BIGINT UNSIGNED NOT NULL,   -- first reading after the drop
  wall_time_after  DATETIME        NOT NULL,
  wh_before        DECIMAL(14,2)   NOT NULL,   -- last reading before the drop
  wh_after         DECIMAL(14,2)   NOT NULL,
  PRIMARY KEY (device_id, seq_after),
  FOREIGN KEY (device_id) REFERENCES energy_devices(device_id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- ---------------- ingest_log ----------------
-- Lightweight audit of every POST attempt. Trim manually if it grows.
CREATE TABLE IF NOT EXISTS ingest_log (
  id              BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  device_id       VARCHAR(32)  NULL,
  received_at     TIMESTAMP    NOT NULL DEFAULT CURRENT_TIMESTAMP,
  rows_in_payload INT          NULL,
  rows_inserted   INT          NULL,
  status          VARCHAR(32)  NOT NULL,
  client_ip       VARCHAR(45)  NULL,
  notes           TEXT         NULL,
  KEY idx_device_time (device_id, received_at)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- ---------------- rtc_drift_log ----------------
-- Hourly RTC-vs-NTP drift samples reported by the firmware. Signed seconds:
-- positive = the DS3231 is ahead of true time. Growing magnitude flags a
-- failing RTC crystal or a dying backup battery. rssi_dbm is the Wi-Fi signal
-- strength (negative dBm) captured with the same sample; NULL if not reported.
-- coin_cell_v is the RTC backup coin-cell (CR2032) voltage in volts captured
-- with the same sample; a sagging value warns of RTC time loss. NULL if not
-- reported.
CREATE TABLE IF NOT EXISTS rtc_drift_log (
  id          BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  device_id   VARCHAR(32)   NOT NULL,
  measured_at DATETIME      NOT NULL,
  drift_sec   INT           NOT NULL,
  rssi_dbm    INT           NULL,
  coin_cell_v DECIMAL(5,3)  NULL,
  created_at  TIMESTAMP     NOT NULL DEFAULT CURRENT_TIMESTAMP,
  KEY idx_device_time (device_id, measured_at),
  FOREIGN KEY (device_id) REFERENCES energy_devices(device_id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- ---------------- device_commands ----------------
-- Actions queued from the web Devices page for a device to carry out on its
-- next Wi-Fi sync (ingest reply "cmd"; confirmed by the device's "cmd_done").
-- cmd 'reset_pzem' zeroes the PZEM energy counter. See migration 010.
CREATE TABLE IF NOT EXISTS device_commands (
  id          INT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  device_id   VARCHAR(32)  NOT NULL,
  cmd         VARCHAR(32)  NOT NULL,
  created_at  TIMESTAMP    NOT NULL DEFAULT CURRENT_TIMESTAMP,
  created_by  INT UNSIGNED NULL,
  done_at     DATETIME     NULL,
  KEY idx_device_pending (device_id, done_at),
  FOREIGN KEY (device_id) REFERENCES energy_devices(device_id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- ---------------- First admin user ----------------
-- Do NOT create the admin user via schema.sql — bcrypt hashes need to be
-- generated with PHP's password_hash() on the host. After running this
-- schema, visit
--   https://<your-domain>/bootstrap.php
-- in a browser. It runs ONLY if no admin user exists; you'll set the
-- initial admin username and password from there, then the script
-- refuses to do anything on subsequent visits.
