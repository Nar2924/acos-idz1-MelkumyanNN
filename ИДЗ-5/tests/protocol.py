"""Проверка протокола реальными датаграммами на loopback."""
import signal
import socket
import subprocess
import tempfile
import threading
import time
from pathlib import Path

root = Path(__file__).resolve().parents[1]
host = '127.0.0.1'


def run(data, scenario, *options):
    with tempfile.TemporaryDirectory() as work, socket.socket(type=socket.SOCK_DGRAM) as sock:
        sock.bind((host, 0))
        port = str(sock.getsockname()[1])
        sock.close()
        args = [root / 'garden_app', host, port, '--seed', '13', *options]
        with subprocess.Popen(args, cwd=work, text=True, stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE) as server:
            try:
                server.stdin.write('\n'.join(map(str, data)) + '\n')
                server.stdin.flush()
                while True:
                    line = server.stdout.readline()
                    assert line, "Сервер не запустился"
                    if 'UDP ' in line:
                        break
                drain = threading.Thread(target=server.stdout.read, daemon=True)
                drain.start()
                scenario(server, port)
                server.wait(timeout=5)
                drain.join(1)
                assert server.returncode == 0
                log = Path(work, 'simulation.log').read_text()
                print(log.splitlines()[-1])
                return log
            finally:
                if server.poll() is None:
                    server.kill()


def duplicate(server, port):
    with socket.socket(type=socket.SOCK_DGRAM) as s:
        s.settimeout(1)
        s.connect((host, int(port)))

        def exchange(seq, command):
            s.send(f'13 {seq} {command}'.encode())
            return s.recv(1201).decode()

        assert 'CONNECTED' in exchange(1, 'GARDENER 7 100')
        assert 'OPTIONS_END' in exchange(2, 'POLL')
        reply = exchange(3, 'SELECT 0 0')
        assert 'WATERING' in reply
        assert reply == exchange(3, 'SELECT 0 0')
        for seq in range(4, 30):
            if 'DONE' in exchange(seq, 'POLL'):
                break
            time.sleep(.02)
        else:
            raise AssertionError('Нет DONE')
        assert 'RETRY' in exchange(seq+1, 'SELECT 0 0')
        assert 'OVERWATER' in exchange(seq+2, 'SELECT 0 1')
        assert 'END reason=all_dead' in exchange(seq+3, 'POLL')
        s.send(f'13 {seq+4} BYE'.encode())


def snapshot(server, port):
    with subprocess.Popen([root / 'monitor_app', host, port], stdout=subprocess.PIPE,
                          text=True) as observer:
        try:
            lines = []
            while True:
                line = observer.stdout.readline()
                assert line
                lines.append(line)
                if line.startswith('SNAPSHOT_END'):
                    break
            assert sum(line.startswith('FLOWER ') for line in lines) == 1000
            server.send_signal(signal.SIGINT)
            assert 'END reason=signal' in observer.communicate(timeout=3)[0]
            assert observer.returncode == 0
        finally:
            if observer.poll() is None:
                observer.kill()


def crash(server, port):
    # Потеря клиента без BYE. Сервер должен освободить цветок и ID.
    with socket.socket(type=socket.SOCK_DGRAM) as sock:
        sock.settimeout(1)
        sock.connect((host, int(port)))
        for request, expected in [(b'8 1 GARDENER 8 1', b'CONNECTED'),
                                  (b'8 2 POLL', b'OPTIONS_END'),
                                  (b'8 3 SELECT 0 0', b'WATERING')]:
            sock.send(request)
            assert expected in sock.recv(1200)
    time.sleep(3.3)
    with subprocess.Popen([root / 'gardener_app', host, port, '8', '100'],
                          stdout=subprocess.PIPE, text=True) as replacement:
        try:
            assert 'CONNECTED gardener=8' in replacement.stdout.readline()
            server.terminate()
            assert 'END reason=signal' in replacement.communicate(timeout=3)[0]
        finally:
            if replacement.poll() is None:
                replacement.kill()


def conflicts(server, port):
    # Две независимые регистрации, затем два выбора по одному снимку.
    with socket.socket(type=socket.SOCK_DGRAM) as a, socket.socket(type=socket.SOCK_DGRAM) as b:
        for sock in (a, b):
            sock.settimeout(1)
            sock.connect((host, int(port)))

        def exchange(sock, request):
            sock.send(request)
            return sock.recv(1200)

        assert b'CONNECTED' in exchange(a, b'1 1 GARDENER 1 1')
        assert b'ERROR' in exchange(b, b'2 1 GARDENER 1 1')
        assert b'CONNECTED' in exchange(b, b'3 1 GARDENER 2 1')
        assert b'ERROR' in exchange(b, b'4 1 GARDENER 3 1')
        server.stdin.write('\n')
        server.stdin.flush()
        for seq in range(2, 20):
            if b'OPTIONS_END' in exchange(a, f'1 {seq} POLL'.encode()):
                break
            time.sleep(.02)
        else:
            raise AssertionError('Нет предложений')
        assert b'OPTIONS_END' in exchange(b, b'3 2 POLL')
        a.send(f'1 {seq+1} SELECT 0 0'.encode())
        b.send(b'3 3 SELECT 0 0')
        answers = [a.recv(1200), b.recv(1200)]
        assert sum(b'WATERING' in r for r in answers) == 1
        assert sum(b'RETRY' in r for r in answers) == 1
        a.send(f'1 {seq+2} BYE'.encode())
        b.send(b'3 4 BYE')
        a.send(b'1 1 GARDENER 1 1')  # запоздалая копия после выхода
        assert b'CONNECTED' in exchange(b, b'5 1 GARDENER 1 1')
        b.send(b'5 2 BYE')
        assert b'SNAPSHOT' in exchange(b, b'6 1 MONITOR')
        b.send(b'6 2 BYE')
        server.terminate()


def lost_packets(server, port):
    # Локальный промежуточный сокет пропускает реальные пакеты клиента и сервера.
    with socket.socket(type=socket.SOCK_DGRAM) as relay:
        relay.bind((host, 0))
        relay.settimeout(2)
        target = (host, int(port))
        args = [root / 'gardener_app', host, str(relay.getsockname()[1]), '7', '100']
        with subprocess.Popen(args, stdout=subprocess.PIPE, text=True) as client:
            try:
                dropped = set()
                old = None
                deadline = time.monotonic() + 6
                while time.monotonic() < deadline:
                    data, addr = relay.recvfrom(1500)
                    if addr == target:
                        if b'CONNECTED' in data:
                            old = data
                        if b'WATERING' in data and 'reply' not in dropped:
                            dropped.add('reply')
                            relay.sendto(old, peer)
                            continue
                        if b'END reason=' in data and 'end' not in dropped:
                            dropped.add('end')
                            continue
                        relay.sendto(data, peer)
                    else:
                        peer = addr
                        if b'GARDENER' in data and 'request' not in dropped:
                            dropped.add('request')
                            continue
                        relay.sendto(data, target)
                        if data.endswith(b'BYE'):
                            break
                out = client.communicate(timeout=2)[0]
                assert dropped == {'request', 'reply', 'end'}
                assert client.returncode == 0 and out.count('WATERING ') == 1
                assert 'DONE flower=0' in out and 'END reason=duration' in out
            finally:
                if client.poll() is None:
                    client.kill()


def capacity(server, port):
    # Независимые сеансы. Отдельные IP-адреса проверяет tests/network.sh.
    with socket.socket(type=socket.SOCK_DGRAM) as sock:
        sock.settimeout(1)
        sock.connect((host, int(port)))
        for i in range(1, 128):
            sock.send(f'{i} 1 MONITOR'.encode())
            reply = sock.recv(1200)
            assert (b'SNAPSHOT' if i <= 126 else b'ERROR') in reply
        for i in (128, 129):
            sock.send(f'{i} 1 GARDENER 0 10'.encode())
            assert b'CONNECTED' in sock.recv(1200)
        for i in range(1, 130):
            sock.send(f'{i} 2 BYE'.encode())
        server.terminate()


def invalid_inputs():
    bad = [
        ('garden_app', 'wrong', '5050', '--defaults'),
        ('garden_app', host, '65536', '--defaults'),
        ('garden_app', host, '5050', '--gardeners', '3'),
        ('garden_app', host, '5050', '--initial-state', 'wilting', '--defaults'),
        ('gardener_app', host, '5050', '1', 'nan'),
        ('gardener_app', host, '5050', '1', '0'),
    ]
    for name, *args in bad:
        result = subprocess.run([root / name, *args], input=b'', capture_output=True, timeout=1)
        assert result.returncode == 1 and result.stderr
    for data in (b'1001\n', b'1\n35\n3\n2\n', b'1\n35\n0\n0\n40\n15\n10\n2\n1\n0\n'):
        result = subprocess.run([root / 'garden_app', host, '5050'], input=data,
                                capture_output=True, timeout=1)
        assert result.returncode == 1 and result.stderr


invalid_inputs()
print('OK: invalid input, thresholds and command line')
log = run([1, 35, 0, 0, 40, 15, 10, 2, 0, 20], conflicts)
assert log.count('WATER_START') == 1 and log.count('WATER_RETRY') == 1
assert log.count('GARDENER_JOIN id=1') == 2
print('OK: manual start, busy flower, duplicate IDs, stale registration')
log = run([1, 35, 0, 0, 40, 15, 10, 2, .75, 20], lost_packets, '--gardeners', '1')
assert log.count('WATER_START') == 1 and 'cycles=1' in log
print('OK: lost registration, lost watering reply, stale reply and lost END')
log = run([1, 35, 0, 0, 40, 15, 10, 2, 0, 20], capacity)
assert log.count('MONITOR_JOIN') == 126 and log.count('GARDENER_JOIN') == 2
print('OK: 126 observer sessions plus two gardeners')

log = run([1, 30, 0, 0, 40, 15, 20, 1, 0, 50], crash, '--gardeners', '1')
assert 'WATER_CANCEL gardener=8' in log and log.count('GARDENER_JOIN id=8') == 2
print('OK: timeout and reuse of gardener ID')
log = run([1, 35, 0, 0, 40, 15, 10, 2, 0, 20], duplicate, '--gardeners', '1')
assert log.count('WATER_START') == 1 and 'overwater=1 cycles=1' in log
run([1000, 80, 1, 2, 40, 15, 30, 1, 0, 50], snapshot, '--gardeners', '0')
log = run([1, 41, 100, 100, 40, 15, 5, 1, 1, 50], lambda *_: None, '--gardeners', '0')
assert 'NORMAL -> WILTING' in log and 'reason=all_dried' in log
print('OK: duplicate, stale selection, overwatering, 1000 flowers, SIGINT, drying')


def slow_snapshot(server, port):
    # Начинаем остановку, когда наблюдатель получил лишь первую часть снимка.
    with socket.socket(type=socket.SOCK_DGRAM) as sock:
        sock.settimeout(1)
        sock.connect((host, int(port)))
        lines = []
        for seq in range(1, 200):
            command = 'MONITOR' if seq == 1 else 'POLL'
            sock.send(f'10 {seq} {command}'.encode())
            reply = sock.recv(1201)
            assert len(reply) <= 1200 and reply.endswith(b'\n')
            header, *chunk = reply.decode().splitlines()
            assert header == f'10 {seq}'
            lines.extend(chunk)
            if seq == 1:
                server.terminate()
            if lines[-1].startswith('END '):
                break
            time.sleep(.02)
        assert [int(line.split()[1][3:]) for line in lines if line.startswith('FLOWER ')] == list(range(1000))
        assert lines.count('SNAPSHOT_END') == 1
        assert lines[-1].startswith('END reason=signal ')
        sock.send(f'10 {seq+1} BYE'.encode())


run([1000, 80, 1, 2, 40, 15, 30, 1, 0, 50], slow_snapshot, '--gardeners', '2')
log = run([1, 15, 0, 0, 40, 15, 5, 1, 0, 50], lambda *_: None, '--gardeners', '2')
assert 'reason=all_dried time=0.000' in log
log = run([1, 60, 0, 0, 40, 15, 5, 1, .075, 200], lambda *_: None, '--gardeners', '0')
assert 'reason=duration time=0.075' in log
print('OK: shutdown during delayed snapshot, initial death and partial last step')
