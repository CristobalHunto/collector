#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
TCP-сервер сбора событий от коллектора(ов).

Протокол:
  После accept:
    <session_id>\n
  Далее потоком:
    <id>,<FILETIME>,<type>,<строка>,<дополнение>\n

  Инварианты:
    - одна запись = ровно одна строка, завершённая '\n';
    - "сырых" '\n' внутри тела нет; в JSON перевод строки — это '\n' (два символа);
    - "строка" и "дополнение" — CSV-поля, при необходимости закавычены коллектором.

  Сервер добавляет session_id первым полем и пишет в общий CSV:
    session_id,id,FILETIME,type,строка,дополнение

  Остановка: ввести 'q' (или 'quit'/'exit') + Enter, либо Ctrl+C.
"""

import csv
import io
import json
import queue
import socket
import sys
import threading
from datetime import datetime

# ----------------------------- Константы ------------------------------------

HOST = "0.0.0.0"
PORT = 5555
CSV_PATH = "events.csv"
MAX_LINE = 1 << 20          # 1 МБ — максимум на одну строку пакета
BACKLOG = 16

# sentinel для остановки Writer-потока
_STOP = object()

# ----------------------------- Утилиты --------------------------------------

def filetime_to_local(ft_str: str) -> str:
    """FILETIME (100-нс интервалы с 1601-01-01 UTC) -> локальное время строкой."""
    try:
        ft = int(ft_str)
    except ValueError:
        return ft_str
    unix = ft / 10_000_000 - 11_644_473_600
    try:
        return datetime.fromtimestamp(unix).strftime("%Y-%m-%d %H:%M:%S.%f")[:-3]
    except (OverflowError, OSError, ValueError):
        return ft_str


def log(msg: str) -> None:
    """Потокобезопасный лог в stderr с временной меткой."""
    ts = datetime.now().strftime("%H:%M:%S.%f")[:-3]
    print(f"[{ts}] {msg}", file=sys.stderr, flush=True)


# ----------------------------- Writer ---------------------------------------

class Writer(threading.Thread):
    """
    Единственный писатель в CSV. Забирает кортежи из общей очереди:
        (session_id, id_, filetime, type_, stroka, dop)
    Пишет строку в CSV и дублирует в stdout в человекочитаемом виде.
    """

    def __init__(self, q: "queue.Queue", csv_path: str):
        super().__init__(name="writer", daemon=False)
        self.q = q
        self.csv_path = csv_path
        self._csv_file = None
        self._csv_writer = None

    def run(self) -> None:
        self._csv_file = open(self.csv_path, "a", encoding="utf-8", newline="")
        self._csv_writer = csv.writer(self._csv_file, quoting=csv.QUOTE_MINIMAL)
        try:
            while True:
                item = self.q.get()
                if item is _STOP:
                    break
                try:
                    self._write_item(item)
                except Exception as e:
                    import traceback
                    log(f"writer: ошибка обработки записи: {e!r}")
                    traceback.print_exc()
        finally:
            try:
                if self._csv_file:
                    self._csv_file.flush()
                    self._csv_file.close()
            finally:
                log("writer: остановлен")

    def _write_item(self, item) -> None:
        session_id, id_, ft, tp, stroka, dop = item
        # csv.writer сам закавычит поля, если внутри есть запятые/кавычки/\n
        self._csv_writer.writerow([session_id, id_, ft, tp, stroka, dop])
        self._csv_file.flush()

        ts = filetime_to_local(ft)
        sid = session_id[:8] if session_id else "-"
        print(f"[{ts}] session={sid} id={id_} type={tp} | {stroka} | {dop}",
              flush=True)


# ----------------------------- Connection handler ---------------------------

class ConnectionHandler(threading.Thread):
    """
    Обслуживает одно TCP-соединение: читает session_id, затем тела пакетов,
    валидирует и кладёт в общую очередь.
    """

    def __init__(self, conn: socket.socket, addr, q: "queue.Queue"):
        super().__init__(name=f"conn-{addr[0]}:{addr[1]}", daemon=True)
        self.conn = conn
        self.addr = addr
        self.q = q

    def run(self) -> None:
        peer = f"{self.addr[0]}:{self.addr[1]}"
        log(f"{peer}: подключён")
        try:
            self.conn.settimeout(None)
            # newline="\n" — readline() режет по '\n'; CRLF превратится в '\r' в конце, отрежем
            f = self.conn.makefile("r", encoding="utf-8", newline="\n")

            # --- 1. session_id (первая строка) ---
            sid_line = f.readline(MAX_LINE)
            if not sid_line:
                log(f"{peer}: соединение закрыто до session_id")
                return
            sid = sid_line.rstrip("\r\n")
            if not sid:
                log(f"{peer}: пустой session_id — рвём соединение")
                return
            log(f"{peer}: session_id={sid}")

            # --- 2. тела пакетов ---
            while True:
                line = f.readline(MAX_LINE)
                if not line:
                    break  # штатное закрытие соединения
                if not line.endswith("\n"):
                    # либо не влезло в MAX_LINE, либо оборвано посреди строки
                    log(f"{peer}: строка без '\\n' (лимит {MAX_LINE} или обрыв) — рвём")
                    break

                body = line.rstrip("\r\n")
                if not body:
                    continue  # пустые строки игнорируем

                parsed = self._parse_body(peer, body)
                if parsed is not None:
                    self.q.put((sid, *parsed))

        except (ConnectionResetError, BrokenPipeError, OSError) as e:
            log(f"{peer}: обрыв соединения: {e!r}")
        except Exception as e:  # noqa: BLE001
            log(f"{peer}: неожиданная ошибка: {e!r}")
        finally:
            try:
                self.conn.close()
            except OSError:
                pass
            log(f"{peer}: отключён")

    def _parse_body(self, peer: str, body: str):
        """
        Возвращает кортеж (id_, filetime, type_, stroka, dop) или None.
        Тело — готовая CSV-строка из 5 полей.
        """
        try:
            fields = next(csv.reader(io.StringIO(body)))
        except (csv.Error, StopIteration) as e:
            log(f"{peer}: CSV parse error: {e!r} | body={body[:200]!r}")
            return None

        if len(fields) != 5:
            log(f"{peer}: ожидалось 5 полей, получено {len(fields)} | body={body[:200]!r}")
            return None

        id_, ft, tp, stroka, dop = fields

        if not id_.isdigit():
            log(f"{peer}: id не число: {id_!r}")
            return None
        if not ft.isdigit():
            log(f"{peer}: FILETIME не число: {ft!r}")
            return None
        if not tp.isdigit():
            log(f"{peer}: type не число: {tp!r}")
            return None

        # дополнение должно быть JSON — но не теряем запись, если не парсится
        try:
            json.loads(dop) if dop else None
        except json.JSONDecodeError as e:
            log(f"{peer}: дополнение не JSON ({e.msg}) — пишем как есть | {dop[:200]!r}")

        return id_, ft, tp, stroka, dop


# ----------------------------- Stdin listener -------------------------------

class StdinListener(threading.Thread):
    """
    Слушает stdin в отдельном потоке. Команда 'q'/'quit'/'exit'
    взводит stop_event и закрывает listen-сокет, чтобы разбудить accept().
    """

    def __init__(self, stop_event: threading.Event, srv: socket.socket):
        super().__init__(name="stdin", daemon=True)
        self.stop_event = stop_event
        self.srv = srv

    def run(self) -> None:
        while not self.stop_event.is_set():
            try:
                line = input()
            except (EOFError, KeyboardInterrupt):
                break
            cmd = line.strip().lower()
            if cmd in ("q", "quit", "exit"):
                log("stdin: получена команда остановки")
                self.stop_event.set()
                try:
                    self.srv.close()   # разбудит accept() -> OSError
                except OSError:
                    pass
                return
            if cmd:
                log(f"stdin: неизвестная команда {cmd!r} (q — выход)")


# ----------------------------- main -----------------------------------------

def main() -> int:
    q: "queue.Queue" = queue.Queue()
    stop_event = threading.Event()

    writer = Writer(q, CSV_PATH)
    writer.start()

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        srv.bind((HOST, PORT))
        srv.listen(BACKLOG)
    except OSError as e:
        log(f"не удалось занять {HOST}:{PORT}: {e!r}")
        q.put(_STOP)
        writer.join()
        return 1

    log(f"слушаю {HOST}:{PORT}, CSV -> {CSV_PATH}  (q + Enter — остановить)")

    StdinListener(stop_event, srv).start()

    try:
        while not stop_event.is_set():
            try:
                conn, addr = srv.accept()
            except OSError as e:
                if stop_event.is_set():
                    break          # штатная остановка через 'q'
                log(f"accept: {e!r}")
                continue
            ConnectionHandler(conn, addr, q).start()
    except KeyboardInterrupt:
        log("получен Ctrl+C — останавливаемся")
        stop_event.set()
    finally:
        try:
            srv.close()
        except OSError:
            pass
        q.put(_STOP)
        writer.join()
        log("сервер остановлен")

    return 0


if __name__ == "__main__":
    sys.exit(main())