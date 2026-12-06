// CaccaGotchi simulator front end: draws the 1-bit framebuffer and turns
// taps/keys into BOOT/PWR presses. All pet logic lives in the WASM module.
(async () => {
  const LONG_MS = 600;
  const W = 200, H = 200;
  const canvas = document.getElementById("screen");
  const ctx = canvas.getContext("2d");
  const img = ctx.createImageData(W, H);
  const css = getComputedStyle(document.documentElement);
  const rgb = (v) => { const n = parseInt(v.trim().slice(1), 16); return [n >> 16, (n >> 8) & 255, n & 255]; };
  const PAPER = rgb(css.getPropertyValue("--paper") || "#e9e7df");
  const INK = rgb(css.getPropertyValue("--ink") || "#1d1d1b");

  // ---- sound: tiny square-wave beeps, like a piezo ----
  let audio = null;
  const soundBox = document.getElementById("sound");
  soundBox.checked = localStorage.getItem("caccagotchi.sound") !== "off";
  soundBox.onchange = () => localStorage.setItem("caccagotchi.sound", soundBox.checked ? "on" : "off");
  function tone(freq, start, dur) {
    const o = audio.createOscillator(), g = audio.createGain();
    o.type = "square";
    o.frequency.value = freq;
    g.gain.value = 0.04;
    o.connect(g).connect(audio.destination);
    o.start(audio.currentTime + start);
    o.stop(audio.currentTime + start + dur);
  }
  function beep(kind) {
    if (!soundBox.checked) return;
    try {
      audio = audio || new AudioContext();
      if (kind === 0) { tone(1760, 0, 0.08); tone(1760, 0.14, 0.08); tone(1760, 0.28, 0.08); }
      else if (kind === 1) { tone(1046, 0, 0.07); tone(1318, 0.08, 0.07); tone(1568, 0.16, 0.1); }
      else if (kind === 2) { tone(392, 0, 0.12); tone(311, 0.13, 0.18); }
      else tone(2400, 0, 0.015);
    } catch (e) { /* no audio */ }
  }

  const ghostBox = document.getElementById("ghost");
  ghostBox.checked = localStorage.getItem("caccagotchi.ghost") === "on";
  ghostBox.onchange = () => localStorage.setItem("caccagotchi.ghost", ghostBox.checked ? "on" : "off");

  const M = await CaccaGotchi({ onBeep: beep });
  window.sim = M; // handy from the browser console
  const fbPtr = M._sim_framebuffer();

  function draw() {
    const fb = M.HEAPU8.subarray(fbPtr, fbPtr + W * H);
    const d = img.data;
    for (let i = 0; i < W * H; i++) {
      const c = fb[i] ? INK : PAPER;
      d[i * 4] = c[0]; d[i * 4 + 1] = c[1]; d[i * 4 + 2] = c[2]; d[i * 4 + 3] = 255;
    }
    ctx.putImageData(img, 0, 0);
  }

  // Optional e-paper look: a quick inverted flash before each new frame.
  let flashing = false;
  function present() {
    if (!ghostBox.checked) return draw();
    if (flashing) return;
    flashing = true;
    ctx.fillStyle = `rgb(${INK})`;
    ctx.fillRect(0, 0, W, H);
    setTimeout(() => { draw(); flashing = false; }, 90);
  }

  function frame() {
    if (M._sim_take_dirty()) present();
    requestAnimationFrame(frame);
  }
  requestAnimationFrame(frame);

  // ---- hardware buttons: click, or hold for a long press ----
  function wire(el, pwr, key) {
    let timer = null, longFired = false, active = false;
    const down = (e) => {
      e.preventDefault();
      if (active) return;
      active = true;
      longFired = false;
      el.classList.add("down");
      timer = setTimeout(() => { longFired = true; M._sim_button(pwr, 1); if (navigator.vibrate) navigator.vibrate(30); }, LONG_MS);
    };
    const up = (e) => {
      if (!active) return;
      e.preventDefault();
      active = false;
      el.classList.remove("down");
      clearTimeout(timer);
      if (!longFired) { M._sim_button(pwr, 0); if (navigator.vibrate) navigator.vibrate(8); }
    };
    const cancel = () => { active = false; el.classList.remove("down"); clearTimeout(timer); };
    el.addEventListener("pointerdown", down);
    el.addEventListener("pointerup", up);
    el.addEventListener("pointerleave", cancel);
    el.addEventListener("pointercancel", cancel);
    el.addEventListener("contextmenu", (e) => e.preventDefault());
    const keys = key.split(" ");
    window.addEventListener("keydown", (e) => { if (keys.includes(e.key) && !e.repeat) down(e); });
    window.addEventListener("keyup", (e) => { if (keys.includes(e.key)) up(e); });
  }
  wire(document.getElementById("boot"), 0, "ArrowLeft b B");
  wire(document.getElementById("pwr"), 1, "ArrowRight p P Enter");

  // ---- developer tools ----
  const speeds = document.querySelectorAll("[data-speed]");
  function markSpeed() {
    const s = M._sim_get_speed();
    speeds.forEach((b) => b.classList.toggle("on", Number(b.dataset.speed) === s));
  }
  speeds.forEach((b) => b.onclick = () => { M._sim_set_speed(Number(b.dataset.speed)); markSpeed(); });
  markSpeed();
  document.querySelectorAll("[data-skip]").forEach((b) => b.onclick = () => M._sim_skip(Number(b.dataset.skip)));
  document.getElementById("realtime").onclick = () => { M._sim_reset_clock(); markSpeed(); };
  document.querySelectorAll("[data-act]").forEach((b) => b.onclick = () =>
    M._sim_do(Number(b.dataset.act), Number(b.dataset.arg || 0), Number(b.dataset.arg2 || 0)));
  document.querySelectorAll("[data-stat]").forEach((b) => b.onclick = () =>
    M._sim_set_stat(Number(b.dataset.stat), Number(b.dataset.val)));
  document.getElementById("egg").onclick = () => {
    if (confirm("Start over with a new egg?")) M._sim_new_egg();
  };

  const vclock = document.getElementById("vclock"), status = document.getElementById("status");
  setInterval(() => {
    const t = new Date(M._sim_time() * 1000);
    vclock.textContent = t.toLocaleString([], { weekday: "short", hour: "2-digit", minute: "2-digit" });
    status.textContent = JSON.stringify(JSON.parse(M.UTF8ToString(M._sim_status_json())), null, 1);
  }, 500);

  if ("serviceWorker" in navigator && location.protocol === "https:") {
    navigator.serviceWorker.register("sw.js").catch(() => {});
  }
})();
