// A service worker for hosts whose headers can't be set (GitHub Pages): it adds the two that isolate the page, which
// shared memory, so threads, needs. index.html installs it only where the server doesn't send them.
self.addEventListener("install", () => self.skipWaiting());
self.addEventListener("activate", (e) => e.waitUntil(self.clients.claim()));
self.addEventListener("fetch", (e) => {
  // The page and its workers; what they load from the same host needs no header.
  if (e.request.mode !== "navigate" && !["worker", "script"].includes(e.request.destination)) return;
  e.respondWith((async () => {
    const reply = await fetch(e.request);
    if (!reply.status || reply.redirected) return reply;
    const headers = new Headers(reply.headers);
    headers.set("Cross-Origin-Opener-Policy", "same-origin");
    headers.set("Cross-Origin-Embedder-Policy", "require-corp");
    headers.set("Cross-Origin-Resource-Policy", "same-origin");
    const empty = [204, 205, 304].includes(reply.status);
    return new Response(empty ? null : reply.body, { status: reply.status, statusText: reply.statusText, headers });
  })());
});
