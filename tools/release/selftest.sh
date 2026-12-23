#!/usr/bin/env bash
# Exercise tools/release/collect.py on a synthetic release directory: one board per target,
# fragment -> merge -> check, plus the refusals the contract depends on (2.x asset names,
# an unlisted file, a tampered artefact). No toolchain needed; tools/check.sh runs it.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
COLLECT="${HERE}/collect.py"
PY="${PYTHON:-python3}"
mkdir -p "${HERE}/../../build"
WORK="$(mktemp -d "${HERE}/../../build/release-test.XXXXXXXX")"
trap 'rm -rf "${WORK}"' EXIT

fail() { echo "selftest FAIL: $*" >&2; exit 1; }
blob() { head -c "$2" /dev/urandom > "$1"; }
# An MCUboot image header (bootutil image.h: magic, load addr, hdr size, protect TLV size, img
# size, flags, then ih_ver = major u8, minor u8, revision u16le, build u32le) plus a random body.
mcuboot_img() {  # file major minor revision
  "$PY" - "$@" <<'PY'
import os, struct, sys
f, ma, mi, rev = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
hdr = struct.pack("<IIHHII", 0x96f3b83d, 0, 0x200, 0, 64, 0) + struct.pack("<BBHI", ma, mi, rev, 0)
open(f, "wb").write(hdr + b"\0" * (0x200 - len(hdr)) + os.urandom(64))
PY
}

mk_esp32() {
  local d="$1" b="${2:-c3-n4}" family="${3:-ESP32-C3}" factory="${4:-4120576}"
  for k in bootloader partition-table ota-data app merged; do blob "$d/opendisplay-$b-$k.bin" 64; done
  "$PY" - "$d/opendisplay-$b" "$factory" <<'PY'
import struct, sys
prefix, factory = sys.argv[1], int(sys.argv[2])
table = struct.pack("<HBBII16sI", 0x50AA, 1, 0x40, factory, 8192, b"odfactory", 0)
if factory > 0x400000:
    table += struct.pack("<HBBII16sI", 0x50AA, 1, 2, factory - 0x10000, 0x10000, b"odstore", 0)
open(prefix + "-partition-table.bin", "wb").write(table)
with open(prefix + "-merged.bin", "r+b") as image:
    image.seek(0x8000)
    image.write(table)
PY
  blob "$d/opendisplay-s3-n16r8-extuart-debug-merged.bin" 16
  cat > "$d/opendisplay-$b-manifest.json" <<EOF
{"name":"OpenDisplay Firmware","version":"3.0.0","home_assistant_domain":"open_display",
 "new_install_prompt_erase":false,"new_install_improv_wait_time":0,
 "opendisplay":{"factory_config":{"offset":$factory,"size":8192}},
 "builds":[{"chipFamily":"$family","parts":[
  {"path":"opendisplay-$b-bootloader.bin","offset":0},
  {"path":"opendisplay-$b-partition-table.bin","offset":32768},
  {"path":"opendisplay-$b-ota-data.bin","offset":57344},
  {"path":"opendisplay-$b-app.bin","offset":65536}]}]}
EOF
  echo "esp32 manifest" > "$d/MANIFEST-esp32-idf.txt"
}

mk_nordic() {
  local d="$1"
  for b in xiao_nrf52840 xiao_nrf54l15; do
    blob "$d/opendisplay-$b-merged.hex" 64; mcuboot_img "$d/opendisplay-$b-ota.bin" 3 0 0
    blob "$d/opendisplay-$b-dfu.zip" 64
  done
  blob "$d/opendisplay-xiao_nrf52840-usb-1-sd-erase.zip" 32
  blob "$d/opendisplay-xiao_nrf52840-usb-2-install.zip" 64
  blob "$d/opendisplay-xiao_nrf52840-adafruit.uf2" 16
  printf 'SIGNING: MCUboot DEBUG key (published; anyone can sign images)\nFACTORY-CONFIG: xiao_nrf52840 0x7b000 0x2000\n' \
    > "$d/MANIFEST-nordic-zephyr.txt"
}

mk_bg22() {
  local d="$1"
  for e in gbl s37 hex out; do blob "$d/opendisplay-bg22.$e" 64; done
  echo "bg22 manifest" > "$d/MANIFEST-efr32bg22-slc.txt"
}

# --- happy path: three jobs, then one merge ---------------------------------------------
for t in esp32 nordic bg22; do mkdir -p "${WORK}/$t"; "mk_$t" "${WORK}/$t"; done
mk_esp32 "${WORK}/esp32" s3-n32r8-e1001 ESP32-S3 $((0x1fee000))
# Retry both a completed collection and one interrupted before the fragment was saved.
mkdir "${WORK}/single"
cp "${WORK}"/esp32/{MANIFEST-esp32-idf.txt,opendisplay-s3-n32r8-e1001-*} "${WORK}/single/"
update=opendisplay-s3-n32r8-e1001-manifest.json
cp "${WORK}/esp32/$update" "${WORK}/"
for d in "${WORK}/single" "${WORK}/esp32"; do
  fragment="$d/fragment-esp32-idf.json"
  "$PY" "$COLLECT" fragment --target esp32-idf "$d" >/dev/null
  cp "$fragment" "${WORK}/expected"
  for state in complete interrupted; do
    if "$PY" "$COLLECT" fragment --target esp32-idf "$d" >"${WORK}/retry.log" 2>&1; then
      fail "accepted $state retry without E1001 input"
    fi
    grep -Fq "restore $update" "${WORK}/retry.log" || fail "missing retry instructions"
    if [[ $state == complete ]]; then
      cmp "$fragment" "${WORK}/expected" || fail "replaced valid fragment"
      rm "$fragment"
    else
      [[ ! -e "$fragment" ]] || fail "wrote incomplete fragment"
    fi
  done
  cp "${WORK}/$update" "$d/"
  "$PY" "$COLLECT" fragment --target esp32-idf "$d" >/dev/null
  cmp "$fragment" "${WORK}/expected" || fail "retry changed fragment"
  [[ ! -e "$d/$update" ]] || fail "E1001 update shipped"
done
"$PY" "$COLLECT" fragment --target nordic-zephyr "${WORK}/nordic" >/dev/null
"$PY" "$COLLECT" fragment --target efr32bg22-slc "${WORK}/bg22" >/dev/null
OUT="${WORK}/out"; mkdir -p "${OUT}"
cp "${WORK}"/{esp32,nordic,bg22}/* "${OUT}/"
"$PY" "$COLLECT" merge --version v3.0.0 --tag v3.0.0 --commit deadbeef "${OUT}" >/dev/null
"$PY" "$COLLECT" check "${OUT}" >/dev/null

[[ -f "${OUT}/opendisplay-bg22-ota.gbl" && ! -e "${OUT}/opendisplay-bg22.gbl" ]] \
  || fail "BG22 gbl not renamed to the contract name"
[[ ! -e "${OUT}/opendisplay-bg22.out" ]] || fail "ELF shipped"
[[ ! -e "${OUT}/opendisplay-s3-n16r8-extuart-debug-merged.bin" ]] || fail "debug board shipped"
[[ ! -e "${OUT}/opendisplay-xiao_nrf52840-adafruit.uf2" ]] || fail "Adafruit-only image shipped"
[[ -f "${OUT}/opendisplay-c3-n4-install-manifest.json" ]] || fail "no ESP32 install manifest"
(cd "${OUT}" && sha256sum -c --quiet SHA256SUMS) || fail "SHA256SUMS does not verify"
"$PY" - "${OUT}/manifest.json" <<'PY' || fail "manifest content"
from pathlib import Path
import json, sys
m = json.load(open(sys.argv[1]))
assert m["version"] == "3.0.0" and m["tag"] == "v3.0.0", m["version"]
assert m["signing"] == {"esp32": "unsigned", "mcuboot": "debug-key", "bg22": "unsigned"}, m["signing"]
b = {x["board"]: x for x in m["boards"]}
assert set(b) == {"c3-n4", "s3-n32r8-e1001", "xiao_nrf52840", "xiao_nrf54l15", "bg22"}, set(b)
out = Path(sys.argv[1]).parent
presets = json.loads((out / "simple_config_presets.json").read_text())
board = next(x for x in presets["boards"] if x["id"] == "reterminal-e1001")["install"]["board"]
assert board == "s3-n32r8-e1001"
flows = b[board]["flows"]
assert set(flows) == {"usb-install", "ble-ota"}
assert not (out / f"opendisplay-{board}-manifest.json").exists()
assert flows["ble-ota"]["files"] == [f"opendisplay-{board}-app.bin"]
install = flows["usb-install"]
assert install["factory_config"] == {"offset": 0x1fee000, "size": 8192}
assert install["erases_config"] is True
assert json.loads((out / install["web_manifest"]).read_text())["builds"][0]["parts"] == [
    {"path": f"opendisplay-{board}-merged.bin", "offset": 0}]
assert b["c3-n4"]["flows"]["usb-update"]["erases_config"] is False
assert b["c3-n4"]["flows"]["usb-install"]["erases_config"] is True
assert b["c3-n4"]["flows"]["usb-install"]["factory_config"] == {"offset": 4120576, "size": 8192}
assert b["xiao_nrf52840"]["flows"]["usb-install"]["files"][0].endswith("usb-1-sd-erase.zip")
assert b["xiao_nrf52840"]["flows"]["usb-install"]["factory_config"] == {"offset": 0x7B000, "size": 0x2000}
assert "factory_config" not in b["xiao_nrf54l15"]["flows"]["usb-install"]
assert "ble-ota-from-2x" in b["bg22"]["flows"]
a = {x["file"]: x for x in m["artefacts"]}
assert a["opendisplay-c3-n4-app.bin"]["offset"] == 65536
p = {x["file"]: x for x in m["presets"]}
assert set(p) == {"drive_presets.json", "drive_presets_nrf52811.json",
                  "simple_config_presets.json"}, set(p)
assert p["drive_presets.json"]["ident_targets"] == [1, 2, 3, 5]
assert p["drive_presets_nrf52811.json"]["ident_targets"] == [4]
assert p["drive_presets.json"]["schema"] == "opendisplay.drive_presets"
assert p["drive_presets_nrf52811.json"]["schema"] == "opendisplay.drive_presets"
assert p["simple_config_presets.json"]["type"] == "simple-config-presets"
assert p["simple_config_presets.json"]["schema"] == "opendisplay.simple_config_presets"
PY
cmp -s "${OUT}/drive_presets.json" "${HERE}/../../panels/generated/drive_presets.json" \
  || fail "drive_presets.json in the release is not the committed one"
cmp -s "${OUT}/simple_config_presets.json" "${HERE}/../../presets/generated/simple_config_presets.json" \
  || fail "simple_config_presets.json in the release is not the committed one"

# --- refusals ------------------------------------------------------------------------------
mkdir "${WORK}/opt-in"
mk_esp32 "${WORK}/opt-in" s3-n16r8 ESP32-S3 $((0xfee000))
if "$PY" "$COLLECT" fragment --target esp32-idf "${WORK}/opt-in" >/dev/null 2>&1; then
  fail "optional 16 MiB odstore layout shipped under a standard board name"
fi

# A BG22 dev build: RTT linked (symbol in the ELF), or the "bg22-dev" build id in the image.
for bad in elf-rtt gbl-devid; do
  B="${WORK}/bg22-$bad"; mkdir -p "$B"; mk_bg22 "$B"
  case "$bad" in
    elf-rtt) printf 'x\0_SEGGER_RTT\0y' >> "$B/opendisplay-bg22.out" ;;
    gbl-devid) printf 'xxbg22-devxx' >> "$B/opendisplay-bg22.gbl" ;;
  esac
  if "$PY" "$COLLECT" fragment --target efr32bg22-slc "$B" >/dev/null 2>&1; then
    fail "BG22 dev build accepted ($bad)"
  fi
done
B="${WORK}/bg22-noelf"; mkdir -p "$B"; mk_bg22 "$B"; rm "$B/opendisplay-bg22.out"
if "$PY" "$COLLECT" fragment --target efr32bg22-slc "$B" >/dev/null 2>&1; then
  fail "BG22 fragment without its ELF accepted"
fi

cp "${OUT}/opendisplay-bg22-ota.gbl" "${OUT}/opendisplay-bg22-v3.0.0.gbl"
if "$PY" "$COLLECT" check "${OUT}" >/dev/null 2>&1; then fail "2.x asset name accepted"; fi
rm "${OUT}/opendisplay-bg22-v3.0.0.gbl"

touch "${OUT}/stray.bin"
if "$PY" "$COLLECT" check "${OUT}" >/dev/null 2>&1; then fail "unlisted file accepted"; fi
rm "${OUT}/stray.bin"

cp "${OUT}/opendisplay-c3-n4-app.bin" "${WORK}/app.keep"
printf 'xx[SEC2-TEST] claim CODE' >> "${OUT}/opendisplay-c3-n4-app.bin"
"$PY" - "${OUT}" <<'PY' || fail "re-sum for the trace case"
import hashlib, json, pathlib, sys
d = pathlib.Path(sys.argv[1]); m = json.loads((d / "manifest.json").read_text())
for a in m["artefacts"]:
    if a["file"] == "opendisplay-c3-n4-app.bin":
        b = (d / a["file"]).read_bytes(); a["size"] = len(b); a["sha256"] = hashlib.sha256(b).hexdigest()
(d / "manifest.json").write_text(json.dumps(m, indent=2) + "\n")
PY
if reason=$("$PY" "$COLLECT" check "${OUT}" 2>&1); then fail "SEC2 test-trace image accepted"; fi
[[ "$reason" == *"SEC2 TEST-TRACE"* ]] || fail "unexpected trace rejection: $reason"
cp "${WORK}/app.keep" "${OUT}/opendisplay-c3-n4-app.bin"

printf 'x' >> "${OUT}/opendisplay-c3-n4-app.bin"
if "$PY" "$COLLECT" check "${OUT}" >/dev/null 2>&1; then fail "tampered artefact accepted"; fi
cp "${WORK}/app.keep" "${OUT}/opendisplay-c3-n4-app.bin"

cp "${OUT}/drive_presets.json" "${WORK}/presets.keep"
printf ' ' >> "${OUT}/drive_presets.json"
if "$PY" "$COLLECT" check "${OUT}" >/dev/null 2>&1; then fail "tampered drive presets accepted"; fi
cp "${WORK}/presets.keep" "${OUT}/drive_presets.json"
rm "${OUT}/drive_presets_nrf52811.json"
if "$PY" "$COLLECT" check "${OUT}" >/dev/null 2>&1; then fail "release without nRF52811 presets accepted"; fi
rm "${OUT}/simple_config_presets.json"
if "$PY" "$COLLECT" check "${OUT}" >/dev/null 2>&1; then fail "release without simple-config presets accepted"; fi

# merge refuses a release whose presets directory lacks a file
for t in esp32 nordic bg22; do mkdir -p "${WORK}/p-$t"; "mk_$t" "${WORK}/p-$t"; done
"$PY" "$COLLECT" fragment --target esp32-idf "${WORK}/p-esp32" >/dev/null
"$PY" "$COLLECT" fragment --target nordic-zephyr "${WORK}/p-nordic" >/dev/null
"$PY" "$COLLECT" fragment --target efr32bg22-slc "${WORK}/p-bg22" >/dev/null
P2="${WORK}/p-out"; mkdir -p "${P2}" "${WORK}/p-src"; cp "${WORK}"/p-{esp32,nordic,bg22}/* "${P2}/"
cp "${WORK}/presets.keep" "${WORK}/p-src/drive_presets.json"
if "$PY" "$COLLECT" merge --version 3.0.0 --tag 3.0.0 --commit deadbeef --presets "${WORK}/p-src" \
    "${P2}" >/dev/null 2>&1; then
  fail "merge without drive_presets_nrf52811.json accepted"
fi

# Parallel Nordic builds deliver separate manifests and only the nRF52840 adds USB notes.
join="${HERE}/nordic_join.py"
manifest=MANIFEST-nordic-zephyr.txt
"$PY" "$join" --matrix | "$PY" -c 'import json, sys
boards = {b["tag"]: b["board"] for b in json.load(sys.stdin)}
assert boards["xiao_nrf52840"] == "xiao_ble/nrf52840"'
for tag in xiao_nrf54l15 xiao_nrf54lm20a xiao_nrf52840; do
  part="${WORK}/boards/nordic-board-$tag"
  mkdir -p "$part"
  blob "$part/opendisplay-$tag-merged.hex" 64
  mcuboot_img "$part/opendisplay-$tag-ota.bin" 3 0 0
  blob "$part/opendisplay-$tag-dfu.zip" 64
  printf 'built %s\nSIGNING: project key\nBOARD BYTES MERGED-IMAGE\n' "$tag" > "$part/$manifest"
  echo "$tag 64 opendisplay-$tag-merged.hex" >> "$part/$manifest"
  echo "FACTORY-CONFIG: $tag 0x7b000 0x2000" >> "$part/$manifest"
done
cp "${WORK}"/nordic/*-usb-*.zip "$part/"
echo "USB install notes" >> "$part/$manifest"
"$PY" "$join" "${WORK}/boards" "${WORK}/joined"
"$PY" "$COLLECT" fragment --target nordic-zephyr "${WORK}/joined" >/dev/null
grep -qx 'USB install notes' "${WORK}/joined/$manifest"
"$PY" - "${WORK}/joined/fragment-nordic-zephyr.json" <<'PYTEST'
import json, sys
fragment = json.load(open(sys.argv[1]))
assert fragment["signing"]["mcuboot"] == "project-key"
assert len(fragment["boards"]) == 3 and len(fragment["artefacts"]) == 11
assert all(b["flows"]["usb-install"]["factory_config"]["offset"] == 0x7b000 for b in fragment["boards"])
PYTEST
sed -i 's/project key/DEBUG key/' "$part/$manifest"
if "$PY" "$join" "${WORK}/boards" "${WORK}/mixed" >/dev/null 2>&1; then fail "mixed Nordic signing accepted"; fi
mv "$part" "${WORK}/missing"
if "$PY" "$join" "${WORK}/boards" "${WORK}/partial" >/dev/null 2>&1; then fail "missing Nordic board accepted"; fi

mkdir -p "${WORK}/n2"; mk_nordic "${WORK}/n2"; rm "${WORK}/n2/opendisplay-xiao_nrf52840-usb-1-sd-erase.zip"
if "$PY" "$COLLECT" fragment --target nordic-zephyr "${WORK}/n2" >/dev/null 2>&1; then
  fail "nRF52840 without its USB install packages accepted"
fi

# H4: a Nordic image signed as 0.0.0 (the NCS default when nothing sets the sign version), a
# file that is not an MCUboot image, and an image whose version is not the release's.
mkdir -p "${WORK}/n3"; mk_nordic "${WORK}/n3"; mcuboot_img "${WORK}/n3/opendisplay-xiao_nrf54l15-ota.bin" 0 0 0
if "$PY" "$COLLECT" fragment --target nordic-zephyr "${WORK}/n3" >/dev/null 2>&1; then
  fail "Nordic image signed as 0.0.0 accepted"
fi
mkdir -p "${WORK}/n4"; mk_nordic "${WORK}/n4"; blob "${WORK}/n4/opendisplay-xiao_nrf52840-ota.bin" 64
if "$PY" "$COLLECT" fragment --target nordic-zephyr "${WORK}/n4" >/dev/null 2>&1; then
  fail "Nordic ota.bin without an MCUboot header accepted"
fi
mkdir -p "${WORK}/n5"; mk_nordic "${WORK}/n5"
"$PY" "$COLLECT" fragment --target nordic-zephyr "${WORK}/n5" >/dev/null
if "$PY" "$COLLECT" merge --version v3.0.1 --tag v3.0.1 --commit deadbeef "${WORK}/n5" >/dev/null 2>&1; then
  fail "Nordic image signed 3.0.0 accepted into a 3.0.1 release"
fi

echo "release collect selftest: OK"
