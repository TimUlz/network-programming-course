import os
import shutil
import socket
import struct
import subprocess
import tempfile
from pathlib import Path


def header(opcode, block):
    return struct.pack("!HH", opcode, block)


def request(client, server, opcode, name):
    client.sendto(struct.pack("!H", opcode) + name.encode() + b"\x00octet\x00", server)
    return client.recvfrom(1024)


def upload(server, name, data, check_duplicate=False):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
        client.settimeout(4)
        ack, transfer = request(client, server, 2, name)
        assert ack == header(4, 0) and transfer != server
        for number, start in enumerate(range(0, len(data) + 1, 512), 1):
            packet = header(3, number) + data[start:start + 512]
            client.sendto(packet, transfer)
            assert client.recvfrom(1024) == (header(4, number), transfer)
            if check_duplicate:
                client.sendto(packet, transfer)
                assert client.recvfrom(1024) == (header(4, number), transfer)


def check(server, directory, source):
    data = bytes(range(256)) * 5 + b"\x00\xff"
    upload(server, "file.txt", data, check_duplicate=True)
    assert (directory / "file.txt").read_bytes() == data
    print("WRQ 1282 байта: ACK 0 → 1 → 2 → 3, повторы DATA не удваивают запись.")

    upload(server, "file.txt", b"x" * 512)
    assert (directory / "file.txt").read_bytes() == data
    assert (directory / "file_1.txt").read_bytes() == b"x" * 512
    print("WRQ 512 байт: последний DATA пустой, исходный файл сохранён.")

    upload(server, "empty.txt", b"")
    assert (directory / "empty.txt").read_bytes() == b""
    print("WRQ 0 байт: сервер сохранил пустой файл.")

    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
        client.settimeout(4)
        response, _ = request(client, server, 2, "../outside.txt")
        assert response.startswith(header(5, 4))
        assert not (directory.parent / "outside.txt").exists()
        response, transfer = request(client, server, 1, "file_1.txt")
        assert response == header(3, 1) + b"x" * 512
        client.sendto(header(4, 1), transfer)
        assert client.recvfrom(1024) == (header(3, 2), transfer)
        client.sendto(header(4, 2), transfer)
    print("Сохранённый файл доступен через RRQ. Запись за пределами files отклонена.")

    if os.uname().sysname == "Darwin" and shutil.which("tftp"):
        source.write_bytes(data)
        subprocess.run(["tftp", server[0], str(server[1])],
                       input=f"binary\nput {source} native.txt\nquit\n",
                       text=True, timeout=10, check=True)
        assert (directory / "native.txt").read_bytes() == data
        print("Клиент macOS tftp: put в режиме binary, содержимое совпало.")


with tempfile.TemporaryDirectory() as temp:
    directory = Path(temp) / "files"
    with subprocess.Popen(["build/tftp_server", "0", str(directory)],
                          stdout=subprocess.PIPE, text=True) as process:
        try:
            status = process.stdout.readline().split()
            assert status and status[0] == "READY", status
            print(f"TFTP-сервер запущен на 127.0.0.1:{status[1]}")
            check(("127.0.0.1", int(status[1])), directory, Path(temp) / "input.txt")
            print("Все проверки TFTP пройдены.")
        finally:
            process.terminate()
