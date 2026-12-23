"""SlideTag FE59 object manifests."""

from hashlib import sha256
from struct import unpack_from


def body(dat, image, marker=b"OT12"):
    if (
        len(dat) != 24
        or not 168 <= len(image) <= 0x51000
        or len(image) % 4
        or image[-40:-36] != b"SDG1"
        or unpack_from("<I", dat, 20)[0] != len(image)
    ):
        raise ValueError("invalid SlideTag image")
    blocks = b"".join(
        sha256(image[i : i + 4096]).digest() for i in range(0, len(image), 4096)
    )
    return dat + marker + image[-36:] + sha256(image).digest() + blocks


def signed(dat, image, key):
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import ec, utils

    message = body(dat, image)
    r, s = utils.decode_dss_signature(key.sign(message, ec.ECDSA(hashes.SHA256())))
    return message + r.to_bytes(32, "little") + s.to_bytes(32, "little")


def check(dat, image, public):
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import ec, utils

    if dat[:-64] != body(dat[:24], image):
        raise ValueError("incorrect manifest or block hashes")
    signature = utils.encode_dss_signature(
        int.from_bytes(dat[-64:-32], "little"), int.from_bytes(dat[-32:], "little")
    )
    public.verify(signature, dat[:-64], ec.ECDSA(hashes.SHA256()))
