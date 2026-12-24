# Regressao do cliente WebSocket/CDP do teste de tela: apenas biblioteca padrao.
import json
import socket
import struct
import unittest
from tela import WS, CDP


def quadro(texto, opcode=1, fin=True):
    data = texto.encode() if isinstance(texto, str) else texto
    n = len(data)
    header = bytes([(0x80 if fin else 0) | opcode])
    if n < 126: header += bytes([n])
    elif n < 65536: header += bytes([126]) + struct.pack('>H', n)
    else: header += bytes([127]) + struct.pack('>Q', n)
    return header + data


class WebSocketCdpTest(unittest.TestCase):
    def setUp(self):
        self.client, self.server = socket.socketpair()
        self.client.settimeout(0.05)
        self.server.settimeout(0.2)
        self.ws = WS.__new__(WS)
        self.ws.s, self.ws.buf = self.client, b''
        self.ws.partes, self.ws.opcode = [], 0

    def tearDown(self):
        self.client.close()
        self.server.close()

    def test_timeout_no_payload_preserva_cabecalho(self):
        data = quadro('mensagem completa')
        self.server.sendall(data[:5])
        with self.assertRaises(socket.timeout): self.ws.recebe()
        self.server.sendall(data[5:])
        self.assertEqual(self.ws.recebe(), 'mensagem completa')

    def test_timeout_entre_fragmentos_preserva_mensagem(self):
        self.server.sendall(quadro('primeira ', fin=False))
        with self.assertRaises(socket.timeout): self.ws.recebe()
        self.server.sendall(quadro('segunda', opcode=0))
        self.assertEqual(self.ws.recebe(), 'primeira segunda')

    def test_drena_parcial_nao_desincroniza_resposta_seguinte(self):
        event = {'method': 'Runtime.consoleAPICalled', 'params': {'type': 'log'}}
        data = quadro(json.dumps(event))
        self.server.sendall(data[:7])
        cdp = CDP(self.ws)
        cdp.drena()
        self.assertEqual(self.client.gettimeout(), 0.05)
        self.server.sendall(data[7:] + quadro(json.dumps({'id': 1, 'result': {'ok': True}})))
        self.assertEqual(cdp.chama('Runtime.enable'), {'ok': True})
        self.assertEqual(cdp.eventos, [event])

    def test_ping_recebe_pong_mascarado(self):
        self.server.sendall(quadro('oi', opcode=9) + quadro('texto'))
        self.assertEqual(self.ws.recebe(), 'texto')
        response = self.server.recv(64)
        self.assertEqual(response[:2], bytes([0x8a, 0x82]))
        mask = response[2:6]
        self.assertEqual(bytes(b ^ mask[i % 4] for i, b in enumerate(response[6:])), b'oi')

    def test_quadro_grande_e_dois_quadros_juntos(self):
        # Envio cabe no buffer TCP local; nao depende de thread nem navegador.
        text = 'x' * 70000
        self.server.sendall(quadro(text) + quadro('seguinte'))
        self.assertEqual(self.ws.recebe(), text)
        self.assertEqual(self.ws.recebe(), 'seguinte')


if __name__ == '__main__':
    unittest.main()
