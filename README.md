# Proyecto Multimedia Unificado — Raspberry Pi 3B

Un único proceso Python controla **pantalla OLED SSD1306 + botones GPIO + MPD**,
reemplazando los dos proyectos separados anteriores (`oled_unified.py` y
`mpd-buttons.py`) y sus dos servicios systemd.

## Arquitectura

```
┌─────────────────────────────────────────────────────────────┐
│  multimedia.service  (un solo proceso systemd)              │
│                                                             │
│  ┌─────────────┐  ┌─────────────┐  ┌──────────────────┐   │
│  │  GPIO       │  │  MPD        │  │  OLED (SSD1306)  │   │
│  │  17 negro   │  │  socket     │  │  barras CAVA +   │   │
│  │  27 blanco  │  │  + mpc      │  │  páginas info    │   │
│  └──────┬──────┘  └──────┬──────┘  └─────────┬────────┘   │
│         │                │                   │              │
│         └────────────────┼───────────────────┘              │
│                          ▼                                   │
│                  Bucle principal (poll 50 ms)               │
│  - GPIO polling + debounce                                   │
│  - MPD estado (caché 2 s)                                    │
│  - CAVA start/stop on-demand                                 │
│  - Renderizado OLED con dirty flag                           │
│  - Sonidos TTS en hilo separado                              │
└─────────────────────────────────────────────────────────────┘
```

### Mejoras respecto a la versión separada
| Aspecto | Antes (2 proyectos) | Ahora (unificado) |
|---------|---------------------|-------------------|
| Procesos Python | 2 (`oled_unified.py` + `mpd-buttons.py`) | 1 (`main.py`) |
| RAM aproximada | ~40-60 MB (2 intérpretes) | ~20-30 MB (1 intérprete) |
| Comunicación | archivo `/tmp/oled_override.json` | memoria directa (clases compartidas) |
| Servicios systemd | `oled-unified.service` + `mpd-buttons.service` | `multimedia.service` |
| Configuración | dispersa en 2 scripts | `config.yaml` centralizada |
| Bucle principal | 2 bucles independientes | 1 bucle con polling adaptativo |

## Hardware

| Componente | Detalle |
|------------|---------|
| Pantalla | OLED SSD1306, I2C, 128×64 px, dirección `0x3C` |
| Bus | I2C1 — GPIO 2 (SDA) / GPIO 3 (SCL) |
| Botón negro | GPIO 17 (pin 11) + GND (pin 9) |
| Botón blanco | GPIO 27 (pin 13) + GND (pin 20) |
| Botón chasis | GPIO 3 — **deshabilitado** (conflicto con I2C) |
| Audio | ALSA bcm2835 Headphones (hw:0,0) + MPD FIFO `/tmp/mpd.fifo` |

## Mapa de botones

| Contexto | Negro corto | Blanco corto | Blanco largo | Ambos juntos (≤200 ms) |
|----------|-------------|--------------|--------------|------------------------|
| Fuera de menú | play/pause toggle | siguiente | anterior | **entrar menú** |
| En menú | confirmar opción | siguiente opción | anterior opción | **salir menú** |
| Modo volumen | volumen +5 | volumen -5 | — | **salir modo vol** |

**Menú (al entrar con ambos juntos):**
1. Radio HCJB (`https://streamingecuador.net:8287/hcjb`)
2. Favoritos (`FAVORITE_ARTIST` en `config.yaml`)
3. Aleatorio todo (`add "biblioteca"`)
4. Volumen (entra en modo volumen)

## Archivos del proyecto

| Ruta | Descripción |
|------|-------------|
| `config.yaml` | Configuración centralizada (GPIO, OLED, MPD, UI, audio, CAVA, menú) |
| `main.py` | Código fuente del proyecto unificado |
| `gen_sounds.py` | Generador de sonidos MP3 con gTTS (español) |
| `sounds/` | Destino de los MP3 generados (vacío, generar con `gen_sounds.py`) |
| `services/multimedia.service` | Unit de systemd para instalar en `/etc/systemd/system/` |

## Dependencias en la Pi

```bash
# Sistema
sudo apt install -y cava i2c-tools python3-pip python3-pil python3-psutil mpg123

# Python (pip)
pip3 install adafruit-blinka adafruit-circuitpython-ssd1306 pillow pyyaml --break-system-packages
pip3 install gTTS --break-system-packages   # solo si se van a regenerar sonidos

# Verificar I2C
i2cdetect -y 1   # debe mostrar 0x3C
```

## Configuración MPD (FIFO output para CAVA)

En `/home/plex/.config/mpd/mpd.conf`:

```ini
audio_output {
    type           "fifo"
    name           "Visualizer FIFO"
    path           "/tmp/mpd.fifo"
    format         "44100:16:2"
    buffer_time    "50000"
    period_time    "12500"
}
```

> **Sincronización visualizador/audio:** el `buffer_time`/`period_time` del FIFO
> deben coincidir con los del output ALSA (50 ms / 12.5 ms). Si el FIFO tiene un
> buffer mayor, las barras se desfasan respecto al sonido. Además se recomienda
> `audio_buffer_size "2048"` y `buffer_before_play "2%"` en el `mpd.conf` global.


## Configuración CAVA

En `/home/plex/.config/cava/config`:

```ini
[general]
bars = 12
framerate = 30
lower_cutoff_freq = 60
higher_cutoff_freq = 12000

[input]
method = fifo
source = /tmp/mpd.fifo
sample_rate = 44100
sample_bits = 16
channels = 2

[output]
method = raw
channels = mono
mono_option = average
raw_target = /dev/stdout
data_format = ascii
ascii_max_range = 62

[smoothing]
noise_reduction = 15
monstercat = 0
waves = 0

[eq]
```

## Instalación como servicio

Desde la Raspberry Pi:

```bash
# 1. Copiar el unit de systemd
sudo cp /home/plex/Documentos/multimedia/services/multimedia.service /etc/systemd/system/

# 2. Recargar systemd y activar
sudo systemctl daemon-reload
sudo systemctl enable --now multimedia.service

# 3. Ver estado y logs
systemctl status multimedia.service
journalctl -u multimedia.service -f
```

## Generar sonidos TTS

```bash
python3 /home/plex/Documentos/multimedia/gen_sounds.py
```

Esto crea en `sounds/`: `menu.mp3`, `opcion_1`…`opcion_4.mp3`, `cargando_radio.mp3`,
`cargando_musica.mp3`, `volumen_modo.mp3`, `saliendo.mp3`, `play.mp3`, `pausa.mp3`,
`siguiente.mp3`, `anterior.mp3` y `vol_0.mp3`…`vol_100.mp3`.

## Uso manual (sin servicio)

```bash
python3 /home/plex/Documentos/multimedia/main.py
```

## Optimizaciones implementadas

- **Un solo proceso Python**: menos RAM y menos cambios de contexto que dos servicios separados.
- **Comunicación en memoria**: GPIO, MPD y OLED comparten objetos directamente; no hay archivo intermedio `/tmp/oled_override.json`.
- **Dirty flag en OLED**: `flush()` solo envía por I2C si el frame cambió respecto al anterior.
- **CAVA on-demand**: solo se inicia cuando MPD está reproduciendo (~0 % CPU sin música).
- **Sin ecualización**: las barras reflejan el espectro real de la música (sin compensación artificial).
- **Caché TTL**: estado de MPD (2 s) y CPU (1 s) se consultan con caché, no en cada frame.
- **Polling adaptativo**: 50 ms en modo barras (20 fps), 300 ms en modo info.
- **Audio no bloqueante**: los MP3 de TTS se reproducen en hilo daemon; MPD se pausa brevemente mientras suenan y se reanuda al terminar.
- **Manejo robusto de I2C**: errores `OSError` se capturan sin caer el servicio.

## Conflicto GPIO 3 (chasis vs I2C)

El botón integrado del chasis NComputing (GPIO 3 / pin 5) está **deshabilitado** porque GPIO 3 es SCL del bus I2C1, necesario por la OLED. Se optó por mantener la pantalla funcionando y usar solo los dos botones externos (GPIO 17 y 27).

## Regla de oro

No modificar nada dentro de `/home/plex/plex/`. Este proyecto vive en `/home/plex/Documentos/multimedia/`.
