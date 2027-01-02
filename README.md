# Quarry

A search engine for the retrieval step of AI applications, written in C++20. It stores documents with their vectors, answers "what is most similar to this?" in tens of microseconds, combines that with keyword search and metadata filters, and survives a crash without losing acknowledged writes.

It ships as one self-contained binary: the engine, an HTTP API and a web console.

![Search page: a query, ranked results with vector and keyword ranks, and a map of the collection](docs/search.png)

## Why

Every product that puts a language model on top of private data needs retrieval: find the handful of passages, products or tickets that matter for this question. Vector similarity alone misses exact terms (part numbers, names), keyword search alone misses paraphrases, and real queries nearly always come with conditions ("in stock, under $150"). Quarry does the three together, and lets you measure how accurate the fast path is on your own data.

## What it does

- **Approximate nearest-neighbour search** with an HNSW graph index (cosine, dot product or Euclidean distance).
- **Keyword search** with BM25. Words are matched whatever their case in Latin, Greek and Cyrillic, typographic quotes and dashes separate them as plain ones do, and Chinese and Japanese text is indexed as pairs of characters.
- **Hybrid search**: both result lists merged by reciprocal rank fusion, with a weight you can slide between them.
- **Semantic search with a model you choose**: a collection can have an embedding model turn its texts and queries into vectors, by calling an HTTP endpoint in the OpenAI embeddings format, in batches and with a cache. Clients go on sending only text. See [Calling an embedding model](#calling-an-embedding-model).
- **Metadata filters** (`eq`, `ne`, `lt`, `lte`, `gt`, `gte`, `in`, `nin`, `exists`, combined with AND, or with OR as `"$or": [filter, filter]`). A field that holds a list, such as tags, matches a value the list contains. A document without the field passes `ne`, `nin` and `"exists": false` only. A filter that keeps few documents is answered by an exact scan of just those; a broad one is applied inside the graph search. The response says which plan ran.
- **Why this result?** Ask for an explanation and every hit says how it was ranked: its place and similarity in the vector list, what each query word added to its keyword score, the two parts that add up to its final score, and which plan answered the query. The numbers are the ones the ranker used, so the parts sum to the score.
- **8-bit vectors, if you choose**: a collection can keep its vectors in memory as one byte a number instead of four, and the full ones on disk. Searches find candidates by the small copies and rank them by the full vectors. See [8-bit vectors](#8-bit-vectors).
- **Durable storage**: every write goes to a checksummed write-ahead log before it is acknowledged. A half-written record left by a crash is detected and dropped on the next start. Should a record in the middle of the log be damaged, the log ends there, and everything after it is copied to `docs.log.damaged` rather than lost. What can still be read of that copy can be loaded as a collection of its own. The graph is saved when the server stops, and as it runs whenever a tenth of the collection has changed, so a restart does not rebuild it, not even after a crash.
- **Deletes and compaction**: deleted documents stop appearing immediately, in results and in keyword statistics; compaction reclaims the space and leaves keyword scores and exact scans unchanged to the last digit. It starts by itself once at least half of a collection's entries, and a thousand of them, are deleted.
- **API keys with roles**: read-only keys that can search and fetch, read-write keys that can also index, delete and manage. A key is shown once and stored only as a hash. With no keys the server is open; with one, every call needs a key.
- **HTTPS**: give the server a certificate and its key and it speaks HTTPS and nothing else, with no proxy in front. See [HTTPS](#https).
- **Integrity checks**: one call reads a collection back (every link in the graph, every checksum in the log, the saved graph) and says what, if anything, is wrong.
- **Snapshots**: a full copy of a collection taken while it keeps answering searches, restored later under a new name.
- **Read replicas**: a second server can follow the first, keep a copy of all its collections and answer searches from it, a fraction of a second behind. See [Read replicas](#read-replicas).
- **Server status and a slow query log**: uptime, memory, data size, request counts and timing percentiles for every route, and the slowest recent searches with the plan that answered them. Counts, timings and slow searches are kept across restarts.
- **Audit trail**: every admin action, who did it and whether it worked, kept across restarts in files that never outgrow the size you set.
- **Built-in benchmark**: accuracy against an exact scan, and query time, at several effort settings, on the collection you have loaded.
- **Console**: search with live filters, an explanation panel on every result and a side-by-side comparison of any two, a "More like this" button, a 2D map of the collection, index statistics, the benchmark, API examples, and an Admin page for everything in the last five points. Light and dark themes; works on a phone.

![Benchmark page: accuracy against query time at each effort setting](docs/benchmark.png)

## Quick start

Needs CMake 3.16+ and a C++20 compiler (tested with Apple clang 21). No other dependencies to install, except for [HTTPS](#https), which needs OpenSSL 3 when building.

```bash
cmake -S . -B build
cmake --build build -j
./build/quarry serve --demo
```

Open http://127.0.0.1:7700. `--demo` loads a generated catalogue of 12,000 products so there is something to search.

```
quarry serve [--port 7700] [--host 127.0.0.1] [--data ./quarry-data]
             [--memory] [--key <secret>] [--demo] [--demo-size <n>]
             [--audit-size <megabytes>] [--audit-files <n>] [--no-auto-compact]
             [--embed-host <host:port>]
             [--tls-cert <file> --tls-key <file>]
             [--replica-of <address> [--primary-ca <file>]]
quarry bench [--n 50000] [--dim 128] [--k 10] [--quantisation int8]
```

`--key` gives the server a read-write key from the start: every API call then needs `Authorization: Bearer <secret>`. Setting `QUARRY_KEY` in the environment does the same and keeps the key out of the list of running programs. More keys, including read-only ones, are made on the Admin page (see [Administration](#administration)). Ctrl-C saves each graph and exits cleanly.

## API

```bash
# Create a collection. With the built-in embedder you send text, as you do
# with a model ("http"); with "embedder": "none" you send your own vectors.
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
| `GET /api/meta` | Version, uptime, whether a key is needed, and what the key sent with the call may do |
| `GET` `POST /api/collections` | List, create |
| `GET` `DELETE /api/collections/{name}` | Statistics, drop |
| `POST /api/collections/{name}/docs` | Add or replace documents. One sent again exactly as it is stored is left alone and counted as `unchanged`, so an import can be repeated cheaply |
| `GET /api/collections/{name}/docs?limit=100&after=` | Documents in order of id, up to 1,000 a page. `next` in the answer is the `after` of the following page, or `null` at the end. `vector=true` includes the stored vectors |
| `GET` `DELETE /api/collections/{name}/docs/{id}` | Fetch (with `?vector=true`, its vector too), delete one |
| `PATCH /api/collections/{name}/docs/{id}` | Change some of a document's metadata: in `{"meta": {"price": 99, "sale": null}}` a value replaces the field and `null` removes it. Text, vector and other fields stay, so nothing has to be embedded or sent again |
| `POST /api/collections/{name}/docs/delete` | Delete many at once: `{"ids": [...]}`, or `{"filter": {...}}` for every document that passes. Answers how many were `deleted` |
| `POST /api/collections/{name}/search` | `text` and/or `vector`, or `like` (the id of a stored document, to find others near it), `k`, `mode`, `alpha`, `ef`, `filter`, `exact` (skip the graph and scan), `explain` (say how each hit was ranked), `offset` (skip this many hits, for pages), `fields` (what each hit carries of its document: any of `text`, `meta` and `vector`, whose numbers come as `values`; text and metadata unless given) |
| `GET /api/collections/{name}/facets` | Values and ranges of metadata fields |
| `GET /api/collections/{name}/map?n=1500` | 2D projection of a sample |
| `POST /api/collections/{name}/bench` | Accuracy and speed at several `efs`; for a quantised collection, `recall_unquantised` beside each `recall` |
| `POST /api/collections/{name}/compact` | Reclaim space from deletes; reports documents, entries and sizes before and after |
| `POST /api/collections/{name}/recover` | With `{"as": "new-name"}`: load what can be read of a damaged log's copy as a new collection, and report the records read, the bytes passed over and the deletions of documents the copy does not hold |
| `POST /api/collections/{name}/verify` | Check the collection against its files, changing nothing |
| `POST /api/collections/{name}/snapshot` | Save the graph now |
| `GET /api/replication` | Whether this server is a primary or a replica; for a replica, what it follows and how far behind it is |
| `GET` `POST /api/admin/keys` | List keys; create one with `name` and `role` (`read` or `write`) |
| `DELETE /api/admin/keys/{id}` | Revoke a key |
| `GET` `POST /api/admin/snapshots` | List snapshots; take one of `collection`, optionally with a `name` |
| `POST /api/admin/snapshots/{name}/restore` | Load a snapshot as the new collection named in `as` |
| `DELETE /api/admin/snapshots/{name}` | Delete a snapshot |
| `GET /api/admin/status` | Version, uptime, memory, data directory size, requests and timings per route |
| `GET` `DELETE /api/admin/slow` | The slowest recent searches; clear them |
| `GET` `POST /api/admin/settings` | Read or set `slow_query_ms` |
| `GET /api/admin/audit?limit=100` | Admin actions, newest first, and the period and disk space the kept ones cover (`retained`) |
| `GET /api/admin/replication`, `GET /api/admin/replication/{name}/log` | What a replica reads: the collections, and the log of one from a given place |

Errors are `{"error": "..."}` with status 400, 401, 403, 404, 405, 409, 413, 429, 500 or 502 (the embedding model could not be reached or gave no usable answer).

Settings when creating a collection (only `name` is required; they cannot be changed afterwards):

| Setting | Default | Allowed |
|---|---|---|
| `name` | | 1 to 48 characters from `a-z`, `0-9`, `-` and `_` |
| `dim` | 384 | 2 to 4096 |
| `metric` | `cosine` | `cosine`, `dot`, `l2` |
| `embedder` | `hash` | `hash` (built in, from `text`), `http` (a model turns `text` into vectors) or `none` (you send `vector`) |
| `endpoint`, `model` | | For `http`, where both are required: the address of the embedding endpoint and the name of the model there |
| `embed_batch` | 64 | For `http`, 1 to 2048: the most texts sent in one call |
| `m` | 16 | 4 to 64: links per document in the graph |
| `ef_construction` | 200 | 8 to 1000: effort spent placing each document |
| `quantisation` | `none` | `none` or `int8` (see [8-bit vectors](#8-bit-vectors)) |

Request limits: 10,000 documents and 64 MB per request; an `id` is a string of 1 to 256 characters or a whole number (stored as its text, so `7` and `"7"` are the same document); `text` and `meta` up to 1 MB each per document. A vector must not be all zeros under `cosine`, and under `dot` and `l2` its length must stay below about 9e18 so that scores fit in a 32-bit float. In a search, `k` is held between 1 and 200 and `ef` between 1 and 4000; the response reports the values used. `offset` pages through the first 1,000 results. Send it for every page, 0 for the first: each page is then cut from the same ranking, so none repeats or misses a hit. A field the call does not know, such as a misspelt `filters`, is an error rather than being passed over, and so is an unknown parameter in the address.

### Calling an embedding model

The built-in embedder compares wording. For search by meaning, name a model that is served over HTTP in the OpenAI embeddings format, and the length of its vectors as `dim`:

```bash
curl localhost:7700/api/collections -d '{"name": "articles", "dim": 768, "embedder": "http",
  "endpoint": "http://127.0.0.1:11434/v1/embeddings", "model": "nomic-embed-text"}'

# From here on it is text in, text out.
curl localhost:7700/api/collections/articles/docs -d '{"docs": [{"id": "a1", "text": "Slim laptop with a bright screen"}]}'
curl localhost:7700/api/collections/articles/search -d '{"text": "notebook"}'
```

**This has been tested against a stand-in server that the tests start, and not yet against any real model or provider.** The address and model above show the form; they are not a tested combination.

- **What is sent**: `{"model": "...", "input": ["...", "..."]}`, with up to `embed_batch` texts a call, one call after another. What is expected back is `{"data": [{"index": 0, "embedding": [...]}, ...]}`. Texts go as they are: a model that wants a prefix on queries or documents has to get it from the client.
- **When**: for each document without a `vector` of its own, and for each `text` query except in keyword mode. Changing metadata, compaction, restarts and restoring a snapshot call nothing, as the vectors are in the log.
- **Cache**: the latest texts and their vectors are kept in memory, up to 32 MB a collection, and not sent again. It starts empty with the server, so an import repeated after a restart is sent again in full.
- **Failures**: a busy endpoint (429, 502, 503 or 504) is asked up to three times. Otherwise the call fails with `502` and the reason. A batch of documents is stored whole or not at all; the vectors that did arrive are in the cache, so sending it again carries on where it stopped. A call is given a minute to answer. Keyword search needs no model and goes on working.
- **Time**: a search waits for the model. `embed_us` in the response says how much of `took_us` that was.

**Which addresses may be called.** Anyone who may create a collection chooses its endpoint, so by default only this machine can be named. To allow others, start the server with `--embed-host <host:port>`, once for each. If the endpoint wants a key, put it in `QUARRY_EMBED_KEY`: it is sent as `Authorization: Bearer` to the hosts named with `--embed-host` and to no other, and is never stored or shown. Name `127.0.0.1:<port>` too if a server on this machine needs it.

Only `http://` addresses can be called, so texts and the key travel unencrypted. For an endpoint beyond a private network, run a proxy that adds TLS on this machine and name that.

### 8-bit vectors

```bash
curl localhost:7700/api/collections -d '{"name": "articles", "dim": 768, "embedder": "none", "quantisation": "int8"}'
```

Vectors are most of the memory a collection takes. With `"quantisation": "int8"` each is kept in memory as one signed byte a number with a scale of its own, plus 12 bytes for that scale and for the place of the full vector in the log: 780 bytes instead of 3,072 at 768 dimensions, 140 instead of 512 at 128. The full vectors stay in `docs.log`, where they were already, so the files on disk are no larger.

- **Graph searches** walk by the 8-bit vectors, then put the candidates in order by their full ones, read from disk. Scores are those of the full vectors, to the last digit.
- **Exact scans** stay exact. How far rounding can put a distance out is known, so a scan of the 8-bit vectors can rule out every document that could not be among the nearest and read only the others in full.
- **What it costs**: some accuracy at low effort, where few candidates are kept (see [Measured](#measured)), and a few reads per search. The system usually has those parts of the file in memory; when it does not, a search waits for the disk.
- The benchmark of such a collection, in the console and the API, gives the accuracy of the same graph walked by full vectors beside its own.

It is set when the collection is created, like the other settings. The full vectors need a file to be in, so a server started with `--memory` refuses it.

## HTTPS

```bash
quarry serve --host 0.0.0.0 --tls-cert fullchain.pem --tls-key privkey.pem --key <secret>
```

The console and the API are then at `https://`, and keys and documents travel encrypted. Both files are PEM. Intermediate certificates go in the first one after the server's own, as certificate authorities deliver it.

- **Plain HTTP is refused**: a client that speaks it has its connection closed without an answer, and nothing it asked for is done. But what it sent, its key included, has crossed the network unencrypted by then, so give clients `https://` addresses.
- **Files that cannot be used stop the start**, with a message that names the file: one that is missing or is not PEM, a key that belongs to another certificate, a key with a passphrase. The server never falls back to plain HTTP.
- The files are read once, at the start. After renewing a certificate, restart the server.
- TLS 1.2 and 1.3 are spoken. Client certificates are not asked for; who may do what is decided by [keys](#keys-and-roles).

The cryptography is all [OpenSSL](https://www.openssl.org)'s, which is not part of this repository. CMake uses version 3 if it finds it (`apt-get install libssl-dev`, or `brew install openssl@3`) and says `HTTPS: ON` or `OFF`. `-DQUARRY_TLS=ON` stops when it is missing and `-DQUARRY_TLS=OFF` builds without it. A binary built with it needs the OpenSSL libraries where it runs; one built without refuses `--tls-cert`.

## Read replicas

A replica is a second Quarry server that holds a copy of every collection of a first one, its primary, and keeps up with it. It answers searches and takes no writes, so reads can be spread over machines, and there is a copy when the primary is down.

```bash
# The primary needs a key. This one is given at the start; one made on the Admin page does as well.
QUARRY_KEY=<key> quarry serve --host 10.0.0.5 --data ./primary

# On another machine, or on this one with another --port.
QUARRY_PRIMARY_KEY=<key> quarry serve --replica-of 10.0.0.5:7700 --data ./replica
```

- **How it follows**: about five times a second it asks the primary for what is new in the log of each collection and applies those records in the same order, so its `docs.log` is the primary's byte for byte. Collections created and deleted on the primary come and go here too. The primary gives out only what has reached its disk.
- **What a reader gets**: eventual consistency. Each collection is as the primary's was a moment ago, never a mixture or a different order of writes, but a write acknowledged by the primary may not be here yet. A program that must read what it has just written should read from the primary. Two collections may be at slightly different moments.
- **How far behind**: `GET /api/replication` has `behind_ms`. Every write the primary had acknowledged that long ago is here. It grows while the primary cannot be reached or there is much to catch up with, and is `null` until the replica has caught up once since it started. Between two servers on one Apple M4, writing one document at a time to a collection of 3,000, a write could be read from the replica after 124 ms (median of 300; 95th percentile 201 ms, longest 210 ms). Across a network, or while many documents are written, it takes longer. A benchmark run on the replica holds it up until it is done.
- **Writes** are answered with `403` and the address of the primary. So is compaction, which the replica gets from the primary, and restoring a snapshot. Searching, fetching, verifying, benchmarks and taking snapshots work as usual.
- **After a stop** the replica carries on from the end of its own log. With each request it says how long that is and gives a CRC-32 checksum of all of it, and the primary answers only if its own log begins the same way. If it does not, the replica copies that collection from the start. That happens when the primary has compacted it, or has come back from a crash without the end of its log. Until the copy is complete the old one goes on answering, which for that time takes memory and disk for both.
- **Same results**: keyword searches, exact scans and filters give what the primary gives. The graph is built here from the same documents in the same order. One that the primary loaded from a saved file and then added to may have other links, so an approximate search may now and then differ in a hit, as it may after a restart.

**Keys.** The replica sends the key in `QUARRY_PRIMARY_KEY` with every request, as `Authorization: Bearer`, and the primary checks it as it does any other. It must be a read-write key, as a log holds deleted documents until it is compacted, and a read-only key may not see those. A primary without any key gives its logs to nobody. Give the primary a certificate (see [HTTPS](#https)) and follow it as `--replica-of https://10.0.0.5:7700`: everything is then encrypted, and the replica checks that the certificate is for that address and from an authority this machine trusts before it sends its key. For a certificate you signed yourself, name it with `--primary-ca <file>`. Over plain HTTP the key and the documents can be read on the way, and nothing proves to the replica that it is talking to the right server, so use that on a private network only. Keys are not copied: the replica has its own, and is open until it is given one.

**Data directory.** A replica deletes and replaces collections to match its primary, so it refuses to start on a directory that holds collections of its own. To turn a replica into an ordinary server, for example because the primary is lost, stop it and start it on the same directory without `--replica-of`. It then has every write it had copied, takes new ones, and cannot be made to follow again with that directory. Nothing does this by itself: there is no automatic failover.

A replica is not a backup. What is deleted on the primary is deleted here a moment later, and a primary started on an empty directory empties its replicas too. [Snapshots](#snapshots) are for that, and one taken on a replica stays there whatever the primary does.

A collection that [calls an embedding model](#calling-an-embedding-model) has the replica call it for the text of a query, so the replica must be able to reach that address and may need its own `--embed-host`.

## Administration

The console has an Admin page, and everything on it is an API call you can make yourself.

![Admin page: request counts and timings by route, memory and storage](docs/admin.png)

### Keys and roles

```bash
# The first key must be read-write. The reply holds the key: it is shown this once.
curl localhost:7700/api/admin/keys -d '{"name": "ops", "role": "write"}'
# {"id": "5b0c27e1", "name": "ops", "role": "write", "prefix": "qk_3f9a1c", "secret": "qk_3f9a1c..."}

curl localhost:7700/api/admin/keys -H 'Authorization: Bearer qk_3f9a1c...' \
  -d '{"name": "website search", "role": "read"}'
```

- With **no keys**, the API is open to anyone who can reach it, and the Admin page says so. The one exception is a browser acting for a page on another site: its `POST`, `PATCH` and `DELETE` requests get `403`, so visiting a web page cannot change a server running on your machine. Nor can one read it by pointing a domain name at `127.0.0.1`: bound to this machine only, which is the default, a server without keys answers calls made to an address, to `localhost` or to a private name, and gives `403` to any other.
- With **at least one key** (one made here, or the one given with `--key`), every call under `/api/` except `/api/meta` needs `Authorization: Bearer <key>`. Without a valid key the answer is `401`.
- A **read-only** key may use every `GET` on collections, plus search and the benchmark. Anything that writes, deletes or manages, and everything under `/api/admin/`, answers `403`.
- A **read-write** key may do everything. The key given with `--key` is one of these.
- Only the SHA-256 of a key is stored (in `.quarry/keys.json` in the data directory, readable by its owner only). A key sent with a call is hashed and compared with every stored hash in constant time.
- Revoking a key stops it at once. The last read-write key cannot be revoked while read-only keys remain, so the server is never left with nobody able to manage it. Revoke the last key of all and the server is open again.
- If the key file cannot be read, the server refuses to start rather than start open. To recover from a lost key, stop the server and delete `.quarry/keys.json`.

The console asks for a key when the server needs one and keeps it for the browser tab. Signed in with a read-only key it searches as usual and explains why it cannot do the rest.

### Maintenance

For each collection the page shows documents, deleted entries still in the graph, the size of the log and the graph file, memory in use and the graph settings.

- **Compact** rewrites the log and rebuilds the graph and keyword index without deleted entries, then reports the figures before and after. Keyword scores and exact scans are identical afterwards; graph search runs on the rebuilt graph. Searches go on while it works and writes wait; for that time it needs memory for a second copy of the vectors, graph and word index. The server checks every half a minute and compacts a collection by itself when at least half of its entries, and at least a thousand, are deleted; the audit trail records it as automatic. `--no-auto-compact` leaves it to you. A replica never starts one: it gets the primary's.
- **Recover** is offered on the Collections page when a start found the log damaged part-way. It reads the kept copy past the damage, a byte at a time until a whole record with a good checksum begins, and loads what it finds as a new collection. The collection it came from is not changed: the kept records are older than anything written since, and part of their history is missing, so replaying them over it could undo a later change or bring back a deleted document. The report names up to 100 documents that the copy deletes without holding.
- **Verify** checks, without changing anything: that the tables in memory agree; that every vector is finite (and of length one for cosine); that every link in the graph points at a node on that level, with no node linked to itself or twice to a neighbour, and how many nodes the entry point can reach; that the keyword statistics match the live documents; that every record in the log passes its checksum and replaying them gives the documents in memory; and that the saved graph and the settings file are intact. Each check comes back as passed or failed with the reason.

### Snapshots

```bash
curl localhost:7700/api/admin/snapshots -d '{"collection": "articles", "name": "before-reindex"}'
curl localhost:7700/api/admin/snapshots/before-reindex/restore -d '{"as": "articles-old"}'
```

A snapshot is a folder under `.quarry/snapshots` in the data directory holding the collection's settings, its log up to the last acknowledged write, its graph, and a manifest with the size and checksum of each file. Searches go on while it is taken; writes wait until it is done, so the files describe one moment. It is written under a temporary name and renamed when complete.

Restoring checks every file against the manifest, refuses a snapshot that does not match, and always loads into a new collection name, so nothing is overwritten. The restored collection answers exactly as the original did when the snapshot was taken, graph search included, because the graph is copied rather than rebuilt.

Snapshot names use `a-z`, `0-9`, `-` and `_` (1 to 80 characters), the same letters as collection names. Anything else, such as `..` or a name with a slash, is refused before a path is built from it. A server started with `--memory` has nowhere to keep snapshots.

### Status, slow queries and the audit trail

- **Status** reports the version, uptime, memory held by the process now and at its peak, memory accounted for by vectors, graph and text, the size of the data directory, and for each route the number of requests and errors with median, 95th and 99th percentile and slowest handling time. Calls turned away with 401 or 403 are counted. Counting goes on across restarts, from the time given as `since`.
- **Slow queries**: a search that takes at least `slow_query_ms` (20 by default, kept across restarts) is noted with its text, filter, mode, plan, how many documents it searched and how long it spent in the engine. The latest 200 are kept and listed slowest first. Set the threshold to 0 to note every search.
- **Across restarts**: counts, timings and slow queries are written to `.quarry/stats.json`, readable by its owner only, every half a minute and when the server stops, so a crash loses half a minute of them at most. Each write replaces the last, and the file stays small however long the server runs. To start the counts again, stop the server and delete the file; a server started with `--memory` writes none.
- **Audit trail**: creating or deleting a collection, compaction, verification, graph saves, snapshots, key changes and setting changes are each appended to `.quarry/audit.log` with the time, who did it (the key's name, never its value), the details and whether it worked or was refused. The file uses the same checksummed record format as the document log and is read back on start. Searches and document writes are not recorded.
- **Size of the audit trail**: it takes at most 20 MB, in up to 5 files; `--audit-size` (in megabytes) and `--audit-files` change that. When `audit.log` has filled its share it becomes `audit.log.1`, the one before it `audit.log.2` and so on, and the oldest file is deleted to make room. The Admin page shows the period the kept entries cover. To keep more, copy the numbered files elsewhere or raise the limit. A log from a version without a limit, or from a run with a higher one, is brought under it at the next start by dropping the oldest entries.

Hybrid search takes the best 50 of each list, or five times `k` if that is more, and ranks a document by its place in both. The vector list comes from a walk through a graph, which is approximate and can pass a near document by. Fusion would read that as the document being far away. So a document the keyword list found and the walk did not is compared with the query directly and takes the place its distance earns. On the sample catalogue, "Marlowe Aero 420" names three products; the walk finds two, and the third, fourth nearest of 12,000, used to be missing from the first ten results. It is now second, as it is with `"exact": true`. A document that neither the walk nor the keywords found is still not in the results, and a rank in the vector list is a rank among the candidates, which can be better than its rank among all documents.

## Measured

On an Apple M4, one core, release build.

`quarry bench --n 20000 --dim 128`: 20,000 clustered vectors, 10 neighbours per query, indexed at about 9,000 vectors a second. An exact scan takes 167 µs per query.

| Effort (`ef`) | Accuracy (recall@10) | Median query | Queries a second |
|---:|---:|---:|---:|
| 8 | 96.7% | 6 µs | 151,000 |
| 16 | 99.2% | 8 µs | 115,000 |
| 32 | 99.95% | 14 µs | 71,000 |
| 64 | 100% | 24 µs | 41,500 |
| 128 | 100% | 50 µs | 19,800 |

On the 12,000-product sample catalogue (256 dimensions), `ef` 16 finds 99.9% of true neighbours in 11 µs against 182 µs for an exact scan. A full hybrid search through the HTTP API, with filters, takes about 0.5 to 1.5 ms.

A write is acknowledged once it is on the disk. On macOS that means `F_FULLFSYNC`, which waits for the drive; `fsync` there returns while the data may still be in the drive's cache, where a power cut loses it. The wait is the cost of a write: 300 documents sent one at a time took a median of 4.1 ms each (0.17 ms with `fsync` alone), and one request with 2,000 documents took 167 ms (147 ms), as a request is flushed once. So send documents in batches. A file system that refuses the full flush gets `fsync`.

With 8-bit vectors, `quarry bench --n 20000 --dim 128 --quantisation int8` indexes the same vectors twice, in full and quantised, and measures both with the same queries. Vectors take 140 bytes each in memory instead of 512, 3.66 times less. With `--n 5000 --dim 768` they take 780 instead of 3,072, 3.94 times less.

| Effort (`ef`) | Recall@10, 8-bit | Recall@10, full vectors | Median query, 8-bit | Median query, full vectors |
|---:|---:|---:|---:|---:|
| 8 | 95.8% | 96.7% | 11 µs | 10 µs |
| 16 | 99.1% | 99.2% | 16 µs | 12 µs |
| 32 | 99.95% | 99.95% | 22 µs | 20 µs |
| 64 | 100% | 100% | 32 µs | 34 µs |
| 128 | 100% | 100% | 56 µs | 73 µs |

Medians of three runs. The machine was doing other work at the time, so compare the two columns of times with each other and not with the table above. The parts of the log that were read were in the system's memory.

These are small collections that fit in memory on one machine; the numbers say nothing about behaviour at hundreds of millions of vectors.

## How it is built

```
src/
  vecmath.hpp     distances
  quantise.hpp    8-bit vectors, distances between them and how far those can be out
  hnsw.hpp        graph index: insert, search with a filter bitmap, save/load
  text.hpp        tokeniser, BM25 index and its per-word explanation, built-in embedder
  embed.hpp       calls to an embedding model: which are allowed, batches, cache
  filter.hpp      metadata filter parsing and matching
  wal.hpp         checksummed write-ahead log
  collection.hpp  ties the above together: query planning, fusion, explanations, compaction, integrity checks
  db.hpp          collections on disk
  admin.hpp       API keys, audit trail, snapshots, request timings, slow query log
  tls.hpp         certificates and keys, handed to OpenSSL
  replica.hpp     following another server and copying its logs
  server.hpp      HTTP API, access control and the embedded console
  main.cpp        command line
ui/               console (plain HTML, CSS and JavaScript, compiled into the binary)
tests/tests.cpp   tests for every layer, including the HTTP API end to end
tests/cli.cmake   tests for the command line
```

The data directory is created readable by its owner only. In it, a collection is a folder holding `config.json`, `docs.log` (records of `[length][crc32][payload]`) and `graph.snap` (the graph plus the log offset it covers; anything after that offset is replayed on start). Keys, settings, request statistics, the audit log and snapshots live in a `.quarry` folder beside the collections. A server locks its data directory while it runs, so a second one started on the same directory stops with an error instead of damaging the logs.

## Tests

```bash
ctest --test-dir build --output-on-failure
```

To run some of them, give the test program part of a name: `./build/quarry_tests snapshots`.

To run them with checks for memory errors and undefined behaviour, or for data races, as CI does on every push:

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DQUARRY_SANITIZE=address,undefined   # or thread
cmake --build build-asan && ctest --test-dir build-asan --output-on-failure
```

They cover distance functions, graph accuracy against brute force, BM25 ranking, filters, hybrid fusion, explanations whose parts add up to the reported score in every mode and plan, log recovery from torn and corrupted tails, snapshot restore, compaction that leaves every result exactly as it was, quantised collections that give the same exact results as full ones through writes, compaction and restarts, a stand-in embedding model that finds documents sharing no word with the query and fails in every way the client handles, facets, the collection map, and the HTTP API's status codes. For replicas: separate servers on ports and data directories of their own, where every kind of write arrives and is refused when sent to the replica, searches give the same scores, a replica that was killed catches up, one left behind by a compaction copies everything while it goes on answering, and a primary killed while writing, or back without the end of its log, ends up with a replica that agrees with it. For HTTPS, with certificates made during the run: the console and the API answer, plain HTTP gets nothing and changes nothing, every kind of unusable file stops the start, and a replica sends nothing to a primary whose certificate it cannot check. For administration: SHA-256 against published vectors, keys kept only as hashes, 401 and 403 on every kind of route for each role, integrity checks that find a flipped byte in the log or the graph file, snapshots that restore to identical answers and refuse damaged files and unsafe names, request counts and a slow query log that are still there after the server is stopped and started again, and an audit trail that survives a restart and a torn write and stays under its size limit through thousands of entries.

## Limits

- **The built-in embedder measures wording, not meaning.** It hashes words, word pairs and letter triples into a vector, so it tolerates typos ("wireles hedphones") and reordering but does not know that "laptop" and "notebook" are related. For semantic search, [have a model called](#calling-an-embedding-model), or compute embeddings yourself and send them as `vector`.
- **Calling a model has not been tried with a real provider**, only with a stand-in, and works over plain `http://` only.
- Each server holds everything in memory. No sharding. [Replicas](#read-replicas) spread reads, not writes, run a little behind, and do not take over by themselves when the primary fails.
- **Durability has been tested against a killed process, not a power cut.** The tests cut logs short and damage them by hand; nobody has pulled the plug on a machine. On Linux the flush is `fsync`, and the Linux build is compiled and tested by CI only.
- Writes to a collection are serialised. Searches run at the same time as each other and as a write, and one made during a large batch sees the documents added so far.
- Without `--tls-cert` keys are sent in clear text; use [HTTPS](#https) for anything beyond a private network. Calls to an embedding model are plain HTTP either way. Until the first key is made, anyone who can reach the server can make it.
- 8-bit quantisation shrinks the vectors only. The graph, texts and metadata stay in memory as they are, and adding a document still writes its full vector to the log.

## Licence

MIT. Vendored: [cpp-httplib](https://github.com/yhirose/cpp-httplib) and [nlohmann/json](https://github.com/nlohmann/json), both MIT (licences in `third_party/`).
