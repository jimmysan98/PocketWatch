/* Classic script so both panels also work directly from file://. */
(() => {
  'use strict';
  const SVC = '50495044-4247-4b45-5950-455400000001';
  const RX  = '50495044-4247-4b45-5950-455400000002';
  const TX  = '50495044-4247-4b45-5950-455400000003';
  const encoder = new TextEncoder();
  const delay = ms => new Promise(resolve => setTimeout(resolve, ms));

  function lineReader(onLine) {
    const decoder = new TextDecoder();
    let pending = '', overflow = false;
    return bytes => {
      const parts = decoder.decode(bytes, {stream: true}).split('\n');
      for (let i = 0; i < parts.length; i++) {
        if (!overflow) {
          pending += parts[i];
          if (pending.length > 8192) { overflow = true; pending = ''; }
        }
        if (i < parts.length - 1) {
          if (!overflow && pending) onLine(pending.replace(/\r$/, ''));
          pending = '';
          overflow = false;
        }
      }
    };
  }

  class WatchLink {
    constructor(onLine, onClose, onError) {
      this.onLine = onLine;
      this.onClose = onClose;
      this.onError = onError;
      this.session = null;
    }

    get kind() { return this.session?.kind; }

    async connect(kind) {
      if (this.session) throw new Error('Сначала отключите текущие часы');
      const session = {kind, queue: Promise.resolve(), ready: false};
      this.session = session;
      const feed = lineReader(line => {
        if (this.session === session) this.onLine(line);
      });
      try {
        if (kind === 'USB') {
          const port = await navigator.serial.requestPort({filters: [{usbVendorId: 0x303a}]});
          await port.open({baudRate: 115200});
          session.port = port;
          try { await port.setSignals({dataTerminalReady: false, requestToSend: false}); } catch {}
          session.reader = port.readable.getReader();
          session.reading = this.readUsb(session, feed);
        } else {
          const dev = await navigator.bluetooth.requestDevice({
            filters: [{name: 'PocketWatch'}], optionalServices: [SVC]
          });
          session.dev = dev;
          session.lost = () => {
            if (this.session === session) this.close('Bluetooth отключён');
          };
          dev.addEventListener('gattserverdisconnected', session.lost);
          const svc = await (await dev.gatt.connect()).getPrimaryService(SVC);
          session.rx = await svc.getCharacteristic(RX);
          session.tx = await svc.getCharacteristic(TX);
          session.notify = e => feed(e.target.value);
          session.tx.addEventListener('characteristicvaluechanged', session.notify);
          await session.tx.startNotifications();
          await delay(200);
        }
        if (this.session !== session) throw new Error('Соединение потеряно');
        session.ready = true;
      } catch (error) {
        if (this.session === session) await this.close();
        throw error;
      }
    }

    async readUsb(session, feed) {
      const reader = session.reader;
      try {
        while (this.session === session) {
          const {value, done} = await reader.read();
          if (done) break;
          feed(value);
        }
      } catch (error) {
        if (this.session === session) this.onError(error.message);
      } finally {
        reader.releaseLock();
        session.reader = null;
        if (this.session === session) this.close('Кабель отключён');
      }
    }

    async send(command) {
      const session = this.session;
      if (!session?.ready) {
        this.onError('Сначала подключите часы');
        return false;
      }
      const data = encoder.encode(command + '\n');
      if (/[\r\n\0]/.test(command) || data.length > 262) {
        this.onError('Команда должна занимать одну строку до 261 байта UTF-8');
        return false;
      }
      // Keep full commands ordered. A queued write belongs only to its original device.
      const write = async () => {
        if (this.session !== session) return false;
        if (session.port) {
          const writer = session.port.writable.getWriter();
          try { await writer.write(data); } finally { writer.releaseLock(); }
        } else {
          const rx = session.rx;
          for (let i = 0; i < data.length; i += 20) {
            if (this.session !== session) return false;
            const chunk = data.subarray(i, i + 20);
            if (rx.writeValueWithoutResponse) await rx.writeValueWithoutResponse(chunk);
            else await rx.writeValue(chunk);
            await delay(15);
          }
        }
        return this.session === session;
      };
      session.queue = session.queue.then(write).catch(error => {
        if (this.session === session) {
          this.onError('Ошибка отправки. ' + error.message);
          // A partial BLE command must never be joined to the next one.
          this.close('Связь прервана');
        }
        return false;
      });
      return session.queue;
    }

    async close(reason = 'Не подключены') {
      const session = this.session;
      if (!session) return;
      this.session = null;
      this.onClose(reason);
      if (session.dev) {
        session.dev.removeEventListener('gattserverdisconnected', session.lost);
        session.tx?.removeEventListener('characteristicvaluechanged', session.notify);
        if (session.dev.gatt.connected) session.dev.gatt.disconnect();
      }
      if (session.port) {
        try { await session.reader?.cancel(); } catch {}
        await session.reading;
        await session.queue;
        try { await session.port.close(); } catch (error) { this.onError(error.message); }
      }
      return session.port;
    }
  }

  globalThis.WatchLink = WatchLink;
})();
