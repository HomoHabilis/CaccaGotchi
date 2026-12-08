// Offline support: network first (so updates show up right away), cache as
// the fallback. The workflow replaces the build id on each deploy.
const CACHE = "caccagotchi-sim-afcdc47";
const FILES = ["./", "index.html", "style.css", "app.js", "caccagotchi.js", "caccagotchi.wasm",
               "manifest.webmanifest", "icon-192.png", "icon-512.png",
               "mww.js", "mww.wasm", "mic-worklet.js", "ciao_caccagotchi.tflite"];

self.addEventListener("install", (e) => {
  e.waitUntil(caches.open(CACHE).then((c) => c.addAll(FILES)).then(() => self.skipWaiting()));
});

self.addEventListener("activate", (e) => {
  e.waitUntil(caches.keys()
    .then((keys) => Promise.all(keys.filter((k) => k !== CACHE).map((k) => caches.delete(k))))
    .then(() => self.clients.claim()));
});

self.addEventListener("fetch", (e) => {
  if (e.request.method !== "GET") return;
  e.respondWith(fetch(e.request).then((res) => {
    const copy = res.clone();
    caches.open(CACHE).then((c) => c.put(e.request, copy));
    return res;
  }).catch(() => caches.match(e.request, { ignoreSearch: true })));
});
