# Backend (MilesWeb PHP 8.4 + MySQL)

Server-side counterpart to the ESP32 firmware. Multi-device, multi-user
with admin role.

## Host requirements

- **PHP 8.4** (8.2 minimum — `_db.php` exits early below that). Verified
  on 8.4; uses `Random\Randomizer`, `#[\SensitiveParameter]`,
  `JSON_THROW_ON_ERROR`, `match`, `?type`, `never` return, strict types.
- **MySQL 5.7+ or MariaDB 10.3+** (needs `JSON`-free schema and
  `ON DUPLICATE KEY UPDATE` — both old enough).
- **PDO_MYSQL** extension (default on MilesWeb / any cPanel host).
- **`mod_authz_core`** (for the `Require all denied` in `_config/.htaccess`).
  Standard on every Apache 2.4 install.
- **openssl** extension (default on cPanel hosts).
- **Plain `http://` for the devices.** They upload over HTTP with encrypted content,
  so `/api/ingest.php` and `/api/firmware.php` must answer without a redirect to
  https. If you use https for the website, do not use cPanel's "Force HTTPS
  Redirect"; put this in the site's `.htaccess` instead:

  ```apache
  RewriteEngine On
  RewriteCond %{HTTPS} !=on
  RewriteCond %{REQUEST_URI} !^/api/(ingest|firmware)\.php$
  RewriteRule ^ https://%{HTTP_HOST}%{REQUEST_URI} [R=301,L]
  ```

  To check: `curl -i http://<your-site>/api/ingest.php` must answer
  `405 method_not_allowed`, not `301`.

No Composer dependencies. No build step. No PHP frameworks.

## Layout

```
backend/
├── schema.sql                       ← one-time SQL setup (new installs)
├── migrations/                      ← changes for a database that already exists
└── public_html/                     ← docroot of the solar.aromen.biz subdomain
    ├── _config/
    │   ├── .htaccess                ← Require all denied
    │   ├── secrets.php.example      ← copy to secrets.php, fill in
    │   └── secrets.php              ← gitignored; real creds live here
    ├── api/
    │   ├── _db.php                  ← PDO + auth + helpers
    │   ├── _ui.php                  ← icons, top bar, app download link
    │   ├── _fw.php                  ← firmware files: check, store, sign, offer
    │   ├── ingest.php               ← device POST endpoint (encrypted)
    │   ├── firmware.php             ← device downloads its update (encrypted)
    │   ├── readings.php             ← GET data for dashboard (session auth)
    │   ├── devices.php              ← list user's devices
    │   ├── login.php                ← POST login (form or JSON)
    │   ├── logout.php
    │   ├── admin_users.php          ← admin user CRUD
    │   └── manage_devices.php       ← device settings: owners their own, admins all
    ├── dashboard/
    │   ├── login.php                ← sign-in page
    │   ├── index.php                ← user dashboard with charts
    │   ├── report.php               ← weekly / monthly report
    │   ├── devices.php              ← device settings page (owner / admin)
    │   └── assets/style.css
    ├── app/                         ← solar-monitor.apk goes here (step 7)
    └── admin/
        ├── index.php                ← admin overview + recent ingest log
        ├── users.php                ← create / edit / delete users
        └── devices.php              ← redirects to dashboard/devices.php
```

## Deploy

1. **Database** — create a MySQL DB and user in cPanel:
   ```text
   db name:  <prefix>_solar
   db user:  <prefix>_solarapp     (grant ALL on the db)
   ```
   Then in phpMyAdmin → SQL tab, paste the contents of `schema.sql` and run.

   For a database that already exists, run the files in `migrations/` that it
   does not have yet, in order. **013** adds the firmware update columns; it is
   safe to run twice, and uploads keep working before it is run.

2. **Secrets** — copy `public_html/_config/secrets.php.example` to
   `/home/<cpaneluser>/solar_secrets/secrets.php`, a folder next to (not inside)
   the web folder, and fill in DB creds + token. `_config/secrets.php` also
   works, but firmware updates do not: their files are stored next to
   `secrets.php` and are refused inside the web folder.
   The `DEVICE_TOKEN` value must match `DEVICE_TOKEN` in the `secrets.h` of
   whichever firmware variant you flashed (all sketch folders under
   `firmware/` must carry the same token).

3. **Upload** — drop the contents of `public_html/` into the **solar.aromen.biz**
   subdomain's document root (so the URLs end up at e.g.
   `https://solar.aromen.biz/...`, with no `/solar` path prefix).

4. **Verify .htaccess works** (only if `secrets.php` is in `_config/`) — visit
   `https://solar.aromen.biz/_config/secrets.php` in a browser. Should return
   403. If it serves the file, your host doesn't honor `Require all denied` —
   move `_config/` outside the docroot and adjust `require_once` paths
   in `api/_db.php`.

5. **First admin login** — visit
   `https://solar.aromen.biz/bootstrap.php`. The page creates the
   first admin account from a form, then locks itself the moment any
   admin row exists. Sign in at `/dashboard/login.php` afterwards
   and (optionally) delete `bootstrap.php` from the server.

6. **Point a device** — confirm `INGEST_HOST_DEFAULT` (firmware
   `config.h`) is `http://solar.aromen.biz` or push a different value via
   BLE. Power on the ESP32; within ~30 s its heartbeat POST lands and
   the device auto-registers. Then Devices to bind it to a user.

7. **Android app download** — build the app, rename the APK to
   `solar-monitor.apk` and upload it to `app/` (keep the `.htaccess` there).
   Every page then shows a download link at the bottom; without the file there
   is no link. The APK contains the Bluetooth key, and anyone who knows the
   address can download it.

## Routes

### Device-facing

| Method | URL | Auth | Purpose |
|---|---|---|---|
| POST | `/api/ingest.php` | encrypted with `DEVICE_TOKEN` | data ingest |
| POST | `/api/firmware.php` | encrypted with `DEVICE_TOKEN` | download the update an admin chose for this device |

**Encryption.** Request and reply are each a JSON envelope
`{"iv":…,"sign":…,"data":…}`: `data` is the JSON text below, AES-256-CTR encrypted;
`sign` is an HMAC-SHA256. Both keys come from `DEVICE_TOKEN`, which is never sent.
The reply's signature covers the request's `iv`, so an old or forged reply is
refused by the device. The code is `api/_sealed.php` here and `server_link.cpp` in
the firmware; `tools/sealed.py` does the same for tests. The request also carries
the board's Wi-Fi MAC, which must fit its `device_id`. An app relay (session +
`X-CSRF`) is ordinary JSON.

Request text: per spec §3.5, plus `Hz` per reading. Reply text:

```json
{
  "ok": true,
  "acked_up_to_seq": 1248,
  "server_time": "2026-06-20T17:24:32+05:30",
  "log_interval_sec": 900
}
```

`log_interval_sec` is the effective cadence for the device — taken from
`device_meta.log_interval_sec` (per-device override), falling back to
`DEFAULT_LOG_INTERVAL_SEC` from `secrets.php`.

**Plausibility gate:** a reading no PZEM-004T-100A can produce (V outside
0–300, I outside 0–100 A, P outside 0–23 kW or above V×I, PF outside 0–1,
energy outside 0–9,999,990 Wh, Hz outside 45–65 with mains present) is not
stored but still acked, and `ingest_log.notes` says how many were skipped.
Migration 011 removes such rows that were stored before the gate.

**Queued commands** (migration 010, firmware 1.2.0+): a command queued from the
web Devices page is added to the device's own (encrypted) replies as
`"cmd": {"id": 7, "name": "reset_pzem"}` until the device confirms it with
`"cmd_done": 7` in a later request; `device_commands.done_at` is then set. App
relay replies never carry it. The firmware runs each id once.

### Firmware updates (firmware 1.3.0+, migration 013)

There is one file per hardware variant, stored in `firmware/` next to
`secrets.php`. An admin uploads it on the Devices page. The server reads the
variant and version from the text `SOLARMON-FW:<variant>:<version>;` inside the
file, and refuses a file that is not an ESP32 app, has no such text, does not
fit a slot (1664 KB) or was built with another `DEVICE_TOKEN`.

1. The device sends `fw_variant`, `ota_slot` (size of its free slot) and
   `ota_result` with its uploads. App relay uploads don't carry or change these.
2. An admin presses **Update** here or in the app (`manage_devices.php`, actions
   `check_firmware` for any owner and `update_firmware` for admins). The reply to the device's next upload then has
   `"ota": "<version>"`, only when the stored file is for that device's variant.
3. The device asks `firmware.php` with its variant, version and a random number.
   The reply is encrypted (AES-256-CTR) and signed (HMAC-SHA256 over device,
   random number, variant, version, size and SHA-256), both with keys derived
   from `DEVICE_TOKEN`. The device checks the signature before it writes and the
   SHA-256 before it switches.
4. The new version must upload once within 15 minutes, or the device returns to
   the old one and reports `rolled_back:<version>`.

Texts on the Devices page: *Update*, *Waiting* + *Cancel*, *Up to date*, *Needs
one USB upload first*, *went back* / *failed*. Owners see the text; only admins
have the buttons, because a bad file could stop many devices at once.

### Browser / Android app

All require a session cookie (`solar_sess`) from POST `/api/login.php`.

| Method | URL | Auth | Purpose |
|---|---|---|---|
| POST | `/api/login.php` | none | `{username,password}` → session |
| GET/POST | `/api/logout.php` | any | clear session |
| GET | `/api/devices.php` | session | list devices user can see |
| GET | `/api/readings.php` | session | data points; query params: `device_id`, `from`, `to`, `aggregate=raw\|hourly\|daily\|monthly` |
| POST | `/api/admin_users.php` | admin | `action=list\|create\|set_password\|set_admin\|delete` (CSRF) |
| POST | `/api/manage_devices.php` | owner / admin | `action=list\|bind\|rename\|set_interval\|set_maintenance\|reset_pzem\|delete` (CSRF); admin only: `upload_firmware\|update_firmware\|cancel_update`. `reset_pzem` queues a PZEM counter reset for the device's next Wi-Fi sync; `delete` removes the device and its records from the cloud only (the device re-registers, unowned, on its next sync). Owners act on their own devices only and may only release one (`bind` with blank `user_id`); giving a device to another user is admin-only. |
| POST | `/api/reset_device_data.php` | owner / admin | clear a device's cloud readings, keep the device (CSRF) |

### Pages

| URL | Auth | Purpose |
|---|---|---|
| `/dashboard/login.php` | none | sign-in form |
| `/dashboard/` | session | charts: Today / 7 d / 30 d / 12 mo / custom From-To range |
| `/dashboard/report.php` | session | weekly / monthly report |
| `/admin/` | admin | overview + recent ingest activity |
| `/admin/users.php` | admin | user CRUD |
| `/dashboard/devices.php` | session | device settings: name, location, old-meter kWh, adjustment, log interval, maintenance, health, firmware update state, clear readings, release / delete. Owners see their own devices; admins see all, pick the owner, and upload and install firmware. |
| `/admin/devices.php` | admin | redirects to `/dashboard/devices.php` |

## Aggregations

`readings.php?aggregate=hourly|daily|monthly` groups rows by bucket and
computes energy generated in the bucket from the PZEM's monotonically
increasing `Wh` counter. Buckets **telescope**: each one spans from its own
first reading to the *next* bucket's first reading (the last one runs to the
window's highest reading), so the buckets sum exactly to `total_kwh` —
`MAX(energy_wh) - MIN(energy_wh)` over the whole window — and nothing is lost
in the gaps between buckets.

**Counter resets.** The PZEM's counter restarts at 0 on the app's "Reset
PZEM" command or a PZEM swap, and rolls over at 9,999.99 kWh. `ingest.php`
records every drop between two readings adjacent in `seq` order in
`energy_resets` (migration 009), and `readings.php` adds each drop's
`wh_before` back onto every later reading, so all of the above runs on one
unbroken counter. Devices with data from before migration 009 are scanned once,
the first time their readings are requested.

**Reading numbers (`seq`).** `(device_id, seq)` is unique and duplicates are
ignored, so a re-sent batch is harmless. A device whose counter restarts at 1
(full flash erase, factory reset, a new board under the same `device_id`) would
otherwise have every new row silently dropped and still acked. So the device
sends `seq_fresh: true` until its counter has been lined up, and `ingest.php`
also checks whether any seq in the batch is already stored for a *different*
reading (another boot / uptime; an exact re-send matches). In either case it
stores nothing and answers `{"ok": false, "error": "seq_base_required",
"seq_base": N}` with N = the highest seq it holds. The device adds N to every
buffered row and to its counter and sends again; the Android relay passes N to
the device with the `{"cmd":"seq_base","base":N}` BLE command and re-syncs.

**Row timestamps.** The firmware stamps each row with its RTC/NTP epoch (`t`)
when the clock is known. Rows from the current boot are still placed by uptime
offset from `sync_wall_time` (exact, and it corrects an RTC that was off when
the row was logged); rows from earlier boots use `t`, because the boot chain
cannot see how long the device was powered off between boots.

The response also carries `meter_wh` / `meter_at`: the device's newest
cumulative reading and when it was logged, ignoring the requested window
entirely. `total_kwh` is always a difference (what was generated inside the
window); `meter_wh` is the running total. The dashboard keeps them in
separate cards — "Period total" and "Meter reading" — so a range can never
read like a lifetime figure.

Each point carries the two meter readings its energy is the difference of,
`wh_start` and `wh_end` (Wh, `wh_end - wh_start == kwh * 1000`); the dashboard
prints them under the chart. Consecutive buckets share a reading — one
bucket's `wh_end` is the next one's `wh_start`. Also returns `P_avg`,
`P_peak`, `V_avg`, `samples`, and `approx` (true if any rows in the
bucket had `time_confidence='approx'`).

## Heartbeat POSTs

Devices POST every ~hour even with no readings, so the server can push
fresh `log_interval_sec` / `server_time` to idle devices. Heartbeat
requests look identical to data requests but have an empty
`readings: []` array. The endpoint treats them as ordinary POSTs;
`acked_up_to_seq` will be 0.

## Security TODO list

- [x] Device traffic is encrypted and signed; the API key is never sent
- [ ] Refuse a repeated upload. Somebody who recorded one can send it again; its
      readings are already stored, so only "last sync" and the health values change.
- [ ] Rate-limit `/api/login.php` per source IP
- [ ] HTTPS for the website and the app: over http, passwords travel readable
- [ ] Bonding on BLE before opening Wi-Fi credential characteristic
