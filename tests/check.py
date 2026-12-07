"""Интеграционные проверки на локальном TCP."""
from contextlib import contextmanager, ExitStack
from pathlib import Path
import select
import socket
import subprocess
import sys
import tempfile

exe = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path("build/network").resolve()


def read_line(stream):
    if not select.select([stream], [], [], 5)[0]:
        raise TimeoutError("Строка не получена")
    return stream.readline().rstrip()


@contextmanager
def serve(mode, cwd=None):
    with subprocess.Popen([exe, "server", mode, "0"], cwd=cwd,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as server:
        try:
            status = read_line(server.stdout)
            assert status.startswith("READY "), status
            yield server, status.split()[1]
        finally:
            if server.poll() is None:
                server.terminate()
            server.wait(timeout=5)


def client(mode, port, value=None, data=None):
    args = [exe, "client", mode, port]
    if value is not None:
        args.append(value)
    return subprocess.check_output(args, input=data, text=True, timeout=5).strip()


def echo():
    with serve("echo") as (_, port):
        output = client("echo", port, "Привет TCP")
        assert output == "echo: Привет TCP"
        print(f"Соединение: 127.0.0.1:{port}")
        print("Клиент отправил: Привет TCP")
        print("Ответ:", output)


def game():
    for a, b, expected in [("rock", "scissors", ("win", "lose")),
                           ("paper", "paper", ("draw", "draw")),
                           ("scissors", "rock", ("lose", "win"))]:
        with serve("game") as (_, port):
            with subprocess.Popen([exe, "client", "game", port, a],
                                  stdout=subprocess.PIPE, text=True) as first:
                second = client("game", port, b)
                output, _ = first.communicate(timeout=5)
                results = output.strip(), second
            assert results == expected
            print(f"{a} / {b} → {results[0]} / {results[1]}")


def tickets():
    with tempfile.TemporaryDirectory() as work:
        with serve("tickets", work) as (server, port):
            result = client("tickets", port, data='Иван\nСбой "печати"\n4\n1.5\n')
            assert result.endswith("ok: saved")
            lines, errors = server.communicate(timeout=5)
            assert server.returncode == 0, errors
            saved = (Path(work) / "tickets.log").read_text()
            assert lines.strip() == saved.strip()
            for field in ('Иван', 'Сбой "печати"', 'Приоритет: 4', 'Часы: 1.5'):
                assert field in saved
            print("Клиент получил: ok: saved")
            print("Содержимое tickets.log:")
            print(saved.strip())


def peer(stack, port):
    s = stack.enter_context(socket.create_connection(("127.0.0.1", int(port)), timeout=3))
    return s


def line(sock):
    data = b""
    while not data.endswith(b"\n"):
        byte = sock.recv(1)
        if not byte:
            raise ConnectionError("Ожидалась строка")
        data += byte
    return data.decode().rstrip()


def quiet(sock):
    assert not select.select([sock], [], [], 0.1)[0], "Отправителю пришла копия"


def chat():
    with serve("log") as (server, port), ExitStack() as stack:
        sock = peer(stack, port)
        assert read_line(server.stdout) == "Клиент подключён"
        sock.sendall(b"Alice\npart 1\n")
        assert read_line(server.stdout) == "Alice: part 1"
        quiet(sock)
        print("Часть 1, сервер записал в консоль: Alice: part 1")

    for mode in ("threads", "poll"):
        with serve(mode) as (server, port), ExitStack() as stack:
            clients = []
            for _ in range(3):
                clients.append(peer(stack, port))
                assert read_line(server.stdout) == "Клиент подключён"
            alice, bob, cara = clients
            bob.sendall(b"Bob\n")
            cara.sendall(b"Cara\n")
            alice.sendall(b"Alice\nhel")
            alice.sendall(b"lo\n")
            assert line(bob) == line(cara) == "Alice: hello"
            quiet(alice)
            print(f"{mode}: Bob и Cara получили Alice: hello. Alice копию не получила.")
            assert read_line(server.stdout) == "Alice: hello"
            bob.shutdown(socket.SHUT_RDWR)
            alice.sendall(b"after disconnect\n")
            assert line(cara) == "Alice: after disconnect"
            assert read_line(server.stdout) == "Alice: after disconnect"
            print(f"{mode}: после отключения Bob доставка Cara продолжается.")
            process = stack.enter_context(subprocess.Popen(
                [exe, "client", "chat", port, "Dave"], stdin=subprocess.PIPE,
                stdout=subprocess.PIPE, text=True))
            try:
                assert read_line(server.stdout) == "Клиент подключён"
                process.stdin.write("online\n")
                process.stdin.flush()
                assert line(alice) == line(cara) == "Dave: online"
                alice.sendall(b"to C++ client\n")
                assert read_line(process.stdout) == "Alice: to C++ client"
                process.stdin.write("/quit\n")
                process.stdin.flush()
                assert process.wait(timeout=5) == 0
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait()
            print(f"{mode}: клиент C++ принял сообщение, пока ждал ввода.")


checks = {"01-tcp": echo, "02-game": game, "03-tickets": tickets, "04-chat": chat}
for name, check in checks.items():
    if len(sys.argv) > 2 and sys.argv[2] != name:
        continue
    print(name, flush=True)
    check()
    print("Проверка пройдена.", flush=True)
