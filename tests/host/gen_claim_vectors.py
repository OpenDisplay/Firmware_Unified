"""Emit the device fixtures from opendisplay-protocol at
80456af7617e3cf91cabcbfcdf112c13c438561d.
Run gen_claim_vectors.py PATH/TO/tests/ble_claim_vectors.json > claim_vectors.inc
"""
import hashlib
import json
from pathlib import Path
import sys

raw = Path(sys.argv[1]).read_bytes()
if hashlib.sha256(raw).hexdigest() != "a9a84dbf3cdd14e1a4a50b7ea9a1bd54fd5de158e3cf2a114d4b3db822e91062":
    sys.exit("Unexpected claim fixture revision")
data = json.loads(raw)
print("/* Generated from opendisplay-protocol by gen_claim_vectors.py. */")
print("static const struct vector vectors[] = {")
for case in data["success"]:
    inputs, expected = case["input"], case["expected"]
    print("    {")
    for field in ("uid", "T", "H", "D", "draw_ms", "remaining_ms", "S", "a", "digits", "y"):
        print(f"        .{field} = {json.dumps(inputs[field])},")
    for field in ("w", "pA", "pB", "Ke", "AAD", "cA", "cB", "J", "owner", "kc", "kr", "U", "V"):
        print(f'        .{field} = "{expected[field]}",')
    print("    },")
print("};")
print("static const char *const invalid_shares[] = {")
for case in data["invalid_shares"]:
    print(f'    "{case["bytes"]}", /* {case["name"]} */')
print("};")
