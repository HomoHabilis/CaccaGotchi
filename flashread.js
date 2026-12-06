// CaccaGotchi: chunked, verified flash backup for esptool-js.
//
// esptool-js' own readFlash() asks the stub for the whole flash in one go with
// up to 1024 packets in flight, and copies its whole buffer for every 4 KB that
// arrives. Over WebUSB on a phone that floods the link and stalls, so the
// backup never moves and ends with "No serial data received".
// Here we walk the flash in 64 KB regions. For each one we first ask the board
// for its MD5 (a short command/reply): an erased region (all 0xFF) needs no
// transfer at all. Other regions are read in 16 KB pieces of 1 KB packets with
// few packets in flight, each piece checked against the MD5 the stub sends.
// A piece that fails is retried after re-syncing with the stub.

export const PAGE_VERSION = "web-6 (2026-12-06)";

const READ_FLASH = 0xd2;

// The ESP32-S3 ROM leaves its RTC watchdog running when it talks over the
// built-in USB (USB-Serial/JTAG), so the chip resets itself a few seconds into
// a long transfer. esptool (Python) turns it off after connecting; esptool-js
// 0.7.1 does not for the S3, so we do it here. Values from esptool esp32s3.py.
const RTC = 0x60008000;
const WKEY = 0x50d83aa1;
const WDT = {
  rtc: { conf: RTC + 0x98, prot: RTC + 0xb0 },
  timg0: { conf: 0x6001f000 + 0x48, prot: 0x6001f000 + 0x64 },
  timg1: { conf: 0x60020000 + 0x48, prot: 0x60020000 + 0x64 },
};
const SWD_CONF = RTC + 0xb4, SWD_PROT = RTC + 0xb8, SWD_WKEY = 0x8f1d312a, SWD_AUTO_FEED = 0x80000000;
const hex = (v) => "0x" + (v >>> 0).toString(16);

export async function watchdogState(loader) {
  const out = [];
  for (const [name, r] of Object.entries(WDT)) out.push(`${name} ${hex(await loader.readReg(r.conf))}`);
  out.push(`swd ${hex(await loader.readReg(SWD_CONF))}`);
  return out.join(", ");
}

// Turns off the RTC watchdog and both timer-group watchdogs, and sets the
// super watchdog to feed itself. Logs the registers before and after.
export async function disableWatchdogs(loader, log = () => {}) {
  log(`  watchdogs before: ${await watchdogState(loader)}`);
  for (const r of Object.values(WDT)) {
    await loader.writeReg(r.prot, WKEY);
    await loader.writeReg(r.conf, 0);
    await loader.writeReg(r.prot, 0);
  }
  await loader.writeReg(SWD_PROT, SWD_WKEY);
  await loader.writeReg(SWD_CONF, ((await loader.readReg(SWD_CONF)) | SWD_AUTO_FEED) >>> 0);
  await loader.writeReg(SWD_PROT, 0);
  log(`  watchdogs after:  ${await watchdogState(loader)}`);
}

const REGION = 64 * 1024;
// Tunable from the page URL for experiments, e.g. usb-test.html?pkt=256&inflight=1&chunk=4096&pace=20
export const tuning = { chunk: 16 * 1024, packet: 1024, inflight: 2, paceMs: 0 };
export const stats = { bytesIn: 0, lastDataAt: 0 };
const PACKET_TIMEOUT_MS = 5000;
const ATTEMPTS = 4;

function u32(v) { return [v & 255, (v >>> 8) & 255, (v >>> 16) & 255, (v >>> 24) & 255]; }

async function readChunk(loader, addr, len) {
  const t = loader.transport;
  // command() flushes stale input first, then waits for the status reply.
  await loader.checkCommand("read flash", READ_FLASH,
    new Uint8Array([...u32(addr), ...u32(len), ...u32(tuning.packet), ...u32(tuning.inflight)]));
  const out = new Uint8Array(len);
  let got = 0;
  try {
    while (got < len) {
      const pkt = await t.read(PACKET_TIMEOUT_MS);
      if (!(pkt instanceof Uint8Array) || pkt.length === 0) continue;
      if (got + pkt.length > len) throw new Error(`too much data (${got + pkt.length} > ${len})`);
      out.set(pkt, got);
      got += pkt.length;
      stats.bytesIn += pkt.length;
      stats.lastDataAt = Date.now();
      if (tuning.paceMs) await new Promise((r) => setTimeout(r, tuning.paceMs));
      await t.write(new Uint8Array(u32(got)));  // ack: lets the stub send more
    }
    const digest = await t.read(PACKET_TIMEOUT_MS);
    const want = Array.from(digest.slice(0, 16), (b) => b.toString(16).padStart(2, "0")).join("");
    const have = md5hex(out);
    if (want !== have) throw new Error(`checksum mismatch at 0x${addr.toString(16)}`);
    return out;
  } catch (e) {
    // Unblock a stub that is still waiting for acks, then drop whatever it sends.
    try { await t.write(new Uint8Array(u32(len))); } catch (_) { /* ignore */ }
    await new Promise((r) => setTimeout(r, 1500));
    t.flushInput();
    const msg = e?.message ?? String(e);
    const quiet = stats.lastDataAt ? ((Date.now() - stats.lastDataAt) / 1000).toFixed(1) : "?";
    throw new Error(`${msg} after ${got} of ${len} bytes; ${(stats.bytesIn / 1024).toFixed(0)} KB received in total, last data ${quiet} s ago`);
  }
}

async function resync(loader, log) {
  for (let i = 0; i < 5; i++) {
    try { await loader.sync(); loader.transport.flushInput(); return true; } catch (_) { await new Promise((r) => setTimeout(r, 300)); }
  }
  log("  the board is not answering any more");
  return false;
}

async function withRetries(what, fn, loader, log) {
  for (let attempt = 1; ; attempt++) {
    try { return await fn(); } catch (e) {
      if (attempt >= ATTEMPTS) throw new Error(`${what} failed ${ATTEMPTS} times: ${e?.message ?? e}`);
      log(`  retrying ${what} (${e?.message ?? e})`);
      await resync(loader, log);
    }
  }
}

const blankMd5 = new Map();
function md5OfBlank(len) {
  if (!blankMd5.has(len)) blankMd5.set(len, md5hex(new Uint8Array(len).fill(0xff)));
  return blankMd5.get(len);
}

// Reads `size` bytes from address 0. onProgress(done, total) after each region,
// log(text) for progress lines and retries. Returns a Uint8Array.
export async function readFlashChunked(loader, size, { onProgress = () => {}, log = () => {} } = {}) {
  log(`  settings: packet ${tuning.packet} B, ${tuning.inflight} in flight, ${tuning.chunk} B per read, pause ${tuning.paceMs} ms`);
  const out = new Uint8Array(size);
  const t0 = Date.now();
  let lastLog = 0, blank = 0, transferred = 0;
  for (let region = 0; region < size; region += REGION) {
    const rlen = Math.min(REGION, size - region);
    const hex = (a) => `0x${a.toString(16)}`;
    const sum = await withRetries(`checksum ${hex(region)}`, () => loader.flashMd5sum(region, rlen), loader, log);
    if (sum === md5OfBlank(rlen)) {
      out.fill(0xff, region, region + rlen);
      blank += rlen;
    } else {
      for (let addr = region; addr < region + rlen; addr += tuning.chunk) {
        const len = Math.min(tuning.chunk, region + rlen - addr);
        out.set(await withRetries(`reading ${hex(addr)}`, () => readChunk(loader, addr, len), loader, log), addr);
        transferred += len;
      }
      if (md5hex(out.subarray(region, region + rlen)) !== sum) throw new Error(`region ${hex(region)} does not match the board`);
    }
    const done = region + rlen;
    onProgress(done, size);
    const now = Date.now();
    if (now - lastLog > 3000 || done === size) {
      lastLog = now;
      const secs = (now - t0) / 1000;
      const left = Math.round(secs / done * (size - done));
      log(`  ${(done / 1048576).toFixed(2)} / ${(size / 1048576).toFixed(0)} MB (${Math.floor(done * 100 / size)}%): ${(transferred / 1024).toFixed(0)} KB copied, ${(blank / 1024).toFixed(0)} KB empty, about ${left} s left`);
    }
  }
  return out;
}

// Link test: small command/reply traffic for `seconds`, to tell a board that
// resets after some time from a link that dies after some amount of data.
export async function linkTest(loader, seconds, log) {
  const t0 = Date.now();
  let n = 0, nextLog = t0 + 1000;
  while (Date.now() - t0 < seconds * 1000) {
    await loader.readReg(RTC + 0x98);
    n++;
    await new Promise((r) => setTimeout(r, 50));
    if (Date.now() >= nextLog) { nextLog += 1000; log(`  ${Math.round((Date.now() - t0) / 1000)} s: ${n} replies`); }
  }
  log(`  link test passed: ${n} replies in ${seconds} s`);
}

// Saves bytes as a file in the browser's downloads (Android: the Downloads folder).
export function saveFile(data, name) {
  const a = document.createElement("a");
  a.href = URL.createObjectURL(new Blob([data], { type: "application/octet-stream" }));
  a.download = name;
  document.body.appendChild(a);
  a.click();
  setTimeout(() => { URL.revokeObjectURL(a.href); a.remove(); }, 60000);
}

// Small MD5 (RFC 1321) for checking chunks.
const K = new Int32Array(64).map((_, i) => Math.floor(Math.abs(Math.sin(i + 1)) * 2 ** 32) | 0);
const S = [7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21];
export function md5hex(bytes) {
  const n = bytes.length;
  const padded = new Uint8Array(((n + 8) >>> 6) * 64 + 64);
  padded.set(bytes);
  padded[n] = 0x80;
  const bits = n * 8;
  const dv = new DataView(padded.buffer);
  dv.setUint32(padded.length - 8, bits >>> 0, true);
  dv.setUint32(padded.length - 4, Math.floor(bits / 2 ** 32), true);
  let a0 = 0x67452301, b0 = 0xefcdab89 | 0, c0 = 0x98badcfe | 0, d0 = 0x10325476;
  const M = new Int32Array(16);
  for (let off = 0; off < padded.length; off += 64) {
    for (let i = 0; i < 16; i++) M[i] = dv.getInt32(off + i * 4, true);
    let a = a0, b = b0, c = c0, d = d0;
    for (let i = 0; i < 64; i++) {
      let f, g;
      if (i < 16) { f = (b & c) | (~b & d); g = i; }
      else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
      else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
      else { f = c ^ (b | ~d); g = (7 * i) & 15; }
      const tmp = d; d = c; c = b;
      const x = (a + f + K[i] + M[g]) | 0;
      const s = S[(i >> 4) * 4 + (i & 3)];
      b = (b + ((x << s) | (x >>> (32 - s)))) | 0;
      a = tmp;
    }
    a0 = (a0 + a) | 0; b0 = (b0 + b) | 0; c0 = (c0 + c) | 0; d0 = (d0 + d) | 0;
  }
  return [a0, b0, c0, d0].map((v) => Array.from(u32(v), (x) => x.toString(16).padStart(2, "0")).join("")).join("");
}
