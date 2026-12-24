#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
"""Contrato da fixture usada no upload real do teste de tela."""
import struct
import unittest
from cut_source import box, boxes, cut_mp4
from server import Failure


def header(kind, version, scale, duration):
    p = bytearray(40)
    p[0] = version
    if kind == b"tkhd":
        off = 20 if version == 0 else 28
    else:
        only, off = (12, 16) if version == 0 else (20, 24)
        struct.pack_into(">I", p, only, scale)
    struct.pack_into(">I" if version == 0 else ">Q", p, off, duration)
    return box(kind, bytes(p))


def make_movie(version):
    track = header(b"tkhd", version, 0, 3000)
    track += box(b"mdia", header(b"mdhd", version, 48000, 144000) + box(b"minf", b"samples-e-offsets"))
    movie = header(b"mvhd", version, 1000, 3000) + box(b"trak", track)
    return box(b"ftyp", b"isom0000") + box(b"mdat", b"samples-no-modificadas") + box(b"moov", movie)


class CutSource(unittest.TestCase):
    def test_edit_preserves_samples_offsets_and_clocks(self):
        for version in (0, 1):
            with self.subTest(version=version):
                original = make_movie(version)
                result = cut_mp4(original)
                old, new = dict(boxes(original)), dict(boxes(result))
                self.assertEqual(new[b"mdat"], old[b"mdat"])
                self.assertEqual(result.index(b"mdat"), original.index(b"mdat"))
                movie = dict(boxes(new[b"moov"]))
                off = 16 if version == 0 else 24
                width = 4 if version == 0 else 8
                self.assertEqual(int.from_bytes(movie[b"mvhd"][off:off + width], "big"), 2000)
                track = dict(boxes(movie[b"trak"]))
                self.assertEqual(track[b"mdia"], dict(boxes(dict(boxes(old[b"moov"]))[b"trak"]))[b"mdia"])
                edit = dict(boxes(track[b"edts"]))[b"elst"]
                self.assertEqual(struct.unpack(">IIQqhh", edit), (0x01000000, 1, 2000, 48000, 1, 0))

    def test_rejects_cut_outside_duration_and_moov_before_mdat(self):
        for cut in (-1, 0, 3, 4):
            with self.assertRaises(Failure):
                cut_mp4(make_movie(0), cut)
        items = dict(boxes(make_movie(0)))
        with self.assertRaises(Failure):
            cut_mp4(box(b"moov", items[b"moov"]) + box(b"mdat", items[b"mdat"]))

    def test_rejects_truncated_boxes_and_honors_64_bit_size(self):
        for invalid in (b"x", struct.pack(">I4s", 7, b"mdat"), struct.pack(">I4s", 100, b"mdat"), struct.pack(">I4s", 1, b"mdat")):
            with self.assertRaises(Failure):
                list(boxes(invalid))
        self.assertEqual(list(boxes(struct.pack(">I4sQ", 1, b"mdat", 19) + b"abc")), [(b"mdat", b"abc")])


if __name__ == "__main__":
    unittest.main()
