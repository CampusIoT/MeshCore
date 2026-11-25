#!/usr/bin/env python3
"""Firmware update of the MeshCore MQTT observer over MQTT (sender side).

Standard library only: Ed25519 signing, the MQTT client and the LZMA reference
decoder are implemented here, so the script runs on any Python 3.8+ without
installing anything.

Commands:
  pack FW OUT.fwu                compress and check a firmware image
  send ... IMAGE.fwu             sign a packed image for one observer and transfer it
  selftest                       Ed25519 known-answer test and LZMA round trip

An image is signed with the private key of the observer it is sent to. `send` asks
the observer for it over MQTT (`get prv.key`), or reads it from a file with --key.

Never over a public broker: `send` refuses known public brokers and anonymous
connections, exactly like the observer does. There is no override.
"""

import argparse
import hashlib
import json
import lzma
import os
import re
import socket
import ssl
import struct
import sys
import time
import zipfile

MANIFEST_MAGIC = b"MCFWU\x02\x00\x00"
MANIFEST_FMT = "<8s32sIIIBBBB32s32s24s"
MANIFEST_SIZE = struct.calcsize(MANIFEST_FMT)
FILTER_NONE = 0
FILTER_ARMTHUMB = 1

DEFAULT_TARGET = "RAK4631-observer-eth"
DEFAULT_DICT = 32 * 1024
DEFAULT_LC, DEFAULT_LP, DEFAULT_PB = 1, 1, 1
CHUNK_SIZE = 1024
ASK_INTERVAL = 5.0
DEFAULT_TIMEOUT = 60

PUBLIC_BROKERS = {
    "test.mosquitto.org",
    "broker.hivemq.com",
    "broker.mqttdashboard.com",
    "broker.emqx.io",
    "mqtt.eclipseprojects.io",
    "iot.eclipse.org",
    "public.mqtthq.com",
    "public.cloud.shiftr.io",
    "broker.mqtt.cool",
    "test.mosca.io",
    "mqtt.fluux.io",
}
ANONYMOUS_USERS = {"", "guest", "public", "anonymous"}


def broker_refusal(host, user):
    """Why a firmware update must not run against this broker, or None. Mirrors fwuBrokerAllowed()."""
    h = host.strip().rstrip(".").lower()
    if h in PUBLIC_BROKERS:
        return f"{host} is a public broker"
    if (user or "").strip().lower() in ANONYMOUS_USERS:
        return "anonymous or guest credentials"
    return None


# --- Ed25519 (RFC 8032, pure Python) -------------------------------------------------
# Private keys are in the expanded 64-byte form a MeshCore node stores and prints with
# `get prv.key`: the clamped scalar, then the prefix. A node keeps no seed.

_P = 2**255 - 19
_L = 2**252 + 27742317777372353535851937790883648493
_D = -121665 * pow(121666, _P - 2, _P) % _P
_SQRT_M1 = pow(2, (_P - 1) // 4, _P)


def _recover_x(y, sign):
    if y >= _P:
        return None
    x2 = (y * y - 1) * pow(_D * y * y + 1, _P - 2, _P) % _P
    if x2 == 0:
        return None if sign else 0
    x = pow(x2, (_P + 3) // 8, _P)
    if (x * x - x2) % _P != 0:
        x = x * _SQRT_M1 % _P
    if (x * x - x2) % _P != 0:
        return None
    if (x & 1) != sign:
        x = _P - x
    return x


_GY = 4 * pow(5, _P - 2, _P) % _P
_GX = _recover_x(_GY, 0)
_G = (_GX, _GY, 1, _GX * _GY % _P)


def _pt_add(p, q):
    a = (p[1] - p[0]) * (q[1] - q[0]) % _P
    b = (p[1] + p[0]) * (q[1] + q[0]) % _P
    c = 2 * p[3] * q[3] * _D % _P
    d = 2 * p[2] * q[2] % _P
    e, f, g, h = b - a, d - c, d + c, b + a
    return (e * f % _P, g * h % _P, f * g % _P, e * h % _P)


def _pt_mul(s, p):
    q = (0, 1, 1, 0)
    while s > 0:
        if s & 1:
            q = _pt_add(q, p)
        p = _pt_add(p, p)
        s >>= 1
    return q


def _pt_equal(p, q):
    return (p[0] * q[2] - q[0] * p[2]) % _P == 0 and (p[1] * q[2] - q[1] * p[2]) % _P == 0


def _pt_encode(p):
    zinv = pow(p[2], _P - 2, _P)
    x, y = p[0] * zinv % _P, p[1] * zinv % _P
    return int.to_bytes(y | ((x & 1) << 255), 32, "little")


def _pt_decode(b):
    y = int.from_bytes(b, "little")
    sign = y >> 255
    y &= (1 << 255) - 1
    x = _recover_x(y, sign)
    if x is None:
        raise ValueError("invalid point")
    return (x, y, 1, x * y % _P)


def ed25519_expand(seed):
    """The 64-byte private key of a 32-byte seed."""
    h = bytearray(hashlib.sha512(seed).digest())
    h[0] &= 248
    h[31] &= 63
    h[31] |= 64
    return bytes(h)


def ed25519_public(prv):
    return _pt_encode(_pt_mul(int.from_bytes(prv[:32], "little"), _G))


def ed25519_sign(prv, msg):
    a = int.from_bytes(prv[:32], "little")
    pub = ed25519_public(prv)
    r = int.from_bytes(hashlib.sha512(prv[32:] + msg).digest(), "little") % _L
    rb = _pt_encode(_pt_mul(r, _G))
    k = int.from_bytes(hashlib.sha512(rb + pub + msg).digest(), "little") % _L
    return rb + int.to_bytes((r + k * a) % _L, 32, "little")


def ed25519_verify(pub, msg, sig):
    try:
        a = _pt_decode(pub)
        r = _pt_decode(sig[:32])
    except ValueError:
        return False
    s = int.from_bytes(sig[32:], "little")
    if s >= _L:
        return False
    k = int.from_bytes(hashlib.sha512(sig[:32] + pub + msg).digest(), "little") % _L
    return _pt_equal(_pt_mul(s, _G), _pt_add(r, _pt_mul(k, a)))


# --- LZMA reference decoder (mirrors the observer's C++ decoder step for step) -------------

_NUM_STATES = 12
_P_IS_MATCH = 0
_P_IS_REP = _P_IS_MATCH + (_NUM_STATES << 4)
_P_IS_REP_G0 = _P_IS_REP + _NUM_STATES
_P_IS_REP_G1 = _P_IS_REP_G0 + _NUM_STATES
_P_IS_REP_G2 = _P_IS_REP_G1 + _NUM_STATES
_P_IS_REP0_LONG = _P_IS_REP_G2 + _NUM_STATES
_P_POS_SLOT = _P_IS_REP0_LONG + (_NUM_STATES << 4)
_P_SPEC_POS = _P_POS_SLOT + (4 << 6)
_P_ALIGN = _P_SPEC_POS + 1 + 128 - 14
_P_LEN = _P_ALIGN + 16
_LEN_LOW, _LEN_MID, _LEN_HIGH = 2, 2 + 128, 2 + 256
_LEN_SIZE = _LEN_HIGH + 256
_P_REP_LEN = _P_LEN + _LEN_SIZE
_P_LITERAL = _P_REP_LEN + _LEN_SIZE


class LzmaError(Exception):
    pass


def lzma_reference_decode(data, out_len, lc, lp, pb, dict_size):
    probs = [1024] * (_P_LITERAL + (0x300 << (lc + lp)))
    if len(data) < 5 or data[0] != 0:
        raise LzmaError("bad range coder start")
    st = {"range": 0xFFFFFFFF, "code": int.from_bytes(data[1:5], "big"), "pos": 5}
    if st["code"] == st["range"]:
        raise LzmaError("bad range coder start")

    def normalize():
        if st["range"] < (1 << 24):
            if st["pos"] >= len(data):
                raise LzmaError("input exhausted")
            st["range"] = (st["range"] << 8) & 0xFFFFFFFF
            st["code"] = ((st["code"] << 8) | data[st["pos"]]) & 0xFFFFFFFF
            st["pos"] += 1

    def bit(i):
        v = probs[i]
        bound = (st["range"] >> 11) * v
        if st["code"] < bound:
            st["range"] = bound
            probs[i] = v + ((2048 - v) >> 5)
            b = 0
        else:
            st["range"] -= bound
            st["code"] -= bound
            probs[i] = v - (v >> 5)
            b = 1
        normalize()
        return b

    def bittree(base, nbits):
        m = 1
        for _ in range(nbits):
            m = (m << 1) + bit(base + m)
        return m - (1 << nbits)

    def bittree_rev(base, nbits):
        m, s = 1, 0
        for i in range(nbits):
            b = bit(base + m)
            m = (m << 1) + b
            s |= b << i
        return s

    def length(base, pos_state):
        if bit(base) == 0:
            return bittree(base + _LEN_LOW + (pos_state << 3), 3)
        if bit(base + 1) == 0:
            return 8 + bittree(base + _LEN_MID + (pos_state << 3), 3)
        return 16 + bittree(base + _LEN_HIGH, 8)

    out = bytearray()
    state = rep0 = rep1 = rep2 = rep3 = 0
    pb_mask, lp_mask = (1 << pb) - 1, (1 << lp) - 1
    while len(out) < out_len:
        total = len(out)
        pos_state = total & pb_mask
        if bit(_P_IS_MATCH + (state << 4) + pos_state) == 0:
            prev = out[-1] if total else 0
            lit = _P_LITERAL + 0x300 * (((total & lp_mask) << lc) + (prev >> (8 - lc)))
            symbol = 1
            if state >= 7:
                match_byte = out[-(rep0 + 1)]
                while symbol < 0x100:
                    match_bit = (match_byte >> 7) & 1
                    match_byte = (match_byte << 1) & 0xFF
                    b = bit(lit + ((1 + match_bit) << 8) + symbol)
                    symbol = (symbol << 1) | b
                    if match_bit != b:
                        break
            while symbol < 0x100:
                symbol = (symbol << 1) | bit(lit + symbol)
            out.append(symbol - 0x100)
            state = 0 if state < 4 else (state - 3 if state < 10 else state - 6)
            continue
        if bit(_P_IS_REP + state):
            if total == 0:
                raise LzmaError("rep at start")
            if bit(_P_IS_REP_G0 + state) == 0:
                if bit(_P_IS_REP0_LONG + (state << 4) + pos_state) == 0:
                    state = 9 if state < 7 else 11
                    out.append(out[-(rep0 + 1)])
                    continue
            else:
                if bit(_P_IS_REP_G1 + state) == 0:
                    dist = rep1
                else:
                    if bit(_P_IS_REP_G2 + state) == 0:
                        dist = rep2
                    else:
                        dist = rep3
                        rep3 = rep2
                    rep2 = rep1
                rep1 = rep0
                rep0 = dist
            ln = length(_P_REP_LEN, pos_state)
            state = 8 if state < 7 else 11
        else:
            rep3, rep2, rep1 = rep2, rep1, rep0
            ln = length(_P_LEN, pos_state)
            state = 7 if state < 7 else 10
            slot = bittree(_P_POS_SLOT + (min(ln, 3) << 6), 6)
            if slot < 4:
                rep0 = slot
            else:
                ndirect = (slot >> 1) - 1
                dist = (2 | (slot & 1)) << ndirect
                if slot < 14:
                    dist += bittree_rev(_P_SPEC_POS + dist - slot, ndirect)
                else:
                    direct = 0
                    for _ in range(ndirect - 4):
                        st["range"] >>= 1
                        st["code"] = (st["code"] - st["range"]) & 0xFFFFFFFF
                        t = (0 - (st["code"] >> 31)) & 0xFFFFFFFF
                        st["code"] = (st["code"] + (st["range"] & t)) & 0xFFFFFFFF
                        if st["code"] == st["range"]:
                            raise LzmaError("range coder corrupt")
                        normalize()
                        direct = ((direct << 1) + ((t + 1) & 0xFFFFFFFF)) & 0xFFFFFFFF
                    dist = (dist + (direct << 4)) & 0xFFFFFFFF
                    dist += bittree_rev(_P_ALIGN, 4)
                rep0 = dist & 0xFFFFFFFF
        if rep0 >= dict_size or rep0 >= total:
            raise LzmaError(f"bad distance {rep0} at {total}")
        ln += 2
        if ln > out_len - total:
            raise LzmaError("match past the end")
        for _ in range(ln):
            out.append(out[-(rep0 + 1)])
    return bytes(out)


def armthumb_decode(buf, now_pos):
    """xz ARM-Thumb BCJ decoder, in place; returns how many leading bytes are final."""
    i = 0
    size = len(buf)
    while i + 4 <= size:
        if (buf[i + 1] & 0xF8) == 0xF0 and (buf[i + 3] & 0xF8) == 0xF8:
            src = ((buf[i + 1] & 7) << 19) | (buf[i] << 11) | ((buf[i + 3] & 7) << 8) | buf[i + 2]
            src <<= 1
            dest = ((src - (now_pos + i + 4)) & 0xFFFFFFFF) >> 1
            buf[i + 1] = 0xF0 | ((dest >> 19) & 0x7)
            buf[i] = (dest >> 11) & 0xFF
            buf[i + 3] = 0xF8 | ((dest >> 8) & 0x7)
            buf[i + 2] = dest & 0xFF
            i += 2
        i += 2
    return i


def page_writer_stream(chunks, bcj, page=4096):
    """Mirror of FwuPageWriter: bytes in by arbitrary chunks, whole filtered pages out."""
    pages = []
    buf = bytearray()
    filtered = 0
    offset = 0

    def drain(final):
        nonlocal buf, filtered, offset
        if bcj:
            view = bytearray(buf[filtered:])
            n = armthumb_decode(view, offset + filtered)
            buf[filtered:] = view
            filtered += n
        else:
            filtered = len(buf)
        if final:
            filtered = len(buf)
        while filtered >= page or (final and buf):
            n = min(len(buf), page)
            pages.append(bytes(buf[:n]))
            buf = buf[n:]
            filtered = max(filtered - n, 0)
            offset += n

    for chunk in chunks:
        data = memoryview(chunk)
        while len(data):
            room = page + 4 - len(buf)
            buf += data[:room]
            data = data[room:]
            if len(buf) == page + 4:
                drain(False)
    drain(True)
    return b"".join(pages)


# --- Image packing ----------------------------------------------------------------------


def read_firmware(path):
    if path.lower().endswith(".zip"):
        with zipfile.ZipFile(path) as z:
            names = [n for n in z.namelist() if n.endswith(".bin")]
            if len(names) != 1:
                raise SystemExit(f"{path}: expected one .bin in the DFU package, found {names}")
            return z.read(names[0])
    with open(path, "rb") as f:
        return f.read()


def compress(raw, dict_size, lc, lp, pb):
    filters = [
        {"id": lzma.FILTER_ARMTHUMB},
        {
            "id": lzma.FILTER_LZMA1,
            "preset": 9 | lzma.PRESET_EXTREME,
            "dict_size": dict_size,
            "lc": lc,
            "lp": lp,
            "pb": pb,
        },
    ]
    return lzma.compress(raw, format=lzma.FORMAT_RAW, filters=filters), filters


def build_manifest(target, raw, comp, dict_size, lc, lp, pb, filt, label):
    return struct.pack(
        MANIFEST_FMT,
        MANIFEST_MAGIC,
        target.encode().ljust(32, b"\0")[:32],
        len(raw),
        len(comp),
        dict_size,
        lc,
        lp,
        pb,
        filt,
        hashlib.sha256(raw).digest(),
        hashlib.sha256(comp).digest(),
        label.encode().ljust(24, b"\0")[:24],
    )


def parse_manifest(m):
    f = struct.unpack(MANIFEST_FMT, m)
    if f[0] != MANIFEST_MAGIC:
        raise SystemExit("not an observer fwupdate image (bad magic)")
    return {
        "target": f[1].rstrip(b"\0").decode(),
        "raw_size": f[2],
        "comp_size": f[3],
        "dict_size": f[4],
        "lc": f[5],
        "lp": f[6],
        "pb": f[7],
        "filter": f[8],
        "raw_sha256": f[9],
        "comp_sha256": f[10],
        "label": f[11].rstrip(b"\0").decode(),
    }


def check_decodes(raw, comp, dict_size, lc, lp, pb, filters, verbose=True):
    """The packed stream must decode back to `raw` three ways: liblzma, and the
    reference decoder followed by the streamed page writer (the observer's path)."""
    if lzma.decompress(comp, format=lzma.FORMAT_RAW, filters=filters)[: len(raw)] != raw:
        raise SystemExit("liblzma round trip failed")
    t = time.monotonic()
    filtered = lzma_reference_decode(comp, len(raw), lc, lp, pb, dict_size)
    chunks = [filtered[i : i + dict_size] for i in range(0, len(filtered), dict_size)]
    if page_writer_stream(chunks, bcj=True) != raw:
        raise SystemExit("reference decoder round trip failed")
    if verbose:
        print(f"  reference decoder: OK ({time.monotonic() - t:.1f} s)")


def parse_prv_key(data):
    """The 64-byte key in an answer to `get prv.key`, whatever surrounds it, or None."""
    # A console capture redirected by PowerShell may be UTF-16: drop its NULs.
    text = data.replace(b"\0", b"").decode("ascii", "ignore")
    m = re.search(r"(?<![0-9A-Fa-f])[0-9A-Fa-f]{128}(?![0-9A-Fa-f])", text)
    return bytes.fromhex(m.group()) if m else None


def observer_id(prv):
    """The id in the topics of the observer holding this private key."""
    return ed25519_public(prv)[:4][::-1].hex()


def load_key(path, observer):
    with open(path, "rb") as f:
        prv = parse_prv_key(f.read())
    if prv is None:
        raise SystemExit(f"{path}: no private key in it (128 hex digits, the answer to `get prv.key`)")
    if observer_id(prv) != observer:
        raise SystemExit(f"{path}: this is the key of observer {observer_id(prv)}, not {observer}")
    return prv


def cmd_pack(args):
    raw = read_firmware(args.firmware)
    # The receiver keeps the manifest magic as a byte array in its read-only data.
    # Without it, the firmware either has no fwupdate receiver (the observer could
    # no longer be updated over MQTT once it runs) or expects another manifest
    # version (it would refuse the next update at begin).
    if MANIFEST_MAGIC not in raw:
        raise SystemExit(
            f"refusing to pack: the firmware does not contain the manifest magic {MANIFEST_MAGIC!r}, so it has no "
            "matching fwupdate receiver. Build the RAK_4631_observer_ethernet_fwupdate env."
        )
    comp, filters = compress(raw, args.dict, args.lc, args.lp, args.pb)
    label = args.label or time.strftime("%Y%m%d-%H%M%S", time.gmtime())
    manifest = build_manifest(args.target, raw, comp, args.dict, args.lc, args.lp, args.pb, FILTER_ARMTHUMB, label)
    print(f"firmware {len(raw)} B -> {len(comp)} B ({len(comp) / len(raw):.3f}), target {args.target}, label {label}")
    check_decodes(raw, comp, args.dict, args.lc, args.lp, args.pb, filters)
    with open(args.out, "wb") as f:
        f.write(manifest + comp)
    print(f"wrote {args.out}")


# --- Minimal MQTT 3.1.1 client (QoS 0) -------------------------------------------------


class MqttError(Exception):
    pass


CONNACK_REASONS = {
    1: "unacceptable protocol version",
    2: "client identifier rejected",
    3: "server unavailable",
    4: "bad user name or password",
    5: "not authorized: wrong user name or password, or this user may not connect"
    " (Mosquitto answers 5 for a wrong password too)",
}


class MiniMqtt:
    def __init__(self, host, port, user, password, client_id, use_tls=False, verify=True, keepalive=60):
        self.keepalive = keepalive
        try:
            sock = socket.create_connection((host, port), timeout=15)
            if use_tls:
                context = ssl.create_default_context()
                if not verify:
                    context.check_hostname = False  # first: CERT_NONE is refused while it is on
                    context.verify_mode = ssl.CERT_NONE
                sock = context.wrap_socket(sock, server_hostname=host)
        except OSError as e:
            raise MqttError(f"cannot connect to {host}:{port}: {e}") from None
        self.sock = sock
        self.rx = b""
        self.inbox = []
        self.last_tx = time.monotonic()
        self.pid = 0
        flags = 0x02 | 0x80 | (0x40 if password else 0)
        body = self._str("MQTT") + bytes([4, flags]) + struct.pack(">H", keepalive) + self._str(client_id)
        body += self._str(user) + (self._str(password) if password else b"")
        self._send(0x10, body)
        pkt = self._read_packet(15)
        if pkt is None or pkt[0] >> 4 != 2:
            raise MqttError("no CONNACK from the broker")
        code = pkt[1][1]
        if code != 0:
            reason = CONNACK_REASONS.get(code, "unknown reason")
            raise MqttError(f"broker refused the connection as user {user!r}: code {code}, {reason}")

    @staticmethod
    def _str(s):
        b = s.encode() if isinstance(s, str) else s
        return struct.pack(">H", len(b)) + b

    @staticmethod
    def _varint(n):
        out = bytearray()
        while True:
            b = n % 128
            n //= 128
            out.append(b | (0x80 if n else 0))
            if not n:
                return bytes(out)

    def _send(self, header, body):
        self.sock.sendall(bytes([header]) + self._varint(len(body)) + body)
        self.last_tx = time.monotonic()

    def _read_packet(self, timeout):
        deadline = time.monotonic() + timeout
        while True:
            if len(self.rx) >= 2:
                mult, length, i = 1, 0, 1
                complete = False
                while i < len(self.rx) and i <= 4:
                    b = self.rx[i]
                    length += (b & 0x7F) * mult
                    mult *= 128
                    i += 1
                    if not b & 0x80:
                        complete = True
                        break
                if complete and len(self.rx) >= i + length:
                    pkt = (self.rx[0], self.rx[i : i + length])
                    self.rx = self.rx[i + length :]
                    return pkt
            left = deadline - time.monotonic()
            if left <= 0:
                return None
            self.sock.settimeout(min(left, 1.0))
            try:
                data = self.sock.recv(65536)
            except socket.timeout:
                self._ping_if_idle()
                continue
            if not data:
                raise MqttError("broker closed the connection")
            self.rx += data

    def _ping_if_idle(self):
        if time.monotonic() - self.last_tx > self.keepalive / 2:
            self._send(0xC0, b"")

    def _dispatch(self, pkt):
        ptype = pkt[0] >> 4
        if ptype == 3:
            body = pkt[1]
            qos = (pkt[0] >> 1) & 3
            tlen = struct.unpack(">H", body[:2])[0]
            topic = body[2 : 2 + tlen].decode(errors="replace")
            idx = 2 + tlen
            if qos:
                pid = body[idx : idx + 2]
                idx += 2
                if qos == 1:
                    self._send(0x40, pid)
            self.inbox.append((topic, body[idx:]))

    def subscribe(self, topic):
        self.pid = self.pid % 65535 + 1
        self._send(0x82, struct.pack(">H", self.pid) + self._str(topic) + b"\x00")
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            pkt = self._read_packet(deadline - time.monotonic())
            if pkt is None:
                break
            if pkt[0] >> 4 == 9:
                if len(pkt[1]) >= 3 and pkt[1][2] == 0x80:
                    raise MqttError(f"broker refused the subscription to {topic}: check the broker ACL for this user")
                return
            self._dispatch(pkt)
        raise MqttError(f"no SUBACK for {topic}")

    def publish(self, topic, payload, retain=False):
        if isinstance(payload, str):
            payload = payload.encode()
        self._send(0x30 | (1 if retain else 0), self._str(topic) + payload)

    def poll(self, timeout):
        """Next incoming (topic, payload), or None after `timeout` seconds."""
        deadline = time.monotonic() + timeout
        while not self.inbox:
            left = deadline - time.monotonic()
            if left <= 0:
                return None
            pkt = self._read_packet(left)
            if pkt is None:
                return None
            self._dispatch(pkt)
            self._ping_if_idle()
        return self.inbox.pop(0)

    def close(self):
        try:
            self._send(0xE0, b"")
            self.sock.close()
        except OSError:
            pass


# --- Transfer ---------------------------------------------------------------------------


def cmd_send(args):
    if args.user is None:
        args.user = os.environ.get("OBSERVER_FWUPDATE_MQTT_USER", "")
    password = args.password if args.password is not None else os.environ.get("OBSERVER_FWUPDATE_MQTT_PASSWORD")
    if not args.user:
        raise SystemExit("no broker user (--user or OBSERVER_FWUPDATE_MQTT_USER)")
    refusal = broker_refusal(args.host, args.user)
    if refusal:
        raise SystemExit(f"refusing to send firmware: {refusal}. Firmware updates only run over a private broker with credentials.")
    if not password:
        raise SystemExit("no broker password (--password or OBSERVER_FWUPDATE_MQTT_PASSWORD)")

    with open(args.image, "rb") as f:
        blob = f.read()
    manifest, comp = blob[:MANIFEST_SIZE], blob[MANIFEST_SIZE:]
    m = parse_manifest(manifest)
    if len(comp) != m["comp_size"] or hashlib.sha256(comp).digest() != m["comp_sha256"]:
        raise SystemExit("image file is truncated or corrupt")
    observer = args.observer.lower()
    prv = load_key(args.key, observer) if args.key else None
    size = len(comp)
    print(f"image {m['label']} for {m['target']}: {m['raw_size']} B firmware, {size} B to send")

    base = f"{args.topic.rstrip('/')}/{observer}"
    status_topic = f"{base}/fwupdate/status"
    if args.tls_no_verify:
        print("warning: the broker's certificate is not checked")
    client = MiniMqtt(
        args.host,
        args.port,
        args.user,
        password,
        f"observer-fwupdate-{os.getpid()}",
        use_tls=args.tls or args.tls_no_verify,
        verify=not args.tls_no_verify,
    )
    try:
        client.subscribe(status_topic)
        client.subscribe(f"{base}/interruption")
        client.subscribe(f"{base}/ack")
        while client.poll(1.0) is not None:
            pass

        def next_status(timeout):
            deadline = time.monotonic() + timeout
            while True:
                msg = client.poll(max(deadline - time.monotonic(), 0))
                if msg is None:
                    return None
                if msg[0] == status_topic:
                    try:
                        return json.loads(msg[1])
                    except ValueError:
                        continue

        def expect(states, timeout, what):
            deadline = time.monotonic() + timeout
            while True:
                st = next_status(max(deadline - time.monotonic(), 0))
                if st is None:
                    raise SystemExit(f"no answer from the observer while {what}")
                if st.get("state") == "error":
                    raise SystemExit(f"observer error while {what}: {st.get('error')}")
                if st.get("state") in states:
                    return st

        def ask_key():
            # Asked again every ASK_INTERVAL s, like begin below and for the same reason.
            start = time.monotonic()
            while True:
                client.publish(f"{base}/commands", "get prv.key")
                deadline = time.monotonic() + ASK_INTERVAL
                while True:
                    msg = client.poll(max(deadline - time.monotonic(), 0))
                    if msg is None:
                        break
                    key = parse_prv_key(msg[1]) if msg[0] == f"{base}/ack" else None
                    if key is not None and observer_id(key) == observer:
                        return key
                silent = time.monotonic() - start
                if silent >= args.timeout:
                    raise SystemExit(
                        f"the observer did not give its key for {silent:.0f} s, giving up (--timeout). It is offline, "
                        "--topic or --observer is wrong, it has no MQTT commands, or the broker ACL blocks them. "
                        "The key can also be given with --key."
                    )
                print(f"  no answer from the observer for {silent:.0f} s, asking again...")

        def open_session(silent_since):
            # The observer answers the same signed manifest with the state of its
            # session, so begin both opens and resumes: "receiving" with the next
            # offset it expects, or "verified" when an earlier run (typically one
            # with --no-apply) already sent and checked this image. It is asked
            # again every ASK_INTERVAL s, because a begin published while the
            # observer is offline or reconnecting is simply lost (QoS 0).
            while True:
                client.publish(f"{base}/fwupdate/begin", manifest + sig)
                deadline = time.monotonic() + ASK_INTERVAL
                while True:
                    st = next_status(max(deadline - time.monotonic(), 0))
                    if st is None:
                        break
                    if st.get("state") == "error":
                        raise SystemExit(f"observer error while opening the session: {st.get('error')}")
                    if st.get("state") in ("receiving", "verified"):
                        return st
                silent = time.monotonic() - silent_since
                if silent >= args.timeout:
                    raise SystemExit(
                        f"no answer from the observer for {silent:.0f} s, giving up (--timeout). "
                        "Once it is back online, the same command resumes the transfer."
                    )
                print(f"  no answer from the observer for {silent:.0f} s, asking again...")

        if prv is None:
            print("asking the observer for its key...")
            prv = ask_key()
        sig = ed25519_sign(prv, manifest)
        if not ed25519_verify(ed25519_public(prv), manifest, sig):
            raise SystemExit("signature self-check failed")

        st = open_session(time.monotonic())
        session = int(st["session"], 16)
        acked = st["next"]
        if st["state"] == "verified":
            print("the observer already holds this image, verified")
        elif acked:
            print(f"resuming at {acked} B")
        send_off = acked
        last_rewind = None
        last_progress = time.monotonic()
        shown = -1
        while acked < size:
            while send_off < size and send_off < acked + args.window * CHUNK_SIZE:
                data = comp[send_off : send_off + CHUNK_SIZE]
                client.publish(f"{base}/fwupdate/chunk", struct.pack("<II", session, send_off) + data)
                send_off += len(data)
            st = next_status(3.0)
            if st is None:
                if time.monotonic() - last_progress > 3.0:
                    print(f"  no progress for {time.monotonic() - last_progress:.0f} s at {acked} B, asking the observer...")
                    st = open_session(last_progress)
                    if int(st["session"], 16) != session:
                        print("  the observer started a new session (it restarted?), sending from its offset")
                        session = int(st["session"], 16)
                    acked = st["next"]
                    send_off = acked
                    last_rewind = None
                    last_progress = time.monotonic()
                    shown = -1
                    if st["state"] == "verified":
                        break
                continue
            if st.get("state") == "error":
                raise SystemExit(f"observer error during transfer: {st.get('error')}")
            if st.get("state") != "receiving" or int(st.get("session", "0"), 16) != session:
                continue
            nxt = st["next"]
            if nxt > acked:
                acked = nxt
                last_progress = time.monotonic()
                stalls = 0
            if st.get("resync") and nxt != last_rewind:
                send_off = nxt
                last_rewind = nxt
            pct = acked * 100 // size
            if pct // 10 != shown:
                shown = pct // 10
                print(f"  {pct:3d} %  {acked}/{size} B")

        client.publish(f"{base}/fwupdate/commit", struct.pack("<I", session))
        print("verifying on the observer (hash + test decompression)...")
        expect(("verified",), 120, "verifying")
        print("verified")
        if args.no_apply:
            print(f"not applied (--no-apply); apply later by publishing the session id to {base}/fwupdate/apply")
            return

        client.publish(f"{base}/fwupdate/apply", struct.pack("<I", session))
        expect(("applying",), 30, "starting the update")
        print("observer is rewriting its flash and will reboot...")
        t0 = time.monotonic()
        deadline = t0 + args.reboot_timeout
        online = False
        while time.monotonic() < deadline:
            msg = client.poll(max(deadline - time.monotonic(), 0))
            if msg is None:
                break
            if msg[0] == f"{base}/interruption":
                try:
                    if json.loads(msg[1]).get("online"):
                        online = True
                        break
                except ValueError:
                    pass
        if not online:
            raise SystemExit(f"observer did not come back online within {args.reboot_timeout} s")
        print(f"observer back online after {time.monotonic() - t0:.0f} s")
        client.publish(f"{base}/commands", "ver")
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            msg = client.poll(max(deadline - time.monotonic(), 0))
            if msg is None:
                break
            if msg[0] == f"{base}/ack":
                print(f"ver -> {msg[1].decode(errors='replace')}")
                break
    finally:
        client.close()


def cmd_selftest(args):
    sk = ed25519_expand(bytes.fromhex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60"))
    pk = bytes.fromhex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
    sig = bytes.fromhex(
        "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"
    )
    if ed25519_public(sk) != pk or ed25519_sign(sk, b"") != sig or not ed25519_verify(pk, b"", sig):
        raise SystemExit("Ed25519 known-answer test failed")
    if ed25519_verify(pk, b"x", sig):
        raise SystemExit("Ed25519 accepted a wrong message")
    print("Ed25519 RFC 8032 test 1: OK")
    raw = (bytes(range(256)) * 64) + os.urandom(3000) + b"\xf0\xf7\x00\xf8" * 500 + b"tail"
    comp, filters = compress(raw, 4096, 3, 0, 2)
    check_decodes(raw, comp, 4096, 3, 0, 2, filters, verbose=False)
    if args.firmware:
        fw = read_firmware(args.firmware)
        comp, filters = compress(fw, DEFAULT_DICT, DEFAULT_LC, DEFAULT_LP, DEFAULT_PB)
        print(f"firmware {len(fw)} B -> {len(comp)} B")
        check_decodes(fw, comp, DEFAULT_DICT, DEFAULT_LC, DEFAULT_LP, DEFAULT_PB, filters)
    print("LZMA + ARM-Thumb round trip: OK")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("pack", help="compress and check a firmware image")
    p.add_argument("--target", default=DEFAULT_TARGET, help="must match OBSERVER_FWUPDATE_TARGET of the observer build")
    p.add_argument("--label", default="", help="free text shown in the observer log (24 chars)")
    p.add_argument("--dict", type=int, default=DEFAULT_DICT)
    p.add_argument("--lc", type=int, default=DEFAULT_LC)
    p.add_argument("--lp", type=int, default=DEFAULT_LP)
    p.add_argument("--pb", type=int, default=DEFAULT_PB)
    p.add_argument("firmware", help="firmware.zip (DFU package) or firmware.bin")
    p.add_argument("out", help="output .fwu file")
    p.set_defaults(func=cmd_pack)

    p = sub.add_parser("send", help="sign a packed image for one observer and transfer it")
    p.add_argument("--host", required=True)
    p.add_argument("--port", type=int, default=1883)
    p.add_argument("--tls", action="store_true", help="TLS to the broker (the observer itself has no TLS)")
    p.add_argument(
        "--tls-no-verify",
        action="store_true",
        help="TLS without checking the broker's certificate (expired, private CA...): whoever can intercept "
        "the connection gets the broker password, and the observer's private key without --key",
    )
    p.add_argument("--user", help="default: environment variable OBSERVER_FWUPDATE_MQTT_USER")
    p.add_argument("--password", help="default: environment variable OBSERVER_FWUPDATE_MQTT_PASSWORD")
    p.add_argument("--topic", required=True, help="observer topic prefix, e.g. meshcore/EU_868")
    p.add_argument("--observer", required=True, help="observer id as in its topics (8 hex digits)")
    p.add_argument("--key", help="file holding the observer's private key (default: ask the observer over MQTT)")
    p.add_argument("--window", type=int, default=4, help="chunks in flight")
    p.add_argument(
        "--timeout",
        type=int,
        default=DEFAULT_TIMEOUT,
        help=f"give up after the observer stayed silent this many seconds (default {DEFAULT_TIMEOUT}); "
        f"it is asked again every {ASK_INTERVAL:.0f} s meanwhile",
    )
    p.add_argument("--no-apply", action="store_true", help="stop after verification")
    p.add_argument("--reboot-timeout", type=int, default=240)
    p.add_argument("image")
    p.set_defaults(func=cmd_send)

    p = sub.add_parser("selftest", help="Ed25519 and LZMA checks, optionally on a firmware")
    p.add_argument("--firmware", help="also round-trip this firmware.zip / .bin")
    p.set_defaults(func=cmd_selftest)

    args = ap.parse_args()
    try:
        args.func(args)
    except MqttError as e:
        raise SystemExit(f"MQTT: {e}") from None


if __name__ == "__main__":
    main()
