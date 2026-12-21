#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""
dac_wave_server.py — локальная «волна» для ESP32-P4 audio_dac_p4.

Что делает:
  * сканирует папку с музыкой (MP3/FLAC), раскладывает треки по жанровым
    бакетам (классика / диско / попса / джаз / прочее);
  * отдаёт бесконечный радиопоток по жанру:  http://<IP>:8087/stream/<жанр>
    Плата играет этот URL как обычную интернет-станцию (NVS -> станции).
  * веб-страница управления: http://<IP>:8087/
      - Skip (переключить трек прямо в потоке, соединение рвётся бесшовно)
      - Like / Ban (бан выкидывает трек из ротации навсегда, like повышает вес)
  * всё состояние (лайки/баны/история) — в wave_state.json рядом со скриптом.

Запуск:
    python dac_wave_server.py --dir "D:\Music" [--port 8087]

Зависимости: только стандартная библиотека. mutagen (pip install mutagen)
необязателен — с ним точнее теги, без него жанр берётся из имени файла/папки.
"""

import argparse
import hashlib
import json
import os
import random
import re
import socket
import sys
import threading
import time
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

# ----------------------------------------------------------------- жанры ---
GENRES = ["classic", "disco", "pop", "jazz", "other"]

GENRE_TITLES = {
    "classic": "Классика",
    "disco":   "Диско",
    "pop":     "Попса",
    "jazz":    "Джаз",
    "other":   "Разное",
}

GENRE_KEYWORDS = {
    "classic": ["classic", "классик", "sympho", "симфон", "piano", "пиан",
                "mozart", "bach", "vivaldi", "chopin", "beethoven",
                "чайковск", "бетховен", "моцарт", "бах", "вивальди", "шопен",
                "opera", "опера", "concert", "концерт", "sonata", "соната"],
    "disco":   ["disco", "диско", "funk", "фанк", "80", "eighties",
                "abba", "bee gees", "boney m", "eurodance", "советск",
                "итали", "italo", "motown"],
    "pop":     ["pop", "поп", "dance", "танц", "euro", "хит", "hit",
                "retro", "ретро", "эстрад", "эстрада", "советск"],
    "jazz":    ["jazz", "джаз", "swing", "свинг", "blues", "блюз",
                "bossa", "bossa", "sax", "сакс"],
}

AUDIO_EXT = (".mp3", ".flac")
STREAM_EXT = (".mp3", ".flac")   # что можно лить в бесконечный поток

# ------------------------------------------------------------- библиотека ---
class Track:
    __slots__ = ("path", "ext", "title", "artist", "genre", "tid", "size")

    def __init__(self, path):
        self.path = path
        self.ext = os.path.splitext(path)[1].lower()
        self.size = 0
        try:
            self.size = os.path.getsize(path)
        except OSError:
            self.size = 0
        base = os.path.basename(path)
        stem = os.path.splitext(base)[0]
        self.artist, self.title = self._guess(stem)
        self.genre = self._genre(path)
        self.tid = hashlib.md5(path.encode("utf-8", "replace")).hexdigest()[:12]

    @staticmethod
    def _guess(stem):
        # "07 - Artist - Title" / "Artist - Title" / просто имя
        s = re.sub(r"^\d{1,3}[\s\-\._]+", "", stem)
        parts = re.split(r"\s+-\s+", s, maxsplit=1)
        if len(parts) == 2:
            return parts[0].strip(), parts[1].strip()
        return "", s.strip()

    def _genre(self, path):
        tags = self._tags()
        hay = " ".join([
            tags.get("genre") or "",
            os.path.relpath(path).lower(),
        ])
        for g, kws in GENRE_KEYWORDS.items():
            for kw in kws:
                if kw in hay:
                    return g
        return "other"

    def _tags(self):
        # mutagen если есть — иначе пусто
        try:
            from mutagen import File as MFile  # noqa
        except Exception:
            return {}
        try:
            m = MFile(self.path, easy=True)
            if m is None:
                return {}
            return {k.lower(): (v[0] if isinstance(v, list) and v else v)
                    for k, v in (m.tags or {}).items()}
        except Exception:
            return {}

    def display(self):
        if self.artist:
            return f"{self.artist} — {self.title}"
        return self.title

LIB = []            # все треки
BY_GENRE = {g: [] for g in GENRES}

def scan_library(music_dir):
    global LIB, BY_GENRE
    LIB, BY_GENRE = [], {g: [] for g in GENRES}
    for root, _dirs, files in os.walk(music_dir):
        for f in files:
            if f.lower().endswith(AUDIO_EXT):
                LIB.append(Track(os.path.join(root, f)))
    for t in LIB:
        BY_GENRE[t.genre].append(t)
    print(f"[библиотека] треков: {len(LIB)}; по жанрам: "
          + ", ".join(f"{g}={len(BY_GENRE[g])}" for g in GENRES))

# ------------------------------------------------------------------ state ---
STATE_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                          "wave_state.json")
_lock = threading.Lock()
_state = {"likes": [], "bans": [], "history": {}, "meta": {}}

def state_load():
    global _state
    if os.path.exists(STATE_PATH):
        try:
            with open(STATE_PATH, "r", encoding="utf-8") as f:
                _state.update(json.load(f))
        except Exception as e:
            print(f"[state] не удалось прочитать {STATE_PATH}: {e}")

def state_save():
    with _lock:
        try:
            with open(STATE_PATH, "w", encoding="utf-8") as f:
                json.dump(_state, f, ensure_ascii=False, indent=1)
        except Exception as e:
            print(f"[state] не удалось записать: {e}")

# --------------------------------------------------------------- очередь ---
def is_banned(tid):
    return tid in _state["bans"]

def pick_next(genre):
    """Выбор следующего трека: без банов и недавней истории, лайки с весом 3."""
    pool = [t for t in BY_GENRE[genre] if not is_banned(t.tid)]
    if not pool:
        pool = [t for t in LIB if not is_banned(t.tid)]  # бакет пуст — из всех
    if not pool:
        return None
    hist = _state["history"].get(genre, [])
    recent = set(hist[-min(10, len(pool) - 1):]) if len(pool) > 1 else set()
    cand = [t for t in pool if t.tid not in recent] or pool
    weights = [3 if t.tid in _state["likes"] else 1 for t in cand]
    return random.choices(cand, weights=weights, k=1)[0]

def push_history(genre, tid):
    with _lock:
        h = _state["history"].setdefault(genre, [])
        h.append(tid)
        del h[:-30]

# ---------------------------------------------------------------- поток ----
class Streamer:
    """Одна бесконечная «станция» на жанр. Скип — событие."""
    def __init__(self):
        self.ev = {g: threading.Event() for g in GENRES}
        self.now = {g: {"title": "", "artist": "", "file": "", "tid": ""} for g in GENRES}

    def skip(self, genre):
        self.ev[genre].set()

    def set_now(self, genre, tr):
        self.now[genre] = {"title": tr.title, "artist": tr.artist,
                           "file": tr.display(), "tid": tr.tid}

STREAMER = Streamer()

def strip_id3(path):
    """Возвращает (файл, начальная позиция) — пропускает ID3v2 у mp3."""
    f = open(path, "rb")
    head = f.read(10)
    if head[:3] == b"ID3" and (head[5] & 0x80) == 0:
        size = (head[6] << 21) | (head[7] << 14) | (head[8] << 7) | head[9]
        return f, 10 + size
    f.seek(0)
    return f, 0

def stream_loop(conn, genre):
    """Рабочая лошадка: льёт трек за треком, пока клиент не отвалился."""
    s = conn.makefile("wb")
    try:
        s.write(b"HTTP/1.1 200 OK\r\n"
                b"Content-Type: audio/mpeg\r\n"
                b"Connection: close\r\n"
                b"Cache-Control: no-cache\r\n"
                b"Icecast-MetaInt: 0\r\n\r\n")
        s.flush()
    except OSError:
        s.close()
        conn.close()
        return

    conn.settimeout(None)
    while True:
        tr = pick_next(genre)
        if tr is None:
            time.sleep(2)
            continue
        push_history(genre, tr.tid)
        STREAMER.set_now(genre, tr)
        print(f"[stream:{genre}] {tr.display()}")
        f = None
        try:
            f, off = strip_id3(tr.path)
            f.seek(off)
            while True:
                if STREAMER.ev[genre].is_set():
                    STREAMER.ev[genre].clear()
                    break
                chunk = f.read(32768)
                if not chunk:
                    break
                s.write(chunk)
                s.flush()
            f.close()
        except (OSError, BrokenPipeError):
            try:
                f.close()
            except Exception:
                pass
            try:
                s.close()
            except Exception:
                pass
            return
        time.sleep(0.05)   # микропауза между треками

# ------------------------------------------------------------------ http ----
PAGE = """<!doctype html><html lang=ru><head><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1">
<title>Волна — audio_dac_p4</title><style>
body{background:#101418;color:#dfe6ee;font-family:Segoe UI,Arial,sans-serif;
margin:0;padding:24px;max-width:860px;margin-inline:auto}
h1{font-size:1.5em;margin:0 0 4px}.sub{color:#8aa0b4;margin-bottom:24px}
.card{background:#1a2027;border-radius:12px;padding:16px 18px;margin:14px 0}
.np{font-size:1.15em;font-weight:600}.gr{color:#8aa0b4;font-size:.9em}
button{background:#2d6cdf;color:#fff;border:0;border-radius:8px;padding:9px 16px;
margin:4px 6px 0 0;font-size:1em;cursor:pointer}
button.ban{background:#b3403c}button.like{background:#2f9e5b}
button:hover{filter:brightness(1.15)}
input{background:#0d1116;color:#dfe6ee;border:1px solid #2c3742;border-radius:8px;
padding:8px;width:calc(100% - 18px);margin-top:6px;font-family:inherit}
.url{font-family:Consolas,monospace;color:#7fd08a;word-break:break-all}
small{color:#6d8092}
</style></head><body>
<h1>Волна</h1><div class=sub>локальный радио-сервер для ESP32-P4</div>
<div class=card><div class=np id=np>—</div><div class=gr id=gr>&nbsp;</div>
<button onclick=act('skip')>Skip</button>
<button class=like onclick=act('like')>Like</button>
<button class=ban onclick=act('ban')>Ban</button></div>
<div class=card><b>Потоки (добавить в станции на плате):</b><div id=urls></div></div>
<script>
let g='pop';
const G=__GENRES__;
function urls(){let h='';for(const k in G)h+=G[k]+': <span class=url>'+
location.origin+'/stream/'+k+'</span><br>';document.getElementById('urls').innerHTML=h}
async function poll(){try{const r=await fetch('/api/now');const j=await r.json();
document.getElementById('np').textContent=j.file||'—';
document.getElementById('gr').textContent=(G[j.genre]||'')+': активный жанр — '+G[g];
}catch(e){}}
function act(a){fetch('/api/'+a+'?genre='+g).then(poll)}
window.onload=()=>{urls();poll();setInterval(poll,2000)};
</script></body></html>""".replace("__GENRES__", json.dumps(GENRE_TITLES, ensure_ascii=False))

class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass  # не шумим в консоль — поток и так пишет Now Playing

    def _json(self, obj):
        b = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)

    def do_GET(self):
        path, _, query = self.path.partition("?")
        q = dict(p.split("=", 1) for p in query.split("&") if "=" in p)

        if path == "/" or path == "/index.html":
            b = PAGE.encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(b)))
            self.end_headers()
            self.wfile.write(b)
            return

        if path.startswith("/stream/"):
            genre = path[len("/stream/"):]
            if genre not in GENRES:
                self.send_error(404)
                return
            # поток шлёт заголовки сам, разделяемое соединение не трогаем
            self.close_connection = True
            stream_loop(self.connection, genre)
            return

        if path == "/api/now":
            self._json({"genre": self._cur_genre(q.get("genre", "pop")),
                        **STREAMER.now.get(self._cur_genre(q.get("genre", "pop")), {})})
            return
        if path == "/api/skip":
            STREAMER.skip(q.get("genre", "pop"))
            self._json({"ok": True})
            return
        if path == "/api/like":
            self._feedback(q, "likes")
            return
        if path == "/api/ban":
            self._feedback(q, "bans")
            return
        if path == "/api/genres":
            self._json({g: len(BY_GENRE[g]) for g in GENRES})
            return

        self.send_error(404)

    @staticmethod
    def _cur_genre(g):
        return g if g in GENRES else "pop"

    def _feedback(self, q, kind):
        g = self._cur_genre(q.get("genre", "pop"))
        tid = STREAMER.now[g].get("tid", "")
        if tid:
            with _lock:
                lst = _state[kind]
                if kind == "likes":
                    if tid in _state["bans"]:
                        _state["bans"].remove(tid)
                    if tid not in lst:
                        lst.append(tid)
                else:
                    if tid in _state["likes"]:
                        _state["likes"].remove(tid)
                    if tid not in lst:
                        lst.append(tid)
            state_save()
            if kind == "bans":
                STREAMER.skip(g)   # забаненный немедленно уходит из эфира
        self._json({"ok": True, "tid": tid})

def get_local_ip():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))
        return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"
    finally:
        s.close()

def main():
    ap = argparse.ArgumentParser(description="Локальная волна для audio_dac_p4")
    ap.add_argument("--dir", required=True, help="папка с музыкой")
    ap.add_argument("--port", type=int, default=8087)
    args = ap.parse_args()

    if not os.path.isdir(args.dir):
        print(f"Папка не найдена: {args.dir}")
        sys.exit(1)

    state_load()
    scan_library(args.dir)

    ip = get_local_ip()
    print(f"[ок] волна доступна:  http://{ip}:{args.port}/")
    for g in GENRES:
        print(f"     станция {GENRE_TITLES[g]}:  http://{ip}:{args.port}/stream/{g}")

    srv = ThreadingHTTPServer(("0.0.0.0", args.port), Handler)
    srv.daemon_threads = True
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        state_save()
        print("\n[стоп] состояние сохранено")

if __name__ == "__main__":
    main()
