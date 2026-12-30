// Dashboard browser scenarios against a live backend (see run.sh).
// Environment: SM_BASE; PLAYWRIGHT (module path, default 'playwright');
// SM_WWW (the folder being served, to put an APK in); SM_SHOT_DIR (optional): save screenshots there (readings table and whole
// pages, phone and desktop, light and dark).
// CHARTJS_DIR (optional): a folder holding chart.umd.js and
// chartjs-adapter-date-fns.bundle.min.js, served in place of the CDN when the
// CDN is not reachable from the test machine.
const { chromium } = require(process.env.PLAYWRIGHT || 'playwright');
const fs = require('fs');
const BASE = process.env.SM_BASE || 'http://127.0.0.1:8097';
let fails = 0;
const check = (n, c, d='') => { console.log((c ? 'PASS ' : 'FAIL ') + n + (d !== '' ? '  -> ' + JSON.stringify(d) : '')); if (!c) fails++; };
(async () => {
  const b = await chromium.launch();
  const ctx = await b.newContext({ timezoneId: 'Asia/Kolkata', viewport: { width: 1250, height: 1000 },
    deviceScaleFactor: process.env.SM_SHOT_DIR ? 2 : 1 });
  const p = await ctx.newPage();
  const errs = []; p.on('pageerror', e => errs.push(e.message));
  const reqs = [];
  let delayDaily = false;
  if (process.env.CHARTJS_DIR) {
    const dir = process.env.CHARTJS_DIR;
    await p.route('https://cdn.jsdelivr.net/**', r => r.fulfill({
      path: dir + (r.request().url().includes('adapter') ? '/chartjs-adapter-date-fns.bundle.min.js' : '/chart.umd.js'),
      contentType: 'application/javascript' }));
  }
  await p.route('**/api/readings.php**', async r => {
    const u = new URL(r.request().url()); reqs.push(u.searchParams);
    if (delayDaily && u.searchParams.get('aggregate') === 'daily') await new Promise(res => setTimeout(res, 1500));
    r.continue();
  });
  await p.goto(BASE + '/dashboard/login.php');
  await p.fill('input[name=username]', 'admin'); await p.fill('input[name=password]', 'adminpass');
  await Promise.all([p.waitForNavigation(), p.click('button[type=submit]')]);
  await p.goto(BASE + '/dashboard/?device_id=dev-c');
  await p.waitForTimeout(1500);
  const txt = s => p.textContent(s);

  // The test data ends now and has sun from 6:00. In the first minutes of a day
  // there are not yet two readings to make a row of, and before sunrise no energy.
  const ist = new Date(Date.now() + 5.5 * 3600e3), minute = ist.getUTCHours() * 60 + ist.getUTCMinutes();
  const noRowToday = minute < 16 ? 1 : 0;

  // Today
  const todayPeriod = await txt('#stat-total');
  check('Today renders, period total > 0 (0 before sunrise)', minute < 6 * 60 + 31 ? parseFloat(todayPeriod) >= 0 : parseFloat(todayPeriod) > 0, todayPeriod);

  // Same section order as the app's Cloud tab: energy, power, readings table.
  const order = await p.$$eval('main > section.card', s => s.map(x => x.querySelector('h2 .t').textContent.trim()));
  check('sections: energy, then power, then meter readings',
        JSON.stringify(order) === JSON.stringify(["Today's energy (per hour)", 'Power', 'Meter readings per bar']), order);
  const page = async name => {
    if (!process.env.SM_SHOT_DIR) return;
    for (const scheme of ['light', 'dark']) {
      await p.emulateMedia({ colorScheme: scheme }); await p.waitForTimeout(700);
      await p.screenshot({ path: `${process.env.SM_SHOT_DIR}/${name}-${scheme}.png`, fullPage: true });
    }
    await p.emulateMedia({ colorScheme: 'light' }); await p.waitForTimeout(700);
  };
  await page('dashboard-desktop');

  // 7 days: whole days, peak is the real peak
  await p.click('button[data-range="7d"]'); await p.waitForTimeout(1200);
  const fromParam = reqs.filter(q => q.get('aggregate') === 'daily').pop().get('from');
  check('7 days starts at local midnight 6 days back', /T00:00:00$/.test(fromParam), fromParam);
  const rows7 = await p.$$eval('#readings-body tr', t => t.map(r => r.children[0].textContent));
  check('7 days -> 7 whole-day rows', rows7.length === 7 - noRowToday, rows7);
  check('Peak on 7 days is the real 2543 W peak, not a daily average', (await txt('#stat-peak')) === '2543', await txt('#stat-peak'));

  // 30 days spans the PZEM reset (10 days ago)
  await p.click('button[data-range="30d"]'); await p.waitForTimeout(1200);
  const total30 = parseFloat(await txt('#stat-total'));
  const rows30 = await p.$$eval('#readings-body tr', t => t.map(r => parseFloat(r.children[1].textContent)));
  const sum30 = rows30.reduce((a, x) => a + x, 0);
  const maxDay = Math.max(...rows30);
  check('30 days: no giant/negative day across the counter reset', maxDay < 20 && Math.min(...rows30) >= 0, { maxDay });
  check('30 days: 30 rows, rows sum to Period total', rows30.length === 30 - noRowToday && Math.abs(sum30 - total30) < 0.05, { n: rows30.length, sum30, total30 });
  const ends = await p.$$eval('#readings-body tr', t => t.map(r => parseFloat(r.children[3].textContent.replace(/,/g, ''))));
  check('meter readings keep rising through the reset', ends.every((v, i) => i === 0 || v <= ends[i - 1] + 1e-6), ends.slice(0, 3));
  check('Meter reading card = newest end reading', Math.abs(parseFloat((await txt('#stat-meter')).replace(/,/g, '')) - ends[0]) < 0.01,
        [await txt('#stat-meter'), ends[0]]);

  // Phone width (360 px, a small Android), with the widest numbers (30 days, 5-digit meter readings):
  // the readings table fits without sideways scrolling, so End and
  // Generated stay on screen.
  await p.setViewportSize({ width: 360, height: 800 });
  await p.waitForTimeout(400);
  const shot = async name => process.env.SM_SHOT_DIR &&
    (await p.locator('#readings-card').screenshot({ path: `${process.env.SM_SHOT_DIR}/${name}.png` }));
  await shot('readings-30d-phone');
  const fit = await p.evaluate(() => {
    const t = document.querySelector('table.readings');
    const card = document.getElementById('readings-card');
    const last = t.querySelector('tbody tr td:last-child').getBoundingClientRect();
    return { table: [t.scrollWidth, t.clientWidth], card: card.getBoundingClientRect().right,
             lastCell: last.right, page: [document.documentElement.scrollWidth, innerWidth],
             heads: [...t.querySelectorAll('thead th')].map(th => th.innerText.trim()) };
  });
  check('phone: readings table fits (no sideways scroll, End column visible)',
        fit.table[0] <= fit.table[1] + 1 && fit.lastCell <= fit.card + 1 && fit.page[0] <= fit.page[1], fit);
  check('phone: short column labels', JSON.stringify(fit.heads.slice(1)) === '["GENERATED","START","END"]', fit.heads);
  await p.click('button[data-range="today"]'); await p.waitForTimeout(1200);
  await shot('readings-today-phone');
  const phone = await p.evaluate(() => ({
    page: [document.documentElement.scrollWidth, innerWidth],
    ranges: [...document.querySelectorAll('.range-buttons button')].map(b => b.scrollWidth <= b.clientWidth + 1),
    energyH: Math.round(energyChart.chartArea.height), powerH: Math.round(powerChart.chartArea.height),
  }));
  check('phone: no sideways scroll, range labels fit, charts keep a real plot',
        phone.page[0] <= phone.page[1] && phone.ranges.every(Boolean) && phone.energyH >= 150 && phone.powerH >= 150, phone);
  await page('dashboard-phone');
  // Reports page on the same phone: the 7-line hourly chart keeps a real plot
  // area under its legend (it used to collapse to a flat strip at 0).
  await p.goto(BASE + '/dashboard/report.php?device_id=dev-c');
  await p.waitForTimeout(1500);
  const area = await p.evaluate(() => chart && { h: Math.round(chart.chartArea.height), lines: chart.data.datasets.length });
  check('phone: report hourly chart has a usable plot area', area && area.h >= 180 && area.lines > 0, area);
  await page('report-phone');
  await p.goto(BASE + '/dashboard/?device_id=dev-c'); await p.waitForTimeout(1500);
  await p.setViewportSize({ width: 1250, height: 1000 });

  // The top bar is the same on every signed-in page, with the open page marked.
  const bars = {};
  for (const path of ['/dashboard/', '/dashboard/report.php', '/dashboard/devices.php', '/admin/', '/admin/users.php']) {
    await p.goto(BASE + path);
    bars[path] = await p.evaluate(() => ({
      all: [...document.querySelectorAll('.topbar nav a')].map(a => a.textContent).join('|'),
      here: [...document.querySelectorAll('.topbar nav [aria-current=page]')].map(a => a.textContent).join('|'),
      app: document.querySelectorAll('.app-link').length }));
  }
  check('one top bar on all five pages, open page marked',
        new Set(Object.values(bars).map(x => x.all)).size === 1 &&
        Object.values(bars).map(x => x.here).join() === 'Dashboard,Reports,Devices,Admin,Users', bars);
  check('no app download link while there is no APK', Object.values(bars).every(x => x.app === 0));
  fs.writeFileSync(process.env.SM_WWW + '/app/solar-monitor.apk', Buffer.alloc(3 << 20));
  await p.goto(BASE + '/dashboard/devices.php');
  const href = await p.getAttribute('.app-link', 'href');
  const dl = await p.request.get(BASE + href);
  check('app download link appears with the APK and works', dl.ok() && (await dl.body()).length === 3 << 20, href);

  // Firmware card and the update field of each device.
  const fwText = id => p.textContent(`.dev[data-id="${id}"] .fw-text`);
  const fwBtn = async id => { const b = p.locator(`.dev[data-id="${id}"] .fw-go`); return (await b.isVisible()) ? b.textContent() : null; };
  const pick = async (name, buffer) => { await p.setInputFiles('#fw-file', { name, mimeType: 'application/octet-stream', buffer }); await p.click('#fw-upload'); };
  await pick('x.bin', Buffer.alloc(200000));
  await p.waitForSelector('#fw-msg.bad');
  check('firmware card: a wrong file is refused with a reason', (await txt('#fw-msg')).includes('not an app file'), await txt('#fw-msg'));
  const bin = Buffer.alloc(300000); bin[0] = 0xE9; bin.writeUInt32LE(0xABCD5432, 32);
  bin.write('SOLARMON-FW:ds1307:1.3.1;\0testtoken\0', 5000);
  await Promise.all([p.waitForNavigation(), pick('solar_monitor_ds1307.ino.bin', bin)]);
  const files = (await txt('.fw-files')).replace(/\s+/g, ' ');
  check('firmware card: lists the uploaded version', /No display, DS1307 ?1\.3\.1/.test(files), files);
  const states = {};
  for (const id of ['dev-c', 'fw-usb', 'fw-wait', 'fw-back', 'fw-new', 'fw-other']) states[id] = [await fwText(id), await fwBtn(id)];
  check('update field: one text and button per state',
        states['dev-c'][1] === 'Update to 1.3.1' && states['fw-usb'][0].startsWith('Needs one USB upload') && states['fw-usb'][1] === null &&
        states['fw-wait'][0].includes('Last try failed') && states['fw-wait'][1] === 'Cancel' &&
        states['fw-back'][0].includes('went back to 1.3.0') && states['fw-back'][1] === 'Try again' &&
        states['fw-new'][0].startsWith('Up to date') && states['fw-new'][1] === null &&
        states['fw-other'][0].startsWith('No update file') && states['fw-other'][1] === null, states);
  await page('devices-admin-desktop');
  await p.setViewportSize({ width: 360, height: 800 });
  check('phone: admin Devices page has no sideways scroll', await p.evaluate(() => document.documentElement.scrollWidth <= innerWidth));
  await page('devices-admin-phone');
  await p.setViewportSize({ width: 1250, height: 1000 });
  await p.click('.dev[data-id="dev-c"] .fw-go'); await p.waitForTimeout(400);
  const queued = [await fwText('dev-c'), await fwBtn('dev-c')];
  await p.click('.dev[data-id="dev-c"] .fw-go'); await p.waitForTimeout(400);
  check('Update, then Cancel', queued[0].startsWith('Waiting: 1.3.1') && queued[1] === 'Cancel' && (await fwBtn('dev-c')) === 'Update to 1.3.1', queued);
  await p.goto(BASE + '/admin/'); await page('admin-desktop');
  await p.goto(BASE + '/admin/users.php'); await page('users-desktop');
  await p.goto(BASE + '/dashboard/?device_id=dev-c'); await p.waitForTimeout(1500);

  // 12 months request starts on the 1st of a month
  await p.click('button[data-range="12m"]'); await p.waitForTimeout(1200);
  const from12 = reqs.filter(q => q.get('aggregate') === 'monthly').pop().get('from');
  check('12 months starts on the 1st of a month at midnight', /-01T00:00:00$/.test(from12), from12);

  // Race: slow 30-day reply must not overwrite a newer Today
  delayDaily = true;
  await p.click('button[data-range="30d"]'); await p.waitForTimeout(100);
  await p.click('button[data-range="today"]'); await p.waitForTimeout(2500);
  check('slow older response is dropped (still Today / per-hour rows)',
        (await txt('#chart-title')).startsWith("Today") && (await txt('#readings-bucket-head')) === 'Hour',
        [await txt('#chart-title'), await txt('#readings-bucket-head')]);
  delayDaily = false;

  // Session expiry -> login page instead of alert
  let dialog = null; p.on('dialog', d => { dialog = d.message(); d.dismiss(); });
  await ctx.clearCookies();
  await p.click('button[data-range="7d"]'); await p.waitForTimeout(1500);
  check('expired session redirects to login (no alert)', p.url().includes('/dashboard/login.php') && dialog === null, [p.url(), dialog]);

  // A non-admin owner manages her own device on the Devices page (alice owns
  // dev-a after the API suite): no owner picker, and Save works.
  await p.goto(BASE + '/dashboard/login.php');
  await p.fill('input[name=username]', 'alice'); await p.fill('input[name=password]', 'alicepass');
  await Promise.all([p.waitForNavigation(), p.click('button[type=submit]')]);
  await p.goto(BASE + '/dashboard/devices.php'); await p.waitForTimeout(500);
  const cards = await p.$$eval('.dev', d => d.map(x => x.dataset.id));
  await p.fill('.dev[data-id="dev-a"] .location', 'East roof');
  await p.click('.dev[data-id="dev-a"] button.rename'); await p.waitForTimeout(600);
  const msg = await txt('.dev[data-id="dev-a"] .dev-msg');
  check('owner: Devices page lists her device and saves it', JSON.stringify(cards) === '["dev-a"]' && msg === 'Saved.', { cards, msg });
  check('owner: no owner picker, Release offered', (await p.$$('select.owner')).length === 0 && (await p.$$('button.release')).length === 1);
  check('owner: sees the update state but no upload card and no button',
        (await p.$$('.fw-text')).length === 1 && (await p.$$('.fw-card, .fw-go')).length === 0);
  p.removeAllListeners('dialog'); p.once('dialog', d => d.accept());
  await p.click('.dev[data-id="dev-a"] button.reset-pzem'); await p.waitForTimeout(600);
  check('owner: Reset PZEM queued, shown as pending until the next Wi-Fi sync',
        (await txt('.dev[data-id="dev-a"] .pzem-note')).startsWith('Reset pending')
        && (await txt('.dev[data-id="dev-a"] .dev-msg')) === 'Reset PZEM queued.',
        await txt('.dev[data-id="dev-a"] .pzem-note'));
  await page('devices-desktop');
  await p.setViewportSize({ width: 360, height: 800 }); await p.waitForTimeout(300);
  check('phone: Devices page has no sideways scroll',
        await p.evaluate(() => document.documentElement.scrollWidth <= innerWidth));
  await page('devices-phone');
  check('no JS errors', errs.length === 0, errs);
  await b.close();
  console.log(`\n${fails} failure(s)`); process.exit(fails ? 1 : 0);
})();
