// The Material tab (the centre dock, beside Scene, Game and Animator): a project's procedural
// material graph (.fmatgraph) edited as a node graph, its maps previewed and exported. Messages:
// engine/editor/material_editor.h; the format and the node library: engine/assets/material_graph.h.
//
// The graph is edited as its JSON document (format 1: name, size, seed, nodes, links, material).
// Each edit (after a short pause) asks the engine to compile it (errors on the nodes at once) and to
// evaluate the previews and the node thumbnails. An answer carries a seq: the page's newest request's,
// or 0 (the opened graph's); an answer to an older request is dropped.
const MaterialGraph = (() => {
  let h;  // editor.js helpers (MaterialGraph.init)
  const SLOTS = ['baseColor', 'normal', 'metallic', 'roughness', 'occlusion', 'height', 'emissive'];
  const CATEGORIES = ['generator', 'filter', 'colour', 'math', 'output'];
  const NODE_W = 184, HEAD = 22, ROW = 16, THUMB = 64, PIN = 8;
  const CAT_COLOR = { generator: '#5f9e6e', filter: '#4f7fb8', colour: '#9b6fb8', math: '#b8843f', output: '#b5514c' };
  const CH_COLOR = { 0: '#b0b0b0', 1: '#8fb8e8', 4: '#e8c35a' };  // by channels: as input, value, colour
  const KIND = { 1: 'a value', 4: 'a colour' };
  const DROP = 'application/x-falcon-matnode';  // a palette row dragged onto the canvas
  const S = {
    path: '',           // the open graph
    doc: null,          // its document (format 1)
    fileText: '',       // the file's text as last loaded or saved (the same text is not loaded again)
    savedText: '',      // the document's text as last loaded or saved: dirty when it differs
    library: new Map(), // node type -> its spec (the library comes with the first graph of a run)
    errors: [],         // compile errors: [{node, text}]
    thumbErrors: {},    // node id -> text (a thumbnail that failed)
    thumbs: new Map(),  // node id -> {url, img}
    previews: null,     // editor.matgraph.previews
    tab: 'baseColor',   // the preview shown
    seq: 0,             // the page's newest request (its answers are the ones taken)
    timer: 0,           // the debounced compile
    hintTimer: 0,
    shown: false,
    saving: null,       // the text being saved
    camera: { x: 0, y: 0, zoom: 1, fresh: true },
    selected: new Set(),
    stop: null,         // {node, param, index}: the colour stop selected in a ramp
    gesture: null,      // the text before a drag or a slider's moves (one undo step)
    space: false,       // Space held: a drag pans
    undo: [], redo: [],
  };
  const R = {};  // elements
  let ctx = null, drawQueued = false, drag = null;

  // ---------------------------------------------------------------- the document

  const text = () => JSON.stringify(S.doc, null, 2) + '\n';
  const dirty = () => !!S.doc && text() !== S.savedText;
  const nodeOf = id => S.doc && S.doc.nodes.find(n => n.id === id);
  const specOf = type => S.library.get(type) || null;
  const linkInto = (id, name) => S.doc.links.find(l => l.to === id && l.in === name);
  const snap = v => Math.round(v / 10) * 10;
  const clamp = (v, lo, hi) => Math.min(hi, Math.max(lo, v));
  const colourOf = s => [s[1] || 0, s[2] || 0, s[3] || 0, s.length > 4 ? s[4] : 1];  // a stop's colour
  const cssOf = c => `rgba(${[0, 1, 2].map(i => Math.round(toSrgbOf(c[i]) * 255)).join(',')},${clamp(c[3] ?? 1, 0, 1)})`;
  const toSrgbOf = v => h.toSrgb(clamp(v, 0, 1));
  const rampCss = stops => stops.length
    ? `linear-gradient(to right, ${[...stops].sort((a, b) => a[0] - b[0]).map(s => `${cssOf(colourOf(s))} ${clamp(s[0], 0, 1) * 100}%`).join(', ')})`
    : '#333';
  function newId() {
    let k = 1;
    while (nodeOf('n' + k)) ++k;
    return 'n' + k;
  }
  // A value at a dotted path inside an object (made on the way; undefined deletes it).
  function setPath(o, keys, v) {
    let cur = o;
    for (let i = 0; i < keys.length - 1; ++i) {
      const k = keys[i];
      if (!cur[k] || typeof cur[k] !== 'object') cur[k] = /^\d+$/.test(keys[i + 1]) ? [] : {};
      cur = cur[k];
    }
    const last = keys[keys.length - 1];
    if (v === undefined) { if (Array.isArray(cur)) cur[last] = null; else delete cur[last]; }
    else cur[last] = v;
  }
  // The document as the page edits it: every node has a position and parameters.
  function normalize(doc) {
    if (!doc || typeof doc !== 'object' || Array.isArray(doc)) throw new Error('not a material graph');
    doc.format = 1;
    doc.name = typeof doc.name === 'string' ? doc.name : '';
    doc.size = Number.isFinite(doc.size) ? doc.size : 1024;
    doc.seed = Number.isFinite(doc.seed) ? doc.seed : 0;
    doc.nodes = Array.isArray(doc.nodes) ? doc.nodes : [];
    doc.links = Array.isArray(doc.links) ? doc.links : [];
    doc.material = doc.material && typeof doc.material === 'object' ? doc.material : {};
    doc.nodes.forEach((n, i) => {
      if (!Array.isArray(n.at)) n.at = [(i % 4) * 220, Math.floor(i / 4) * 140];
      if (!n.params || typeof n.params !== 'object') n.params = {};
    });
    return doc;
  }
  // The file's text as the document (false, with the error in the status line, when it doesn't parse).
  function loadText(src) {
    let doc;
    try { doc = normalize(JSON.parse(src)); }
    catch (err) { h.setStatus(`${S.path}: ${err.message}`, 'error'); return false; }
    S.doc = doc;
    S.fileText = src;
    S.savedText = text();
    S.undo = []; S.redo = []; S.selected = new Set(); S.stop = null;
    S.thumbs.clear();
    if (R.exportSize) R.exportSize.value = String(doc.size);
    return true;
  }
  function resetFor(path) {
    Object.assign(S, { path, doc: null, fileText: '', savedText: '', errors: [], thumbErrors: {}, previews: null,
      undo: [], redo: [], selected: new Set(), stop: null, gesture: null, camera: { x: 0, y: 0, zoom: 1, fresh: true } });
    S.thumbs.clear();
  }

  // ---------------------------------------------------------------- edits

  // One edit: undoable (the document before it is the step).
  function change(fn) {
    S.undo.push(text());
    if (S.undo.length > 200) S.undo.shift();
    S.redo = [];
    fn();
    edited();
  }
  // An edit of a drag or a slider: its steps are one undo step, taken at commitLive.
  function live(fn) {
    if (S.gesture === null) S.gesture = text();
    fn();
    edited();
  }
  function commitLive(rebuild = true) {
    const before = S.gesture;
    S.gesture = null;
    if (before !== null && before !== text()) {
      S.undo.push(before);
      if (S.undo.length > 200) S.undo.shift();
      S.redo = [];
    }
    if (rebuild) renderSide();
    draw();
  }
  function edited() {
    clearTimeout(S.timer);
    S.timer = setTimeout(compile, 200);
    if (S.gesture === null) renderSide();
    renderTitle();
    draw();
  }
  function restore(from, to) {
    if (!from.length || !S.doc || S.gesture !== null) return;
    to.push(text());
    S.doc = JSON.parse(from.pop());
    S.selected = new Set([...S.selected].filter(id => nodeOf(id)));
    S.stop = null;
    edited();
  }
  const undo = () => restore(S.undo, S.redo);
  const redo = () => restore(S.redo, S.undo);
  // The engine: the graph compiled (its errors) and evaluated (the previews, the thumbnails), as seq.
  function compile() {
    if (!S.doc || !S.path) return;
    const src = text(), seq = ++S.seq;
    h.send('editor.matgraph.compile', { path: S.path, text: src, seq, size: 256 });
    h.send('editor.matgraph.thumbnails', { path: S.path, text: src, seq });
  }
  // An answer for the open graph, and not to an older request.
  const current = (m, seq) => m.path === S.path && (seq === undefined || seq === 0 || seq === S.seq);

  // ---------------------------------------------------------------- links and nodes

  // The channels an output makes: 1 a value, 4 a colour; an "as input" output the channels of its filter's input.
  function outChannels(id, name, seen = []) {
    const n = nodeOf(id), spec = n && specOf(n.type);
    const out = spec && spec.outputs.find(o => o.name === name);
    if (!out) return 0;
    if (out.channels) return out.channels;
    const inp = spec.inputs.find(i => i.name === 'in') || spec.inputs[0];
    const l = inp && !seen.includes(id) && linkInto(id, inp.name);
    return l ? outChannels(l.from, l.out, [...seen, id]) : 0;
  }
  function inChannels(id, name) {
    const n = nodeOf(id), spec = n && specOf(n.type);
    const port = spec && spec.inputs.find(i => i.name === name);
    return port ? port.channels : 0;
  }
  // 0 (an unknown or either channel count) fits anything; otherwise the types must be the same.
  const compatible = (out, inp) => !out || !inp || out === inp;
  // The nodes that feed a node, through its links and theirs.
  function feeders(id) {
    const seen = new Set(), stack = [id];
    while (stack.length) {
      const cur = stack.pop();
      for (const l of S.doc.links) if (l.to === cur && !seen.has(l.from)) { seen.add(l.from); stack.push(l.from); }
    }
    return seen;
  }
  // Why a link from an output to an input is refused ('' when it is allowed).
  function linkProblem(fromId, outName, toId, inName) {
    const to = nodeOf(toId), spec = to && specOf(to.type);
    const port = spec && spec.inputs.find(i => i.name === inName);
    if (!port || !nodeOf(fromId)) return 'no such port';
    if (fromId === toId) return 'a node cannot feed itself';
    if (feeders(fromId).has(toId)) return 'that would make a loop';
    // (a colour into a value is its luminance, a value into a colour is grey: the engine converts)
    return '';
  }
  function setLink(fromId, outName, toId, inName) {
    S.doc.links = S.doc.links.filter(l => !(l.to === toId && l.in === inName));
    S.doc.links.push({ from: fromId, out: outName, to: toId, in: inName });
  }
  function tryLink(fromId, outName, toId, inName) {
    const why = linkProblem(fromId, outName, toId, inName);
    if (why) return hint(why);
    change(() => setLink(fromId, outName, toId, inName));
  }
  // A node made at (x, y); `from` (a dragged port: {id, side, name, ch}) links it at once.
  function addNode(type, x, y, from, as) {
    const spec = specOf(type);
    if (!S.doc || !spec) return null;
    if (type === 'output' && S.doc.nodes.some(n => n.type === 'output')) { hint('A graph has one output node'); return null; }
    const id = as && !nodeOf(as) ? as : newId();
    change(() => {
      S.doc.nodes.push({ id, type, at: [snap(x), snap(y)], params: {} });
      if (from && from.side === 'out') {
        const port = spec.inputs.find(i => compatible(from.ch, i.channels));
        if (port) setLink(from.id, from.name, id, port.name);
      } else if (from) {
        const port = spec.outputs.find(o => compatible(o.channels, from.ch));
        if (port) setLink(id, port.name, from.id, from.name);
      }
      S.selected = new Set([id]);
    });
    return id;
  }
  function deleteSelected() {
    if (!S.doc || !S.selected.size) return;
    change(() => {
      const gone = S.selected;
      S.doc.nodes = S.doc.nodes.filter(n => !gone.has(n.id));
      S.doc.links = S.doc.links.filter(l => !gone.has(l.from) && !gone.has(l.to));
      S.selected = new Set();
    });
  }
  function setParam(id, name, v) {
    nodeOf(id).params[name] = v;
  }
  function hint(msg, level = 'warning') {
    h.setStatus(msg, level);
    if (!R.hint) return;
    R.hint.textContent = msg;
    R.hint.hidden = false;
    clearTimeout(S.hintTimer);
    S.hintTimer = setTimeout(() => { R.hint.hidden = true; }, 2500);
  }

  // ---------------------------------------------------------------- the view

  function local(e) { const r = R.canvas.getBoundingClientRect(); return [e.clientX - r.left, e.clientY - r.top]; }
  function toGraph(px, py) { const c = S.camera; return [(px - R.canvas.clientWidth / 2) / c.zoom + c.x, (py - R.canvas.clientHeight / 2) / c.zoom + c.y]; }
  function draw() {
    if (!R.canvas || drawQueued) return;
    drawQueued = true;
    requestAnimationFrame(() => { drawQueued = false; paint(); });
  }
  function fit() {
    const all = boxes(), cam = S.camera;
    cam.fresh = false;
    if (!all.length || !R.canvas || !R.canvas.clientWidth) { cam.fresh = !R.canvas || !R.canvas.clientWidth; return draw(); }
    const x0 = Math.min(...all.map(b => b.x)) - 20, y0 = Math.min(...all.map(b => b.y)) - 20;
    const x1 = Math.max(...all.map(b => b.x + b.w)), y1 = Math.max(...all.map(b => b.y + b.h));
    cam.x = (x0 + x1) / 2;
    cam.y = (y0 + y1) / 2;
    cam.zoom = clamp(Math.min((R.canvas.clientWidth - 30) / (x1 - x0), (R.canvas.clientHeight - 40) / (y1 - y0)), 0.3, 1.25);
    draw();
  }
  const fitIfFresh = () => { if (S.doc && S.camera.fresh) fit(); };

  // The nodes as boxes (graph space): the spec, the size (its ports, and the thumbnail below them).
  function boxes() {
    return S.doc.nodes.map(n => {
      const spec = specOf(n.type) || { label: n.type, category: 'other', inputs: [], outputs: [], params: [] };
      const rows = Math.max(1, spec.inputs.length, spec.outputs.length);
      const thumb = spec.outputs.length ? THUMB + 8 : 4;
      return { id: n.id, n, spec, x: n.at[0], y: n.at[1], w: NODE_W, rows, h: HEAD + rows * ROW + 6 + thumb };
    });
  }
  const inPos = (b, i) => [b.x, b.y + HEAD + i * ROW + ROW / 2];
  const outPos = (b, i) => [b.x + b.w, b.y + HEAD + i * ROW + ROW / 2];
  function portAt(id, name, side) {
    const b = boxes().find(x => x.id === id);
    if (!b) return null;
    const list = side === 'out' ? b.spec.outputs : b.spec.inputs;
    const i = list.findIndex(p => p.name === name);
    return i < 0 ? null : side === 'out' ? outPos(b, i) : inPos(b, i);
  }
  // What is under a graph point: a port ({kind, box, name}) or a node's body ({kind: 'node', box}).
  function hitAt(gx, gy) {
    const all = boxes();
    for (let k = all.length - 1; k >= 0; --k) {
      const b = all[k];
      for (let i = 0; i < b.spec.outputs.length; ++i) {
        const [px, py] = outPos(b, i);
        if (Math.hypot(gx - px, gy - py) < PIN) return { kind: 'out', box: b, name: b.spec.outputs[i].name };
      }
      for (let i = 0; i < b.spec.inputs.length; ++i) {
        const [px, py] = inPos(b, i);
        if (Math.hypot(gx - px, gy - py) < PIN) return { kind: 'in', box: b, name: b.spec.inputs[i].name };
      }
      if (gx >= b.x && gx <= b.x + b.w && gy >= b.y && gy <= b.y + b.h) return { kind: 'node', box: b };
    }
    return null;
  }
  const errorFor = id => {
    const e = S.errors.find(x => x.node === id);
    return e ? e.text : S.thumbErrors[id] || '';
  };

  // ---------------------------------------------------------------- drawing

  function paint() {
    const c = R.canvas, w = c.clientWidth, hgt = c.clientHeight;
    if (!w || !hgt) return;
    const dpr = window.devicePixelRatio || 1;
    if (c.width !== Math.round(w * dpr) || c.height !== Math.round(hgt * dpr)) { c.width = Math.round(w * dpr); c.height = Math.round(hgt * dpr); }
    ctx = c.getContext('2d');
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.fillStyle = '#1c1c1c';
    ctx.fillRect(0, 0, w, hgt);
    ctx.font = '11px system-ui, sans-serif';
    ctx.textBaseline = 'middle';
    if (!S.doc) {
      ctx.fillStyle = '#777';
      ctx.fillText('Open a graph: double-click a .fmatgraph in the Project panel', 16, 24);
      return;
    }
    const cam = S.camera, step = 20 * cam.zoom;
    if (step > 6) {  // the grid
      ctx.strokeStyle = '#242424';
      ctx.lineWidth = 1;
      const ox = w / 2 - cam.x * cam.zoom, oy = hgt / 2 - cam.y * cam.zoom;
      ctx.beginPath();
      for (let x = ((ox % step) + step) % step; x < w; x += step) { ctx.moveTo(x + 0.5, 0); ctx.lineTo(x + 0.5, hgt); }
      for (let y = ((oy % step) + step) % step; y < hgt; y += step) { ctx.moveTo(0, y + 0.5); ctx.lineTo(w, y + 0.5); }
      ctx.stroke();
    }
    ctx.save();
    ctx.translate(w / 2, hgt / 2);
    ctx.scale(cam.zoom, cam.zoom);
    ctx.translate(-cam.x, -cam.y);
    ctx.font = '11px system-ui, sans-serif';
    paintGraph();
    ctx.restore();
    if (drag && drag.kind === 'box') {
      ctx.strokeStyle = '#4a90d9';
      ctx.fillStyle = 'rgba(74,144,217,0.12)';
      const x = Math.min(drag.sx, drag.px), y = Math.min(drag.sy, drag.py);
      ctx.fillRect(x, y, Math.abs(drag.px - drag.sx), Math.abs(drag.py - drag.sy));
      ctx.strokeRect(x + 0.5, y + 0.5, Math.abs(drag.px - drag.sx), Math.abs(drag.py - drag.sy));
    }
    if (!S.doc.nodes.length) {
      ctx.fillStyle = '#666';
      ctx.fillText('Right-click or double-click: add a node · drag a port to link it', 12, hgt - 12);
    }
  }
  function paintGraph() {
    const all = boxes(), byId = new Map(all.map(b => [b.id, b]));
    for (const l of S.doc.links) {  // the links (a red one joins two types that do not fit)
      const from = byId.get(l.from), to = byId.get(l.to);
      if (!from || !to) continue;
      const oi = from.spec.outputs.findIndex(o => o.name === l.out), ii = to.spec.inputs.findIndex(i => i.name === l.in);
      if (oi < 0 || ii < 0) continue;
      const ch = outChannels(l.from, l.out), want = to.spec.inputs[ii].channels;
      wire(outPos(from, oi), inPos(to, ii), CH_COLOR[ch], false);
    }
    if (drag && drag.kind === 'link') {  // the wire being dragged
      const [gx, gy] = toGraph(drag.px, drag.py);
      if (drag.from) { const p = portAt(drag.from.id, drag.from.name, 'out'); if (p) wire(p, [gx, gy], '#ddd', true); }
      else if (drag.to) { const p = portAt(drag.to.id, drag.to.name, 'in'); if (p) wire([gx, gy], p, '#ddd', true); }
    }
    for (const b of all) paintNode(b);
  }
  function paintNode(b) {
    const { spec } = b, err = errorFor(b.id), sel = S.selected.has(b.id);
    roundRect(b.x, b.y, b.w, b.h, 5);
    ctx.fillStyle = '#2b2b2b';
    ctx.fill();
    ctx.lineWidth = sel || err ? 2 : 1;
    ctx.strokeStyle = err ? '#e05c5c' : sel ? '#4a90d9' : '#444';
    ctx.stroke();
    ctx.fillStyle = CAT_COLOR[spec.category] || '#777';
    ctx.globalAlpha = 0.55;
    ctx.fillRect(b.x + 1, b.y + 1, b.w - 2, HEAD - 2);
    ctx.globalAlpha = 1;
    ctx.fillStyle = '#eee';
    ctx.fillText(fitText(spec.label, b.w - 34), b.x + 8, b.y + HEAD / 2);
    if (err) {  // the error badge
      ctx.fillStyle = '#e05c5c';
      ctx.beginPath();
      ctx.arc(b.x + b.w - 10, b.y + HEAD / 2, 6, 0, Math.PI * 2);
      ctx.fill();
      ctx.fillStyle = '#fff';
      ctx.textAlign = 'center';
      ctx.fillText('!', b.x + b.w - 10, b.y + HEAD / 2);
      ctx.textAlign = 'left';
    }
    spec.inputs.forEach((port, i) => {
      const [x, y] = inPos(b, i);
      pinDot(x, y, CH_COLOR[port.channels] || CH_COLOR[0], !!linkInto(b.id, port.name));
      ctx.fillStyle = '#bbb';
      ctx.fillText(fitText(port.name + (port.required ? '*' : ''), b.w / 2 - 12), b.x + 10, y);
    });
    spec.outputs.forEach((port, i) => {
      const [x, y] = outPos(b, i);
      pinDot(x, y, CH_COLOR[outChannels(b.id, port.name)] || CH_COLOR[0], true);
      ctx.fillStyle = '#bbb';
      ctx.textAlign = 'right';
      ctx.fillText(fitText(port.name, b.w / 2 - 12), b.x + b.w - 10, y);
      ctx.textAlign = 'left';
    });
    if (spec.outputs.length) {  // the thumbnail: the first output
      const tx = b.x + (b.w - THUMB) / 2, ty = b.y + HEAD + b.rows * ROW + 6;
      ctx.fillStyle = '#1a1a1a';
      ctx.fillRect(tx, ty, THUMB, THUMB);
      const t = S.thumbs.get(b.id);
      if (t && t.img.complete && t.img.naturalWidth) ctx.drawImage(t.img, tx, ty, THUMB, THUMB);
      ctx.strokeStyle = '#333';
      ctx.strokeRect(tx + 0.5, ty + 0.5, THUMB - 1, THUMB - 1);
    }
  }
  function pinDot(x, y, color, filled) {
    ctx.beginPath();
    ctx.arc(x, y, 4.5, 0, Math.PI * 2);
    ctx.fillStyle = filled ? color : '#1c1c1c';
    ctx.fill();
    ctx.strokeStyle = color;
    ctx.lineWidth = 1.5;
    ctx.stroke();
  }
  function wire(a, b, color, dashed) {
    const dx = Math.max(40, Math.abs(b[0] - a[0]) * 0.5);
    ctx.strokeStyle = color;
    ctx.lineWidth = 2;
    ctx.setLineDash(dashed ? [5, 4] : []);
    ctx.beginPath();
    ctx.moveTo(a[0], a[1]);
    ctx.bezierCurveTo(a[0] + dx, a[1], b[0] - dx, b[1], b[0], b[1]);
    ctx.stroke();
    ctx.setLineDash([]);
  }
  function fitText(s, max) {
    if (ctx.measureText(s).width <= max) return s;
    while (s.length > 1 && ctx.measureText(s + '…').width > max) s = s.slice(0, -1);
    return s + '…';
  }
  function roundRect(x, y, w, hh, r) {
    ctx.beginPath();
    ctx.moveTo(x + r, y);
    ctx.arcTo(x + w, y, x + w, y + hh, r);
    ctx.arcTo(x + w, y + hh, x, y + hh, r);
    ctx.arcTo(x, y + hh, x, y, r);
    ctx.arcTo(x, y, x + w, y, r);
    ctx.closePath();
  }

  // ---------------------------------------------------------------- canvas input

  function onDown(e) {
    if (!S.doc) return;
    R.canvas.focus();
    const [px, py] = local(e), [gx, gy] = toGraph(px, py);
    if (e.button === 1 || e.button === 2 || (e.button === 0 && S.space)) {
      drag = { kind: 'pan', px, py, moved: false, button: e.button };
      return;
    }
    if (e.button !== 0) return;
    const hit = hitAt(gx, gy);
    if (!hit) {
      if (!e.shiftKey) S.selected = new Set();
      drag = { kind: 'box', sx: px, sy: py, px, py };
    } else if (hit.kind === 'out') {
      drag = { kind: 'link', from: { id: hit.box.id, name: hit.name }, px, py };
    } else if (hit.kind === 'in') {
      const l = linkInto(hit.box.id, hit.name);
      if (l) {  // the wire is picked up: it goes to another input, or nowhere
        change(() => { S.doc.links = S.doc.links.filter(x => x !== l); });
        drag = { kind: 'link', from: { id: l.from, name: l.out }, px, py };
      } else {
        drag = { kind: 'link', to: { id: hit.box.id, name: hit.name }, px, py };
      }
    } else {
      const id = hit.box.id;
      if (e.shiftKey) { if (S.selected.has(id)) S.selected.delete(id); else S.selected.add(id); }
      else if (!S.selected.has(id)) S.selected = new Set([id]);
      S.gesture = text();
      drag = { kind: 'move', gx, gy, gx0: gx, gy0: gy, moved: false };
    }
    renderSide();
    draw();
  }
  function onMove(e) {
    const [px, py] = local(e), cam = S.camera;
    if (drag.kind === 'pan') {
      cam.x -= (px - drag.px) / cam.zoom;
      cam.y -= (py - drag.py) / cam.zoom;
      drag.moved = drag.moved || Math.abs(px - drag.px) + Math.abs(py - drag.py) > 0;
    } else if (drag.kind === 'move') {
      const [gx, gy] = toGraph(px, py);
      if (!drag.moved && Math.hypot(gx - drag.gx0, gy - drag.gy0) * cam.zoom < 3) return;
      drag.moved = true;
      const dx = gx - drag.gx, dy = gy - drag.gy;
      drag.gx = gx;
      drag.gy = gy;
      live(() => {
        for (const id of S.selected) { const n = nodeOf(id); if (n) n.at = [n.at[0] + dx, n.at[1] + dy]; }
      });
    }
    drag.px = px;
    drag.py = py;
    draw();
  }
  function onUp(e) {
    const d = drag;
    drag = null;
    const [px, py] = local(e), [gx, gy] = toGraph(px, py);
    if (d.kind === 'move') {
      if (d.moved) for (const id of S.selected) { const n = nodeOf(id); if (n) n.at = [snap(n.at[0]), snap(n.at[1])]; }
      commitLive();
    } else if (d.kind === 'pan') {
      if (!d.moved && d.button === 2) openPalette(px, py, gx, gy, null);
      renderSide();
    } else if (d.kind === 'box') {
      const [ax, ay] = toGraph(Math.min(d.sx, px), Math.min(d.sy, py)), [bx, by] = toGraph(Math.max(d.sx, px), Math.max(d.sy, py));
      if (bx - ax > 2 || by - ay > 2) for (const b of boxes()) if (b.x < bx && b.x + b.w > ax && b.y < by && b.y + b.h > ay) S.selected.add(b.id);
      renderSide();
    } else if (d.kind === 'link') {
      dropLink(d, px, py, gx, gy);
    }
    draw();
  }
  // A wire dropped: on a port of the other kind, or on nothing (the palette adds a node for it).
  function dropLink(d, px, py, gx, gy) {
    const hit = hitAt(gx, gy);
    if (d.from) {
      if (hit && hit.kind === 'in') tryLink(d.from.id, d.from.name, hit.box.id, hit.name);
      else if (!hit) openPalette(px, py, gx, gy, { id: d.from.id, side: 'out', name: d.from.name, ch: outChannels(d.from.id, d.from.name) });
      else hint('Drop it on an input port');
    } else if (d.to) {
      if (hit && hit.kind === 'out') tryLink(hit.box.id, hit.name, d.to.id, d.to.name);
      else if (!hit) openPalette(px, py, gx, gy, { id: d.to.id, side: 'in', name: d.to.name, ch: inChannels(d.to.id, d.to.name) });
      else hint('Drop it on an output port');
    }
  }
  function onDouble(e) {
    if (!S.doc) return;
    const [px, py] = local(e), [gx, gy] = toGraph(px, py);
    if (!hitAt(gx, gy)) openPalette(px, py, gx, gy, null);
  }
  function onWheel(e) {
    if (!S.doc) return;
    e.preventDefault();
    const [px, py] = local(e), c = S.camera, [gx, gy] = toGraph(px, py);
    c.zoom = clamp(c.zoom * Math.pow(1.0015, -e.deltaY), 0.25, 2.5);
    const [nx, ny] = toGraph(px, py);
    c.x += gx - nx;
    c.y += gy - ny;
    draw();
  }
  function onHover(e) {  // a node's error as the canvas's tooltip
    if (drag || !S.doc) return;
    const [px, py] = local(e), [gx, gy] = toGraph(px, py);
    const hit = hitAt(gx, gy);
    R.canvas.title = hit ? errorFor(hit.box.id) : '';
  }
  function onKey(e) {
    if (!S.doc || e.ctrlKey || e.metaKey) return;  // (Ctrl keys: the shell's undo, save, ...)
    const k = e.key.toLowerCase();
    if (k === ' ') S.space = true;
    else if (k === 'delete' || k === 'backspace') deleteSelected();
    else if (k === 'f') fit();
    else if (k === 'escape') { closePalette(); S.selected = new Set(); renderSide(); draw(); }
    else return;
    e.preventDefault();
    e.stopPropagation();
  }
  const hasDrop = e => !!e.dataTransfer && [...e.dataTransfer.types].includes(DROP);
  function onDrop(e) {
    if (!S.doc || !hasDrop(e)) return;
    e.preventDefault();
    const type = e.dataTransfer.getData(DROP), [px, py] = local(e), [gx, gy] = toGraph(px, py);
    closePalette();
    addNode(type, gx, gy, null, null);
  }

  // ---------------------------------------------------------------- the palette

  // Nodes by category, with a search; from a dragged port, only the nodes that fit it.
  function openPalette(px, py, gx, gy, from) {
    closePalette();
    if (!S.doc) return;
    if (!S.library.size) return hint('The node library has not arrived yet');
    const { el } = h;
    const search = el('input', { class: 'field', placeholder: 'Search nodes…', spellcheck: 'false' });
    const list = el('div', { class: 'matgraph-palette-list' });
    const fits = s => !from || (from.side === 'out'
      ? s.inputs.some(i => compatible(from.ch, i.channels))
      : s.outputs.some(o => compatible(o.channels, from.ch)));
    const categories = [...new Set([...CATEGORIES, ...[...S.library.values()].map(s => s.category)])];
    const render = () => {
      const q = search.value.trim().toLowerCase(), rows = [];
      for (const cat of categories) {
        const items = [...S.library.values()].filter(s => s.category === cat && fits(s) &&
          (!q || `${s.label} ${s.type} ${cat} ${s.summary || ''}`.toLowerCase().includes(q)));
        if (!items.length) continue;
        rows.push(el('div', { class: 'menu-title' }, cat.charAt(0).toUpperCase() + cat.slice(1)));
        for (const s of items) rows.push(el('div', { class: 'menu-item', 'data-pick': s.type, draggable: 'true', title: s.summary || '' },
          el('span', {}), el('span', {}, s.label)));
      }
      list.replaceChildren(...(rows.length ? rows : [el('div', { class: 'menu-item disabled' }, el('span'), el('span', {}, 'Nothing matches'))]));
    };
    const choose = type => { closePalette(); addNode(type, gx, gy, from); };
    list.addEventListener('click', e => {
      const row = e.target.closest('[data-pick]');
      if (row) choose(row.dataset.pick);
    });
    list.addEventListener('dragstart', e => {  // dropped on the canvas: added there
      const row = e.target.closest('[data-pick]');
      if (!row) return;
      e.dataTransfer.setData(DROP, row.dataset.pick);
      e.dataTransfer.effectAllowed = 'copy';
    });
    search.addEventListener('input', render);
    search.addEventListener('keydown', e => {
      if (e.key === 'Escape') closePalette();
      if (e.key === 'Enter') { const first = list.querySelector('[data-pick]'); if (first) choose(first.dataset.pick); }
      e.stopPropagation();
    });
    R.palette = el('div', { class: 'menu matgraph-palette' }, search, list);
    R.canvasWrap.append(R.palette);
    R.palette.style.left = Math.max(0, Math.min(R.canvas.offsetLeft + px, R.canvasWrap.clientWidth - 240)) + 'px';
    R.palette.style.top = Math.max(0, Math.min(R.canvas.offsetTop + py + 24, R.canvasWrap.clientHeight - 340)) + 'px';
    render();
    setTimeout(() => search.focus());
  }
  function closePalette() {
    if (!R.palette) return;
    R.palette.remove();
    R.palette = null;
  }

  // ---------------------------------------------------------------- the side panel

  // A colour (linear; a picker, and its alpha when withAlpha). `put` writes it (a mutator); `onLive`
  // refreshes what shows it while the picker moves.
  function colourRow(label, c, put, withAlpha, onLive = () => {}) {
    const { el } = h;
    const rgb = [0, 1, 2].map(i => Number(c[i]) || 0), a = c.length > 3 ? Number(c[3]) : 1;
    const full = v => (withAlpha ? [...v, a] : [...v]);
    const field = h.colorField(rgb, v => { live(() => put(full(v))); onLive(); },
      v => { live(() => put(full(v))); commitLive(false); onLive(); });
    const rows = [el('div', { class: 'prop' }, el('label', {}, label), field)];
    if (withAlpha) rows.push(h.numberRow('Alpha', a, v => change(() => put([...rgb, clamp(v, 0, 1)])), 0.01, 0));
    return rows;
  }
  // A number parameter: a slider (with its field) when it has a range, else a number field.
  function numberParam(id, p, cur) {
    const { el } = h;
    const int = p.type === 'int', v0 = Number(cur) || 0, digits = int ? 0 : 3;
    const put = v => setParam(id, p.name, int ? Math.round(v) : v);
    if (!Number.isFinite(p.min) || !Number.isFinite(p.max)) {
      return h.numberRow(p.name, v0, v => change(() => put(v)), int ? 1 : 0.01, Number.isFinite(p.min) ? p.min : -Infinity, digits);
    }
    const step = int ? 1 : (p.max - p.min) / 200;
    const range = el('input', { type: 'range', class: 'matgraph-range', min: p.min, max: p.max, step, value: v0 });
    const field = el('input', { class: 'field', type: 'number', min: p.min, max: p.max, step, value: h.fmt(v0, digits) });
    range.addEventListener('input', () => { live(() => put(Number(range.value))); field.value = h.fmt(Number(range.value), digits); });
    range.addEventListener('change', () => commitLive());
    field.addEventListener('change', () => change(() => put(clamp(Number(field.value) || 0, p.min, p.max))));
    return el('div', { class: 'prop' }, el('label', {}, p.name), el('div', { class: 'matgraph-slider' }, range, field));
  }
  // A colour ramp's stops: a bar (click it: a stop there; drag a stop: move it), the selected stop's
  // position and colour, and Remove. The stops are kept in the order written.
  function stopsRows(id, p, cur) {
    const { el } = h;
    const docStops = () => {
      const node = nodeOf(id);
      if (!Array.isArray(node.params[p.name])) node.params[p.name] = (p.default || []).map(s => [...s]);
      return node.params[p.name];
    };
    const shown = Array.isArray(cur) ? cur : p.default || [];
    const sel = S.stop && S.stop.node === id && S.stop.param === p.name ? clamp(S.stop.index, 0, shown.length - 1) : 0;
    const bar = el('div', { class: 'matgraph-stops-bar', title: 'Click the bar: a stop there. Drag a stop: move it' });
    const marks = [];
    const refresh = () => {  // the bar and the stops, as the doc has them now
      bar.style.background = rampCss(docStops());
      marks.forEach((mk, i) => {
        const s = docStops()[i];
        if (!s) return;
        mk.style.left = `${clamp(s[0], 0, 1) * 100}%`;
        mk.style.background = cssOf(colourOf(s));
      });
    };
    shown.forEach((s, i) => {
      const mk = el('span', { class: 'matgraph-stop' + (i === sel ? ' on' : ''), title: h.fmt(s[0], 2) });
      mk.style.left = `${clamp(s[0], 0, 1) * 100}%`;
      mk.style.background = cssOf(colourOf(s));
      marks.push(mk);
      mk.addEventListener('mousedown', e => {
        if (e.button !== 0) return;
        e.preventDefault();
        e.stopPropagation();
        S.stop = { node: id, param: p.name, index: i };
        const r = bar.getBoundingClientRect();
        let moved = false;
        const move = ev => {
          const pos = clamp((ev.clientX - r.left) / r.width, 0, 1);
          live(() => { docStops()[i][0] = +pos.toFixed(3); });
          refresh();
          moved = true;
        };
        const up = () => {
          document.removeEventListener('mousemove', move);
          document.removeEventListener('mouseup', up);
          if (moved) commitLive(); else renderSide();
        };
        document.addEventListener('mousemove', move);
        document.addEventListener('mouseup', up);
      });
      bar.append(mk);
    });
    bar.style.background = rampCss(shown);
    bar.addEventListener('mousedown', e => {
      if (e.target !== bar || e.button !== 0) return;
      const r = bar.getBoundingClientRect();
      if (!r.width) return;
      const pos = clamp((e.clientX - r.left) / r.width, 0, 1);
      change(() => {
        const st = docStops();
        st.push([+pos.toFixed(3), ...rampAt(st, pos)]);
        S.stop = { node: id, param: p.name, index: st.length - 1 };
      });
    });
    const rows = [el('div', { class: 'prop' }, el('label', {}, p.name), bar)];
    const st = shown[sel];
    if (st) {
      rows.push(h.numberRow('Position', st[0], v => change(() => { docStops()[sel][0] = clamp(v, 0, 1); }), 0.01, 0, 3));
      rows.push(...colourRow('Colour', colourOf(st), v => docStops()[sel].splice(1, 4, ...v), true, refresh));
      if (shown.length > 2) {
        rows.push(el('div', { class: 'prop' }, el('label', {}, ''),
          h.actionButton('Remove stop', () => change(() => { docStops().splice(sel, 1); S.stop = null; }))));
      }
    }
    rows.push(el('div', { class: 'muted matgraph-note' }, 'Click the bar to add a stop; drag a stop to move it.'));
    return rows;
  }
  // The colour a ramp has at a position (between its stops, linearly).
  function rampAt(stops, pos) {
    const s = stops.slice().sort((a, b) => a[0] - b[0]);
    if (!s.length) return [1, 1, 1, 1];
    const i = s.findIndex(x => x[0] >= pos);
    if (i < 0) return colourOf(s[s.length - 1]);
    if (i === 0) return colourOf(s[0]);
    const a = s[i - 1], b = s[i];
    const t = b[0] === a[0] ? 0 : (pos - a[0]) / (b[0] - a[0]);
    const ca = colourOf(a), cb = colourOf(b);
    return ca.map((v, k) => v + (cb[k] - v) * t);
  }
  // One parameter's rows, by its type.
  function paramRows(n, p) {
    const { el } = h;
    const cur = n.params[p.name] !== undefined ? n.params[p.name] : p.default;
    const put = v => setParam(n.id, p.name, v);
    switch (p.type) {
      case 'number': case 'int': return [numberParam(n.id, p, cur)];
      case 'bool': {
        const b = el('input', { type: 'checkbox', class: 'check', checked: !!cur });
        b.addEventListener('change', () => change(() => put(b.checked)));
        return [el('div', { class: 'prop' }, el('label', {}, p.name), b)];
      }
      case 'choice': {
        const choices = typeof p.choices === 'string' ? p.choices.split('|') : p.choices || [];
        return [h.choice(p.name, choices.map(c => [c, c]), String(cur), v => change(() => put(v)))];
      }
      case 'color': return colourRow(p.name, Array.isArray(cur) ? cur : [0, 0, 0, 1], put, true);
      case 'stops': return stopsRows(n.id, p, cur);
      default: return [el('div', { class: 'prop' }, el('label', {}, p.name), el('span', { class: 'muted' }, p.type))];
    }
  }
  function nodeInspector(n) {
    const { el } = h;
    const spec = specOf(n.type), err = errorFor(n.id);
    const rows = [el('div', { class: 'matgraph-sel' }, spec ? spec.label : n.type, el('span', { class: 'muted' }, ` · ${n.id}`))];
    if (spec && spec.summary) rows.push(el('div', { class: 'muted matgraph-note' }, spec.summary));
    if (!spec) rows.push(el('div', { class: 'matgraph-error' }, `Not in the node library: '${n.type}'`));
    if (err) rows.push(el('div', { class: 'matgraph-error' }, err));
    if (spec && spec.inputs.length) {
      rows.push(el('div', { class: 'matgraph-head' }, 'Inputs'));
      for (const port of spec.inputs) {
        const l = linkInto(n.id, port.name);
        rows.push(el('div', { class: 'prop' }, el('label', {}, port.name + (port.required ? ' *' : '')),
          el('div', { class: 'matgraph-port' },
            el('span', { class: l ? '' : 'muted' }, l ? `${l.from}.${l.out}` : port.required ? 'not linked' : 'none'),
            l ? h.actionButton('Unlink', () => change(() => { S.doc.links = S.doc.links.filter(x => x !== l); })) : null)));
      }
    }
    if (spec && spec.params.length) {
      rows.push(el('div', { class: 'matgraph-head' }, 'Parameters'));
      for (const p of spec.params) rows.push(...paramRows(n, p));
    }
    rows.push(el('div', { class: 'prop' }, el('label', {}), h.actionButton('Delete', () => deleteSelected())));
    return rows;
  }
  // The document's fields: the name, size, seed and the material's factors.
  function graphInspector() {
    const { el } = h;
    const d = S.doc, mat = d.material;
    const m = (key, fallback) => (mat[key] !== undefined ? mat[key] : fallback);
    const putMat = (key, v) => { S.doc.material[key] = v; };
    const textRow = (label, value, apply) => {
      const f = el('input', { class: 'field', value: value || '' });
      f.addEventListener('change', () => change(() => apply(f.value.trim())));
      return el('div', { class: 'prop' }, el('label', {}, label), f);
    };
    const check = (label, value, apply) => {
      const b = el('input', { type: 'checkbox', class: 'check', checked: !!value });
      b.addEventListener('change', () => change(() => apply(b.checked)));
      return el('div', { class: 'prop' }, el('label', {}, label), b);
    };
    const num = (label, value, apply, min, step = 0.01, digits = 3) =>
      h.numberRow(label, Number(value) || 0, v => change(() => apply(v)), step, min, digits);
    const rows = [el('div', { class: 'matgraph-sel' }, 'Graph')];
    if (S.selected.size > 1) rows.push(el('div', { class: 'muted matgraph-note' }, `${S.selected.size} selected`));
    rows.push(textRow('Name', d.name, v => { S.doc.name = v; }));
    rows.push(num('Size', d.size, v => { S.doc.size = clamp(Math.round(v), 8, 4096); }, 8, 1, 0));
    rows.push(num('Seed', d.seed, v => { S.doc.seed = Math.max(0, Math.round(v)); }, 0, 1, 0));
    rows.push(el('div', { class: 'matgraph-head' }, 'Material'));
    rows.push(...colourRow('Base colour', m('baseColor', [1, 1, 1, 1]), v => putMat('baseColor', v), true));
    rows.push(num('Metallic', m('metallic', 0), v => putMat('metallic', clamp(v, 0, 1)), 0));
    rows.push(num('Roughness', m('roughness', 0.5), v => putMat('roughness', clamp(v, 0, 1)), 0));
    rows.push(...colourRow('Emissive', m('emissive', [0, 0, 0]), v => putMat('emissive', v), false));
    rows.push(num('Emissive x', m('emissiveStrength', 1), v => putMat('emissiveStrength', v), 0));
    rows.push(num('Normal scale', m('normalScale', 1), v => putMat('normalScale', v), 0));
    rows.push(num('Occlusion', m('occlusionStrength', 1), v => putMat('occlusionStrength', clamp(v, 0, 1)), 0));
    rows.push(h.choice('Alpha', [['opaque', 'Opaque'], ['mask', 'Mask'], ['blend', 'Blend']], m('alpha', 'opaque'), v => change(() => putMat('alpha', v))));
    rows.push(num('Alpha cutoff', m('alphaCutoff', 0.5), v => putMat('alphaCutoff', clamp(v, 0, 1)), 0));
    rows.push(check('Double-sided', m('doubleSided', false), v => putMat('doubleSided', v)));
    rows.push(num('Parallax', m('parallax', 0), v => putMat('parallax', v), 0, 0.001, 3));
    return rows;
  }
  function renderSide() {
    if (!R.root) return;
    const { el } = h;
    if (!S.doc) return R.inspector.replaceChildren(el('div', { class: 'muted' }, S.path ? 'Loading…' : 'No graph'));
    const n = S.selected.size === 1 ? nodeOf([...S.selected][0]) : null;
    R.inspector.replaceChildren(...(n ? nodeInspector(n) : graphInspector()).flat());
  }
  function renderTitle() {
    if (!R.root) return;
    const { el } = h;
    const isDirty = dirty();
    const saveBtn = el('span', { class: 'tbtn', role: 'button', title: 'Save (Ctrl+S)', 'data-matgraph': 'save' }, isDirty ? 'Save •' : 'Saved');
    saveBtn.addEventListener('click', save);
    R.title.replaceChildren(
      el('div', { class: 'matgraph-title-row' }, el('span', { class: 'matgraph-name' }, S.doc ? (S.doc.name || 'Material Graph') : 'No graph'),
        el('span', { class: 'spacer' }), S.doc ? saveBtn : null),
      el('span', { class: 'muted matgraph-path', title: S.path }, S.path.replace(/^Assets\//, '')));
    R.tab.classList.toggle('matgraph-dirty', isDirty);
  }
  // The compile errors (and failed thumbnails), each a row that selects its node.
  function renderBanner() {
    if (!R.banner) return;
    const { el } = h;
    const list = [...S.errors, ...Object.entries(S.thumbErrors).map(([node, msg]) => ({ node, text: msg }))];
    R.banner.replaceChildren(...list.map(e => {
      const row = el('div', { class: 'matgraph-error', role: 'button', title: 'Show it' }, e.node ? el('b', {}, e.node + ': ') : null, e.text);
      row.addEventListener('click', () => reveal(e.node));
      return row;
    }));
    R.banner.hidden = !list.length;
  }
  function reveal(id) {
    if (!nodeOf(id)) return;
    S.selected = new Set([id]);
    renderSide();
    draw();
  }
  function renderAll() {
    renderTitle();
    renderSide();
    renderPreview();
    renderBanner();
  }

  // ---------------------------------------------------------------- previews and export

  function renderPreview() {
    if (!R.root) return;
    const { el } = h;
    const p = S.previews, maps = p && p.maps ? p.maps : {}, src = maps[S.tab];
    R.tabs.forEach(b => b.classList.toggle('on', b.dataset.matgraphTab === S.tab));
    let body;
    if (!S.doc) body = el('div', { class: 'matgraph-placeholder' }, 'No graph');
    else if (!p) body = el('div', { class: 'matgraph-placeholder' }, 'Not evaluated yet');
    else if (p.error) body = el('div', { class: 'matgraph-placeholder matgraph-error' }, p.error);
    else if (src) body = el('img', { class: 'matgraph-map', src, alt: S.tab });
    else body = el('div', { class: 'matgraph-placeholder' }, 'not connected: the material’s factor is used');
    R.previewBox.replaceChildren(body);
    R.previewSize.textContent = p && p.size && !p.error ? `${p.size} × ${p.size} px` : '';
  }
  function onPreviews(m) {
    if (!current(m, m.seq)) return;
    S.previews = m;
    renderPreview();
  }
  function onThumbs(m) {
    if (!current(m, m.seq)) return;
    const urls = m.thumbs || {};
    for (const id of [...S.thumbs.keys()]) if (!urls[id]) S.thumbs.delete(id);
    for (const [id, url] of Object.entries(urls)) {
      const cur = S.thumbs.get(id);
      if (!url) { S.thumbs.delete(id); continue; }
      if (cur && cur.url === url) continue;
      const img = new Image();
      img.onload = () => draw();
      img.src = url;
      S.thumbs.set(id, { url, img });
    }
    S.thumbErrors = m.errors || {};
    renderBanner();
    draw();
  }
  function exportMaps(size) {
    if (!S.doc || !R.exportSize) return;
    const n = clamp(Math.round(Number(size !== undefined ? size : R.exportSize.value)) || S.doc.size, 8, 4096);
    h.send('editor.matgraph.export', { path: S.path, text: text(), size: n });
    R.exportStatus.className = 'matgraph-status muted';
    R.exportStatus.textContent = 'Exporting…';
  }
  function onExported(m) {
    if (m.path !== S.path || !R.exportStatus) return;
    if (m.error) {
      R.exportStatus.className = 'matgraph-status matgraph-error';
      R.exportStatus.textContent = m.error;
      return h.setStatus(m.error, 'error');
    }
    const files = (m.files || []).map(f => f.replace(/^Assets\//, ''));
    R.exportStatus.className = 'matgraph-status muted';
    const count = `${files.length} file${files.length === 1 ? '' : 's'}`;
    R.exportStatus.textContent = `Exported ${count}${m.folder ? ' to ' + m.folder : ''}: ${files.join(', ')}`;
    h.setStatus(`Exported ${count}`);
  }

  // ---------------------------------------------------------------- save

  function save() {
    if (!S.path || !S.doc) return;
    S.saving = text();
    h.send('editor.matgraph.save', { path: S.path, text: S.saving });
  }
  function onSaved(m) {
    if (m.path !== S.path) return;
    if (m.error) return h.setStatus(m.error, 'error');
    if (S.saving !== null) { S.savedText = S.saving; S.fileText = S.saving; }
    h.setStatus(`Saved ${S.path}`);
    renderTitle();
  }

  // ---------------------------------------------------------------- the build

  function build() {
    if (R.root) return;
    const { el } = h;
    R.root = h.$('#matgraph');
    R.tab = h.$('#dock-scene .tab[data-tab="material"]');
    R.title = el('div', { class: 'matgraph-title' });
    R.inspector = el('div', { class: 'matgraph-inspector' });
    R.canvas = el('canvas', { class: 'matgraph-graph', tabindex: '0', 'data-matgraph': 'canvas' });
    R.banner = el('div', { class: 'matgraph-banner', hidden: true });
    R.hint = el('div', { class: 'matgraph-hint', hidden: true });
    const tool = (icon, label, title, onClick) => {
      const b = el('span', { class: 'tbtn', role: 'button', title, html: h.icon(icon) }, label);
      b.addEventListener('click', onClick);
      return b;
    };
    const addBtn = tool('plus', 'Node', 'Add a node (at the view’s centre)', () => {
      const c = S.camera;
      openPalette(R.canvas.clientWidth / 2, R.canvas.clientHeight / 2, c.x, c.y, null);
    });
    const fitBtn = tool('grid', 'Fit', 'Fit the graph in view (F)', fit);
    R.canvasWrap = el('div', { class: 'matgraph-canvas' },
      el('div', { class: 'toolbar' }, addBtn, fitBtn, el('span', { class: 'spacer' }),
        el('span', { class: 'muted' }, 'Right-click or double-click: add · drag a port: link · Space+drag: pan')),
      R.canvas, R.banner, R.hint);
    R.canvas.addEventListener('mousedown', e => { closePalette(); onDown(e); });
    R.canvas.addEventListener('mousemove', e => { if (!drag) onHover(e); });
    R.canvas.addEventListener('dblclick', onDouble);
    R.canvas.addEventListener('wheel', onWheel, { passive: false });
    R.canvas.addEventListener('contextmenu', e => e.preventDefault());
    R.canvas.addEventListener('keydown', onKey);
    R.canvas.addEventListener('keyup', e => { if (e.key === ' ') S.space = false; });
    R.canvas.addEventListener('dragover', e => { if (hasDrop(e)) { e.preventDefault(); e.dataTransfer.dropEffect = 'copy'; } });
    R.canvas.addEventListener('drop', onDrop);
    document.addEventListener('mousemove', e => { if (drag) onMove(e); });
    document.addEventListener('mouseup', e => { if (drag) onUp(e); });
    new ResizeObserver(() => { fitIfFresh(); draw(); }).observe(R.canvas);

    // The preview: a tab per map, its picture (or what it is when not connected), and the export.
    R.tabs = SLOTS.map(slot => {
      const b = el('span', { class: 'tbtn matgraph-tab', role: 'button', title: `The ${slot} map`, 'data-matgraph-tab': slot }, slot);
      b.addEventListener('click', () => { S.tab = slot; renderPreview(); });
      return b;
    });
    R.previewBox = el('div', { class: 'matgraph-preview' });
    R.previewSize = el('span', { class: 'muted matgraph-size' });
    R.exportSize = el('input', { class: 'field matgraph-size-field', type: 'number', min: '8', max: '4096', step: '1',
      title: 'Export size in pixels (the graph’s size by default)', 'data-matgraph': 'export-size', value: String(S.doc ? S.doc.size : 1024) });
    R.exportStatus = el('div', { class: 'matgraph-status muted' });
    const exportBtn = h.actionButton('Export', () => exportMaps(), 'primary');
    exportBtn.dataset.matgraph = 'export';
    const previewCol = el('div', { class: 'matgraph-preview-col' },
      el('div', { class: 'toolbar matgraph-tabs' }, ...R.tabs),
      R.previewBox,
      el('div', { class: 'matgraph-export' }, R.previewSize, el('span', { class: 'spacer' }), el('span', { class: 'muted' }, 'Size'), R.exportSize, exportBtn),
      R.exportStatus);
    R.side = el('div', { class: 'matgraph-side' }, R.title, R.inspector);
    R.root.replaceChildren(R.side, R.canvasWrap, previewCol);
  }

  // ---------------------------------------------------------------- the tab

  function init(helpers) { h = helpers; }

  function shown(on) {
    if (on === S.shown) return;
    S.shown = on;
    if (on) {
      build();
      if (S.path) h.send('editor.matgraph.open', { path: S.path });  // (the engine's path again; its graph follows)
      renderAll();
      fitIfFresh();
      draw();
    } else {
      closePalette();
      clearTimeout(S.timer);
      if (S.path) h.send('editor.matgraph.close');
    }
  }
  // A graph opened from the Project panel.
  function open(path) {
    if (S.path !== path) resetFor(path);
    if (S.shown) h.send('editor.matgraph.open', { path });
    else h.showTab('scene', 'material');  // (shown() sends the open)
  }
  // The engine's show: the tab opens on the graph (a new graph's text follows the open).
  function onShow(m) {
    if (m.path !== S.path) return open(m.path);
    h.showTab('scene', 'material');
  }
  // The graph after an open (its text: the file's), or a compile's answer (errors, for its seq).
  function onGraph(m) {
    if (m.library) S.library = new Map(m.library.map(s => [s.type, s]));
    if (m.path !== S.path || (m.seq !== undefined && m.seq !== 0 && m.seq !== S.seq)) return;
    if (m.text !== undefined) {
      if (!S.doc || (m.text !== S.fileText && !dirty())) {
        if (!loadText(m.text)) return;
      }
      compile();  // the previews and thumbnails of the document
    }
    S.errors = m.errors || [];
    renderAll();
    draw();
  }

  // Scripts (tests): the canvas's edits by name, from editor.matgraph.do {op, ...}; each runs as the
  // mouse's does (so undo covers it).
  function run(m) {
    if (!S.doc) return;
    const c = S.camera;
    switch (m.op) {
      case 'add': addNode(m.nodeType, m.at ? m.at[0] : c.x, m.at ? m.at[1] : c.y, null, m.as); break;
      case 'link': tryLink(m.from, m.out, m.to, m.in); break;
      case 'unlink': change(() => { S.doc.links = S.doc.links.filter(l => !(l.to === m.to && l.in === m.in)); }); break;
      case 'set': change(() => {
        const o = m.node === 'graph' ? S.doc : nodeOf(m.node);
        if (o) setPath(o, String(m.path).split('.'), m.value);
      }); break;
      case 'select': S.selected = new Set(m.keys || []); renderSide(); draw(); break;
      case 'delete': S.selected = new Set(m.keys || []); deleteSelected(); break;
      case 'undo': undo(); break;
      case 'redo': redo(); break;
      case 'save': save(); break;
      case 'tab': if (SLOTS.includes(m.tab)) { S.tab = m.tab; renderPreview(); } break;
      case 'export': exportMaps(m.size); break;
    }
  }

  function probe() {
    const d = S.doc;
    const errorNodes = [...new Set(S.errors.filter(e => e.node).map(e => e.node))];
    return {
      matgraphShown: S.shown,
      matgraphPath: S.path,
      matgraphNodes: d ? d.nodes.length : 0,
      matgraphLinks: d ? d.links.length : 0,
      matgraphErrors: S.errors.length,
      matgraphErrorNodes: errorNodes.join(' '),
      matgraphDirty: dirty(),
      matgraphUndo: S.undo.length,
      matgraphRedo: S.redo.length,
      matgraphThumbs: d ? d.nodes.filter(n => (S.thumbs.get(n.id) || {}).url).length : 0,
      matgraphPreviews: S.previews && S.previews.maps ? SLOTS.filter(s => S.previews.maps[s]).length : 0,
      matgraphTab: S.tab,
      matgraphSaved: !!d && text() === S.savedText,
    };
  }

  const active = () => S.shown && !!S.doc;
  return { init, shown, open, onShow, onGraph, onPreviews, onThumbs, onSaved, onExported, run, probe, active, undo, redo, save };
})();
