# Regressao do cliente WebSocket/CDP do teste de tela: apenas biblioteca padrao.
import json
import socket
import struct
import unittest
from screen import WS, CDP


def frame(text_, opcode=1, fin=True):
    data = text_.encode() if isinstance(text_, str) else text_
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
        self.ws.parts, self.ws.opcode = [], 0

    def tearDown(self):
        self.client.close()
        self.server.close()

    def test_timeout_in_payload_keeps_header(self):
        data = frame('complete message')
        self.server.sendall(data[:5])
        with self.assertRaises(socket.timeout): self.ws.receive()
        self.server.sendall(data[5:])
        self.assertEqual(self.ws.receive(), 'complete message')

    def test_timeout_between_fragments_keeps_message(self):
        self.server.sendall(frame('first ', fin=False))
        with self.assertRaises(socket.timeout): self.ws.receive()
        self.server.sendall(frame('second', opcode=0))
        self.assertEqual(self.ws.receive(), 'first second')

    def test_partial_drain_does_not_desync_next_response(self):
        event = {'method': 'Runtime.consoleAPICalled', 'params': {'type': 'log'}}
        data = frame(json.dumps(event))
        self.server.sendall(data[:7])
        cdp = CDP(self.ws)
        cdp.drain()
        self.assertEqual(self.client.gettimeout(), 0.05)
        self.server.sendall(data[7:] + frame(json.dumps({'id': 1, 'result': {'ok': True}})))
        self.assertEqual(cdp.call('Runtime.enable'), {'ok': True})
        self.assertEqual(cdp.events_list, [event])

    def test_ping_gets_masked_pong(self):
        self.server.sendall(frame('oi', opcode=9) + frame('text'))
        self.assertEqual(self.ws.receive(), 'text')
        response = self.server.recv(64)
        self.assertEqual(response[:2], bytes([0x8a, 0x82]))
        mask = response[2:6]
        self.assertEqual(bytes(b ^ mask[i % 4] for i, b in enumerate(response[6:])), b'oi')

    def test_big_frame_and_two_frames_together(self):
        # Envio cabe no buffer TCP local; nao depende de thread nem navegador.
        text = 'x' * 70000
        self.server.sendall(frame(text) + frame('next'))
        self.assertEqual(self.ws.receive(), text)
        self.assertEqual(self.ws.receive(), 'next')


if __name__ == '__main__':
    unittest.main()
