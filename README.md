# Proyecto Multimedia Unificado — Raspberry Pi 3B

Un único proceso en **C11** controla **pantalla OLED SSD1306 + botones GPIO + MPD**
y el visualizador **CAVA**, sustituyendo los dos proyectos Python separados
anteriores (`oled_unified.py` y `mpd-buttons.py`) y sus dos servicios systemd.

Consumo real en producción (medido en la Pi, 2026-12-02): **~4,3 MB de RSS** y
**~1,3 % de un núcleo** en reposo (los ~2,5 MB extra frente a la versión sin caché
son la tabla de glifos FreeType). Con música suena además CAVA, que es un proceso
aparte (~23 % de un núcleo).

## Arquitectura

```
┌─────────────────────────────────────────────────────────────┐
│  multimedia.service  (un solo proceso systemd)              │
│                                                             │
│  ┌─────────────┐  ┌─────────────┐  ┌──────────────────┐    │
│  │  GPIO       │  │  MPD        │  │  OLED (SSD1306)  │    │
│  │  17 negro   │  │  socket     │  │  barras CAVA +   │    │
│  │  27 blanco  │  │  + mpc      │  │  páginas info    │    │
│  └──────┬──────┘  └──────┬──────┘  └─────────┬────────┘    │
│         │                │                   │             │
│         └────────────────┼───────────────────┘             │
│                          ▼                                 │
│              Bucle principal (poll 50 ms)                  │
│  - GPIO por ioctl GPIO_V2_GET_LINE_VALUES (uAPI v1)        │
│  - Estado MPD (caché 5 s, bajo demanda)                    │
│  - CAVA start/stop on-demand + auto-restart                │
│  - Renderizado OLED con dirty flag (memcmp)                │
│  - Hilo aparte para sonidos TTS (mpg123)                   │
└─────────────────────────────────────────────────────────────┘
```

### Por qué C y no Python

| Aspecto | Versión Python | Versión C |
|---------|----------------|-----------|
| RAM | ~20-30 MB | **~4,3 MB** |
| Dependencias | `adafruit-blinka`, `pillow`, `pyyaml`, `psutil`… | `libfreetype` |
| Arranque | intérprete + imports | inmediato |
| Fallos de librería | excepción Python | `WARN` y sigue |

## Características

- **Un solo proceso**: GPIO, MPD, OLED y audio comparten estado en memoria, sin
  ficheros intermedios ni IPC.
- **Dirty flag en pantalla**: `oled_flush()` compara el framebuffer con el último
  enviado (`memcmp`) y solo habla por I2C si cambió algo.
- **Caché de glifos FreeType**: cada carácter se rasteriza **una sola vez** y se
  reutiliza (tabla hash con *open addressing*). Esto también hace que
  `oled_truncate()` no vuelva a rasterizar cada prefijo candidato.
- **CAVA on-demand**: solo arranca cuando MPD reproduce y se mantiene vivo durante
  las páginas de información (sigue drenando el FIFO; ver §CAVA y el FIFO). Sin
  música, ~0 % de CPU; con música, ~23 % (el propio CAVA). Se reinicia solo si
  muere.
- **Configuración centralizada** en `config.yaml` (GPIO, UI, MPD, CAVA, menú).
- **Arranque tolerante a fallos**: si falta I2C, GPIO, `mpg123`, `cava`, la fuente
  o el FIFO, se registra un `WARN` y el resto sigue funcionando.
- **Hardening de compilación**: PIE, `-fstack-protector-strong`,
  `-D_FORTIFY_SOURCE=2`, `RELRO` + `BIND_NOW`.

## Hardware

| Componente | Detalle |
|------------|---------|
| Pantalla | OLED SSD1306, I2C, 128×64 px, dirección `0x3C` |
| Bus | I2C1 — GPIO 2 (SDA) / GPIO 3 (SCL) |
| Botón negro | GPIO 17 (pin 11) + GND (pin 9) |
| Botón blanco | GPIO 27 (pin 13) + GND (pin 20) |
| Botón chasis | GPIO 3 — **deshabilitado** (conflicto con I2C) |
| Audio | ALSA bcm2835 Headphones (hw:0,0) + FIFO `/tmp/mpd.fifo` |

Los dos botones necesitan **pull-up** (interno o externo); se configuran con
`gpio=17=ip,pu` y `gpio=27=ip,pu` en `/boot/firmware/config.txt`.

## Mapa de botones

| Contexto | Negro corto | Blanco corto | Blanco largo | Ambos juntos (≤200 ms) |
|----------|-------------|--------------|--------------|------------------------|
| Fuera de menú | play/pause toggle | siguiente | anterior | **entrar menú** |
| En menú | confirmar opción | siguiente opción | anterior opción | **salir menú** |
| Modo volumen | volumen +5 | volumen −5 | — | **salir modo vol** |

**Menú (ambos juntos):**
1. Radio HCJB (`mpd.hcjb_url`)
2. Favoritos (`mpd.favorite_artist`)
3. Aleatorio todo (`add "biblioteca"` + `random 1`)
4. Volumen (entra en modo volumen)

## Pantalla

Ciclo continuo: **60 s de barras CAVA** a pantalla completa y después **6 páginas
de información**, 4 s cada una:

| # | Página | Contenido |
|---|--------|-----------|
| 0 | Reloj | hora y fecha |
| 1 | Red | interfaz, IP, tipo de conexión |
| 2 | Sistema | CPU %, temperatura, RAM |
| 3 | Uptime | tiempo encendido / carga |
| 4 | Discos | uso de `/` y del SSD (`ui.ssd_mount_path`) |
| 5 | MPD | artista y título (con scroll si no cabe) |

El título de MPD hace scroll horizontal si no entra en el ancho de la pantalla.

## Archivos del proyecto

| Ruta | Descripción |
|------|-------------|
| `multimedia.c` | Código fuente completo (C11) |
| `Makefile` | Compilación + hardening + `install` / `install-service` |
| `config.yaml` | Configuración (GPIO, OLED, MPD, UI, audio, CAVA, menú) |
| `cava_config` | Plantilla de configuración de CAVA (copiar a `~/.config/cava/config`) |
| `gen_sounds.py` | Generador de sonidos MP3 con gTTS (español) |
| `services/multimedia.service` | Unit de systemd |
| `LICENSE` | MIT |
| `legacy/main.py` | Implementación Python anterior — **histórico**, no se compila ni se instala |

`sounds/` no está en el repo: lo crea `gen_sounds.py` (los MP3 se generan, no se
versionan). `make install` también crea el directorio vacío.

## Compilar e instalar

### Dependencias en la Pi

```bash
sudo apt install -y build-essential libfreetype-dev pkg-config
sudo apt install -y cava mpg123 i2c-tools
```

`i2c-tools` solo hace falta para diagnosticar el bus (`i2cdetect -y 1` debe
mostrar `0x3C`).

### Compilación

```bash
make            # genera ./multimedia
sudo make install          # binario + config.yaml en /home/plex/Documentos/multimedia
sudo make install-service  # unit en /etc/systemd/system + daemon-reload
```

`PREFIX` y `UNITDIR` son variables de make, por si se instala en otra ruta:

```bash
make install PREFIX=/opt/multimedia
```

### Servicio

```bash
sudo systemctl enable --now multimedia.service
systemctl status multimedia.service
journalctl -u multimedia.service -f
```

## Configuración (`config.yaml`)

| Sección | Claves |
|---------|--------|
| `oled` | `i2c_address`, `width`, `height`, `i2c_bus` |
| `gpio` | `btn_black`, `btn_white`, `debounce`, `long_press`, `min_press`, `both_window`, `poll_interval` |
| `mpd` | `host`, `port`, `hcjb_url`, `favorite_artist`, `library_path` |
| `ui` | `bars_seconds`, `info_seconds_per_page`, `sleep_bars`, `sleep_info`, `sleep_mpd_scroll`, `ttl_mpd`, `check_mpd_interval`, `ssd_mount_path` |
| `audio` | `sounds_dir`, `mpg123` |
| `cava` | `config`, `fifo`, `num_bars`, `ascii_max_range` |
| `menu` | `options` (lista) |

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
>
> El FIFO lo crea MPD al abrir la salida. Si el servicio arranca antes que MPD,
> el log avisa (`WARN: FIFO ... no existe`) y las barras se quedan a cero hasta
> que MPD lo cree.

## Configuración CAVA

En `/home/plex/.config/cava/config`. El fichero `cava_config` del repo es la
plantilla **autoritativa**: el desplegado en la Pi es byte-idéntico (497 B,
md5 `b73881e3a13f075963c8f1e964bfccd8`). Copiarlo con
`sudo install -m 664 -o plex -g plex cava_config /home/plex/.config/cava/config`
y reiniciar la reproducción (CAVA se relanza solo).

```ini
[general]
bars = 12
framerate = 30
autosens = 1
sensitivity = 130
lower_cutoff_freq = 50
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
bar_delimiter = 32
frame_delimiter = 10

[smoothing]
noise_reduction = 15

[eq]
1 = 1.1
2 = 0.8
3 = 0.8
4 = 1.0
5 = 1.25
```

CAVA solo se lanza cuando MPD reproduce, y se para **10 s después** de que la
reproducción se pause o termine (margen para un play/pause rápido).

## CAVA y el FIFO: por qué no se para en la fase de info

Parar CAVA mientras MPD sigue reproduciendo **desincroniza el visualizador**, y no
por culpa de CAVA:

- El FIFO de MPD (`/tmp/mpd.fifo`) lo escribe la salida `fifo` de MPD y lo lee CAVA.
  Nadie más lo consume.
- Si CAVA no está leyendo, el pipe se llena hasta su tope (**64 KiB ≈ 0,37 s** de
  audio a 44,1 kHz 16 bit estéreo = 176 400 B/s).
- Con el pipe lleno, la salida fifo de MPD **no bloquea**: ante `EAGAIN` descarta
  audio (`Play()` → `Cancel()` en `FifoOutputPlugin.cxx`). La salida ALSA sigue
  sonando, así que el audio avanza pero el FIFO se queda atrás.
- Al relanzar CAVA, lee un flujo que está ~N segundos por detrás de lo que suena, y
  **no se resincroniza nunca**: el retraso se acumula en cada ronda (60 s de barras
  + 6 × 4 s de info ≈ 84 s; la fase de info descarta ~23,6 s).

Por eso el ciclo de páginas mantiene CAVA vivo: es la única forma de que el FIFO no
se desborde. Medido con un sondeo no invasivo del FIFO
(`open(O_RDONLY|O_NONBLOCK)` + `ioctl(FIONREAD)` + `close`, sin `read`):

| Fase | CAVA | Ocupación del FIFO (min / media / máx) | Muestras |
|---|---|---|---|
| barras (antes) | corriendo | 0 / 938 / 4 024 B | 235 |
| info (antes del fix) | **parado** | 8 048 / 34 229 / **64 384 B** | 79 |
| 200 s completos (después del fix) | **siempre vivo** | 0 / 1 005 / **4 024 B** | 329 |

Antes del fix la fase de info se quedaba con el pipe lleno (máximo 64 384 B, el
tope) en todas las muestras. Con CAVA drenando también en info, las **329
muestras** de una vuelta de 200 s se quedan en el régimen de la fase de barras
(peor caso 4 024 B ≈ 23 ms) y el visualizador no deriva.

Cuando la reproducción se para o se pausa, CAVA **no** se mata al instante: se
espera un margen de `CAVA_STOP_GRACE_SECONDS` (10 s) por si es un salto de
pista, y solo entonces se detiene. Al reanudar vuelve dentro del ciclo de
comprobación de MPD (5 s).

## Generar sonidos TTS

```bash
pip3 install gTTS --break-system-packages
python3 gen_sounds.py           # añade --force para regenerar todo
```

Crea en `sounds/`: `menu.mp3`, `opcion_1`…`opcion_4.mp3`, `cargando_radio.mp3`,
`cargando_musica.mp3`, `volumen_modo.mp3`, `saliendo.mp3`, `play.mp3`,
`pausa.mp3`, `siguiente.mp3`, `anterior.mp3` y `vol_0.mp3`…`vol_100.mp3`
(pasos de 5). Los sonidos son opcionales: sin ellos el servicio funciona igual,
solo que sin locuciones.

## Uso manual (sin servicio)

```bash
./multimedia            # desde el directorio que tenga config.yaml
```

## Problemas conocidos

| Síntoma | Causa / solución |
|---------|------------------|
| `fatal error: ft2build.h` | falta `libfreetype-dev` |
| Pantalla en negro | `i2cdetect -y 1` sin `0x3C`; revisar I2C y el cableado |
| Barras siempre a cero | MPD sin salida FIFO, o `/tmp/mpd.fifo` no existe |
| Botones sin respuesta | falta el pull-up (`gpio=17=ip,pu`, `gpio=27=ip,pu`) |
| El botón del chasis no hace nada | **a propósito**: GPIO 3 es SCL de I2C |

## Conflicto GPIO 3 (chasis vs I2C)

El botón integrado del chasis NComputing (GPIO 3 / pin 5) está **deshabilitado**
porque GPIO 3 es SCL del bus I2C1, necesario para la OLED. Se optó por mantener
la pantalla funcionando y usar solo los dos botones externos (GPIO 17 y 27).

## Regla de oro

No modificar nada dentro de `/home/plex/plex/`. Este proyecto vive en
`/home/plex/Documentos/multimedia/`.

## Licencia

[MIT](LICENSE) © 2026 Jairo Galeano.
