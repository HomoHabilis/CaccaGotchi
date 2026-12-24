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
  let off = false; // switched off: PWR starts it again, like the device
  function press(pwr, long) {
    if (off) {
      if (pwr) location.reload();
    } else if (pwr && long) {
      switchOff(0);
    } else {
      M._sim_button(pwr, long);
    }
  }
  function switchOff(battery) {
    M._sim_power_off(battery);
    off = true;
  }
  function wire(el, pwr, key) {
    let timer = null, longFired = false, active = false;
    const down = (e) => {
      e.preventDefault();
      if (active) return;
      active = true;
      longFired = false;
      el.classList.add("down");
      timer = setTimeout(() => { longFired = true; press(pwr, 1); if (navigator.vibrate) navigator.vibrate(30); }, LONG_MS);
    };
    const up = (e) => {
      if (!active) return;
      e.preventDefault();
      active = false;
      el.classList.remove("down");
      clearTimeout(timer);
      if (!longFired) { press(pwr, 0); if (navigator.vibrate) navigator.vibrate(8); }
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

  const speaking = document.getElementById("speaking");
  let emotion = "neutral";
  const voice = () => M.ccall("sim_voice", null, ["string", "number"], [emotion, speaking.checked ? 1 : 0]);
  document.querySelectorAll("[data-emotion]").forEach((b) => b.onclick = () => { emotion = b.dataset.emotion; voice(); });
  speaking.onchange = voice;
  document.querySelectorAll("[data-setup]").forEach((b) => b.onclick = () => M._sim_wifi_setup(Number(b.dataset.setup)));
  document.querySelectorAll("[data-state]").forEach((c) => c.onchange = () => M[c.dataset.state](c.checked ? 1 : 0));
  document.querySelectorAll("[data-battery]").forEach((b) => b.onclick = () => M._sim_set_battery(Number(b.dataset.battery)));
  document.querySelectorAll("[data-off]").forEach((b) => b.onclick = () => switchOff(Number(b.dataset.off)));
  document.getElementById("card").onclick = () => {
    const message = prompt("Message (up to 100 characters)");
    if (message === null) return;
    M.ccall("sim_gift_card", null, ["string", "string"], [message, prompt("From (up to 20 characters)") || ""]);
  };

  const vclock = document.getElementById("vclock"), status = document.getElementById("status");
  const diary = document.getElementById("diary");
  setInterval(() => {
    const t = new Date(M._sim_time() * 1000);
    vclock.textContent = t.toLocaleString([], { weekday: "short", hour: "2-digit", minute: "2-digit" });
    status.textContent = JSON.stringify(JSON.parse(M.UTF8ToString(M._sim_status_json())), null, 1);
    diary.textContent = JSON.stringify(JSON.parse(M.UTF8ToString(M._sim_diary_json(30))), null, 1);
  }, 500);

  // ---- wake word test: the firmware's detector on the browser microphone ----
  const micBtn = document.getElementById("mic"), level = document.getElementById("level");
  const meter = level.parentElement, mark = document.getElementById("mark");
  const stateEl = document.getElementById("mwwstate"), heardList = document.getElementById("heard");
  const cutoffEl = document.getElementById("cutoff"), cutoffV = document.getElementById("cutoffv");
  const device = document.querySelector(".device");
  cutoffEl.value = localStorage.getItem("caccagotchi.cutoff") || 97;
  const vol = document.getElementById("vol");
  let W8 = null, mic = null, bufPtr = 0, peakVol = 0;
  const showCutoff = () => { cutoffV.textContent = cutoffEl.value + "%"; mark.style.left = cutoffEl.value + "%"; };
  showCutoff();

  async function loadDetector() {
    if (!W8) {
      W8 = await CaccaWake();
      const model = new Uint8Array(await (await fetch("ciao_caccagotchi.tflite")).arrayBuffer());
      W8.modelPtr = W8._mww_alloc(model.length);
      W8.HEAPU8.set(model, W8.modelPtr);
      W8.modelLen = model.length;
      bufPtr = W8._mww_alloc(512 * 2);
    }
    if (!W8._mww_init(W8.modelPtr, W8.modelLen, Number(cutoffEl.value), 5)) throw new Error("model failed to load");
  }
  cutoffEl.oninput = showCutoff;
  cutoffEl.onchange = async () => {
    localStorage.setItem("caccagotchi.cutoff", cutoffEl.value);
    if (mic) await loadDetector(); // restarts the detector with the new cutoff
  };

  async function openContext(stream) {
    // 16 kHz like the board; browsers that can't mix rates get the native rate
    // and the worklet resamples.
    for (const opts of [{ sampleRate: 16000 }, {}]) {
      let ctx;
      try {
        ctx = new AudioContext(opts);
        await ctx.audioWorklet.addModule("mic-worklet.js");
        const src = ctx.createMediaStreamSource(stream);
        const node = new AudioWorkletNode(ctx, "mic-capture");
        src.connect(node);
        return { ctx, node };
      } catch (e) {
        if (ctx) ctx.close();
      }
    }
    throw new Error("this browser can't capture audio");
  }

  function heard() {
    const li = document.createElement("li");
    li.textContent = `Heard at ${new Date().toLocaleTimeString()}`;
    heardList.prepend(li);
    device.classList.add("heard");
    setTimeout(() => device.classList.remove("heard"), 1200);
    beep(1);
    if (navigator.vibrate) navigator.vibrate([40, 60, 40]);
  }

  async function startMic() {
    stateEl.textContent = "Starting...";
    await loadDetector();
    // Raw audio, as the board's mic gives it (no browser noise suppression or gain).
    const stream = await navigator.mediaDevices.getUserMedia({
      audio: { channelCount: 1, echoCancellation: false, noiseSuppression: false, autoGainControl: false },
    });
    const { ctx, node } = await openContext(stream);
    mic = { stream, ctx, node };
    node.port.onmessage = (e) => {
      for (let i = 0; i < e.data.length; i++) peakVol = Math.max(peakVol, Math.abs(e.data[i]));
      W8.HEAP16.set(e.data, bufPtr >> 1);
      if (W8._mww_feed(bufPtr, e.data.length)) heard();
    };
    const tick = () => {
      if (!mic) return;
      const p = W8._mww_take_peak() * 100 / 255;
      level.style.width = p + "%";
      vol.style.width = Math.min(100, Math.sqrt(peakVol / 32768) * 100) + "%";
      peakVol = 0;
      meter.classList.toggle("hit", p >= Number(cutoffEl.value));
      requestAnimationFrame(tick);
    };
    requestAnimationFrame(tick);
    stateEl.textContent = `Listening (${ctx.sampleRate} Hz${ctx.sampleRate === 16000 ? "" : ", resampled to 16 kHz"}). ` +
      "The bar is the model's score; it has to stay above the red line for a moment.";
    micBtn.textContent = "\u23F9 Stop listening";
  }

  function stopMic() {
    if (!mic) return;
    mic.stream.getTracks().forEach((t) => t.stop());
    mic.ctx.close();
    mic = null;
    level.style.width = "0";
    vol.style.width = "0";
    stateEl.textContent = "Off";
    micBtn.textContent = "\u{1F3A4} Start listening";
  }

  micBtn.onclick = async () => {
    if (mic) return stopMic();
    try { await startMic(); } catch (e) { stopMic(); stateEl.textContent = "Could not start: " + e.message; }
  };

  if ("serviceWorker" in navigator && location.protocol === "https:") {
    navigator.serviceWorker.register("sw.js").catch(() => {});
  }
})();
