# Multimedia Unificado (Raspberry Pi 3B) — versión revisada

Controlador ligero en C (un único proceso, ~2-4 MB RAM) que gestiona en la
Raspberry Pi:

- **Pantalla OLED SSD1306** por I2C (`/dev/i2c-1`, 128×64, dirección `0x3C`) con FreeType2.
- **Botones GPIO** por `/dev/gpiochip0` (`<linux/gpio.h>`): 3 botones (negro, blanco, rojo).
- **Cliente MPD** por socket TCP directo (sin subprocesos `mpc`).
- **Visualizador CAVA** on-demand (se lanza y para automáticamente con la música).
- **Sonidos TTS** (mpg123) en cola secuencial no bloqueante.

---

## Cambios de esta revisión

### Interfaz de botones (3 botones)

| Botón | GPIO | Pulsación corta | Pulsación larga |
|-------|------|-----------------|-----------------|
| Negro | 17 | Play/Pausa | Entrar al menú |
| Blanco | 27 | Anterior (track) | Entrar modo volumen directo (−5 / −10) |
| Rojo | **5** (pin 29) | Siguiente (track) | Cambiar vista OLED |

En **menú**: negro = confirmar/salir opción · blanco = opción anterior · rojo = opción siguiente.  
Ambos juntos (≤ 200 ms) = entrar/salir menú o salir del modo volumen.

### Menú (5 opciones)

1. Radio HCJB  
2. Favoritos  
3. Aleatorio todo  
4. Volumen  
5. Detener  

---

## Mejoras reintegradas del código anterior (desplegado en la RPi)

Estas mejoras del código vigente se aplicaron sobre la nueva interfaz:

| Mejora | Qué soluciona |
|--------|---------------|
| **CAVA keepalive** (`CAVA_STOP_GRACE_SECONDS = 10 s`) | Evita que el visualizador se desincronice ~24 s tras pausas/paradas: CAVA sigue drenando `/tmp/mpd.fifo` mientras MPD reproduce, incluso en las páginas de información de la OLED. |
| **`atomic_bool`** (`CAVAManager.running`, `SoundPlayer.stop`) | Elimina la *data race* entre el hilo de sonido y el hilo principal. |
| **Caché de glifos FreeType** (192 slots por fuente) | Menos CPU en la OLED al rasterizar texto repetidamente. |
| **Acotado de geometría OLED** | `oled_width` / `oled_height` se validan desde `config.yaml` (máximo 128×64) para no desbordar el framebuffer estático (1024 B). |
| **Hardening de compilación** | PIE, `-fstack-protector-strong`, `-D_FORTIFY_SOURCE=2`, `-Wl,-z,relro,-z,now`, `-Wformat=2 -Wshadow`. |
| **Targets `install` / `install-service`** | Instalación limpia del binario, configuración y unit de systemd. |

---

## Archivos del paquete

| Archivo | Qué es |
|---------|--------|
| `multimedia.c` | Fuente C11 |
| `config.yaml` | Configuración (OLED, GPIO, MPD, menú, sonidos, CAVA) |
| `Makefile` | Compilación con `gcc`; targets `all`, `install`, `install-service`, `clean` |
| `cava_config` | Configuración de CAVA (12 barras, rango ASCII 62, sin ecualizador) |
| `multimedia.service` | Unit de systemd (`User=plex`, `Restart=always`) |
| `gen_sounds.py` | Generador de sonidos MP3 (gTTS, español US ×1.5) |
| `README.md` | Este archivo |

---

## Compilación e instalación en la Raspberry Pi

### Requisitos
```bash
sudo apt install -y build-essential libfreetype-dev pkg-config mpg123 cava
```

### Compilar
```bash
make
```

### Instalar (requiere root)
```bash
sudo make install        # binario + config.yaml + cava_config en /home/plex/Documentos/multimedia/
sudo make install-service # unit de systemd en /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl restart multimedia.service
sudo journalctl -u multimedia.service -f
```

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
  # Tiempo de inactividad (sin musica) antes de apagar la OLED, en segundos.
  # 600 = 10 minutos. Pon 0 para dejarla siempre encendida.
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

cava:
  config: "/home/plex/.config/cava/config"
  fifo: "/tmp/mpd.fifo"
  num_bars: 12
  ascii_max_range: 62
```

> **Nota:** si el botón rojo no está físicamente en GPIO 5 (pin 29), cambia `btn_red` en `config.yaml` antes de compilar.

### Apagado automático de la OLED por inactividad

Cuando MPD deja de reproducir (pausa o stop), se inicia un contador de inactividad. Si transcurre `idle_seconds` sin que vuelva a sonar música, la pantalla OLED se apaga (comando SSD1306 `0xAE`, display OFF) para ahorrar energía. El framebuffer se conserva, así que al volver a encenderse se recupera lo último que se mostró.

La pantalla se enciende automáticamente y el contador se reinicia cuando:
- MPD vuelve a reproducir (`play`).
- Se presiona **cualquier botón** GPIO (negro, blanco o rojo).

Puedes desactivar este comportamiento poniendo `idle_seconds: 0` en `config.yaml` (pantalla siempre encendida, como antes).

---

## Estado de servicio

```bash
sudo systemctl status multimedia.service      # estado, PID, reinicios
sudo journalctl -u multimedia.service -f      # logs en vivo
systemctl --failed                             # verificar 0 units fallidas
```

Consumo típico: **~4,3 MB RSS**, ~1,1–1,3 % de un núcleo en reposo, ~23 % solo mientras suena música (CAVA).

---

## Rollback

Si algo falla, el código anterior está en:
`/home/xairo/Proyectos/multimedia-rpi/multimedia.c.bak-original-20261211`