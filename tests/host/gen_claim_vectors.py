"""Emit the device fixtures from opendisplay-protocol at
6fbe1622d6912540008802805ba16dad07a3adc3.
Run gen_claim_vectors.py PATH/TO/tests/ble_claim_vectors.json > claim_vectors.inc
"""
import hashlib
import json
from pathlib import Path
import sys

raw = Path(sys.argv[1]).read_bytes()
if hashlib.sha256(raw).hexdigest() != "96f25475a8a697a53dda54a2ac560a7046cc45e3dae2ab071b636e84af9346d8":
    sys.exit("Unexpected claim fixture revision")
data = json.loads(raw)
print("/* Generated from opendisplay-protocol by gen_claim_vectors.py. */")
fields = ("uid", "H", "D", "digits", "y", "w", "A", "B", "Ke", "AAD", "cA", "cB", "owner",
          "start", "ready", "submit", "proof", "mismatch", "wrong", "hello", "hello_reply",
          "finish", "finish_reply", "dd", "Nd", "h2d", "d2h", "ordinary_finish", "ordinary_reply")
print("static const struct vector {")
for field in fields:
    print(f"    const char *{field};")
print("    unsigned remaining_ms;")
print("} vectors[] = {")
for case, wrong in zip(data["expected"]["success"], data["expected"]["wrong"], strict=True):
    values = {**data["input"], **data["expected"], **case, **case["host"], **case["install"],
              "mismatch": wrong["mismatch"], "wrong": wrong["submit"],
              "ordinary_finish": case["ordinary"]["finish"], "ordinary_reply": case["ordinary"]["finish_reply"]}
    print("    {")
    for field in (*fields, "remaining_ms"):
        print(f"        .{field} = {json.dumps(values[field])},")
    print("    },")
print("};")
print("static const char *const invalid_shares[] = {")
for case in data["invalid_shares"]:
    print(f'    "{case["bytes"]}", /* {case["name"]} */')
print("};")
