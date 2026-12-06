#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0 OR MIT
"""Acceptance tests for KOV-710 (Web S3) Node/Fetch ESM SSR adapter & per-request scope."""

from __future__ import annotations

import json
import pathlib
import re
import subprocess
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]


class TestWebS3SsrAdapter(unittest.TestCase):
    def test_concurrent_two_tenant_http_csrf_idempotency_cleanup_and_secret_fence(self) -> None:
        adapter_url = (REPO_ROOT / "tools" / "kova_web" / "kova_ssr_node_adapter.mjs").as_uri()
        script = f"""
import {{ createKovaFetchSsrHandler, assertClientBundleFreeOfSecrets }} from {json.dumps(adapter_url)};

let sideEffectMutations = 0;
let partialInitDisposed = 0;

const ssr = createKovaFetchSsrHandler({{
  deadlineMs: 120,
  publicTemplates: {{ dash: '<main data-shell="shared">{{{{BODY}}}}</main>' }},
  routes: {{
    "/account": {{
      templateId: "dash",
      title: "Account",
      requiresAuth: true,
      privateData: true,
      loader: async (scope) => {{
        scope.defer(() => {{ /* per-request db handle release */ }});
        await new Promise((r) => setTimeout(r, Math.random() * 15));
        return {{
          serverSecretDbConn: "postgres://internal",
          publicState: {{ owner: scope.principalId, tenant: scope.tenantId }},
        }};
      }},
      renderHtml: (_scope, data, esc) => `<section data-owner="${{esc(data.publicState.owner)}}">${{esc(data.publicState.tenant)}}</section>`,
      action: async (scope, body) => {{
        sideEffectMutations += 1;
        return {{ updatedAmount: Number(body.amount) + 10, tenant: scope.tenantId }};
      }},
    }},
    "/slow-timeout": {{
      templateId: "dash",
      loader: async (scope) => {{
        scope.defer(() => {{ partialInitDisposed += 1; }});
        await new Promise((r) => setTimeout(r, 300));
        return {{ publicState: {{}} }};
      }},
      renderHtml: () => "<p>never</p>",
    }},
  }},
}});

const server = ssr.createNodeHttpServer();
await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
const port = server.address().port;
const base = `http://127.0.0.1:${{port}}`;

try {{
  // 1. 20 concurrent interleaved requests across Tenant A & Tenant B — zero state cross-talk!
  const jobs = Array.from({{ length: 20 }}, (_, idx) => {{
    const tenant = idx % 2 === 0 ? "tenant-alpha" : "tenant-beta";
    const user = idx % 2 === 0 ? `alice-${{idx}}` : `bob-${{idx}}`;
    return fetch(`${{base}}/account`, {{
      headers: {{ "x-kova-tenant": tenant, "x-kova-user": user }},
    }}).then(async (r) => ({{
      status: r.status,
      cache: r.headers.get("cache-control"),
      tenantEcho: r.headers.get("x-kova-tenant-echo"),
      html: await r.text(),
      expectedTenant: tenant,
      expectedUser: user,
    }}));
  }});
  const results = await Promise.all(jobs);
  const zeroCrossTalk = results.every((x) =>
    x.status === 200 &&
    x.cache === "private, no-store" &&
    x.tenantEcho === x.expectedTenant &&
    x.html.includes(`data-owner="${{x.expectedUser}}"`) &&
    !x.html.includes("postgres://internal") &&
    (x.expectedTenant === "tenant-alpha" ? !x.html.includes("tenant-beta") : !x.html.includes("tenant-alpha"))
  );

  // 2. Unauthenticated request blocked with 401
  const unauthResp = await fetch(`${{base}}/account`);

  // 3. Cross-origin POST & missing CSRF blocked with 403
  const crossOriginResp = await fetch(`${{base}}/account`, {{
    method: "POST",
    headers: {{
      "origin": "https://evil.example",
      "x-kova-tenant": "tenant-alpha",
      "x-kova-user": "alice",
      "x-kova-csrf": "csrf-tenant-alpha-alice",
    }},
    body: JSON.stringify({{ amount: 5 }}),
  }});
  const badCsrfResp = await fetch(`${{base}}/account`, {{
    method: "POST",
    headers: {{
      "origin": base,
      "x-kova-tenant": "tenant-alpha",
      "x-kova-user": "alice",
    }},
    body: JSON.stringify({{ amount: 5 }}),
  }});

  // 4. Valid POST with Idempotency-Key executes action ONCE even when retried
  const mutHeaders = {{
    "origin": base,
    "content-type": "application/json",
    "x-kova-tenant": "tenant-alpha",
    "x-kova-user": "alice",
    "x-kova-csrf": "csrf-tenant-alpha-alice",
    "idempotency-key": "idem-order-001",
  }};
  const mut1 = await (await fetch(`${{base}}/account`, {{ method: "POST", headers: mutHeaders, body: JSON.stringify({{ amount: 5 }}) }})).json();
  const mut2 = await (await fetch(`${{base}}/account`, {{ method: "POST", headers: mutHeaders, body: JSON.stringify({{ amount: 5 }}) }})).json();

  // 5. Deadline timeout deterministically cleans up partial init resources
  const timeoutResp = await fetch(`${{base}}/slow-timeout`);

  // 6. Client bundle secret guard rejects server-only tokens
  let secretFenceCode = null;
  try {{
    assertClientBundleFreeOfSecrets("export const k = 'SERVER_ONLY_STRIPE_KEY';");
  }} catch (e) {{
    secretFenceCode = e.code;
  }}

  process.stdout.write(JSON.stringify({{
    zeroCrossTalk,
    unauthStatus: unauthResp.status,
    crossOriginStatus: crossOriginResp.status,
    badCsrfStatus: badCsrfResp.status,
    sideEffectMutations,
    mut1,
    mut2,
    timeoutStatus: timeoutResp.status,
    partialInitDisposed,
    activeScopesAtEnd: ssr.metrics.activeScopes,
    cleanedScopes: ssr.metrics.cleanedScopes,
    secretFenceCode,
  }}));
}} finally {{
  await new Promise((resolve) => server.close(resolve));
}}
"""
        proc = subprocess.run(["node", "--input-type=module", "-e", script], check=True, capture_output=True, text=True)
        res = json.loads(proc.stdout)
        self.assertTrue(res["zeroCrossTalk"])
        self.assertEqual(res["unauthStatus"], 401)
        self.assertEqual(res["crossOriginStatus"], 403)
        self.assertEqual(res["badCsrfStatus"], 403)
        self.assertEqual(res["sideEffectMutations"], 1)
        self.assertFalse(res["mut1"]["replayedIdempotent"])
        self.assertTrue(res["mut2"]["replayedIdempotent"])
        self.assertEqual(res["mut1"]["updatedAmount"], 15)
        self.assertEqual(res["mut2"]["updatedAmount"], 15)
        self.assertEqual(res["timeoutStatus"], 504)
        self.assertEqual(res["partialInitDisposed"], 1)
        self.assertEqual(res["activeScopesAtEnd"], 0)
        self.assertEqual(res["secretFenceCode"], "KWS3_SERVER_SECRET_IN_CLIENT_BUNDLE")

        kova_src = (REPO_ROOT / "x" / "ui" / "web" / "ssr_request_scope.kova").read_text(encoding="utf-8")
        self.assertIsNone(re.search(r"\+\+|\borelse\b|catch\s*\||::|\bgen\b", kova_src))


if __name__ == "__main__":
    unittest.main()
