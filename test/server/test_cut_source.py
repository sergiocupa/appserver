#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
"""Contrato da fixture usada no upload real do teste de tela."""
import struct
import unittest
from fonte_cortada import caixa, caixas, corta_mp4
from servidor import Falha


def header(kind, version, scale, duration):
    p = bytearray(40)
    p[0] = version
    if kind == b"tkhd":
        off = 20 if version == 0 else 28
    else:
        so, off = (12, 16) if version == 0 else (20, 24)
        struct.pack_into(">I", p, so, scale)
    struct.pack_into(">I" if version == 0 else ">Q", p, off, duration)
    return caixa(kind, bytes(p))


def filme(version):
    track = header(b"tkhd", version, 0, 3000)
    track += caixa(b"mdia", header(b"mdhd", version, 48000, 144000) + caixa(b"minf", b"amostras-e-offsets"))
    movie = header(b"mvhd", version, 1000, 3000) + caixa(b"trak", track)
    return caixa(b"ftyp", b"isom0000") + caixa(b"mdat", b"amostras-nao-modificadas") + caixa(b"moov", movie)


class FonteCortada(unittest.TestCase):
    def test_edicao_preserva_amostras_offsets_e_relogios(self):
        for version in (0, 1):
            with self.subTest(version=version):
                original = filme(version)
                result = corta_mp4(original)
                old, new = dict(caixas(original)), dict(caixas(result))
                self.assertEqual(new[b"mdat"], old[b"mdat"])
                self.assertEqual(result.index(b"mdat"), original.index(b"mdat"))
                movie = dict(caixas(new[b"moov"]))
                off = 16 if version == 0 else 24
                width = 4 if version == 0 else 8
                self.assertEqual(int.from_bytes(movie[b"mvhd"][off:off + width], "big"), 2000)
                track = dict(caixas(movie[b"trak"]))
                self.assertEqual(track[b"mdia"], dict(caixas(dict(caixas(old[b"moov"]))[b"trak"]))[b"mdia"])
                edit = dict(caixas(track[b"edts"]))[b"elst"]
                self.assertEqual(struct.unpack(">IIQqhh", edit), (0x01000000, 1, 2000, 48000, 1, 0))

    def test_recusa_corte_fora_da_duracao_e_moov_antes_do_mdat(self):
        for cut in (-1, 0, 3, 4):
            with self.assertRaises(Falha):
                corta_mp4(filme(0), cut)
        items = dict(caixas(filme(0)))
        with self.assertRaises(Falha):
            corta_mp4(caixa(b"moov", items[b"moov"]) + caixa(b"mdat", items[b"mdat"]))

    def test_recusa_caixas_truncadas_e_respeita_tamanho_64_bits(self):
        for invalid in (b"x", struct.pack(">I4s", 7, b"mdat"), struct.pack(">I4s", 100, b"mdat"), struct.pack(">I4s", 1, b"mdat")):
            with self.assertRaises(Falha):
                list(caixas(invalid))
        self.assertEqual(list(caixas(struct.pack(">I4sQ", 1, b"mdat", 19) + b"abc")), [(b"mdat", b"abc")])


if __name__ == "__main__":
    unittest.main()
