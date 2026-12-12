#!/usr/bin/env python3
"""
Genera los archivos de sonido MP3 (TTS en español) para el proyecto multimedia.

Requisitos en la Pi:
    pip3 install gTTS --break-system-packages
    sudo apt install mpg123

Ejecución:
    python3 /home/plex/Documentos/multimedia/gen_sounds.py
    python3 /home/plex/Documentos/multimedia/gen_sounds.py --force
"""

import sys
import time
from pathlib import Path

from gtts import gTTS

SOUNDS_DIR = Path(__file__).resolve().parent / "sounds"
SOUNDS_DIR.mkdir(parents=True, exist_ok=True)

LANG = "es"
FORCE = "--force" in sys.argv

messages = {
    "menu": "Menú",
    "opcion_1": "Opción 1: Radio HCJB",
    "opcion_2": "Opción 2: Favoritos",
    "opcion_3": "Opción 3: Aleatorio todo",
    "opcion_4": "Opción 4: Volumen",
    "opcion_5": "Opción 5: Detener",
    "cargando_radio": "Cargando radio HCJB",
    "cargando_musica": "Cargando música aleatoria",
    "volumen_modo": "Volumen. Rojo sube, blanco baja",
    "saliendo": "Saliendo del menú",
    "play": "Reproduciendo",
    "pausa": "Pausa",
    "stop": "Reproducción detenida",
    "siguiente": "Siguiente",
    "anterior": "Anterior",
}

for v in range(0, 101, 5):
    messages[f"vol_{v}"] = f"Volumen: {v}"

generados = 0
omitidos = 0

for name, text in messages.items():
    path = SOUNDS_DIR / f"{name}.mp3"
    if path.exists() and not FORCE:
        omitidos += 1
        continue
    try:
        tts = gTTS(text, lang=LANG)
        tts.save(str(path))
        generados += 1
        print(f"Generado: {path.name} -> {text}")
        time.sleep(0.2)
    except Exception as e:
        print(f"ERROR generando {path.name}: {e}")

print(f"\nListo en {SOUNDS_DIR} (generados: {generados}, omitidos: {omitidos}, total: {len(messages)})")
