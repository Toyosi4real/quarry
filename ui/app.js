(() => {
'use strict';

// ---------- small helpers ----------
const $ = (s) => document.querySelector(s);
const build = (create) => (tag, attrs, ...kids) => {
  const el = create(tag);
  for (const [k, v] of Object.entries(attrs || {})) {
    if (v === false || v == null) continue;
    if (k === 'class') el.setAttribute('class', v);
    else if (k.startsWith('on')) el.addEventListener(k.slice(2), v);
    else if (k === 'value' || k === 'checked' || k === 'disabled' || k === 'selected' || k === 'hidden') el[k] = v;
    else el.setAttribute(k, v === true ? '' : v);
  }
  for (const kid of kids.flat(Infinity)) {
    if (kid === false || kid == null) continue;
    el.append(kid instanceof Node ? kid : document.createTextNode(String(kid)));
  }
  return el;
};
const h = build((t) => document.createElement(t));
const s = build((t) => document.createElementNS('http://www.w3.org/2000/svg', t));
const icon = (d) => s('svg', { viewBox: '0 0 24 24', 'aria-hidden': 'true' }, d.map((p) => s('path', { d: p })));
const int = (n) => Math.round(n).toLocaleString('en-US');
const bytes = (n) => n < 1024 ? `${n} B` : n < 1048576 ? `${(n / 1024).toFixed(1)} KB` : n < 1073741824 ? `${(n / 1048576).toFixed(1)} MB` : `${(n / 1073741824).toFixed(2)} GB`;
const micros = (us) => us < 1000 ? `${Math.round(us)} µs` : us < 1e6 ? `${(us / 1000).toFixed(us < 10000 ? 2 : 1)} ms` : `${(us / 1e6).toFixed(2)} s`;
const css = (name) => getComputedStyle(document.documentElement).getPropertyValue(name).trim();
const label = (k) => k.replace(/_/g, ' ');
// The start of a long text, not ending inside a character.
const clip = (t, n) => t.length > n ? `${t.slice(0, n).replace(/[\ud800-\udbff]$/, '').trimEnd()}…` : t;
const LONG_TEXT = 600;
const shown = (k, v) => typeof v === 'number' ? (k === 'price' ? `$${v.toLocaleString('en-US', { minimumFractionDigits: 2, maximumFractionDigits: 2 })}` : Number.isInteger(v) ? String(v) : String(+v.toFixed(3))) : typeof v === 'boolean' ? (v ? 'yes' : 'no') : v === null ? 'none' : Array.isArray(v) ? v.map((x) => shown(k, x)).join(', ') : typeof v === 'object' ? JSON.stringify(v) : String(v);

const state = {
  meta: null, collections: [], current: localStorage.getItem('quarry-collection') || '',
  key: sessionStorage.getItem('quarry-key') || '',
  q: { text: '', mode: 'hybrid', alpha: 0.5, k: 10, ef: 64, filters: {}, like: null },
  facets: null, map: null, result: null, group: -1, hot: null, facetsFor: '', lastError: '',
  open: new Set(), whole: new Set(), compare: [],
};

async function api(path, opts = {}) {
  const headers = { ...(opts.body ? { 'Content-Type': 'application/json' } : {}), ...(state.key ? { Authorization: `Bearer ${state.key}` } : {}) };
  let res;
  try { res = await fetch(path, { method: opts.method || (opts.body ? 'POST' : 'GET'), headers, body: opts.body ? JSON.stringify(opts.body) : undefined }); } catch (e) { showOffline(); throw new Error('The server cannot be reached.'); }
  let data = null;
  try { data = await res.json(); } catch (e) { /* not JSON */ }
  if (res.status === 401) { showKeyPrompt(); throw new Error('This server needs a key.'); }
  if (res.status === 403 && state.meta && state.meta.role === 'read') throw new Error('The key this console is signed in with is read-only, so it cannot do that. Sign in with a read-write key on the Admin page.');
  if (!res.ok) throw new Error((data && data.error) || `Request failed (${res.status})`);
  return data;
}

// ---------- banner: key prompt and sample loading ----------
function showKeyPrompt() {
  const b = $('#banner');
  if (b.dataset.kind === 'key') return;
  b.dataset.kind = 'key'; b.className = 'banner bad'; b.hidden = false;
  const input = h('input', { type: 'password', placeholder: 'API key', 'aria-label': 'API key', autocomplete: 'off' });
  const go = () => { state.key = input.value.trim(); sessionStorage.setItem('quarry-key', state.key); b.hidden = true; b.dataset.kind = ''; boot(); };
  input.addEventListener('keydown', (e) => { if (e.key === 'Enter') go(); });
  b.replaceChildren(h('span', {}, state.key ? 'That key was not accepted. Enter an API key to continue.' : 'This server needs an API key. Enter one to continue.'), input, h('button', { class: 'primary', type: 'button', onclick: go }, 'Sign in'));
  input.focus();
}
// Looks for the server until it answers, then carries on where it was.
function showOffline() {
  const b = $('#banner');
  if (b.dataset.kind === 'offline') return;
  b.dataset.kind = 'offline'; b.className = 'banner bad'; b.hidden = false;
  b.replaceChildren(h('span', { class: 'spin' }), h('span', { role: 'alert' }, 'The Quarry server cannot be reached. This page carries on as soon as it is back.'));
  const look = async () => {
    try { await fetch('/api/meta'); } catch (e) { setTimeout(look, 2000); return; }
    b.hidden = true; b.dataset.kind = ''; boot();
  };
  setTimeout(look, 2000);
}
function showLoading(count, target) {
  const b = $('#banner');
  if (b.dataset.kind === 'key' || b.dataset.kind === 'offline') return;
  // Once it has finished, a lower count means documents were deleted since.
  if (target && count >= target) state.demoDone = true;
  if (!target || count >= target || state.demoDone) { if (b.dataset.kind === 'load') { b.hidden = true; b.dataset.kind = ''; } return; }
  b.dataset.kind = 'load'; b.className = 'banner'; b.hidden = false;
  b.replaceChildren(h('span', { class: 'spin' }), h('span', {}, `Loading the sample catalogue: ${int(count)} of ${int(target)} products indexed. You can search already.`),
    h('div', { class: 'progress' }, h('i', { style: `width:${(100 * count / target).toFixed(1)}%` })));
}

// A block of code with a button that copies it.
async function copyText(button, text, el) {
  const was = button.textContent;
  try { await navigator.clipboard.writeText(text); button.textContent = 'Copied'; } catch (e) {   // only allowed over HTTPS and on this machine
    const r = document.createRange(); r.selectNodeContents(el); getSelection().removeAllRanges(); getSelection().addRange(r);
    button.textContent = 'Selected: press copy';
  }
  setTimeout(() => { button.textContent = was; }, 2500);
}
function codeBlock(code) {
  const pre = h('pre', {}, code), button = h('button', { type: 'button', class: 'ghost', onclick: () => copyText(button, code, pre) }, 'Copy');
  return h('div', { class: 'code' }, pre, button);
}

// ---------- collections ----------
const forgetResults = () => { state.q.filters = {}; state.q.like = null; state.result = null; state.group = -1; state.lastError = ''; };
// Whether this server follows another, which is then where changes are made.
const isReplica = () => !!(state.meta && state.meta.replica);
const currentStats = () => state.collections.find((c) => c.name === state.current) || null;
async function loadCollections() {
  const data = await api('/api/collections');
  state.collections = data.collections;
  if (!currentStats()) {   // it was deleted, here or elsewhere: its results and filters go with it
    state.current = state.collections.length ? state.collections[0].name : '';
    forgetResults();
  }
  const sel = $('#collection');
  sel.replaceChildren(...(state.collections.length ? state.collections.map((c) => h('option', { value: c.name, selected: c.name === state.current }, `${c.name} · ${int(c.count)}`)) : [h('option', { value: '' }, 'No collections yet')]));
  sel.disabled = !state.collections.length;
  const cat = state.collections.find((c) => c.name === 'catalogue');
  showLoading(cat ? cat.count : 0, state.meta && state.meta.demo ? state.meta.demo_target : 0);
  return state.collections;
}
async function loadFacetsAndMap(force) {
  const c = currentStats();
  const sig = c ? `${c.name}:${c.count}` : '';
  if (!c) { state.facets = null; state.map = null; state.facetsFor = ''; return; }
  if (!force && sig === state.facetsFor) return;
  state.facetsFor = sig;
  if (!c.count) { state.facets = {}; state.map = { points: [], groups: [] }; return; }
  const [facets, map] = await Promise.all([api(`/api/collections/${c.name}/facets`), api(`/api/collections/${c.name}/map?n=1500`)]);
  state.facets = facets; state.map = map;
}

// ---------- search view ----------
const EXAMPLES = ['noise cancelling headphones for long flights', 'wireles hedphones', 'quiet mechanical keyboard', '4K monitor with USB-C', 'robot vacuum', 'standing desk bamboo'];
let searchTimer = 0, searchSeq = 0;

function filterJson() {
  const out = {};
  for (const [field, f] of Object.entries(state.q.filters)) {
    if (f.eq !== undefined && f.eq !== '') out[field] = f.type === 'boolean' ? f.eq === 'true' : f.eq;
    const range = {};
    if (f.min !== undefined && f.min !== '' && !Number.isNaN(+f.min)) range.gte = +f.min;
    if (f.max !== undefined && f.max !== '' && !Number.isNaN(+f.max)) range.lte = +f.max;
    if (Object.keys(range).length) out[field] = range;
  }
  return out;
}
// A collection of the caller's own vectors has nothing to turn typed text into
// one, so its text can only be searched by keyword.
const wordsOnly = () => { const c = currentStats(); return !!c && c.embedder === 'none'; };
function requestBody() {
  const q = state.q, mode = wordsOnly() ? 'keyword' : q.mode;
  const body = q.like ? { like: q.like.id, k: q.k, explain: true } : { text: q.text.trim(), mode, k: q.k, explain: true };
  if (q.like || mode !== 'keyword') body.ef = q.ef;
  if (!q.like && mode === 'hybrid') body.alpha = q.alpha;
  const f = filterJson();
  if (Object.keys(f).length) body.filter = f;
  return body;
}
const LIKE_ICON = ['M15 9a6 6 0 1 1-12 0 6 6 0 0 1 12 0z', 'M21 15a6 6 0 1 1-12 0 6 6 0 0 1 12 0z'];
function likeThis(hit) {
  state.q.like = { id: hit.id, text: clip(hit.text || '', 90) };
  render(); scheduleSearch(0);
  scrollTo({ top: 0, behavior: matchMedia('(prefers-reduced-motion: reduce)').matches ? 'auto' : 'smooth' });
  const back = document.querySelector('.liked button'); if (back) back.focus({ preventScroll: true });
}
function scheduleSearch(delay = 160) { clearTimeout(searchTimer); searchTimer = setTimeout(runSearch, delay); }
// Keeps the address in step with the search, so it can be reloaded, bookmarked
// or sent to someone.
function rememberSearch(collection) {
  if (route() !== 'search') return;
  const q = state.q, filter = filterJson(), p = new URLSearchParams({ in: collection });
  if (q.text.trim()) p.set('q', q.text.trim());
  if (q.mode !== 'hybrid') p.set('mode', q.mode);
  if (q.k !== 10) p.set('k', q.k);
  if (q.alpha !== 0.5 && q.mode === 'hybrid' && !q.like) p.set('alpha', q.alpha);
  if (q.ef !== 64) p.set('ef', q.ef);
  if (q.like) p.set('like', q.like.id);
  if (Object.keys(filter).length) p.set('filter', JSON.stringify(filter));
  history.replaceState(null, '', `#/search?${p}`);
}
// The other way round: fills in the search from the address.
function recallSearch(params) {
  const q = state.q;
  if (params.get('q')) q.text = params.get('q');
  if (['hybrid', 'vector', 'keyword'].includes(params.get('mode'))) q.mode = params.get('mode');
  if (['5', '10', '20', '50'].includes(params.get('k'))) q.k = +params.get('k');
  const number = (name, lo, hi) => { const v = parseFloat(params.get(name)); return v >= lo && v <= hi ? v : null; };
  q.alpha = number('alpha', 0, 1) ?? q.alpha; q.ef = number('ef', 8, 512) ?? q.ef;
  if (params.get('like')) q.like = { id: params.get('like'), text: '' };
  let filter = null;
  try { filter = JSON.parse(params.get('filter')); } catch (e) { /* a damaged link: search without it */ }
  for (const [field, want] of Object.entries(filter || {})) {
    const f = (state.facets || {})[field];
    if (!f) continue;
    q.filters[field] = want && typeof want === 'object' ? { type: f.type, min: want.gte === undefined ? '' : String(want.gte), max: want.lte === undefined ? '' : String(want.lte) } : { type: f.type, eq: String(want) };
  }
}
async function runSearch() {
  const c = currentStats();
  const seq = ++searchSeq;
  if (!c || !(state.q.like || state.q.text.trim())) {
    if (c && route() === 'search') history.replaceState(null, '', '#/search');
    state.result = null; state.lastError = ''; paintResults(); return; }
  try {
    const r = await api(`/api/collections/${c.name}/search`, { body: requestBody() });
    if (seq !== searchSeq) return;
    rememberSearch(c.name);
    state.result = r; state.lastError = '';
  } catch (e) {
    if (seq !== searchSeq) return;
    state.result = null; state.lastError = e.message;
  }
  paintResults();
}

function viewSearch() {
  const c = currentStats();
  if (!c) return h('div', { class: 'card empty' }, h('b', {}, 'No collections yet'), 'Create one on the Collections page, or start the server with --demo to load a sample catalogue.');
  const q = state.q;
  const input = h('input', { type: 'text', id: 'q', value: q.text, placeholder: `Search ${int(c.count)} documents in ${c.name}`, 'aria-label': 'Search text', autocomplete: 'off', spellcheck: 'false',
    oninput: (e) => { q.text = e.target.value; if (q.like) { q.like = null; render(); } scheduleSearch(); }, onkeydown: (e) => { if (e.key === 'Enter') scheduleSearch(0); } });
  const lit = q.like ? '' : wordsOnly() ? 'keyword' : q.mode;
  const modes = [['hybrid', 'Hybrid'], ['vector', 'Vector'], ['keyword', 'Keyword']];
  const seg = h('div', { class: 'seg', role: 'group', 'aria-label': 'Search mode' }, modes.map(([m, name]) => h('button', { type: 'button', class: lit === m ? 'on' : '', 'aria-pressed': String(lit === m), disabled: wordsOnly() && m !== 'keyword',
    onclick: () => { q.mode = m; q.like = null; render(); scheduleSearch(0); } }, name)));
  const slider = (name, min, max, step, value, show, set, title) => {
    const out = h('output', { class: 'mono' }, show(value));
    return h('label', { class: 'field', title }, name, h('input', { type: 'range', min, max, step, value, oninput: (e) => { const v = +e.target.value; set(v); out.textContent = show(v); scheduleSearch(60); } }), out);
  };
  const controls = h('div', { class: 'controls' }, seg,
    lit === 'hybrid' && slider('Balance', 0, 1, 0.05, q.alpha, (v) => v === 0.5 ? 'even' : v > 0.5 ? `${Math.round(v * 100)}% vector` : `${Math.round((1 - v) * 100)}% keyword`, (v) => { q.alpha = v; }, 'How much the vector ranking counts against the keyword ranking'),
    lit !== 'keyword' && slider('Effort (ef)', 8, 512, 8, q.ef, (v) => String(v), (v) => { q.ef = v; }, 'How many candidates the graph search keeps: higher is more accurate and slower'),
    h('label', { class: 'field' }, 'Results', h('select', { onchange: (e) => { q.k = +e.target.value; scheduleSearch(0); } }, [5, 10, 20, 50].map((n) => h('option', { value: n, selected: q.k === n }, n)))));

  const facets = state.facets || {};
  const filterEls = Object.entries(facets).map(([field, f]) => {
    const cur = q.filters[field] || (q.filters[field] = { type: f.type });
    const id = `f-${field}`;
    if (f.type === 'number') {
      const num = (key, ph) => h('input', { type: 'number', placeholder: ph, value: cur[key] ?? '', 'aria-label': `${label(field)} ${key === 'min' ? 'at least' : 'at most'}`, oninput: (e) => { cur[key] = e.target.value; scheduleSearch(); } });
      return h('div', { class: 'f' }, h('label', {}, label(field)), h('div', { class: 'range' }, num('min', String(Math.floor(f.min))), h('span', { class: 'muted' }, 'to'), num('max', String(Math.ceil(f.max)))));
    }
    // Too many values for a menu: type one, with the commonest suggested.
    if (f.more) return h('div', { class: 'f' }, h('label', { for: id }, label(field)),
      h('input', { type: 'text', id, list: `${id}-values`, value: cur.eq || '', placeholder: 'Exact value', autocomplete: 'off', oninput: (e) => { cur.eq = e.target.value; scheduleSearch(); } }),
      h('datalist', { id: `${id}-values` }, f.values.map((v) => h('option', { value: v.value }, `${int(v.count)} documents`))));
    return h('div', { class: 'f' }, h('label', { for: id }, label(field)), h('select', { id, onchange: (e) => { cur.eq = e.target.value; scheduleSearch(0); } },
      h('option', { value: '' }, 'Any'), f.values.map((v) => h('option', { value: v.value, selected: cur.eq === v.value }, f.type === 'boolean' ? (v.value === 'true' ? 'Yes' : 'No') : `${clip(v.value, 60)} (${int(v.count)})`))));
  }).filter(Boolean);
  const examples = c.name === 'catalogue' ? h('div', { class: 'chips' }, EXAMPLES.map((t) => h('button', { type: 'button', class: 'chip', onclick: () => { q.text = t; $('#q').value = t; if (q.like) { q.like = null; render(); } scheduleSearch(0); } }, t))) : null;

  const left = h('div', {},
    h('div', { class: 'card query' },
      h('div', { class: 'query-row' }, h('div', { class: 'box' }, icon(['M21 21l-4.3-4.3', 'M10.5 18a7.5 7.5 0 1 1 0-15 7.5 7.5 0 0 1 0 15z']), input), h('button', { class: 'primary', type: 'button', onclick: () => { if (q.like) { q.like = null; render(); } scheduleSearch(0); } }, 'Search')),
      q.like && h('div', { class: 'liked', role: 'status' }, icon(LIKE_ICON), h('span', {}, 'Documents like ', h('b', { class: 'mono' }, q.like.id), q.like.text && h('span', { class: 'muted' }, ` ${q.like.text}`)),
        h('button', { type: 'button', class: 'link', onclick: () => { q.like = null; render(); scheduleSearch(0); $('#q').focus(); } }, q.text.trim() ? 'Back to the search' : 'Clear')),
      controls, examples,
      wordsOnly() && !q.like && h('p', { class: 'muted small' }, 'The vectors in this collection came with the documents, so text typed here is matched by keyword. “More like this” on a result searches by vector.'),
      filterEls.length ? h('div', { class: 'filters' }, filterEls, h('div', { class: 'f', id: 'clear-filters', hidden: true }, h('label', {}, '\u00a0'), h('button', { type: 'button', class: 'ghost', onclick: () => { q.filters = {}; render(); scheduleSearch(0); } }, 'Clear filters'))) : null),
    h('div', { id: 'status', class: 'status', role: 'status' }), h('div', { id: 'compare' }), h('div', { id: 'hits', class: 'hits' }), h('div', { id: 'request', style: 'margin-top:16px' }));

  const groups = (state.map && state.map.groups) || [];
  const side = h('aside', { class: 'side' },
    h('div', { class: 'card' },
      h('div', { class: 'card-head' }, h('h2', {}, 'Vector map'), h('span', { class: 'muted small' }, state.map ? `${int(state.map.points.length)} sampled` : '')),
      h('div', { class: 'map-wrap' }, h('canvas', { id: 'map', role: 'img', 'aria-label': 'Scatter plot of sampled document vectors with the query and results marked' })),
      groups.length ? h('div', { class: 'legend' }, h('span', { class: 'muted small', style: 'align-self:center;margin-right:4px' }, `Highlight ${label(state.map.group_field)}`),
        groups.map((g, i) => h('button', { type: 'button', class: `chip${state.group === i ? ' on' : ''}`, 'aria-pressed': String(state.group === i), onclick: () => { state.group = state.group === i ? -1 : i; render(); } }, g))) : null,
      h('p', { class: 'caption muted small' }, `Each dot is a document, placed by the two directions in which the vectors differ most. Documents with ${(currentStats() || {}).embedder === 'hash' ? 'similar wording' : 'similar vectors'} sit together. Blue rings are the current results; the amber diamond is your query.`)));
  queueMicrotask(() => { paintResults(); wireMap(); });
  return h('div', { class: 'search-grid' }, left, side);
}

function paintResults() {
  const status = $('#status'), hits = $('#hits'), req = $('#request'), cmp = $('#compare');
  if (!status) return;
  const r = state.result;
  const clear = $('#clear-filters');
  if (clear) clear.hidden = !Object.keys(filterJson()).length;
  cmp.replaceChildren();
  if (state.lastError) {
    status.replaceChildren(h('span', { class: 'error' }, state.lastError)); hits.replaceChildren(); req.replaceChildren(); drawMap(); return;
  }
  if (!r) {
    status.replaceChildren();
    hits.replaceChildren(h('div', { class: 'card empty' }, h('b', {}, 'Type a query to search'), 'Hybrid mode blends two rankings: one by closeness of vectors, one by exact keywords.'));
    req.replaceChildren(); drawMap(); return;
  }
  const planText = planName(r.plan);
  status.replaceChildren(h('b', {}, `${r.hits.length} result${r.hits.length === 1 ? '' : 's'}`),
    h('span', {}, r.matched < r.total ? `from ${int(r.matched)} of ${int(r.total)} that pass the filters` : `from ${int(r.total)} documents`),
    h('span', { class: 'pill plain', title: 'How the engine answered this query' }, planText), h('span', { class: 'pill mono' }, micros(r.took_us)));
  if (!r.hits.length) {
    hits.replaceChildren(h('div', { class: 'card empty' }, h('b', {}, 'Nothing matched'), r.matched === 0 ? 'No documents pass these filters.' : r.mode === 'keyword' ? 'No document contains these exact words. Vector or hybrid mode tolerates typos and partial words.' : 'Try different words.'));
  } else {
    const sig = r.hits.map((x) => x.id).join('|'), fresh = sig !== paintResults.last;
    paintResults.last = sig;
    // Panels and the comparison follow a result while it stays on the page.
    const present = new Set(r.hits.map((x) => x.id));
    for (const kept of [state.open, state.whole]) for (const id of [...kept]) if (!present.has(id)) kept.delete(id);
    state.compare = state.compare.filter((id) => present.has(id));
    const toggle = (i, kind, change) => () => { change(); paintResults(); const b = document.querySelector(`[data-${kind}="${i}"]`); if (b) b.focus(); };
    const picked = state.compare.map((id) => r.hits.findIndex((x) => x.id === id));
    if (picked.length) cmp.replaceChildren(compareCard(r, picked, toggle));
    hits.replaceChildren(...r.hits.map((hit, i) => {
      const v = hit.vector, k = hit.keyword, e = hit.explain, f = e && e.fusion;
      const vw = f ? f.vector.contribution : 0, kw = f ? f.keyword.contribution : 0;
      const tot = (vw + kw) || 1;
      const open = !!e && state.open.has(hit.id), comparing = state.compare.includes(hit.id);
      const words = open && e.keyword ? new Map(e.keyword.terms.filter((t) => t.tf > 0).map((t) => [t.term, t.score])) : null;
      const text = state.whole.has(hit.id) ? hit.text : clip(hit.text || '', LONG_TEXT);
      return h('article', { class: `card hit${fresh ? ' fresh' : ''}${open ? ' open' : ''}${comparing ? ' picked' : ''}`, style: `animation-delay:${Math.min(i, 12) * 18}ms`, onmouseenter: () => { state.hot = hit.id; drawMap(); }, onmouseleave: () => { state.hot = null; drawMap(); } },
        h('div', { class: 'n' }, String(i + 1).padStart(2, '0')),
        h('div', {},
          h('div', { class: 'text' }, text ? (words && words.size ? markWords(text, words) : text) : h('span', { class: 'muted' }, '(no text stored)')),
          h('div', { class: 'meta' }, Object.entries(hit.meta || {}).map(([key, val]) => h('span', { class: 'tag' }, `${label(key)} `, h('b', {}, clip(shown(key, val), 160))))),
          h('div', { class: 'why' },
            f && h('span', { class: 'bar', title: `Share of this result's score from each ranking: ${Math.round(100 * vw / tot)}% vector, ${Math.round(100 * kw / tot)}% keyword` }, h('i', { class: 'v', style: `width:${100 * vw / tot}%` }), h('i', { class: 'k', style: `width:${100 * kw / tot}%` })),
            v ? h('span', { class: 'pill vec' }, `Vector #${v.rank} · ${v.similarity.toFixed(3)}`) : r.mode === 'hybrid' && h('span', { class: 'muted' }, 'not in vector top list'),
            k ? h('span', { class: 'pill kw' }, `Keyword #${k.rank} · ${k.score.toFixed(2)}`) : r.mode === 'hybrid' && h('span', { class: 'muted' }, 'no keyword match'),
            h('span', { class: 'id' }, hit.id)),
          h('div', { class: 'acts' },
            e && h('button', { type: 'button', class: `link${open ? ' on' : ''}`, 'data-why': i, 'aria-expanded': String(open), 'aria-controls': `why-${i}`,
              onclick: toggle(i, 'why', () => { if (open) state.open.delete(hit.id); else state.open.add(hit.id); }) },
              icon(['M6 9l6 6 6-6']), open ? 'Hide explanation' : 'Why this result?'),
            r.hits.length > 1 && h('button', { type: 'button', class: `link${comparing ? ' on' : ''}`, 'data-cmp': i, 'aria-pressed': String(comparing), title: 'Put two results side by side',
              onclick: toggle(i, 'cmp', () => { state.compare = comparing ? state.compare.filter((id) => id !== hit.id) : [...state.compare, hit.id].slice(-2); }) },
              icon(['M8 4v16', 'M16 4v16', 'M4 8h4', 'M16 16h4']), comparing ? 'Comparing' : 'Compare'),
            (hit.text || '').length > LONG_TEXT && h('button', { type: 'button', class: 'link', 'data-whole': i, 'aria-expanded': String(text === hit.text),
              onclick: toggle(i, 'whole', () => { if (text === hit.text) state.whole.delete(hit.id); else state.whole.add(hit.id); }) },
              icon(['M6 9l6 6 6-6']), text === hit.text ? 'Show less' : `Show all ${int(hit.text.length)} characters`),
            h('button', { type: 'button', class: 'link', title: 'Find the documents whose vectors are nearest to this one', onclick: () => likeThis(hit) }, icon(LIKE_ICON), 'More like this')),
          open && explainPanel(r, hit, i)));
    }));
  }
  const c = currentStats();
  const curl = `curl -s ${location.origin}/api/collections/${c ? c.name : ''}/search \\\n  -H 'Content-Type: application/json'${state.key ? " \\\n  -H 'Authorization: Bearer <key>'" : ''} \\\n  -d '${JSON.stringify(requestBody()).replace(/'/g, "'\\''")}'`;
  req.replaceChildren(h('details', {}, h('summary', {}, 'Show this search as an API request'), codeBlock(curl)));
  drawMap();
}

// ---------- why this result ----------
const planName = (plan) => ({ graph: 'graph search', exact: 'exact scan of filtered documents', keyword: 'keyword index', none: 'nothing to search' }[plan] || plan);
const ordinal = (n) => { const t = n % 100, o = n % 10; return `${n}${t >= 11 && t <= 13 ? 'th' : o === 1 ? 'st' : o === 2 ? 'nd' : o === 3 ? 'rd' : 'th'}`; };
const sentence = (t) => `${t.charAt(0).toUpperCase()}${t.slice(1)}.`;
const share = (x, of) => `${Math.max(0, Math.min(100, 100 * x / (of || 1))).toFixed(1)}%`;
// A run of letters and digits, then its stretches written with and without
// spaces between words. Keep in step with separates() and unspaced() in src/text.hpp.
const WORD = /[^\x00-\x2f\x3a-\x40\x5b-\x60\x7b-\xa9\xab\xac\xae-\xb1\xb4\xb6-\xb8\xbb\xbf\xd7\xf7\u2000-\u200b\u200e-\u205f\u2061-\u206f\u20a0-\u20cf\u2190-\u2bff\u3000-\u3004\u3008-\u3020\u3030\u30fb\ufe10-\ufe1f\ufe30-\ufe6f\uff01-\uff0f\uff1a-\uff20\uff3b-\uff40\uff5b-\uff65\ufffd]+/gu;
const STRETCH = /[\u3040-\u30ff\u3400-\u4dbf\u4e00-\u9fff\uf900-\ufaff\u{20000}-\u{3134f}]+|[^\u3040-\u30ff\u3400-\u4dbf\u4e00-\u9fff\uf900-\ufaff\u{20000}-\u{3134f}]+/gu;
const foldCase = (w) => w.replace(/[\u00ad\u200c\u200d\u2060\ufeff\ufe00-\ufe0f]/g, '').replace(/[\uff01-\uff5e]/g, (ch) => String.fromCharCode(ch.charCodeAt(0) - 0xfee0))
  .replace(/\u0130/g, 'i').toLowerCase().replace(/\u03c2/g, '\u03c3').replace(/\u017f/g, 's');
// Splits text the way the engine does, so the words marked are the words scored.
function markWords(text, words) {
  const out = [];
  let last = 0;
  const mark = (from, to, terms) => {
    if (from > last) out.push(text.slice(last, from));
    const adds = terms.map((t) => `"${t}" adds ${words.get(t).toFixed(2)}`).join(', ');
    out.push(h('mark', { title: `${adds} to the keyword score` }, text.slice(from, to)));
    last = to;
  };
  for (const run of text.matchAll(WORD)) for (const m of run[0].matchAll(STRETCH)) {
    const at = run.index + m.index, chars = [...m[0]];
    if (!/[\u3040-\u30ff\u3400-\u4dbf\u4e00-\u9fff\uf900-\ufaff\u{20000}-\u{3134f}]/u.test(chars[0])) {
      const term = foldCase(m[0]);
      if (words.has(term)) mark(at, at + m[0].length, [term]);
      continue;
    }
    // Indexed as overlapping pairs: pairs that touch are marked as one stretch.
    let pos = at, from = -1, to = -1, terms = [];
    chars.forEach((ch, i) => {
      const pair = chars.length === 1 ? ch : i + 1 < chars.length ? ch + chars[i + 1] : '';
      if (pair && words.has(pair)) {
        if (from < 0) from = pos;
        to = pos + pair.length;
        if (!terms.includes(pair)) terms.push(pair);
      } else if (from >= 0 && pos + ch.length >= to) { mark(from, to, terms); from = -1; terms = []; }
      pos += ch.length;
    });
    if (from >= 0) mark(from, to, terms);
  }
  out.push(text.slice(last));
  return out;
}
const meter = (cls, fraction) => h('span', { class: 'meter' }, h('i', { class: cls, style: `width:${share(fraction, 1)}` }));

function explainPanel(r, hit, i) {
  const e = hit.explain, f = e.fusion, v = e.vector, k = e.keyword, x = r.explain || {};
  const tot = f ? (f.vector.contribution + f.keyword.contribution) || 1 : 1;
  const part = (name, cls, p) => h('div', { class: `sum-row ${cls}` },
    h('span', { class: 'who' }, h('i', { class: 'dot' }), name),
    h('span', { class: `how${p.rank ? ' mono' : ''}` }, p.rank ? [`61 ÷ (60 + ${p.rank}) = ${p.reciprocal.toFixed(3)}`, h('span', { class: 'x' }, ` × ${p.weight.toFixed(2)}`)] : 'Not in this list, so it adds nothing.'),
    meter(cls, p.contribution),
    h('b', { class: 'mono', title: String(p.contribution) }, p.contribution.toFixed(4)));
  const sum = f && h('div', { class: 'sum' },
    h('div', { class: 'section-title' }, 'How the score adds up'),
    part('Vector rank', 'v', f.vector), part('Keyword rank', 'k', f.keyword),
    h('div', { class: 'sum-row total' },
      h('span', { class: 'who' }, 'Score'),
      h('span', { class: 'how muted' }, `${Math.round(100 * f.vector.contribution / tot)}% from vectors, ${Math.round(100 * f.keyword.contribution / tot)}% from keywords`),
      h('span', { class: 'meter' }, h('i', { class: 'v', style: `width:${share(f.vector.contribution, 1)}` }), h('i', { class: 'k', style: `width:${share(f.keyword.contribution, 1)}` })),
      h('b', { class: 'mono', title: String(hit.score) }, hit.score.toFixed(4))),
    h('p', { class: 'muted small' }, `Each ranking gives 61 ÷ (60 + rank), so first place is worth 1. The balance weights the two: ${f.vector.weight.toFixed(2)} for vectors, ${f.keyword.weight.toFixed(2)} for keywords.`));

  const how = x.plan === 'exact' ? 'exact scan' : 'graph search';
  const vec = v && h('section', { class: 'ex-box' },
    h('div', { class: 'ex-head' }, h('span', { class: 'pill vec' }, 'Vector'), h('b', { class: 'mono' }, v.similarity.toFixed(4)), h('span', { class: 'muted small' }, `${v.metric} similarity`)),
    v.metric === 'cosine' && meter('v', v.similarity),
    h('p', {}, v.rank ? [h('b', {}, ordinal(v.rank)), ` closest of the ${int(v.candidates)} candidates the ${how} returned.`] : `Not among the ${int(v.candidates)} closest the ${how} returned.`),
    h('p', { class: 'muted small' }, `Distance from the query ${v.distance.toFixed(4)}. ${f ? 'Only the position counts towards the score, not the distance itself.' : 'In vector mode this similarity is the score.'}`));

  const top = k ? Math.max(...k.terms.map((t) => t.score), 1e-9) : 1;
  const kw = k && h('section', { class: 'ex-box' },
    h('div', { class: 'ex-head' }, h('span', { class: 'pill kw' }, 'Keywords'), h('b', { class: 'mono' }, k.score.toFixed(2)), h('span', { class: 'muted small' }, k.rank ? `BM25 · ${ordinal(k.rank)} of ${int(k.candidates)}` : k.matched_terms ? `BM25 · outside the top ${int(k.candidates)}` : 'BM25'),
      h('span', { class: 'muted small count' }, `${k.matched_terms} of ${k.terms.length} query words found`)),
    h('div', { class: 'terms' }, k.terms.slice().sort((a, b) => b.score - a.score || (a.term < b.term ? -1 : 1)).map((t) => h('div', { class: `term${t.tf ? '' : ' miss'}` },
      h('span', { class: 'qword mono' }, t.term),
      h('span', { class: 'muted small' }, t.tf ? `${t.tf}× here · in ${int(t.df)} of ${int(k.documents)} documents` : t.df ? `not in this document · in ${int(t.df)} others` : 'in no document'),
      t.tf ? meter('k', t.score / top) : h('span', { class: 'meter' }),
      h('b', { class: 'mono', title: t.tf ? `rarity weight ${t.idf.toFixed(3)} × occurrence weight ${t.tf_weight.toFixed(3)}` : null }, t.tf ? `+${t.score.toFixed(2)}` : '0')))),
    h('p', { class: 'muted small' }, k.matched_terms
      ? `A word counts for more the fewer documents contain it. This text has ${int(k.length)} words against an average of ${k.average_length.toFixed(1)}, which ${k.length_norm < 1 ? 'raises' : k.length_norm > 1 ? 'lowers' : 'leaves'} each word's weight (length factor ${k.length_norm.toFixed(2)}).${f ? ' Only the position counts towards the score.' : ' The sum is the score.'}`
      : 'None of the query words appear in this text exactly. Vector search still finds it through shared letters and word pieces.'));

  return h('div', { class: 'explain', id: `why-${i}` },
    h('p', { class: 'ex-lead' }, sentence(e.summary)),
    sum,
    h('div', { class: 'ex-cols' }, vec, kw),
    x.reason && h('p', { class: 'ex-plan muted small' }, h('span', { class: 'pill plain' }, planName(x.plan)), sentence(x.reason)));
}

// Two results side by side: every number that ranked them, and which way it leans.
function compareCard(r, picked, toggle) {
  const [a, b] = picked.map((i) => r.hits[i]);
  const clear = h('button', { type: 'button', class: 'ghost', onclick: () => { state.compare = []; paintResults(); } }, 'Clear');
  const head = (hit, i) => h('th', { scope: 'col' }, h('span', { class: 'n mono' }, `#${i + 1}`), h('span', { class: 'clip' }, hit.text || hit.id));
  if (!b) {
    return h('section', { class: 'card compare' }, h('div', { class: 'card-head' }, h('h2', {}, 'Compare two results'), clear),
      h('p', { class: 'cmp-hint muted' }, `Result ${picked[0] + 1} is selected. Choose Compare on one more to see them side by side.`));
  }
  const ea = a.explain, eb = b.explain, hybrid = !!ea.fusion;
  const rows = [];
  // kind: 'high' when the larger number is better, 'low' when the smaller is, null when neither.
  const row = (name, va, vb, fmt, kind, cls) => {
    const na = va == null ? null : va, nb = vb == null ? null : vb;
    const better = kind && na !== nb ? ((na == null ? false : nb == null ? true : kind === 'high' ? na > nb : na < nb) ? 0 : 1) : -1;
    const max = Math.max(Math.abs(na || 0), Math.abs(nb || 0)) || 1;
    const cell = (val, mine) => h('td', { class: `num${better === mine ? ' win' : ''}` }, h('span', { class: 'mono' }, val == null ? '–' : fmt(val)),
      kind === 'high' && h('span', { class: 'meter' }, h('i', { class: cls || 'a', style: `width:${share(Math.abs(val || 0), max)}` })));
    rows.push(h('tr', {}, h('th', { scope: 'row' }, name), cell(na, 0), cell(nb, 1)));
  };
  const group = (name) => rows.push(h('tr', { class: 'group' }, h('th', { colspan: 3, scope: 'colgroup' }, name)));
  const f4 = (n) => n.toFixed(4), f2 = (n) => n.toFixed(2);
  row('Score', a.score, b.score, f4, 'high', 'a');
  if (ea.vector) {
    group('Vector');
    row('Rank', ea.vector.rank, eb.vector.rank, ordinal, 'low');
    row('Similarity', ea.vector.similarity, eb.vector.similarity, f4, 'high', 'v');
    if (hybrid) row('Adds to score', ea.fusion.vector.contribution, eb.fusion.vector.contribution, f4, 'high', 'v');
  }
  if (ea.keyword) {
    group('Keywords');
    row('Rank', ea.keyword.rank, eb.keyword.rank, ordinal, 'low');
    row('BM25 score', ea.keyword.score, eb.keyword.score, f2, 'high', 'k');
    if (hybrid) row('Adds to score', ea.fusion.keyword.contribution, eb.fusion.keyword.contribution, f4, 'high', 'k');
    ea.keyword.terms.forEach((t, j) => { const u = eb.keyword.terms[j]; if (t.df) row(h('span', { class: 'qword mono' }, t.term), t.score, u.score, (n) => n ? `+${n.toFixed(2)}` : '0', 'high', 'k'); });
    row('Words in text', ea.keyword.length, eb.keyword.length, int, null);
  }
  const lead = a.score >= b.score ? [a, b, picked[0], picked[1]] : [b, a, picked[1], picked[0]];
  const [w, l, wi, li] = lead, gap = w.score - l.score;
  const reasons = [];
  if (hybrid) {
    const dv = w.explain.fusion.vector.contribution - l.explain.fusion.vector.contribution, dk = w.explain.fusion.keyword.contribution - l.explain.fusion.keyword.contribution;
    const rank = (hit, side) => hit.explain[side].rank ? ordinal(hit.explain[side].rank) : 'unranked';
    const say = (d, side, name) => `${d >= 0 ? 'gains' : 'gives back'} ${Math.abs(d).toFixed(4)} on ${name} (${rank(w, side)} against ${rank(l, side)})`;
    if (dv !== 0) reasons.push(say(dv, 'vector', 'vectors'));
    if (dk !== 0) reasons.push(say(dk, 'keyword', 'keywords'));
  }
  const verdict = gap === 0 ? `Results ${wi + 1} and ${li + 1} have the same score.`
    : `Result ${wi + 1} scores ${gap.toFixed(4)} higher than result ${li + 1}${reasons.length ? `: it ${reasons.join(' and ')}` : r.mode === 'vector' ? ': its vector is closer to the query' : ': its words carry more weight for this query'}.`;
  return h('section', { class: 'card compare' },
    h('div', { class: 'card-head' }, h('h2', {}, 'Compare two results'), clear),
    h('p', { class: 'cmp-lead' }, verdict),
    h('div', { class: 'cmp-scroll' }, h('table', { class: 'cmp' },
      h('thead', {}, h('tr', {}, h('th', {}), head(a, picked[0]), head(b, picked[1]))), h('tbody', {}, rows))));
}

// ---------- vector map ----------
let mapGeom = null;
function drawMap() {
  const cv = $('#map');
  if (!cv || !state.map) return;
  const dpr = window.devicePixelRatio || 1, w = cv.clientWidth, hgt = cv.clientHeight;
  if (!w || !hgt) return;
  if (cv.width !== Math.round(w * dpr)) { cv.width = Math.round(w * dpr); cv.height = Math.round(hgt * dpr); }
  const ctx = cv.getContext('2d');
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, w, hgt);
  const pts = state.map.points;
  const r = state.result;
  const extra = [];
  if (r) { for (const hit of r.hits) if (hit.xy) extra.push(hit.xy); if (r.query_xy) extra.push(r.query_xy); }
  if (!pts.length) { ctx.fillStyle = css('--muted'); ctx.font = `13px ${css('--sans')}`; ctx.textAlign = 'center'; ctx.fillText((currentStats() || {}).count ? 'A map needs at least three documents' : 'No documents to draw yet', w / 2, hgt / 2); return; }
  let x0 = Infinity, x1 = -Infinity, y0 = Infinity, y1 = -Infinity;
  for (const p of pts) { x0 = Math.min(x0, p.x); x1 = Math.max(x1, p.x); y0 = Math.min(y0, p.y); y1 = Math.max(y1, p.y); }
  for (const [x, y] of extra) { x0 = Math.min(x0, x); x1 = Math.max(x1, x); y0 = Math.min(y0, y); y1 = Math.max(y1, y); }
  const pad = 22, sx = (w - 2 * pad) / ((x1 - x0) || 1), sy = (hgt - 2 * pad) / ((y1 - y0) || 1);
  const X = (x) => pad + (x - x0) * sx, Y = (y) => hgt - pad - (y - y0) * sy;
  mapGeom = { X, Y };
  const dot = css('--dot'), accent = css('--accent'), vec = css('--vec'), panel = css('--panel'), text = css('--text');
  ctx.fillStyle = dot;
  ctx.globalAlpha = state.group >= 0 ? 0.45 : 0.9;
  for (const p of pts) if (p.g !== state.group || state.group < 0) { ctx.beginPath(); ctx.arc(X(p.x), Y(p.y), 2, 0, 6.2832); ctx.fill(); }
  ctx.globalAlpha = 1;
  if (state.group >= 0) { ctx.fillStyle = accent; for (const p of pts) if (p.g === state.group) { ctx.beginPath(); ctx.arc(X(p.x), Y(p.y), 2.6, 0, 6.2832); ctx.fill(); } }
  if (r) {
    r.hits.forEach((hit) => {
      if (!hit.xy) return;
      const px = X(hit.xy[0]), py = Y(hit.xy[1]), hot = state.hot === hit.id;
      ctx.beginPath(); ctx.arc(px, py, hot ? 9 : 6, 0, 6.2832); ctx.fillStyle = panel; ctx.fill();
      ctx.lineWidth = hot ? 3 : 2; ctx.strokeStyle = vec; ctx.stroke();
      ctx.beginPath(); ctx.arc(px, py, 2.2, 0, 6.2832); ctx.fillStyle = vec; ctx.fill();
    });
    if (r.query_xy) {
      const px = X(r.query_xy[0]), py = Y(r.query_xy[1]);
      ctx.beginPath(); ctx.moveTo(px, py - 9); ctx.lineTo(px + 9, py); ctx.lineTo(px, py + 9); ctx.lineTo(px - 9, py); ctx.closePath();
      ctx.fillStyle = accent; ctx.fill(); ctx.lineWidth = 2; ctx.strokeStyle = panel; ctx.stroke();
      ctx.fillStyle = text; ctx.font = `600 11px ${css('--sans')}`; ctx.textAlign = px > w - 60 ? 'right' : 'left'; ctx.fillText('query', px + (px > w - 60 ? -13 : 13), py + 4);
    }
  }
}
function wireMap() {
  const cv = $('#map'), tip = $('#tip');
  if (!cv || cv.dataset.wired) return;
  cv.dataset.wired = '1';
  cv.addEventListener('mousemove', (e) => {
    if (!mapGeom || !state.map) return;
    const box = cv.getBoundingClientRect(), mx = e.clientX - box.left, my = e.clientY - box.top;
    let best = null, bd = 100;
    const consider = (x, y, title, sub) => { const d = (mapGeom.X(x) - mx) ** 2 + (mapGeom.Y(y) - my) ** 2; if (d < bd) { bd = d; best = { title, sub }; } };
    for (const p of state.map.points) consider(p.x, p.y, p.id, p.g >= 0 ? state.map.groups[p.g] : '');
    if (state.result) state.result.hits.forEach((hit, i) => { if (hit.xy) consider(hit.xy[0], hit.xy[1], `Result ${i + 1}: ${hit.id}`, (hit.text || '').slice(0, 90)); });
    if (!best) { tip.hidden = true; return; }
    tip.replaceChildren(h('b', {}, best.title), best.sub || '');
    tip.hidden = false;
    tip.style.left = `${Math.min(e.clientX + 14, innerWidth - tip.offsetWidth - 8)}px`;
    tip.style.top = `${e.clientY + 14}px`;
  });
  cv.addEventListener('mouseleave', () => { tip.hidden = true; });
}

// ---------- collections view ----------
function degreeChart(hist) {
  const W = 420, H = 130, padL = 34, padB = 22, padT = 8;
  const max = Math.max(1, ...hist), bw = (W - padL - 6) / hist.length;
  const tip = $('#tip');
  const bars = hist.map((n, i) => {
    const bh = (H - padB - padT) * n / max;
    return s('rect', { x: padL + i * bw + 1, y: H - padB - bh, width: Math.max(1, bw - 2), height: Math.max(n ? 1 : 0, bh), rx: 2, fill: 'var(--accent)',
      onmousemove: (e) => { tip.replaceChildren(h('b', {}, `${i} link${i === 1 ? '' : 's'}`), `${int(n)} documents`); tip.hidden = false; tip.style.left = `${e.clientX + 12}px`; tip.style.top = `${e.clientY + 12}px`; },
      onmouseleave: () => { tip.hidden = true; } });
  });
  const ticks = [0, Math.floor(hist.length / 2), hist.length - 1];
  return s('svg', { class: 'chart', viewBox: `0 0 ${W} ${H}`, role: 'img', 'aria-label': 'Number of documents by how many links they have in the base layer of the graph' },
    s('line', { x1: padL, x2: W - 4, y1: H - padB, y2: H - padB, stroke: 'var(--line-2)' }), bars,
    s('text', { x: padL - 6, y: padT + 8, 'text-anchor': 'end' }, int(max)), s('text', { x: padL - 6, y: H - padB, 'text-anchor': 'end' }, '0'),
    ticks.map((t) => s('text', { x: padL + t * bw + bw / 2, y: H - 6, 'text-anchor': 'middle' }, String(t))));
}

// What the last action on each collection said, kept while this page is open:
// the cards are drawn afresh after each.
let cardNotes = {};
function collectionCard(c) {
  const total = Math.max(1, c.vector_bytes + c.graph_bytes + c.text_bytes);
  const mem = [['Vectors', c.vector_bytes], ['Graph', c.graph_bytes], ['Text', c.text_bytes]];
  const said = cardNotes[c.name] || {};
  const note = h('span', { class: said.bad ? 'note error' : 'note muted small', role: 'status' }, said.text);
  const run = async (fn) => {
    note.className = 'note muted small'; note.textContent = 'Working…';
    try { cardNotes[c.name] = { text: await fn() }; } catch (err) { cardNotes[c.name] = { text: err.message, bad: true }; }
    await refresh(false);
    if (route() === 'collections') render();
  };
  const act = (text, fn) => h('button', { type: 'button', onclick: (e) => { e.target.disabled = true; run(fn); } }, text);
  const del = confirmButton('Delete', 'Click again to delete for good', () => run(() => api(`/api/collections/${c.name}`, { method: 'DELETE' }).then(() => '')));
  return h('section', { class: 'card' },
    h('div', { class: 'card-head' }, h('h2', {}, c.name), h('div', { style: 'display:flex;gap:6px;flex-wrap:wrap' },
      h('span', { class: 'pill plain' }, `${c.dim} dimensions`), h('span', { class: 'pill plain' }, c.metric), h('span', { class: 'pill plain' }, c.embedder === 'hash' ? 'built-in embedder' : c.embedder === 'http' ? `model ${clip(c.model, 40)}` : 'client vectors'), c.quantisation === 'int8' ? h('span', { class: 'pill plain' }, '8-bit vectors') : null, h('span', { class: 'pill plain' }, c.persistent ? 'on disk' : 'in memory'))),
    h('div', { class: 'kpis' },
      [[int(c.count), 'documents'], [int(c.deleted), 'deleted, not yet compacted'], [bytes(total), 'in memory'], [c.persistent ? bytes(c.log_bytes) : 'none', 'log on disk'], [c.avg_degree.toFixed(1), 'links per document'], [String(c.max_level + 1), 'graph layers']]
        .map(([v, l]) => h('div', { class: 'kpi' }, h('div', { class: 'v' }, v), h('div', { class: 'l' }, l)))),
    h('div', { class: 'card-body split' },
      h('div', {}, h('div', { class: 'section-title' }, 'Memory'), h('div', { class: 'mem' }, mem.map(([name, n]) => h('div', { class: 'mem-row' }, name, h('div', { class: 'track' }, h('i', { style: `width:${100 * n / total}%` })), h('span', { class: 'mono' }, bytes(n))))),
        c.quantisation === 'int8' && c.vector_bytes ? h('p', { class: 'muted small', style: 'margin-top:8px' }, `The vectors would take ${bytes(c.full_vector_bytes)} in full. They are kept in memory as 8-bit codes, and the full ones are read from disk to rank the closest candidates.`) : null,
        h('div', { class: 'section-title', style: 'margin-top:18px' }, 'Graph layers'),
        h('table', {}, h('thead', {}, h('tr', {}, h('th', {}, 'Layer'), h('th', { class: 'num' }, 'Documents whose top layer this is'))),
          h('tbody', {}, c.levels.length ? c.levels.slice().reverse().map((l) => h('tr', {}, h('td', {}, l.level === 0 ? '0\u00a0(base)' : String(l.level)), h('td', { class: 'num mono' }, int(l.nodes)))) : h('tr', {}, h('td', { colspan: 2, class: 'muted' }, 'Empty'))))),
      h('div', {}, h('div', { class: 'section-title' }, 'Links per document, base layer'), c.count ? degreeChart(c.degree_hist) : h('p', { class: 'muted' }, 'No documents yet.'),
        h('p', { class: 'muted small', style: 'margin-top:8px' }, `Each document links to up to ${c.m * 2} neighbours in the base layer and ${c.m} in the layers above. Built with ef_construction ${c.ef_construction}.`),
        c.embedding ? h('p', { class: 'muted small' }, `Texts become vectors at ${c.endpoint}. Since the server started, ${int(c.embedding.texts_sent)} were sent in ${int(c.embedding.calls)} ${c.embedding.calls === 1 ? 'call' : 'calls'} and ${int(c.embedding.from_cache)} came from the cache.`) : null,
        c.repeated_vectors ? h('p', { class: 'muted small' }, `${int(c.repeated_vectors)} ${c.repeated_vectors === 1 ? 'entry has' : 'entries have'} exactly the same vector as an earlier one. They are kept beside it rather than linked, and are not counted above.`) : null,
        c.recovered_from_snapshot ? h('p', { class: 'muted small' }, 'On the last start the graph was restored from its snapshot instead of being rebuilt.') : null,
        c.damaged_log_copy ? h('p', { class: 'error' }, `On the last start the log turned out to be damaged part-way. The documents written after that point are missing; the ${bytes(c.torn_bytes_dropped)} that could not be read in order were kept as ${c.damaged_log_copy} in the collection's folder.`)
          : c.torn_bytes_dropped ? h('p', { class: 'muted small' }, `On the last start ${int(c.torn_bytes_dropped)} bytes of an unfinished write were dropped from the log.`) : null,
        !c.damaged_log_copy && (c.damaged_log_copies || []).length ? h('p', { class: 'muted small' }, `An earlier start found this collection’s log damaged part-way. What followed the damage is still kept in its folder as ${c.damaged_log_copies.join(', ')}.`) : null,
        (c.damaged_log_copies || []).length ? h('p', { class: 'muted small' }, 'What can still be read of it can be loaded as a collection of its own. Nothing is added to this one: the kept records are older than anything written since, and part of their history is missing.') : null)),
    h('div', { class: 'actions' },
      isReplica() ? null : act('Compact', async () => { const r = await api(`/api/collections/${c.name}/compact`, { body: {} }); return r.dropped ? `Dropped ${int(r.dropped)} deleted ${r.dropped === 1 ? 'entry' : 'entries'}.` : 'Nothing to compact.'; }),
      !isReplica() && (c.damaged_log_copies || []).length ? act('Recover what was cut off', async () => {
        // A name nobody has yet: the first recovery may still be there to compare with.
        const base = `${c.name.slice(0, 35)}-recovered`;
        let as = base;
        for (let n = 2; state.collections.some((x) => x.name === as); n++) as = `${base}-${n}`;
        const r = await api(`/api/collections/${c.name}/recover`, { body: { as } });
        const gone = r.recovery.deletions_of_other_documents.count;
        return `Loaded ${int(r.count)} ${r.count === 1 ? 'document' : 'documents'} as collection “${r.name}”. ${bytes(r.recovery.skipped_bytes)} could not be read.` + (gone ? ` The kept records also delete ${int(gone)} ${gone === 1 ? 'document' : 'documents'} they do not hold.` : '');
      }) : null,
      c.persistent ? act('Save graph', async () => { await api(`/api/collections/${c.name}/snapshot`, { body: {} }); return 'Graph saved.'; }) : null, isReplica() ? null : del, note));
}

function viewCollections() {
  const err = h('div', { class: 'error', style: 'margin-top:10px' });
  const f = { name: h('input', { type: 'text', id: 'c-name', placeholder: 'articles', autocomplete: 'off' }), dim: h('input', { type: 'number', id: 'c-dim', value: 384, min: 2, max: 4096 }),
    metric: h('select', { id: 'c-metric' }, ['cosine', 'dot', 'l2'].map((m) => h('option', { value: m }, m))),
    embedder: h('select', { id: 'c-emb' }, h('option', { value: 'hash' }, 'Built-in (text in, no model)'), h('option', { value: 'http' }, 'A model at an address'), h('option', { value: 'none' }, 'None (I send vectors)')),
    endpoint: h('input', { type: 'text', id: 'c-endpoint', placeholder: 'http://127.0.0.1:11434/v1/embeddings', autocomplete: 'off', spellcheck: 'false' }), model: h('input', { type: 'text', id: 'c-model', placeholder: 'the name it goes by there', autocomplete: 'off', spellcheck: 'false' }),
    quantisation: h('select', { id: 'c-quant' }, h('option', { value: 'none' }, 'Full precision'), h('option', { value: 'int8' }, '8-bit, about ¼ the memory')),
    m: h('input', { type: 'number', id: 'c-m', value: 16, min: 4, max: 64 }), efc: h('input', { type: 'number', id: 'c-efc', value: 200, min: 8, max: 1000 }) };
  const create = async () => {
    err.textContent = '';
    try {
      const model = f.embedder.value === 'http' ? { endpoint: f.endpoint.value.trim(), model: f.model.value.trim() } : {};
      await api('/api/collections', { body: { ...model, name: f.name.value.trim(), dim: Number(f.dim.value), metric: f.metric.value, embedder: f.embedder.value, quantisation: f.quantisation.value, m: Number(f.m.value), ef_construction: Number(f.efc.value) } });
      state.current = f.name.value.trim(); localStorage.setItem('quarry-collection', state.current);
      await refresh(true);
    } catch (e) { err.textContent = e.message; }
  };
  for (const el of [f.name, f.dim, f.endpoint, f.model, f.m, f.efc]) el.addEventListener('keydown', (e) => { if (e.key === 'Enter') create(); });
  const field = (lab, el) => h('div', { class: 'f' }, h('label', { for: el.id }, lab), el);
  // Asked for only when a model is to be called.
  const remote = h('div', { class: 'form', style: 'grid-column:1/-1;grid-template-columns:repeat(auto-fit,minmax(240px,1fr))' }, field('Endpoint (OpenAI embeddings format)', f.endpoint), field('Model', f.model));
  const showRemote = () => { remote.style.display = f.embedder.value === 'http' ? '' : 'none'; };
  f.embedder.addEventListener('change', showRemote); showRemote();
  return h('div', { style: 'display:grid;gap:20px' },
    state.collections.length ? h('div', { class: 'grid-2' }, state.collections.map(collectionCard)) : h('div', { class: 'card empty' }, h('b', {}, 'No collections yet'), isReplica() ? 'They appear here once they have been copied from the primary.' : 'Create one below, then add documents through the API.'),
    isReplica() ? h('p', { class: 'muted small' }, 'This server is a read replica. Collections are created, changed and deleted on its primary, and follow here.') : h('section', { class: 'card', style: 'max-width:900px' }, h('div', { class: 'card-head' }, h('h2', {}, 'New collection')),
      h('div', { class: 'card-body' }, h('div', { class: 'form' }, field('Name', f.name), field('Dimensions', f.dim), field('Distance', f.metric), field('Embedder', f.embedder), field('Vectors in memory', f.quantisation), field('Links (m)', f.m), field('Build effort', f.efc), remote,
        h('div', { class: 'f' }, h('label', {}, '\u00a0'), h('button', { class: 'primary', type: 'button', onclick: create }, 'Create'))), err,
        h('p', { class: 'muted small', style: 'margin-top:12px' }, 'Dimensions must match the vectors you will send. With the built-in embedder any size works; 256 to 512 is a good range. With a model, they are the length of the vectors it gives. More links and more build effort make searches more accurate and indexing slower; the values shown suit most collections. With 8-bit vectors the full ones stay on disk and decide the final order, so results are almost the same. None of these can be changed afterwards.'))));
}

// ---------- benchmark view ----------
// By collection, so that one's figures are never shown as another's.
const bench = { results: {}, errors: {}, busy: '', queries: 200, k: 10 };
function benchChart(r) {
  const W = 760, H = 330, L = 56, R = 24, T = 34, B = 44;
  const runs = r.runs, xmax = Math.max(...runs.map((x) => x.p50_us)) * 1.12;
  const lowest = Math.min(...runs.map((x) => x.recall)), ymin = Math.max(0, 1 - Math.ceil(Math.max(0.02, (1 - lowest) * 1.5) * 100) / 100);
  let lastLabel = -1e9;
  const labelled = runs.map((x) => { const px = L + (W - L - R) * x.p50_us / xmax; if (px - lastLabel < 52) return false; lastLabel = px; return true; });
  const X = (v) => L + (W - L - R) * v / xmax, Y = (v) => T + (H - T - B) * (1 - (v - ymin) / (1 - ymin || 1));
  const tip = $('#tip');
  const yt = []; for (let i = 0; i <= 4; i++) yt.push(ymin + (1 - ymin) * i / 4);
  const xt = []; for (let i = 0; i <= 4; i++) xt.push(xmax * i / 4);
  const line = runs.map((x, i) => `${i ? 'L' : 'M'}${X(x.p50_us).toFixed(1)},${Y(x.recall).toFixed(1)}`).join(' ');
  return s('svg', { class: 'chart', viewBox: `0 0 ${W} ${H}`, role: 'img', 'aria-label': 'Accuracy against typical query time for each effort setting' },
    yt.map((v) => [s('line', { x1: L, x2: W - R, y1: Y(v), y2: Y(v), stroke: 'var(--line)' }), s('text', { x: L - 8, y: Y(v) + 4, 'text-anchor': 'end' }, `${(v * 100).toFixed((1 - ymin) < 0.08 ? 1 : 0)}%`)]),
    xt.map((v) => s('text', { x: X(v), y: H - B + 18, 'text-anchor': 'middle' }, micros(v))),
    s('text', { x: (L + W - R) / 2, y: H - 6, 'text-anchor': 'middle' }, 'Typical query time (median)'),
    s('text', { x: 8, y: 14, 'text-anchor': 'start' }, 'Accuracy (share of true neighbours found)'),
    s('path', { d: line, fill: 'none', stroke: 'var(--accent)', 'stroke-width': 2, 'stroke-linejoin': 'round' }),
    runs.map((x, i) => [
      s('circle', { cx: X(x.p50_us), cy: Y(x.recall), r: 5, fill: 'var(--accent)', stroke: 'var(--panel)', 'stroke-width': 2 }),
      labelled[i] && s('text', { x: X(x.p50_us), y: Y(x.recall) + 20, 'text-anchor': 'middle', style: 'fill:var(--text)' }, `ef ${x.ef}`),
      s('circle', { cx: X(x.p50_us), cy: Y(x.recall), r: 14, fill: 'transparent',
        onmousemove: (e) => { tip.replaceChildren(h('b', {}, `ef ${x.ef}`), `${(x.recall * 100).toFixed(2)}% of true neighbours found · median ${micros(x.p50_us)} · ${int(x.qps)} queries a second on one core`); tip.hidden = false; tip.style.left = `${Math.min(e.clientX + 12, innerWidth - 310)}px`; tip.style.top = `${e.clientY + 12}px`; },
        onmouseleave: () => { tip.hidden = true; } })]));
}
function viewBench() {
  const c = currentStats();
  if (!c) return h('div', { class: 'card empty' }, h('b', {}, 'No collection to measure'), 'Create a collection and add documents first.');
  const queries = h('select', { id: 'b-q', onchange: (e) => { bench.queries = +e.target.value; } }, [100, 200, 500, 1000].map((n) => h('option', { value: n, selected: n === bench.queries }, n)));
  const k = h('select', { id: 'b-k', onchange: (e) => { bench.k = +e.target.value; } }, [1, 10, 20, 50].map((n) => h('option', { value: n, selected: n === bench.k }, n)));
  const run = async () => {
    bench.busy = c.name; bench.errors[c.name] = ''; render();
    try { bench.results[c.name] = await api(`/api/collections/${c.name}/bench`, { body: { queries: bench.queries, k: bench.k } }); } catch (e) { bench.errors[c.name] = e.message; }
    bench.busy = ''; if (route() === 'benchmark') render();
  };
  const r = bench.results[c.name], busy = bench.busy === c.name, error = bench.errors[c.name];
  const coded = r && r.quantisation === 'int8', percent = (v) => `${(v * 100).toFixed(2)}%`;
  const best = r && r.runs.find((x) => x.recall >= 0.99);
  return h('div', {},
    h('p', { class: 'lead' }, 'The graph index trades a little accuracy for a lot of speed. This runs real queries against this collection twice: once by comparing against every document (always right, slow), and once through the graph at several effort settings. Accuracy is the share of the true nearest neighbours the graph found.'),
    h('section', { class: 'card' },
      h('div', { class: 'bench-head' }, h('div', { class: 'f' }, h('label', { class: 'muted small', for: 'b-q' }, 'Queries'), queries), h('div', { class: 'f' }, h('label', { class: 'muted small', for: 'b-k' }, 'Neighbours each'), k),
        h('button', { class: 'primary', type: 'button', disabled: !!bench.busy, onclick: run }, busy ? [h('span', { class: 'spin' }), ' Measuring…'] : r ? 'Run again' : 'Run benchmark'),
        error && h('span', { class: 'error' }, error),
        r && h('span', { class: 'muted small', style: 'margin-left:auto' }, `${int(r.queries)} queries · ${int(r.count)} documents · ${r.dim} dimensions · one core`)),
      r ? [
        h('div', { class: 'kpis' }, [[micros(r.exact.p50_us), 'exact scan, median'], best ? [micros(best.p50_us), `graph at ef ${best.ef}, median`] : [micros(r.runs[r.runs.length - 1].p50_us), `graph at ef ${r.runs[r.runs.length - 1].ef}, median`],
          best ? [`${(r.exact.p50_us / best.p50_us).toFixed(1)}×`, 'faster at 99% accuracy or better'] : [`${(r.runs[r.runs.length - 1].recall * 100).toFixed(1)}%`, 'best accuracy reached'], [`${(Math.max(...r.runs.map((x) => x.recall)) * 100).toFixed(2)}%`, 'highest accuracy']]
          .map(([v, l]) => h('div', { class: 'kpi' }, h('div', { class: 'v' }, v), h('div', { class: 'l' }, l)))),
        h('div', { class: 'card-body' }, benchChart(r)),
        h('div', { class: 'card-body', style: 'padding-top:0' }, h('div', { class: coded ? 'scroll' : '' }, h('table', {}, h('thead', {}, h('tr', {}, h('th', {}, 'Effort (ef)'), h('th', { class: 'num' }, 'Accuracy'), coded && h('th', { class: 'num' }, 'Unquantised'), h('th', { class: 'num' }, 'Median'), h('th', { class: 'num' }, '95th percentile'), h('th', { class: 'num' }, 'Queries a second'))),
          h('tbody', {}, r.runs.map((x) => h('tr', {}, h('td', { class: 'mono' }, x.ef), h('td', { class: 'num mono' }, percent(x.recall)), coded && h('td', { class: 'num mono' }, percent(x.recall_unquantised)), h('td', { class: 'num mono' }, micros(x.p50_us)), h('td', { class: 'num mono' }, micros(x.p95_us)), h('td', { class: 'num mono' }, int(x.qps)))),
            h('tr', {}, h('td', {}, 'Exact scan'), h('td', { class: 'num mono' }, '100.00%'), coded && h('td', { class: 'num mono' }, '100.00%'), h('td', { class: 'num mono' }, micros(r.exact.p50_us)), h('td', { class: 'num mono' }, micros(r.exact.p95_us)), h('td', { class: 'num mono' }, int(r.exact.qps)))))),
          coded && h('p', { class: 'muted small', style: 'margin-top:12px' }, `The vectors take ${bytes(r.vector_bytes)} of memory as 8-bit codes instead of ${bytes(r.full_vector_bytes)} in full. “Unquantised” is the accuracy of the same graph searched by the full vectors, which are read from disk for this measurement.`))]
        : h('div', { class: 'empty' }, h('b', {}, busy ? 'Measuring…' : 'No measurement yet'), busy ? 'This takes a few seconds.' : `Run it to see how the graph performs on the ${int(c.count)} documents in ${c.name}.`)));
}

// ---------- API view ----------
function viewApi() {
  const c = currentStats(), name = c ? c.name : 'articles', o = location.origin;
  const auth = state.meta && state.meta.needs_key ? " \\\n  -H 'Authorization: Bearer <key>'" : '';
  const block = (verb, path, text, code) => h('section', { class: 'card' }, h('div', { class: 'card-body' }, h('h3', {}, h('span', { class: `verb ${verb === 'POST' || verb === 'PATCH' ? 'post' : verb === 'DELETE' ? 'del' : ''}` }, verb), h('span', { class: 'mono' }, path)), h('p', { class: 'muted' }, text), code && codeBlock(code)));
  return h('div', { class: 'api' },
    h('p', { class: 'lead' }, 'Everything the console does goes through this HTTP API. Requests and responses are JSON.'),
    block('POST', '/api/collections', 'Create a collection. "embedder": "hash" turns text into vectors inside Quarry; "http" asks the model at "endpoint" for them, by the name in "model"; "none" means you send a vector with every document. "quantisation": "int8" keeps the vectors in memory as 8-bit codes, in about a quarter of the space, and the full ones on disk.', `curl -s ${o}/api/collections${auth} \\\n  -H 'Content-Type: application/json' \\\n  -d '{"name":"articles","dim":384,"metric":"cosine","embedder":"hash"}'`),
    block('POST', '/api/collections/{name}/docs', 'Add or replace up to 10,000 documents. A document has an id, and text, a vector, or both. The batch is checked first: one bad document rejects all of it. A document sent again unchanged is left alone.', `curl -s ${o}/api/collections/${name}/docs${auth} \\\n  -H 'Content-Type: application/json' \\\n  -d '{"docs":[{"id":"a1","text":"Refund policy for annual plans","meta":{"team":"billing","year":2026}}]}'`),
    block('POST', '/api/collections/{name}/search', 'Search by text, by vector, or both, or with "like": the id of a stored document to find others near it. "mode" is hybrid, vector, keyword or auto. Filters accept a value, or lt, lte, gt, gte, ne, in, nin and exists; "$or" takes a list of filters of which one must hold. "offset" pages through the results. "fields" picks what each hit carries: any of text, meta and vector. With "explain": true every hit says how it was ranked: its place and similarity in the vector list, what each query word added to its keyword score, and the two parts that add up to its score.', `curl -s ${o}/api/collections/${name}/search${auth} \\\n  -H 'Content-Type: application/json' \\\n  -d '{"text":"refund annual plan","k":5,"mode":"hybrid","explain":true,"filter":{"team":"billing","year":{"gte":2025}}}'`),
    block('GET', '/api/collections/{name}/docs/{id}', 'Fetch one document. Add ?vector=true to get its vector too.', `curl -s ${o}/api/collections/${name}/docs/a1${auth}`),
    block('GET', '/api/collections/{name}/docs?limit=100&after=', 'List documents in order of id, up to 1,000 a page. Pass "next" from one answer as "after" for the following page; it is null at the end. Add vector=true to include the vectors, for an export that can be loaded into another collection.', `curl -s '${o}/api/collections/${name}/docs?limit=100&vector=true'${auth}`),
    block('POST', '/api/collections/{name}/docs/delete', 'Delete many documents at once: those in "ids", or every one that passes "filter".', `curl -s ${o}/api/collections/${name}/docs/delete${auth} \\\n  -H 'Content-Type: application/json' -d '{"filter":{"year":{"lt":2020}}}'`),
    block('PATCH', '/api/collections/{name}/docs/{id}', 'Change some of a document\'s metadata. A value replaces the field, null removes it, and everything else stays as it is, the vector included.', `curl -s -X PATCH ${o}/api/collections/${name}/docs/a1${auth} \\\n  -H 'Content-Type: application/json' -d '{"meta":{"year":2027,"team":null}}'`),
    block('DELETE', '/api/collections/{name}/docs/{id}', 'Delete one document. Space is reclaimed by the next compaction.', `curl -s -X DELETE ${o}/api/collections/${name}/docs/a1${auth}`),
    block('POST', '/api/collections/{name}/bench', 'Measure accuracy and speed of the graph against an exact scan on this collection.', `curl -s ${o}/api/collections/${name}/bench${auth} \\\n  -H 'Content-Type: application/json' -d '{"queries":200,"k":10,"efs":[16,64,256]}'`),
    block('POST', '/api/collections/{name}/compact', 'Rewrite the log and rebuild the indexes without deleted documents. The server does this by itself once at least half of a collection’s entries, and a thousand of them, are deleted.', null),
    block('POST', '/api/collections/{name}/recover', 'With {"as": "new-name"}: load what can be read of the log that was cut off after a damaged record, as a new collection. The collection it came from is not changed.', null),
    block('GET', '/api/collections', 'List collections with their size, memory use and graph shape. Also: GET /api/collections/{name}, /facets and /map.', null),
    block('DELETE', '/api/collections/{name}', 'Delete a collection and its files.', null),
    block('POST', '/api/collections/{name}/verify', 'Check a collection against its files without changing it: tables, vectors, every link in the graph, every checksum in the log, and the saved graph.', null),
    block('POST', '/api/admin/keys', 'Create an API key. "role" is read (search and fetch) or write (everything). The key is in the response once and never again. Once a key exists, every call needs one: 401 without, 403 when a read-only key tries to change something. DELETE /api/admin/keys/{id} revokes one.', `curl -s ${o}/api/admin/keys${auth} \\\n  -H 'Content-Type: application/json' -d '{"name":"website search","role":"read"}'`),
    block('POST', '/api/admin/snapshots', 'Copy a collection as it stands into a snapshot. GET lists them, POST /api/admin/snapshots/{name}/restore with {"as": "new-name"} loads one as a new collection, DELETE removes one.', `curl -s ${o}/api/admin/snapshots${auth} \\\n  -H 'Content-Type: application/json' -d '{"collection":"${name}"}'`),
    block('GET', '/api/replication', 'Whether this server is a primary or a read replica. A replica says which server it follows and, as "behind_ms", how long ago it last had everything that server had.', `curl -s ${o}/api/replication${auth}`),
    block('GET', '/api/admin/status', 'Version, uptime, memory, data directory size, and request counts with timings for every route. Also: GET /api/admin/slow (slowest recent searches), /api/admin/audit (admin actions), and POST /api/admin/settings {"slow_query_ms": 20}.', null));
}

// ---------- admin view ----------
const ADMIN_TABS = [['status', 'Status'], ['keys', 'API keys'], ['maintenance', 'Maintenance'], ['snapshots', 'Snapshots'], ['slow', 'Slow queries'], ['audit', 'Audit trail']];
const adm = { data: {}, error: '', flash: '', newKey: null, results: {}, busy: '', restore: '', shownTab: '' };
const adminTab = () => { const t = hashParams().get('tab'); return ADMIN_TABS.some(([k]) => k === t) ? t : 'status'; };
const when = (ms) => ms ? new Date(ms).toLocaleString(undefined, { year: 'numeric', month: 'short', day: 'numeric', hour: '2-digit', minute: '2-digit', second: '2-digit' }) : '–';
// A date over its time, for a narrow table column.
const stamp = (ms) => { const d = new Date(ms); return [d.toLocaleDateString(undefined, { year: 'numeric', month: 'short', day: 'numeric' }), h('div', { class: 'muted small mono' }, d.toLocaleTimeString(undefined, { hour: '2-digit', minute: '2-digit', second: '2-digit' }))]; };
const ago = (ms) => { const s = Math.max(0, (Date.now() - ms) / 1000); return s < 60 ? 'just now' : s < 3600 ? `${Math.floor(s / 60)} min ago` : s < 86400 ? `${Math.floor(s / 3600)} h ago` : `${Math.floor(s / 86400)} d ago`; };
const span = (s) => { const d = Math.floor(s / 86400), hh = Math.floor(s % 86400 / 3600), m = Math.floor(s % 3600 / 60); return d ? `${d}d ${hh}h` : hh ? `${hh}h ${m}m` : m ? `${m}m ${s % 60}s` : `${s}s`; };
const millis = (ms) => ms < 10 ? `${ms.toFixed(1)} ms` : ms < 1000 ? `${Math.round(ms)} ms` : `${(ms / 1000).toFixed(2)} s`;
const roleLabel = (r) => r === 'write' ? 'read-write' : 'read-only';
const kpiRow = (items) => h('div', { class: 'kpis' }, items.map(([v, l]) => h('div', { class: 'kpi' }, h('div', { class: 'v' }, v), h('div', { class: 'l' }, l))));
const waiting = (what) => h('div', { class: 'card empty' }, h('b', {}, what), 'One moment.');

function signIn(key) { state.key = key; if (key) sessionStorage.setItem('quarry-key', key); else sessionStorage.removeItem('quarry-key'); $('#banner').dataset.kind = ''; $('#banner').hidden = true; boot(); }

async function loadAdmin() {
  const tab = adminTab(), d = adm.data;
  try {
    state.meta = await api('/api/meta');
    if (state.meta.role === 'write') {
      if (tab === 'status') d.status = await api('/api/admin/status');
      else if (tab === 'keys') d.keys = await api('/api/admin/keys');
      else if (tab === 'maintenance') await loadCollections();
      else if (tab === 'snapshots') { d.snaps = await api('/api/admin/snapshots'); await loadCollections(); }
      else if (tab === 'slow') d.slow = await api('/api/admin/slow?limit=50');
      else d.audit = await api('/api/admin/audit?limit=200');
    } else if (state.meta.needs_key && !state.meta.role) showKeyPrompt();
    if (adm.error === adm.loadError) adm.error = '';
    adm.loadError = '';
  } catch (e) { adm.error = adm.loadError = e.message; }
  if (route() === 'admin') render();
}
// Runs an admin action, shows what it said or why it failed, then reloads the tab.
async function adminDo(busy, fn) {
  // What was typed stays in place while it runs, and after it if it failed.
  const typed = [...document.querySelectorAll('#view input[id], #view select[id]')].map((el) => [el.id, el.value]);
  const putBack = () => { for (const [id, value] of typed) { const el = document.getElementById(id); if (el) el.value = value; } };
  adm.busy = busy; adm.error = ''; adm.flash = ''; render(); putBack();
  let failed = false;
  try { adm.flash = (await fn()) || ''; } catch (e) { adm.error = e.message; failed = true; }
  adm.busy = '';
  await loadAdmin();
  if (failed) putBack();
}
// A button that asks for a second click before doing something that cannot be
// undone. A double click is one click made by habit, so it does not count as two.
function confirmButton(text, sure, fn) {
  let armed = false, since = 0;
  const b = h('button', { type: 'button', class: 'danger', onclick: () => {
    if (armed && Date.now() - since < 500) return;
    if (!armed) { armed = true; since = Date.now(); b.textContent = sure; setTimeout(() => { armed = false; b.textContent = text; }, 4000); return; }
    b.disabled = true; fn();
  } }, text);
  return b;
}

function adminLocked() {
  const m = state.meta || {};
  const input = h('input', { type: 'password', id: 'a-key', placeholder: 'Read-write API key', 'aria-label': 'Read-write API key', autocomplete: 'off' });
  const go = () => { if (input.value.trim()) signIn(input.value.trim()); };
  input.addEventListener('keydown', (e) => { if (e.key === 'Enter') go(); });
  return h('section', { class: 'card', style: 'max-width:640px' },
    h('div', { class: 'card-head' }, h('h2', {}, 'Admin needs a read-write key'), m.role === 'read' && h('span', { class: 'pill plain' }, 'signed in read-only')),
    h('div', { class: 'card-body', style: 'display:grid;gap:12px' },
      h('p', { class: 'muted' }, m.role === 'read'
        ? `The key this console is signed in with${m.key ? ` (“${m.key.name}”)` : ''} can search and fetch, but not manage the server. Sign in with a read-write key to open this page.`
        : 'This server enforces API keys. Enter a read-write key above to manage it.'),
      m.role === 'read' && h('div', { class: 'inline-form' }, h('div', { class: 'f grow' }, input), h('button', { class: 'primary', type: 'button', onclick: go }, 'Sign in'),
        h('button', { type: 'button', onclick: () => signIn('') }, 'Sign out'))));
}

function replicationCard(r) {
  const upToDate = r.connected && !r.error;
  const word = (c) => c.error ? ['bad', 'stopped'] : c.copying ? ['', 'copying'] : c.log_bytes < c.primary_log_bytes ? ['', 'catching up'] : ['ok', 'up to date'];
  return h('section', { class: 'card' },
    h('div', { class: 'card-head' }, h('h2', {}, 'Replication'), h('span', { class: `pill ${upToDate ? 'ok' : 'bad'}` }, upToDate ? 'following' : r.connected ? 'in trouble' : 'not connected')),
    h('div', { class: 'card-body' }, h('p', { class: 'muted' }, 'This server copies ', h('span', { class: 'mono' }, r.primary), ' and takes no writes. ',
      r.behind_ms == null ? 'It has not caught up with it since it started.' : `It has every write made there up to ${millis(r.behind_ms)} ago.`),
      r.error && h('p', { class: 'error', style: 'margin-top:8px' }, sentence(r.error))),
    r.collections.length ? h('div', { class: 'scroll' }, h('table', {}, h('thead', {}, h('tr', {}, h('th', {}, 'Collection'), h('th', { class: 'num' }, 'Log here'), h('th', { class: 'num' }, 'Log at the primary'), h('th', {}, 'State'))),
      h('tbody', {}, r.collections.map((c) => h('tr', {}, h('td', { class: 'mono' }, c.name), h('td', { class: 'num mono' }, bytes(c.log_bytes)), h('td', { class: 'num mono' }, bytes(c.primary_log_bytes)), h('td', {}, h('span', { class: `pill ${word(c)[0]}` }, word(c)[1]))))))) : null);
}

function adminStatus() {
  const st = adm.data.status;
  if (!st) return waiting('Reading server status');
  const mem = st.memory, now = mem.resident_bytes, rq = st.requests;
  const rows = [['Held by the process now', now], ['Most held at once', mem.peak_resident_bytes], ['Vectors, graph and text', mem.engine_bytes]].filter(([, n]) => n != null);
  const top = Math.max(1, ...rows.map(([, n]) => n));
  const fact = (k, v) => [h('dt', {}, k), h('dd', {}, v)];
  return [
    h('section', { class: 'card' }, kpiRow([[`v${st.version}`, 'version'], [span(st.uptime_s), `up since ${when(st.started_at)}`], [bytes(now != null ? now : mem.peak_resident_bytes), now != null ? 'memory in use' : 'most memory in use'],
      [st.data.persistent ? bytes(st.data.bytes) : 'none', st.data.persistent ? 'data directory' : 'on disk: running in memory'], [int(rq.total), `requests since ${when(rq.since)}`], [int(rq.errors + rq.unauthorised + rq.forbidden), 'answered with an error']])),
    h('div', { class: 'grid-2' },
      h('section', { class: 'card' }, h('div', { class: 'card-head' }, h('h2', {}, 'Memory')),
        h('div', { class: 'card-body' }, h('div', { class: 'mem wide' }, rows.map(([name, n]) => h('div', { class: 'mem-row' }, name, h('div', { class: 'track' }, h('i', { style: `width:${100 * n / top}%` })), h('span', { class: 'mono' }, bytes(n))))),
          h('p', { class: 'muted small', style: 'margin-top:12px' }, `${int(st.collections.documents)} documents in ${st.collections.count} collection${st.collections.count === 1 ? '' : 's'}${st.collections.deleted ? `, with ${int(st.collections.deleted)} deleted entries waiting for compaction` : ''}.`))),
      h('section', { class: 'card' }, h('div', { class: 'card-head' }, h('h2', {}, 'Storage and access')),
        h('div', { class: 'card-body' }, h('dl', { class: 'facts' },
          fact('Data directory', st.data.persistent ? h('span', { class: 'mono' }, st.data.dir) : 'none (started with --memory)'),
          st.data.persistent && fact('Size on disk', bytes(st.data.bytes)),
          st.data.persistent && fact('Of which snapshots', `${bytes(st.data.snapshots_bytes)} in ${st.data.snapshots}`),
          fact('Access', st.access.enforced ? h('span', { class: 'pill ok' }, 'keys enforced') : h('span', { class: 'pill' }, 'open: no keys')),
          fact('Keys', `${st.access.write_keys} read-write, ${st.access.read_keys} read-only${st.access.server_key ? ', plus the start key' : ''}`),
          fact('Turned away', `${int(rq.unauthorised)} without a key (401), ${int(rq.forbidden)} read-only (403)`),
          fact('Slow query threshold', `${st.slow_queries.threshold_ms} ms`),
          fact('Audit entries', int(st.audit_entries)), fact('Process id', String(st.pid)))))),
    st.replication.role === 'replica' && replicationCard(st.replication),
    h('section', { class: 'card' }, h('div', { class: 'card-head' }, h('h2', {}, 'Requests by route'), h('span', { class: 'muted small' }, 'refreshes every 5 seconds')),
      rq.routes.length ? h('div', { class: 'scroll' }, h('table', {}, h('thead', {}, h('tr', {}, h('th', {}, 'Route'), h('th', { class: 'num' }, 'Requests'), h('th', { class: 'num' }, 'Errors'), h('th', { class: 'num' }, 'Median'), h('th', { class: 'num' }, '95th'), h('th', { class: 'num' }, '99th'), h('th', { class: 'num' }, 'Slowest'))),
        h('tbody', {}, rq.routes.map((r) => { const [verb, path] = r.route.split(' '); return h('tr', {}, h('td', { class: 'nowrap' }, h('span', { class: `verb ${verb === 'POST' || verb === 'PATCH' ? 'post' : verb === 'DELETE' ? 'del' : ''}` }, verb), h('span', { class: 'mono' }, path)),
          h('td', { class: 'num mono' }, int(r.count)), h('td', { class: `num mono${r.errors ? ' bad-text' : ''}` }, int(r.errors)), h('td', { class: 'num mono' }, micros(r.p50_us)), h('td', { class: 'num mono' }, micros(r.p95_us)), h('td', { class: 'num mono' }, micros(r.p99_us)), h('td', { class: 'num mono' }, micros(r.max_us))); }))))
        : h('div', { class: 'empty' }, h('b', {}, 'No requests yet')),
      h('p', { class: 'muted small caption', style: 'padding-top:10px' }, `Time spent handling each request inside the server, from every call since ${when(rq.since)}${st.data.persistent ? ', kept across restarts' : ''}. Percentiles are exact below 16 µs and within an eighth above.`))];
}

function adminKeys() {
  const k = adm.data.keys, m = state.meta || {};
  if (!k) return waiting('Reading keys');
  const first = !k.enforced;
  const name = h('input', { type: 'text', id: 'k-name', placeholder: first ? 'admin' : 'website search', maxlength: 64, autocomplete: 'off' });
  const role = h('select', { id: 'k-role' }, !first && h('option', { value: 'read' }, 'Read-only: search and fetch'), h('option', { value: 'write', selected: first }, 'Read-write: index, delete, administer'));
  const create = () => adminDo('key', async () => {
    const made = await api('/api/admin/keys', { body: { name: name.value.trim(), role: role.value } });
    adm.newKey = made;
    // The first key closes the server; sign this console in with it so the page keeps working.
    if (first) { state.key = made.secret; sessionStorage.setItem('quarry-key', made.secret); adm.newKey.adopted = true; }
  });
  name.addEventListener('keydown', (e) => { if (e.key === 'Enter') create(); });
  const nk = adm.newKey;
  const copy = h('button', { type: 'button', onclick: () => copyText(copy, nk.secret, $('#new-secret')) }, 'Copy');
  return [
    first ? h('div', { class: 'notice warn' }, h('span', { class: 'pill' }, 'Open access'), h('span', { class: 'grow' }, 'No API keys exist, so anyone who can reach this server can search it, change it and manage it. Create a read-write key to close it: from then on every API call needs a key.'))
      : h('div', { class: 'notice good' }, h('span', { class: 'pill ok' }, 'Keys enforced'),
        h('span', { class: 'grow' }, `A call without a valid key gets 401. A read-only key gets 403 on anything that writes or manages. ${k.server_key ? 'The key given with --key at start is read-write and is not listed below. ' : ''}This console is signed in ${m.key ? `as “${m.key.name}”` : 'with the start key'}.`),
        h('button', { type: 'button', onclick: () => signIn('') }, 'Sign out')),
    nk && h('div', { class: 'secret', role: 'status' },
      h('div', {}, h('b', {}, `Key “${nk.name}” created (${roleLabel(nk.role)}). `), 'Copy it now: this is the only time it is shown. Quarry keeps a hash of it, not the key.', nk.adopted && ' This console is now signed in with it.'),
      h('code', { id: 'new-secret' }, nk.secret),
      h('div', { class: 'inline-form' }, copy, h('button', { type: 'button', class: 'ghost', onclick: () => { adm.newKey = null; render(); } }, 'I have saved it'))),
    h('section', { class: 'card' }, h('div', { class: 'card-head' }, h('h2', {}, 'Keys'), h('span', { class: 'muted small' }, k.persistent ? 'stored as SHA-256 hashes in .quarry/keys.json' : 'kept in memory until the server stops')),
      k.keys.length ? h('div', { class: 'scroll' }, h('table', {}, h('thead', {}, h('tr', {}, h('th', {}, 'Name'), h('th', {}, 'Role'), h('th', {}, 'Starts with'), h('th', {}, 'Created'), h('th', {}, 'Last used'), h('th', {}))),
        h('tbody', {}, k.keys.map((key) => h('tr', {}, h('td', {}, key.name, m.key && m.key.id === key.id && h('span', { class: 'pill plain', style: 'margin-left:8px' }, 'this console')),
          h('td', {}, h('span', { class: `pill ${key.role === 'write' ? '' : 'vec'}` }, roleLabel(key.role))), h('td', { class: 'mono' }, `${key.prefix}…`), h('td', { class: 'nowrap', title: when(key.created) }, ago(key.created)),
          h('td', { class: 'nowrap', title: key.last_used ? when(key.last_used) : '' }, key.last_used ? ago(key.last_used) : 'not since start'),
          h('td', { class: 'num' }, confirmButton('Revoke', 'Click again to revoke', () => adminDo('key', async () => {
            await api(`/api/admin/keys/${key.id}`, { method: 'DELETE' });
            if (adm.newKey && adm.newKey.id === key.id) adm.newKey = null;
            if (m.key && m.key.id === key.id) { state.key = ''; sessionStorage.removeItem('quarry-key'); }
            return `Key “${key.name}” revoked. It stopped working at once.`;
          }))))))))
        : h('div', { class: 'empty' }, h('b', {}, 'No keys yet'), k.server_key ? 'Only the key given at start can call the API.' : 'The API is open to anyone who can reach it.'),
      h('div', { class: 'card-body', style: 'border-top:1px solid var(--line)' }, h('div', { class: 'section-title' }, 'New key'),
        h('div', { class: 'inline-form' }, h('div', { class: 'f grow' }, h('label', { for: 'k-name' }, 'Name, to recognise it by'), name), h('div', { class: 'f' }, h('label', { for: 'k-role' }, 'Role'), role),
          h('button', { class: 'primary', type: 'button', disabled: adm.busy === 'key', onclick: create }, 'Create key')),
        first && h('p', { class: 'muted small', style: 'margin-top:10px' }, 'The first key has to be read-write, so that someone can still manage the server once keys are enforced.')))];
}

function maintenanceCard(c) {
  const res = adm.results[c.name], busy = adm.busy.startsWith(`${c.name}:`);
  const total = c.vector_bytes + c.graph_bytes + c.text_bytes;
  const share = c.graph_nodes ? Math.round(100 * c.deleted / c.graph_nodes) : 0;
  const act = (kind, text, fn) => h('button', { type: 'button', disabled: busy, onclick: () => adminDo(`${c.name}:${kind}`, async () => { adm.results[c.name] = { kind, r: await fn() }; }) }, adm.busy === `${c.name}:${kind}` ? [h('span', { class: 'spin' }), ' Working…'] : text);
  let result = null;
  if (res && res.kind === 'compact') {
    const b = res.r.before, a = res.r.after;
    const row = (name, key, fmt) => { const d = a[key] - b[key]; return h('tr', {}, h('td', {}, name), h('td', { class: 'num mono' }, fmt(b[key])), h('td', { class: 'num mono' }, fmt(a[key])), h('td', { class: `num mono${d < 0 ? ' good-text' : ''}` }, d === 0 ? 'no change' : `${d < 0 ? '−' : '+'}${fmt(Math.abs(d))}`)); };
    result = h('div', { class: 'result' }, h('p', {}, h('b', {}, res.r.dropped ? `Reclaimed ${int(res.r.dropped)} deleted ${res.r.dropped === 1 ? 'entry' : 'entries'} and rebuilt the index in ${millis(res.r.took_ms)}.` : 'Nothing to reclaim: there are no deleted entries.')),
      h('div', { class: 'scroll' }, h('table', { class: 'tight' }, h('thead', {}, h('tr', {}, h('th', {}), h('th', { class: 'num' }, 'Before'), h('th', { class: 'num' }, 'After'), h('th', { class: 'num' }, 'Change'))),
        h('tbody', {}, row('Documents', 'count', int), row('Deleted entries', 'deleted', int), row('Entries in the graph', 'graph_nodes', int), row('Log on disk', 'log_bytes', bytes), row('Graph file on disk', 'graph_file_bytes', bytes), row('Vectors in memory', 'vector_bytes', bytes), row('Graph in memory', 'graph_bytes', bytes)))));
  } else if (res && res.kind === 'verify') {
    const v = res.r, word = { ok: 'Passed', warn: 'Note', fail: 'Failed' };
    result = h('div', { class: 'result' }, h('p', {}, h('b', {}, v.status === 'ok' ? `All ${v.checks.length} checks passed in ${millis(v.took_ms)}.` : v.status === 'warn' ? `No damage found, with something to note (${millis(v.took_ms)}).` : `Problems found (${millis(v.took_ms)}).`)),
      h('div', { class: 'checks' }, v.checks.map((ch) => h('div', { class: 'check' }, h('span', {}, h('span', { class: `pill ${ch.status === 'ok' ? 'ok' : ch.status === 'fail' ? 'bad' : ''}` }, word[ch.status])), h('b', {}, ch.name), h('span', { class: 'muted detail' }, sentence(ch.detail))))));
  }
  return h('section', { class: 'card' },
    h('div', { class: 'card-head' }, h('h2', {}, c.name), h('div', { style: 'display:flex;gap:6px;flex-wrap:wrap' }, h('span', { class: 'pill plain' }, `M ${c.m}`), h('span', { class: 'pill plain' }, `ef_construction ${c.ef_construction}`), h('span', { class: 'pill plain' }, `${c.dim} dimensions · ${c.metric}`))),
    kpiRow([[int(c.count), 'documents'], [int(c.deleted), c.deleted ? `deleted entries, ${share}% of the graph` : 'deleted entries'], [c.persistent ? bytes(c.log_bytes) : 'none', 'log on disk'], [c.persistent ? (c.graph_file_bytes ? bytes(c.graph_file_bytes) : 'not saved') : 'none', 'graph file on disk'], [bytes(total), 'index in memory'], [bytes(c.graph_bytes), 'of which graph']]),
    h('p', { class: 'muted small caption', style: 'padding-top:12px' }, `Graph: ${int(c.graph_nodes)} entries in ${c.max_level + 1} layer${c.max_level === 0 ? '' : 's'}, ${c.avg_degree.toFixed(1)} links each on average, up to ${c.m * 2} in the base layer and ${c.m} above. A deleted document stays in the graph as a stepping stone until compaction rebuilds the index without it.`),
    h('div', { class: 'actions' },
      isReplica() ? null : act('compact', 'Compact and rebuild index', () => api(`/api/collections/${c.name}/compact`, { body: {} })),
      act('verify', 'Verify integrity', () => api(`/api/collections/${c.name}/verify`, { body: {} }))),
    result);
}
function adminMaintenance() {
  if (!state.collections.length) return h('div', { class: 'card empty' }, h('b', {}, 'No collections yet'), isReplica() ? 'They appear here once they have been copied from the primary.' : 'Create one on the Collections page.');
  return [h('p', { class: 'lead', style: 'margin:0' }, isReplica() ? 'This server is a read replica, so compaction is done on its primary and follows here. Verification reads everything back (the tables in memory, every link in the graph, every checksum in the log and the saved graph) and changes nothing.' : 'Compaction rewrites the log and rebuilds the graph and keyword index without deleted entries. Keyword scores and exact scans come out identical afterwards; graph search runs on the rebuilt graph. Verification reads everything back (the tables in memory, every link in the graph, every checksum in the log and the saved graph) and changes nothing.'),
    h('div', { class: 'grid-2' }, state.collections.map(maintenanceCard))];
}

function adminSnapshots() {
  const sn = adm.data.snaps;
  if (!sn) return waiting('Reading snapshots');
  if (!sn.available) return h('div', { class: 'card empty' }, h('b', {}, 'Snapshots need a data directory'), 'This server was started with --memory, so it has nowhere to keep them.');
  const col = h('select', { id: 's-col' }, state.collections.map((c) => h('option', { value: c.name, selected: c.name === state.current }, `${c.name} · ${int(c.count)}`)));
  const name = h('input', { type: 'text', id: 's-name', placeholder: 'optional, e.g. before-reindex', maxlength: 80, autocomplete: 'off', spellcheck: 'false' });
  const take = () => adminDo('snap', async () => { const r = await api('/api/admin/snapshots', { body: { collection: col.value, ...(name.value.trim() ? { name: name.value.trim() } : {}) } }); return `Snapshot “${r.name}” taken in ${millis(r.took_ms)}: ${int(r.documents)} documents, ${bytes(r.bytes)}.`; });
  const row = (x) => {
    const open = adm.restore === x.name;
    const as = open && h('input', { type: 'text', id: 'r-as', value: `${x.collection}-restored`.slice(0, 48), maxlength: 48, 'aria-label': 'Name for the restored collection', autocomplete: 'off', spellcheck: 'false' });
    const go = () => adminDo('snap', async () => { const r = await api(`/api/admin/snapshots/${x.name}/restore`, { body: { as: as.value.trim() } }); adm.restore = ''; return `Restored “${x.name}” as collection “${r.name}” in ${millis(r.took_ms)}: ${int(r.count)} documents.`; });
    if (as) as.addEventListener('keydown', (e) => { if (e.key === 'Enter') go(); });
    return [h('tr', {}, h('td', { class: 'mono' }, x.name), h('td', {}, x.collection), h('td', { class: 'num mono' }, int(x.documents)), h('td', { class: 'num mono' }, bytes(x.bytes)), h('td', { class: 'nowrap', title: ago(x.created) }, stamp(x.created)),
      h('td', { class: 'num nowrap' }, isReplica() ? null : h('button', { type: 'button', onclick: () => { adm.restore = open ? '' : x.name; render(); const el = $('#r-as'); if (el) el.select(); } }, open ? 'Cancel' : 'Restore…'), ' ',
        confirmButton('Delete', 'Click again to delete', () => adminDo('snap', async () => { await api(`/api/admin/snapshots/${x.name}`, { method: 'DELETE' }); return `Snapshot “${x.name}” deleted.`; })))),
      open && h('tr', { class: 'sub' }, h('td', { colspan: 6 }, h('div', { class: 'inline-form' }, h('div', { class: 'f grow' }, h('label', { for: 'r-as' }, 'Restore into a new collection named'), as), h('button', { class: 'primary', type: 'button', disabled: adm.busy === 'snap', onclick: go }, 'Restore'),
        h('span', { class: 'muted small' }, 'Nothing existing is overwritten.'))))];
  };
  return [h('p', { class: 'lead', style: 'margin:0' }, 'A snapshot is a full copy of one collection at one moment: its settings, its log and its graph. Searches keep being answered while it is taken. Restoring checks every file against the snapshot’s checksums and always makes a new collection.', isReplica() && ' This server is a read replica, so a snapshot taken here cannot be restored here.'),
    h('section', { class: 'card' }, h('div', { class: 'card-head' }, h('h2', {}, 'Take a snapshot')),
      h('div', { class: 'card-body' }, state.collections.length ? h('div', { class: 'inline-form' }, h('div', { class: 'f' }, h('label', { for: 's-col' }, 'Collection'), col), h('div', { class: 'f grow' }, h('label', { for: 's-name' }, 'Snapshot name'), name),
        h('button', { class: 'primary', type: 'button', disabled: adm.busy === 'snap', onclick: take }, adm.busy === 'snap' ? [h('span', { class: 'spin' }), ' Working…'] : 'Take snapshot')) : h('p', { class: 'muted' }, 'There are no collections to copy yet.'),
        h('p', { class: 'muted small', style: 'margin-top:10px' }, 'Names use a-z, 0-9, “-” and “_”. Left empty, the name is the collection and the time.'))),
    h('section', { class: 'card' }, h('div', { class: 'card-head' }, h('h2', {}, 'Snapshots'), h('span', { class: 'muted small' }, 'in .quarry/snapshots in the data directory')),
      sn.snapshots.length ? h('div', { class: 'scroll' }, h('table', {}, h('thead', {}, h('tr', {}, h('th', {}, 'Name'), h('th', {}, 'Collection'), h('th', { class: 'num' }, 'Documents'), h('th', { class: 'num' }, 'Size'), h('th', {}, 'Taken'), h('th', {}))), h('tbody', {}, sn.snapshots.map(row))))
        : h('div', { class: 'empty' }, h('b', {}, 'No snapshots yet'), 'Take one before a risky change, and restore it under a new name if you need the old state back.'))];
}

function adminSlow() {
  const sl = adm.data.slow;
  if (!sl) return waiting('Reading the slow query log');
  const ms = h('input', { type: 'number', id: 'slow-ms', min: 0, max: 600000, step: 'any', value: sl.threshold_ms, style: 'width:110px' });
  const save = () => adminDo('slow', async () => { const r = await api('/api/admin/settings', { body: { slow_query_ms: Number(ms.value) } }); return `Searches that take ${r.slow_query_ms} ms or longer are now noted.`; });
  ms.addEventListener('keydown', (e) => { if (e.key === 'Enter') save(); });
  return [h('section', { class: 'card' }, h('div', { class: 'card-head' }, h('h2', {}, 'Slowest recent searches'), h('span', { class: 'muted small' }, `${int(sl.seen)} noted since ${when(sl.since)} · the latest ${sl.capacity} are kept`)),
    h('div', { class: 'card-body', style: 'border-bottom:1px solid var(--line)' }, h('div', { class: 'inline-form' }, h('div', { class: 'f' }, h('label', { for: 'slow-ms' }, 'Note a search that takes at least (ms)'), ms), h('button', { type: 'button', class: 'primary', onclick: save }, 'Save threshold'),
      h('button', { type: 'button', onclick: () => loadAdmin() }, 'Refresh'), sl.entries.length ? h('button', { type: 'button', class: 'ghost', onclick: () => adminDo('slow', async () => { await api('/api/admin/slow', { method: 'DELETE' }); return 'Slow query log cleared.'; }) }, 'Clear log') : null),
      h('p', { class: 'muted small', style: 'margin-top:10px' }, `${sl.persistent ? 'The threshold and the log are kept across restarts.' : 'The threshold and the log are held in memory until the server stops.'} Set the threshold to 0 to note every search.`)),
    sl.entries.length ? h('div', { class: 'scroll' }, h('table', {}, h('thead', {}, h('tr', {}, h('th', { class: 'num' }, 'Took'), h('th', {}, 'Query'), h('th', {}, 'Collection'), h('th', {}, 'Plan'), h('th', { class: 'num' }, 'Searched'), h('th', { class: 'num' }, 'In the engine'), h('th', {}, 'When'))),
      h('tbody', {}, sl.entries.map((e) => h('tr', {}, h('td', { class: 'num mono' }, h('b', {}, micros(e.total_us))),
        h('td', { class: 'wrap' }, e.text ? e.text : e.like != null ? [h('span', { class: 'muted' }, 'like '), h('span', { class: 'mono' }, String(e.like))] : h('span', { class: 'muted' }, e.has_vector ? '(vector only)' : '(no text)'), e.filter && h('div', { class: 'muted small mono' }, `filter ${e.filter}`)),
        h('td', {}, e.collection),
        h('td', { class: 'nowrap' }, h('span', { class: 'pill plain' }, e.exact && e.plan === 'exact' ? 'exact scan, as asked' : planName(e.plan)), h('div', { class: 'muted small', style: 'margin-top:3px' }, `${e.mode} · top ${e.k}${e.ef != null && e.plan === 'graph' ? ` · ef ${e.ef}` : ''}`)),
        h('td', { class: 'num mono' }, e.matched < e.total ? `${int(e.matched)} of ${int(e.total)}` : int(e.total)),
        h('td', { class: 'num mono' }, micros(e.engine_us)), h('td', { class: 'nowrap', title: when(e.at) }, ago(e.at)))))))
      : h('div', { class: 'empty' }, h('b', {}, 'Nothing slow'), `No search has taken ${sl.threshold_ms} ms or longer ${sl.seen ? 'since the log was cleared' : `since ${when(sl.since)}`}.`))];
}

function adminAudit() {
  const au = adm.data.audit;
  if (!au) return waiting('Reading the audit trail');
  const kept = au.retained;
  const who = (a) => a.kind === 'key' ? a.name : a.kind === 'server-key' ? 'start key' : a.kind === 'open' ? 'open access' : a.kind === 'automatic' ? 'the server itself' : 'unknown';
  const value = (k, v) => /bytes/.test(k) && typeof v === 'number' ? bytes(v) : Array.isArray(v) ? v.join(', ') : typeof v === 'number' ? (Number.isInteger(v) ? int(v) : String(v)) : String(v);
  const detail = (d) => Object.entries(d || {}).map(([k, v]) => k === 'error' ? h('span', { class: 'bad-text' }, sentence(String(v))) : h('span', { class: 'tag' }, `${label(k)} `, h('b', {}, value(k, v))));
  return h('section', { class: 'card' }, h('div', { class: 'card-head' }, h('h2', {}, 'Admin actions'), h('span', { class: 'muted small' }, `${int(au.total)} kept${au.total > au.entries.length ? `, latest ${int(au.entries.length)} shown` : ''}`)),
    au.entries.length > 0 && h('div', { class: 'card-body', style: 'border-bottom:1px solid var(--line)' },
      h('p', {}, 'Kept from ', h('b', {}, when(kept.oldest)), ' to ', h('b', {}, when(kept.newest))),
      h('p', { class: 'muted small', style: 'margin-top:4px' }, au.persistent
        ? `${bytes(kept.bytes)} of at most ${bytes(kept.max_bytes)}, in ${kept.files} of up to ${kept.max_files} files: .quarry/audit.log and older ones numbered after it. When they are full the oldest file is deleted to make room.`
        : 'Held in memory until the server stops, the latest 2,000 at most.')),
    au.entries.length ? h('div', { class: 'scroll' }, h('table', {}, h('thead', {}, h('tr', {}, h('th', {}, 'When'), h('th', {}, 'Who'), h('th', {}, 'Action'), h('th', {}, 'On'), h('th', {}, 'Details'), h('th', {}, 'Result'))),
      h('tbody', {}, au.entries.map((e) => h('tr', {}, h('td', { class: 'nowrap', title: ago(e.at) }, stamp(e.at)), h('td', { class: 'nowrap', title: e.from ? `from ${e.from}` : '' }, who(e.actor)), h('td', { class: 'mono nowrap' }, e.action), h('td', { class: 'mono' }, e.target || '–'),
        h('td', { class: 'wrap' }, h('div', { class: 'meta', style: 'margin:0' }, detail(e.detail))), h('td', {}, h('span', { class: `pill ${e.ok ? 'ok' : 'bad'}` }, e.ok ? 'done' : 'refused')))))))
      : h('div', { class: 'empty' }, h('b', {}, 'Nothing recorded yet'), 'Creating or deleting a collection, compaction, integrity checks, snapshots, key changes and setting changes are recorded here.'),
    h('p', { class: 'muted small caption', style: 'padding-top:10px' }, 'Searches and document writes are not admin actions and are not recorded. A key is recorded by name, never by its value.'));
}

function viewAdmin() {
  const tab = adminTab(), m = state.meta || {};
  if (adm.shownTab !== tab) { adm.shownTab = tab; adm.flash = ''; adm.error = adm.loadError || ''; adm.restore = ''; }
  if (m.role !== 'write') return h('div', { class: 'admin' }, m.needs_key ? adminLocked() : waiting('Connecting'));
  const view = { status: adminStatus, keys: adminKeys, maintenance: adminMaintenance, snapshots: adminSnapshots, slow: adminSlow, audit: adminAudit }[tab];
  return h('div', { class: 'admin' },
    h('nav', { class: 'seg tabs', 'aria-label': 'Admin sections' }, ADMIN_TABS.map(([k, name]) => h('a', { href: `#/admin?tab=${k}`, class: k === tab ? 'on' : '', 'aria-current': k === tab ? 'page' : null }, name))),
    adm.error && h('div', { class: 'notice bad', role: 'alert' }, sentence(adm.error)),
    adm.flash && h('div', { class: 'notice good', role: 'status' }, adm.flash),
    view());
}

// ---------- shell ----------
const ROUTES = {
  search: ['Search', viewSearch, ['M21 21l-4.3-4.3', 'M10.5 18a7.5 7.5 0 1 1 0-15 7.5 7.5 0 0 1 0 15z']],
  collections: ['Collections', viewCollections, ['M4 7c0-1.7 3.6-3 8-3s8 1.3 8 3-3.6 3-8 3-8-1.3-8-3z', 'M4 7v5c0 1.7 3.6 3 8 3s8-1.3 8-3V7', 'M4 12v5c0 1.7 3.6 3 8 3s8-1.3 8-3v-5']],
  benchmark: ['Benchmark', viewBench, ['M4 20V10', 'M10 20V4', 'M16 20v-7', 'M22 20H2']],
  api: ['API', viewApi, ['M8 8l-4 4 4 4', 'M16 8l4 4-4 4', 'M13.5 5l-3 14']],
  admin: ['Admin', viewAdmin, ['M12 3l7.5 3v5.5c0 4.6-3.1 8.2-7.5 9.5-4.4-1.3-7.5-4.9-7.5-9.5V6z', 'M9 12l2.2 2.2L15.2 10']],
};
const route = () => { const r = location.hash.replace(/^#\//, '').split('?')[0]; return ROUTES[r] ? r : 'search'; };
// Links can carry a search, as rememberSearch() writes it, and #/benchmark?run=1 starts a run.
const hashParams = () => new URLSearchParams(location.hash.split('?')[1] || '');
// Finds the control that has the focus again once the page has been redrawn:
// the one with the same id, link or label, and when several share it (a button
// on every card), the same one of them. Without this each redraw would send
// people who use the keyboard back to the top of the page.
function focusKeeper() {
  const el = document.activeElement, root = el && ['#nav', '#view'].find((at) => $(at) !== el && $(at).contains(el));
  if (!root) return () => {};
  const mark = (x) => x.id ? `#${x.id}` : `${x.tagName} ${x.getAttribute('href') || x.getAttribute('aria-label') || x.textContent}`;
  const alike = () => [...$(root).querySelectorAll('a, button, input, select, summary')].filter((x) => mark(x) === wanted);
  const wanted = mark(el), at = alike().indexOf(el), typing = el.tagName === 'INPUT' && el.type === 'text' ? [el.selectionStart, el.selectionEnd] : null;
  return () => {
    const now = alike()[at];
    if (!now || document.activeElement === now) return;
    now.focus({ preventScroll: true });
    if (typing) now.setSelectionRange(typing[0], typing[1]);
  };
}
// On a phone the menus scroll sideways: brings the link of this page into sight.
function showCurrent() {
  for (const box of document.querySelectorAll('.rail, .tabs')) {
    const on = box.querySelector('[aria-current]');
    if (!on || box.scrollWidth <= box.clientWidth) continue;
    const b = box.getBoundingClientRect(), a = on.getBoundingClientRect();
    if (a.left < b.left || a.right > b.right) box.scrollLeft += a.left - b.left - (b.width - a.width) / 2;
  }
}
function render() {
  const giveBack = focusKeeper();
  const r = route(), [title, view] = ROUTES[r];
  $('#title').textContent = title;
  document.title = `${title} · Quarry`;
  $('#nav').replaceChildren(...Object.entries(ROUTES).map(([key, [name, , paths]]) => h('a', { href: `#/${key}`, class: key === r ? 'on' : '', 'aria-current': key === r ? 'page' : null }, icon(paths), name)));
  $('#view').replaceChildren(state.meta || r === 'api' ? view() : state.refused ? h('div', { class: 'card empty' }, h('b', {}, 'The server did not let this page in'), state.refused) : waiting('Connecting'));
  giveBack();
  showCurrent();
  $('#theme').textContent = document.documentElement.dataset.theme === 'dark' ? 'Light mode' : 'Dark mode';
}
async function refresh(force) {
  try {
    await loadCollections();
    const before = state.facetsFor;
    await loadFacetsAndMap(force);
    if (force || before !== state.facetsFor) { const typing = document.activeElement && document.activeElement.id === 'q'; if (!typing || force || !state.facets || before === '') render(); else drawMap(); }
  } catch (e) { if (!/key/.test(e.message)) console.warn(e); }
}
async function boot() {
  const params = hashParams();
  if (params.get('in')) state.current = params.get('in');
  try {
    state.meta = await api('/api/meta');
    $('#version').textContent = `v${state.meta.version}`;
    $('#demo-pill').hidden = !state.meta.demo;
    $('#replica-pill').hidden = !isReplica();
    await loadCollections();
    await loadFacetsAndMap(true);
    state.refused = '';
  } catch (e) { state.refused = $('#banner').hidden ? e.message : ''; }   // otherwise the banner says it: a key is needed, or the server is down
  recallSearch(params);
  render();
  if (state.q.text || state.q.like) scheduleSearch(0);
  if (route() === 'benchmark' && params.get('run') === '1') { const b = document.querySelector('.bench-head button'); if (b) b.click(); }
  if (route() === 'admin') loadAdmin();
}

$('#collection').addEventListener('change', async (e) => {
  state.current = e.target.value; localStorage.setItem('quarry-collection', state.current);
  forgetResults();
  await loadFacetsAndMap(true); render(); scheduleSearch(0);
});
$('#theme').addEventListener('click', () => {
  const next = document.documentElement.dataset.theme === 'dark' ? 'light' : 'dark';
  document.documentElement.dataset.theme = next; localStorage.setItem('quarry-theme', next); render();
});
addEventListener('hashchange', async () => {
  cardNotes = {};
  const params = hashParams();
  if (route() === 'search' && (params.get('q') || params.get('like'))) {   // a link followed, or typed into this tab
    Object.assign(state.q, { text: '', mode: 'hybrid', alpha: 0.5, k: 10, ef: 64, filters: {}, like: null });
    if (params.get('in') && params.get('in') !== state.current) { state.current = params.get('in'); await loadCollections().catch(() => {}); await loadFacetsAndMap(true).catch(() => {}); }
    recallSearch(params); scheduleSearch(0);
  } else if (route() === 'search' && state.result) rememberSearch(state.current);
  else if (route() === 'search') scheduleSearch(0);   // what is in the box, if anything
  if (route() === 'collections') await loadCollections().catch(() => {});
  render(); if (route() === 'admin') loadAdmin();
});
// The status tab follows the server while it is on screen.
setInterval(() => { if (route() === 'admin' && adminTab() === 'status' && !document.hidden && !adm.busy && state.meta && state.meta.role === 'write') loadAdmin(); }, 5000);
addEventListener('resize', drawMap);
addEventListener('keydown', (e) => { if (e.key === '/' && document.activeElement.tagName !== 'INPUT') { const q = $('#q'); if (q) { e.preventDefault(); q.focus(); } } });
// While the sample catalogue is still loading, keep counts and the map fresh.
setInterval(() => { const cat = state.collections.find((c) => c.name === 'catalogue'); if (state.meta && state.meta.demo && !state.demoDone && (!cat || cat.count < state.meta.demo_target) && !document.hidden) refresh(false); }, 1500);
boot();
})();
