#!/usr/bin/env bash
# Backend + dashboard tests against a throwaway MariaDB and PHP's built-in
# server. Nothing touches the real database.
#
# Needs: mariadb-server (mariadbd, mariadb-install-db), php with pdo_mysql,
# python3 with the package cryptography. The firmware-update suite also needs g++ and libmbedtls-dev, and is
# skipped without them. The dashboard suite also needs node + playwright (set PLAYWRIGHT to
# its module path if it is not resolvable) and is skipped without them.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
WORK=$(mktemp -d)
SOCK=/tmp/sm-test-$$.sock          # Unix socket paths are capped at 108 chars
DB_PORT=${DB_PORT:-3317}
WEB_PORT=${WEB_PORT:-8097}
export SM_BASE="http://127.0.0.1:$WEB_PORT" SM_SOCK="$SOCK" SM_DB=solar_test SM_TOKEN=testtoken
DB_PID= ; PHP_PID=
cleanup() { [ -n "$PHP_PID" ] && kill "$PHP_PID" 2>/dev/null; [ -n "$DB_PID" ] && kill "$DB_PID" 2>/dev/null; sleep 1; rm -rf "$WORK" "$SOCK"; }
trap cleanup EXIT

echo "== starting MariaDB"
mariadb-install-db --user="$(id -un)" --datadir="$WORK/db" >/dev/null 2>&1
mariadbd --user="$(id -un)" --datadir="$WORK/db" --socket="$SOCK" --pid-file="$WORK/db.pid" \
         --port="$DB_PORT" --bind-address=127.0.0.1 >"$WORK/db.log" 2>&1 &
DB_PID=$!
for _ in $(seq 1 30); do [ -S "$SOCK" ] && break; sleep 1; done
M=(mariadb -uroot --socket="$SOCK")
"${M[@]}" -e "CREATE DATABASE solar_test; CREATE USER app@'127.0.0.1' IDENTIFIED BY 'pw';
              GRANT ALL ON solar_test.* TO app@'127.0.0.1';"
"${M[@]}" solar_test < "$ROOT/backend/schema.sql"
hash() { php -r 'echo password_hash($argv[1], PASSWORD_DEFAULT);' "$1"; }
"${M[@]}" solar_test -e "INSERT INTO users (username, password_hash, is_admin) VALUES
  ('admin', '$(hash adminpass)', 1), ('alice', '$(hash alicepass)', 0), ('bob', '$(hash bobpass)', 0);"

echo "== starting PHP"
cat > "$WORK/secrets.php" <<PHP
<?php
declare(strict_types=1);
define('DB_HOST', '127.0.0.1;port=$DB_PORT');
define('DB_NAME', 'solar_test');
define('DB_USER', 'app');
define('DB_PASS', 'pw');
define('DEVICE_TOKEN', 'testtoken');
define('APP_TIMEZONE', 'Asia/Kolkata');
define('DEFAULT_LOG_INTERVAL_SEC', 900);
define('SESSION_LIFETIME', 3600);
PHP
# A copy, because the dashboard scenarios put an APK into the site.
cp -r "$ROOT/backend/public_html" "$WORK/www"
SOLAR_SECRETS_PATH="$WORK/secrets.php" php -S "127.0.0.1:$WEB_PORT" -t "$WORK/www" >"$WORK/php.log" 2>&1 &
PHP_PID=$!
sleep 1

status=0
echo "== API scenarios"
python3 "$HERE/api_test.py" || status=1

# The device side is the real ota.cpp and server_link.cpp, built for this PC with
# the test's token.
if echo '#include <mbedtls/md.h>' | g++ -E -x c++ - >/dev/null 2>&1; then
  echo "== encrypted uploads and firmware update: the device code against the PHP"
  F="$ROOT/firmware/solar_monitor_ds1307"; O="$WORK/ota"; mkdir -p "$O"
  cp "$F"/{ota.cpp,ota.h,server_link.cpp,server_link.h,identity.h,storage.h,time_source.h,setup_ap.h,ble_service.h} \
     "$ROOT"/tests/firmware/{fake_flash.h,ota_test.cpp} "$O/"
  sed -E 's/^(#define FW_VERSION +).*/\1"1.3.0"/' "$F/config.h" > "$O/config.h"
  echo '#define DEVICE_TOKEN "testtoken"' > "$O/secrets.h"
  mkdir -p "$O/freertos"
  for h in Arduino.h WiFi.h HTTPClient.h Preferences.h Update.h log_serial.h freertos/FreeRTOS.h \
           esp_heap_caps.h esp_mac.h esp_ota_ops.h esp_random.h esp_task_wdt.h; do echo '#include "fake_flash.h"' > "$O/$h"; done
  g++ -std=gnu++20 -O1 -Wall -Wextra -Werror -Wno-unused-function -Wno-deprecated-declarations \
      -I"$O" -o "$O/t" "$O/ota_test.cpp" -lmbedcrypto
  OTA_BIN="$O/t" SM_WORK="$WORK" SM_SCHEMA_013="$ROOT/backend/migrations/013_firmware_update.sql" \
    python3 "$HERE/ota_test.py" || status=1
else
  echo "== firmware update SKIPPED (needs g++ and libmbedtls-dev)"
fi

if node -e "require(process.env.PLAYWRIGHT || 'playwright')" 2>/dev/null; then
  echo "== dashboard scenarios"
  python3 "$HERE/seed_dashboard.py" | "${M[@]}" solar_test
  SM_WWW="$WORK/www" node "$HERE/ui_test.js" || status=1
else
  echo "== dashboard scenarios SKIPPED (node + playwright not found)"
fi

# Sign-ins must be stored next to secrets.php, not in the host's shared
# session folder (whose cleanup ends them after 24 idle minutes).
if ls "$WORK"/sessions/sess_* >/dev/null 2>&1; then
  echo "PASS sessions stored in the private folder next to secrets.php"
else
  echo "FAIL no session files in $WORK/sessions"; status=1
fi

if grep -qiE "fatal|warning|notice|deprecated" "$WORK/php.log"; then
  echo "== PHP reported problems:"; grep -iE "fatal|warning|notice|deprecated" "$WORK/php.log"; status=1
fi
[ $status -eq 0 ] && echo "== backend: ALL PASSED" || echo "== backend: FAILURES"
exit $status
