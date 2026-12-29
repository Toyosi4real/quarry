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
const shown = (k, v) => typeof v === 'number' ? (k === 'price' ? `$${v.toLocaleString('en-US', { minimumFractionDigits: 2, maximumFractionDigits: 2 })}` : Number.isInteger(v) ? String(v) : String(+v.toFixed(3))) : typeof v === 'boolean' ? (v ? 'yes' : 'no') : String(v);

const state = {
  meta: null, collections: [], current: localStorage.getItem('quarry-collection') || '',
  key: sessionStorage.getItem('quarry-key') || '',
  q: { text: '', mode: 'hybrid', alpha: 0.5, k: 10, ef: 64, filters: {} },
  facets: null, map: null, result: null, group: -1, hot: null, facetsFor: '', lastError: '',
  open: new Set(), compare: [],
};

async function api(path, opts = {}) {
  const headers = { ...(opts.body ? { 'Content-Type': 'application/json' } : {}), ...(state.key ? { Authorization: `Bearer ${state.key}` } : {}) };
  const res = await fetch(path, { method: opts.method || (opts.body ? 'POST' : 'GET'), headers, body: opts.body ? JSON.stringify(opts.body) : undefined });
  let data = null;
  try { data = await res.json(); } catch (e) { /* not JSON */ }
  if (res.status === 401) { showKeyPrompt(); throw new Error('This server needs a key.'); }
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
  b.replaceChildren(h('span', {}, 'This server was started with a key. Enter it to continue.'), input, h('button', { class: 'primary', type: 'button', onclick: go }, 'Unlock'));
  input.focus();
}
function showLoading(count, target) {
  const b = $('#banner');
  if (b.dataset.kind === 'key') return;
  if (!target || count >= target) { if (b.dataset.kind === 'load') { b.hidden = true; b.dataset.kind = ''; } return; }
  b.dataset.kind = 'load'; b.className = 'banner'; b.hidden = false;
  b.replaceChildren(h('span', { class: 'spin' }), h('span', {}, `Loading the sample catalogue: ${int(count)} of ${int(target)} products indexed. You can search already.`),
    h('div', { class: 'progress' }, h('i', { style: `width:${(100 * count / target).toFixed(1)}%` })));
}

// ---------- collections ----------
const currentStats = () => state.collections.find((c) => c.name === state.current) || null;
async function loadCollections() {
  const data = await api('/api/collections');
  state.collections = data.collections;
  if (!currentStats()) state.current = state.collections.length ? state.collections[0].name : '';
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
function requestBody() {
  const q = state.q;
  const body = { text: q.text.trim(), mode: q.mode, k: q.k, explain: true };
  if (q.mode !== 'keyword') body.ef = q.ef;
  if (q.mode === 'hybrid') body.alpha = q.alpha;
  const f = filterJson();
  if (Object.keys(f).length) body.filter = f;
  return body;
}
function scheduleSearch(delay = 160) { clearTimeout(searchTimer); searchTimer = setTimeout(runSearch, delay); }
async function runSearch() {
  const c = currentStats();
  const seq = ++searchSeq;
  if (!c || !state.q.text.trim()) { state.result = null; state.lastError = ''; paintResults(); return; }
  try {
    const r = await api(`/api/collections/${c.name}/search`, { body: requestBody() });
    if (seq !== searchSeq) return;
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
    oninput: (e) => { q.text = e.target.value; scheduleSearch(); }, onkeydown: (e) => { if (e.key === 'Enter') scheduleSearch(0); } });
  const modes = [['hybrid', 'Hybrid'], ['vector', 'Vector'], ['keyword', 'Keyword']];
  const seg = h('div', { class: 'seg', role: 'group', 'aria-label': 'Search mode' }, modes.map(([m, name]) => h('button', { type: 'button', class: q.mode === m ? 'on' : '', 'aria-pressed': String(q.mode === m),
    onclick: () => { q.mode = m; render(); scheduleSearch(0); } }, name)));
  const slider = (name, min, max, step, value, show, set, title) => {
    const out = h('output', { class: 'mono' }, show(value));
    return h('label', { class: 'field', title }, name, h('input', { type: 'range', min, max, step, value, oninput: (e) => { const v = +e.target.value; set(v); out.textContent = show(v); scheduleSearch(60); } }), out);
  };
  const controls = h('div', { class: 'controls' }, seg,
    q.mode === 'hybrid' && slider('Balance', 0, 1, 0.05, q.alpha, (v) => v === 0.5 ? 'even' : v > 0.5 ? `${Math.round(v * 100)}% vector` : `${Math.round((1 - v) * 100)}% keyword`, (v) => { q.alpha = v; }, 'How much the vector ranking counts against the keyword ranking'),
    q.mode !== 'keyword' && slider('Effort (ef)', 8, 512, 8, q.ef, (v) => String(v), (v) => { q.ef = v; }, 'How many candidates the graph search keeps: higher is more accurate and slower'),
    h('label', { class: 'field' }, 'Results', h('select', { onchange: (e) => { q.k = +e.target.value; scheduleSearch(0); } }, [5, 10, 20, 50].map((n) => h('option', { value: n, selected: q.k === n }, n)))));

  const facets = state.facets || {};
  const filterEls = Object.entries(facets).map(([field, f]) => {
    const cur = q.filters[field] || (q.filters[field] = { type: f.type });
    const id = `f-${field}`;
    if (f.type === 'number') {
      const num = (key, ph) => h('input', { type: 'number', placeholder: ph, value: cur[key] ?? '', 'aria-label': `${label(field)} ${key === 'min' ? 'at least' : 'at most'}`, oninput: (e) => { cur[key] = e.target.value; scheduleSearch(); } });
      return h('div', { class: 'f' }, h('label', {}, label(field)), h('div', { class: 'range' }, num('min', String(Math.floor(f.min))), h('span', { class: 'muted' }, 'to'), num('max', String(Math.ceil(f.max)))));
    }
    if (f.more) return null;
    return h('div', { class: 'f' }, h('label', { for: id }, label(field)), h('select', { id, onchange: (e) => { cur.eq = e.target.value; scheduleSearch(0); } },
      h('option', { value: '' }, 'Any'), f.values.map((v) => h('option', { value: v.value, selected: cur.eq === v.value }, f.type === 'boolean' ? (v.value === 'true' ? 'Yes' : 'No') : `${v.value} (${int(v.count)})`))));
  }).filter(Boolean);
  const anyFilter = Object.keys(filterJson()).length > 0;
  const examples = c.name === 'catalogue' ? h('div', { class: 'chips' }, EXAMPLES.map((t) => h('button', { type: 'button', class: 'chip', onclick: () => { q.text = t; $('#q').value = t; scheduleSearch(0); } }, t))) : null;

  const left = h('div', {},
    h('div', { class: 'card query' },
      h('div', { class: 'query-row' }, h('div', { class: 'box' }, icon(['M21 21l-4.3-4.3', 'M10.5 18a7.5 7.5 0 1 1 0-15 7.5 7.5 0 0 1 0 15z']), input), h('button', { class: 'primary', type: 'button', onclick: () => scheduleSearch(0) }, 'Search')),
      controls, examples,
      filterEls.length ? h('div', { class: 'filters' }, filterEls, anyFilter && h('div', { class: 'f' }, h('label', {}, '\u00a0'), h('button', { type: 'button', class: 'ghost', onclick: () => { q.filters = {}; render(); scheduleSearch(0); } }, 'Clear filters'))) : null),
    h('div', { id: 'status', class: 'status' }), h('div', { id: 'compare' }), h('div', { id: 'hits', class: 'hits' }), h('div', { id: 'request', style: 'margin-top:16px' }));

  const groups = (state.map && state.map.groups) || [];
  const side = h('aside', { class: 'side' },
    h('div', { class: 'card' },
      h('div', { class: 'card-head' }, h('h2', {}, 'Vector map'), h('span', { class: 'muted small' }, state.map ? `${int(state.map.points.length)} sampled` : '')),
      h('div', { class: 'map-wrap' }, h('canvas', { id: 'map', role: 'img', 'aria-label': 'Scatter plot of sampled document vectors with the query and results marked' })),
      groups.length ? h('div', { class: 'legend' }, h('span', { class: 'muted small', style: 'align-self:center;margin-right:4px' }, `Highlight ${label(state.map.group_field)}`),
        groups.map((g, i) => h('button', { type: 'button', class: `chip${state.group === i ? ' on' : ''}`, 'aria-pressed': String(state.group === i), onclick: () => { state.group = state.group === i ? -1 : i; render(); } }, g))) : null,
      h('p', { class: 'caption muted small' }, 'Each dot is a document, placed by the two directions in which the vectors differ most. Documents with similar wording sit together. Blue rings are the current results; the amber diamond is your query.')));
  queueMicrotask(() => { paintResults(); wireMap(); });
  return h('div', { class: 'search-grid' }, left, side);
}

function paintResults() {
  const status = $('#status'), hits = $('#hits'), req = $('#request'), cmp = $('#compare');
  if (!status) return;
  const r = state.result;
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
    for (const id of [...state.open]) if (!present.has(id)) state.open.delete(id);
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
      return h('article', { class: `card hit${fresh ? ' fresh' : ''}${open ? ' open' : ''}${comparing ? ' picked' : ''}`, style: `animation-delay:${Math.min(i, 12) * 18}ms`, onmouseenter: () => { state.hot = hit.id; drawMap(); }, onmouseleave: () => { state.hot = null; drawMap(); } },
        h('div', { class: 'n' }, String(i + 1).padStart(2, '0')),
        h('div', {},
          h('div', { class: 'text' }, hit.text ? (words && words.size ? markWords(hit.text, words) : hit.text) : h('span', { class: 'muted' }, '(no text stored)')),
          h('div', { class: 'meta' }, Object.entries(hit.meta || {}).map(([key, val]) => h('span', { class: 'tag' }, `${label(key)} `, h('b', {}, shown(key, val))))),
          h('div', { class: 'why' },
            f && h('span', { class: 'bar', title: `Share of this result's score from each ranking: ${Math.round(100 * vw / tot)}% vector, ${Math.round(100 * kw / tot)}% keyword` }, h('i', { class: 'v', style: `width:${100 * vw / tot}%` }), h('i', { class: 'k', style: `width:${100 * kw / tot}%` })),
            v ? h('span', { class: 'pill vec' }, `Vector #${v.rank} · ${v.similarity.toFixed(3)}`) : r.mode === 'hybrid' && h('span', { class: 'muted' }, 'not in vector top list'),
            k ? h('span', { class: 'pill kw' }, `Keyword #${k.rank} · ${k.score.toFixed(2)}`) : r.mode === 'hybrid' && h('span', { class: 'muted' }, 'no keyword match'),
            h('span', { class: 'id' }, hit.id)),
          e && h('div', { class: 'acts' },
            h('button', { type: 'button', class: `link${open ? ' on' : ''}`, 'data-why': i, 'aria-expanded': String(open), 'aria-controls': `why-${i}`,
              onclick: toggle(i, 'why', () => { if (open) state.open.delete(hit.id); else state.open.add(hit.id); }) },
              icon(['M6 9l6 6 6-6']), open ? 'Hide explanation' : 'Why this result?'),
            r.hits.length > 1 && h('button', { type: 'button', class: `link${comparing ? ' on' : ''}`, 'data-cmp': i, 'aria-pressed': String(comparing), title: 'Put two results side by side',
              onclick: toggle(i, 'cmp', () => { state.compare = comparing ? state.compare.filter((id) => id !== hit.id) : [...state.compare, hit.id].slice(-2); }) },
              icon(['M8 4v16', 'M16 4v16', 'M4 8h4', 'M16 16h4']), comparing ? 'Comparing' : 'Compare')),
          open && explainPanel(r, hit, i)));
    }));
  }
  const c = currentStats();
  const curl = `curl -s ${location.origin}/api/collections/${c ? c.name : ''}/search \\\n  -H 'Content-Type: application/json'${state.key ? " \\\n  -H 'Authorization: Bearer <key>'" : ''} \\\n  -d '${JSON.stringify(requestBody()).replace(/'/g, "'\\''")}'`;
  req.replaceChildren(h('details', {}, h('summary', {}, 'Show this search as an API request'), h('pre', {}, curl)));
  drawMap();
}

// ---------- why this result ----------
const planName = (plan) => ({ graph: 'graph search', exact: 'exact scan of filtered documents', keyword: 'keyword index', none: 'nothing to search' }[plan] || plan);
const ordinal = (n) => { const t = n % 100, o = n % 10; return `${n}${t >= 11 && t <= 13 ? 'th' : o === 1 ? 'st' : o === 2 ? 'nd' : o === 3 ? 'rd' : 'th'}`; };
const sentence = (t) => `${t.charAt(0).toUpperCase()}${t.slice(1)}.`;
const share = (x, of) => `${Math.max(0, Math.min(100, 100 * x / (of || 1))).toFixed(1)}%`;
// Splits text the way the engine does, so the words marked are the words scored.
function markWords(text, words) {
  const out = [];
  let last = 0;
  for (const m of text.matchAll(/[0-9A-Za-z\u0080-\uffff]+/g)) {
    const term = m[0].replace(/[A-Z]/g, (ch) => ch.toLowerCase());
    if (!words.has(term)) continue;
    if (m.index > last) out.push(text.slice(last, m.index));
    out.push(h('mark', { title: `"${term}" adds ${words.get(term).toFixed(2)} to the keyword score` }, m[0]));
    last = m.index + m[0].length;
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
  if (!pts.length) { ctx.fillStyle = css('--muted'); ctx.font = `13px ${css('--sans')}`; ctx.textAlign = 'center'; ctx.fillText('No documents to draw yet', w / 2, hgt / 2); return; }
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

function collectionCard(c) {
  const total = Math.max(1, c.vector_bytes + c.graph_bytes + c.text_bytes);
  const mem = [['Vectors', c.vector_bytes], ['Graph', c.graph_bytes], ['Text', c.text_bytes]];
  const note = h('span', { class: 'note muted small' });
  const act = (text, fn, cls) => h('button', { type: 'button', class: cls || '', onclick: async (e) => { e.target.disabled = true; note.className = 'note muted small'; note.textContent = 'Working…'; try { note.textContent = await fn(); } catch (err) { note.className = 'note error'; note.textContent = err.message; } e.target.disabled = false; } }, text);
  let armed = false;
  const del = h('button', { type: 'button', class: 'danger', onclick: async () => {
    if (!armed) { armed = true; del.textContent = 'Click again to delete for good'; setTimeout(() => { armed = false; del.textContent = 'Delete'; }, 4000); return; }
    try { await api(`/api/collections/${c.name}`, { method: 'DELETE' }); await refresh(true); } catch (err) { note.className = 'note error'; note.textContent = err.message; }
  } }, 'Delete');
  return h('section', { class: 'card' },
    h('div', { class: 'card-head' }, h('h2', {}, c.name), h('div', { style: 'display:flex;gap:6px;flex-wrap:wrap' },
      h('span', { class: 'pill plain' }, `${c.dim} dimensions`), h('span', { class: 'pill plain' }, c.metric), h('span', { class: 'pill plain' }, c.embedder === 'hash' ? 'built-in embedder' : 'client vectors'), h('span', { class: 'pill plain' }, c.persistent ? 'on disk' : 'in memory'))),
    h('div', { class: 'kpis' },
      [[int(c.count), 'documents'], [int(c.deleted), 'deleted, not yet compacted'], [bytes(total), 'in memory'], [c.persistent ? bytes(c.log_bytes) : 'none', 'log on disk'], [c.avg_degree.toFixed(1), 'links per document'], [String(c.max_level + 1), 'graph layers']]
        .map(([v, l]) => h('div', { class: 'kpi' }, h('div', { class: 'v' }, v), h('div', { class: 'l' }, l)))),
    h('div', { class: 'card-body split' },
      h('div', {}, h('div', { class: 'section-title' }, 'Memory'), h('div', { class: 'mem' }, mem.map(([name, n]) => h('div', { class: 'mem-row' }, name, h('div', { class: 'track' }, h('i', { style: `width:${100 * n / total}%` })), h('span', { class: 'mono' }, bytes(n))))),
        h('div', { class: 'section-title', style: 'margin-top:18px' }, 'Graph layers'),
        h('table', {}, h('thead', {}, h('tr', {}, h('th', {}, 'Layer'), h('th', { class: 'num' }, 'Documents whose top layer this is'))),
          h('tbody', {}, c.levels.length ? c.levels.slice().reverse().map((l) => h('tr', {}, h('td', {}, l.level === 0 ? '0 (base)' : String(l.level)), h('td', { class: 'num mono' }, int(l.nodes)))) : h('tr', {}, h('td', { colspan: 2, class: 'muted' }, 'Empty'))))),
      h('div', {}, h('div', { class: 'section-title' }, 'Links per document, base layer'), c.count ? degreeChart(c.degree_hist) : h('p', { class: 'muted' }, 'No documents yet.'),
        h('p', { class: 'muted small', style: 'margin-top:8px' }, `Each document links to up to ${c.m * 2} neighbours in the base layer and ${c.m} in the layers above. Built with ef_construction ${c.ef_construction}.`),
        c.recovered_from_snapshot ? h('p', { class: 'muted small' }, 'On the last start the graph was restored from its snapshot instead of being rebuilt.') : null,
        c.torn_bytes_dropped ? h('p', { class: 'muted small' }, `On the last start ${int(c.torn_bytes_dropped)} bytes of an unfinished write were dropped from the log.`) : null)),
    h('div', { class: 'actions' },
      act('Compact', async () => { const r = await api(`/api/collections/${c.name}/compact`, { body: {} }); await refresh(true); return r.dropped ? `Dropped ${int(r.dropped)} deleted documents.` : 'Nothing to compact.'; }),
      c.persistent ? act('Save snapshot', async () => { await api(`/api/collections/${c.name}/snapshot`, { body: {} }); return 'Snapshot saved.'; }) : null, del, note));
}

function viewCollections() {
  const err = h('div', { class: 'error', style: 'margin-top:10px' });
  const f = { name: h('input', { type: 'text', id: 'c-name', placeholder: 'articles', autocomplete: 'off' }), dim: h('input', { type: 'number', id: 'c-dim', value: 384, min: 2, max: 4096 }),
    metric: h('select', { id: 'c-metric' }, ['cosine', 'dot', 'l2'].map((m) => h('option', { value: m }, m))),
    embedder: h('select', { id: 'c-emb' }, h('option', { value: 'hash' }, 'Built-in (text in, no model)'), h('option', { value: 'none' }, 'None (I send vectors)')) };
  const create = async () => {
    err.textContent = '';
    try {
      await api('/api/collections', { body: { name: f.name.value.trim(), dim: Number(f.dim.value), metric: f.metric.value, embedder: f.embedder.value } });
      state.current = f.name.value.trim(); localStorage.setItem('quarry-collection', state.current);
      await refresh(true);
    } catch (e) { err.textContent = e.message; }
  };
  const field = (lab, el) => h('div', { class: 'f' }, h('label', { for: el.id }, lab), el);
  return h('div', { style: 'display:grid;gap:20px' },
    state.collections.length ? h('div', { class: 'grid-2' }, state.collections.map(collectionCard)) : h('div', { class: 'card empty' }, h('b', {}, 'No collections yet'), 'Create one below, then add documents through the API.'),
    h('section', { class: 'card', style: 'max-width:900px' }, h('div', { class: 'card-head' }, h('h2', {}, 'New collection')),
      h('div', { class: 'card-body' }, h('div', { class: 'form' }, field('Name', f.name), field('Dimensions', f.dim), field('Distance', f.metric), field('Embedder', f.embedder),
        h('div', { class: 'f' }, h('label', {}, '\u00a0'), h('button', { class: 'primary', type: 'button', onclick: create }, 'Create'))), err,
        h('p', { class: 'muted small', style: 'margin-top:12px' }, 'Dimensions must match the vectors you will send. With the built-in embedder any size works; 256 to 512 is a good range.'))));
}

// ---------- benchmark view ----------
let benchResult = null, benchFor = '', benchBusy = false, benchError = '';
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
  if (benchFor !== c.name) { benchResult = null; benchFor = c.name; benchError = ''; }
  const queries = h('select', { id: 'b-q' }, [100, 200, 500, 1000].map((n) => h('option', { value: n, selected: n === 200 }, n)));
  const k = h('select', { id: 'b-k' }, [1, 10, 20, 50].map((n) => h('option', { value: n, selected: n === 10 }, n)));
  const run = async () => {
    benchBusy = true; benchError = ''; render();
    try { benchResult = await api(`/api/collections/${c.name}/bench`, { body: { queries: +queries.value, k: +k.value } }); } catch (e) { benchError = e.message; }
    benchBusy = false; render();
  };
  const r = benchResult;
  const best = r && r.runs.find((x) => x.recall >= 0.99);
  return h('div', {},
    h('p', { class: 'lead' }, 'The graph index trades a little accuracy for a lot of speed. This runs real queries against this collection twice: once by comparing against every document (always right, slow), and once through the graph at several effort settings. Accuracy is the share of the true nearest neighbours the graph found.'),
    h('section', { class: 'card' },
      h('div', { class: 'bench-head' }, h('div', { class: 'f' }, h('label', { class: 'muted small', for: 'b-q' }, 'Queries'), queries), h('div', { class: 'f' }, h('label', { class: 'muted small', for: 'b-k' }, 'Neighbours each'), k),
        h('button', { class: 'primary', type: 'button', disabled: benchBusy, onclick: run }, benchBusy ? [h('span', { class: 'spin' }), ' Measuring…'] : r ? 'Run again' : 'Run benchmark'),
        benchError && h('span', { class: 'error' }, benchError),
        r && h('span', { class: 'muted small', style: 'margin-left:auto' }, `${int(r.queries)} queries · ${int(r.count)} documents · ${r.dim} dimensions · one core`)),
      r ? [
        h('div', { class: 'kpis' }, [[micros(r.exact.p50_us), 'exact scan, median'], best ? [micros(best.p50_us), `graph at ef ${best.ef}, median`] : [micros(r.runs[r.runs.length - 1].p50_us), `graph at ef ${r.runs[r.runs.length - 1].ef}, median`],
          best ? [`${(r.exact.p50_us / best.p50_us).toFixed(1)}×`, 'faster at 99% accuracy or better'] : [`${(r.runs[r.runs.length - 1].recall * 100).toFixed(1)}%`, 'best accuracy reached'], [`${(Math.max(...r.runs.map((x) => x.recall)) * 100).toFixed(2)}%`, 'highest accuracy']]
          .map(([v, l]) => h('div', { class: 'kpi' }, h('div', { class: 'v' }, v), h('div', { class: 'l' }, l)))),
        h('div', { class: 'card-body' }, benchChart(r)),
        h('div', { class: 'card-body', style: 'padding-top:0' }, h('table', {}, h('thead', {}, h('tr', {}, h('th', {}, 'Effort (ef)'), h('th', { class: 'num' }, 'Accuracy'), h('th', { class: 'num' }, 'Median'), h('th', { class: 'num' }, '95th percentile'), h('th', { class: 'num' }, 'Queries a second'))),
          h('tbody', {}, r.runs.map((x) => h('tr', {}, h('td', { class: 'mono' }, x.ef), h('td', { class: 'num mono' }, `${(x.recall * 100).toFixed(2)}%`), h('td', { class: 'num mono' }, micros(x.p50_us)), h('td', { class: 'num mono' }, micros(x.p95_us)), h('td', { class: 'num mono' }, int(x.qps)))),
            h('tr', {}, h('td', {}, 'Exact scan'), h('td', { class: 'num mono' }, '100.00%'), h('td', { class: 'num mono' }, micros(r.exact.p50_us)), h('td', { class: 'num mono' }, micros(r.exact.p95_us)), h('td', { class: 'num mono' }, int(r.exact.qps))))))]
        : h('div', { class: 'empty' }, h('b', {}, benchBusy ? 'Measuring…' : 'No measurement yet'), benchBusy ? 'This takes a few seconds.' : `Run it to see how the graph performs on the ${int(c.count)} documents in ${c.name}.`)));
}

// ---------- API view ----------
function viewApi() {
  const c = currentStats(), name = c ? c.name : 'articles', o = location.origin;
  const auth = state.meta && state.meta.needs_key ? " \\\n  -H 'Authorization: Bearer <key>'" : '';
  const block = (verb, path, text, code) => h('section', { class: 'card' }, h('div', { class: 'card-body' }, h('h3', {}, h('span', { class: `verb ${verb === 'POST' ? 'post' : verb === 'DELETE' ? 'del' : ''}` }, verb), h('span', { class: 'mono' }, path)), h('p', { class: 'muted' }, text), code && h('pre', {}, code)));
  return h('div', { class: 'api' },
    h('p', { class: 'lead' }, 'Everything the console does goes through this HTTP API. Requests and responses are JSON.'),
    block('POST', '/api/collections', 'Create a collection. "embedder": "hash" turns text into vectors inside Quarry; "none" means you send a vector with every document.', `curl -s ${o}/api/collections${auth} \\\n  -H 'Content-Type: application/json' \\\n  -d '{"name":"articles","dim":384,"metric":"cosine","embedder":"hash"}'`),
    block('POST', '/api/collections/{name}/docs', 'Add or replace up to 10,000 documents. A document has an id, and text, a vector, or both. The batch is checked first: one bad document rejects all of it.', `curl -s ${o}/api/collections/${name}/docs${auth} \\\n  -H 'Content-Type: application/json' \\\n  -d '{"docs":[{"id":"a1","text":"Refund policy for annual plans","meta":{"team":"billing","year":2026}}]}'`),
    block('POST', '/api/collections/{name}/search', 'Search by text, by vector, or both. "mode" is hybrid, vector, keyword or auto. Filters accept a value, or lt, lte, gt, gte, ne and in. With "explain": true every hit says how it was ranked: its place and similarity in the vector list, what each query word added to its keyword score, and the two parts that add up to its score.', `curl -s ${o}/api/collections/${name}/search${auth} \\\n  -H 'Content-Type: application/json' \\\n  -d '{"text":"refund annual plan","k":5,"mode":"hybrid","explain":true,"filter":{"team":"billing","year":{"gte":2025}}}'`),
    block('GET', '/api/collections/{name}/docs/{id}', 'Fetch one document.', `curl -s ${o}/api/collections/${name}/docs/a1${auth}`),
    block('DELETE', '/api/collections/{name}/docs/{id}', 'Delete one document. Space is reclaimed by the next compaction.', `curl -s -X DELETE ${o}/api/collections/${name}/docs/a1${auth}`),
    block('POST', '/api/collections/{name}/bench', 'Measure accuracy and speed of the graph against an exact scan on this collection.', `curl -s ${o}/api/collections/${name}/bench${auth} \\\n  -H 'Content-Type: application/json' -d '{"queries":200,"k":10,"efs":[16,64,256]}'`),
    block('POST', '/api/collections/{name}/compact', 'Rewrite the log and rebuild the indexes without deleted documents.', null),
    block('GET', '/api/collections', 'List collections with their size, memory use and graph shape. Also: GET /api/collections/{name}, /facets and /map.', null),
    block('DELETE', '/api/collections/{name}', 'Delete a collection and its files.', null));
}

// ---------- shell ----------
const ROUTES = {
  search: ['Search', viewSearch, ['M21 21l-4.3-4.3', 'M10.5 18a7.5 7.5 0 1 1 0-15 7.5 7.5 0 0 1 0 15z']],
  collections: ['Collections', viewCollections, ['M4 7c0-1.7 3.6-3 8-3s8 1.3 8 3-3.6 3-8 3-8-1.3-8-3z', 'M4 7v5c0 1.7 3.6 3 8 3s8-1.3 8-3V7', 'M4 12v5c0 1.7 3.6 3 8 3s8-1.3 8-3v-5']],
  benchmark: ['Benchmark', viewBench, ['M4 20V10', 'M10 20V4', 'M16 20v-7', 'M22 20H2']],
  api: ['API', viewApi, ['M8 8l-4 4 4 4', 'M16 8l4 4-4 4', 'M13.5 5l-3 14']],
};
const route = () => { const r = location.hash.replace(/^#\//, '').split('?')[0]; return ROUTES[r] ? r : 'search'; };
// Links can carry a query: #/search?q=standing+desk&mode=keyword, and #/benchmark?run=1 starts a run.
const hashParams = () => new URLSearchParams(location.hash.split('?')[1] || '');
function render() {
  const r = route(), [title, view] = ROUTES[r];
  $('#title').textContent = title;
  document.title = `${title} · Quarry`;
  $('#nav').replaceChildren(...Object.entries(ROUTES).map(([key, [name, , paths]]) => h('a', { href: `#/${key}`, class: key === r ? 'on' : '', 'aria-current': key === r ? 'page' : null }, icon(paths), name)));
  const active = document.activeElement, keep = active && active.id === 'q' ? [active.selectionStart, active.selectionEnd] : null;
  $('#view').replaceChildren(view());
  if (keep) { const q = $('#q'); if (q) { q.focus(); q.setSelectionRange(keep[0], keep[1]); } }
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
  try {
    state.meta = await api('/api/meta');
    $('#version').textContent = `v${state.meta.version}`;
    $('#demo-pill').hidden = !state.meta.demo;
    await loadCollections();
    await loadFacetsAndMap(true);
  } catch (e) { /* the key prompt is already showing, or the server is down */ }
  const params = hashParams();
  if (params.get('q')) state.q.text = params.get('q');
  if (['hybrid', 'vector', 'keyword'].includes(params.get('mode'))) state.q.mode = params.get('mode');
  render();
  if (state.q.text) scheduleSearch(0);
  if (route() === 'benchmark' && params.get('run') === '1') { const b = document.querySelector('.bench-head button'); if (b) b.click(); }
}

$('#collection').addEventListener('change', async (e) => {
  state.current = e.target.value; localStorage.setItem('quarry-collection', state.current);
  state.q.filters = {}; state.result = null; state.group = -1; state.lastError = '';
  await loadFacetsAndMap(true); render(); scheduleSearch(0);
});
$('#theme').addEventListener('click', () => {
  const next = document.documentElement.dataset.theme === 'dark' ? 'light' : 'dark';
  document.documentElement.dataset.theme = next; localStorage.setItem('quarry-theme', next); render();
});
addEventListener('hashchange', async () => { if (route() === 'collections') await loadCollections().catch(() => {}); render(); });
addEventListener('resize', drawMap);
addEventListener('keydown', (e) => { if (e.key === '/' && document.activeElement.tagName !== 'INPUT') { const q = $('#q'); if (q) { e.preventDefault(); q.focus(); } } });
// While the sample catalogue is still loading, keep counts and the map fresh.
setInterval(() => { const cat = state.collections.find((c) => c.name === 'catalogue'); if (state.meta && state.meta.demo && (!cat || cat.count < state.meta.demo_target) && !document.hidden) refresh(false); }, 1500);
boot();
})();
