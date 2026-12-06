// SPDX-License-Identifier: Apache-2.0 OR MIT
// 5-Layer Cache Coordinator, Privacy Taint Lattice, Tag/TTL/SWR Singleflight & Rolling Skew Gate (KOV-712 / Web S5).

export class KovaCacheError extends Error {
  constructor(code, status, message) {
    super(`[${code}] ${message}`);
    this.name = "KovaCacheError";
    this.code = code;
    this.status = status;
  }
}

export function buildCanonicalCacheKey({
  layer,
  routeId,
  params = {},
  locale = "zh-CN",
  varyKey = "",
  stateSchemaHash,
  buildId,
}) {
  if (!stateSchemaHash || !buildId) {
    throw new KovaCacheError("KWS5_MISSING_VERSION_IDENTITY", 500, "cache key requires buildId and stateSchemaHash");
  }
  const sortedParams = Object.keys(params)
    .sort()
    .map((k) => `${encodeURIComponent(k)}=${encodeURIComponent(String(params[k]))}`)
    .join("&");
  return `${layer}|${routeId}|${locale}|${varyKey}|${stateSchemaHash}|${buildId}|${sortedParams}`;
}

export class LayeredCacheCoordinator {
  constructor({ clock = () => Date.now(), retentionGenerations = 2 } = {}) {
    this.clock = clock;
    this.retentionGenerations = retentionGenerations;
    this.entries = new Map();
    this.inflight = new Map();
    this.deployments = []; // ordered oldest -> newest { buildId, stateSchemaHash, assets: Map }
    this.activeBuildId = null;
    this.stats = {
      hit: 0,
      staleHit: 0,
      miss: 0,
      coalesced: 0,
      invalidated: 0,
      rebuilds: 0,
    };
  }

  registerDeployment({ buildId, stateSchemaHash, assets = {} }) {
    const assetMap = new Map(Object.entries(assets));
    this.deployments = this.deployments.filter((d) => d.buildId !== buildId);
    this.deployments.push({ buildId, stateSchemaHash, assets: assetMap });
    while (this.deployments.length > this.retentionGenerations) {
      this.deployments.shift();
    }
    this.activeBuildId = buildId;
  }

  rollbackToBuild(buildId) {
    const found = this.deployments.find((d) => d.buildId === buildId);
    if (!found) {
      throw new KovaCacheError("KWS5_UNKNOWN_ROLLBACK_BUILD", 404, `build '${buildId}' not in retained window`);
    }
    this.activeBuildId = buildId;
    return found;
  }

  getActiveDeployment() {
    return this.deployments.find((d) => d.buildId === this.activeBuildId) || null;
  }

  serveRetainedAsset(assetPath, { requiresOriginAuth = false, isAuthenticated = false } = {}) {
    // Knowing a content hash NEVER substitutes for authorization on protected artifacts!
    if (requiresOriginAuth && !isAuthenticated) {
      throw new KovaCacheError("KWS5_AUTH_REQUIRED_FOR_PROTECTED_ASSET", 403, "hash knowledge does not grant origin access");
    }
    for (let i = this.deployments.length - 1; i >= 0; i--) {
      const dep = this.deployments[i];
      if (dep.assets.has(assetPath)) {
        return {
          status: 200,
          headers: {
            "cache-control": requiresOriginAuth ? "private, no-store" : "public, max-age=31536000, immutable",
            "x-kova-asset-build": dep.buildId,
          },
          body: dep.assets.get(assetPath),
        };
      }
    }
    return { status: 404, headers: { "cache-control": "no-store" }, body: null };
  }

  verifyClientActionVersion({ clientBuildId, clientSchemaHash }) {
    const active = this.getActiveDeployment();
    if (!active) throw new KovaCacheError("KWS5_NO_ACTIVE_DEPLOY", 503, "no active deployment");
    if (clientSchemaHash !== active.stateSchemaHash || clientBuildId !== active.buildId) {
      return {
        compatible: false,
        status: 409,
        code: "KWS5_VERSION_SKEW",
        reloadUrlHint: true,
        activeBuildId: active.buildId,
        activeStateSchemaHash: active.stateSchemaHash,
      };
    }
    return { compatible: true, status: 200 };
  }

  invalidateTag(tag) {
    let removed = 0;
    for (const [k, entry] of this.entries.entries()) {
      if (entry.tags.has(tag)) {
        this.entries.delete(k);
        removed += 1;
      }
    }
    this.stats.invalidated += removed;
    return removed;
  }

  async getOrComputePublic({
    layer = "public_data",
    routeId,
    params = {},
    locale = "zh-CN",
    ttlMs = 10_000,
    swrMs = 5_000,
    tags = [],
    computeFn,
  }) {
    const active = this.getActiveDeployment();
    const key = buildCanonicalCacheKey({
      layer,
      routeId,
      params,
      locale,
      stateSchemaHash: active.stateSchemaHash,
      buildId: active.buildId,
    });
    const now = this.clock();
    const existing = this.entries.get(key);

    const triggerRebuild = () => {
      if (this.inflight.has(key)) {
        this.stats.coalesced += 1;
        return this.inflight.get(key);
      }
      this.stats.rebuilds += 1;
      const p = Promise.resolve()
        .then(() => computeFn())
        .then((value) => {
          const t = this.clock();
          this.entries.set(key, {
            value,
            freshUntil: t + ttlMs,
            staleUntil: t + ttlMs + swrMs,
            tags: new Set(tags),
          });
          this.inflight.delete(key);
          return value;
        })
        .catch((err) => {
          this.inflight.delete(key);
          throw err;
        });
      this.inflight.set(key, p);
      return p;
    };

    if (existing) {
      if (now < existing.freshUntil) {
        this.stats.hit += 1;
        return { value: existing.value, cacheStatus: "HIT", key };
      }
      if (now < existing.staleUntil) {
        this.stats.staleHit += 1;
        // Background revalidate without blocking stale response
        triggerRebuild().catch(() => {});
        return { value: existing.value, cacheStatus: "STALE", key };
      }
    }

    this.stats.miss += 1;
    const freshVal = await triggerRebuild();
    return { value: freshVal, cacheStatus: "MISS", key };
  }

  async assembleHybridResponse({
    routeId,
    params = {},
    locale = "zh-CN",
    shellCachePolicy = { maxAgeSec: 120, swrSec: 60 },
    loadPublicShell,
    loadPublicData,
    loadPrivateFragment = null,
  }) {
    const shell = await this.getOrComputePublic({
      layer: "route_shell",
      routeId,
      params: {},
      locale,
      ttlMs: shellCachePolicy.maxAgeSec * 1000,
      swrMs: shellCachePolicy.swrSec * 1000,
      tags: [`shell:${routeId}`],
      computeFn: loadPublicShell,
    });
    const pubData = await this.getOrComputePublic({
      layer: "public_data",
      routeId,
      params,
      locale,
      ttlMs: 30_000,
      swrMs: 15_000,
      tags: [`data:${routeId}`],
      computeFn: loadPublicData,
    });

    if (loadPrivateFragment) {
      // STRICT TAINT RULE: Private fragment is NEVER stored in shared cache, and assembled response
      // MUST downgrade Cache-Control to `private, no-store` regardless of public shell policy!
      const privHtml = await loadPrivateFragment();
      return {
        html: `${shell.value}<!--pub:${pubData.value}--><!--priv:${privHtml}-->`,
        headers: {
          "cache-control": "private, no-store",
          "vary": "Accept-Language, Cookie, Authorization",
          "x-kova-shell-cache": shell.cacheStatus,
        },
      };
    }

    return {
      html: `${shell.value}<!--pub:${pubData.value}-->`,
      headers: {
        "cache-control": `public, max-age=${shellCachePolicy.maxAgeSec}, stale-while-revalidate=${shellCachePolicy.swrSec}`,
        "vary": "Accept-Language",
        "x-kova-shell-cache": shell.cacheStatus,
      },
    };
  }
}
