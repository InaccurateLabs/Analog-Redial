"""Asterisk's AudioSocket protocol: a TCP stream of frames, each a one-byte type, a two-byte big-endian length and a
payload. Asterisk sends the call's UUID first, then 8 kHz 16-bit mono audio (20 ms, 320 bytes) and key presses, and
plays whatever audio we send back. https://docs.asterisk.org/Configuration/Channel-Drivers/AudioSocket/"""
import struct

HANGUP, UUID, DTMF, SLIN, ERROR = 0x00, 0x01, 0x03, 0x10, 0xFF
FRAME_BYTES = 320          # 20 ms of 8 kHz 16-bit mono
FRAME_S = 0.020


async def read_frame(reader):
    """(kind, payload). Raises asyncio.IncompleteReadError when the socket closes."""
    kind, n = struct.unpack(">BH", await reader.readexactly(3))
    return kind, (await reader.readexactly(n) if n else b"")


def frame(kind, payload=b""):
    if len(payload) > 0xFFFF:
        raise ValueError("AudioSocket payload too long")
    return struct.pack(">BH", kind, len(payload)) + payload
