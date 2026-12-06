#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0 OR MIT
"""Acceptance tests for KOV-712 (Web S5) 5-layer cache, privacy downgrade, SWR & rolling skew."""

from __future__ import annotations

import json
import pathlib
import re
import subprocess
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]


class TestWebS5LayeredCache(unittest.TestCase):
    def test_privacy_downgrade_locale_isolation_singleflight_swr_and_rolling_deploy(self) -> None:
        coord_url = (REPO_ROOT / "tools" / "kova_web" / "kova_ssr_cache_coordinator.mjs").as_uri()
        script = f"""
import {{ LayeredCacheCoordinator }} from {json.dumps(coord_url)};

let fakeNow = 1_000_000;
const cache = new LayeredCacheCoordinator({{ clock: () => fakeNow, retentionGenerations: 2 }});

// Register N-1 deployment
cache.registerDeployment({{
  buildId: "bld-v1",
  stateSchemaHash: "schema-1",
  assets: {{ "/assets/chunk-v1.mjs": "export const v = 1;" }},
}});

// 1. Singleflight stampede protection: 10 concurrent misses trigger exactly 1 computeFn!
let computeCalls = 0;
const stampede = await Promise.all(
  Array.from({{ length: 10 }}, () =>
    cache.getOrComputePublic({{
      routeId: "/pricing",
      locale: "zh-CN",
      ttlMs: 1000,
      swrMs: 500,
      tags: ["pricing"],
      computeFn: async () => {{
        computeCalls += 1;
        await new Promise((r) => setTimeout(r, 15));
        return "CNY-99";
      }},
    }})
  )
);

// 2. Locale isolation: en-US never receives cached zh-CN payload
const enRes = await cache.getOrComputePublic({{
  routeId: "/pricing",
  locale: "en-US",
  ttlMs: 1000,
  swrMs: 500,
  tags: ["pricing"],
  computeFn: async () => "USD-14",
}});

// 3. SWR window: advance clock into stale window -> returns STALE immediately & revalidates in background
fakeNow += 1200;
const swrHit = await cache.getOrComputePublic({{
  routeId: "/pricing",
  locale: "zh-CN",
  ttlMs: 1000,
  swrMs: 500,
  tags: ["pricing"],
  computeFn: async () => "CNY-109",
}});
await new Promise((r) => setTimeout(r, 20));
const afterSwr = await cache.getOrComputePublic({{
  routeId: "/pricing",
  locale: "zh-CN",
  ttlMs: 1000,
  swrMs: 500,
  tags: ["pricing"],
  computeFn: async () => "CNY-999",
}});

// 4. Privacy taint downgrade: mixing private fragment into public shell MUST force `private, no-store`!
const tenantA = await cache.assembleHybridResponse({{
  routeId: "/home",
  locale: "zh-CN",
  loadPublicShell: async () => "<header>Public Shell</header>",
  loadPublicData: async () => "TopNews",
  loadPrivateFragment: async () => "User=Alice-Balance-500",
}});
const tenantB = await cache.assembleHybridResponse({{
  routeId: "/home",
  locale: "zh-CN",
  loadPublicShell: async () => "<header>Public Shell</header>",
  loadPublicData: async () => "TopNews",
  loadPrivateFragment: async () => "User=Bob-Balance-20",
}});

// 5. Rolling deploy N ("bld-v2"): N-1 hashed chunk STILL resolves for in-flight old HTML,
// while mismatched action/schema request gets deterministic 409 KWS5_VERSION_SKEW; rollback restores v1!
cache.registerDeployment({{
  buildId: "bld-v2",
  stateSchemaHash: "schema-2",
  assets: {{ "/assets/chunk-v2.mjs": "export const v = 2;", "/assets/report-secret-hash.pdf": "TOP_SECRET" }},
}});
const oldChunkResp = cache.serveRetainedAsset("/assets/chunk-v1.mjs");
const skewCheck = cache.verifyClientActionVersion({{ clientBuildId: "bld-v1", clientSchemaHash: "schema-1" }});

// Hash knowledge never grants authorization on protected asset!
let protectedHashCode = null;
try {{
  cache.serveRetainedAsset("/assets/report-secret-hash.pdf", {{ requiresOriginAuth: true, isAuthenticated: false }});
}} catch (e) {{
  protectedHashCode = e.code;
}}

cache.rollbackToBuild("bld-v1");
const afterRollbackOk = cache.verifyClientActionVersion({{ clientBuildId: "bld-v1", clientSchemaHash: "schema-1" }});
const invalidatedCount = cache.invalidateTag("pricing");

process.stdout.write(JSON.stringify({{
  computeCalls,
  allStampedeSame: stampede.every((x) => x.value === "CNY-99"),
  enVal: enRes.value,
  swrStatus: swrHit.cacheStatus,
  swrVal: swrHit.value,
  afterSwrStatus: afterSwr.cacheStatus,
  afterSwrVal: afterSwr.value,
  tenantACache: tenantA.headers["cache-control"],
  tenantANoBob: !tenantA.html.includes("Bob"),
  tenantBNoAlice: !tenantB.html.includes("Alice"),
  tenantBShellHit: tenantB.headers["x-kova-shell-cache"] === "HIT",
  oldChunkStatus: oldChunkResp.status,
  skewCheck,
  protectedHashCode,
  afterRollbackCompatible: afterRollbackOk.compatible,
  invalidatedCount,
  stats: cache.stats,
}}));
"""
        proc = subprocess.run(["node", "--input-type=module", "-e", script], check=True, capture_output=True, text=True)
        res = json.loads(proc.stdout)
        self.assertEqual(res["computeCalls"], 1)
        self.assertTrue(res["allStampedeSame"])
        self.assertEqual(res["enVal"], "USD-14")
        self.assertEqual(res["swrStatus"], "STALE")
        self.assertEqual(res["swrVal"], "CNY-99")
        self.assertEqual(res["afterSwrStatus"], "HIT")
        self.assertEqual(res["afterSwrVal"], "CNY-109")
        self.assertEqual(res["tenantACache"], "private, no-store")
        self.assertTrue(res["tenantANoBob"])
        self.assertTrue(res["tenantBNoAlice"])
        self.assertTrue(res["tenantBShellHit"])
        self.assertEqual(res["oldChunkStatus"], 200)
        self.assertEqual(res["skewCheck"]["status"], 409)
        self.assertEqual(res["skewCheck"]["code"], "KWS5_VERSION_SKEW")
        self.assertEqual(res["protectedHashCode"], "KWS5_AUTH_REQUIRED_FOR_PROTECTED_ASSET")
        self.assertTrue(res["afterRollbackCompatible"])
        self.assertGreaterEqual(res["invalidatedCount"], 2)

        kova_src = (REPO_ROOT / "x" / "ui" / "web" / "ssr_layered_cache.kova").read_text(encoding="utf-8")
        self.assertIsNone(re.search(r"\+\+|\borelse\b|catch\s*\||::|\bgen\b", kova_src))


if __name__ == "__main__":
    unittest.main()
