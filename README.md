# Quarry

A search engine for the retrieval step of AI applications, written in C++20. It stores documents with their vectors, answers "what is most similar to this?" in tens of microseconds, combines that with keyword search and metadata filters, and survives a crash without losing acknowledged writes.

It ships as one self-contained binary: the engine, an HTTP API and a web console.

![Search page: a query, ranked results with vector and keyword ranks, and a map of the collection](docs/search.png)

## Why

Every product that puts a language model on top of private data needs retrieval: find the handful of passages, products or tickets that matter for this question. Vector similarity alone misses exact terms (part numbers, names), keyword search alone misses paraphrases, and real queries nearly always come with conditions ("in stock, under $150"). Quarry does the three together, and lets you measure how accurate the fast path is on your own data.

## What it does

- **Approximate nearest-neighbour search** with an HNSW graph index (cosine, dot product or Euclidean distance).
- **Keyword search** with BM25.
- **Hybrid search**: both result lists merged by reciprocal rank fusion, with a weight you can slide between them.
- **Metadata filters** (`eq`, `ne`, `lt`, `lte`, `gt`, `gte`, `in`, combined with AND). A field that holds a list, such as tags, matches a value the list contains. A filter that keeps few documents is answered by an exact scan of just those; a broad one is applied inside the graph search. The response says which plan ran.
- **Why this result?** Ask for an explanation and every hit says how it was ranked: its place and similarity in the vector list, what each query word added to its keyword score, the two parts that add up to its final score, and which plan answered the query. The numbers are the ones the ranker used, so the parts sum to the score.
- **Durable storage**: every write goes to a checksummed write-ahead log before it is acknowledged. A half-written record left by a crash is detected and dropped on the next start. The graph is saved as a snapshot so a restart does not rebuild it.
- **Deletes and compaction**: deleted documents stop appearing immediately; compaction reclaims the space.
- **Built-in benchmark**: accuracy against an exact scan, and query time, at several effort settings, on the collection you have loaded.
- **Console**: search with live filters, an explanation panel on every result and a side-by-side comparison of any two, a 2D map of the collection, index statistics, the benchmark, and API examples. Light and dark themes; works on a phone.

![Benchmark page: accuracy against query time at each effort setting](docs/benchmark.png)

## Quick start

Needs CMake 3.16+ and a C++20 compiler (tested with Apple clang 21). No other dependencies to install.

```bash
cmake -S . -B build
cmake --build build -j
./build/quarry serve --demo
```

Open http://127.0.0.1:7700. `--demo` loads a generated catalogue of 12,000 products so there is something to search.

```
quarry serve [--port 7700] [--host 127.0.0.1] [--data ./quarry-data]
             [--memory] [--key <secret>] [--demo] [--demo-size <n>]
quarry bench [--n 50000] [--dim 128] [--k 10]
```

`--key` requires `Authorization: Bearer <secret>` on every API call. Ctrl-C saves snapshots and exits cleanly.

## API

```bash
# Create a collection. With the built-in embedder you send text;
# with "embedder": "none" you send your own vectors.
curl localhost:7700/api/collections -d '{"name": "articles", "dim": 256, "metric": "cosine"}'

# Add or replace documents (up to 64 MB a request).
curl localhost:7700/api/collections/articles/docs -d '{"docs": [
  {"id": "a1", "text": "How to rotate API keys safely", "meta": {"team": "security", "year": 2026}},
  {"id": "a2", "text": "Rotating log files with logrotate", "meta": {"team": "infra", "year": 2024}}
]}'

# Search.
curl localhost:7700/api/collections/articles/search -d '{
  "text": "rotate keys", "k": 5, "mode": "hybrid", "alpha": 0.5, "ef": 64,
  "filter": {"year": {"gte": 2025}, "team": "security"}
}'
```

A hit reports its fused score and where it ranked in each list:

```json
{"id": "sku-007003", "score": 0.984,
 "vector": {"rank": 1, "similarity": 0.585},
 "keyword": {"rank": 3, "score": 10.62},
 "meta": {"brand": "Marlowe", "price": 128.99, "in_stock": true}}
```

### Why this result?

Add `"explain": true` to a search and each hit carries the working behind its score. Nothing is computed for it unless you ask.

```bash
curl localhost:7700/api/collections/catalogue/search -d '{
  "text": "quiet mechanical keyboard", "k": 1, "alpha": 0.7, "explain": true
}'
```

```json
{"id": "sku-007003", "score": 0.9815,
 "explain": {
   "summary": "ranked 1st by vector similarity, 5th by keywords",
   "fusion": {"alpha": 0.7,
     "vector":  {"rank": 1, "reciprocal": 1.0,    "weight": 0.7, "contribution": 0.7},
     "keyword": {"rank": 5, "reciprocal": 0.9385, "weight": 0.3, "contribution": 0.2815}},
   "vector": {"rank": 1, "similarity": 0.5853, "distance": 0.4147, "metric": "cosine", "candidates": 50},
   "keyword": {"rank": 5, "score": 10.62, "matched_terms": 3, "candidates": 50,
     "length": 21, "average_length": 25.16, "length_norm": 0.876, "documents": 12000,
     "terms": [
       {"term": "keyboard",   "tf": 1, "df": 1560, "idf": 2.040, "tf_weight": 1.073, "score": 2.19},
       {"term": "mechanical", "tf": 1, "df": 192,  "idf": 4.133, "tf_weight": 1.073, "score": 4.43},
       {"term": "quiet",      "tf": 1, "df": 288,  "idf": 3.728, "tf_weight": 1.073, "score": 4.00}]}}}
```

(Numbers shortened here.) Reading it:

- **Score.** Each list gives a hit `61 / (60 + rank)`, so first place is worth 1 and a hit missing from a list gets 0. `alpha` weights the vector side and `1 - alpha` the keyword side. The two `contribution` values add up to `score`: 0.7 + 0.2815 = 0.9815.
- **Keywords.** Each query word adds `idf * tf_weight`. `idf` is larger the fewer documents contain the word (`df` of `documents`). `tf_weight` grows with how often the word occurs in this text (`tf`) and shrinks for a text longer than average (`length_norm` above 1). The `score` values of the words add up to the keyword score. A query word the text does not contain is listed with `tf` 0.
- **Vector.** The distance to the query, the similarity shown to people, and the hit's place among the candidates fetched. In hybrid mode only the place counts.
- A hit found by one list only has a `null` rank in the other, and is still measured against it so you can see how far outside it fell.

In vector mode the score is the similarity; in keyword mode it is the sum of the words. The response also gets a top-level `explain` with the plan and the reason for it, for example `"the filter keeps 300 of 12000 documents, within the 2000 an exact scan is used for, so the query was compared with each of them"`.

In the console, every result has a "Why this result?" panel showing the same breakdown with the matched words marked in the text, and "Compare" puts any two results side by side.

| Method and path | Purpose |
|---|---|
| `GET /api/meta` | Version, uptime, whether a key is needed |
| `GET` `POST /api/collections` | List, create |
| `GET` `DELETE /api/collections/{name}` | Statistics, drop |
| `POST /api/collections/{name}/docs` | Add or replace documents |
| `GET` `DELETE /api/collections/{name}/docs/{id}` | Fetch, delete one |
| `POST /api/collections/{name}/search` | `text` and/or `vector`, `k`, `mode`, `alpha`, `ef`, `filter`, `exact` (skip the graph and scan), `explain` (say how each hit was ranked) |
| `GET /api/collections/{name}/facets` | Values and ranges of metadata fields |
| `GET /api/collections/{name}/map?n=1500` | 2D projection of a sample |
| `POST /api/collections/{name}/bench` | Accuracy and speed at several `efs` |
| `POST /api/collections/{name}/compact` | Reclaim space from deletes |
| `POST /api/collections/{name}/snapshot` | Save the graph now |

Errors are `{"error": "..."}` with status 400, 401, 404, 409, 413, 429 or 500.

Settings when creating a collection (only `name` is required; they cannot be changed afterwards):

| Setting | Default | Allowed |
|---|---|---|
| `name` | | 1 to 48 characters from `a-z`, `0-9`, `-` and `_` |
| `dim` | 384 | 2 to 4096 |
| `metric` | `cosine` | `cosine`, `dot`, `l2` |
| `embedder` | `hash` | `hash` (built in, from `text`) or `none` (you send `vector`) |
| `m` | 16 | 4 to 64: links per document in the graph |
| `ef_construction` | 200 | 8 to 1000: effort spent placing each document |

Request limits: 10,000 documents and 64 MB per request; an `id` is a string of 1 to 256 characters or a whole number (stored as its text, so `7` and `"7"` are the same document); `text` up to 1 MB per document. In a search, `k` is held between 1 and 200 and `ef` between 1 and 4000; the response reports the values used.

## Measured

On an Apple M4, one core, release build.

`quarry bench --n 20000 --dim 128`: 20,000 clustered vectors, 10 neighbours per query, indexed at about 5,400 vectors a second. An exact scan takes 271 µs per query.

| Effort (`ef`) | Accuracy (recall@10) | Median query | Queries a second |
|---:|---:|---:|---:|
| 8 | 96.7% | 8 µs | 124,000 |
| 16 | 99.2% | 10 µs | 94,000 |
| 32 | 99.95% | 17 µs | 57,000 |
| 64 | 100% | 28 µs | 35,000 |
| 128 | 100% | 59 µs | 16,900 |

On the 12,000-product sample catalogue (256 dimensions), `ef` 16 finds 99.8% of true neighbours in 15 µs against 349 µs for an exact scan. A full hybrid search through the HTTP API, with filters, takes about 0.5 to 1.5 ms.

These are small collections that fit in memory on one machine; the numbers say nothing about behaviour at hundreds of millions of vectors.

## How it is built

```
src/
  vecmath.hpp     distances
  hnsw.hpp        graph index: insert, search with a filter bitmap, save/load
  text.hpp        tokeniser, BM25 index and its per-word explanation, built-in embedder
  filter.hpp      metadata filter parsing and matching
  wal.hpp         checksummed write-ahead log
  collection.hpp  ties the above together: query planning, fusion, explanations, snapshots, compaction
  db.hpp          collections on disk
  server.hpp      HTTP API and the embedded console
  main.cpp        command line
ui/               console (plain HTML, CSS and JavaScript, compiled into the binary)
tests/tests.cpp   8,376 checks, including the HTTP API end to end
```

On disk, a collection is a folder holding `config.json`, `docs.log` (records of `[length][crc32][payload]`) and `graph.snap` (the graph plus the log offset it covers; anything after that offset is replayed on start).

## Tests

```bash
ctest --test-dir build --output-on-failure
```

They cover distance functions, graph accuracy against brute force, BM25 ranking, filters, hybrid fusion, explanations whose parts add up to the reported score in every mode and plan, log recovery from torn and corrupted tails, snapshot restore, compaction, facets, the collection map, and the HTTP API's status codes.

## Limits

- **The built-in embedder measures wording, not meaning.** It hashes words, word pairs and letter triples into a vector, so it tolerates typos ("wireles hedphones") and reordering but does not know that "laptop" and "notebook" are related. For semantic search, compute embeddings with a model and send them as `vector`.
- One process, one machine, everything in memory. No replication or sharding.
- Writes to a collection are serialised; searches run concurrently with each other.
- The key is a single shared secret sent in clear text; put TLS in front of it for anything beyond a private network.
- Vectors are stored as 32-bit floats with no quantisation.

## Licence

MIT. Vendored: [cpp-httplib](https://github.com/yhirose/cpp-httplib) and [nlohmann/json](https://github.com/nlohmann/json), both MIT (licences in `third_party/`).
