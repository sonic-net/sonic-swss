"""Install the loopback benchmark's two (or more) real IPFIX templates in its private Redis."""
import socket
import struct
import sys


def command(sock, *args):
    args = [s.encode() if isinstance(s, str) else s for s in args]
    sock.sendall(b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n' % len(a) + a + b'\r\n' for a in args))
    with sock.makefile('rb') as reply:
        line = reply.readline()
    if not line.startswith((b'+', b':')): raise RuntimeError(line[:180])


def install(path, groups):
    assert 2 <= groups <= 14000 and 14000 % groups == 0
    width = 14000 // groups
    packets = []
    for g in range(groups):
        fields = bytearray(struct.pack('!HH', 325, 8))
        for i in range(g * width, (g + 1) * width):
            fields += struct.pack('!HHI', 0x8000 | (1 + i // 56), 8, (1 << 16) | (i % 56))
        body = struct.pack('!HHHH', 2, 8 + len(fields), 300 + g, 1 + width) + fields
        packets.append(struct.pack('!HHIII', 10, 16 + len(body), 0, 0, 77) + body)
    with socket.socket(socket.AF_UNIX) as sock:
        sock.connect(path); command(sock, 'SELECT', '6')
        command(sock, 'HSET', 'HIGH_FREQUENCY_TELEMETRY_SESSION_TABLE|csyncbench|PORT',
                'stream_status', 'enabled', 'session_type', 'ipfix',
                'object_names', ','.join('Ethernet%d' % (i * 4) for i in range(250)),
                'object_ids', ','.join(str(i + 1) for i in range(250)), 'session_config', b''.join(packets))


if __name__ == '__main__': install(sys.argv[1], int(sys.argv[2]))
