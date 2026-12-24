#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
"""Fixture de MP4 cortado, gerada exclusivamente a partir do prepbench do projeto.

Mantem as amostras e insere uma lista de edicao que esconde o primeiro segundo.
O moov precisa estar depois do mdat: assim nenhum offset das amostras muda.
Nao e um editor de MP4 de uso geral.
"""
import os
import struct
from server import Failure, generate_source


def boxes(data):
    pos = 0
    while pos < len(data):
        if pos + 8 > len(data):
            raise Failure("fixture MP4: cabecalho incompleto")
        size, kind = struct.unpack_from(">I4s", data, pos)
        header = 8
        if size == 1:
            if pos + 16 > len(data):
                raise Failure("MP4 fixture: incomplete 64-bit size")
            size = struct.unpack_from(">Q", data, pos + 8)[0]
            header = 16
        elif size == 0:
            size = len(data) - pos
        if size < header or pos + size > len(data):
            raise Failure("MP4 fixture: invalid box size")
        yield kind, data[pos + header:pos + size]
        pos += size


def box(kind, payload):
    return struct.pack(">I4s", len(payload) + 8, kind) + payload


def _time(payload, kind):
    version = payload[0]
    if kind in (b"mvhd", b"mdhd"):
        scale_off, duration_off = (12, 16) if version == 0 else (20, 24)
        return struct.unpack_from(">I", payload, scale_off)[0], duration_off, (4 if version == 0 else 8)
    return None, (20 if version == 0 else 28), (4 if version == 0 else 8)


def _duration(payload, kind, duration):
    result = bytearray(payload)
    _, off, width = _time(payload, kind)
    struct.pack_into(">I" if width == 4 else ">Q", result, off, duration)
    return bytes(result)


def cut_mp4(data, seconds=1.0):
    top = list(boxes(data))
    kinds = [kind for kind, _ in top]
    if b"moov" not in kinds or b"mdat" not in kinds or kinds.index(b"moov") < kinds.index(b"mdat"):
        raise Failure("MP4 fixture: moov expected after mdat")
    movie = list(boxes(top[kinds.index(b"moov")][1]))
    mvhd = next(payload for kind, payload in movie if kind == b"mvhd")
    scale, off, width = _time(mvhd, b"mvhd")
    original = int.from_bytes(mvhd[off:off + width], "big")
    duration = original - int(seconds * scale)
    if seconds <= 0 or duration <= 0:
        raise Failure("MP4 fixture: cut outside the duration")
    rebuilt = []
    for kind, payload in movie:
        if kind == b"mvhd":
            payload = _duration(payload, kind, duration)
        elif kind == b"trak":
            track = list(boxes(payload))
            mdia = next(p for k, p in track if k == b"mdia")
            mdhd = next(p for k, p in boxes(mdia) if k == b"mdhd")
            media_scale, _, _ = _time(mdhd, b"mdhd")
            media_start = int(seconds * media_scale)
            # elst v1: duracao no relogio do filme, media_time no da pista.
            edit = box(b"edts", box(b"elst", struct.pack(">IIQqhh", 0x01000000, 1, duration, media_start, 1, 0)))
            parts = []
            for tk, tp in track:
                if tk == b"edts":
                    continue
                if tk == b"tkhd":
                    tp = _duration(tp, tk, duration)
                parts.append(box(tk, tp))
            payload = b"".join(parts) + edit
        rebuilt.append(box(kind, payload))
    return b"".join(box(k, b"".join(rebuilt) if k == b"moov" else p) for k, p in top)


def generate_cut_source(prepbench, output, width=320, height=180, seconds=3.0):
    """Devolve o caminho de uma fonte com 1 s escondido, sem amostras de fora."""
    original = generate_source(prepbench, output + ".completa.mp4", width, height, seconds)
    with open(original, "rb") as f:
        data = cut_mp4(f.read())
    os.makedirs(os.path.dirname(os.path.abspath(output)), exist_ok=True)
    with open(output, "wb") as f:
        f.write(data)
    return os.path.abspath(output)
