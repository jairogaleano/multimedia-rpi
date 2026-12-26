# Multimedia Unificado (Raspberry Pi 3B) — versión 2.1

Controlador ligero en C (un único proceso, ~4 MB RAM) que gestiona en la
Raspberry Pi:

- **Pantalla OLED SSD1306** por I2C (`/dev/i2c-1`, 128×64, dirección `0x3C`) con FreeType2.
- **Botones GPIO** por `/dev/gpiochip0` (`<linux/gpio.h>`): 3 botones (negro, blanco, rojo).
- **Cliente MPD** por socket TCP directo (sin subprocesos `mpc`).
- **Visualizador de espectro nativo en C** (FFT radix-2 1024 puntos sobre `/tmp/mpd.fifo`, sin proceso externo).
- **Sonidos TTS** (mpg123) en cola secuencial no bloqueante.

---

## Cambios de esta revisión (v2.1)

### Migración de CAVA a visualizador nativo en C
Se eliminó la dependencia del proceso externo `cava`. El espectro ahora se calcula dentro del mismo binario `multimedia`:

| Aspecto | Antes (CAVA) | Después (C nativo) |
|---------|-------------|-------------------|
| Proceso | `cava` externo (hijo de `multimedia`) | Integrado en `multimedia.c` |
| Fuente | `/tmp/mpd.fifo` (proceso aparte) | `/tmp/mpd.fifo` (lectura directa) |
| CPU con música | ~23% de un núcleo | ~2-3% de un núcleo |
| Sincronización | Tendía a desfase ~24 s | Sincronizado (drena FIFO continuamente) |

### Interfaz de botones (3 botones)

| Botón | GPIO | Pulsación corta | Pulsación larga |
|-------|------|-----------------|-----------------|
| Negro | 17 | Play/Pausa | Entrar al menú |
| Blanco | 27 | Anterior (track) | Entrar modo volumen directo (−5 / −10) |
| Rojo | **5** (pin 29) | Siguiente (track) | Cambiar vista OLED |

En **menú**: negro = confirmar/salir opción · blanco = opción anterior · rojo = opción siguiente.

### Menú (5 opciones)

1. Radio HCJB  
2. Favoritos  
3. Aleatorio todo  
4. Volumen  
5. Detener  

### Mejoras adicionales

| Mejora | Qué soluciona |
|--------|---------------|
| **Idle-off de la OLED** (`oled_idle_seconds = 600 s`) | Apaga la pantalla tras 10 min sin música ni botones; reenciende al instante con actividad |
| **`atomic_bool`** | Elimina data race entre hilos de sonido y principal |
| **Caché de glifos FreeType** (192 slots por fuente) | Menos CPU en la OLED al rasterizar texto |
| **Acotado de geometría OLED** | `oled_width` / `oled_height` validados desde `config.yaml` |
| **Hardening de compilación** | PIE, stack protector, FORTIFY, RELRO/BIND_NOW |
| **Targets `install` / `install-service`** | Instalación limpia del binario, configuración y unit de systemd |

---

## Archivos del paquete

| Archivo | Qué es |
|---------|--------|
| `multimedia.c` | Fuente C11 |
| `config.yaml` | Configuración (OLED, GPIO, MPD, menú, sonidos, espectro) |
| `Makefile` | Compilación con `gcc`; targets `all`, `install`, `install-service`, `clean` |
| `multimedia.service.in` | Plantilla de la unit de systemd (se genera `multimedia.service` al instalar con `make install-service`). |
| `multimedia.service` | Unit de ejemplo generada con `PREFIX=/home/plex/Documentos/multimedia`, `USER=plex`. |
| `gen_sounds.py` | Generador de sonidos MP3 (gTTS, español US ×1.5) — ejecutar tras clonar para crear `sounds/` |
| `sounds/` | Clips MP3 generados con `gen_sounds.py` (36 archivos). **No está en el repo**: véase el paso de instalación. |
| `README.md` | Este archivo |

> Nota: `cava` ya no es necesario. El visualizador de espectro es nativo en C.

---

## Compilación e instalación en la Raspberry Pi

### Requisitos
```bash
sudo apt install -y build-essential libfreetype-dev pkg-config mpg123
```

### Compilar
```bash
make
```

### Instalar (requiere root)
```bash
sudo make install        # binario + config.yaml en $(PREFIX) (default: /home/plex/Documentos/multimedia/)
sudo make install-service # unit de systemd en $(UNITDIR) (default: /etc/systemd/system/)
sudo systemctl daemon-reload
sudo systemctl restart multimedia.service
sudo journalctl -u multimedia.service -f
```

El `Makefile` acepta variables para reubicar la instalación en cualquier usuario/carpeta:

| Variable | Default | Qué controla |
|----------|---------|--------------|
| `PREFIX` | `/home/plex/Documentos/multimedia` | Carpeta de instalación (binario + config + sounds/) |
| `UNITDIR` | `/etc/systemd/system` | Destino de la unit de systemd |
| `SERVICE_USER` | `$(shell id -un)`, o `SUDO_USER` si se ejecuta con `sudo` | `User=`/`Group=` de la unit |

> **Nota con `sudo`:** en algunos sistemas `sudo` no exporta `SUDO_USER` al entorno de `make`, por lo que `SERVICE_USER` puede resolver a `root`. Siempre pásalo explícitamente al instalar con `sudo`:
> ```bash
> sudo make install-service SERVICE_USER=plex
> ```

Ejemplo para instalar como el usuario `pi` en su carpeta personal:

```bash
make PREFIX=/home/pi/multimedia SERVICE_USER=pi
sudo make install PREFIX=/home/pi/multimedia SERVICE_USER=pi
sudo make install-service PREFIX=/home/pi/multimedia SERVICE_USER=pi
sudo systemctl daemon-reload
sudo systemctl restart multimedia.service
```

### Generar los sonidos (MP3)
Los clips de audio TTS no se incluyen en el repositorio. Ejecuta `gen_sounds.py` tras la instalación:

```bash
python3 gen_sounds.py   # crea sounds/ con 36 MP3 (gTTS, español US ×1.5)
```
El binario busca los sonidos en `sounds/` relativo al directorio de trabajo (configurable con `audio.sounds_dir` en `config.yaml`). Como systemd fija `WorkingDirectory` a la carpeta de instalación, `"sounds"` resuelve siempre a `<PREFIX>/sounds`.

### Desinstalar
```bash
make clean
sudo systemctl stop multimedia.service
sudo systemctl disable multimedia.service
sudo rm -f /etc/systemd/system/multimedia.service /home/plex/Documentos/multimedia/multimedia
sudo systemctl daemon-reload
```

---

## Configuración (`config.yaml`)

```yaml
oled:
  i2c_address: 0x3C
  width: 128
  height: 64
  i2c_bus: 1
  # Apagar la OLED tras N segundos sin música sonando ni pulsaciones (0 = nunca).
  idle_seconds: 600

gpio:
  btn_black: 17   # Play/Pausa · Menú
  btn_white: 27   # Anterior · Volumen directo
  btn_red: 5      # Siguiente · Cambiar vista OLED (GPIO 5 = pin 29)
  debounce: 0.12
  long_press: 1.0
  min_press: 0.04
  poll_interval: 0.05

mpd:
  host: localhost
  port: 6600
  hcjb_url: "https://streamingecuador.net:8287/hcjb"
  favorite_artist: "Mägo de Oz"
  library_path: "biblioteca"

ui:
  bars_seconds: 60
  info_seconds_per_page: 4
  sleep_bars: 0.04
  sleep_info: 0.30
  sleep_mpd_scroll: 0.08
  ttl_mpd: 2.0
  check_mpd_interval: 5.0
  ssd_mount_path: "/mnt/ssd-old"

audio:
  sounds_dir: "sounds"
  mpg123: "mpg123"

espectro:
  num_bars: 12
  ascii_max_range: 62

menu:
  options:
    - "Radio HCJB"
    - "Favoritos"
    - "Aleatorio todo"
    - "Volumen"
    - "Detener"
```

> **Nota:** si el botón rojo no está físicamente en GPIO 5 (pin 29), cambia `btn_red` en `config.yaml` antes de compilar.

---

## Estado de servicio

```bash
sudo systemctl status multimedia.service      # estado, PID, reinicios
sudo journalctl -u multimedia.service -f      # logs en vivo
systemctl --failed                             # verificar 0 units fallidas
```

Consumo medido en producción (RPi 3B, aarch64): **~4,6 MB RSS**, **~2,2 % de un núcleo con música sonando** (espectro FFT drenando `/tmp/mpd.fifo` en tiempo real) y **~1,1–1,3 % en reposo**, 2 hilos, 0 reinicios (`NRestarts=0`). Sin proceso externo de CAVA.

Verificado en vivo 2026-12-26: `multimedia.service` `active (running)`, PID estable, MPD reproduciendo, OLED SSD1306 en `0x3C`, GPIO botones (17/27/5) respondiendo.

---

## Rollback

Si algo falla, el código anterior con CAVA está en el commit `025ac0f` de este repositorio.

---

## Calibración del visualizador de espectro

La respuesta visual del espectro se ajusta en `spectrum_update()` (`multimedia.c`) en tres parámetros:

| Parámetro | Valor actual | Qué controla |
|-----------|-------------|--------------|
| `db_floor` | `-42.0 dB` | Piso de escala. Subirlo (p. ej. `-30`) hace que las partes suaves se vean más bajas; bajarlo (p. ej. `-60`) las hace más altas. |
| Ganancia | `peak * 2.0` | Ganancia global sobre el pico. Reducir (p. ej. `1.5`) baja toda la pantalla; aumentar (p. ej. `4.0`) la sube. |
| `tilt` | `1.0 + 0.12 * b` | Compensación progresiva de agudos. `0.0` = plano; `0.25` = más brillo en las barras agudas. |

**Bloque actualizable** (buscar `spectrum_update` en `multimedia.c`):

```c
double tilt = 1.0 + 0.12 * (double)b;
double val = peak * 2.0 * tilt;
if (val < 1e-6) val = 1e-6;
double db = 20.0 * log10(val);

const double db_floor = -42.0;
if (db < db_floor) db = db_floor;
if (db > 0.0) db = 0.0;

int target = (int)lround(((db - db_floor) / -db_floor) * (double)s->ascii_max);
```

**Por qué ajustar el piso:** en una escala de -60 dB a 0 dB, una pista masterizada moderna fácilmente tiene picos entre -24 dB y -12 dB incluso en pasajes suaves, lo que deja las barras siempre altas. Con `db_floor = -42.0` y ganancia `2.0`, las partes suaves caen a la mitad inferior de la OLED y solo los golpes fuertes o coros suben hasta arriba. Si quieres aún menos altura en agudos, baja `0.12` a `0.06` o `0.0`.