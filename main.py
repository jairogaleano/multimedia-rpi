#!/usr/bin/env python3
"""
Proyecto Multimedia Unificado — Raspberry Pi 3B
================================================

Controla en un único proceso:
  * Pantalla OLED SSD1306 (I2C, 128x64, 0x3C): barras CAVA + páginas de info.
  * Dos botones GPIO (negro 17, blanco 27): control de MPD, menú y volumen.
  * Reproducción de sonidos TTS (gTTS + mpg123) en cola secuencial no bloqueante.

Ejecutar en la Raspberry Pi:
    python3 /home/plex/Documentos/multimedia/main.py
"""

import os
import json
import time
import queue
import signal
import socket
import threading
import subprocess
from pathlib import Path

# ---------------------------------------------------------------------------
# Dependencias opcionales
# ---------------------------------------------------------------------------
try:
    import yaml
except ImportError:  # pragma: no cover
    yaml = None

try:
    import RPi.GPIO as GPIO
except ImportError:  # pragma: no cover
    GPIO = None

try:
    import board
    import busio
    import adafruit_ssd1306
    from PIL import Image, ImageDraw, ImageFont
except ImportError:  # pragma: no cover
    board = busio = adafruit_ssd1306 = Image = ImageDraw = ImageFont = None

try:
    import psutil
except ImportError:  # pragma: no cover
    psutil = None

# ---------------------------------------------------------------------------
# Rutas y configuración por defecto
# ---------------------------------------------------------------------------
BASE_DIR = Path(__file__).resolve().parent
CONFIG_FILE = BASE_DIR / "config.yaml"
SOUNDS_DIR = BASE_DIR / "sounds"

DEFAULT_CONFIG = {
    "oled": {
        "i2c_address": 0x3C,
        "width": 128,
        "height": 64,
        "i2c_bus": 1,
        "baudrate": 400000,
    },
    "gpio": {
        "btn_black": 17,
        "btn_white": 27,
        "debounce": 0.15,
        "long_press": 1.0,
        "min_press": 0.05,
        "both_window": 0.20,
        "poll_interval": 0.05,
    },
    "mpd": {
        "host": "localhost",
        "port": 6600,
        "fifo": "/tmp/mpd.fifo",
        "hcjb_url": "https://streamingecuador.net:8287/hcjb",
        "favorite_artist": "Mägo de Oz",
        "library_path": "biblioteca",
    },
    "ui": {
        "bars_seconds": 60,
        "info_seconds_per_page": 4,
        "sleep_bars": 0.04,
        "sleep_info": 0.30,
        "sleep_mpd_scroll": 0.08,
        "ttl_mpd": 2.0,
        "ttl_cpu": 1.0,
        "check_mpd_interval": 5.0,
        "ssd_mount_path": "/mnt/ssd-old",
    },
    "audio": {
        "sounds_dir": str(SOUNDS_DIR),
        "tts_lang": "es",
        "mpg123": "mpg123",
    },
    "cava": {
        "config": "/home/plex/.config/cava/config",
        "num_bars": 12,
        "ascii_max_range": 62,
    },
    "menu": {
        "options": ["Radio HCJB", "Favoritos", "Aleatorio todo", "Volumen"],
    },
}


def deep_merge(base, override):
    for k, v in override.items():
        if k in base and isinstance(base[k], dict) and isinstance(v, dict):
            deep_merge(base[k], v)
        else:
            base[k] = v


def load_config():
    config = json.loads(json.dumps(DEFAULT_CONFIG))
    if yaml and CONFIG_FILE.exists():
        with open(CONFIG_FILE, encoding="utf-8") as f:
            user = yaml.safe_load(f) or {}
        deep_merge(config, user)
    return config


def log(msg):
    print(f"[{time.strftime('%H:%M:%S')}] {msg}", flush=True)


# ---------------------------------------------------------------------------
# Pantalla OLED (SSD1306)
# ---------------------------------------------------------------------------
class OLEDDisplay:
    NUM_PAGES = 6

    def __init__(self, cfg):
        self.cfg = cfg["oled"]
        self.cava_cfg = cfg["cava"]
        self.ui = cfg["ui"]
        self.width = self.cfg["width"]
        self.height = self.cfg["height"]
        self._image = None
        self._draw = None
        self._oled = None
        self._last_frame_bytes = None
        self._override_until = 0.0
        self._fonts = {}
        self._mpd_scroll = {
            "x": 0, "text": "", "width": 0, "last": 0.0,
            "done": False, "done_time": 0.0,
        }
        self._init_hardware()

    def _init_hardware(self):
        if adafruit_ssd1306 is None or board is None or busio is None or Image is None:
            log("WARN: librerías OLED no disponibles (modo sin pantalla)")
            return
        try:
            i2c = busio.I2C(board.SCL, board.SDA)
            self._oled = adafruit_ssd1306.SSD1306_I2C(
                self.width, self.height, i2c, addr=self.cfg["i2c_address"]
            )
            self._image = Image.new("1", (self.width, self.height))
            self._draw = ImageDraw.Draw(self._image)
            self._load_fonts()
            self._oled.fill(0)
            self._oled.show()
            log("OLED SSD1306 inicializado en 0x{:02X}".format(self.cfg["i2c_address"]))
        except Exception as e:
            log(f"ERROR inicializando OLED: {e}")
            self._oled = None

    def _load_fonts(self):
        paths = {
            "normal": "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
            "bold": "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        }
        sizes = {"normal": 11, "bold": 12, "media": 15, "grande": 24, "ip": 16}
        for style, path in paths.items():
            for size_key, size in sizes.items():
                font_name = f"{style}_{size_key}"
                try:
                    self._fonts[font_name] = ImageFont.truetype(path, size)
                except OSError:
                    self._fonts[font_name] = ImageFont.load_default()

    def font(self, style="normal", size="normal"):
        return self._fonts.get(f"{style}_{size}", ImageFont.load_default())

    def has_active_override(self, now=None):
        if now is None:
            now = time.time()
        return now < self._override_until

    def _draw_icon(self, tipo, cx, cy, size=14):
        """Dibuja iconos vectoriales nítidos (sin depender de glifos Unicode)."""
        d = self._draw
        half = size // 2
        if tipo == "play":
            d.polygon(
                [(cx - half + 2, cy - half), (cx - half + 2, cy + half), (cx + half, cy)],
                fill="white",
            )
        elif tipo == "pausa":
            w = max(3, size // 4)
            d.rectangle((cx - half + 1, cy - half, cx - half + 1 + w, cy + half), fill="white")
            d.rectangle((cx + half - 1 - w, cy - half, cx + half - 1, cy + half), fill="white")
        elif tipo == "siguiente":
            d.polygon([(cx - half, cy - half + 1), (cx - half, cy + half - 1), (cx, cy)], fill="white")
            d.polygon([(cx, cy - half + 1), (cx, cy + half - 1), (cx + half, cy)], fill="white")
        elif tipo == "anterior":
            d.polygon([(cx, cy - half + 1), (cx, cy + half - 1), (cx - half, cy)], fill="white")
            d.polygon([(cx + half, cy - half + 1), (cx + half, cy + half - 1), (cx, cy)], fill="white")
        elif tipo == "menu":
            for dy in (-4, 0, 4):
                d.rectangle((cx - half, cy + dy - 1, cx + half, cy + dy + 1), fill="white")
        elif tipo == "volumen":
            d.rectangle((cx - half, cy - 3, cx - 2, cy + 3), fill="white")
            d.polygon([(cx - 2, cy - 3), (cx + 3, cy - half), (cx + 3, cy + half), (cx - 2, cy + 3)], fill="white")
            d.arc((cx + 1, cy - 5, cx + 8, cy + 5), start=-60, end=60, fill="white")
            d.arc((cx + 3, cy - 8, cx + 12, cy + 8), start=-60, end=60, fill="white")
        elif tipo == "cargando":
            d.arc((cx - half, cy - half, cx + half, cy + half), start=30, end=310, fill="white")
            d.polygon([(cx + half - 3, cy - 3), (cx + half + 1, cy - 1), (cx + half - 1, cy + 2)], fill="white")
        elif tipo == "opcion":
            d.polygon([(cx, cy - half), (cx + half, cy), (cx, cy + half), (cx - half, cy)], fill="white")
        elif tipo == "stop":
            d.rectangle((cx - half + 2, cy - half + 2, cx + half - 2, cy + half - 2), fill="white")

    def show_override(self, tipo, texto, duracion=3.0, persistente=False):
        """Muestra una pantalla de interrupción temporal o persistente."""
        self._override_until = float("inf") if persistente else (time.time() + duracion)
        if self._oled is None or self._draw is None:
            return
        self._draw.rectangle((0, 0, self.width - 1, self.height - 1), fill=0)

        self._draw_icon(tipo, self.width // 2, 18, size=16)

        fuente = self.font("bold", "media")
        if self._draw.textlength(texto, font=fuente) > self.width - 8:
            fuente = self.font("bold", "bold")
        if self._draw.textlength(texto, font=fuente) > self.width - 8:
            fuente = self.font("normal", "normal")
        texto_fit = self._truncar(texto, fuente, self.width - 6)

        ancho_t = self._draw.textlength(texto_fit, font=fuente)
        x_t = max(0, (self.width - ancho_t) // 2)
        self._draw.text((x_t, 36), texto_fit, font=fuente, fill="white")
        self.flush()

    def clear_override(self):
        """Limpia cualquier override y vuelve al ciclo normal."""
        self._override_until = 0.0

    def flush(self, force=False):
        if self._oled is None or self._image is None:
            return
        frame_bytes = self._image.tobytes()
        if not force and frame_bytes == self._last_frame_bytes:
            return
        try:
            self._oled.image(self._image)
            self._oled.show()
            self._last_frame_bytes = frame_bytes
        except OSError:
            pass  # glitch puntual de I2C

    def _encabezado(self, titulo):
        self._draw.text((0, 0), titulo, font=self.font("bold", "bold"), fill="white")
        self._draw.line((0, 14, self.width - 1, 14), fill="white")

    def _truncar(self, texto, font, max_width):
        if self._draw.textlength(texto, font=font) <= max_width:
            return texto
        recortado = texto
        while recortado and self._draw.textlength(recortado + "...", font=font) > max_width:
            recortado = recortado[:-1]
        return (recortado + "...") if recortado else ""

    def _barra(self, x, y, ancho, alto, porcentaje):
        porcentaje = max(0.0, min(100.0, porcentaje))
        self._draw.rectangle((x, y, x + ancho, y + alto), outline="white")
        relleno = int((ancho - 2) * porcentaje / 100.0)
        if relleno > 0:
            self._draw.rectangle(
                (x + 1, y + 1, x + 1 + relleno, y + alto - 1), fill="white"
            )

    def pagina_reloj(self):
        ahora = time.localtime()
        self._encabezado(time.strftime("%d/%m/%Y", ahora))
        hora = time.strftime("%H:%M:%S", ahora)
        fuente = self.font("bold", "grande")
        if self._draw.textlength(hora, font=fuente) > self.width - 4:
            fuente = self.font("bold", "ip")
        x_hora = max(0, (self.width - self._draw.textlength(hora, font=fuente)) // 2)
        self._draw.text((x_hora, 24), hora, font=fuente, fill="white")

    def pagina_red(self, obtener_ip, obtener_tipo_red):
        self._encabezado(obtener_tipo_red())
        ip = obtener_ip()
        fuente = self.font("bold", "ip")
        if self._draw.textlength(ip, font=fuente) > self.width - 6:
            fuente = self.font("bold", "bold")
        x_ip = max(0, (self.width - self._draw.textlength(ip, font=fuente)) // 2)
        self._draw.text((x_ip, 28), ip, font=fuente, fill="white")

    def pagina_sistema(self):
        self._encabezado("SISTEMA")
        cpu = psutil.cpu_percent() if psutil else 0.0
        ram = psutil.virtual_memory().percent if psutil else 0.0
        disco = psutil.disk_usage("/").percent if psutil else 0.0
        temp = 0.0
        try:
            with open("/sys/class/thermal/thermal_zone0/temp", encoding="utf-8") as f:
                temp = int(f.read().strip()) / 1000.0
        except (OSError, ValueError):
            pass
        self._draw.text((0, 17), f"CPU {cpu:4.0f}%", font=self.font("normal", "normal"), fill="white")
        self._barra(62, 20, 64, 8, cpu)
        self._draw.text((0, 29), f"RAM {ram:4.0f}%", font=self.font("normal", "normal"), fill="white")
        self._barra(62, 32, 64, 8, ram)
        self._draw.text((0, 41), f"SD  {disco:4.0f}%", font=self.font("normal", "normal"), fill="white")
        self._barra(62, 44, 64, 8, disco)
        self._draw.text((0, 52), f"Temp {temp:.1f} C", font=self.font("normal", "normal"), fill="white")

    def pagina_uptime(self):
        self._encabezado("UPTIME")
        try:
            with open("/proc/uptime", encoding="utf-8") as f:
                segundos = float(f.read().split()[0])
            dias = int(segundos // 86400)
            horas = int((segundos % 86400) // 3600)
            minutos = int((segundos % 3600) // 60)
            texto = f"{dias}d {horas}h {minutos}m" if dias > 0 else f"{horas}h {minutos}m"
        except Exception:
            texto = "N/D"
        fuente = self.font("bold", "grande")
        if self._draw.textlength(texto, font=fuente) > self.width - 6:
            fuente = self.font("bold", "ip")
        if self._draw.textlength(texto, font=fuente) > self.width - 6:
            fuente = self.font("bold", "bold")
        x = max(0, (self.width - self._draw.textlength(texto, font=fuente)) // 2)
        self._draw.text((x, 26), texto, font=fuente, fill="white")

    def pagina_discos(self):
        self._encabezado("DISCOS")
        uso_sd = psutil.disk_usage("/").percent if psutil else 0.0
        ssd_path = self.ui.get("ssd_mount_path", "/mnt/ssd-old")
        ssd_montado = bool(psutil) and os.path.ismount(ssd_path)
        uso_ssd = 0.0
        if ssd_montado:
            try:
                uso_ssd = psutil.disk_usage(ssd_path).percent
            except OSError:
                ssd_montado = False

        self._draw.text((0, 18), f"SD : {uso_sd:4.0f}%", font=self.font("normal", "normal"), fill="white")
        self._barra(62, 21, 64, 8, uso_sd)
        if ssd_montado:
            self._draw.text((0, 34), f"SSD: {uso_ssd:4.0f}%", font=self.font("normal", "normal"), fill="white")
            self._barra(62, 37, 64, 8, uso_ssd)
        else:
            self._draw.text((0, 34), "SSD: no montado", font=self.font("normal", "normal"), fill="white")

    def pagina_mpd(self, mpd):
        self._encabezado("MPD")
        titulo, artista, estado_icon, _ = mpd.obtener_estado()
        self._draw_icon(estado_icon, self.width - 8, 6, size=8)

        if not titulo and not artista:
            self._draw.text((0, 28), "MPD: sin cancion", font=self.font("normal", "normal"), fill="white")
            return

        artista = artista or "Desconocido"
        titulo = titulo or "Sin titulo"
        texto_artista = self._truncar(artista, self.font("normal", "normal"), self.width - 2)
        self._draw.text((0, 19), texto_artista, font=self.font("normal", "normal"), fill="white")
        self._draw.line((0, 32, self.width - 1, 32), fill="white")

        fuente_titulo = self.font("normal", "media")
        text_width = self._draw.textlength(titulo, font=fuente_titulo)
        now = time.time()
        scroll = self._mpd_scroll
        if titulo != scroll["text"]:
            scroll["text"] = titulo
            scroll["width"] = text_width
            scroll["x"] = 0
            scroll["last"] = now
            scroll["done"] = False
            scroll["done_time"] = 0.0

        if text_width > self.width - 2:
            if not scroll["done"] and (now - scroll["last"]) >= self.ui["sleep_mpd_scroll"]:
                scroll["x"] -= 3
                scroll["last"] = now
            if not scroll["done"] and (scroll["x"] + scroll["width"]) <= (self.width - 4):
                scroll["done"] = True
                scroll["done_time"] = now
            if scroll["done"] and (now - scroll["done_time"]) >= 1.0:
                scroll["x"] = 0
                scroll["done"] = False
                scroll["done_time"] = 0.0
                scroll["last"] = now

        self._draw.text((scroll["x"], 37), titulo, font=fuente_titulo, fill="white")

    def draw_bars(self, bars):
        if self._oled is None or self._draw is None:
            return
        self._draw.rectangle((0, 0, self.width - 1, self.height - 1), fill=0)
        num_bars = len(bars) or 1
        gap = 2
        bar_width = max(2, (self.width - 10 - (num_bars - 1) * gap) // num_bars)
        total_w = num_bars * bar_width + (num_bars - 1) * gap
        x_start = max(0, (self.width - total_w) // 2)
        max_h = self.height
        ascii_max = max(1, self.cava_cfg.get("ascii_max_range", 62))
        for i, val in enumerate(bars):
            x = x_start + i * (bar_width + gap)
            h = int(round(val * max_h / ascii_max))
            h = max(0, min(max_h, h))
            if h > 0:
                self._draw.rectangle((x, self.height - h, x + bar_width - 1, self.height - 1), fill=255)
        self.flush()

    def draw_info_page(self, pagina_idx, obtener_ip, obtener_tipo_red, mpd):
        if self._oled is None or self._draw is None:
            return
        self._draw.rectangle((0, 0, self.width - 1, self.height - 1), fill=0)
        paginas = [
            self.pagina_reloj,
            lambda: self.pagina_red(obtener_ip, obtener_tipo_red),
            self.pagina_sistema,
            self.pagina_uptime,
            self.pagina_discos,
            lambda: self.pagina_mpd(mpd),
        ]
        paginas[pagina_idx % len(paginas)]()
        self.flush()

    def apagar(self):
        if self._oled is not None:
            try:
                self._oled.fill(0)
                self._oled.show()
            except OSError:
                pass


# ---------------------------------------------------------------------------
# CAVA (visualizador de audio)
# ---------------------------------------------------------------------------
class CAVAManager:
    def __init__(self, cfg):
        self.cfg = cfg["cava"]
        self.proc = None
        self.thread = None
        self.running = False
        self.latest_bars = [0] * cfg["cava"]["num_bars"]
        self._lock = threading.Lock()

    def _reader(self, proc):
        try:
            for line in proc.stdout:
                if not self.running:
                    break
                line = line.strip()
                if not line:
                    continue
                try:
                    bars = [int(x) for x in line.replace(";", " ").split()]
                except ValueError:
                    continue
                if len(bars) == len(self.latest_bars):
                    with self._lock:
                        self.latest_bars = bars
        except Exception:
            pass

    def start(self):
        if self.running:
            return
        with self._lock:
            self.latest_bars = [0] * len(self.latest_bars)
        try:
            self.proc = subprocess.Popen(
                ["cava", "-p", self.cfg["config"]],
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                text=True,
                bufsize=1,
            )
            self.running = True
            self.thread = threading.Thread(target=self._reader, args=(self.proc,), daemon=True)
            self.thread.start()
        except Exception as e:
            log(f"ERROR iniciando CAVA: {e}")
            self.proc = None
            self.running = False

    def stop(self):
        if not self.running and self.proc is None:
            return
        self.running = False
        proc = self.proc
        self.proc = None
        if proc:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
            try:
                if proc.stdout:
                    proc.stdout.close()
            except OSError:
                pass
        if self.thread and self.thread.is_alive():
            self.thread.join(timeout=1.0)
        self.thread = None
        with self._lock:
            self.latest_bars = [0] * len(self.latest_bars)

    def snapshot(self):
        with self._lock:
            return list(self.latest_bars)

    def is_dead(self):
        return self.proc is not None and self.proc.poll() is not None


# ---------------------------------------------------------------------------
# MPD (cliente directo por socket TCP, sin subprocesos mpc)
# ---------------------------------------------------------------------------
class MPDController:
    def __init__(self, cfg):
        self.cfg = cfg["mpd"]
        self.host = self.cfg["host"]
        self.port = self.cfg["port"]
        self._lock = threading.Lock()
        self._cache = {"ts": 0.0, "val": ("", "", "stop", False)}
        self._cache_ttl = cfg["ui"]["ttl_mpd"]

    @staticmethod
    def _quote(val):
        escaped = str(val).replace("\\", "\\\\").replace('"', '\\"')
        return f'"{escaped}"'

    def _send_cmds(self, cmds):
        with self._lock:
            s = None
            f = None
            try:
                s = socket.create_connection((self.host, self.port), timeout=3.0)
                f = s.makefile("rw", encoding="utf-8", errors="replace", newline="\n")
                banner = f.readline()
                if not banner.startswith("OK"):
                    return None
                if len(cmds) > 1:
                    f.write("command_list_begin\n")
                    for cmd in cmds:
                        f.write(cmd + "\n")
                    f.write("command_list_end\n")
                else:
                    f.write(cmds[0] + "\n")
                f.flush()
                lines = []
                while True:
                    line = f.readline()
                    if not line:
                        break
                    line = line.rstrip("\r\n")
                    if line == "OK":
                        break
                    if line.startswith("ACK"):
                        log(f"MPD ACK ({cmds}): {line}")
                        break
                    lines.append(line)
                try:
                    f.write("close\n")
                    f.flush()
                except OSError:
                    pass
                return lines
            except Exception as e:
                log(f"MPD socket error ({cmds}): {e}")
                return None
            finally:
                if f is not None:
                    try:
                        f.close()
                    except OSError:
                        pass
                if s is not None:
                    try:
                        s.close()
                    except OSError:
                        pass

    @staticmethod
    def _parse_kv(lines):
        data = {}
        if not lines:
            return data
        for line in lines:
            if ": " in line:
                k, v = line.split(": ", 1)
                data[k] = v
        return data

    def _invalidate_cache(self):
        self._cache["ts"] = 0.0

    def toggle(self):
        status = self._parse_kv(self._send_cmds(["status"]))
        state = status.get("state", "stop")
        if state == "play":
            self._send_cmds(["pause 1"])
            playing = False
        elif state == "pause":
            self._send_cmds(["pause 0"])
            playing = True
        else:
            self._send_cmds(["play"])
            status2 = self._parse_kv(self._send_cmds(["status"]))
            playing = status2.get("state") == "play"
        self._invalidate_cache()
        return playing

    def pause(self):
        self._send_cmds(["pause 1"])
        self._invalidate_cache()

    def play(self):
        self._send_cmds(["play"])
        self._invalidate_cache()

    def next(self):
        self._send_cmds(["next"])
        self._invalidate_cache()

    def prev(self):
        self._send_cmds(["previous"])
        self._invalidate_cache()

    def volume_delta(self, delta):
        status = self._parse_kv(self._send_cmds(["status"]))
        raw_vol = status.get("volume")
        if raw_vol is None:
            return None
        try:
            cur = int(raw_vol)
        except ValueError:
            return None
        if cur < 0:
            return None
        new_vol = max(0, min(100, cur + delta))
        self._send_cmds([f"setvol {new_vol}"])
        return new_vol

    def clear_add(self, url):
        self._send_cmds(["clear", f"add {self._quote(url)}", "play"])
        self._invalidate_cache()

    def findadd_artist(self, artist):
        self._send_cmds(["clear", f"findadd artist {self._quote(artist)}", "random 1", "play"])
        self._invalidate_cache()

    def add_random_biblioteca(self):
        lib = self.cfg.get("library_path", "biblioteca")
        self._send_cmds(["clear", f"add {self._quote(lib)}", "random 1", "play"])
        self._invalidate_cache()

    def obtener_estado(self, force=False):
        """Devuelve (titulo, artista, icono, playing) con caché TTL."""
        now = time.time()
        if not force and (now - self._cache["ts"]) < self._cache_ttl:
            return self._cache["val"]

        lines = self._send_cmds(["status", "currentsong"])
        if lines is None:
            self._cache = {"ts": now, "val": ("", "", "stop", False)}
            return self._cache["val"]

        info = self._parse_kv(lines)
        state = info.get("state", "stop")
        if state == "play":
            icono, playing = "play", True
        elif state == "pause":
            icono, playing = "pausa", False
        else:
            self._cache = {"ts": now, "val": ("", "", "stop", False)}
            return self._cache["val"]

        artista = info.get("Artist", "").strip()
        titulo = info.get("Title", "").strip()
        nombre_stream = info.get("Name", "").strip()
        archivo = info.get("file", "").strip()

        if not artista and nombre_stream:
            artista = nombre_stream
        if not titulo and archivo:
            if archivo.startswith(("http://", "https://")):
                titulo = nombre_stream or archivo
            else:
                titulo = os.path.splitext(os.path.basename(archivo))[0]

        val = (titulo, artista, icono, playing)
        self._cache = {"ts": now, "val": val}
        return val

    def esta_reproduciendo(self, force=False):
        _, _, _, playing = self.obtener_estado(force=force)
        return playing


# ---------------------------------------------------------------------------
# Sonidos (TTS con mpg123 en cola secuencial sin solapamientos)
# ---------------------------------------------------------------------------
class SoundPlayer:
    def __init__(self, cfg, mpd):
        self.sounds_dir = Path(cfg["audio"]["sounds_dir"])
        self.mpg123 = cfg["audio"]["mpg123"]
        self.mpd = mpd
        self._queue = queue.Queue()
        self._stop_event = threading.Event()
        self._worker = threading.Thread(target=self._run, daemon=True)
        self._worker.start()

    def _existe(self, nombre):
        return (self.sounds_dir / f"{nombre}.mp3").exists()

    def _play_file(self, nombre):
        filepath = self.sounds_dir / f"{nombre}.mp3"
        if not filepath.exists():
            return
        try:
            subprocess.run([self.mpg123, "-q", str(filepath)], capture_output=True, timeout=15)
        except Exception as e:
            log(f"Audio error ({nombre}): {e}")

    def _run(self):
        paused_by_me = False
        while not self._stop_event.is_set():
            try:
                nombres, pausar_mpd = self._queue.get(timeout=0.5)
            except queue.Empty:
                if paused_by_me:
                    time.sleep(0.15)
                    self.mpd.play()
                    paused_by_me = False
                continue

            try:
                if pausar_mpd and not paused_by_me:
                    if self.mpd.esta_reproduciendo(force=True):
                        self.mpd.pause()
                        paused_by_me = True
                        time.sleep(0.25)

                for nombre in nombres:
                    if self._stop_event.is_set():
                        break
                    self._play_file(nombre)
            finally:
                self._queue.task_done()

            if paused_by_me and self._queue.empty() and not self._stop_event.is_set():
                time.sleep(0.15)
                self.mpd.play()
                paused_by_me = False

    def reproducir(self, *nombres, pausar_mpd=True, flush_pending=False):
        """Encola uno o más clips MP3 para reproducirse en orden sin bloquear."""
        validos = [n for n in nombres if self._existe(n)]
        if not validos:
            return
        if flush_pending:
            while True:
                try:
                    self._queue.get_nowait()
                    self._queue.task_done()
                except queue.Empty:
                    break
        self._queue.put((validos, pausar_mpd))

    def stop(self):
        self._stop_event.set()


# ---------------------------------------------------------------------------
# Botones GPIO
# ---------------------------------------------------------------------------
class GPIOController:
    def __init__(self, cfg, on_event):
        self.cfg = cfg["gpio"]
        self.on_event = on_event
        self.available = GPIO is not None
        self._press_black = None
        self._press_white = None
        self._last_black = 0.0
        self._last_white = 0.0
        self._prev_black = False
        self._prev_white = False
        self._ignore_release_black = False
        self._ignore_release_white = False

    def setup(self):
        if not self.available:
            log("WARN: RPi.GPIO no disponible (modo sin botones)")
            return
        GPIO.setwarnings(False)
        GPIO.setmode(GPIO.BCM)
        GPIO.setup(self.cfg["btn_black"], GPIO.IN, pull_up_down=GPIO.PUD_UP)
        GPIO.setup(self.cfg["btn_white"], GPIO.IN, pull_up_down=GPIO.PUD_UP)
        log("GPIO 17 (negro) y 27 (blanco) configurados con pull-up")

    def cleanup(self):
        if self.available:
            GPIO.cleanup()

    def poll(self):
        if not self.available:
            return
        now = time.time()
        black_pressed = not GPIO.input(self.cfg["btn_black"])
        white_pressed = not GPIO.input(self.cfg["btn_white"])

        # Flancos de bajada (presión)
        if black_pressed and not self._prev_black:
            if now - self._last_black >= self.cfg["debounce"]:
                self._press_black = now
                self._last_black = now
                self._ignore_release_black = False
        if white_pressed and not self._prev_white:
            if now - self._last_white >= self.cfg["debounce"]:
                self._press_white = now
                self._last_white = now
                self._ignore_release_white = False

        # Detección de "ambos juntos" dentro de la ventana
        both = False
        if black_pressed and not self._prev_black and white_pressed and not self._ignore_release_white:
            if self._press_white is not None and (now - self._press_white) <= self.cfg["both_window"]:
                both = True
        elif white_pressed and not self._prev_white and black_pressed and not self._ignore_release_black:
            if self._press_black is not None and (now - self._press_black) <= self.cfg["both_window"]:
                both = True

        if both:
            self._press_black = None
            self._press_white = None
            self._ignore_release_black = True
            self._ignore_release_white = True
            self.on_event("BOTH")

        # Flancos de subida (suelta)
        if not black_pressed and self._prev_black:
            if self._ignore_release_black:
                self._ignore_release_black = False
            else:
                dur = now - self._press_black if self._press_black is not None else 0.0
                if self.cfg["min_press"] <= dur < self.cfg["long_press"]:
                    self.on_event("BLACK_SHORT")
            self._press_black = None

        if not white_pressed and self._prev_white:
            if self._ignore_release_white:
                self._ignore_release_white = False
            else:
                dur = now - self._press_white if self._press_white is not None else 0.0
                if dur >= self.cfg["long_press"]:
                    self.on_event("WHITE_LONG")
                elif dur >= self.cfg["min_press"]:
                    self.on_event("WHITE_SHORT")
            self._press_white = None

        self._prev_black = black_pressed
        self._prev_white = white_pressed


# ---------------------------------------------------------------------------
# Aplicación principal
# ---------------------------------------------------------------------------
class MultimediaApp:
    ESTADO_NORMAL = "normal"
    ESTADO_MENU = "menu"
    ESTADO_VOLUMEN = "volumen"

    def __init__(self, cfg):
        self.cfg = cfg
        self.ui = cfg["ui"]
        self.poll_interval = cfg["gpio"].get("poll_interval", 0.05)
        self.estado = self.ESTADO_NORMAL
        self.menu_opcion = 0
        self.menu_options = cfg["menu"]["options"]
        self.pagina_actual = 0
        self.inicio_fase = time.time()
        self.fase_barras = False
        self.ultimo_cambio_pagina = self.inicio_fase
        self.ultimo_check_mpd = 0.0
        self.ultimo_render = 0.0
        self.musica_sonando = False
        self._running = True

        self.oled = OLEDDisplay(cfg)
        self.cava = CAVAManager(cfg)
        self.mpd = MPDController(cfg)
        self.sound = SoundPlayer(cfg, self.mpd)
        self.gpio = GPIOController(cfg, self._on_gpio_event)

    def _handle_signal(self, signum, _frame):
        log(f"Señal {signum} recibida, cerrando...")
        self._running = False

    def _obtener_ip_local(self):
        s = None
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.connect(("8.8.8.8", 80))
            return s.getsockname()[0]
        except OSError:
            return "Sin red"
        finally:
            if s is not None:
                try:
                    s.close()
                except OSError:
                    pass

    def _obtener_tipo_red_local(self):
        try:
            with open("/proc/net/route", encoding="utf-8") as f:
                for linea in f:
                    partes = linea.strip().split()
                    if len(partes) >= 3 and partes[1] == "00000000":
                        return partes[0]
        except OSError:
            pass
        return "desconocida"

    # --- Eventos GPIO ---
    def _on_gpio_event(self, evento):
        log(f"GPIO evento: {evento} (estado={self.estado})")
        if evento == "BOTH":
            if self.estado in (self.ESTADO_MENU, self.ESTADO_VOLUMEN):
                self._salir_menu()
            else:
                self._entrar_menu()
        elif evento == "BLACK_SHORT":
            if self.estado == self.ESTADO_VOLUMEN:
                self._subir_volumen()
            elif self.estado == self.ESTADO_MENU:
                self._confirmar_opcion()
            else:
                self._toggle_play_pause()
        elif evento == "WHITE_SHORT":
            if self.estado == self.ESTADO_VOLUMEN:
                self._bajar_volumen()
            elif self.estado == self.ESTADO_MENU:
                self._siguiente_opcion()
            else:
                self._siguiente()
        elif evento == "WHITE_LONG":
            if self.estado == self.ESTADO_MENU:
                self._anterior_opcion()
            elif self.estado == self.ESTADO_NORMAL:
                self._anterior()

    # --- Acciones MPD / menú ---
    def _toggle_play_pause(self):
        playing = self.mpd.toggle()
        if playing:
            self.sound.reproducir("play", flush_pending=True)
            self.oled.show_override("play", "PLAY")
        else:
            self.sound.reproducir("pausa", flush_pending=True)
            self.oled.show_override("pausa", "PAUSA")

    def _siguiente(self):
        self.mpd.next()
        self.sound.reproducir("siguiente", flush_pending=True)
        self.oled.show_override("siguiente", "SIGUIENTE")

    def _anterior(self):
        self.mpd.prev()
        self.sound.reproducir("anterior", flush_pending=True)
        self.oled.show_override("anterior", "ANTERIOR")

    def _ajustar_volumen(self, delta):
        vol = self.mpd.volume_delta(delta)
        if vol is None:
            self.oled.show_override("volumen", "VOLUMEN N/D", persistente=True)
            return
        vol_tts = int(round(vol / 5.0) * 5)
        self.sound.reproducir(f"vol_{vol_tts}", flush_pending=True)
        self.oled.show_override("volumen", f"VOLUMEN {vol}%", persistente=True)

    def _subir_volumen(self):
        self._ajustar_volumen(+5)

    def _bajar_volumen(self):
        self._ajustar_volumen(-5)

    def _entrar_menu(self):
        self.estado = self.ESTADO_MENU
        self.menu_opcion = 0
        log("Entrando en menú")
        self.oled.show_override("menu", self.menu_options[0], persistente=True)
        self.sound.reproducir("menu", "opcion_1", flush_pending=True)

    def _salir_menu(self):
        self.estado = self.ESTADO_NORMAL
        log("Saliendo del menú/volumen")
        self.oled.clear_override()
        self.sound.reproducir("saliendo", flush_pending=True)

    def _siguiente_opcion(self):
        self.menu_opcion = (self.menu_opcion + 1) % len(self.menu_options)
        nombre = self.menu_options[self.menu_opcion]
        log(f"Siguiente opción: {nombre}")
        self.oled.show_override("opcion", nombre, persistente=True)
        self.sound.reproducir(f"opcion_{self.menu_opcion + 1}", flush_pending=True)

    def _anterior_opcion(self):
        self.menu_opcion = (self.menu_opcion - 1) % len(self.menu_options)
        nombre = self.menu_options[self.menu_opcion]
        log(f"Opción anterior: {nombre}")
        self.oled.show_override("opcion", nombre, persistente=True)
        self.sound.reproducir(f"opcion_{self.menu_opcion + 1}", flush_pending=True)

    def _confirmar_opcion(self):
        opcion = self.menu_options[self.menu_opcion]
        log(f"Confirmando: {opcion}")
        if opcion == "Radio HCJB":
            self.sound.reproducir("cargando_radio", flush_pending=True)
            self.oled.show_override("cargando", "RADIO HCJB")
            self.mpd.clear_add(self.cfg["mpd"]["hcjb_url"])
            self.estado = self.ESTADO_NORMAL
        elif opcion == "Favoritos":
            self.sound.reproducir("cargando_musica", flush_pending=True)
            self.oled.show_override("cargando", "FAVORITOS")
            self.mpd.findadd_artist(self.cfg["mpd"]["favorite_artist"])
            self.estado = self.ESTADO_NORMAL
        elif opcion == "Aleatorio todo":
            self.sound.reproducir("cargando_musica", flush_pending=True)
            self.oled.show_override("cargando", "ALEATORIO TODO")
            self.mpd.add_random_biblioteca()
            self.estado = self.ESTADO_NORMAL
        elif opcion == "Volumen":
            self.sound.reproducir("volumen_modo", flush_pending=True)
            self.oled.show_override("volumen", "MODO VOLUMEN", persistente=True)
            self.estado = self.ESTADO_VOLUMEN
            log("Entrando en modo volumen")

    # --- Ciclo principal de OLED ---
    def _reset_scroll_mpd(self):
        self.oled._mpd_scroll = {
            "x": 0, "text": "", "width": 0, "last": 0.0,
            "done": False, "done_time": 0.0,
        }

    def _renderizar(self, ahora):
        if self.oled.has_active_override(ahora):
            return

        if self.fase_barras and self.musica_sonando:
            intervalo = self.ui["sleep_bars"]
        elif self.pagina_actual == 5 and self.oled._mpd_scroll["width"] > self.oled.width - 2:
            intervalo = self.ui["sleep_mpd_scroll"]
        else:
            intervalo = self.ui["sleep_info"]

        if (ahora - self.ultimo_render) < intervalo:
            return
        self.ultimo_render = ahora

        if self.fase_barras and self.musica_sonando:
            self.oled.draw_bars(self.cava.snapshot())
        else:
            self.oled.draw_info_page(
                self.pagina_actual,
                self._obtener_ip_local,
                self._obtener_tipo_red_local,
                self.mpd,
            )

    def _tick(self, ahora):
        if (ahora - self.ultimo_check_mpd) >= self.ui["check_mpd_interval"]:
            nuevo = self.mpd.esta_reproduciendo()
            if nuevo != self.musica_sonando:
                self.musica_sonando = nuevo
                self.inicio_fase = ahora
                self.pagina_actual = 0
                self.ultimo_cambio_pagina = ahora
                self._reset_scroll_mpd()
                if nuevo:
                    self.fase_barras = True
                    self.cava.start()
                else:
                    self.fase_barras = False
                    self.cava.stop()
            self.ultimo_check_mpd = ahora

        if self.fase_barras and self.musica_sonando:
            if self.cava.is_dead():
                self.cava.stop()
                self.cava.start()
            if (ahora - self.inicio_fase) >= self.ui["bars_seconds"]:
                self.fase_barras = False
                self.inicio_fase = ahora
                self.pagina_actual = 0
                self.ultimo_cambio_pagina = ahora
                self._reset_scroll_mpd()
                self.cava.stop()
        else:
            duracion_info = self.ui["info_seconds_per_page"] * OLEDDisplay.NUM_PAGES
            if self.musica_sonando and (ahora - self.inicio_fase) >= duracion_info:
                self.fase_barras = True
                self.inicio_fase = ahora
                self.cava.start()
            elif (ahora - self.ultimo_cambio_pagina) >= self.ui["info_seconds_per_page"]:
                self.pagina_actual = (self.pagina_actual + 1) % OLEDDisplay.NUM_PAGES
                self.ultimo_cambio_pagina = ahora
                if self.pagina_actual == 5:
                    self._reset_scroll_mpd()

        self._renderizar(ahora)

    def ejecutar(self):
        signal.signal(signal.SIGTERM, self._handle_signal)
        signal.signal(signal.SIGINT, self._handle_signal)
        self.gpio.setup()
        if psutil:
            psutil.cpu_percent()  # baseline
        log("Multimedia unificado iniciado.")
        try:
            while self._running:
                ahora = time.time()
                self.gpio.poll()
                self._tick(ahora)
                restante = self.poll_interval - (time.time() - ahora)
                if restante > 0:
                    time.sleep(restante)
        finally:
            self.sound.stop()
            self.cava.stop()
            self.oled.apagar()
            self.gpio.cleanup()
            log("Multimedia unificado detenido.")


def main():
    cfg = load_config()
    app = MultimediaApp(cfg)
    app.ejecutar()


if __name__ == "__main__":
    main()