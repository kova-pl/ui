"""Check UI task rejection by diagnostic, never by exit code alone."""

import json
from pathlib import Path
import subprocess
import sys


def reject(name: str, code: str, *terms: str) -> None:
    source = Path(__file__).with_name(name + ".kova")
    check = subprocess.run([sys.argv[1], "check", "--format=json", source],
                           capture_output=True, text=True)
    if check.returncode != 1:
        raise SystemExit(f"{name}: expected rejection, got {check.returncode}\n{check.stdout}{check.stderr}")
    diagnostics = json.loads(check.stdout)["targets"][0]["diagnostics"]
    errors = [d for d in diagnostics if d["severity"] == "error"]
    if not errors or any(d["code"] != code or Path(d["file"]).resolve() != source.resolve()
                         or not all(term in d["message"] for term in terms)
                         for d in errors):
        raise SystemExit(f"{name}: expected {code} mentioning {terms}, got {errors}")
    print(f"{name} rejected with {code}")


reject("ui_owner_send", "E0210", "TaskOwner", "Send")
reject("ui_job", "E0210", "Load", "Send")
reject("ui_job_output", "E0210", "Flag", "OwnerJob[Output = i64]")
reject("ui_consumed_job", "E0208", "job")
reject("ui_consumed_source", "E0208", "source")
reject("ui_reply_take", "E0713", "borrowed", "item")
reject("ui_reply_copy", "E0210", "Payload", "Copy")
reject("ui_refresh_send", "E0210", "Refresh", "Send")
reject("ui_latest_suspend", "E0220", "@no_suspend", "wait")
