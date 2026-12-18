"""Run in each pinned host's environment. All keys and frames are synthetic."""
import asyncio
import contextlib
import itertools
import json
import os
from pathlib import Path
import subprocess
import sys
from types import SimpleNamespace
from unittest.mock import patch

from opendisplay.exceptions import OpenDisplayTimeoutError
from opendisplay.sec2 import claim, session, wire
from opendisplay.sec2.errors import Sec2Error
from opendisplay.sec2.keystore import JsonFileKeyStore, owner_slot

UID = bytes.fromhex("0123456789abcdef")
MASTER = bytes.fromhex("00112233445566778899aabbccddeeff")
SLOT = owner_slot(UID)
OLD = wire.CMD_BLE_CLAIM == 0x59
LOGIN = (89, 86, 85)
CLAIM = (104, 101, 97)
WIDE = (247, 244, 244)


class Link:
    direct_ble = is_connected = True
    link_identity = 1

    def __init__(self, binary, mode, limits, drop=None):
        self.limits = limits
        self.max_frame = limits[0] - 3
        self.drop = drop
        self.history = []
        self.queue = []
        self.process = subprocess.Popen(
            [binary, mode, "device", *map(str, limits)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
        )

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.process.stdin.close()
        status = self.process.wait(timeout=3)
        assert status == 0, status

    async def whole_value_limits(self):
        mtu, write, notify = self.limits
        return write, notify, mtu

    async def disconnect(self):
        self.is_connected = False

    def drain_notifications(self):
        assert not self.queue

    def require_link(self, identity=1):
        assert identity == self.link_identity and self.is_connected

    def exchange(self, frame):
        self.process.stdin.write(frame.hex() + "\n")
        self.process.stdin.flush()
        line = self.process.stdout.readline()
        print(frame.hex(), "->", line.strip(), flush=True)
        draws, writes, calls, sealed, *values = line.split()
        self.counts = tuple(map(int, (draws, writes, calls, sealed)))
        replies = list(map(bytes.fromhex, values))
        self.history.append((frame, replies))
        return replies

    async def write_command(self, frame, *, response, **kwargs):
        assert response
        replies = self.exchange(frame)
        if not replies and frame[:3] == bytes.fromhex("005602"):
            self.is_connected = False
            raise ConnectionError("no installation reply")
        if self.drop and any(r[:3] == self.drop for r in replies):
            # Cut the link after OS2K publication and before the first byte
            # reaches the host. The draft Receipt spans four notifications.
            assert len(replies) == (4 if OLD else 1)
            assert all(r[:3] == self.drop for r in replies)
            assert self.counts[:2] == (1, 1)
            self.is_connected = False
            raise ConnectionError("synthetic link loss")
        self.queue.extend(replies)

    async def read_response(self, timeout):
        assert timeout > 0 and self.queue
        return self.queue.pop(0)

    async def read_sec_status(self):
        return wire.parse_sec_status(self.exchange(b"\x00\x54")[0])

    def protected(self, auth):
        sealed = auth.seal(bytes.fromhex("000f"))
        reply, = self.exchange(sealed)
        assert auth.open(reply).hex() == "000f00" and self.counts[2:] == (1, 1)
        self.exchange(sealed)
        assert self.counts[2] == 1

    def rounds(self, sizes, install=False):
        assert len(self.history) == len(sizes)
        for (request, replies), (tx, rx) in zip(self.history, sizes):
            reply, = replies
            assert (len(request), len(reply)) == (tx, rx)
            assert request[3] == reply[3] == 128
            if tx == 86:
                assert request[5] == 86 and bool(reply[4] & 16) == install


def store():
    return JsonFileKeyStore(Path("keys.json").absolute())


async def enroll(link, attempt):
    sessions = []
    flow = claim.ClaimFlow(
        link, store(), UID, require_link=link.require_link, transaction=contextlib.nullcontext,
        on_session=lambda auth, *_: sessions.append(auth), selected_at=claim.claim_time() - 3,
        **({"next_serial": itertools.count(1).__next__} if OLD else {}),
    )
    if OLD:
        await flow.discover()
    assert await flow.start() is None
    for i in range(1, min(attempt, 3) + 1):
        assert await flow.submit("004729" if i == attempt else "004728") == (i == attempt)
    return sessions[0]


def security_view(link):
    from opendisplay.device.security import SecurityView

    legacy = SimpleNamespace(_conn=link, _channel=link, read_sec_status=link.read_sec_status)
    return SecurityView(legacy, key_store=store())


def check_pass(cursor):
    records = store().pending_claims(UID)
    assert [p.key for p in records[-2:]] == [b"B" * 16, b"A" * 16]
    frozen = json.loads(store().path.read_text())["recovery"][SLOT]
    assert frozen == {"ids": [(k * 28).hex() for k in (b"B", b"A")], "cursor": cursor}


def pending_after_loss(frozen):
    pending, *older = store().pending_claims(UID)
    assert len(older) == (2 if frozen else 0)
    if frozen:
        check_pass(1)
    return pending


async def exhaust(link):
    from opendisplay.device import security

    check_pass(1)
    records = store().pending_claims(UID)
    assert len(records) == 3 and store().recovery_step(UID).key == records[-1].key
    with patch.object(security, "authenticate", wraps=session.authenticate) as login:
        try:
            await security_view(link).prepare_selection(claim.claim_time(), UID)
        except claim.OwnershipUnconfirmed as error:
            assert "Explicit recovery required" in str(error)
        else:
            raise AssertionError("appended key tried before explicit recovery")
        assert login.await_count == 1 and login.await_args.args[1] == records[-1].key
    assert link.history.pop(0)[0] == bytes.fromhex("0054")
    finish, replies = link.history.pop()
    assert finish[:4].hex() == "00560280" and len(finish) == 20 and replies == [bytes.fromhex("ff560207")]
    link.rounds([(86, 85)])
    assert link.counts == (0, 0, 0, 0)
    check_pass(2)
    assert store().recovery_step(UID) is None and store().pending_claims(UID) == records
    assert not store().confirmed(SLOT)


async def recover(link, frozen=False):
    pending, *older = store().pending_claims(UID)
    assert not store().confirmed(SLOT)
    if frozen:
        check_pass(2)
        assert len(older) == 2 and store().recovery_step(UID) is None
        assert pending.key in Path("device").read_bytes()
    else:
        step = store().recovery_step(UID)
        assert not older and step.key == pending.key and step.transaction == pending.transaction
    staged = json.loads(store().path.read_text())["pending_claims"][SLOT]
    assert staged[-1] == {"transaction": pending.transaction.hex(), "key": pending.key.hex()}
    view = security_view(link)
    snapshots = []
    replace = os.replace

    def publish(src, dest):
        replace(src, dest)
        if Path(dest) == store().path:
            snapshots.append(json.loads(Path(dest).read_text()))

    with patch("os.replace", publish):
        await view.prepare_selection(claim.claim_time(), UID, recovery="restart")
    assert snapshots and store().confirmed(SLOT) == pending.key and store().pending_claims(UID) == older
    assert SLOT not in snapshots[-1].get("recovery", {})
    for i, doc in enumerate(snapshots):
        active = doc["devices"].get(SLOT, {}).get("confirmed")
        rows = doc["pending_claims"].get(SLOT, [])
        assert rows == (staged if i < len(snapshots) - 1 else staged[:-1])
        assert active == (None if i < len(snapshots) - 1 else pending.key.hex())
    assert link.history.pop(0)[0] == bytes.fromhex("0054")
    link.rounds([(86, 85), (20, 22)])
    assert link.counts[:2] == (0, 0)
    link.protected(link.session)


async def main(binary, case):
    frozen = case.startswith("frozen-")
    if frozen:
        from opendisplay.sec2.keystore import PendingClaim

        case = case.removeprefix("frozen-")
        for key in (b"A", b"B"):
            store().stage_claim(PendingClaim(UID, key * 28, key * 16))
        store().advance_recovery(store().recovery_step(UID))
        check_pass(1)
    if case in ("exhaust", "restart"):
        with Link(binary, "resume", LOGIN) as link:
            if case == "exhaust":
                await exhaust(link)
            else:
                await recover(link, frozen=True)
    elif case == "migrate":
        historical = json.loads(store().path.read_text())
        assert historical["devices"] == {}
        record, = historical["pending_claims"][SLOT]
        step = store().recovery_step(UID)
        assert step.key.hex() == record["key"] and step.transaction.hex() == record["transaction"]
        Path("candidate.json").write_text(json.dumps(record))
    elif case == "recover":
        record = json.loads(Path("candidate.json").read_text())
        candidate, = store().pending_claims(UID)
        assert candidate.key.hex() == record["key"] and candidate.transaction.hex() == record["transaction"]
        with Link(binary, "resume", LOGIN) as link:
            await recover(link)
    elif case in ("receipt", "finish"):
        assert OLD == (case == "receipt")
        drop = bytes.fromhex("005988" if OLD else "005602")
        with Link(binary, "fresh", WIDE, drop) as link:
            try:
                await enroll(link, 1)
            except claim.OwnershipUnconfirmed:
                assert not link.is_connected and not store().confirmed(SLOT)
                pending = pending_after_loss(frozen)
                assert pending.key in Path("device").read_bytes()
            else:
                raise AssertionError("loss did not leave a pending credential")
    elif case in ("early", "late", "read-error", "repair-error"):
        with Link(binary, case, CLAIM) as link:
            try:
                auth = await enroll(link, 1)
            except claim.OwnershipUnconfirmed:
                assert case != "repair-error" and not link.is_connected
                assert len(link.history) == 4 and link.history[-1][1] == []
                pending = pending_after_loss(frozen)
                assert (pending.key in Path("device").read_bytes()) == (case == "read-error")
                assert link.counts == (1 if case == "read-error" else 3, 1, 0, 0)
                # Probe eligibility on the replacement link after the lost FINISH.
                link.link_identity += 1
                link.is_connected = True
                if case == "read-error":
                    try:
                        await security_view(link).prepare_selection(claim.claim_time(), UID)
                    except Sec2Error as error:
                        assert "Checking storage" in str(error)
                    else:
                        raise AssertionError("unresolved owner accepted")
                    assert len(link.history) == 5
                    status, = link.history[-1][1]
                    assert (status[3], status[5:7], status[18]) == (3, bytes(2), 1)
                    if frozen:
                        check_pass(1)
                else:
                    # Probe at 601 (early only), 620, 1194.999 and 1195 seconds.
                    for wait in ([594, 575, 1, 0] if case == "early" else [0, 0, 0]):
                        status, = link.exchange(bytes.fromhex("0054"))
                        assert len(status) == 19 and status[:2] == bytes.fromhex("0054")
                        seconds = int.from_bytes(status[5:7], "little")
                        assert (status[3], seconds, status[18]) == (0, wait, 8 if wait else 0)
            else:
                assert case == "repair-error" and store().confirmed(SLOT)
                link.rounds([(16, 97), (101, 36), (86, 85), (20, 22)], True)
                link.protected(auth)
    elif case.startswith("claim"):
        n = int(case[-1])
        with Link(binary, "fresh", WIDE if n == 2 else CLAIM) as link:
            try:
                auth = await enroll(link, n)
            except Sec2Error as error:
                assert n == 4 and "No attempts left" in str(error)
                link.rounds([(16, 97), (101, 72), (101, 72), (101, 7)])
                assert link.counts == (1, 0, 0, 0)
            else:
                link.rounds([(16, 97)] + [(101, 72)] * (n - 1) + [(101, 36), (86, 85), (20, 22)], True)
                assert link.counts == (1, 1, 0, 0)
                assert store().confirmed(SLOT) and not store().pending_claims(UID)
                link.protected(auth)
    elif case.startswith("staging"):
        # Selection predates admission by three seconds. Suspending during
        # durable staging consumes the host budget even on the last retry.
        attempt = int(case[-1])
        now = 1000
        stage = JsonFileKeyStore.stage_claim

        def delayed(self, pending):
            nonlocal now
            record = stage(self, pending)
            now += 177
            return record

        with Link(binary, "fresh", CLAIM) as link, patch.object(
            JsonFileKeyStore, "stage_claim", delayed
        ), patch.object(claim, "claim_time", lambda: now):
            try:
                await enroll(link, attempt)
            except OpenDisplayTimeoutError:
                assert now == 1177 and link.counts == (1, 0, 0, 0)
                assert len(link.history) == attempt + 1
                assert all(frame[1] == 0x5a for frame, _ in link.history)
            else:
                raise AssertionError("expired host sent HELLO")
    elif case == "wire":
        with Link(binary, "legacy", WIDE) as link:
            await session.authenticate(link, MASTER, UID)
            hello = link.history[0][0]
        for ceiling in (84, 85, 244, 245):
            with Link(binary, "legacy", WIDE) as link:
                reply, = link.exchange(hello[:5] + bytes([ceiling]) + hello[6:])
                if ceiling in (85, 244):
                    assert len(reply) == 85 and reply[:4] == hello[:4]
                else:
                    assert reply.hex() == "ff560101"
        for malformed in (hello[:-1], hello + b"x", hello[:3] + b"\x00" + hello[4:]):
            with Link(binary, "legacy", WIDE) as link:
                assert link.exchange(malformed) == [bytes.fromhex("ff560101")]
    elif case == "boundaries":
        for claiming, minimum in [(True, CLAIM), (False, LOGIN)]:
            for i in range(3):
                limits = list(minimum)
                limits[i] -= 1
                with Link(binary, "fresh" if claiming else "legacy", limits) as link:
                    try:
                        if claiming:
                            await enroll(link, 1)
                        else:
                            await session.authenticate(link, MASTER, UID)
                    except Sec2Error as error:
                        assert "capacity" in str(error) and not link.history
                    else:
                        raise AssertionError("insufficient capacity accepted")
                    # Independently test the receiving side with host limits unrestrained.
                    link.limits, link.max_frame = WIDE, 244
                    try:
                        if claiming:
                            link.is_connected = True
                            await enroll(link, 1)
                        else:
                            await session.authenticate(link, MASTER, UID)
                    except Sec2Error:
                        assert link.counts == (0, 0, 0, 0)
                        assert link.history[0][1][0].hex() == ("005a9180090000" if claiming else "ff560111")
                    else:
                        raise AssertionError("dispatcher accepted a narrow link")
    elif case == "split":
        with Link(binary, "resume", WIDE) as link:
            try:
                await session.authenticate(link, store().confirmed(SLOT), UID, frag_max=20)
            except Sec2Error:
                assert link.history[0][1] == [bytes.fromhex("ff560101")]
                assert link.counts == (0, 0, 0, 0)
            else:
                raise AssertionError("split-only login accepted")
    elif case == "incompatible":
        with Link(binary, "fresh", WIDE) as link:
            if OLD:
                start, = wire.claim_frames(claim.Kind.START, 1, 0, wire.CLAIM_PROFILE + bytes(range(8)))
                assert link.exchange(start) == [bytes.fromhex("ff590211")]
            else:
                try:
                    await enroll(link, 1)
                except Sec2Error:
                    assert link.history[0][1] == [bytes.fromhex("ff5a")]
                else:
                    raise AssertionError("draft firmware accepted R13 START")
            assert link.counts == (0, 0, 0, 0)
            assert len(link.history) == 1
    else:
        if case == "seed":
            assert OLD
            store().promote(SLOT, MASTER, uid=UID)
        key, = store().keys_to_try(SLOT)
        assert key == store().confirmed(SLOT) and store().uid(SLOT) == UID
        mode = {"locked": "locked", "seed": "legacy", "saved": "resume"}[case]
        with Link(binary, mode, LOGIN) as link:
            try:
                auth = await session.authenticate(link, key, UID, **({"frag_max": 86} if OLD else {}))
            except Sec2Error:
                assert case == "locked" and link.counts == (0, 0, 0, 0)
                assert link.history[0][1][0].hex() == "ff56010e"
            else:
                assert case in ("saved", "seed")
                link.rounds([(86, 85), (20, 22)])
                link.protected(auth)
        assert store().confirmed(SLOT) == key and store().uid(SLOT) == UID


asyncio.run(main(*sys.argv[1:]))
