#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  O "codigo de barras" dos videos de teste (etapa 4.3): o numero do quadro em 12 barras verticais
#  (bit 0 a esquerda), cada uma com 18 de largura a cada 24, de x = 16 e y de 35 a 145 numa base de
#  320 de largura (escala com a largura: 640 = 2x, 1280 = 4x). Barra clara = bit 1. Fundo escuro,
#  claro nos quadros 15, 30 e 45 (as marcas de sincronia).
#
#  Os geradores (interop/generate_video43.py, interop/generate_matrix46.py) desenham assim, e a pagina de
#  interop (interop/index.html) le assim: pixel do meio da barra na linha 90 da base, media > 128.
#
#  Pendencia 4.9 (A4): "o leitor de codigo de barras recupera 100% dos quadros nao comprimidos"
#  era uma promessa sem caso. `python bars.py --check` (caso Tools.BarReader):
#    - o desenho daqui e IGUAL, byte a byte, ao dos dois geradores reais;
#    - o leitor recupera os 4096 numeros em 320x180, e uma amostra em 320x240, 640x360 e 1280x720,
#      a partir do RGB e do cinza (Y, o que sai de um decoder);
#    - com ruido de +-40 em cada pixel (sem compressao, mas sem imagem perfeita), tambem 100%.
#  Saida 0 = tudo certo; 1 = algum quadro lido errado.

import os, random, sys

BASE = 320


def draw_rgb(number, width=320, height=180):
    k = width // BASE
    background = 240 if number in (15, 30, 45) else 32
    frame = bytearray([background, background, background] * (width * height))
    for bit in range(12):
        color = b"\xff\xff\xff" if number & (1 << bit) else b"\x00\x00\x00"
        x0 = (16 + bit * 24) * k
        for y in range(35 * k, 145 * k):
            line = (y * width + x0) * 3
            frame[line:line + 18 * k * 3] = color * (18 * k)
    return frame


def _points(width):
    k = width // BASE
    return [((25 + bit * 24) * k, bit) for bit in range(12)], 90 * k


def read_rgb(frame, width, height):
    xs, y = _points(width)
    n = 0
    for x, bit in xs:
        i = (y * width + x) * 3
        if (frame[i] + frame[i + 1] + frame[i + 2]) / 3 > 128:
            n |= 1 << bit
    return n


def read_gray(y_plano, width, height):
    xs, y = _points(width)
    n = 0
    for x, bit in xs:
        if y_plano[y * width + x] > 128:
            n |= 1 << bit
    return n


def to_gray(rgb, width, height):
    # BT.601, como o FFmpeg para yuv420p (faixa limitada): Y = 16 + (66R + 129G + 25B) / 256
    return bytes(16 + ((66 * rgb[i] + 129 * rgb[i + 1] + 25 * rgb[i + 2] + 128) >> 8) for i in range(0, len(rgb), 3))


def _gray_row(rgb, width, y):
    # so a linha lida (converter o quadro todo deixaria a conferencia lenta)
    out = bytearray(width)
    for x in range(width):
        i = (y * width + x) * 3
        out[x] = 16 + ((66 * rgb[i] + 129 * rgb[i + 1] + 25 * rgb[i + 2] + 128) >> 8)
    return out


def check():
    errors_list = []
    here = os.path.dirname(os.path.abspath(__file__))
    sys.path.insert(0, os.path.join(here, "..", "interop"))
    import generate_video43, generate_matrix46   # noqa: E402  (os geradores reais)
    equal_ones = 0
    for n in (0, 1, 15, 30, 45, 1234, 4095):
        if draw_rgb(n, 320, 180) != generate_video43.rgb(n): errors_list.append("drawing differs from generate_video43 at frame %d" % n)
        else: equal_ones += 1
        for (w, h) in ((320, 180), (640, 360)):
            if draw_rgb(n, w, h) != generate_matrix46.rgb(n, w, h): errors_list.append("drawing differs from generate_matrix46 at %dx%d frame %d" % (w, h, n))
            else: equal_ones += 1
    print("bars: drawing equal to the generators' in %d of 21 comparisons" % equal_ones, flush=True)

    rnd = random.Random(46)
    read_count = right = 0
    cases = [(320, 180, range(4096))] + [(w, h, range(0, 4096, 97)) for (w, h) in ((320, 240), (640, 360), (1280, 720))]
    for (w, h, nums) in cases:
        _, yl = _points(w)
        for n in nums:
            q = draw_rgb(n, w, h)
            read_count += 3
            right += read_rgb(q, w, h) == n
            line = _gray_row(q, w, yl)
            plan = bytearray(w * h); plan[yl * w:(yl + 1) * w] = line
            right += read_gray(plan, w, h) == n
            # ruido de +-40 so na linha lida (e o que o leitor ve)
            noisy = bytearray(q)
            for x in range(w):
                i = (yl * w + x) * 3
                for c in range(3):
                    noisy[i + c] = max(0, min(255, noisy[i + c] + rnd.randint(-40, 40)))
            ok = read_rgb(noisy, w, h) == n
            right += ok
            if not ok and len(errors_list) < 10: errors_list.append("%dx%d frame %d with noise read wrong" % (w, h, n))
        print("bars: %dx%d, %d frames checked" % (w, h, len(nums)), flush=True)
    print("bars: %d of %d reads right (%.2f%%)" % (right, read_count, 100.0 * right / max(1, read_count)), flush=True)
    for e in errors_list: print("bars: ERROR" + e, flush=True)
    return 0 if not errors_list and right == read_count else 1


if __name__ == "__main__":
    if "--check" in sys.argv:
        sys.exit(check())
    print(__doc__ or "usage: python bars.py --check")
