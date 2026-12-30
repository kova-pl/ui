import test from 'node:test';
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import path from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const LOADER_PATH = path.resolve(__dirname, '../../web/runtime/kova-ui-chunk-loader.mjs');
const { WASM_CHUNKS_FORMAT, createChunkLoader } = await import(pathToFileURL(LOADER_PATH).href);

// Minimal valid WebAssembly module header (`\0asm\1\0\0\0`).
const MIN_WASM_BYTES = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);

function sha256Hex(bytes) {
  return crypto.createHash('sha256').update(bytes).digest('hex');
}

function createMemoryCacheStorage() {
  const buckets = new Map();
  return {
    async open(name) {
      if (!buckets.has(name)) buckets.set(name, new Map());
      const store = buckets.get(name);
      return {
        async match(key) {
          const hit = store.get(key);
          return hit ? hit.clone() : undefined;
        },
        async put(key, response) {
          store.set(key, response.clone());
        },
      };
    },
  };
}

function makeManifest(chunks) {
  return {
    format: WASM_CHUNKS_FORMAT,
    app_id: 'kova-test',
    glue_compressed_bytes: 12000,
    chunks,
  };
}

test('loads manifest, verifies SHA-256 SRI, and instantiates valid wasm with shared memory', async () => {
  const hash = sha256Hex(MIN_WASM_BYTES);
  const manifest = makeManifest([
    {
      id: 'boot-core',
      url: `/assets/chunks/boot-core.${hash.slice(0, 12)}.wasm`,
      sha256: hash,
      integrity: `sha256-${hash}`,
      priority: 'boot',
      depends_on: [],
    },
  ]);

  const sharedMemory = new WebAssembly.Memory({ initial: 1, maximum: 2 });
  const loader = createChunkLoader({
    manifestUrl: '/assets/chunks/manifest.json',
    sharedMemory,
    fetchImpl: async (url) => {
      if (url.endsWith('manifest.json')) {
        return new Response(JSON.stringify(manifest), {
          status: 200,
          headers: { 'content-type': 'application/json' },
        });
      }
      return new Response(MIN_WASM_BYTES, {
        status: 200,
        headers: { 'content-type': 'application/wasm' },
      });
    },
  });

  await loader.loadManifest();
  assert.equal(loader.getChunkState('boot-core'), 'not-loaded');
  const inst = await loader.loadChunk('boot-core');
  assert.ok(inst instanceof WebAssembly.Instance);
  assert.equal(loader.getChunkState('boot-core'), 'ready');
  assert.equal(loader.getStats().loadedChunks, 1);
});

test('rejects tampered wasm bytes on SHA-256 mismatch', async () => {
  const badHash = '0'.repeat(64);
  const manifest = makeManifest([
    {
      id: 'chunk-bad',
      url: '/assets/chunks/chunk-bad.wasm',
      sha256: badHash,
      integrity: `sha256-${badHash}`,
      priority: 'on-demand',
      depends_on: [],
    },
  ]);

  let fetches = 0;
  const loader = createChunkLoader({
    manifest,
    maxRetries: 2,
    baseBackoffMs: 1,
    fetchImpl: async () => {
      fetches += 1;
      return new Response(MIN_WASM_BYTES, {
        status: 200,
        headers: { 'content-type': 'application/wasm' },
      });
    },
  });

  await assert.rejects(() => loader.loadChunk('chunk-bad'), /SHA-256 mismatch/);
  assert.equal(fetches, 1, 'integrity errors must not retry');
  assert.equal(loader.getChunkState('chunk-bad'), 'failed');
});

test('deduplicates concurrent loads and auto-loads dependencies', async () => {
  const hash = sha256Hex(MIN_WASM_BYTES);
  const manifest = makeManifest([
    {
      id: 'boot-core',
      url: '/assets/chunks/boot-core.wasm',
      sha256: hash,
      priority: 'boot',
      depends_on: [],
    },
    {
      id: 'chunk-er',
      url: '/assets/chunks/chunk-er.wasm',
      sha256: hash,
      priority: 'on-demand',
      depends_on: ['boot-core'],
    },
  ]);

  const fetchCounts = new Map();
  const loader = createChunkLoader({
    manifest,
    fetchImpl: async (url) => {
      fetchCounts.set(url, (fetchCounts.get(url) || 0) + 1);
      await new Promise((resolve) => setTimeout(resolve, 15));
      return new Response(MIN_WASM_BYTES, {
        status: 200,
        headers: { 'content-type': 'application/wasm' },
      });
    },
  });

  const [a, b] = await Promise.all([loader.loadChunk('chunk-er'), loader.loadChunk('chunk-er')]);
  assert.equal(a, b);
  assert.equal(fetchCounts.get('/assets/chunks/chunk-er.wasm'), 1);
  assert.equal(fetchCounts.get('/assets/chunks/boot-core.wasm'), 1);
  assert.equal(loader.getStats().dedupHits, 1);
  assert.equal(loader.getChunkState('boot-core'), 'ready');
  assert.equal(loader.getChunkState('chunk-er'), 'ready');
});

test('hits CacheStorage across loader instances with 0 network fetches', async () => {
  const hash = sha256Hex(MIN_WASM_BYTES);
  const cacheStorage = createMemoryCacheStorage();
  const manifest = makeManifest([
    {
      id: 'chunk-charts',
      url: `/assets/chunks/chunk-charts.${hash.slice(0, 12)}.wasm`,
      sha256: hash,
      priority: 'on-demand',
      depends_on: [],
    },
  ]);

  let netCalls = 0;
  const fetchImpl = async () => {
    netCalls += 1;
    return new Response(MIN_WASM_BYTES, {
      status: 200,
      headers: { 'content-type': 'application/wasm' },
    });
  };

  const first = createChunkLoader({ manifest, fetchImpl, cacheStorage });
  await first.loadChunk('chunk-charts');
  assert.equal(netCalls, 1);

  const second = createChunkLoader({ manifest, fetchImpl, cacheStorage });
  await second.loadChunk('chunk-charts');
  assert.equal(netCalls, 1, 'second loader must hit immutable CacheStorage');
  assert.equal(second.getStats().cacheHits, 1);
});

test('scheduleIdlePrefetch prefetches only idle chunks via scheduler callback', async () => {
  const hash = sha256Hex(MIN_WASM_BYTES);
  const manifest = makeManifest([
    { id: 'boot-core', url: '/assets/chunks/boot.wasm', sha256: hash, priority: 'boot', depends_on: [] },
    { id: 'chunk-er', url: '/assets/chunks/er.wasm', sha256: hash, priority: 'idle', depends_on: [] },
    { id: 'chunk-diff', url: '/assets/chunks/diff.wasm', sha256: hash, priority: 'on-demand', depends_on: [] },
  ]);

  const scheduled = [];
  const loader = createChunkLoader({
    manifest,
    scheduleIdle: (cb) => scheduled.push(cb),
    fetchImpl: async () => new Response(MIN_WASM_BYTES, {
      status: 200,
      headers: { 'content-type': 'application/wasm' },
    }),
  });

  assert.equal(loader.scheduleIdlePrefetch(), true);
  assert.equal(scheduled.length, 1);
  scheduled[0]();
  await new Promise((resolve) => setTimeout(resolve, 25));
  assert.equal(loader.getChunkState('chunk-er'), 'ready');
  assert.equal(loader.getChunkState('chunk-diff'), 'not-loaded');
  assert.equal(loader.getChunkState('boot-core'), 'not-loaded');
});
