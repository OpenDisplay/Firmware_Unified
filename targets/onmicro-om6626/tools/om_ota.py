"""OM6626 SlideTag public build identity and detached offline release signing."""

import argparse
import binascii
import hashlib
import json
import struct
import zipfile
from pathlib import Path


def identity(pub):
    if pub is None:
        pub = b"community"
    elif len(pub) != 65 or pub[0] != 4:
        raise ValueError("expected an uncompressed P-256 point")
    return hashlib.sha256(b"OpenDisplay/OM6626B/T015D004/V3/OTA12\0" + pub).digest()


def trailer(pub, revision):
    if not 0 < revision < 2**32:
        raise ValueError("revision out of range")
    return b"SDG1" + struct.pack("<I", revision) + identity(pub)


def header(pub, revision, dest):
    def array(name, data):
        return "const uint8_t " + name + "[]={" + ",".join(map(str, data)) + "};\n"

    dest.write_text(
        (array("sign_pub", pub[1:]) if pub else "")
        + array("target_id", identity(pub))
        + f"const uint32_t revision={revision}u;\n"
    )


def load_signer(private):
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec

    if private.stat().st_mode & 0o077:
        raise ValueError("use mode 0600 for the signing key")
    key = serialization.load_pem_private_key(private.read_bytes(), password=None)
    if not isinstance(key, ec.EllipticCurvePrivateKey) or not isinstance(
        key.curve, ec.SECP256R1
    ):
        raise ValueError("expected a P-256 signing key")
    pub = key.public_key().public_bytes(
        serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint
    )
    return key, pub


def package(image, private, output):
    from manifest12 import body, signed, check

    key, pub = load_signer(private) if private else (None, None)
    revision = struct.unpack_from("<I", image, len(image) - 36)[0]
    if image[-40:] != trailer(pub, revision):
        raise ValueError("wrong target or signer")
    dat = struct.pack(
        "<IIHHHHII",
        0x01BFDF55,
        6,
        0,
        1,
        0,
        binascii.crc_hqx(image, 0),
        0x6626A100,
        len(image),
    )
    if key:
        cmd = signed(dat, image, key)
        check(cmd, image, key.public_key())
    else:
        message = body(dat, image, b"OU12")
        cmd = message + hashlib.sha256(message).digest()
    with zipfile.ZipFile(output, "x", zipfile.ZIP_DEFLATED) as z:
        z.writestr(
            "manifest.json",
            json.dumps(
                {
                    "manifest": {
                        "application": {
                            "bin_file": "firmware.bin",
                            "dat_file": "firmware.dat",
                        }
                    }
                }
            ),
        )
        if pub:
            z.writestr("publisher.bin", pub)
        z.writestr("firmware.dat", cmd)
        z.writestr("firmware.bin", image)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    subs = parser.add_subparsers(dest="action", required=True)
    for action in ("header", "stamp"):
        sub = subs.add_parser(action)
        sub.add_argument("public", type=Path)
        sub.add_argument("revision", type=int)
        sub.add_argument("output", type=Path)
    sub = subs.add_parser("pack")
    sub.add_argument("image", type=Path)
    sub.add_argument("output", type=Path)
    sub.set_defaults(private=None)
    sub = subs.add_parser("sign")
    sub.add_argument("private", type=Path)
    sub.add_argument("image", type=Path)
    sub.add_argument("output", type=Path)
    args = parser.parse_args()
    if args.action in ("sign", "pack"):
        package(args.image.read_bytes(), args.private, args.output)
    else:
        pub = None if args.public == Path("-") else args.public.read_bytes()
        tail = trailer(pub, args.revision)
        if args.action == "header":
            header(pub, args.revision, args.output)
        else:
            image = args.output.read_bytes()
            if len(image) % 4 or len(image) + 40 > 0x51000:
                raise ValueError("unaligned or oversize")
            args.output.write_bytes(image + tail)
