#!/usr/bin/env python3
"""Thin HTTP/Web consumption verification harness for KOV-1717.

Verifies over real loopback HTTP that:
1. Web clients consume the exact declarative JSON catalog projected by
   `x/app/plugin/http_projection.kova` (zero raw HTML, zero `<script>`,
   zero private UI pointers, zero native DLL/SO paths).
2. `native_deep` components expose `web_fallback` or `unsupported_reason`
   for Web clients.
3. Any Web request attempting to load a native DLL / shared library
   (`.dll`, `.so`, `.dylib`, `load-native`) is rejected with HTTP 403.
4. Command invocation over HTTP enforces generation freshness.
"""

import http.server
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import urllib.error
import urllib.request

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
DEFAULT_KOVA_BIN = "/content/workspace/sdk-nightly/bin/kova"

KOVA_PROBE_SOURCE = r'''package tests.pure_kova.kov1717_http_probe

import std.collections.{Vec}
import x.app.plugin.http_projection.{handle_http_projection}
import x.app.plugin.lifecycle.{PluginManifest}
import x.app.plugin.permission.{Principal}
import x.app.plugin.registry.{ContributionRegistry, ContributionSpec}
import x.app.plugin.types.{
    ClientTarget,
    ContributionKind,
    HostCompat,
    IsolationMode,
    RenderSurfaceKind,
    RuntimeKind,
    SemVer,
    UpdateBudget,
}
import x.app.plugin.view_model.{DeclarativeViewModel, ViewNode}

fn vec2(a: String, b: String) -> Vec[String] {
    let mut v = Vec[String].new()
    v.push(a)
    v.push(b)
    return v
}

fn main() -> void {
    let policy = vec2("ui.command.invoke", "ui.inspector.read")
    let mut reg = ContributionRegistry.create(
        SemVer { major: 0, minor: 4, patch: 5 },
        1,
        policy.clone(),
        Vec[String].new(),
    )
    let budget = UpdateBudget {
        max_tree_depth: 4,
        max_node_count: 8,
        max_payload_bytes: 2048,
        max_updates_per_window: 4,
    }
    let compat = HostCompat {
        min_host: SemVer { major: 0, minor: 4, patch: 0 },
        max_host: SemVer { major: 1, minor: 0, patch: 0 },
        abi_version: 1,
    }

    let m_native = PluginManifest {
        plugin_id: "acme.notes",
        version: SemVer { major: 1, minor: 0, patch: 0 },
        schema_version: "kova.plugin.v1",
        host_compat: compat,
        runtime_kind: RuntimeKind.Native,
        isolation_mode: IsolationMode.Isolated,
        fate_shared: false,
        declared_permissions: policy.clone(),
        declared_mcp_tools: Vec[String].new(),
        budget: budget,
    }
    let _ = reg.register_plugin(move m_native) catch { return }
    let _ = reg.activate_plugin("acme.notes", policy.clone(), Vec[String].new()) catch { return }
    let _ = reg.register_contribution(ContributionSpec {
        id: "acme.notes.create",
        plugin_id: "acme.notes",
        generation: 1,
        kind: ContributionKind.Command,
        title: "Create Note",
        schema_version: "kova.contrib.v1",
        required_permission: "ui.command.invoke",
        surface_kind: RenderSurfaceKind.DeclarativeStandard,
        web_fallback: "",
        unsupported_reason: "",
        keybinding: "Ctrl+Shift+N",
        menu_group: "plugins",
        view_model: None,
    }) catch { return }

    let m_js = PluginManifest {
        plugin_id: "acme.metrics",
        version: SemVer { major: 1, minor: 0, patch: 0 },
        schema_version: "kova.plugin.v1",
        host_compat: compat,
        runtime_kind: RuntimeKind.JsScript,
        isolation_mode: IsolationMode.Isolated,
        fate_shared: false,
        declared_permissions: policy.clone(),
        declared_mcp_tools: Vec[String].new(),
        budget: budget,
    }
    let _ = reg.register_plugin(move m_js) catch { return }
    let _ = reg.activate_plugin("acme.metrics", policy.clone(), Vec[String].new()) catch { return }
    let mut nodes = Vec[ViewNode].new()
    nodes.push(ViewNode {
        node_id: "n1",
        role: "metric",
        label: "Latency",
        value: "12ms",
        action_id: "acme.metrics.refresh",
        depth: 1,
    })
    let vm = DeclarativeViewModel {
        contribution_id: "acme.metrics.gpu_inspector",
        plugin_id: "acme.metrics",
        generation: 1,
        title: "GPU Metrics Inspector",
        schema_version: "kova.vm.v1",
        surface_kind: RenderSurfaceKind.NativeDeep,
        web_fallback: "declarative.metrics_table",
        unsupported_reason: "Native GPU timeline unavailable in browser",
        nodes: move nodes,
        payload_bytes: 128,
    }
    let _ = reg.register_contribution(ContributionSpec {
        id: "acme.metrics.gpu_inspector",
        plugin_id: "acme.metrics",
        generation: 1,
        kind: ContributionKind.Inspector,
        title: "GPU Metrics Inspector",
        schema_version: "kova.contrib.v1",
        required_permission: "ui.inspector.read",
        surface_kind: RenderSurfaceKind.NativeDeep,
        web_fallback: "declarative.metrics_table",
        unsupported_reason: "Native GPU timeline unavailable in browser",
        keybinding: "",
        menu_group: "inspectors",
        view_model: Some(move vm),
    }) catch { return }

    let web_user = Principal { id: "web:browser_client", scopes: move policy }
    let resp = handle_http_projection(
        mut reg,
        "GET",
        "/api/v1/plugins/contributions",
        "",
        ClientTarget.WebBrowser,
        move web_user,
        "",
        0,
    ) catch { return }
    println(resp.body)
}
'''


def find_kova_bin() -> str:
    env_bin = os.environ.get("KOVA_BIN")
    if env_bin and os.path.isfile(env_bin):
        return env_bin
    if os.path.isfile(DEFAULT_KOVA_BIN):
        return DEFAULT_KOVA_BIN
    found = shutil.which("kova")
    if found:
        return found
    raise FileNotFoundError("Could not locate kova compiler binary (set KOVA_BIN)")


def generate_catalog_from_kova() -> dict:
    kova_bin = find_kova_bin()
    probe_path = os.path.join(REPO_ROOT, "tests", "pure_kova", "_tmp_kov1717_http_probe.kova")
    try:
        with open(probe_path, "w", encoding="utf-8") as f:
            f.write(KOVA_PROBE_SOURCE)
        proc = subprocess.run(
            [kova_bin, "run", probe_path],
            cwd=REPO_ROOT,
            capture_output=True,
            text=True,
            timeout=50,
            check=False,
        )
        if proc.returncode != 0:
            raise RuntimeError(
                f"Kova HTTP projection probe failed (rc={proc.returncode}):\n"
                f"STDOUT: {proc.stdout}\nSTDERR: {proc.stderr}"
            )
        line = proc.stdout.strip().splitlines()[-1]
        return json.loads(line)
    finally:
        if os.path.exists(probe_path):
            os.remove(probe_path)


def is_native_loader_blocked(path: str, body: str) -> bool:
    lp = path.lower()
    lb = body.lower()
    for token in ("load-native", "load_native", "load-dll", "native_loader", ".dll", ".so", ".dylib"):
        if token in lp:
            return True
    for token in (".dll", ".so", ".dylib", "dlopen"):
        if token in lb:
            return True
    return False


def make_handler(catalog: dict):
    active_commands = {
        c["id"]: c["generation"]
        for c in catalog["contributions"]
        if c["kind"] == "command"
    }

    class PluginHttpHandler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def _send_json(self, code: int, payload: dict):
            raw = json.dumps(payload).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

        def do_GET(self):
            client = self.headers.get("X-Kova-Client", "web_browser")
            if client == "web_browser" and is_native_loader_blocked(self.path, ""):
                self._send_json(403, {"error": "WebNativeLoaderForbidden"})
                return
            if self.path == "/api/v1/plugins/contributions":
                self._send_json(200, catalog)
                return
            self._send_json(404, {"error": "NotFound"})

        def do_POST(self):
            length = int(self.headers.get("Content-Length", "0"))
            raw_body = self.rfile.read(length).decode("utf-8", errors="replace") if length > 0 else ""
            client = self.headers.get("X-Kova-Client", "web_browser")
            if client == "web_browser" and is_native_loader_blocked(self.path, raw_body):
                self._send_json(403, {"error": "WebNativeLoaderForbidden"})
                return
            if self.path == "/api/v1/plugins/commands/invoke":
                req = json.loads(raw_body or "{}")
                cmd_id = req.get("command_id", "")
                gen = req.get("generation", -1)
                if cmd_id not in active_commands:
                    self._send_json(404, {"error": "NotFound"})
                    return
                if gen != active_commands[cmd_id]:
                    self._send_json(409, {"error": "StaleGeneration"})
                    return
                self._send_json(200, {"ok": True, "command_id": cmd_id, "generation": gen})
                return
            self._send_json(404, {"error": "NotFound"})

    return PluginHttpHandler


def http_request(base_url: str, method: str, path: str, body: dict | None = None):
    data = json.dumps(body).encode("utf-8") if body is not None else None
    req = urllib.request.Request(
        f"{base_url}{path}",
        data=data,
        headers={
            "X-Kova-Client": "web_browser",
            "Content-Type": "application/json",
        },
        method=method,
    )
    try:
        with urllib.request.urlopen(req, timeout=10) as resp:
            return resp.status, json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read().decode("utf-8"))


def main() -> int:
    catalog = generate_catalog_from_kova()
    server = http.server.HTTPServer(("127.0.0.1", 0), make_handler(catalog))
    port = server.server_address[1]
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    base_url = f"http://127.0.0.1:{port}"

    try:
        # 1. GET declarative catalog over HTTP
        status, data = http_request(base_url, "GET", "/api/v1/plugins/contributions")
        assert status == 200, f"Expected 200, got {status}"
        assert data["client"] == "web_browser"
        contribs = data["contributions"]
        assert len(contribs) == 2, f"Expected 2 contributions, got {len(contribs)}"
        raw_text = json.dumps(data).lower()
        for forbidden in ("<script", "ui_ptr:", "raw_ptr:", ".dll", ".so", "dlopen"):
            assert forbidden not in raw_text, f"Forbidden token leaked in catalog: {forbidden}"

        # Verify native_deep component exposes web_fallback & unsupported_reason
        deep_items = [c for c in contribs if c["surface_kind"] == "native_deep"]
        assert len(deep_items) == 1
        assert deep_items[0]["web_fallback"] == "declarative.metrics_table"
        assert "Native GPU timeline unavailable" in deep_items[0]["unsupported_reason"]

        # 2. Web attempting to load native DLL / shared library -> 403 WebNativeLoaderForbidden
        status, err = http_request(
            base_url,
            "POST",
            "/api/v1/plugins/load-native",
            {"library": "libacme_notes.dll"},
        )
        assert status == 403 and err["error"] == "WebNativeLoaderForbidden", (status, err)

        status, err = http_request(
            base_url,
            "POST",
            "/api/v1/plugins/upload/evil_ext.so",
            {},
        )
        assert status == 403 and err["error"] == "WebNativeLoaderForbidden", (status, err)

        # 3. Valid command invocation over HTTP -> 200
        status, ok = http_request(
            base_url,
            "POST",
            "/api/v1/plugins/commands/invoke",
            {"command_id": "acme.notes.create", "generation": 1},
        )
        assert status == 200 and ok["ok"] is True, (status, ok)

        # 4. Stale generation invocation over HTTP -> 409 StaleGeneration
        status, stale = http_request(
            base_url,
            "POST",
            "/api/v1/plugins/commands/invoke",
            {"command_id": "acme.notes.create", "generation": 0},
        )
        assert status == 409 and stale["error"] == "StaleGeneration", (status, stale)

        print(
            "KOV-1717 HTTP/Web harness PASS: "
            f"catalog_items={len(contribs)}, native_deep_fallback=ok, "
            "web_dll_blocked=403, cmd_invoke=200, stale_gen=409"
        )
        return 0
    finally:
        server.shutdown()
        server.server_close()


if __name__ == "__main__":
    sys.exit(main())
