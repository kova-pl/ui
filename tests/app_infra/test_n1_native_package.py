import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCHEMA_PATH = ROOT / "contracts/app-infra/n1-native-package/native-package.v1.schema.json"
FIXTURES_PATH = ROOT / "contracts/app-infra/n1-native-package/fixtures/lock_cases.v1.json"
KOVA_PATH = ROOT / "x/infra/native/manifest.kova"


def verify_entry(entry, expected_target, expected_abi, expected_header_digest, sig_valid=True):
    if entry.get("allow_implicit_source_build", False):
        return "ImplicitForeignBuildForbidden"
    if entry.get("target_triple") != expected_target:
        return "MissingTargetTriple"
    if entry.get("abi_revision") != expected_abi:
        return "AbiRevisionMismatch"
    if entry.get("header_digest") != expected_header_digest:
        return "HeaderDigestMismatch"
    if not sig_valid or not entry.get("signature", {}).get("value"):
        return "InvalidSignature"
    if not entry.get("license") or not entry.get("sbom", {}).get("digest"):
        return "MissingSbomOrLicense"
    digest = entry.get("artifact_digest", "")
    if not digest.startswith("sha256:") or len(digest) != 71:
        return "CasDigestMismatch"
    return "OK"


class TestN1NativePackageContract(unittest.TestCase):
    def setUp(self):
        self.schema = json.loads(SCHEMA_PATH.read_text(encoding="utf-8"))
        self.fixtures = json.loads(FIXTURES_PATH.read_text(encoding="utf-8"))
        self.kova_src = KOVA_PATH.read_text(encoding="utf-8")

    def test_schema_required_fields_and_invariants(self):
        entry_req = set(self.schema["properties"]["entries"]["items"]["required"])
        for field in [
            "package_id", "version", "target_triple", "min_os", "libc_crt",
            "abi_revision", "header_digest", "artifact_digest", "link_mode",
            "system_frameworks", "transitive_deps", "license", "sbom",
            "debug_symbols", "provenance", "signature", "allow_implicit_source_build"
        ]:
            self.assertIn(field, entry_req)
        self.assertIs(self.schema["properties"]["forbid_implicit_build"]["const"], True)
        self.assertIs(
            self.schema["properties"]["entries"]["items"]["properties"]["allow_implicit_source_build"]["const"],
            False,
        )

    def test_valid_macos_arm64_v1_stack(self):
        lock = self.fixtures["valid_lock"]
        self.assertEqual(lock["schema_version"], "kova.native.lock.v1")
        self.assertTrue(lock["forbid_implicit_build"])
        pkg_ids = {e["package_id"] for e in lock["entries"]}
        self.assertEqual(pkg_ids, {"sdl3", "wgpu-native", "harfbuzz", "freetype"})
        for e in lock["entries"]:
            res = verify_entry(e, "aarch64-apple-darwin", e["abi_revision"], e["header_digest"], True)
            self.assertEqual(res, "OK")

    def test_fail_closed_negative_cases(self):
        base = dict(self.fixtures["valid_lock"]["entries"][0])
        for case in self.fixtures["negative_cases"]:
            cand = json.loads(json.dumps(base))
            exp_target = "aarch64-apple-darwin"
            exp_abi = base["abi_revision"]
            exp_hdr = base["header_digest"]
            if "target" in case:
                exp_target = case["target"]
            if "abi_revision" in case:
                cand["abi_revision"] = case["abi_revision"]
            if "header_digest" in case:
                cand["header_digest"] = case["header_digest"]
            if "signature_value" in case:
                cand["signature"]["value"] = case["signature_value"]
            if "allow_implicit_source_build" in case:
                cand["allow_implicit_source_build"] = case["allow_implicit_source_build"]
            res = verify_entry(cand, exp_target, exp_abi, exp_hdr, True)
            self.assertEqual(res, case["expected_error"], msg=case["name"])

    def test_kova_source_contract_and_no_foreign_compiler_invocation(self):
        self.assertIn("package x.infra.native", self.kova_src)
        self.assertIn("pub fn verify_native_entry", self.kova_src)
        for forbidden in ["cargo ", "cmake ", "zig build", "rustc ", "clang++"]:
            self.assertNotIn(forbidden, self.kova_src.lower())


if __name__ == "__main__":
    unittest.main()
