// Zero-dependency ESM Wasm chunk loader implementing ADR-010 (`kova.wasm.chunks.v1`).
// Supports:
// - Manifest validation (`format === "kova.wasm.chunks.v1"`)
// - Dependency DAG auto-loading with cycle detection
// - Concurrent in-flight request deduplication
// - Immutable CacheStorage lookup/population keyed by content-hashed URL
// - SHA-256 integrity verification (`crypto.subtle.digest`) or `WebAssembly.instantiateStreaming`
// - Shared `WebAssembly.Memory` & `kova:web_pal` imports injection
// - Exponential retry backoff and event-driven `requestIdleCallback` prefetch (0 idle busy loops)

export const WASM_CHUNKS_FORMAT = 'kova.wasm.chunks.v1';

function toHex(bytes) {
  let out = '';
  for (let i = 0; i < bytes.length; i += 1) {
    out += bytes[i].toString(16).padStart(2, '0');
  }
  return out;
}

function toBase64(bytes) {
  if (typeof Buffer !== 'undefined') {
    return Buffer.from(bytes).toString('base64');
  }
  let bin = '';
  for (let i = 0; i < bytes.length; i += 1) {
    bin += String.fromCharCode(bytes[i]);
  }
  return btoa(bin);
}

async function computeSha256(arrayBuffer) {
  const digest = await globalThis.crypto.subtle.digest('SHA-256', arrayBuffer);
  return new Uint8Array(digest);
}

function hasValidIntegrity(spec) {
  return Boolean(spec && (spec.sha256 || spec.integrity));
}

async function verifyBytesIntegrity(bytes, spec) {
  if (!hasValidIntegrity(spec)) return;
  const digest = await computeSha256(bytes);
  if (spec.sha256) {
    const actualHex = toHex(digest);
    if (actualHex !== String(spec.sha256).toLowerCase()) {
      throw new Error(`Chunk ${spec.id} SHA-256 mismatch: expected ${spec.sha256}, got ${actualHex}`);
    }
  }
  if (spec.integrity) {
    const raw = String(spec.integrity);
    if (raw.startsWith('sha256-')) {
      const expected = raw.slice('sha256-'.length);
      const actualHex = toHex(digest);
      const actualB64 = toBase64(digest);
      if (expected !== actualHex && expected !== actualB64) {
        throw new Error(`Chunk ${spec.id} SRI mismatch`);
      }
    }
  }
}

export function createChunkLoader({
  manifestUrl = '/assets/chunks/manifest.json',
  manifest: initialManifest = null,
  importsFactory = null,
  sharedMemory = null,
  fetchImpl = (...args) => globalThis.fetch(...args),
  cacheStorage = null,
  cacheName = 'kova-wasm-chunks-v1',
  scheduleIdle = null,
  maxRetries = 2,
  baseBackoffMs = 50,
} = {}) {
  let manifest = initialManifest;
  const chunkSpecs = new Map();
  const states = new Map();
  const instances = new Map();
  const inFlight = new Map();
  const stats = {
    dedupHits: 0,
    cacheHits: 0,
    networkFetches: 0,
    loadedChunks: 0,
    failedLoads: 0,
  };

  function indexManifest(m) {
    if (!m || m.format !== WASM_CHUNKS_FORMAT) {
      throw new Error(`Unsupported chunk manifest format: ${m ? m.format : 'null'}`);
    }
    if (!Array.isArray(m.chunks)) {
      throw new Error('Chunk manifest missing chunks array');
    }
    manifest = m;
    chunkSpecs.clear();
    for (const spec of m.chunks) {
      if (!spec || !spec.id) {
        throw new Error('Chunk spec missing id');
      }
      if (chunkSpecs.has(spec.id)) {
        throw new Error(`Duplicate chunk id: ${spec.id}`);
      }
      chunkSpecs.set(spec.id, spec);
      if (!states.has(spec.id)) {
        states.set(spec.id, 'not-loaded');
      }
    }
    return m;
  }

  if (initialManifest) {
    indexManifest(initialManifest);
  }

  async function loadManifest() {
    if (manifest) return manifest;
    const res = await fetchImpl(manifestUrl);
    if (!res.ok) {
      throw new Error(`Failed to load chunk manifest (${res.status}): ${manifestUrl}`);
    }
    const parsed = await res.json();
    return indexManifest(parsed);
  }

  function buildImports(spec) {
    if (typeof importsFactory === 'function') {
      return importsFactory(spec, sharedMemory);
    }
    if (sharedMemory) {
      return { env: { memory: sharedMemory } };
    }
    return {};
  }

  async function getCache() {
    if (!cacheStorage || typeof cacheStorage.open !== 'function') return null;
    return cacheStorage.open(cacheName);
  }

  async function fetchAndInstantiate(spec) {
    const imports = buildImports(spec);
    const cache = await getCache();
    if (cache) {
      const cached = await cache.match(spec.url);
      if (cached) {
        stats.cacheHits += 1;
        const buf = await cached.arrayBuffer();
        await verifyBytesIntegrity(buf, spec);
        const instantiated = await WebAssembly.instantiate(buf, imports);
        return instantiated.instance;
      }
    }

    let lastErr = null;
    for (let attempt = 0; attempt <= maxRetries; attempt += 1) {
      try {
        stats.networkFetches += 1;
        const res = await fetchImpl(spec.url);
        if (!res || !res.ok) {
          throw new Error(`Chunk fetch failed (${res ? res.status : 'no-response'}): ${spec.url}`);
        }

        // Fast streaming path when no explicit hash pre-check is required and no CacheStorage copy is needed.
        const canStream = !hasValidIntegrity(spec)
          && !cache
          && typeof WebAssembly.instantiateStreaming === 'function'
          && typeof res.clone === 'function'
          && String(res.headers && res.headers.get ? (res.headers.get('content-type') || '') : '').includes('application/wasm');

        if (canStream) {
          const streamed = await WebAssembly.instantiateStreaming(res, imports);
          return streamed.instance;
        }

        const buf = await res.arrayBuffer();
        await verifyBytesIntegrity(buf, spec);
        if (cache) {
          const cloneRes = new Response(buf.slice(0), {
            headers: { 'content-type': 'application/wasm' },
          });
          await cache.put(spec.url, cloneRes);
        }
        const instantiated = await WebAssembly.instantiate(buf, imports);
        return instantiated.instance;
      } catch (err) {
        lastErr = err;
        // Never retry integrity mismatches.
        if (String(err && err.message || '').includes('mismatch')) {
          throw err;
        }
        if (attempt < maxRetries && baseBackoffMs > 0) {
          const delay = Math.min(30000, baseBackoffMs * (2 ** attempt));
          await new Promise((resolve) => setTimeout(resolve, delay));
        }
      }
    }
    throw lastErr || new Error(`Failed to load chunk ${spec.id}`);
  }

  async function loadChunkInternal(chunkId, visiting) {
    if (!manifest) {
      await loadManifest();
    }
    const spec = chunkSpecs.get(chunkId);
    if (!spec) {
      throw new Error(`Unknown chunk id: ${chunkId}`);
    }
    if (instances.has(chunkId)) {
      return instances.get(chunkId);
    }
    if (visiting.has(chunkId)) {
      throw new Error(`Circular chunk dependency involving: ${chunkId}`);
    }
    if (inFlight.has(chunkId)) {
      stats.dedupHits += 1;
      return inFlight.get(chunkId);
    }

    visiting.add(chunkId);
    const deps = Array.isArray(spec.depends_on) ? spec.depends_on : [];
    const promise = (async () => {
      try {
        for (const depId of deps) {
          await loadChunkInternal(depId, visiting);
        }
        states.set(chunkId, 'loading');
        const inst = await fetchAndInstantiate(spec);
        instances.set(chunkId, inst);
        states.set(chunkId, 'ready');
        stats.loadedChunks += 1;
        return inst;
      } catch (err) {
        states.set(chunkId, 'failed');
        stats.failedLoads += 1;
        throw err;
      } finally {
        visiting.delete(chunkId);
        inFlight.delete(chunkId);
      }
    })();

    inFlight.set(chunkId, promise);
    return promise;
  }

  function loadChunk(chunkId) {
    return loadChunkInternal(chunkId, new Set());
  }

  function scheduleIdlePrefetch() {
    if (!manifest) return false;
    const idleSpecs = manifest.chunks.filter(
      (c) => c.priority === 'idle' && (states.get(c.id) || 'not-loaded') === 'not-loaded'
    );
    if (idleSpecs.length === 0) return false;

    const runIdle = () => {
      for (const spec of idleSpecs) {
        if ((states.get(spec.id) || 'not-loaded') === 'not-loaded') {
          loadChunk(spec.id).catch(() => {});
        }
      }
    };

    if (typeof scheduleIdle === 'function') {
      scheduleIdle(runIdle);
      return true;
    }
    if (typeof globalThis.requestIdleCallback === 'function') {
      globalThis.requestIdleCallback(runIdle);
      return true;
    }
    setTimeout(runIdle, 0);
    return true;
  }

  function getChunkState(chunkId) {
    return states.get(chunkId) || 'not-loaded';
  }

  function getStats() {
    return { ...stats };
  }

  return {
    loadManifest,
    loadChunk,
    scheduleIdlePrefetch,
    getChunkState,
    getStats,
  };
}
