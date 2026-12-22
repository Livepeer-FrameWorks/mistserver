#!/usr/bin/env python3
"""A minimal RTMP publisher that sends the tags of an FLV file in real time, in the order given.

Encoders such as ffmpeg send every sequence header before the first media; this publisher sends the
tags exactly as listed, so a test can let a track register at any point of a live stream.
"""
import socket
import struct
import threading
import time

CHUNK = 65536


def flv_tags(data):
    """The tags of an FLV file as (type, timestamp in ms, body)."""
    tags, pos = [], 9 + 4
    while pos + 11 <= len(data):
        kind, size = data[pos], int.from_bytes(data[pos + 1:pos + 4], 'big')
        stamp = int.from_bytes(data[pos + 4:pos + 7], 'big') | (data[pos + 7] << 24)
        tags.append((kind, stamp, bytes(data[pos + 11:pos + 11 + size])))
        pos += 11 + size + 4
    return tags


def is_video_sequence_header(tag):
    kind, _, body = tag
    return kind == 9 and len(body) > 1 and body[0] & 0x0f == 7 and body[1] == 0


def _amf(value):
    if isinstance(value, str):
        raw = value.encode()
        return b'\x02' + struct.pack('>H', len(raw)) + raw
    if isinstance(value, (int, float)):
        return b'\x00' + struct.pack('>d', float(value))
    if value is None:
        return b'\x05'
    if isinstance(value, dict):
        out = b'\x03'
        for key, item in value.items():
            out += struct.pack('>H', len(key)) + key.encode() + _amf(item)
        return out + b'\x00\x00\x09'
    raise TypeError(value)


class Publisher:
    def __init__(self, port, app, key):
        self.sock = socket.create_connection(('127.0.0.1', port), timeout=10)
        self.sock.sendall(b'\x03' + bytes(1536))
        received = b''
        while len(received) < 1 + 1536 * 2:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError('RTMP server closed during the handshake')
            received += chunk
        self.sock.sendall(received[1:1 + 1536])
        self.sock.settimeout(None)
        self.closed = False
        threading.Thread(target=self._drain, daemon=True).start()
        self._send(2, 1, 0, 0, struct.pack('>I', CHUNK))
        url = 'rtmp://127.0.0.1:%d/%s' % (port, app)
        self._send(3, 20, 0, 0, _amf('connect') + _amf(1) + _amf({'app': app, 'type': 'nonprivate',
                                                                   'flashVer': 'FMLE/3.0', 'tcUrl': url}))
        self._send(3, 20, 0, 0, _amf('createStream') + _amf(2) + _amf(None))
        time.sleep(0.5)
        self._send(4, 20, 1, 0, _amf('publish') + _amf(3) + _amf(None) + _amf(key) + _amf('live'))
        time.sleep(0.5)

    def _drain(self):
        while True:
            try:
                if not self.sock.recv(65536):
                    break
            except OSError:
                break
        self.closed = True

    def _send(self, csid, kind, stream, stamp, body):
        header = bytes([csid]) + (stamp & 0xffffff).to_bytes(3, 'big') + len(body).to_bytes(3, 'big') + bytes([kind])
        header += struct.pack('<I', stream)
        out = bytearray(header + body[:CHUNK])
        for at in range(CHUNK, len(body), CHUNK):
            out += bytes([0xc0 | csid]) + body[at:at + CHUNK]
        self.sock.sendall(out)

    def send_tags(self, tags):
        """Sends (type, timestamp, body) tags, each at its timestamp after the first one went out."""
        start = time.monotonic()
        for kind, stamp, body in tags:
            wait = start + stamp / 1000 - time.monotonic()
            if wait > 0:
                time.sleep(wait)
            if self.closed:
                raise ConnectionError('RTMP server closed the publishing connection')
            self._send({8: 6, 9: 7, 18: 5}[kind], kind, 1, stamp, body)

    def close(self):
        self._send(3, 20, 0, 0, _amf('deleteStream') + _amf(4) + _amf(None) + _amf(1))
        time.sleep(0.2)
        self.sock.close()
