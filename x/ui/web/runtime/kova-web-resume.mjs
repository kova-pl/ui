// SPDX-License-Identifier: Apache-2.0 OR MIT
// Manifest-Pinned Web Bootstrap, Business Handler Binder & On-Demand Wasm Loader (KOV-704 / Web U2).

export class KovaWebBootError extends Error {
  constructor(code, detail) {
    super(`[${code}] ${detail}`);
    this.name = "KovaWebBootError";
    this.code = code;
  }
}

export async function bootKovaWebApp({
  rootDocument,
  manifest,
  expectedBuildId,
  expectedAbiVersion = 1,
  expectedStateSchemaHash,
  loadJsChunk,
  loadWasmBytes,
}) {
  if (!manifest || manifest.schema !== "kova-web-manifest.v1") {
    throw new KovaWebBootError("KWU2_INVALID_MANIFEST", "missing or invalid kova-web-manifest.v1");
  }
  if (expectedBuildId && manifest.build_id !== expectedBuildId) {
    throw new KovaWebBootError("KWU2_BUILD_MISMATCH", `HTML build ${expectedBuildId} != manifest ${manifest.build_id}`);
  }
  if (manifest.abi_bridge_version !== expectedAbiVersion) {
    throw new KovaWebBootError("KWU2_ABI_MISMATCH", `expected ABI v${expectedAbiVersion}, got v${manifest.abi_bridge_version}`);
  }
  if (expectedStateSchemaHash && manifest.state_schema_hash !== expectedStateSchemaHash) {
    throw new KovaWebBootError("KWU2_SCHEMA_MISMATCH", "state_schema_hash mismatch");
  }

  const chunkCache = new Map();
  const networkTrace = [];

  async function resolvePartition(partitionId) {
    if (chunkCache.has(partitionId)) return chunkCache.get(partitionId);
    const part = manifest.partitions?.[partitionId];
    if (!part) throw new KovaWebBootError("KWU2_UNKNOWN_PARTITION", partitionId);
    for (const dep of part.depends_on || []) {
      await resolvePartition(dep);
    }
    networkTrace.push({ partitionId, kind: part.kind, asset: part.asset_rel_path });
    let exportsObj;
    if (part.kind === "wasm_compute") {
      const bytes = await loadWasmBytes(part.asset_rel_path);
      const { instance } = await WebAssembly.instantiate(bytes, {});
      exportsObj = instance.exports;
    } else {
      exportsObj = await loadJsChunk(part.asset_rel_path);
    }
    chunkCache.set(partitionId, exportsObj);
    return exportsObj;
  }

  // Boot only `boot` tier partitions — NEVER pre-fetch `wasm_compute`!
  for (const [pid, spec] of Object.entries(manifest.partitions || {})) {
    if (spec.preload_tier === "boot") {
      await resolvePartition(pid);
    }
  }

  // Verify all declared DOM `[data-kova-handler]` bindings exist in manifest at boot!
  const nodes = Array.from(rootDocument.querySelectorAll("[data-kova-handler]"));
  for (const el of nodes) {
    const specStr = el.getAttribute("data-kova-handler") || "";
    const [eventType, handlerId] = specStr.split(":");
    const binding = manifest.handlers?.[handlerId];
    if (!binding) {
      el.setAttribute("data-kova-boot-error", "KWU2_MISSING_HANDLER");
      throw new KovaWebBootError("KWU2_MISSING_HANDLER", `handler '${handlerId}' missing in manifest`);
    }
    el.addEventListener(eventType, async (ev) => {
      const mod = await resolvePartition(binding.partition_id);
      const fn = mod[binding.export_name];
      if (typeof fn !== "function") {
        throw new KovaWebBootError("KWU2_MISSING_EXPORT", `${binding.partition_id}.${binding.export_name}`);
      }
      await fn(ev, el, rootDocument);
    });
  }

  rootDocument.documentElement?.setAttribute("data-kova-booted", "1");
  return { networkTrace, resolvePartition };
}
