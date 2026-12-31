#!/usr/bin/env python3
"""Firmware update end to end: a .bin uploaded as an admin, offered in an
upload's reply, downloaded by the real ota.cpp (built for the PC, see
tests/firmware/ota_test.cpp) from the real api/firmware.php. Run by run.sh.
Environment: as api_test.py, plus OTA_BIN (the built program), SM_WORK (folder
of the test's secrets.php) and SM_SCHEMA_013 (migration 013).
"""
import base64, hashlib, http.cookiejar, json, os, random, subprocess, sys, tempfile, time, uuid, urllib.parse, urllib.request
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../tools"))
import sealed
BASE, SOCK, DB, TOKEN = os.environ["SM_BASE"], os.environ["SM_SOCK"], os.environ["SM_DB"], os.environ["SM_TOKEN"]
fails = 0
def check(name, cond, detail=""):
    global fails
    print(("PASS " if cond else "FAIL ") + name + (f"  -> {detail}" if not cond else ""))
    fails += not cond
def sql(q):
    return subprocess.run(["mariadb", "-uroot", "--socket=" + SOCK, DB, "-N", "-e", q],
                          capture_output=True, text=True, check=True).stdout.strip()
def send(op, path, data, headers):
    try:
        with op.open(urllib.request.Request(BASE + path, data=data, headers=headers)) as r: code, raw = r.status, r.read()
    except urllib.error.HTTPError as e: code, raw = e.code, e.read()
    try: return code, json.loads(raw)
    except ValueError: return code, raw
class User:
    def __init__(self, name):
        self.op = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(http.cookiejar.CookieJar()))
        send(self.op, "/api/login.php", urllib.parse.urlencode({"username": name, "password": name + "pass"}).encode(), {})
        self.csrf = send(self.op, "/api/csrf.php", None, {})[1]["csrf"]
    def manage(self, action, file=None, **f):
        b = uuid.uuid4().hex; out = b""
        for k, v in {"action": action, "csrf": self.csrf, **f}.items():
            out += f'--{b}\r\nContent-Disposition: form-data; name="{k}"\r\n\r\n{v}\r\n'.encode()
        if file is not None:
            out += f'--{b}\r\nContent-Disposition: form-data; name="file"; filename="a.bin"\r\n\r\n'.encode() + file + b"\r\n"
        return send(self.op, "/api/manage_devices.php", out + f"--{b}--\r\n".encode(),
                    {"Content-Type": "multipart/form-data; boundary=" + b})

rnd = random.Random(1)
def image(variant, version, size=1548336, token=TOKEN, chip=b"\0\0", magic=b"\xe9"):
    head = bytearray(rnd.randbytes(size))
    head[0:1] = magic; head[12:14] = chip; head[32:36] = b"\x32\x54\xcd\xab"
    text = f"SOLARMON-FW:{variant}:{version};\0{token}\0".encode()
    head[5000:5000 + len(text)] = text
    return bytes(head)
def sealed_post(path, doc, token=TOKEN):
    """Send as a device does. Returns the decrypted reply, or the file's bytes."""
    iv, data = sealed.seal_request(token, doc)
    code, j = send(urllib.request.build_opener(), path, data, {"Content-Type": "application/json"})
    return code, sealed.open_reply(token, json.dumps(j), iv) if isinstance(j, dict) and "sign" in j else j
def upload(dev, running, variant="ds1307", slot=1703936, **extra):
    """One upload as the firmware sends it; returns the offered version or None."""
    body = {"device_id": dev, "fw_version": running, "current_boot_id": 1, "current_boot_uptime_sec": 60, "readings": [], **extra}
    if variant: body |= {"fw_variant": variant, "ota_slot": slot}
    code, j = sealed_post("/api/ingest.php", body)
    check_ok = code == 200 and j.get("ok")
    if not check_ok: check(f"upload of {dev} accepted", False, (code, j))
    return j.get("ota")
def device(dev, version, root=None, **env):
    """Run the real ota.cpp. Returns (its last line, sha256 of the installed image or None)."""
    with tempfile.TemporaryDirectory() as t:
        out = t + "/image"
        r = subprocess.run([os.environ["OTA_BIN"], version, out], capture_output=True, text=True, timeout=60,
                           env={"OTA_HOST": BASE, "OTA_DEVICE": dev, "OTA_ROOT": root or t, **{k: str(v) for k, v in env.items()}})
        img = hashlib.sha256(open(out, "rb").read()).hexdigest() if os.path.exists(out) else None
        return (r.stdout.strip().splitlines() or [""])[-1] + r.stderr, img
def state(dev): return sql(f"SELECT CONCAT(IFNULL(ota_version,'-'),' ',IFNULL(ota_result,'-')) FROM device_meta WHERE device_id='{dev}'")

admin, alice = User("admin"), User("alice")
D = "solar-aa0001"

# ---------- before migration 013 ------------------------------------------------
cols = "fw_variant ota_slot ota_version ota_result ota_at".split()
sql("ALTER TABLE device_meta " + ", ".join("DROP COLUMN " + c for c in cols))
check("before 013: uploads work and nothing is offered", upload(D, "1.3.0") is None)
check("before 013: a download is refused", device(D, "1.3.1")[0] == "error:refused", device(D, "1.3.1"))
code, page = send(admin.op, "/dashboard/devices.php", None, {})
check("before 013: the Devices page opens", code == 200 and D.encode() in page, code)
check("before 013: so does the app's check", admin.manage("check_firmware", device_id=D)[1].get("error") == "run_migration_013")
check("before 013: Update says which migration is missing",
      admin.manage("update_firmware", device_id=D)[1].get("error") == "run_migration_013")
mig = open(os.environ["SM_SCHEMA_013"]).read()
for i in (1, 2):
    r = subprocess.run(["mariadb", "-uroot", "--socket=" + SOCK, DB], input=mig, text=True, capture_output=True)
    check(f"013 runs (time {i})", r.returncode == 0, r.stderr)

# ---------- upload checks ---------------------------------------------------------
good = image("ds1307", "1.3.1")
for name, img, err in [("a text file", b"hello" * 30000, "not_firmware"),
                       ("an ESP32-C3 build", image("ds1307", "1.3.1", chip=b"\5\0"), "not_firmware"),
                       ("another project's firmware", good.replace(b"SOLARMON-FW", b"ACMETER--FW"), "no_version"),
                       ("an unknown variant", image("ds9999", "1.3.1"), "unknown_variant"),
                       ("a build with another token", image("ds1307", "1.3.1", token="other"), "wrong_token"),
                       ("a build too big for a slot", image("ds1307", "1.3.1", size=1703937), "too_big")]:
    code, j = admin.manage("upload_firmware", file=img)
    check(f"refused: {name}", code == 400 and j.get("error") == err, (code, j))
check("owners cannot upload firmware", alice.manage("upload_firmware", file=good)[0] == 403)
code, j = admin.manage("upload_firmware", file=good)
check("admin uploads 1.3.1 for ds1307", code == 200 and (j["variant"], j["version"]) == ("ds1307", "1.3.1"), (code, j))
fwdir = os.environ["SM_WORK"] + "/firmware"
check("stored next to secrets.php", os.listdir(fwdir) and os.path.exists(fwdir + "/ds1307-1.3.1.bin"), os.listdir(fwdir))

# ---------- who gets an offer --------------------------------------------------------
check("not offered until an admin presses Update", upload(D, "1.3.0") is None)
check("a download nobody asked for is refused", device(D, "1.3.1") == ("error:refused", None))
sql(f"UPDATE energy_devices SET owner_user_id=(SELECT id FROM users WHERE username='alice') WHERE device_id='{D}'")
code, j = alice.manage("check_firmware", device_id=D)
check("the app's check, as owner: 1.3.1 is there, an admin must start it",
      code == 200 and (j["fw"]["state"], j["fw"]["version"], j["can_update"]) == ("available", "1.3.1", False), (code, j))
check("the app's check, as admin: may start it", admin.manage("check_firmware", device_id=D)[1].get("can_update") is True)
check("the app's check of somebody else's device: refused", User("bob").manage("check_firmware", device_id=D)[0] == 403)
check("the owner cannot start an update", alice.manage("update_firmware", device_id=D)[1].get("error") == "admin_only")
O = "solar-aa0002"
upload(O, "1.3.0", variant="ssd1306_ds3231")
check("no Update for a device of another variant",
      admin.manage("update_firmware", device_id=O)[1].get("error") == "no_update_for_this_device")
sql(f"UPDATE device_meta SET ota_version='1.3.1' WHERE device_id='{O}'")
check("another variant is never offered this file", upload(O, "1.3.0", variant="ssd1306_ds3231") is None)
check("... and cannot download it either", device(O, "1.3.1") == ("error:refused", None), device(O, "1.3.1"))
U = "solar-aa0003"
upload(U, "1.2.2", variant=None)
check("old firmware: no Update (needs USB first)",
      admin.manage("update_firmware", device_id=U)[1].get("error") == "no_update_for_this_device")
code, j = admin.manage("update_firmware", device_id=D)
check("admin starts the update", code == 200 and j["fw"]["state"] == "waiting", (code, j))
check("Cancel takes it back", admin.manage("cancel_update", device_id=D)[1]["fw"]["state"] == "available" and upload(D, "1.3.0") is None)
admin.manage("update_firmware", device_id=D)
check("the next upload offers 1.3.1", upload(D, "1.3.0") == "1.3.1")
check("not offered to a device whose slot is too small", upload(D, "1.3.0", slot=1000000) is None)

# ---------- the download, by the real ota.cpp ---------------------------------------------
sha = hashlib.sha256(good).hexdigest()
root = tempfile.mkdtemp()
got = device(D, "1.3.1", root=root)
check("the device installs exactly the uploaded file and restarts", got == ("restart", sha), got)
got = device(D, "1.3.1", OTA_GAPS=1)
check("small packets with gaps in between, as over the internet: installed whole", got == ("restart", sha), got)
got = device(D, "", root=root)     # the program is 1.3.0, so 1.3.1 did not come up
check("if the old version runs again, it reports that the new one did not work", got[0] == "rolled_back:1.3.1", got)
for name, env, want in [
        ("one damaged byte", {"OTA_FLIP": 777777}, "error:checksum"),
        ("connection lost half way", {"OTA_CUT": 700000}, "error:download"),
        ("connection stalls", {"OTA_CUT": 700000, "OTA_STALL": 1}, "error:download"),
        ("a forged checksum", {"OTA_HEADER": "X-Fw-Sha256:" + "0" * 64}, "error:signature"),
        ("a forged size", {"OTA_HEADER": "X-Fw-Size:1000"}, "error:signature"),
        ("no signature", {"OTA_HEADER": "X-Fw-Sign:"}, "error:signature"),
        ("too little free memory", {"OTA_HEAP": 15000}, "error:memory")]:
    got = device(D, "1.3.1", **env)
    check(f"{name}: nothing installed", got == (want, None), got)
req = {"device_id": D, "variant": "ds1307", "firmware": "1.3.1", "nonce": "0" * 32}
def raw(token=TOKEN, **ch):
    return sealed_post("/api/firmware.php", req | ch, token)
code, body = raw()
check("the file travels encrypted", code == 200 and len(body) == len(good) and TOKEN.encode() not in body and b"SOLARMON-FW" not in body, code)
check("with another token: refused", raw(token="x")[0] == 401)
check("not encrypted: refused", send(urllib.request.build_opener(), "/api/firmware.php", json.dumps(req).encode(), {})[0] == 401)
check("bad nonce: refused", raw(nonce="zz")[0] == 400)

# ---------- uploads by the real server_link.cpp ------------------------------------------------
def link(doc, *args, **env):
    r = subprocess.run([os.environ["OTA_BIN"], *(args or ("--post", "/api/ingest.php"))], text=True, capture_output=True, timeout=120,
                       input=doc if isinstance(doc, str) else json.dumps(doc), env={"OTA_HOST": BASE, "OTA_DEVICE": D, "OTA_ROOT": root} | {k: str(v) for k, v in env.items()})
    return r.stdout.strip() + r.stderr
lines = ['"' + "x" * n + '"' for n in [*range(0, 400), *range(5000, 5010), 6810]]
out = link("\n".join(lines), "--seal").split("\n")
check("every length is encrypted so that it can be read back", [json.dumps(sealed.open_request(TOKEN, x)[1]) for x in out] == lines, len(out))
row = {"boot_id": 1, "V": 230, "I": 1, "P": 230, "Wh": 5, "PF": 1, "Hz": 50}
def doc(n, **ch): return {"device_id": D, "mac": "a0b1c2aa0001", "fw_version": "1.3.0", "current_boot_id": 1, "current_boot_uptime_sec": 9000,
                          "readings": [row | {"seq": n + i, "sec": 60 * (n + i)} for i in range(25)], **ch}
saved, seen = tempfile.mktemp(), "SELECT COUNT(*) FROM solar_readings WHERE device_id='%s'" % D
got = link(doc(1), LINK_SAVE=saved)
check("25 readings arrive and the reply is understood", got.startswith("200 {") and json.loads(got[4:])["acked_up_to_seq"] == 25 and sql(seen) == "25", got)
check("the reply travels encrypted", "acked" not in open(saved).read() and "server_time" not in open(saved).read())
check("an old reply is refused", link(doc(26), LINK_USE=saved) == "200 refused")
check("a reply that is not encrypted is refused", [open(saved, "w").write('{"ok":true,"acked_up_to_seq":999}'), link(doc(26), LINK_USE=saved)][1] == "200 refused")
n = len(sealed.seal_reply(TOKEN, {"ok": True, "acked_up_to_seq": 50, "server_time": "2026-01-01T00:00:00+05:30"}, "0" * 32))
bad = [i for i in (7, 20, 38, 49, 80, 112, *range(123, n - 2, 9)) if link(doc(26), OTA_FLIP=i) != "200 refused"]
check("one changed byte in the reply: refused", bad == [], bad)
iv, data = sealed.seal_request(TOKEN, doc(51))
bad = [i for i in (7, 38, 49, 112, *range(123, len(data) - 2, 97))
       if send(urllib.request.build_opener(), "/api/ingest.php", data[:i] + (b"A" if data[i:i+1] != b"A" else b"B") + data[i+1:], {})[0] != 401]
check("one changed byte in an upload: refused, nothing stored", bad == [] and sql(seen) == "50", (bad, sql(seen)))
check("a wrong key: refused", sealed_post("/api/ingest.php", doc(51), "other")[0] == 401)
check("another device's MAC: refused", sealed_post("/api/ingest.php", doc(51, mac="a0b1c2aa0002")) == (400, {"ok": False, "error": "wrong_mac"}))
check("a readable upload with the old token header: refused",
      send(urllib.request.build_opener(), "/api/ingest.php", json.dumps(doc(51)).encode(), {"X-Device-Token": TOKEN})[0] == 401 and sql(seen) == "50")

# ---------- outcomes ------------------------------------------------------------------------
check("a failed try is shown and offered again", upload(D, "1.3.0", ota_result="error:download") == "1.3.1" and state(D) == "1.3.1 error:download", state(D))
check("after the update: done, nothing more offered", upload(D, "1.3.1") is None and state(D) == "- ok:1.3.1", state(D))
trial = {"OTA_TRIAL": 1}
got = device(D, "", **trial)
check("new version without an upload in 15 min: goes back", got[0] == "restart", got)
got = device(D, "", **trial, OTA_UPLOAD_OK=1)
check("new version with an upload: kept", got[0] == "confirmed", got)
admin.manage("upload_firmware", file=image("ds1307", "1.3.2"))
upload(D, "1.3.1"); admin.manage("update_firmware", device_id=D)
check("went back: not offered again by itself",
      upload(D, "1.3.1", ota_result="rolled_back:1.3.2") is None and state(D) == "- rolled_back:1.3.2", state(D))
code, j = admin.manage("update_firmware", device_id=D)
check("... until an admin presses Update again", code == 200 and upload(D, "1.3.1") == "1.3.2", (code, j))
admin.manage("upload_firmware", file=image("ds1307", "1.3.3"))
check("a newer file replaces the one being waited for", upload(D, "1.3.1") == "1.3.3")
check("only the current file is kept", sorted(os.listdir(fwdir)) == ["ds1307-1.3.3.bin", "ds1307.json"], os.listdir(fwdir))
sql("DELETE FROM energy_devices WHERE device_id LIKE 'solar-aa%'")   # not in the dashboard scenarios
print(f"\n{fails} failure(s)")
sys.exit(1 if fails else 0)
