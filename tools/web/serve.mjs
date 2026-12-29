// The browser build's development server: node tools/web/serve.mjs <folder> [port] [--plain]
// What a plain file server lacks and the build needs: the headers that isolate the page (shared memory, so
// threads, needs them) and byte ranges (the virtual textures' file is read page by page). Listens on 127.0.0.1 only.
// --plain: without those headers, as GitHub Pages serves it (runtime/web/isolate.js sees to them).
import { createReadStream, statSync } from "node:fs";
import { createServer } from "node:http";
import { extname, join, resolve, sep } from "node:path";

const root = resolve(process.argv[2] ?? ".");
const port = Number(process.argv[3] ?? 8060);
const plain = process.argv.includes("--plain");
const types = {
  ".html": "text/html; charset=utf-8", ".js": "text/javascript", ".mjs": "text/javascript", ".css": "text/css",
  ".wasm": "application/wasm", ".json": "application/json", ".png": "image/png",
};

createServer((request, response) => {
  const headers = {
    ...(plain ? {} : {
      "Cross-Origin-Opener-Policy": "same-origin",
      "Cross-Origin-Embedder-Policy": "require-corp",
      "Cross-Origin-Resource-Policy": "same-origin",
    }),
    "Accept-Ranges": "bytes",
    "Cache-Control": "no-cache",
  };
  const fail = (status, extra = {}) => { response.writeHead(status, { ...headers, ...extra }); response.end(); };
  if (request.method !== "GET" && request.method !== "HEAD") return fail(405);
  let path, stat;
  try {
    path = join(root, decodeURIComponent(new URL(request.url, "http://localhost").pathname));
    if (path !== root && !path.startsWith(root + sep)) return fail(403);
    stat = statSync(path);
    if (stat.isDirectory()) stat = statSync(path = join(path, "index.html"));
  } catch { return fail(404); }
  headers["Content-Type"] = types[extname(path)] ?? "application/octet-stream";
  headers["Last-Modified"] = stat.mtime.toUTCString();
  if (Date.parse(request.headers["if-modified-since"]) >= Math.floor(stat.mtimeMs / 1000) * 1000) return fail(304);

  let start = 0, end = stat.size - 1, status = 200;
  const range = /^bytes=(\d*)-(\d*)$/.exec(request.headers.range ?? "");
  if (range && (range[1] || range[2])) {
    start = range[1] ? Number(range[1]) : Math.max(0, stat.size - Number(range[2]));
    if (range[1] && range[2]) end = Math.min(end, Number(range[2]));
    if (start > end) return fail(416, { "Content-Range": `bytes */${stat.size}` });
    status = 206;
    headers["Content-Range"] = `bytes ${start}-${end}/${stat.size}`;
  }
  headers["Content-Length"] = end - start + 1;
  response.writeHead(status, headers);
  if (request.method === "HEAD" || stat.size === 0) return response.end();
  createReadStream(path, { start, end }).on("error", () => response.destroy()).pipe(response);
}).listen(port, "127.0.0.1", () => console.log(`http://localhost:${port}/ serves ${root}`));
