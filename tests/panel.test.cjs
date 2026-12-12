const {test} = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

const read = file => fs.readFileSync(path.join(__dirname, '..', 'docs', file), 'utf8');

function makeLink(navigator) {
  const context = vm.createContext({navigator, TextEncoder, TextDecoder, setTimeout});
  vm.runInContext(read('watch-link.js'), context);
  const lines = [], closed = [], errors = [];
  const link = new context.WatchLink(s => lines.push(s), s => closed.push(s), s => errors.push(s));
  return {link, lines, closed, errors};
}

function serialPort() {
  const port = {
    writes: [],
    async open() {
      port.readable = new ReadableStream({start(controller) { port.controller = controller; }});
      port.writable = new WritableStream({
        async write(bytes) {
          await Promise.resolve();
          port.writes.push(new TextDecoder().decode(bytes));
        }
      });
    },
    async setSignals() {},
    async close() { port.closed = true; }
  };
  return port;
}

function bluetooth() {
  const tx = new EventTarget();
  tx.startNotifications = async () => {};
  const chunks = [];
  const rx = {async writeValueWithoutResponse(data) { chunks.push(data); }};
  const service = {getCharacteristic: async id => id.endsWith('2') ? rx : tx};
  const dev = new EventTarget();
  dev.gatt = {
    connected: false,
    async connect() { this.connected = true; return this; },
    async getPrimaryService() { return service; },
    disconnect() { this.connected = false; dev.dispatchEvent(new Event('gattserverdisconnected')); }
  };
  return {dev, tx, rx, chunks};
}

test('USB serializes writes, releases stream locks and drops partial data on reconnect', async () => {
  const port = serialPort();
  const {link, lines, closed} = makeLink({serial: {requestPort: async () => port}});
  await link.connect('USB');
  const input = Buffer.from('@S {"scr":"Часы"}\r\n@B end\npartial');
  for (const byte of input) port.controller.enqueue(Uint8Array.of(byte));
  const results = await Promise.all(['time 123 300', 'config', 'vol 10'].map(s => link.send(s)));
  assert.deepEqual(results, [true, true, true]);
  assert.deepEqual(port.writes, ['time 123 300\n', 'config\n', 'vol 10\n']);
  await new Promise(resolve => setImmediate(resolve));
  assert.deepEqual(lines, ['@S {"scr":"Часы"}', '@B end']);
  assert.equal(await link.close(), port);
  assert.equal(port.readable.locked || port.writable.locked, false);
  assert.ok(port.closed);
  await link.connect('USB');
  port.controller.enqueue(Buffer.from('z'.repeat(9000) + '\n@OK wifi\n'));
  port.controller.close();
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(lines.at(-1), '@OK wifi');
  assert.equal(lines.length, 3);
  assert.equal(closed.length, 2);
  assert.equal(link.session, null);
  assert.equal(port.readable.locked, false);
});

test('BLE decodes split UTF-8 and queues complete commands in 20-byte packets', async () => {
  const {dev, tx, chunks} = bluetooth();
  const {link, lines} = makeLink({bluetooth: {requestDevice: async () => dev}});
  await link.connect('BLE');
  function emit(line) {
    for (const byte of Buffer.from(line)) {
      tx.value = new DataView(Uint8Array.of(byte).buffer);
      tx.dispatchEvent(new Event('characteristicvaluechanged'));
    }
  }
  emit('@A {"text":"Привет 🌍"}\r\n');
  assert.deepEqual(lines, ['@A {"text":"Привет 🌍"}']);
  const question = 'aiask ' + 'я'.repeat(127) + '?';
  assert.deepEqual(await Promise.all([link.send(question), link.send('config')]), [true, true]);
  assert.ok(chunks.every(c => c.length <= 20));
  assert.equal(Buffer.concat(chunks).toString(), question + '\nconfig\n');
  dev.gatt.disconnect();
  emit('old session\n');
  assert.equal(lines.length, 1);
  assert.equal(link.session, null);
});

test('failed Bluetooth write cancels queued commands and disconnects', async () => {
  const {dev, rx} = bluetooth();
  const {link, errors} = makeLink({bluetooth: {requestDevice: async () => dev}});
  await link.connect('BLE');
  let writes = 0;
  rx.writeValueWithoutResponse = async () => { ++writes; throw Error('lost'); };
  assert.deepEqual(await Promise.all([link.send('config'), link.send('vol 15')]), [false, false]);
  assert.equal(writes, 1);
  assert.equal(errors.length, 1);
  assert.equal(dev.gatt.connected, false);
});

test('cancelled chooser and rejected commands never write to the watch', async () => {
  const port = serialPort();
  let cancel = true;
  const {link} = makeLink({serial: {requestPort: async () => {
    if (cancel) throw Error('cancelled');
    return port;
  }}});
  await assert.rejects(link.connect('USB'), /cancelled/);
  assert.equal(link.session, null);
  cancel = false;
  await link.connect('USB');
  assert.equal(await link.send('aiask ' + 'я'.repeat(128)), false);
  assert.equal(await link.send('vol 1\nconfig'), false);
  assert.deepEqual(port.writes, []);
  await link.close();
});

// Run the actual inline scripts with a small DOM and no network or device access.
function panel(file) {
  const html = read(file);
  const elements = {}, scripts = [], sent = [], requests = [], downloads = [];
  function element() {
    const classes = new Set();
    return {
      value: '', options: [], dataset: {}, children: [], style: {},
      classList: {
        add: name => classes.add(name), remove: name => classes.delete(name),
        toggle: (name, yes) => yes ? classes.add(name) : classes.delete(name),
        contains: name => classes.has(name)
      },
      add(option) { this.options.push(option); },
      appendChild(el) { this.children.push(el); },
      getContext: () => ({clearRect(){}, fillText(){}, fillRect(){}, beginPath(){}, lineTo(){}, stroke(){}}),
      click() { downloads.push(this.download); }
    };
  }
  for (const m of html.matchAll(/\bid="([^"]+)"/g)) {
    assert.ok(!elements[m[1]], 'Duplicate id ' + m[1]);
    elements[m[1]] = element();
  }
  const document = {
    getElementById: id => { assert.ok(elements[id], 'Missing element ' + id); return elements[id]; },
    body: element(), head: {append: s => scripts.push(s)}, querySelectorAll: () => [],
    querySelector: () => ({scrollIntoView() {}}),
    createElement: element
  };
  class Link {
    constructor(onLine, onClose) { this.onLine = onLine; this.onClose = onClose; }
    async connect(kind) { this.kind = kind; this.session = {ready: true}; }
    async send(text) { sent.push(text); return true; }
    close() { this.session = null; this.onClose('offline'); }
  }
  const ctx = vm.createContext({
    document, WatchLink: Link, navigator: {serial: {}, bluetooth: {}},
    window: {addEventListener(){}}, Option: class { constructor(label, value) { this.label = label; this.value = value; } },
    TextEncoder, AbortController, URL, Blob, setInterval() {}, clearInterval() {}, setTimeout() {}, clearTimeout() {},
    fetch: async url => { requests.push(url); return {ok: false}; }
  });
  const run = code => vm.runInContext(code, ctx);
  run(html.match(/<script(?: type="module")?>([\s\S]*?)<\/script>/)[1]);
  return {el: elements, run, scripts, sent, requests, downloads};
}

test('configuration preserves zero coordinates, quarter-hour zones and unsaved edits', async () => {
  const {el, run, requests, sent} = panel('index.html');
  await el.usb.onclick();
  const config = '@C {"tz":345,"city":"Город","lat":0,"lon":0,"ssid":"Original"}';
  run('onLine(' + JSON.stringify(config) + ')');
  assert.equal(el.wLat.value, '0.0000');
  assert.equal(el.wLon.value, '0.0000');
  assert.ok(el.tz.options.some(o => o.label === 'UTC+5:45'));
  assert.match(requests[0], /latitude=0&longitude=0&/);
  el.wifiSsid.value = 'Edited';
  run('onLine(' + JSON.stringify(config) + ')');
  assert.equal(el.wifiSsid.value, 'Edited');
  assert.equal(requests.length, 1);
  el.wLat.value = '12foo';
  el.saveWeather.onclick();
  el.wLat.value = '91';
  el.saveWeather.onclick();
  assert.ok(!sent.some(s => s.startsWith('loc ')));
  el.wLat.value = '-23,5';
  el.saveWeather.onclick();
  assert.equal(sent.at(-1), 'loc -23.5 0 Город');
  assert.ok(!el.savedWeather.classList.contains('show'));
  run('onLine("@OK loc")');
  assert.ok(el.savedWeather.classList.contains('show'));
});

test('firmware is loaded once on demand and never for other tabs', () => {
  const {el, scripts} = panel('index.html');
  const open = tab => el.tabs.onclick({target: {dataset: {tab}}});
  open('diag');
  assert.equal(scripts.length, 0);
  open('flash');
  open('flash');
  assert.deepEqual(scripts.map(s => s.src), ['firmware/firmware.js']);
});

test('a failed save keeps the input for retry, a confirmed save clears it', async () => {
  const {el, run} = panel('index.html');
  await el.usb.onclick();
  el.aiKey.value = 'test-value';
  el.saveAiKey.onclick();
  run('onLine("@ERR aikey")');
  assert.equal(el.aiKey.value, 'test-value');
  assert.equal(el.notice.hidden, false);
  assert.ok(!el.savedKey.classList.contains('show'));
  el.saveAiKey.onclick();
  run('onLine("@OK aikey")');
  assert.equal(el.aiKey.value, '');
  assert.ok(el.savedKey.classList.contains('show'));
});

test('battery export only downloads a complete, consecutive set of valid records', async () => {
  const {el, run, downloads} = panel('index.html');
  await el.usb.onclick();
  const line = text => run('onLine(' + JSON.stringify('@B ' + text) + ')');
  el.batGet.onclick();
  line('45 600 3800 70 4 25');
  line('47 720 3750 68 4 35');
  line('end');
  assert.deepEqual(downloads, []);
  el.batGet.onclick();
  line('45 600 3800 70 4 25');
  line('46 660 3780 69 4 35');
  line('end');
  assert.deepEqual(downloads, ['pocketwatch-battery.csv']);
  assert.match(el.batState.textContent, /70% → 69%.*30%/);
});

test('debug terminal hides sensitive command arguments', async () => {
  const {el, run} = panel('debug.html');
  for (const cmd of ['wifi', 'aikey', 'sttkey', 'stturl']) await run('send("' + cmd + ' demo-value")');
  assert.equal(el.log.children.length, 4);
  assert.ok(el.log.children.every(entry => !entry.textContent.includes('demo-value')));
});
