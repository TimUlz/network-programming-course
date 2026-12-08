# Загрузка файла на TFTP-сервер (WRQ)

Решение на C++17 по [ветке tftp_proto](https://github.com/worriedlemon/TOPCollege-SysNet/tree/tftp_proto). Код сервера находится в [tftp_server/server.cpp](../../tftp_server/server.cpp).

## Как работает запись

1. Клиент отправляет WRQ с именем файла и режимом `octet`. Сервер отвечает `ACK 0` со своего порта передачи.
2. Клиент отправляет блоки DATA, начиная с номера 1. Сервер записывает до 512 байт из блока и отправляет ACK с тем же номером. Повтор уже принятого блока получает ACK без повторной записи.
3. Блок короче 512 байт завершает передачу. Если размер файла кратен 512 байтам, клиент отправляет отдельный пустой блок. Сервер сохраняет файл до отправки последнего ACK.
4. Файл сохраняется в `tftp_server/files`. Если `file.txt` уже есть, сервер выбирает свободное имя `file_1.txt`, `file_2.txt` и так далее.

## Проверка на macOS

Из корня репозитория в первом терминале запустить сервер.

```sh
cmake -S . -B build
cmake --build build --target tftp_server
./build/tftp_server
```

Во втором терминале подключиться встроенным клиентом macOS. Команда `binary` включает режим `octet`.

```text
tftp 127.0.0.1 6969
binary
put tftp_server/files/hello.txt file.txt
put tftp_server/files/hello.txt file.txt
quit
```

Сравнить содержимое исходного файла с обеими копиями.

```sh
cmp tftp_server/files/hello.txt tftp_server/files/file.txt
cmp tftp_server/files/hello.txt tftp_server/files/file_1.txt
```

Если клиент поддерживает ключи из примера преподавателя, команду можно выполнить одной строкой.

```sh
tftp -m octet 127.0.0.1 6969 -c put tftp_server/files/hello.txt file.txt
```

Интеграционная проверка запускает отдельный сервер с временной папкой файлов.

```sh
python3 -u tests/check_tftp.py
```

[Вывод проверки](rezultat.txt) · [Снимок вывода](run.png)
